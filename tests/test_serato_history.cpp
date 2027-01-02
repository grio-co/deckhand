// Serato play history (experimental): session files built here byte by byte, and garbage.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/import/interchange.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

namespace {
std::string be32(std::uint32_t v) {
  std::string s;
  for (int i = 3; i >= 0; --i) s += static_cast<char>((v >> (8 * i)) & 255);
  return s;
}
std::string wide(const std::string& ascii) {
  std::string s;
  for (const char c : ascii) {
    s += '\0';
    s += c;
  }
  return s + std::string(2, '\0');
}
std::string chunk(const char* tag, const std::string& body) { return std::string(tag, 4) + be32(static_cast<std::uint32_t>(body.size())) + body; }
std::string field(std::uint32_t id, const std::string& body) { return be32(id) + be32(static_cast<std::uint32_t>(body.size())) + body; }
std::string play(const std::string& path, std::uint32_t start, std::uint32_t seconds, std::uint32_t deck) {
  return chunk("oent", chunk("adat", field(2, wide(path)) + field(6, wide("T")) + field(28, be32(start)) +
                                         field(45, be32(seconds)) + field(31, be32(deck))));
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_serato_history";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir / "_Serato_" / "History" / "Sessions", ec);
  const std::string session = chunk("vrsn", wide("1.0")) + play("/music/b.mp3", 1700000200, 90, 2) +
                              play("/music/a.mp3", 1700000000, 180, 1) + play("/music/missing.mp3", 1700000400, 5, 1);
  std::ofstream(dir / "_Serato_" / "History" / "Sessions" / "1.session", std::ios::binary) << session;

  const auto plays = parse_serato_session(session);
  CHECK(plays.size() == 3);
  CHECK(plays[0].path == "/music/b.mp3" && plays[0].deck == 2 && plays[0].played_ms == 90000);
  CHECK(plays[0].started_at_ms == 1700000200000ll && plays[0].title == "T");

  // Every truncation, a flipped byte at every position, and noise: never a crash.
  for (std::size_t n = 0; n < session.size(); ++n) CHECK(parse_serato_session(session.substr(0, n)).size() <= 3);
  for (std::size_t i = 0; i < session.size(); ++i) {
    std::string bad = session;
    bad[i] = static_cast<char>(0xFF);
    CHECK(parse_serato_session(bad).size() <= 3);
  }
  CHECK(parse_serato_session(std::string(4096, '\xff')).empty());
  CHECK(parse_serato_session("oent" + be32(0xFFFFFFFFu)).empty());

  Library lib((dir / "library.db").string());
  for (const char* p : {"/music/a.mp3", "/music/b.mp3"}) {
    NewTrack t;
    t.path = p;
    t.title = p;
    lib.upsert_track(t);
  }
  InterchangeImportOptions dry;
  dry.dry_run = true;
  const auto d = import_serato_history(lib, dir.string(), dry);
  CHECK(d.ok && d.history_entries == 2 && lib.history_sessions().empty());
  const auto r = import_serato_history(lib, dir.string());
  CHECK(r.ok && r.history_entries == 2 && r.tracks_skipped == 1 && r.tracks_in_file == 3);
  CHECK(import_serato_history(lib, dir.string()).history_entries == 0);
  const auto sessions = lib.history_sessions();
  CHECK(sessions.size() == 1 && sessions[0].entries == 2 && sessions[0].started_at_ms == 1700000000000ll);
  const auto h = lib.history(sessions[0].id);
  CHECK(h.size() == 2 && h[0].deck == "A" && h[0].played_ms == 180000 && h[1].deck == "B");
  CHECK(!import_serato_history(lib, (dir / "nothing").string()).ok);

  std::puts("serato history: all checks passed");
  return 0;
}
