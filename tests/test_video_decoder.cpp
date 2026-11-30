// Platform decoder: writes a tiny movie (AVAssetWriter on macOS, FFmpeg's mpeg4 or mjpeg encoder on Linux, the Media Foundation
// Sink Writer on Windows), then seeks, plays forwards and backwards; also reads an uncompressed BMP through the platform picture
// decoder. Skips cleanly when the movie cannot be written. A build without a decoder only checks that the stub reports
// "not available".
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

// 3x2 24-bit BMP: top row red, green, blue; bottom row white, black, mid grey (stored bottom-up, rows padded to 4 bytes).
void write_bmp(const fs::path& p) {
  const unsigned char px[2][3][3] = {{{0, 0, 255}, {0, 255, 0}, {255, 0, 0}},  // top, as B,G,R
                                     {{255, 255, 255}, {0, 0, 0}, {128, 128, 128}}};
  std::string d;
  auto u32 = [&](unsigned v) { for (int i = 0; i < 4; ++i) d.push_back(static_cast<char>((v >> (8 * i)) & 255)); };
  auto u16 = [&](unsigned v) { for (int i = 0; i < 2; ++i) d.push_back(static_cast<char>((v >> (8 * i)) & 255)); };
  const unsigned row = 12;  // 3 * 3 bytes padded to 12
  d += "BM";
  u32(54 + row * 2);
  u32(0);
  u32(54);
  u32(40);
  u32(3);
  u32(2);
  u16(1);
  u16(24);
  u32(0);
  u32(row * 2);
  u32(2835);
  u32(2835);
  u32(0);
  u32(0);
  for (int y = 1; y >= 0; --y) {
    for (int x = 0; x < 3; ++x)
      for (int c = 0; c < 3; ++c) d.push_back(static_cast<char>(px[y][x][c]));
    d.append(row - 9, '\0');
  }
  std::FILE* f = std::fopen(p.string().c_str(), "wb");
  if (f) {
    std::fwrite(d.data(), 1, d.size(), f);
    std::fclose(f);
  }
}

int main() {
  std::string err;
  if (!video_decoding_available()) {
    CHECK(!open_video_file("clip.mp4", &err) && err == "video decoding is not available on this platform yet");
    std::puts("test_video_decoder: skipped (no decoder on this platform)");
    return 0;
  }
  const auto n = Clock::now().time_since_epoch().count();
  fs::path dir = fs::temp_directory_path() / ("dh_video_dec_" + std::to_string(n));
  std::error_code ec;
  fs::create_directories(dir, ec);
  // Pictures through the platform decoder (BMP is understood by ImageIO, WIC and FFmpeg alike)
  {
    const fs::path bmp = dir / "pic.bmp";
    write_bmp(bmp);
    auto st = open_still(bmp.string(), &err);
    CHECK(st);
    if (st) {
      const ClipInfo& si = st->info();
      CHECK(si.still && si.width == 3 && si.height == 2);
      FramePtr f = st->frame_at(0, 0, true);
      CHECK(f && f->valid() && f->width == 3 && f->height == 2);
      if (f && f->valid()) {
        auto near = [&](int x, int y, int b, int g, int r) {
          const std::uint8_t* p = f->px(x, y);
          return std::abs(p[0] - b) <= 3 && std::abs(p[1] - g) <= 3 && std::abs(p[2] - r) <= 3 && p[3] == 255;
        };
        CHECK(near(0, 0, 0, 0, 255) && near(1, 0, 0, 255, 0) && near(2, 0, 255, 0, 0));
        CHECK(near(0, 1, 255, 255, 255) && near(1, 1, 0, 0, 0) && near(2, 1, 128, 128, 128));
      }
    }
    CHECK(!open_still((dir / "nothing.bmp").string(), &err) && !err.empty());
    const fs::path junk = dir / "junk.png";
    std::FILE* jf = std::fopen(junk.string().c_str(), "wb");
    if (jf) {
      std::fputs("this is not a picture", jf);
      std::fclose(jf);
    }
    err.clear();
    CHECK(!open_still(junk.string(), &err) && !err.empty());
  }
  const std::string file = (dir / "t\xc3\xa9st.mp4").string();  // non-ASCII name on purpose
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
}
