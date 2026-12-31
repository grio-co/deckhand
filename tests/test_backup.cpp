// The day's copy of the library, the health check, and a restore that is asked for while running and done at the next start.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "check.hpp"
#include "deckhand/library/backup.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_backup";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  const std::string db = (dir / "library.db").string();
  std::string first;
  {
    Library lib(db);
    NewTrack t;
    t.path = (dir / "a.mp3").string();
    t.title = "A";
    lib.upsert_track(t);
    CHECK(library_problem(db).empty());
    first = daily_backup(db);  // while the library is open
    CHECK(!first.empty() && daily_backup(db).empty());  // one a day
    // a day later the next one is due, and only the newest seven stay
    for (int i = 0; i < kDailyBackupsKept + 1; ++i) {
      for (const LibraryBackup& b : library_backups(db))
        fs::last_write_time(b.path, fs::file_time_type::clock::now() - std::chrono::hours(48));
      CHECK(!daily_backup(db).empty());
    }
    CHECK(static_cast<int>(library_backups(db).size()) == kDailyBackupsKept);
    t.path = (dir / "b.mp3").string();
    t.title = "B";
    lib.upsert_track(t);
  }
  const std::string copy = library_backups(db).front().path;  // holds one track
  CHECK(pending_restore(db).empty() && apply_pending_restore(db).empty());
  request_restore(db, copy);
  CHECK(pending_restore(db) == copy);
  cancel_restore(db);
  CHECK(apply_pending_restore(db).empty());
  request_restore(db, copy);
  CHECK(apply_pending_restore(db) == copy && pending_restore(db).empty());
  {
    Library lib(db);
    CHECK(lib.track_count() == 1);
  }
  // a damaged library is reported and never copied over sound ones
  for (const char* suffix : {"-wal", "-shm"}) fs::remove(db + suffix, ec);
  std::ofstream(db, std::ios::binary | std::ios::trunc) << std::string(8192, 'x');
  CHECK(!library_problem(db).empty());
  for (const LibraryBackup& b : library_backups(db))
    fs::last_write_time(b.path, fs::file_time_type::clock::now() - std::chrono::hours(48));
  const std::size_t before = library_backups(db).size();
  bool threw = false;
  try {
    daily_backup(db);
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw && library_backups(db).size() == before);
  fs::remove_all(dir, ec);
  std::puts("test_backup: ok");
  return 0;
}
