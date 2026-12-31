// The crash reporter: a crashing process leaves a report, and the next start moves it aside and names it.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "../src/app/crash_report.hpp"
#include "check.hpp"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

int main() {
  namespace cr = deckhand::crash_report;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_crash_report";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::string data = dir.string();

  CHECK(cr::take(data).empty());
  CHECK(!cr::os_description().empty());
#if !defined(_WIN32)
  const pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    cr::install(data, "app");
    raise(SIGSEGV);
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child);
  CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);  // still ends as a crash
#else
  std::ofstream(dir / "crash-app.pending") << "DeckHand crash report\nsignal 11 SIGSEGV\n";
#endif
  const auto reports = cr::take(data);
  CHECK(reports.size() == 1);
  std::ifstream in{std::filesystem::path(reports[0])};
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(text.find("DeckHand crash report") == 0);
  CHECK(text.find("SIGSEGV") != std::string::npos);
  CHECK(cr::take(data).empty());  // named once
  in.close();

  std::filesystem::remove_all(dir, ec);
  std::puts("test_crash_report: ok");
  return 0;
}
