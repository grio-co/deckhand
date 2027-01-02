#include "open_external.hpp"

#include <filesystem>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
extern char** environ;
#endif

namespace deckhand {

bool open_external(const std::string& target) {
  std::error_code ec;
  if (target.rfind("https://", 0) != 0 && !std::filesystem::is_directory(utf8_path(target), ec)) return false;
#if defined(_WIN32)
  const std::wstring wide = utf8_path(target).wstring();
  return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  return false;
#else
#if defined(__APPLE__)
  const char* opener = "/usr/bin/open";
#else
  const char* opener = "xdg-open";
#endif
  std::string name = opener, arg = target;
  char* argv[] = {name.data(), arg.data(), nullptr};
  pid_t pid = 0;
  if (posix_spawnp(&pid, opener, nullptr, nullptr, argv, environ) != 0) return false;
  std::thread([pid] {
    int status = 0;
    waitpid(pid, &status, 0);
  }).detach();
  return true;
#endif
}

}  // namespace deckhand
