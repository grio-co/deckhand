// Stopping a recording keeps what the capture thread had not collected yet. No audio device: the engine's offline input.
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/app/capture_service.hpp"
#include "deckhand/audio/engine.hpp"

int main() {
  using namespace deckhand;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_capture_service";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);

  Engine engine;
  engine.configure_offline(48000, 2);
  engine.configure_offline_input(44100);
  CaptureService::Options o;
  o.open_device = false;
  CaptureService capture(engine, dir.string(), o);
  const std::vector<float> in(2 * 1000, 0.25f);
  for (int run = 0; run < 3; ++run) {
    std::string error;
    CHECK(capture.start({}, error));
    for (int i = 0; i < 60; ++i) engine.feed_input(in.data(), 1000);
    CHECK(capture.stop(error));  // at once: most of it is still in the engine's tap
    const CaptureService::Status s = capture.status();
    CHECK(s.frames == 60000);
    CHECK(s.dropped == 0);
  }

  std::filesystem::remove_all(dir, ec);
  std::puts("test_capture_service: ok");
  return 0;
}
