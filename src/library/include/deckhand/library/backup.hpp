#pragma once
// Safety copies of DeckHand's library. A copy is taken automatically before a schema upgrade; copies can also be
// made and restored by hand (deckhandctl backup | backups | restore). Errors throw std::runtime_error.
#include <cstdint>
#include <string>
#include <vector>

namespace deckhand {

// The schema this build writes. Bump it together with Library::migrate().
constexpr int kLibrarySchemaVersion = 11;
// Automatic pre-upgrade copies kept; older ones are removed. Manual and pre-restore copies are never removed.
constexpr int kUpgradeBackupsKept = 5;
// Daily copies kept (taken by the application while it runs, at most one in 20 hours).
constexpr int kDailyBackupsKept = 7;

struct LibraryBackup {
  std::string path;
  std::string reason;  // "upgrade", "daily", "manual" or "before-restore"
  int schema_version = 0;
  std::int64_t tracks = 0;
};

// Copies the library (including changes still in its write-ahead log) into `backups/` beside it, checks the copy and
// returns its path. Safe while the library is open.
std::string backup_library(const std::string& db_path, const std::string& reason = "manual");
// Call before the library is opened. When `app_version` is newer than the one recorded in it (setting "app.version"), or
// none is recorded, takes an "upgrade" copy named after the old version (...-v<old>-upgrade.db, "vunknown" when none) and
// returns its path; otherwise "". The caller records the version once the library is open.
std::string backup_before_new_version(const std::string& db_path, const std::string& app_version);
// The copies beside this library, newest first. Files that are not readable libraries are skipped.
std::vector<LibraryBackup> library_backups(const std::string& db_path);
// Replaces the library with a copy. Nothing may have the library open (quit DeckHand first). The replaced library is
// saved first; returns where ("" if there was no library). A damaged library is renamed aside instead.
std::string restore_library(const std::string& db_path, const std::string& backup_path);

// "" when the library passes SQLite's quick check, otherwise what is wrong.
std::string library_problem(const std::string& db_path);
// Takes a "daily" copy unless one was taken in the last 20 hours. Returns its path, or "" when none was due. Throws if the
// library is damaged, so that damaged copies never push sound ones out.
std::string daily_backup(const std::string& db_path);

// Restoring needs the library closed, so a running application only notes the wish and carries it out at its next start.
void request_restore(const std::string& db_path, const std::string& backup_path);
std::string pending_restore(const std::string& db_path);  // the copy asked for, or ""
void cancel_restore(const std::string& db_path);
// Call before the library is opened. Returns the copy restored, or "" when none was asked for. The note is removed first,
// so a restore that fails (it throws) is not tried again at every start.
std::string apply_pending_restore(const std::string& db_path);

}  // namespace deckhand
