// Files that are not on this computer: copied here, the track pointed at the copy, the origin remembered.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "check.hpp"
#include "deckhand/app/local_sync.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;
namespace ls = deckhand::local_sync;

namespace {
void write(const fs::path& p, const std::string& bytes) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << bytes;
}
std::string read(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
std::int64_t add(Library& lib, const fs::path& p) {
  NewTrack t;
  t.path = p.string();
  t.title = p.filename().string();
  t.duration_ms = 1000;
  return lib.upsert_track(t);
}
}  // namespace

int main() {
  const fs::path base = fs::temp_directory_path() / "deckhand_test_local_sync";
  fs::remove_all(base);
  const fs::path share = base / "share", here = base / "here";
  const std::string db = (base / "library.db").string();
  fs::create_directories(base);
  auto library = std::make_unique<Library>(db);
  Library& lib = *library;
  // In this test the "share" folder plays the drive that is not this computer.
  const auto local = [&](const std::string& p) { return fs::path(p).generic_string().find(share.generic_string()) != 0; };

  CHECK(ls::parse_mode("move") == ls::Mode::Move && ls::parse_mode("playlists") == ls::Mode::Playlists && ls::parse_mode("") == ls::Mode::Copy);
  CHECK(std::string(ls::mode_name(ls::Mode::Playlists)) == "playlists");
  CHECK(ls::is_local((base / "nothing" / "x.mp3").string()));  // the temp folder is on this computer, also for a path that is not there
  CHECK(fs::path(ls::dest_for("/L", "/Volumes/Share/a/b.mp3")).generic_string() == "/L/Share/a/b.mp3");
  CHECK(fs::path(ls::dest_for("/L", "/mnt/x/b.mp3")).generic_string() == "/L/mnt/x/b.mp3");

  write(share / "set" / "one.wav", std::string(200000, 'a') + "end");
  write(share / "set" / "two.wav", "second");
  write(here / "mine.wav", "mine");
  const std::int64_t one = add(lib, share / "set" / "one.wav"), two = add(lib, share / "set" / "two.wav"), mine = add(lib, here / "mine.wav");
  const std::string one_origin = lib.track(one)->path;

  // A file that is here already is left alone; one that does not exist is reported.
  CHECK(ls::make_local(lib, mine, (base / "local").string(), true, 0, local).status == ls::Result::Status::AlreadyLocal);
  CHECK(ls::make_local(lib, 9999, (base / "local").string(), true, 0, local).status == ls::Result::Status::NoSuchTrack);
  CHECK(ls::origin_of(lib, mine).empty() && !ls::is_linked(lib, mine));

  // Copy, keeping the link: the same bytes are here, the track plays from the copy, the origin is remembered and the
  // original is untouched.
  const ls::Result r = ls::make_local(lib, one, (base / "local").string(), true, 0, local);
  CHECK(r.ok() && fs::exists(r.local_path) && read(r.local_path) == read(share / "set" / "one.wav"));
  CHECK(lib.track(one)->path == r.local_path && r.local_path == ls::dest_for((base / "local").string(), one_origin));
  CHECK(ls::origin_of(lib, one) == one_origin && ls::is_linked(lib, one));
  CHECK(fs::exists(share / "set" / "one.wav") && !fs::exists(r.local_path + ".part"));
  CHECK(ls::make_local(lib, one, (base / "local").string(), true, 0, local).status == ls::Result::Status::AlreadyLocal);  // nothing to do twice

  // No room: nothing is written and the track stays where it was.
  const ls::Result full = ls::make_local(lib, two, (base / "local").string(), true, ~0ull / 2, local);
  CHECK(full.status == ls::Result::Status::NoSpace && lib.track(two)->path == (share / "set" / "two.wav").make_preferred().string());
  CHECK(ls::origin_of(lib, two).empty());

  // Moving the library here for good: the origin is remembered, but it is not a copy to give up again.
  const ls::Result m = ls::make_local(lib, two, (base / "local").string(), false, 0, local);
  CHECK(m.ok() && lib.track(two)->path == m.local_path && !ls::origin_of(lib, two).empty() && !ls::is_linked(lib, two));

  // Back to the original: the track points there again, the origin is forgotten, the copy goes when asked.
  CHECK(ls::restore_origin(lib, mine, true).status == ls::Result::Status::NoOrigin);
  const ls::Result back = ls::restore_origin(lib, one, true);
  CHECK(back.ok() && lib.track(one)->path == one_origin && ls::origin_of(lib, one).empty() && !fs::exists(r.local_path));
  // The source gone (the share is not connected): nothing to copy, and no way back for a copied track.
  fs::remove_all(share);
  CHECK(ls::make_local(lib, one, (base / "local").string(), true, 0, local).status == ls::Result::Status::SourceMissing);
  CHECK(ls::restore_origin(lib, two, false).status == ls::Result::Status::SourceMissing && lib.track(two)->path == m.local_path);

  // The playlists kept on this computer.
  CHECK(ls::kept_playlists(lib).empty());
  ls::set_kept(lib, 4, true);
  ls::set_kept(lib, 9, true);
  ls::set_kept(lib, 4, true);
  CHECK(ls::kept_playlists(lib).size() == 2);
  ls::set_kept(lib, 4, false);
  CHECK(ls::kept_playlists(lib).size() == 1 && ls::kept_playlists(lib)[0] == 9);

  library.reset();  // the library file is closed before its folder goes (Windows does not remove an open file)
  fs::remove_all(base);
  std::printf("test_local_sync passed\n");
  return 0;
}
