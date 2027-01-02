// What is on the decks and where each one stands, kept in the data folder while DeckHand runs. At start the decks are
// loaded again, paused where they were: always after a run that ended without closing (a crash, a power cut, a force
// quit), and after a proper close when the user wants that (setting session.restore_decks, on unless "0").
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace deckhand::session_record {

struct Deck {
  int deck = 0;
  std::int64_t track_id = 0;
  double position_ms = 0;  // where the deck stood; 0 = not known (the track's load cue is used)
  bool operator==(const Deck&) const = default;
};

// True when `now` should replace the record `saved`, written `seconds_since` ago: at once when a deck was loaded, emptied
// or given another track, and no more often than every few seconds for a deck that only moved on.
bool worth_saving(const std::vector<Deck>& saved, const std::vector<Deck>& now, double seconds_since);

// Writes atomically; an empty list removes the record.
void save(const std::string& data_dir, const std::vector<Deck>& decks);
// The record of the last run, and forgets it: a track that crashes the program on loading is tried once, not forever.
std::vector<Deck> take(const std::string& data_dir);
void remove(const std::string& data_dir);
// A marker that lives from start to a proper close, whatever is on the decks. mark_running puts it there and returns true
// when the one of an earlier run is still there (that run did not close properly).
bool mark_running(const std::string& data_dir);
void mark_closed(const std::string& data_dir);
// A phone or tablet ends a process that is in the background without telling it, and that is not a crash. True when a
// run counts as closed for now: it is off the screen and no deck plays (a playing deck keeps the process alive).
bool at_rest(bool background, bool playing);
// Going to rest: the decks as they stand now, then the marker off. Coming back is mark_running.
void rest(const std::string& data_dir, const std::vector<Deck>& decks);

}  // namespace deckhand::session_record
