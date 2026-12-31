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

}  // namespace deckhand::session_record
