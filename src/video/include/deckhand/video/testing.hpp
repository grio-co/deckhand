#pragma once
// Helpers for tests only.
#include <string>

namespace deckhand::video {

// macOS/iOS: writes a small H.264 movie of `frames` solid grey frames at `fps` (frame i has grey level 10 + 8*i, so the
// frame number can be read back from a decoded picture) into `path` (.mp4 or .mov). Returns false if the system
// encoder refuses (the test then skips). Other platforms: always false.
bool write_test_video(const std::string& path, int width, int height, int frames, double fps, std::string* error);

}  // namespace deckhand::video
