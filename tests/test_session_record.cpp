// The deck record of an unfinished run: round trip, taken once, a damaged file ignored.
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "../src/app/session_record.hpp"
#include "check.hpp"

int main() {
  namespace sr = deckhand::session_record;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_session_record";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::string data = dir.string();

  CHECK(sr::take(data).empty());
  const std::vector<sr::Deck> two = {{0, 12}, {1, 7}};
  sr::save(data, two);
  CHECK(sr::take(data) == two);
  CHECK(sr::take(data).empty());  // once only

  sr::save(data, two);
  sr::save(data, {});  // nothing on the decks: nothing to remember
  CHECK(sr::take(data).empty());

  std::ofstream(dir / "session.decks") << "not a record\n\x01\x02";
  CHECK(sr::take(data).empty());

  std::filesystem::remove_all(dir, ec);
  std::puts("test_session_record: ok");
  return 0;
}
