#pragma once
// Frame sources: where a deck's video slot gets pictures from. frame_at never blocks: it returns the best frame it has
// for the clip time right now (possibly slightly stale, or null before the first frame is ready) and tells a background
// decoder where to read next.
#include <cstdint>
#include <memory>
#include <string>

#include "deckhand/video/frame.hpp"

namespace deckhand::video {

struct ClipInfo {
  std::string path;
  bool still = false;     // a single picture, no time axis
  double duration = 0;    // seconds; 0 for stills
  double fps = 0;
  int width = 0;
  int height = 0;
};

class FrameSource {
 public:
  virtual ~FrameSource() = default;
  virtual const ClipInfo& info() const = 0;
  // `t` clip time in seconds; `velocity` clip seconds per real second (negative = backwards, 0 = paused);
  // `jumped` true when the position was just moved (seek, cue, new load).
  virtual FramePtr frame_at(double t, double velocity, bool jumped) = 0;
  // Last decode error, empty when none. Safe to call from any thread.
  virtual std::string error() const { return {}; }
};

// Test source: every frame is a solid colour that encodes its frame number (see synthetic_frame_index), at `fps`.
class SyntheticSource final : public FrameSource {
 public:
  SyntheticSource(double duration, double fps, int width = 16, int height = 9);
  const ClipInfo& info() const override { return info_; }
  FramePtr frame_at(double t, double velocity, bool jumped) override;
  static std::uint32_t synthetic_frame_index(const Frame& f);  // 24 bits, read from the first pixel
  // What the last frame_at call was given.
  double last_time = 0;
  double last_velocity = 0;
  int calls = 0;
  int jump_calls = 0;

 private:
  ClipInfo info_;
  FramePtr cached_;
  std::int64_t cached_n_ = -1;
};

// One picture shown for any clip time.
class StillSource final : public FrameSource {
 public:
  StillSource(FramePtr picture, std::string path);
  const ClipInfo& info() const override { return info_; }
  FramePtr frame_at(double, double, bool) override { return pic_; }

 private:
  ClipInfo info_;
  FramePtr pic_;
};

// True for the picture extensions open_still accepts (case-insensitive): ppm everywhere; png, jpg, jpeg, bmp, gif, tif,
// tiff, heic on macOS.
bool is_still_path(const std::string& path);
// Decodes a picture file (binary PPM on every platform, the usual formats through ImageIO on macOS).
std::unique_ptr<FrameSource> open_still(const std::string& path, std::string* error);
// Opens a video file for decoding on its own thread. Where decoding is not available returns null and sets *error to
// "video decoding is not available on this platform yet".
std::unique_ptr<FrameSource> open_video_file(const std::string& path, std::string* error);
bool video_decoding_available();
// Still when is_still_path, else a video file.
std::unique_ptr<FrameSource> open_clip(const std::string& path, std::string* error);

}  // namespace deckhand::video
