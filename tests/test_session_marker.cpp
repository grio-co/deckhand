// The marker that tells the next start whether this run closed properly.
#include <cstdio>
#include <filesystem>
#include <string>

#include "../src/app/session_record.hpp"
#include "check.hpp"

int main() {
  namespace sr = deckhand::session_record;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_session_marker";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::string data = dir.string();

  CHECK(!sr::mark_running(data));  // first run
  CHECK(sr::mark_running(data));   // the run before never closed
  sr::save(data, {});              // empty decks leave the marker alone
  CHECK(sr::mark_running(data));
  sr::mark_closed(data);
  CHECK(!sr::mark_running(data));

  std::filesystem::remove_all(dir, ec);
  std::puts("test_session_marker: ok");
  return 0;
}
