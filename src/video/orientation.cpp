#include "deckhand/video/orientation.hpp"

#include <cmath>
#include <cstring>

namespace deckhand::video {

Orientation compose(const Orientation& f, const Orientation& s) {
  // row-vector convention: p' = p * F, then p'' = p' * S
  return Orientation{f.a * s.a + f.b * s.c, f.a * s.b + f.b * s.d, f.c * s.a + f.d * s.c, f.c * s.b + f.d * s.d};
}

Orientation make_orientation(double clockwise_degrees, bool mirror) {
  long q = std::isfinite(clockwise_degrees) ? std::lround(clockwise_degrees / 90.0) : 0;
  q = ((q % 4) + 4) % 4;
  Orientation o = mirror ? Orientation{-1, 0, 0, 1} : Orientation{};
  const Orientation quarter{0, 1, -1, 0};
  for (long i = 0; i < q; ++i) o = compose(o, quarter);
  return o;
}

Orientation orientation_from_matrix(double a, double b, double c, double d) {
  const double v[4] = {a, b, c, d};
  int r[4];
  for (int i = 0; i < 4; ++i) {
    if (!std::isfinite(v[i])) return {};
    const double n = std::round(v[i]);
    // tolerate the rounding of 16.16 fixed-point matrices
    r[i] = (std::fabs(v[i] - n) < 0.05 && std::fabs(n) <= 1.0) ? static_cast<int>(n) : 99;
  }
  if (r[0] == 99 || r[1] == 99 || r[2] == 99 || r[3] == 99) return {};
  const int det = r[0] * r[3] - r[1] * r[2];
  if (det != 1 && det != -1) return {};
  // reject shears: each row must have a single non-zero entry
  if ((r[0] != 0 && r[1] != 0) || (r[2] != 0 && r[3] != 0)) return {};
  return Orientation{r[0], r[1], r[2], r[3]};
}

Orientation orientation_from_exif(int tag) {
  switch (tag) {
    case 2: return {-1, 0, 0, 1};
    case 3: return {-1, 0, 0, -1};
    case 4: return {1, 0, 0, -1};
    case 5: return {0, 1, 1, 0};
    case 6: return {0, 1, -1, 0};
    case 7: return {0, -1, -1, 0};
    case 8: return {0, -1, 1, 0};
    default: return {};
  }
}

void orient_pixels(const std::uint8_t* src, int w, int h, std::size_t stride, const Orientation& o, Frame* out) {
  int ow = 0, oh = 0;
  oriented_size(o, w, h, &ow, &oh);
  out->width = ow;
  out->height = oh;
  out->bgra.resize(static_cast<std::size_t>(ow) * oh * 4);
  std::uint8_t* dst = out->bgra.data();
  if (o.identity()) {
    for (int y = 0; y < h; ++y)
      std::memcpy(dst + static_cast<std::size_t>(y) * w * 4, src + static_cast<std::size_t>(y) * stride, static_cast<std::size_t>(w) * 4);
    return;
  }
  // Offsets that move the transformed rectangle back to the origin.
  const int tx = (o.a < 0 ? w - 1 : 0) + (o.c < 0 ? h - 1 : 0);
  const int ty = (o.b < 0 ? w - 1 : 0) + (o.d < 0 ? h - 1 : 0);
  for (int y = 0; y < h; ++y) {
    const std::uint8_t* s = src + static_cast<std::size_t>(y) * stride;
    // destination of pixel (x, y) is (a*x + c*y + tx, b*x + d*y + ty): step per x is (a, b)
    std::ptrdiff_t dx = static_cast<std::ptrdiff_t>(o.c) * y + tx;
    std::ptrdiff_t dy = static_cast<std::ptrdiff_t>(o.d) * y + ty;
    const std::ptrdiff_t step = (static_cast<std::ptrdiff_t>(o.b) * ow + o.a) * 4;
    std::uint8_t* d = dst + (dy * ow + dx) * 4;
    for (int x = 0; x < w; ++x, d += step) std::memcpy(d, s + static_cast<std::size_t>(x) * 4, 4);
  }
}

Frame orient_frame(const Frame& f, const Orientation& o) {
  Frame r;
  r.time = f.time;
  if (f.width > 0 && f.height > 0 && f.bgra.size() == static_cast<std::size_t>(f.width) * f.height * 4)
    orient_pixels(f.bgra.data(), f.width, f.height, static_cast<std::size_t>(f.width) * 4, o, &r);
  return r;
}

}  // namespace deckhand::video
