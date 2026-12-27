#include "deckhand/plugins/probe.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "backend.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <crtdbg.h>
#include <stdlib.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace deckhand::plugins {
namespace {
double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
}  // namespace

ProbeResult probe_plugin(const PluginInfo& info, double sr, int block) {
  ProbeResult r;
  try {
    const auto t0 = std::chrono::steady_clock::now();
    std::string err;
    auto inst = open_plugin(info, sr, block, &err);
    r.open_ms = ms_since(t0);
    if (!inst) {
      r.error = "open failed: " + err;
      return r;
    }
    r.params = (int)inst->params().size();
    r.latency_seconds = inst->latency_seconds();
    r.tail_seconds = inst->tail_seconds();
    std::vector<float> l((std::size_t)block), rr((std::size_t)block), ol((std::size_t)block, 0), orr((std::size_t)block, 0);
    for (int i = 0; i < block; ++i) l[(std::size_t)i] = rr[(std::size_t)i] = 0.25f * (float)std::sin(2 * 3.14159265358979 * 440.0 * i / sr);
    const float* in[2] = {l.data(), rr.data()};
    float* out[2] = {ol.data(), orr.data()};
    const auto t1 = std::chrono::steady_clock::now();
    inst->process(in, out, block);
    r.render_ms = ms_since(t1);
    double peak = 0;
    for (int i = 0; i < block; ++i)
      for (int c = 0; c < 2; ++c) {
        const float v = out[c][i];
        if (!std::isfinite(v)) {
          r.error = "output not finite";
          return r;
        }
        peak = std::max(peak, (double)std::fabs(v));
      }
    r.out_peak = peak;
    if (inst->render_errors()) {
      r.error = "render failed";
      return r;
    }
    inst.reset();
    r.ok = true;
  } catch (const std::exception& e) {
    r.error = std::string("exception: ") + e.what();
  } catch (...) {
    r.error = "exception";
  }
  return r;
}

std::string run_helper(const std::string& exe, const std::vector<std::string>& args, int timeout_ms, std::string* out, int* code) {
  if (out) out->clear();
  if (code) *code = -1;
  if (timeout_ms <= 0) timeout_ms = 8000;  // every wait on the helper has a deadline
#if !defined(_WIN32)
  int fds[2];
  if (pipe(fds) != 0) return "pipe failed";
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(exe.c_str()));
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int rc = posix_spawn(&pid, exe.c_str(), &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  if (rc != 0) {
    close(fds[0]);
    return "cannot start probe helper";
  }
  fcntl(fds[0], F_SETFL, O_NONBLOCK);
  std::string outp;
  const auto t0 = std::chrono::steady_clock::now();
  int status = 0;
  for (;;) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) outp.append(buf, (std::size_t)n);
    const pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      while ((n = read(fds[0], buf, sizeof buf)) > 0) outp.append(buf, (std::size_t)n);
      break;
    }
    if (ms_since(t0) > timeout_ms) {
      kill(pid, SIGKILL);  // our own child, by exact pid
      waitpid(pid, &status, 0);
      close(fds[0]);
      return "timed out";
    }
    usleep(5000);
  }
  close(fds[0]);
  if (out) *out = outp;
  if (WIFSIGNALED(status)) return "crashed (signal " + std::to_string(WTERMSIG(status)) + ")";
  if (code) *code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return {};
#else
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof sa;
  sa.bInheritHandle = TRUE;
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return "pipe failed";
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, nullptr);
  auto quote = [](const std::string& a) {
    std::string q = "\"";
    for (char c : a) {
      if (c == '"') q += '\\';
      q += c;
    }
    return q + "\"";
  };
  std::string cmd = quote(exe);
  for (const std::string& a : args) cmd += " " + quote(a);
  auto wide = [](const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((std::size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
  };
  std::wstring wcmd = wide(cmd);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof si.StartupInfo;
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdOutput = wr;
  si.StartupInfo.hStdError = nul != INVALID_HANDLE_VALUE ? nul : wr;
  si.StartupInfo.hStdInput = nullptr;
  // The child inherits exactly the two handles it writes to, not every inheritable handle of this process (the test runner's
  // own pipes among them: a stray copy keeps the runner waiting for end of output after this process is gone).
  HANDLE inherit[2] = {wr, nul != INVALID_HANDLE_VALUE ? nul : wr};
  const DWORD n_inherit = (nul != INVALID_HANDLE_VALUE) ? 2 : 1;
  std::vector<char> attr_mem;
  LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
  DWORD flags = CREATE_NO_WINDOW;
  {
    SIZE_T sz = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &sz);
    if (sz > 0) {
      attr_mem.assign(sz, 0);
      attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_mem.data());
      if (InitializeProcThreadAttributeList(attrs, 1, 0, &sz) &&
          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, n_inherit * sizeof(HANDLE), nullptr, nullptr)) {
        si.lpAttributeList = attrs;
        si.StartupInfo.cb = sizeof si;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
      } else {
        attrs = nullptr;  // fall back to plain inheritance
      }
    }
  }
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
  if (attrs) DeleteProcThreadAttributeList(attrs);
  CloseHandle(wr);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!ok) {
    CloseHandle(rd);
    return "cannot start probe helper";
  }
  std::string outp;
  const auto t0 = std::chrono::steady_clock::now();
  DWORD exit_code = 0;
  for (;;) {
    DWORD avail = 0;
    while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      char buf[4096];
      DWORD got = 0;
      if (!ReadFile(rd, buf, (DWORD)std::min<std::size_t>(sizeof buf, avail), &got, nullptr) || got == 0) break;
      outp.append(buf, got);
    }
    if (WaitForSingleObject(pi.hProcess, 5) == WAIT_OBJECT_0) {
      while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(rd, buf, (DWORD)std::min<std::size_t>(sizeof buf, avail), &got, nullptr) || got == 0) break;
        outp.append(buf, got);
      }
      GetExitCodeProcess(pi.hProcess, &exit_code);
      break;
    }
    if (ms_since(t0) > timeout_ms) {
      TerminateProcess(pi.hProcess, 1);  // our own child handle
      WaitForSingleObject(pi.hProcess, 2000);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      CloseHandle(rd);
      return "timed out";
    }
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(rd);
  if (out) *out = outp;
  // Exit codes of faults are NTSTATUS values (0xC0000005 access violation, ...).
  if ((exit_code & 0xF0000000u) == 0xC0000000u) {
    char b[48];
    std::snprintf(b, sizeof b, "crashed (exception 0x%08lX)", (unsigned long)exit_code);
    return b;
  }
  if (code) *code = (int)exit_code;
  return {};
#endif
}

ProbeResult probe_out_of_process(const std::string& exe, const std::string& id, int timeout_ms, double sr, int block,
                                 const std::string& module_path) {
  ProbeResult r;
  std::vector<std::string> args = {id, std::to_string((long long)sr), std::to_string(block)};
  if (!module_path.empty()) args.push_back(module_path);
  std::string outp;
  int code = -1;
  const std::string why = run_helper(exe, args, timeout_ms, &outp, &code);
  if (!why.empty()) {
    r.error = why;
    return r;
  }
  // Line: "ok <open_ms> <render_ms> <peak> <params> <latency> <tail>" or "fail <message>"; a plug-in may print before it
  const std::size_t at = outp.rfind("\nok ") != std::string::npos ? outp.rfind("\nok ") + 1 : (outp.rfind("ok ", 0) == 0 ? 0 : std::string::npos);
  if (at != std::string::npos) {
    std::sscanf(outp.c_str() + at, "ok %lf %lf %lf %d %lf %lf", &r.open_ms, &r.render_ms, &r.out_peak, &r.params, &r.latency_seconds, &r.tail_seconds);
    r.ok = code == 0;
    if (!r.ok) r.error = "helper exited abnormally";
  } else {
    const std::size_t f = outp.rfind("fail ");
    if (f != std::string::npos && (f == 0 || outp[f - 1] == '\n')) {
      const std::size_t e = outp.find('\n', f);
      r.error = outp.substr(f + 5, e == std::string::npos ? std::string::npos : e - f - 5);
    } else {
      r.error = "no result from helper (exit " + std::to_string(code) + ")";
    }
  }
  return r;
}

int probe_catalog(PluginCatalog& cat, const std::string& exe, int timeout_ms) {
  int blocked = 0;
  for (const auto& p : cat.usable()) {
    const ProbeResult r = probe_out_of_process(exe, p.id, timeout_ms, 48000, 512, p.path);
    if (!r.ok) {
      cat.block(p.id, r.error);
      ++blocked;
    }
  }
  return blocked;
}

int probe_main(int argc, char** argv) {
#if defined(_WIN32)
  // A helper that faults, aborts or cannot load a module must end at once with an exit code: no error-reporting dialog, no
  // "bad image" / "missing DLL" box, no CRT assertion window. The parent kills it at its deadline in any case.
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#if defined(_MSC_VER)  // MSVC CRT only: MinGW declares it but its msvcrt import library has no such export (link error)
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
  _set_error_mode(_OUT_TO_STDERR);
#if defined(_DEBUG)
  for (int t : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
    _CrtSetReportMode(t, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(t, _CRTDBG_FILE_STDERR);
  }
#endif
#endif
  if (argc < 2) {
    std::fputs("fail usage: deckhand-plugin-probe <plugin id> [sample rate] [block]\n", stdout);
    return 2;
  }
  if (std::string(argv[1]) == "--list-vst3") return argc > 2 ? vst3_list_main(argv[2]) : 2;
  const double sr = argc > 2 ? std::atof(argv[2]) : 48000;
  const int block = argc > 3 ? std::atoi(argv[3]) : 512;
  const std::string id = argv[1];
  PluginInfo found;
  bool have = false;
  if (id.rfind("vst3:", 0) == 0 && argc > 4) {
    // The catalogue knows the module: look at that one only, never at every installed module.
    std::string derr;
    have = vst3_describe(argv[4], id, found, &derr);
    if (!have) {
      std::printf("fail %s\n", derr.c_str());
      return 3;
    }
  } else {
    for (const auto& p : scan_installed())
      if (p.id == id) {
        found = p;
        have = true;
      }
  }
  if (!have) {
    std::printf("fail unknown plug-in %s\n", id.c_str());
    return 3;
  }
  const ProbeResult r = probe_plugin(found, sr > 0 ? sr : 48000, block > 0 ? block : 512);
  if (!r.ok) {
    std::printf("fail %s\n", r.error.c_str());
    return 1;
  }
  std::printf("ok %.3f %.3f %.6f %d %.6f %.6f\n", r.open_ms, r.render_ms, r.out_peak, r.params, r.latency_seconds, r.tail_seconds);
  std::fflush(stdout);
  return 0;
}

}  // namespace deckhand::plugins
