// macOS decoder: writes a tiny H.264 movie with the system encoder, then seeks, plays forwards and backwards. Skips cleanly
// when the movie cannot be written. Elsewhere only checks that the stub reports "not available".
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "check.hpp"
#include "deckhand/video/source.hpp"
#include "deckhand/video/testing.hpp"

using namespace deckhand::video;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

int grey_of(const FramePtr& f) {
  if (!f || !f->valid()) return -1;
  const std::uint8_t* p = f->px(f->width / 2, f->height / 2);
  return (p[0] + p[1] + p[2]) / 3;
}
int expected_grey(double t, double fps) { return std::min(255, 10 + 8 * static_cast<int>(std::floor(t * fps + 1e-6))); }

// Polls frame_at until a frame within `tol` grey levels of `want` shows up (the decoder runs on its own thread).
bool wait_grey(FrameSource& s, double t, double vel, int want, int tol, double secs = 10) {
  const auto end = Clock::now() + std::chrono::duration<double>(secs);
  bool first = true;
  while (Clock::now() < end) {
    FramePtr f = s.frame_at(t, vel, first);
    first = false;
    if (f && std::abs(grey_of(f) - want) <= tol) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}  // namespace

int main() {
#if !defined(__APPLE__)
  std::string err;
  CHECK(!video_decoding_available());
  CHECK(!open_video_file("clip.mp4", &err) && err == "video decoding is not available on this platform yet");
  std::puts("test_video_decoder: skipped (no decoder on this platform)");
  return 0;
#else
  const auto n = Clock::now().time_since_epoch().count();
  fs::path dir = fs::temp_directory_path() / ("dh_video_dec_" + std::to_string(n));
  std::error_code ec;
  fs::create_directories(dir, ec);
  const std::string file = (dir / "t\xc3\xa9st.mp4").string();  // non-ASCII name on purpose
  std::string err;
  CHECK(video_decoding_available());
  if (!write_test_video(file, 320, 240, 30, 10.0, &err)) {
    std::printf("test_video_decoder: skipped (cannot write a test movie: %s)\n", err.c_str());
    fs::remove_all(dir, ec);
    return 0;
  }
  // Errors first
  CHECK(!open_video_file((dir / "missing.mp4").string(), &err) && !err.empty());
  auto src = open_video_file(file, &err);
  CHECK(src);
  const ClipInfo& ci = src->info();
  CHECK(!ci.still && ci.width == 320 && ci.height == 240);
  CHECK(std::fabs(ci.duration - 3.0) < 0.3 && std::fabs(ci.fps - 10.0) < 1.0);
  // First call returns at once with whatever is cached (nothing yet), never blocking
  const auto t0 = Clock::now();
  FramePtr first = src->frame_at(1.0, 0, true);
  CHECK(Clock::now() - t0 < std::chrono::milliseconds(100));
  (void)first;
  CHECK(wait_grey(*src, 1.0, 0, expected_grey(1.0, 10), 24));
  // A seek far away
  CHECK(wait_grey(*src, 2.0, 0, expected_grey(2.0, 10), 24));
  CHECK(wait_grey(*src, 0.3, 0, expected_grey(0.3, 10), 24));
  // Play forwards in real time from 0.5 to 1.5 and check the picture follows
  {
    const auto start = Clock::now();
    double t = 0.5;
    int last_grey = -1;
    while (t < 1.5) {
      FramePtr f = src->frame_at(t, 1.0, t == 0.5);
      if (f) last_grey = grey_of(f);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      t = 0.5 + std::chrono::duration<double>(Clock::now() - start).count();
      CHECK(Clock::now() - start < std::chrono::seconds(20));
    }
    CHECK(last_grey > expected_grey(0.5, 10));
  }
  // Backwards from 2.5 to 2.0
  {
    double t = 2.5;
    CHECK(wait_grey(*src, t, -1.0, expected_grey(2.5, 10), 24));
    const auto start = Clock::now();
    while (t > 2.0) {
      src->frame_at(t, -1.0, false);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      t = 2.5 - std::chrono::duration<double>(Clock::now() - start).count();
      CHECK(Clock::now() - start < std::chrono::seconds(20));
    }
    CHECK(wait_grey(*src, 2.0, -1.0, expected_grey(2.0, 10), 24));
  }
  // Past the end holds the last frame
  CHECK(wait_grey(*src, 2.95, 0, expected_grey(2.9, 10), 24));
  CHECK(src->error().empty());
  src.reset();  // joins the decoder thread
  fs::remove_all(dir, ec);
  std::puts("test_video_decoder: ok");
  return 0;
#endif
}
