// The deck record of a run: round trip with each deck's position, taken once, a damaged file ignored, the older format
// without positions still read; when it is worth writing again; and the record of what was on screen (session_view.hpp).
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "../src/app/session_record.hpp"
#include "../src/app/session_view.hpp"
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

  // where each deck stood comes back with it, to the millisecond
  const std::vector<sr::Deck> placed = {{0, 12, 93500.0}, {2, 7, 0.0}, {3, 44, 1.0}};
  sr::save(data, placed);
  CHECK(sr::take(data) == placed);
  // a record written before positions were kept: the decks, with no position
  std::ofstream(dir / "session.decks") << "0 12\n1 7\n";
  CHECK(sr::take(data) == two);
  // a position that makes no sense is dropped, the deck is kept
  std::ofstream(dir / "session.decks") << "0 12 -40\n1 7 nonsense\n";
  CHECK(sr::take(data) == two);

  // written at once when the decks hold something else, and only every few seconds for a deck that moved on
  const std::vector<sr::Deck> a = {{0, 12, 1000.0}, {1, 7, 0.0}};
  CHECK(!sr::worth_saving(a, a, 60.0));                               // nothing moved: never
  CHECK(sr::worth_saving(a, {{0, 12, 1000.0}}, 0.0));                 // a deck emptied
  CHECK(sr::worth_saving(a, {{0, 13, 1000.0}, {1, 7, 0.0}}, 0.0));    // another track
  CHECK(sr::worth_saving(a, {{0, 12, 1000.0}, {2, 7, 0.0}}, 0.0));    // another deck
  CHECK(!sr::worth_saving(a, {{0, 12, 9000.0}, {1, 7, 0.0}}, 1.0));   // playing, written a second ago
  CHECK(sr::worth_saving(a, {{0, 12, 9000.0}, {1, 7, 0.0}}, 5.0));    // playing, five seconds on
  CHECK(!sr::worth_saving(a, {{0, 12, 1400.0}, {1, 7, 0.0}}, 60.0));  // less than a second further
  CHECK(sr::worth_saving({}, a, 0.0));
  CHECK(!sr::worth_saving({}, {}, 60.0));

  // what was on screen: the selected track and each deck's pad mode
  using deckhand::SessionView;
  SessionView view;
  view.selected_track = 4711;
  view.pad_mode = {0, 3, 1, 2};
  CHECK(deckhand::encode_session_view(view) == "4711|0,3,1,2");
  CHECK(deckhand::decode_session_view("4711|0,3,1,2", 4, 3) == view);
  CHECK(deckhand::decode_session_view("", 4, 3) == SessionView{});          // never saved
  CHECK(deckhand::decode_session_view("rubbish", 4, 3) == SessionView{});
  CHECK(deckhand::decode_session_view("x|1,1", 4, 3) == SessionView{});
  CHECK(deckhand::decode_session_view("-5|", 4, 3) == SessionView{});       // no track selected, no modes
  // a controller's own mode, or anything else out of range, comes back as hot cue; decks that do not exist are left out
  const SessionView odd = deckhand::decode_session_view("9|7,-1,q,2,3,3", 4, 3);
  CHECK(odd.selected_track == 9);
  CHECK((odd.pad_mode == std::vector<int>{0, 0, 0, 2}));

  std::filesystem::remove_all(dir, ec);
  std::puts("test_session_record: ok");
  return 0;
}
