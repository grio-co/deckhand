#include "deckhand/video/frame.hpp"

namespace deckhand::video {

FramePtr make_solid_frame(int width, int height, std::uint8_t b, std::uint8_t g, std::uint8_t r, double time) {
  auto f = std::make_shared<Frame>();
  f->width = width > 0 ? width : 0;
  f->height = height > 0 ? height : 0;
  f->time = time;
  f->bgra.resize(static_cast<std::size_t>(f->width) * f->height * 4);
  for (std::size_t i = 0; i + 3 < f->bgra.size(); i += 4) {
    f->bgra[i] = b;
    f->bgra[i + 1] = g;
    f->bgra[i + 2] = r;
    f->bgra[i + 3] = 255;
  }
  return f;
}

}  // namespace deckhand::video
