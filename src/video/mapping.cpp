#include "deckhand/video/mapping.hpp"

#include <algorithm>
#include <cmath>

namespace deckhand::video {

MappedTime map_clip_time(double track_time, const ClipMapping& m, double clip_duration) {
  MappedTime r;
  if (clip_duration <= 0) return r;  // still
  const double t = track_time - m.offset;
  if (t < 0) {
    r.before_start = true;
    return r;
  }
  if (t >= clip_duration) {
    r.past_end = true;
    r.time = m.loop ? std::fmod(t, clip_duration) : std::max(0.0, clip_duration - 1e-6);
    return r;
  }
  r.time = t;
  return r;
}

void VideoSlot::load(std::unique_ptr<FrameSource> src, const ClipMapping& m) {
  src_ = std::move(src);
  map_ = m;
  last_.reset();
  have_prev_ = false;
  clip_time_ = velocity_ = 0;
  jumped_ = false;
}

void VideoSlot::unload() {
  src_.reset();
  last_.reset();
  have_prev_ = false;
}

FramePtr VideoSlot::update(const DeckVideoState& s, double now) {
  if (!src_) return nullptr;
  const double signed_rate = s.paused ? 0.0 : (s.reverse ? -s.rate : s.rate);
  jumped_ = !have_prev_;
  if (have_prev_) {
    const double expected = prev_track_ + prev_signed_rate_ * (now - prev_now_);
    if (std::fabs(s.track_time - expected) > kJumpThreshold) jumped_ = true;
  }
  have_prev_ = true;
  prev_track_ = s.track_time;
  prev_now_ = now;
  prev_signed_rate_ = signed_rate;

  clip_time_ = map_clip_time(s.track_time, map_, src_->info().duration).time;
  // Past the end a held clip stands still; a looped or running clip moves with the track.
  velocity_ = signed_rate;
  FramePtr f = src_->frame_at(clip_time_, velocity_, jumped_);
  if (f) last_ = f;
  return last_;
}

}  // namespace deckhand::video
