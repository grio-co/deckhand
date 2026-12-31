// What is on the decks, kept in the data folder while DeckHand runs and removed when it closes properly. Finding it at
// start means the last run ended without closing (a crash, a power cut, a force quit), and the decks are loaded again.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace deckhand::session_record {

struct Deck {
  int deck = 0;
  std::int64_t track_id = 0;
  bool operator==(const Deck&) const = default;
};

// Writes atomically; an empty list removes the record.
void save(const std::string& data_dir, const std::vector<Deck>& decks);
// The record of the last run, and forgets it: a track that crashes the program on loading is tried once, not forever.
std::vector<Deck> take(const std::string& data_dir);
void remove(const std::string& data_dir);
// A marker that lives from start to a proper close, whatever is on the decks. mark_running puts it there and returns true
// when the one of an earlier run is still there (that run did not close properly).
bool mark_running(const std::string& data_dir);
void mark_closed(const std::string& data_dir);

}  // namespace deckhand::session_record
