// Playlist functions under abuse: stale and invalid ids, folders inside each other, duplicates, random create /
// move / delete / restore.
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

namespace {

using Ids = std::vector<std::int64_t>;

std::int64_t add(Library& lib, const std::string& name) {
  NewTrack t;
  t.path = "/music/" + name + ".mp3";
  t.title = name;
  return lib.upsert_track(t);
}

std::int64_t parent_of(Library& lib, std::int64_t id) {
  for (const auto& n : lib.playlists())
    if (n.id == id) return n.parent;
  return -1;
}

void test_invalid_ids(Library& lib) {
  const auto a = add(lib, "a"), b = add(lib, "b");
  const auto list = lib.create_playlist(0, "List", false);
  lib.set_playlist_tracks(list, {a, b, a});
  CHECK(lib.playlist_track_ids(list) == (Ids{a, b, a}));
  // a track removed while something still holds its id is skipped; the rest of the list stays
  lib.set_playlist_tracks(list, {b, 999999, a});
  CHECK(lib.playlist_track_ids(list) == (Ids{b, a}));
  lib.add_to_playlist(list, 999999);
  lib.add_to_playlist(999999, a);
  lib.set_playlist_tracks(999999, {a});
  CHECK(lib.playlist_track_ids(999999).empty());
  lib.remove_from_playlist(list, -1);
  lib.remove_from_playlist(list, 2);
  lib.remove_from_playlist(999999, 0);
  lib.move_in_playlist(list, -1, 0);
  lib.move_in_playlist(list, 0, 5);
  lib.move_in_playlist(999999, 0, 1);
  CHECK(lib.playlist_track_ids(list) == (Ids{b, a}));
  lib.rename_playlist(999999, "x");
  CHECK(lib.delete_playlist(999999) == 0);
  CHECK(!lib.move_playlist(999999, 0, 0));
  CHECK(!lib.move_playlist(list, 999999, 0));
  CHECK(!lib.move_playlist(list, list, 0));
  CHECK(!lib.restore_playlist(999999));
  // a parent that is gone or is not a folder: top level
  const auto lost = lib.create_playlist(999999, "Lost", false);
  CHECK(parent_of(lib, lost) == 0);
  CHECK(parent_of(lib, lib.create_playlist(list, "Under a list", false)) == 0);
  CHECK(!lib.move_playlist(lost, list, 0));
}

void test_folder_cycle(Library& lib) {
  const auto x = lib.create_playlist(0, "X", true);
  const auto y = lib.create_playlist(x, "Y", true);
  const auto other = lib.create_playlist(0, "Other", true);
  CHECK(!lib.move_playlist(x, y, 0));  // into its own subtree
  lib.db().exec("UPDATE playlists SET parent_id = " + std::to_string(y) + " WHERE id = " + std::to_string(x));
  CHECK(!lib.move_playlist(other, x, 0));  // returns instead of walking the loop for ever
  lib.playlists();
  const auto entry = lib.delete_playlist(x);  // the same here
  CHECK(entry != 0);
  CHECK(parent_of(lib, x) == -1 && parent_of(lib, y) == -1);
  CHECK(lib.restore_playlist(entry));
  CHECK(parent_of(lib, x) == 0 && parent_of(lib, y) == x);
}

void test_random(Library& lib) {
  const auto a = add(lib, "r1"), b = add(lib, "r2");
  std::mt19937 rng(12345);
  Ids seen, trash;
  const auto pick = [&](const Ids& from) -> std::int64_t {
    if (from.empty() || rng() % 8 == 0) return static_cast<std::int64_t>(rng() % 5000);
    return from[rng() % from.size()];
  };
  for (int i = 0; i < 1500; ++i) {
    switch (rng() % 7) {
      case 0: seen.push_back(lib.create_playlist(pick(seen), "P" + std::to_string(rng() % 5), rng() % 2 == 0)); break;
      case 1: lib.move_playlist(pick(seen), rng() % 3 == 0 ? 0 : pick(seen), static_cast<int>(rng() % 10) - 2); break;
      case 2: {
        const auto e = lib.delete_playlist(pick(seen));
        if (e) trash.push_back(e);
        break;
      }
      case 3: lib.restore_playlist(pick(trash)); break;
      case 4: lib.add_to_playlist(pick(seen), rng() % 2 ? a : b, static_cast<int>(rng() % 6) - 2); break;
      case 5: lib.move_in_playlist(pick(seen), static_cast<int>(rng() % 6) - 1, static_cast<int>(rng() % 6) - 1); break;
      default: lib.remove_from_playlist(pick(seen), static_cast<int>(rng() % 6) - 1); break;
    }
  }
  // every list is still reachable from the top level (no folder ended up inside itself)
  const auto all = lib.playlists();
  for (const auto& n : all) {
    std::int64_t p = n.parent;
    for (std::size_t depth = 0; p != 0; ++depth) {
      CHECK(depth < all.size());
      p = parent_of(lib, p);
      CHECK(p >= 0);
    }
  }
}

}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_playlist_stress";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  {
    Library lib((dir / "library.db").string());
    test_invalid_ids(lib);
    test_folder_cycle(lib);
    test_random(lib);
  }
  fs::remove_all(dir, ec);
  return 0;
}
