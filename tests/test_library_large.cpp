// A big collection: searching and listing it must answer at once. The limit is far above what it takes, so that a loaded
// build machine does not fail it; a search that scans badly shows up in the printed times.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>

#include "check.hpp"
#include "deckhand/library/library.hpp"

int main() {
  using namespace deckhand;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / "deckhand_test_library_large";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  {
    Library lib((dir / "library.db").string());
    constexpr int kTracks = 20000;
    for (int i = 0; i < kTracks; ++i) {
      NewTrack t;
      t.path = "/music/" + std::to_string(i % 200) + "/track" + std::to_string(i) + ".mp3";
      t.title = "Title " + std::to_string(i);
      t.artist = "Artist " + std::to_string(i % 1500);
      t.bpm = 90 + i % 90;
      CHECK(lib.upsert_track(t) > 0);
    }
    for (const char* search : {"", "Title 19999", "Artist 7", "zzzz-nothing"}) {
      const auto from = std::chrono::steady_clock::now();
      const auto ids = lib.track_ids(0, search);
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
      std::printf("search \"%s\": %zu tracks in %lld ms\n", search, ids.size(), static_cast<long long>(ms));
      CHECK(ms < 5000);
      if (std::string(search).empty()) CHECK(ids.size() == kTracks);
      if (std::string(search) == "Title 19999") CHECK(ids.size() == 1);
    }
  }
  std::filesystem::remove_all(dir, ec);
  std::puts("test_library_large: ok");
  return 0;
}
