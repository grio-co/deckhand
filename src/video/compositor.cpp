#include "deckhand/video/compositor.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#include "parallel.hpp"

namespace deckhand::video {

using detail::RowPool;

const char* transition_name(Transition t) {
  switch (t) {
    case Transition::Cut: return "cut";
    case Transition::Fade: return "fade";
    case Transition::Additive: return "additive";
    case Transition::LumaKey: return "lumakey";
  }
  return "fade";
}

bool parse_transition(const char* name, Transition* out) {
  if (!name) return false;
  for (Transition t : {Transition::Cut, Transition::Fade, Transition::Additive, Transition::LumaKey}) {
    if (std::strcmp(name, transition_name(t)) == 0) {
      *out = t;
      return true;
    }
  }
  return false;
}

// The maths is fixed-point and row-wise: every output byte is the same as the first, straightforward version computed
// (the tests pin those values). Rows are spread over a small persistent worker pool (parallel.hpp) for big frames, row
// buffers are per thread, tables are cached per size combination and output frames are recycled, so a steady stream of
// frames allocates nothing.
namespace {

int q256(double v) {  // 0..1 -> 0..256
  if (!(v > 0)) return 0;
  if (v >= 1) return 256;
  return static_cast<int>(v * 256.0 + 0.5);
}

// ---- aspect fit tables ------------------------------------------------------------------------------------------------
// Where a source picture lands in a W x H output and the bilinear taps of each destination column and row (16.16 source
// coordinates of the pixel centres, 8-bit weights).
struct FitTable {
  int sw = 0, sh = 0, W = 0, H = 0, dw = 0, dh = 0, dx = 0, dy = 0;
  std::vector<std::int32_t> x0, x1, y0, y1;
  std::vector<std::uint16_t> fx, fy;
};

std::shared_ptr<const FitTable> fit_table(int w, int h, int W, int H) {
  static std::mutex m;
  static std::vector<std::shared_ptr<const FitTable>> cache;
  std::lock_guard<std::mutex> lk(m);
  for (const auto& t : cache)
    if (t->sw == w && t->sh == h && t->W == W && t->H == H) return t;
  auto t = std::make_shared<FitTable>();
  t->sw = w;
  t->sh = h;
  t->W = W;
  t->H = H;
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
  t->dw = dw;
  t->dh = dh;
  t->dx = (W - dw) / 2;
  t->dy = (H - dh) / 2;
  auto coord = [](int d, int dn, int sn) {
    std::int64_t c = ((static_cast<std::int64_t>(2 * d + 1) * sn * 65536) / (2 * static_cast<std::int64_t>(dn))) - 32768;
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(c, 0, static_cast<std::int64_t>(sn - 1) * 65536));
  };
  t->x0.resize(dw);
  t->x1.resize(dw);
  t->fx.resize(dw);
  t->y0.resize(dh);
  t->y1.resize(dh);
  t->fy.resize(dh);
  for (int x = 0; x < dw; ++x) {
    const std::int32_t c = coord(x, dw, w);
    t->x0[x] = c >> 16;
    t->x1[x] = std::min((c >> 16) + 1, w - 1);
    t->fx[x] = static_cast<std::uint16_t>((c >> 8) & 255);
  }
  for (int y = 0; y < dh; ++y) {
    const std::int32_t c = coord(y, dh, h);
    t->y0[y] = c >> 16;
    t->y1[y] = std::min((c >> 16) + 1, h - 1);
    t->fy[y] = static_cast<std::uint16_t>((c >> 8) & 255);
  }
  if (cache.size() >= 12) cache.erase(cache.begin());
  cache.push_back(t);
  return t;
}

// One destination row (dw pixels, BGRA, alpha 255) of the scaled picture.
void scale_row(const Frame& src, const FitTable& t, int yy, std::uint8_t* dst) {
  const std::size_t stride = static_cast<std::size_t>(t.sw) * 4;
  const std::uint8_t* r0 = src.bgra.data() + static_cast<std::size_t>(t.y0[yy]) * stride;
  const std::uint8_t* r1 = src.bgra.data() + static_cast<std::size_t>(t.y1[yy]) * stride;
  const int fy = t.fy[yy], gy = 256 - fy;
  const std::int32_t* X0 = t.x0.data();
  const std::int32_t* X1 = t.x1.data();
  const std::uint16_t* FX = t.fx.data();
  for (int x = 0; x < t.dw; ++x) {
    const int fx = FX[x], gx = 256 - fx;
    const std::uint8_t* a = r0 + X0[x] * 4;
    const std::uint8_t* b = r0 + X1[x] * 4;
    const std::uint8_t* c = r1 + X0[x] * 4;
    const std::uint8_t* d = r1 + X1[x] * 4;
    std::uint8_t* o = dst + static_cast<std::size_t>(x) * 4;
    for (int k = 0; k < 3; ++k) {
      const int top = a[k] * gx + b[k] * fx;
      const int bot = c[k] * gx + d[k] * fx;
      o[k] = static_cast<std::uint8_t>((top * gy + bot * fy + 32768) >> 16);
    }
    o[3] = 255;
  }
}

constexpr std::int64_t kParallelMinPixels = 1 << 16;  // below this a frame is cheaper on the calling thread

template <class F>
void for_rows(int H, int W, F&& f) {
  using Ctx = std::remove_reference_t<F>;
  RowPool& pool = RowPool::instance();
  if (static_cast<std::int64_t>(W) * H < kParallelMinPixels || pool.threads() == 1) {
    f(0, H);
    return;
  }
  pool.run(
      H, std::max(4, H / (pool.threads() * 4)),
      [](void* c, int b, int e) { (*static_cast<Ctx*>(c))(b, e); }, &f);
}

// Forces the alpha byte of every pixel of a row to 255.
inline void set_alpha(std::uint8_t* row, int W) {
  constexpr std::uint32_t mask = std::endian::native == std::endian::little ? 0xFF000000u : 0x000000FFu;
  for (int i = 0; i < W; ++i) {
    std::uint32_t v;
    std::memcpy(&v, row + static_cast<std::size_t>(i) * 4, 4);
    v |= mask;
    std::memcpy(row + static_cast<std::size_t>(i) * 4, &v, 4);
  }
}

}  // namespace

FramePtr fit_frame(const FramePtr& src, int W, int H) {
  if (W <= 0 || H <= 0) return nullptr;
  if (!src || !src->valid()) return nullptr;
  if (src->width == W && src->height == H) return src;
  auto t = fit_table(src->width, src->height, W, H);
  auto out = std::make_shared<Frame>();
  out->width = W;
  out->height = H;
  out->time = src->time;
  out->bgra.assign(static_cast<std::size_t>(W) * H * 4, 0);
  for (std::size_t i = 3; i < out->bgra.size(); i += 4) out->bgra[i] = 255;
  const Frame& sf = *src;
  Frame& of = *out;
  const FitTable& tab = *t;
  for_rows(tab.dh, tab.dw, [&](int b, int e) {
    for (int y = b; y < e; ++y) scale_row(sf, tab, y, of.px(tab.dx, tab.dy + y));
  });
  return out;
}

namespace {

// Output frames are recycled: a buffer nobody else holds any more (use_count 1) is handed out again.
std::shared_ptr<Frame> output_frame(int W, int H) {
  static std::mutex m;
  static std::vector<std::shared_ptr<Frame>> pool;
  std::lock_guard<std::mutex> lk(m);
  for (auto& p : pool)
    if (p.use_count() == 1 && p->width == W && p->height == H) {
      p->time = 0;
      return p;
    }
  pool.erase(std::remove_if(pool.begin(), pool.end(), [](const std::shared_ptr<Frame>& p) { return p.use_count() == 1; }),
             pool.end());
  auto f = std::make_shared<Frame>();
  f->width = W;
  f->height = H;
  f->bgra.assign(static_cast<std::size_t>(W) * H * 4, 255);
  if (pool.size() < 6) pool.push_back(f);
  return f;
}

struct Vis {
  const FramePtr* ptr = nullptr;
  int fad = 0;
  std::shared_ptr<const FitTable> tab;  // null when the picture already has the output size
};

struct SideSet {
  Vis v[2];
  int n = 0;
};

// Per-thread row buffers (grown once, then reused).
struct Scratch {
  std::vector<std::uint8_t> layer[4], side[2], zero;
  int zero_w = 0;
  void prepare(int W) {
    const std::size_t bytes = static_cast<std::size_t>(W) * 4;
    for (auto& v : layer)
      if (v.size() < bytes) v.resize(bytes);
    for (auto& v : side)
      if (v.size() < bytes) v.resize(bytes);
    if (zero_w != W) {
      zero.assign(bytes, 0);
      for (std::size_t i = 3; i < bytes; i += 4) zero[i] = 255;
      zero_w = W;
    }
  }
};

// Row y of the fitted picture of one layer: a pointer into the source when it already has the output size, else the scaled
// row (bars black) built in `buf`; null for a row inside a black bar.
const std::uint8_t* layer_row(const Vis& v, int y, int W, std::uint8_t* buf) {
  const Frame& f = **v.ptr;
  if (!v.tab) return f.bgra.data() + static_cast<std::size_t>(y) * W * 4;
  const FitTable& t = *v.tab;
  const int yy = y - t.dy;
  if (yy < 0 || yy >= t.dh) return nullptr;
  if (t.dx > 0) std::memset(buf, 0, static_cast<std::size_t>(t.dx) * 4);
  scale_row(f, t, yy, buf + static_cast<std::size_t>(t.dx) * 4);
  const int rest = W - t.dx - t.dw;
  if (rest > 0) std::memset(buf + static_cast<std::size_t>(t.dx + t.dw) * 4, 0, static_cast<std::size_t>(rest) * 4);
  return buf;
}

// Row y of a side: the sum of its faded layers, clamped. Returns the zero row when nothing shows.
const std::uint8_t* side_row(const SideSet& s, int y, int W, Scratch& sc, int which) {
  if (s.n == 0) return sc.zero.data();
  const std::uint8_t* rows[2] = {nullptr, nullptr};
  for (int k = 0; k < s.n; ++k) rows[k] = layer_row(s.v[k], y, W, sc.layer[which * 2 + k].data());
  if (s.n == 1) {
    if (!rows[0]) return sc.zero.data();
    if (s.v[0].fad == 256) return rows[0];  // (v*256+128)>>8 == v
  }
  const std::uint8_t* z = sc.zero.data();
  const std::uint8_t* a = rows[0] ? rows[0] : z;
  const std::uint8_t* b = rows[1] ? rows[1] : z;
  const std::uint32_t fa = static_cast<std::uint32_t>(s.v[0].fad);
  const std::uint32_t fb = s.n > 1 ? static_cast<std::uint32_t>(s.v[1].fad) : 0u;
  std::uint8_t* o = sc.side[which].data();
  const std::size_t n = static_cast<std::size_t>(W) * 4;
  if (s.n == 1) {
    for (std::size_t i = 0; i < n; ++i) o[i] = static_cast<std::uint8_t>((a[i] * fa + 128) >> 8);
  } else {
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint32_t v = ((a[i] * fa + 128) >> 8) + ((b[i] * fb + 128) >> 8);
      o[i] = static_cast<std::uint8_t>(v > 255 ? 255 : v);
    }
  }
  return o;
}

}  // namespace

FramePtr compose(const std::array<Layer, 4>& layers, const CompositeSettings& s) {
  const int W = std::max(1, s.width), H = std::max(1, s.height);
  SideSet sides[2];
  for (int sd = 0; sd < 2; ++sd) {
    for (int idx : {sd, sd + 2}) {
      const Layer& l = layers[idx];
      const int f = q256(l.fader);
      if (!l.frame || f == 0 || !l.frame->valid()) continue;
      Vis& v = sides[sd].v[sides[sd].n++];
      v.ptr = &l.frame;
      v.fad = f;
      if (l.frame->width != W || l.frame->height != H) v.tab = fit_table(l.frame->width, l.frame->height, W, H);
    }
  }
  const int xi = q256(s.crossfader);
  if (sides[0].n == 0 && sides[1].n == 0) return make_black_frame(W, H);
  const Transition tr = s.transition;
  const bool cut_left = xi < 128;
  if (tr == Transition::Cut) {
    const SideSet& pick = cut_left ? sides[0] : sides[1];
    if (pick.n == 0) return make_black_frame(W, H);
    if (pick.n == 1 && pick.v[0].fad == 256) return fit_frame(*pick.v[0].ptr, W, H);  // one untouched layer
  }
  std::shared_ptr<Frame> out = output_frame(W, H);
  Frame& of = *out;
  int wl = 0, wr = 0, thr = 0;
  if (tr == Transition::Fade) {
    wl = 256 - xi;
    wr = xi;
  } else if (tr == Transition::Additive) {
    wl = std::min(256, 2 * (256 - xi));
    wr = std::min(256, 2 * xi);
  } else if (tr == Transition::LumaKey) {
    thr = ((256 - xi) * (255 + 16)) / 256 - 16;
  }
  const std::uint32_t uwl = static_cast<std::uint32_t>(wl), uwr = static_cast<std::uint32_t>(wr);
  const std::size_t nbytes = static_cast<std::size_t>(W) * 4;
  for_rows(H, W, [&](int b, int e) {
    thread_local Scratch sc;
    sc.prepare(W);
    for (int y = b; y < e; ++y) {
      std::uint8_t* o = of.bgra.data() + static_cast<std::size_t>(y) * nbytes;
      if (tr == Transition::Cut) {
        std::memcpy(o, side_row(cut_left ? sides[0] : sides[1], y, W, sc, cut_left ? 0 : 1), nbytes);
      } else {
        const std::uint8_t* l = side_row(sides[0], y, W, sc, 0);
        const std::uint8_t* r = side_row(sides[1], y, W, sc, 1);
        if (tr == Transition::LumaKey) {
          for (int x = 0; x < W; ++x) {
            const std::uint8_t* rp = r + static_cast<std::size_t>(x) * 4;
            const std::uint8_t* lp = l + static_cast<std::size_t>(x) * 4;
            std::uint8_t* op = o + static_cast<std::size_t>(x) * 4;
            const int luma = (29 * rp[0] + 150 * rp[1] + 77 * rp[2] + 128) >> 8;
            const int a = std::clamp((luma - thr) * 16, 0, 256);  // ((luma - thr) * 256) / 16, exact
            const int ga = 256 - a;
            op[0] = static_cast<std::uint8_t>((lp[0] * ga + rp[0] * a + 128) >> 8);
            op[1] = static_cast<std::uint8_t>((lp[1] * ga + rp[1] * a + 128) >> 8);
            op[2] = static_cast<std::uint8_t>((lp[2] * ga + rp[2] * a + 128) >> 8);
          }
        } else {
          for (std::size_t i = 0; i < nbytes; ++i) {
            const std::uint32_t v = (l[i] * uwl + r[i] * uwr + 128) >> 8;
            o[i] = static_cast<std::uint8_t>(v > 255 ? 255 : v);
          }
        }
      }
      set_alpha(o, W);
    }
  });
  return out;
}

}  // namespace deckhand::video
