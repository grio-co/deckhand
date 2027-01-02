// A track file that is there but may not be opened is not "missing", and asking about it does not throw. iOS refuses
// files outside the app's folder until their saved permission is open; a folder without rights does the same here.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "check.hpp"
#include "deckhand/audio/track.hpp"
#include "deckhand/core/utf8_path.hpp"

int main() {
  using namespace deckhand;
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_path_missing", closed = dir / "closed";
  std::error_code ec;
  fs::permissions(closed, fs::perms::owner_all, ec);  // left by a run that stopped halfway
  fs::remove_all(dir, ec);
  fs::create_directories(closed);
  const std::string there = (closed / "track.wav").string(), gone = (dir / "gone.wav").string();
  std::ofstream(there) << "not audio";

  CHECK(!path_missing(there));
  CHECK(path_missing(gone));

  fs::permissions(closed, fs::perms::none, ec);
  (void)fs::status(there, ec);
  const bool blocked = static_cast<bool>(ec);  // not on Windows, nor for root
  if (blocked) {
    CHECK(!path_missing(there));
    std::string error;
    CHECK(!decode_file(there, error));  // the load fails with a reason to show and log
    CHECK(!error.empty());
  }
  fs::permissions(closed, fs::perms::owner_all, ec);
  fs::remove_all(dir, ec);
  std::printf("test_path_missing: ok%s\n", blocked ? "" : " (a blocked file could not be made here)");
  return 0;
}
