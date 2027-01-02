#include "crash_report.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

#if defined(_WIN32)
#include <windows.h>

#include <csignal>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/sysctl.h>
#endif
#if __has_include(<execinfo.h>)
#include <dlfcn.h>
#include <execinfo.h>
#define DH_HAVE_BACKTRACE 1
#endif
#endif

#ifndef DH_APP_VERSION
#define DH_APP_VERSION "0"
#endif

namespace deckhand::crash_report {
namespace {

namespace fs = std::filesystem;

constexpr int kKept = 10;
constexpr const char* kProcesses[] = {"app", "engine"};

std::string pending_name(const std::string& process) { return "crash-" + process + ".pending"; }

// Everything the handlers need, prepared by install().
char g_header[512];
std::size_t g_header_size = 0;
std::atomic<bool> g_writing{false};
#if defined(_WIN32)
wchar_t g_path[1024];
LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;
bool g_installed = false;
#else
char g_path[1024];
alignas(16) char g_stack[65536];
#endif

// ---- formatting that is safe inside a handler -----------------------------------------------------------
struct Text {
  char data[4096];
  std::size_t size = 0;
  void add(const char* s, std::size_t n) {
    for (std::size_t i = 0; i < n && size < sizeof data; ++i) data[size++] = s[i];
  }
  void add(const char* s) {
    while (*s && size < sizeof data) data[size++] = *s++;
  }
  void number(std::uint64_t v, unsigned base) {
    char out[24];
    int n = 0;
    do {
      out[n++] = "0123456789abcdef"[v % base];
      v /= base;
    } while (v != 0);
    while (n > 0 && size < sizeof data) data[size++] = out[--n];
  }
  void hex(const char* label, std::uint64_t v) {
    add(label);
    add("0x");
    number(v, 16);
    add("\n");
  }
};

#if defined(_WIN32)
void write_report(const char* kind, std::uint64_t code, const void* address) {
  if (g_writing.exchange(true)) return;
  static Text t;
  t.size = 0;
  t.add(g_header, g_header_size);
  t.add(kind);
  t.hex(" ", code);
  t.hex("address ", reinterpret_cast<std::uintptr_t>(address));
  t.add("stack:\n");
  void* frames[48];
  const USHORT n = CaptureStackBackTrace(0, 48, frames, nullptr);
  for (USHORT i = 0; i < n; ++i) t.hex("", reinterpret_cast<std::uintptr_t>(frames[i]));
  const HANDLE f = CreateFileW(g_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(f, t.data, static_cast<DWORD>(t.size), &written, nullptr);
    CloseHandle(f);
  }
  g_writing = false;
}

LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
  write_report("exception", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
  return g_previous ? g_previous(e) : EXCEPTION_CONTINUE_SEARCH;
}

// abort() (which std::terminate calls) does not reach the exception filter.
void on_abort(int sig) { write_report("signal", static_cast<std::uint64_t>(sig), nullptr); }
#else
const char* signal_name(int sig) {
  switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    default: return "signal";
  }
}

void on_crash(int sig, siginfo_t* info, void*) {
  if (!g_writing.exchange(true)) {
    static Text t;
    t.size = 0;
    t.add(g_header, g_header_size);
    t.add("signal ");
    t.number(static_cast<std::uint64_t>(sig), 10);
    t.add(" ");
    t.add(signal_name(sig));
    t.add("\n");
    t.hex("address ", info ? reinterpret_cast<std::uintptr_t>(info->si_addr) : 0);
    t.add("time_unix ");
    t.number(static_cast<std::uint64_t>(time(nullptr)), 10);
    t.add("\n");
#if defined(DH_HAVE_BACKTRACE)
    t.add("stack:\n");
    void* frames[48];
    const int n = backtrace(frames, 48);
    for (int i = 0; i < n; ++i) t.hex("", reinterpret_cast<std::uintptr_t>(frames[i]));
#endif
    const int fd = open(g_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
      std::size_t done = 0;
      while (done < t.size) {
        const ssize_t w = write(fd, t.data + done, t.size - done);
        if (w <= 0) break;
        done += static_cast<std::size_t>(w);
      }
      close(fd);
    }
  }
  // SA_RESETHAND has put the default action back: the process now ends as it would have, system crash report included.
  raise(sig);
}
#endif

}  // namespace

const char* app_version() { return DH_APP_VERSION; }

std::string os_description() {
#if defined(_WIN32)
  using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  const Fn get = ntdll ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
  OSVERSIONINFOW v{};
  v.dwOSVersionInfoSize = sizeof v;
  if (!get || get(&v) != 0) return "Windows";
  return "Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." +
         std::to_string(v.dwBuildNumber);
#else
#if defined(__APPLE__)
  char release[64] = {};
  std::size_t size = sizeof release - 1;
  if (sysctlbyname("kern.osproductversion", release, &size, nullptr, 0) == 0) {
#if TARGET_OS_IPHONE
    return std::string("iOS ") + release;
#else
    return std::string("macOS ") + release;
#endif
  }
#endif
  utsname u{};
  if (uname(&u) != 0) return "unknown";
  return std::string(u.sysname) + " " + u.release;
#endif
}

void install(const std::string& data_dir, const std::string& process) {
#if defined(_M_ARM64) || defined(__aarch64__)
  const char* arch = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
  const char* arch = "x86_64";
#else
  const char* arch = "other";
#endif
  std::uintptr_t base = 0;
#if defined(_WIN32)
  base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  const std::wstring path = utf8_path(data_dir + "/" + pending_name(process)).wstring();
  if (path.size() >= sizeof g_path / sizeof g_path[0]) return;
  std::copy(path.begin(), path.end(), g_path);
  g_path[path.size()] = L'\0';
#else
  const std::string path = data_dir + "/" + pending_name(process);
  if (path.size() >= sizeof g_path) return;
  std::memcpy(g_path, path.c_str(), path.size() + 1);
#if defined(DH_HAVE_BACKTRACE)
  Dl_info where{};
  if (dladdr(reinterpret_cast<void*>(&app_version), &where) != 0) base = reinterpret_cast<std::uintptr_t>(where.dli_fbase);
  void* first[1];
  backtrace(first, 1);  // the first call may load a library: not something to do inside a handler
#endif
#endif
  const int n = std::snprintf(g_header, sizeof g_header,
                              "DeckHand crash report\nversion %s\nprocess %s\nplatform %s %s\nmodule_base 0x%llx\n",
                              app_version(), process.c_str(), os_description().c_str(), arch,
                              static_cast<unsigned long long>(base));
  g_header_size = n < 0 ? 0 : std::min(static_cast<std::size_t>(n), sizeof g_header - 1);
#if defined(_WIN32)
  if (!g_installed) {
    g_installed = true;
    g_previous = SetUnhandledExceptionFilter(on_exception);
  }
  std::signal(SIGABRT, on_abort);
#else
  stack_t alt{};  // so that a stack overflow on this thread is still reported
  alt.ss_sp = g_stack;
  alt.ss_size = sizeof g_stack;
  sigaltstack(&alt, nullptr);
  struct sigaction sa {};
  sa.sa_sigaction = on_crash;
  sa.sa_flags = static_cast<int>(SA_SIGINFO | SA_RESETHAND | SA_ONSTACK);
  sigemptyset(&sa.sa_mask);
  for (const int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
#endif
}

std::vector<std::string> take(const std::string& data_dir) {
  std::vector<std::string> out;
  const fs::path dir = utf8_path(data_dir + "/crash-reports");
  std::error_code ec;
  for (const char* process : kProcesses) {
    const fs::path pending = utf8_path(data_dir + "/" + pending_name(process));
    if (!fs::is_regular_file(pending, ec)) continue;
    fs::create_directories(dir, ec);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
    // Milliseconds since 1970 have a fixed width for centuries, so the names sort by age.
    const std::string name = std::to_string(now.count()) + "-" + process + ".txt";
    fs::rename(pending, utf8_path(data_dir + "/crash-reports/" + name), ec);
    if (!ec) out.push_back(data_dir + "/crash-reports/" + name);
  }
  std::vector<fs::path> all;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().extension() == ".txt") all.push_back(it->path());
  std::sort(all.rbegin(), all.rend());
  for (std::size_t i = kKept; i < all.size(); ++i) fs::remove(all[i], ec);
  return out;
}

}  // namespace deckhand::crash_report
