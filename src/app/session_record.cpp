#include "session_record.hpp"

#include <filesystem>
#include <fstream>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

namespace deckhand::session_record {

namespace {
std::filesystem::path file_of(const std::string& data_dir) { return utf8_path(data_dir + "/session.decks"); }
std::filesystem::path marker_of(const std::string& data_dir) { return utf8_path(data_dir + "/session.running"); }
}  // namespace

void save(const std::string& data_dir, const std::vector<Deck>& decks) {
  if (decks.empty()) {
    remove(data_dir);
    return;
  }
  const std::filesystem::path path = file_of(data_dir), tmp = utf8_path(data_dir + "/session.decks.tmp");
  {
    std::ofstream out(tmp, std::ios::trunc);
    for (const Deck& d : decks) out << d.deck << ' ' << d.track_id << '\n';
    if (!out.flush()) return;  // keep the last good record
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
}

std::vector<Deck> take(const std::string& data_dir) {
  std::vector<Deck> decks;
  {
    std::ifstream in(file_of(data_dir));
    Deck d;
    while (decks.size() < 16 && in >> d.deck >> d.track_id)
      if (d.deck >= 0 && d.track_id > 0) decks.push_back(d);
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

}  // namespace deckhand::session_record
