#pragma once
// Helpers for tests only.
#include <string>

namespace deckhand::video {

// macOS/iOS: writes a small H.264 movie of `frames` solid grey frames at `fps` (frame i has grey level 10 + 8*i, so the
// frame number can be read back from a decoded picture) into `path` (.mp4 or .mov). Returns false if the system
// encoder refuses (the test then skips). Other platforms: always false.
bool write_test_video(const std::string& path, int width, int height, int frames, double fps, std::string* error);

// Like write_test_video, but every frame is the same four-colour picture (top left red, top right green, bottom left blue,
// bottom right white, stored at width x height) and the container says: mirror left-right (when `mirror`), then turn
// `clockwise_degrees` (0, 90, 180, 270) to display it upright. Returns false when this platform's writer cannot express the
// request (the test then skips that case).
bool write_test_video_oriented(const std::string& path, int width, int height, int frames, double fps, int clockwise_degrees,
                               bool mirror, std::string* error);

// macOS only: a small JPEG (3x2, left half red, right half blue... see the test) carrying EXIF orientation `exif_tag` 1..8.
// Other platforms: false.
bool write_test_still_oriented(const std::string& path, int exif_tag, std::string* error);

}  // namespace deckhand::video
