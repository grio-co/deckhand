#include "deckhand/video/testing.hpp"

#if !defined(__APPLE__)
namespace deckhand::video {
bool write_test_video(const std::string&, int, int, int, double, std::string* error) {
  if (error) *error = "video writing is not available on this platform";
  return false;
}
}  // namespace deckhand::video
#endif
