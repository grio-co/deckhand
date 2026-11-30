#pragma once
// A decoded video frame on the CPU: packed 8-bit pixels in B, G, R, A byte order (the layout the macOS decoder and the
// output window use natively). Frames are immutable once published: share them through FramePtr.
#include <cstdint>
#include <memory>
#include <vector>

namespace deckhand::video {

struct Frame {
  int width = 0;
  int height = 0;
  double time = 0;                  // presentation time in the clip, seconds (0 for stills)
  std::vector<std::uint8_t> bgra;   // width * height * 4, tightly packed, rows top to bottom

  bool valid() const { return width > 0 && height > 0 && bgra.size() == static_cast<std::size_t>(width) * height * 4; }
  const std::uint8_t* px(int x, int y) const { return bgra.data() + (static_cast<std::size_t>(y) * width + x) * 4; }
  std::uint8_t* px(int x, int y) { return bgra.data() + (static_cast<std::size_t>(y) * width + x) * 4; }
};
using FramePtr = std::shared_ptr<const Frame>;

// Opaque frame filled with one colour.
FramePtr make_solid_frame(int width, int height, std::uint8_t b, std::uint8_t g, std::uint8_t r, double time = 0);
inline FramePtr make_black_frame(int width, int height) { return make_solid_frame(width, height, 0, 0, 0); }

}  // namespace deckhand::video
