#pragma once
// Maps a deck's audio position to a clip time, and keeps the deck's video slot following it.
#include <cstdint>
#include <memory>
#include <string>

#include "deckhand/video/source.hpp"

namespace deckhand::video {

struct ClipMapping {
  double offset = 0;  // clip time 0 sits at this track time (seconds); positive delays the clip
  bool loop = true;   // clip shorter than the track: loop it (true) or hold its last frame (false)
};

struct MappedTime {
  double time = 0;           // clip time to show
  bool before_start = false; // track time is before the clip starts: first frame held
  bool past_end = false;     // clip ended: looped around or held
};

// Pure mapping. clip_duration <= 0 (a still) always maps to 0.
MappedTime map_clip_time(double track_time, const ClipMapping& m, double clip_duration);

// What the app tells the video side about one deck on each tick.
struct DeckVideoState {
  bool has_track = false;
  std::int64_t track_id = 0;
  double track_time = 0;   // seconds into the track
  double rate = 1;         // playback rate (1 = normal), always >= 0
  bool reverse = false;
  bool paused = true;
  double fader = 1;        // per-deck video fader 0..1
};

// One deck's slot: owns the source and follows the deck.
class VideoSlot {
 public:
  void load(std::unique_ptr<FrameSource> src, const ClipMapping& m);
  void unload();
  bool loaded() const { return src_ != nullptr; }
  void set_mapping(const ClipMapping& m) { map_ = m; }
  const ClipMapping& mapping() const { return map_; }
  const ClipInfo* info() const { return src_ ? &src_->info() : nullptr; }
  FrameSource* source() { return src_.get(); }

  // `now` is a monotonic clock in seconds supplied by the caller. Returns the frame to show (the previous one when the
  // source has nothing newer yet), null when nothing is loaded or nothing has arrived.
  FramePtr update(const DeckVideoState& s, double now);

  double clip_time() const { return clip_time_; }
  double velocity() const { return velocity_; }   // clip seconds per real second, signed
  bool jumped() const { return jumped_; }         // the last update detected a seek
  static constexpr double kJumpThreshold = 0.25;  // seconds of unexplained movement

 private:
  std::unique_ptr<FrameSource> src_;
  ClipMapping map_;
  FramePtr last_;
  double clip_time_ = 0, velocity_ = 0;
  bool jumped_ = false;
  bool have_prev_ = false;
  double prev_track_ = 0, prev_now_ = 0, prev_signed_rate_ = 0;
};

}  // namespace deckhand::video
