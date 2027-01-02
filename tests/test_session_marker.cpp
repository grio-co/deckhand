// The marker that tells the next start whether this run closed properly.
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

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

  // A phone or tablet: in the background with nothing playing, the system may end the process without a word. The
  // next start must not take that for a crash, and still finds the decks.
  CHECK(!sr::at_rest(false, false));
  CHECK(!sr::at_rest(false, true));
  CHECK(!sr::at_rest(true, true));  // playing on in the background: still running
  CHECK(sr::at_rest(true, false));
  const std::vector<sr::Deck> decks = {{0, 12, 93500.0}, {1, 7, 0.0}};
  sr::rest(data, decks);            // sent to the background, then ended there
  CHECK(sr::take(data) == decks);
  CHECK(!sr::mark_running(data));   // the next start: closed properly
  sr::rest(data, decks);
  CHECK(!sr::mark_running(data));   // brought back to the screen
  CHECK(sr::mark_running(data));    // and a real crash after that is still seen
  sr::mark_closed(data);

  std::filesystem::remove_all(dir, ec);
  std::puts("test_session_marker: ok");
  return 0;
}
