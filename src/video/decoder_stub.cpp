// Platforms without a video decoder yet (everything but macOS/iOS): decoding reports a clean "not available".
#include "deckhand/video/source.hpp"
#include "image_internal.hpp"

#if !defined(__APPLE__) && !defined(_WIN32) && !defined(DECKHAND_VIDEO_FFMPEG)
namespace deckhand::video {

std::unique_ptr<FrameSource> open_video_file(const std::string&, std::string* error) {
  if (error) *error = "video decoding is not available on this platform yet";
  return nullptr;
}
bool video_decoding_available() { return false; }

namespace detail {
bool decode_image_platform(const std::string&, Frame*, std::string* error) {
  if (error) *error = "this picture format is not supported on this platform yet (use a binary PPM)";
  return false;
}
}  // namespace detail

}  // namespace deckhand::video
#endif
