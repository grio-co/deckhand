#pragma once
// The facade the app calls: clips on decks, the link table, settings, and one tick per UI frame that returns the latest
// output picture. Not thread safe: call it from one thread (the UI/timer thread).
#include <array>
#include <functional>
#include <memory>
#include <string>

#include "deckhand/video/compositor.hpp"
#include "deckhand/video/link_table.hpp"
#include "deckhand/video/mapping.hpp"

namespace deckhand::video {

constexpr int kVideoDecks = 4;

struct VideoSettings {
  bool enabled = false;
  int width = 1280;
  int height = 720;
  Transition transition = Transition::Fade;
  bool follow_audio_crossfader = true;
  double crossfader = 0.5;  // used when follow_audio_crossfader is false
};

struct TickInput {
  std::array<DeckVideoState, kVideoDecks> decks;
  double audio_crossfader = 0.5;  // 0 = left .. 1 = right
  double now = 0;                 // monotonic seconds
};

struct VideoOutput {
  FramePtr frame;                 // null until the first tick with video enabled
  std::uint64_t generation = 0;   // changes whenever the picture changes
};

class VideoMixer {
 public:
  using SourceFactory = std::function<std::unique_ptr<FrameSource>(const std::string& path, std::string* error)>;
  VideoMixer();                                  // real files: stills and (where available) decoded video
  explicit VideoMixer(SourceFactory factory);    // tests

  // Clips
  bool load_clip(int deck, const std::string& path, std::string* error = nullptr, const ClipMapping& m = {});
  void unload_clip(int deck);
  bool has_clip(int deck) const;
  std::string clip_path(int deck) const;
  const ClipInfo* clip_info(int deck) const;
  ClipMapping clip_mapping(int deck) const;                    // offset and loop of the deck's clip
  void set_clip_mapping(int deck, const ClipMapping& m);       // takes effect on the next tick

  // Links. set_link stores track -> clip; it does not load anything.
  LinkTable& links() { return links_; }
  const LinkTable& links() const { return links_; }
  void set_link(std::int64_t track_id, const std::string& path, const ClipMapping& m = {}) { links_.set(track_id, path, m); }
  bool remove_link(std::int64_t track_id) { return links_.remove(track_id); }
  // A track went onto a deck: loads its linked clip, or unloads the deck's clip when it has none. Returns true when a
  // linked clip is now loaded. Only acts while settings().enabled.
  bool on_track_loaded(int deck, std::int64_t track_id, std::string* error = nullptr);

  void set_settings(const VideoSettings& s);
  const VideoSettings& settings() const { return settings_; }

  // Advances every slot and returns the output. While disabled: no work, the previous output is returned unchanged.
  VideoOutput tick(const TickInput& in);
  VideoOutput latest() const { return out_; }

 private:
  struct Key {
    std::array<FramePtr, kVideoDecks> frames{};  // held, so a freed frame's address can never look unchanged
    std::array<int, kVideoDecks> faders{};
    int x = 0;
    int w = 0, h = 0;
    Transition tr = Transition::Fade;
    bool valid = false;
  };
  SourceFactory factory_;
  std::array<VideoSlot, kVideoDecks> slots_;
  std::array<std::string, kVideoDecks> paths_;
  LinkTable links_;
  VideoSettings settings_;
  VideoOutput out_;
  Key key_;
};

}  // namespace deckhand::video
