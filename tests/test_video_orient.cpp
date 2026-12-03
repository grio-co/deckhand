// Orientation helper (video rotation metadata, EXIF): all eight orientations against a naive reference built from two plain
// operations, odd sizes, padded rows, container matrices, EXIF tags. Pure C++, runs on every platform.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "check.hpp"
#include "deckhand/video/orientation.hpp"

using namespace deckhand::video;

namespace {

Frame make(int w, int h) {
  Frame f;
  f.width = w;
  f.height = h;
  f.time = 1.5;
  f.bgra.resize(static_cast<std::size_t>(w) * h * 4);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      std::uint8_t* p = f.px(x, y);
      p[0] = static_cast<std::uint8_t>(x * 7 + 1);
      p[1] = static_cast<std::uint8_t>(y * 11 + 2);
      p[2] = static_cast<std::uint8_t>(x * 3 + y * 5 + 3);
      p[3] = 255;
    }
  return f;
}

// Plain reference operations.
Frame cw90(const Frame& s) {
  Frame d;
  d.width = s.height;
  d.height = s.width;
  d.bgra.resize(s.bgra.size());
  for (int y = 0; y < s.height; ++y)
    for (int x = 0; x < s.width; ++x)
      for (int c = 0; c < 4; ++c) d.px(s.height - 1 - y, x)[c] = s.px(x, y)[c];
  return d;
}
Frame mirror_lr(const Frame& s) {
  Frame d = s;
  for (int y = 0; y < s.height; ++y)
    for (int x = 0; x < s.width; ++x)
      for (int c = 0; c < 4; ++c) d.px(s.width - 1 - x, y)[c] = s.px(x, y)[c];
  return d;
}
Frame reference(const Frame& s, int quarters, bool mirror) {
  Frame f = mirror ? mirror_lr(s) : s;
  for (int i = 0; i < quarters; ++i) f = cw90(f);
  return f;
}
bool same(const Frame& a, const Frame& b) { return a.width == b.width && a.height == b.height && a.bgra == b.bgra; }

}  // namespace

int main() {
  const int sizes[][2] = {{1, 1}, {3, 2}, {2, 3}, {5, 3}, {7, 1}, {1, 6}, {17, 9}, {64, 36}};
  for (const auto& sz : sizes) {
    const Frame src = make(sz[0], sz[1]);
    for (int mirror = 0; mirror < 2; ++mirror)
      for (int q = 0; q < 4; ++q) {
        const Orientation o = make_orientation(q * 90.0, mirror != 0);
        const Frame got = orient_frame(src, o);
        CHECK(same(got, reference(src, q, mirror != 0)));
        CHECK(got.time == 1.5);
        int ow = 0, oh = 0;
        oriented_size(o, sz[0], sz[1], &ow, &oh);
        CHECK(ow == got.width && oh == got.height);
        CHECK(o.swaps_axes() == (q % 2 == 1));
      }
  }
  // Four quarter turns are the identity; negative and large angles wrap; odd angles round to the nearest quarter.
  CHECK(make_orientation(360).identity() && make_orientation(0).identity());
  CHECK(make_orientation(-90) == make_orientation(270) && make_orientation(450) == make_orientation(90));
  CHECK(make_orientation(80) == make_orientation(90) && make_orientation(-10).identity());
  CHECK(make_orientation(90, true) != make_orientation(90, false));
  CHECK(compose(make_orientation(90), make_orientation(90)) == make_orientation(180));
  CHECK(compose(make_orientation(90), make_orientation(270)).identity());
  // Padded source rows (stride larger than the row) are honoured and the padding never leaks into the result.
  {
    const Frame s = make(5, 3);
    std::vector<std::uint8_t> padded(static_cast<std::size_t>(5 * 4 + 12) * 3, 0xEE);
    for (int y = 0; y < 3; ++y) std::copy(s.px(0, y), s.px(0, y) + 20, padded.begin() + static_cast<std::size_t>(y) * 32);
    Frame got;
    orient_pixels(padded.data(), 5, 3, 32, make_orientation(90), &got);
    CHECK(same(got, reference(s, 1, false)));
  }
  // Container matrices (QuickTime/CGAffineTransform/FFmpeg convention)
  CHECK(orientation_from_matrix(1, 0, 0, 1).identity());
  CHECK(orientation_from_matrix(0, 1, -1, 0) == make_orientation(90));      // portrait phone video
  CHECK(orientation_from_matrix(-1, 0, 0, -1) == make_orientation(180));
  CHECK(orientation_from_matrix(0, -1, 1, 0) == make_orientation(270));
  CHECK(orientation_from_matrix(-1, 0, 0, 1) == make_orientation(0, true));  // horizontal flip
  CHECK(orientation_from_matrix(1, 0, 0, -1) == make_orientation(180, true));  // vertical flip
  CHECK(orientation_from_matrix(0.0001, 1.0002, -0.9999, 0) == make_orientation(90));  // fixed-point rounding
  CHECK(orientation_from_matrix(0.7071, 0.7071, -0.7071, 0.7071).identity());          // 45 degrees: not supported
  CHECK(orientation_from_matrix(1, 1, 0, 1).identity());                               // shear
  CHECK(orientation_from_matrix(0, 0, 0, 0).identity());
  CHECK(orientation_from_matrix(2, 0, 0, 2).identity());
  // EXIF: tag, expected upright result of a 3x2 stored picture
  {
    const Frame s = make(3, 2);
    CHECK(orientation_from_exif(0).identity() && orientation_from_exif(1).identity() && orientation_from_exif(9).identity());
    CHECK(same(orient_frame(s, orientation_from_exif(2)), reference(s, 0, true)));
    CHECK(same(orient_frame(s, orientation_from_exif(3)), reference(s, 2, false)));
    CHECK(same(orient_frame(s, orientation_from_exif(4)), reference(s, 2, true)));   // vertical mirror
    CHECK(same(orient_frame(s, orientation_from_exif(5)), reference(s, 3, true)));   // transpose
    CHECK(same(orient_frame(s, orientation_from_exif(6)), reference(s, 1, false)));
    CHECK(same(orient_frame(s, orientation_from_exif(7)), reference(s, 1, true)));   // transverse
    CHECK(same(orient_frame(s, orientation_from_exif(8)), reference(s, 3, false)));
  }
  // An invalid frame gives an empty one
  {
    Frame bad;
    bad.width = 4;
    bad.height = 4;
    CHECK(orient_frame(bad, make_orientation(90)).width == 0);
  }
  std::puts("test_video_orient: ok");
  return 0;
}
