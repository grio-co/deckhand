// The copy taken before a newer version of the application first opens a library.
#include <cstdio>
#include <filesystem>
#include <string>

#include "check.hpp"
#include "deckhand/library/backup.hpp"
#include "deckhand/library/library.hpp"

int main() {
  using namespace deckhand;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_app_rollback";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  const std::string db = (dir / "library.db").string();

  CHECK(backup_before_new_version(db, "0.2.0").empty());  // no library yet
  { Library lib(db); }
  CHECK(backup_before_new_version(db, "0.2.0").find("-vunknown-upgrade.db") != std::string::npos);
  { Library(db).set_setting("app.version", "0.9.0"); }
  CHECK(backup_before_new_version(db, "0.9.0").empty());
  CHECK(backup_before_new_version(db, "0.8.0").empty());  // going back
  CHECK(backup_before_new_version(db, "0.10.0").find("-v0.9.0-upgrade.db") != std::string::npos);
  CHECK(library_backups(db).size() == 2);

  std::filesystem::remove_all(dir, ec);
  std::puts("test_app_rollback: ok");
  return 0;
}
