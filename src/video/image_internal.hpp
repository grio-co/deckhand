#pragma once
// Internal helpers shared by the module's sources.
#include <filesystem>
#include <string>

#include "deckhand/video/frame.hpp"

namespace deckhand::video::detail {

// UTF-8 string to a native path (Windows needs the wide conversion).
inline std::filesystem::path fs_path(const std::string& utf8) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}
inline std::string fs_to_utf8(const std::filesystem::path& p) {
  const std::u8string u = p.u8string();
  return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

// Platform picture decoder (ImageIO on macOS, otherwise reports "not supported"). Fills BGRA.
bool decode_image_platform(const std::string& path, Frame* out, std::string* error);

}  // namespace deckhand::video::detail
