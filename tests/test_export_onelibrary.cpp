// The experimental OneLibrary database: written only with a key file, encrypted with it, and holding what was exported.
// This checks DeckHand against the community description only; no vendor-written file is involved.
#include <sqlite3.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/export/export.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;

namespace {
// The first column of the first row; "<none>" when there is no row, "<error>" when the statement fails.
std::string one(sqlite3* db, const std::string& sql) {
  sqlite3_stmt* s = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return "<error>";
  std::string out = "<none>";
  const int rc = sqlite3_step(s);
  if (rc == SQLITE_ROW) {
    const unsigned char* t = sqlite3_column_text(s, 0);
    out = t ? reinterpret_cast<const char*>(t) : "<null>";
  } else if (rc != SQLITE_DONE) {
    out = "<error>";
  }
  sqlite3_finalize(s);
  return out;
}
}  // namespace

int main() {
#if !defined(DECKHAND_WITH_SQLCIPHER)
  std::puts("test_export_onelibrary: skipped, built without SQLCipher");
  return 0;
#else
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_export_onelibrary";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  std::ofstream(dir / "song.mp3", std::ios::binary) << std::string(4096, 'x');

  ExportTrack t;
  t.id = 7;
  t.source_path = (dir / "song.mp3").string();
  t.title = "Song";
  t.artist = "Someone";
  t.album = "LP";
  t.genre = "House";
  t.key = "Am";
  t.bpm = 124.5;
  t.duration_ms = 200900;
  t.rating = 4;
  ExportCue memory;
  memory.time_ms = 1000;
  ExportCue hot;
  hot.hot = true;
  hot.slot = 4;  // D
  hot.time_ms = 2000;
  hot.loop_end_ms = 4000;
  hot.label = "Drop";
  t.cues = {memory, hot};
  const std::vector<ExportPlaylist> lists = {{1, "Nights", 0, true, {}}, {2, "Friday", 1, false, {7}}};

  ExportOptions opt;
  opt.destination = (dir / "stick").string();
  const fs::path db_path = dir / "stick" / "PIONEER" / "rekordbox" / "exportLibrary.db";
  std::string error;
  CHECK(export_usb({t}, lists, opt, error));
  CHECK(!fs::exists(db_path));  // off without a key file

  opt.onelibrary_key_file = (dir / "no-such.key").string();
  CHECK(!export_usb({t}, lists, opt, error) && error.find("key") != std::string::npos);
  CHECK(!fs::exists(db_path));

  std::ofstream(dir / "one.key") << "test ' key\n";
  opt.onelibrary_key_file = (dir / "one.key").string();
  CHECK(export_usb({t}, lists, opt, error));
  CHECK(fs::exists(db_path));
  {
    std::ifstream f(db_path, std::ios::binary);
    char head[16] = {};
    f.read(head, sizeof head);
    CHECK(std::string(head, 15) != "SQLite format 3");  // encrypted
  }
  sqlite3* db = nullptr;
  CHECK(sqlite3_open(db_path.string().c_str(), &db) == SQLITE_OK);
  CHECK(one(db, "SELECT count(*) FROM content") == "<error>");  // unreadable without the key
  sqlite3_close(db);
  CHECK(sqlite3_open(db_path.string().c_str(), &db) == SQLITE_OK);
  CHECK(sqlite3_exec(db, "PRAGMA key = 'test '' key'", nullptr, nullptr, nullptr) == SQLITE_OK);
  CHECK(one(db, "SELECT title FROM content WHERE content_id=7") == "Song");
  CHECK(one(db, "SELECT bpmx100 FROM content") == "12450");
  CHECK(one(db, "SELECT length FROM content") == "200");
  CHECK(one(db, "SELECT a.name FROM content c JOIN artist a ON a.artist_id=c.artist_id_artist") == "Someone");
  CHECK(one(db, "SELECT al.name FROM content c JOIN album al ON al.album_id=c.album_id") == "LP");
  CHECK(one(db, "SELECT k.name FROM content c JOIN key k ON k.key_id=c.key_id") == "Am");
  const std::string audio = one(db, "SELECT path FROM content");
  CHECK(audio.rfind("/Contents/", 0) == 0 && fs::exists(dir / "stick" / audio.substr(1)));
  const std::string analysis = one(db, "SELECT analysisDataFilePath FROM content");
  CHECK(analysis.size() > 1 && fs::exists(dir / "stick" / analysis.substr(1)));
  CHECK(one(db, "SELECT count(*) FROM cue") == "2");
  CHECK(one(db, "SELECT kind || '/' || inUsec || '/' || outUsec || '/' || cueComment FROM cue WHERE kind>0") == "5/2000000/4000000/Drop");
  CHECK(one(db, "SELECT name FROM playlist WHERE playlist_id_parent IS NULL") == "Nights");
  CHECK(one(db, "SELECT p.name || '/' || c.content_id FROM playlist p JOIN playlist_content c USING(playlist_id)") == "Friday/7");
  CHECK(one(db, "SELECT numberOfContents FROM property") == "1");
  sqlite3_close(db);

  // a second export replaces the database
  t.title = "Renamed";
  CHECK(export_usb({t}, lists, opt, error));
  CHECK(sqlite3_open(db_path.string().c_str(), &db) == SQLITE_OK);
  sqlite3_exec(db, "PRAGMA key = 'test '' key'", nullptr, nullptr, nullptr);
  CHECK(one(db, "SELECT title FROM content") == "Renamed");
  CHECK(one(db, "SELECT count(*) FROM content") == "1");
  sqlite3_close(db);

  fs::remove_all(dir, ec);
  std::puts("test_export_onelibrary: ok");
  return 0;
#endif
}
