#include "deckhand/video/testing.hpp"

#if !defined(__APPLE__) && !defined(_WIN32) && !defined(DECKHAND_VIDEO_FFMPEG)
namespace deckhand::video {
bool write_test_video(const std::string&, int, int, int, double, std::string* error) {
  if (error) *error = "video writing is not available on this platform";
  return false;
}
bool write_test_video_oriented(const std::string&, int, int, int, double, int, bool, std::string* error) {
  if (error) *error = "video writing is not available on this platform";
  return false;
}
}  // namespace deckhand::video
#endif

#if !defined(__APPLE__)
namespace deckhand::video {
bool write_test_still_oriented(const std::string&, int, std::string* error) {
  if (error) *error = "not available on this platform";
  return false;
}
}  // namespace deckhand::video
#endif
