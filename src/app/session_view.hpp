// What the user was looking at besides the browser's source (browser_panes.hpp keeps that): the track selected in the
// table and each deck's pad mode. Stored in the setting session.view and put back at the next start.
#pragma once

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace deckhand {

struct SessionView {
  std::int64_t selected_track = 0;  // 0 = none
  std::vector<int> pad_mode;        // by deck
  bool operator==(const SessionView&) const = default;
};

// "track|mode,mode,..."
inline std::string encode_session_view(const SessionView& v) {
  std::string out = std::to_string(v.selected_track) + "|";
  for (std::size_t i = 0; i < v.pad_mode.size(); ++i) out += (i ? "," : "") + std::to_string(v.pad_mode[i]);
  return out;
}

// Anything that does not read as a view gives the empty one; a pad mode outside 0..max_mode is read as 0, and no more
// than max_decks modes are taken.
inline SessionView decode_session_view(const std::string& text, int max_decks, int max_mode) {
  SessionView v;
  const std::size_t bar = text.find('|');
  if (bar == std::string::npos) return v;
  try {
    const long long id = std::stoll(text.substr(0, bar));
    if (id > 0) v.selected_track = id;
  } catch (...) {
    return v;
  }
  std::istringstream modes(text.substr(bar + 1));
  std::string one;
  while (static_cast<int>(v.pad_mode.size()) < max_decks && std::getline(modes, one, ',')) {
    int mode = 0;
    try {
      mode = std::stoi(one);
    } catch (...) {
      mode = 0;
    }
    v.pad_mode.push_back(mode >= 0 && mode <= max_mode ? mode : 0);
  }
  return v;
}

}  // namespace deckhand
