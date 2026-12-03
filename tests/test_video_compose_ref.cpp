// Bit-exactness check of the optimised compositor (src/video/compositor.cpp) against the original straightforward
// implementation, kept here verbatim as a reference (namespace ref), over random pictures, sizes, faders and every
// transition, with the result sizes both equal to and different from the output size.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <memory>

#include "check.hpp"
#include "deckhand/video/compositor.hpp"

using namespace deckhand::video;

namespace ref {
using namespace deckhand::video;
namespace {

int q256(double v) {  // 0..1 -> 0..256
  if (!(v > 0)) return 0;
  if (v >= 1) return 256;
  return static_cast<int>(v * 256.0 + 0.5);
}

}  // namespace

FramePtr fit_frame_ref(const FramePtr& src, int W, int H) {
  if (W <= 0 || H <= 0) return nullptr;
  if (!src || !src->valid()) return nullptr;
  if (src->width == W && src->height == H) return src;
  const int w = src->width, h = src->height;
  auto out = std::make_shared<Frame>();
  out->width = W;
  out->height = H;
  out->time = src->time;
  out->bgra.assign(static_cast<std::size_t>(W) * H * 4, 0);
  for (std::size_t i = 3; i < out->bgra.size(); i += 4) out->bgra[i] = 255;
  int dw, dh;
  if (static_cast<std::int64_t>(W) * h <= static_cast<std::int64_t>(H) * w) {
    dw = W;
    dh = static_cast<int>((static_cast<std::int64_t>(h) * W + w / 2) / w);
  } else {
    dh = H;
    dw = static_cast<int>((static_cast<std::int64_t>(w) * H + h / 2) / h);
  }
  dw = std::clamp(dw, 1, W);
  dh = std::clamp(dh, 1, H);
  const int dx = (W - dw) / 2, dy = (H - dh) / 2;
  // 16.16 source coordinates of each destination pixel centre; computed once per column and row.
  std::vector<std::int32_t> xs(dw), ys(dh);
  auto coord = [](int d, int dn, int sn) {
    std::int64_t c = ((static_cast<std::int64_t>(2 * d + 1) * sn * 65536) / (2 * static_cast<std::int64_t>(dn))) - 32768;
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(c, 0, static_cast<std::int64_t>(sn - 1) * 65536));
  };
  for (int x = 0; x < dw; ++x) xs[x] = coord(x, dw, w);
  for (int y = 0; y < dh; ++y) ys[y] = coord(y, dh, h);
  for (int y = 0; y < dh; ++y) {
    const int y0 = ys[y] >> 16, y1 = std::min(y0 + 1, h - 1), fy = (ys[y] >> 8) & 255;
    for (int x = 0; x < dw; ++x) {
      const int x0 = xs[x] >> 16, x1 = std::min(x0 + 1, w - 1), fx = (xs[x] >> 8) & 255;
      const std::uint8_t* p00 = src->px(x0, y0);
      const std::uint8_t* p10 = src->px(x1, y0);
      const std::uint8_t* p01 = src->px(x0, y1);
      const std::uint8_t* p11 = src->px(x1, y1);
      std::uint8_t* d = out->px(dx + x, dy + y);
      for (int c = 0; c < 3; ++c) {
        const int top = p00[c] * (256 - fx) + p10[c] * fx;
        const int bot = p01[c] * (256 - fx) + p11[c] * fx;
        d[c] = static_cast<std::uint8_t>((top * (256 - fy) + bot * fy + 32768) >> 16);
      }
      d[3] = 255;
    }
  }
  return out;
}

namespace {

// Sum of the faded layers on one side (indices a and b), clamped. Null when nothing is visible.
FramePtr side_image_ref(const std::array<Layer, 4>& L, int a, int b, int W, int H) {
  FramePtr img[2];
  int fad[2];
  int n = 0;
  for (int idx : {a, b}) {
    const int f = q256(L[idx].fader);
    if (!L[idx].frame || f == 0) continue;
    FramePtr fit = fit_frame_ref(L[idx].frame, W, H);
    if (!fit) continue;
    img[n] = std::move(fit);
    fad[n] = f;
    ++n;
  }
  if (n == 0) return nullptr;
  if (n == 1 && fad[0] == 256) return img[0];
  auto out = std::make_shared<Frame>();
  out->width = W;
  out->height = H;
  out->bgra.assign(static_cast<std::size_t>(W) * H * 4, 0);
  for (std::size_t i = 0; i < out->bgra.size(); ++i) {
    if ((i & 3) == 3) {
      out->bgra[i] = 255;
      continue;
    }
    int v = 0;
    for (int k = 0; k < n; ++k) v += (img[k]->bgra[i] * fad[k] + 128) >> 8;
    out->bgra[i] = static_cast<std::uint8_t>(std::min(v, 255));
  }
  return out;
}

}  // namespace

FramePtr compose_ref(const std::array<Layer, 4>& layers, const CompositeSettings& s) {
  const int W = std::max(1, s.width), H = std::max(1, s.height);
  FramePtr left = side_image_ref(layers, 0, 2, W, H);
  FramePtr right = side_image_ref(layers, 1, 3, W, H);
  const int xi = q256(s.crossfader);
  if (!left && !right) return make_black_frame(W, H);
  switch (s.transition) {
    case Transition::Cut: {
      FramePtr pick = xi < 128 ? left : right;
      return pick ? pick : make_black_frame(W, H);
    }
    default: break;
  }
  auto out = std::make_shared<Frame>();
  out->width = W;
  out->height = H;
  const std::size_t n = static_cast<std::size_t>(W) * H;
  out->bgra.assign(n * 4, 255);
  const std::uint8_t* lp = left ? left->bgra.data() : nullptr;
  const std::uint8_t* rp = right ? right->bgra.data() : nullptr;
  auto at = [](const std::uint8_t* p, std::size_t i) -> int { return p ? p[i] : 0; };
  if (s.transition == Transition::Fade || s.transition == Transition::Additive) {
    int wl, wr;
    if (s.transition == Transition::Fade) {
      wl = 256 - xi;
      wr = xi;
    } else {
      wl = std::min(256, 2 * (256 - xi));
      wr = std::min(256, 2 * xi);
    }
    for (std::size_t px = 0; px < n; ++px) {
      for (int c = 0; c < 3; ++c) {
        const std::size_t i = px * 4 + c;
        out->bgra[i] = static_cast<std::uint8_t>(std::min(255, (at(lp, i) * wl + at(rp, i) * wr + 128) >> 8));
      }
    }
  } else {  // LumaKey
    constexpr int kSoft = 16;
    const int thr = ((256 - xi) * (255 + kSoft)) / 256 - kSoft;
    for (std::size_t px = 0; px < n; ++px) {
      const std::size_t i = px * 4;
      const int luma = (29 * at(rp, i) + 150 * at(rp, i + 1) + 77 * at(rp, i + 2) + 128) >> 8;
      const int a = std::clamp(((luma - thr) * 256) / kSoft, 0, 256);
      for (int c = 0; c < 3; ++c)
        out->bgra[i + c] = static_cast<std::uint8_t>((at(lp, i + c) * (256 - a) + at(rp, i + c) * a + 128) >> 8);
    }
  }
  return out;
}

}  // namespace ref

namespace {
unsigned g_seed = 12345;
unsigned rnd() { g_seed = g_seed * 1664525u + 1013904223u; return g_seed >> 8; }

FramePtr noise(int w, int h) {
  auto f = std::make_shared<Frame>();
  f->width = w;
  f->height = h;
  f->bgra.resize(static_cast<std::size_t>(w) * h * 4);
  for (auto& b : f->bgra) b = static_cast<std::uint8_t>(rnd());
  return f;
}

bool same_pixels(const FramePtr& a, const FramePtr& b) {
  if (!a || !b) return a == b;
  return a->width == b->width && a->height == b->height && a->bgra == b->bgra;
}
}  // namespace

int main() {
  struct Sz { int w, h; };
  const Sz outs[] = {{1, 1}, {7, 5}, {64, 36}, {320, 180}, {301, 177}, {640, 360}};
  const Sz srcs[] = {{1, 1}, {3, 2}, {64, 36}, {100, 100}, {37, 90}, {320, 180}, {800, 450}};
  int cases = 0;
  for (const Sz& o : outs) {
    for (int round = 0; round < 6; ++round) {
      std::array<Layer, 4> L{};
      for (int i = 0; i < 4; ++i) {
        const unsigned pick = rnd() % 8;
        if (pick == 0) continue;  // empty deck
        const Sz& s = (pick == 1) ? o : srcs[rnd() % 7];
        L[i].frame = noise(s.w, s.h);
        L[i].fader = (rnd() % 5 == 0) ? 1.0 : (rnd() % 11 == 0 ? 0.0 : (rnd() % 1000) / 999.0);
      }
      for (Transition t : {Transition::Cut, Transition::Fade, Transition::Additive, Transition::LumaKey}) {
        for (double x : {0.0, 0.1, 0.37, 0.49, 0.5, 0.74, 1.0}) {
          CompositeSettings cs;
          cs.width = o.w;
          cs.height = o.h;
          cs.transition = t;
          cs.crossfader = x;
          FramePtr a = compose(L, cs), b = ref::compose_ref(L, cs);
          if (!same_pixels(a, b)) std::printf("MISMATCH out %dx%d transition %s x %.2f round %d\n", o.w, o.h, transition_name(t), x, round);
          CHECK(same_pixels(a, b));
          ++cases;
        }
      }
    }
  }
  // fit_frame itself, including the time stamp it carries
  for (const Sz& o : outs)
    for (const Sz& s : srcs) {
      FramePtr src = noise(s.w, s.h);
      FramePtr a = fit_frame(src, o.w, o.h), b = ref::fit_frame_ref(src, o.w, o.h);
      CHECK(same_pixels(a, b));
    }
  std::printf("test_video_compose_ref: ok (%d compositions)\n", cases);
  return 0;
}
