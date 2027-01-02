#pragma once
// EXPERIMENTAL base for streaming services (see docs/EXPERIMENTAL.md). Interface only: DeckHand ships no provider,
// makes no network calls and holds no keys. A real provider needs that vendor's API agreement first (access, terms for
// DJ playback, caching and recording) and must be switched on by the user.
#include <string>
#include <vector>

namespace deckhand {

struct StreamingTrack {
  std::string id, title, artist;  // id is the service's own
  int duration_ms = 0;
};

class StreamingProvider {
 public:
  virtual ~StreamingProvider() = default;
  virtual std::string name() const = 0;
  virtual bool signed_in() const = 0;
  // Both return false and set `error` on failure. open() gives a local file or stream URL the decks may play.
  virtual bool search(const std::string& query, std::vector<StreamingTrack>& out, std::string& error) = 0;
  virtual bool open(const std::string& track_id, std::string& url, std::string& error) = 0;
};

inline constexpr bool kStreamingEnabled = false;

}  // namespace deckhand
