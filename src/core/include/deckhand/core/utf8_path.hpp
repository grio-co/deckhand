#pragma once
// A filesystem path from UTF-8 bytes. C++20 deprecates std::filesystem::u8path in favour of the char8_t constructor;
// every path DeckHand stores or receives is UTF-8, on Windows too, where the plain std::string constructor would not be.
#include <filesystem>
#include <string>
#include <string_view>

namespace deckhand {

inline std::filesystem::path utf8_path(std::string_view utf8) {
  return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

}  // namespace deckhand
