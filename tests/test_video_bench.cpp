// Compositor benchmark (not a pass/fail test, not registered with ctest): milliseconds per composed frame for 2 and 4
// layers at 1280x720 and 1920x1080, every transition. Layers are the output size (the common case) and also 16:9
// pictures of a different size (scaling path). Usage: test_video_bench [iterations]
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "deckhand/video/compositor.hpp"

using namespace deckhand::video;
using Clock = std::chrono::steady_clock;

namespace {

FramePtr noise(int w, int h, unsigned seed) {
  auto f = std::make_shared<Frame>();
  f->width = w;
  f->height = h;
  f->bgra.resize(static_cast<std::size_t>(w) * h * 4);
  unsigned s = seed;
  for (auto& b : f->bgra) {
    s = s * 1664525u + 1013904223u;
    b = static_cast<std::uint8_t>(s >> 24);
  }
  return f;
}

double run(const std::array<Layer, 4>& L, const CompositeSettings& cs, int iters) {
  compose(L, cs);  // warm up (thread pool, caches)
  const auto t0 = Clock::now();
  unsigned sink = 0;
  for (int i = 0; i < iters; ++i) {
    FramePtr o = compose(L, cs);
    sink += o ? o->bgra[static_cast<std::size_t>(i) % o->bgra.size()] : 0;
  }
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / iters;
  if (sink == 0xFFFFFFFFu) std::puts("");
  return ms;
}

}  // namespace

int main(int argc, char** argv) {
  const int iters = argc > 1 ? std::max(1, std::atoi(argv[1])) : 40;
  struct Size { int w, h; };
  const Size sizes[] = {{1280, 720}, {1920, 1080}};
  std::printf("%-10s %-7s %-9s %-9s %s\n", "output", "layers", "source", "transition", "ms/frame");
  for (const Size& sz : sizes) {
    for (int layers : {2, 4}) {
      for (int scaled = 0; scaled < 2; ++scaled) {
        const int sw = scaled ? sz.w * 3 / 4 : sz.w, sh = scaled ? sz.h * 3 / 4 : sz.h;
        std::array<Layer, 4> L{};
        for (int i = 0; i < layers; ++i) {
          L[i].frame = noise(sw, sh, 7u + i);
          L[i].fader = 0.6 + 0.1 * i;
        }
        for (Transition t : {Transition::Cut, Transition::Fade, Transition::Additive, Transition::LumaKey}) {
          CompositeSettings cs;
          cs.width = sz.w;
          cs.height = sz.h;
          cs.transition = t;
          cs.crossfader = 0.4;
          std::printf("%4dx%-5d %-7d %-9s %-9s %.2f\n", sz.w, sz.h, layers, scaled ? "scaled" : "native",
                      transition_name(t), run(L, cs, iters));
        }
      }
    }
  }
  return 0;
}
