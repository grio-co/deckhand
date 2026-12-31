// Damaged and unusual video files: refused with a message or played as far as they go, never a crash or a wait; after a
// bad part a seek back to a good one shows pictures again. The movie cases skip when the test movie cannot be written.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "check.hpp"
#include "deckhand/video/source.hpp"
#include "deckhand/video/testing.hpp"

using namespace deckhand::video;
namespace fs = std::filesystem;

namespace {

void write_file(const fs::path& p, const std::string& bytes) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
void refused(const fs::path& p) {
  std::string error;
  CHECK(!open_video_file(p.string(), &error));
  CHECK(!error.empty());
}
// Asks for the picture at `t` for up to `secs`; true when one arrives.
bool shows(FrameSource& s, double t, double secs) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(secs);
  bool first = true;
  while (std::chrono::steady_clock::now() < end) {
    const FramePtr f = s.frame_at(t, 1.0, first);
    first = false;
    if (f) {
      CHECK(f->valid());
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}  // namespace

int main() {
  if (!video_decoding_available()) {
    std::puts("test_video_damaged: no decoder in this build, skipped");
    return 0;
  }
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_video_damaged";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);

  write_file(dir / "empty.mp4", "");
  refused(dir / "empty.mp4");
  write_file(dir / "text.mp4", "this is not a movie at all\n");
  refused(dir / "text.mp4");
  refused(dir / "missing.mp4");

  const fs::path good = dir / "good.mp4";
  std::string error;
  if (write_test_video(good.string(), 64, 48, 60, 15.0, &error)) {
    std::ifstream in(good, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // cut off: either refused, or whatever is readable plays
    write_file(dir / "cut.mp4", bytes.substr(0, bytes.size() / 2));
    if (auto s = open_video_file((dir / "cut.mp4").string(), &error)) shows(*s, 0.0, 1.0);
    else CHECK(!error.empty());

    // garbage over the second half of the picture data, the index left alone
    std::string bad = bytes;
    const std::size_t data = bad.find("mdat");
    if (data != std::string::npos && data >= 4) {
      std::size_t size = 0;
      for (std::size_t i = data - 4; i < data; ++i) size = (size << 8) | static_cast<unsigned char>(bad[i]);
      if (size == 1 && data + 12 <= bad.size()) {  // a 64-bit size follows the name
        size = 0;
        for (std::size_t i = data + 4; i < data + 12; ++i) size = (size << 8) | static_cast<unsigned char>(bad[i]);
      }
      const std::size_t end = std::min(bad.size(), data - 4 + size);
      for (std::size_t i = data + 12 + (end > data + 12 ? (end - data - 12) / 2 : 0); i < end; ++i) bad[i] = static_cast<char>(0xA5);
      write_file(dir / "bad.mp4", bad);
      if (auto s = open_video_file((dir / "bad.mp4").string(), &error)) {
        CHECK(shows(*s, 0.0, 10.0));
        shows(*s, 3.5, 1.0);  // into the damage
        CHECK(shows(*s, 0.0, 10.0));
      } else {
        CHECK(!error.empty());
      }
    }
  } else {
    std::puts("test_video_damaged: no test movie, file cases only");
  }

  fs::remove_all(dir, ec);
  std::puts("test_video_damaged: ok");
  return 0;
}
