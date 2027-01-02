#include "session_record.hpp"

#include <filesystem>
#include <cmath>
#include <fstream>
#include <sstream>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

namespace deckhand::session_record {

namespace {
std::filesystem::path file_of(const std::string& data_dir) { return utf8_path(data_dir + "/session.decks"); }
std::filesystem::path marker_of(const std::string& data_dir) { return utf8_path(data_dir + "/session.running"); }
}  // namespace

bool worth_saving(const std::vector<Deck>& saved, const std::vector<Deck>& now, double seconds_since) {
  if (saved.size() != now.size()) return true;
  bool moved = false;
  for (std::size_t i = 0; i < now.size(); ++i) {
    if (saved[i].deck != now[i].deck || saved[i].track_id != now[i].track_id) return true;
    moved = moved || std::abs(saved[i].position_ms - now[i].position_ms) >= 1000.0;
  }
  return moved && seconds_since >= 5.0;
}

void save(const std::string& data_dir, const std::vector<Deck>& decks) {
  if (decks.empty()) {
    remove(data_dir);
    return;
  }
  const std::filesystem::path path = file_of(data_dir), tmp = utf8_path(data_dir + "/session.decks.tmp");
  {
    std::ofstream out(tmp, std::ios::trunc);
    for (const Deck& d : decks) out << d.deck << ' ' << d.track_id << ' ' << std::llround(d.position_ms) << '\n';
    if (!out.flush()) return;  // keep the last good record
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
}

std::vector<Deck> take(const std::string& data_dir) {
  std::vector<Deck> decks;
  {
    std::ifstream in(file_of(data_dir));
    std::string line;
    while (decks.size() < 16 && std::getline(in, line)) {  // "deck track" from older versions, "deck track position_ms" now
      std::istringstream fields(line);
      Deck d;
      if (!(fields >> d.deck >> d.track_id)) break;
      double ms = 0;
      if (fields >> ms && std::isfinite(ms) && ms > 0) d.position_ms = ms;
      if (d.deck >= 0 && d.track_id > 0) decks.push_back(d);
    }
  }
  remove(data_dir);
  return decks;
}

void remove(const std::string& data_dir) {
  std::error_code ec;
  std::filesystem::remove(file_of(data_dir), ec);
}

bool mark_running(const std::string& data_dir) {
  std::error_code ec;
  const bool left = std::filesystem::exists(marker_of(data_dir), ec);
  std::ofstream(marker_of(data_dir), std::ios::trunc) << "running\n";
  return left;
}

void mark_closed(const std::string& data_dir) {
  std::error_code ec;
  std::filesystem::remove(marker_of(data_dir), ec);
}

bool at_rest(bool background, bool playing) { return background && !playing; }

void rest(const std::string& data_dir, const std::vector<Deck>& decks) {
  save(data_dir, decks);
  mark_closed(data_dir);
}

}  // namespace deckhand::session_record
