#pragma once
// A filesystem path from UTF-8 bytes. C++20 deprecates std::filesystem::u8path in favour of the char8_t constructor;
// every path DeckHand stores or receives is UTF-8, on Windows too, where the plain std::string constructor would not be.
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace deckhand {

inline std::filesystem::path utf8_path(std::string_view utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

// True when nothing is at this path. A file that is there but may not be looked at (iOS until its folder's permission is
// open again, a folder without rights) is not missing; std::filesystem::exists without an error code throws for it.
inline bool path_missing(std::string_view utf8) {
  std::error_code ec;
  return !std::filesystem::exists(utf8_path(utf8), ec) && !ec;
}

}  // namespace deckhand
