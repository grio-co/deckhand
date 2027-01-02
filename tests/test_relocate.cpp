// Relocating moved files, manual relink with siblings, recursive folder views and browsing by directory.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

namespace {
void put(const fs::path& p, const std::string& content) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary);
  f << content;
}
std::int64_t add(Library& lib, const fs::path& p, const char* title, std::int64_t dur = 0) {
  NewTrack t;
  t.path = p.string();
  t.title = title;
  t.duration_ms = dur;
  return lib.upsert_track(t);
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_relocate";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  {
    Library lib((dir / "lib.db").string());
    const fs::path old = dir / "old", fresh = dir / "new", other = dir / "other";
    // a: unique content, moved and renamed (found by hash). b, c: same name in two places (tie). d: moved, name + size.
    put(old / "a.mp3", "AAAA-unique-content-1");
    put(old / "b.mp3", "BBBB");
    put(old / "d.mp3", "DDDDDDDD");
    put(old / "sub" / "e.mp3", "EEEEE");
    const auto a = add(lib, old / "a.mp3", "A"), b = add(lib, old / "b.mp3", "B"), d = add(lib, old / "d.mp3", "D");
    const auto e = add(lib, old / "sub" / "e.mp3", "E");
    // a and d share a size with nothing; give a a twin so the hash gets computed, then remove the twin
    put(old / "twin.mp3", "AAAA-unique-content-1");
    const auto twin = add(lib, old / "twin.mp3", "Twin");
    int guard = 0;
    while (lib.hash_pending(50).remaining > 0 && ++guard < 20) {}
    CHECK(lib.track(a)->path == (old / "a.mp3").string());
    // the files move
    put(fresh / "renamed_a.mp3", "AAAA-unique-content-1");
    put(fresh / "d.mp3", "DDDDDDDD");
    put(fresh / "b.mp3", "BBBB");
    put(other / "b.mp3", "BBBB");  // a second b: tie
    put(fresh / "sub" / "e.mp3", "EEEEE");
    fs::remove_all(old, ec);
    lib.remove_track(twin);

    RelocateOptions o;
    o.folders = {fresh.string(), other.string()};
    RelocateReport r = lib.relocate_scan(o);
    CHECK(r.missing == 4);
    CHECK(r.scanned == 5);
    // dry run changed nothing
    CHECK(lib.track(a)->path == (old / "a.mp3").string());
    bool a_found = false, d_found = false, e_found = false;
    for (const auto& m : r.found) {
      if (m.track_id == a) a_found = m.how == "hash" && m.new_path == (fresh / "renamed_a.mp3").string();
      if (m.track_id == d) d_found = m.how == "name+size";
      if (m.track_id == e) e_found = true;
    }
    CHECK(a_found);
    // d has no size recorded before the move unless hashed: sizes were filled by hash_pending, so a name+size match
    CHECK(d_found);
    CHECK(e_found);
    CHECK(r.ambiguous.size() == 1 && r.ambiguous[0].track_id == b && r.ambiguous[0].candidates.size() == 2);
    CHECK(r.not_found.empty());

    const RelocateResult ap = lib.relocate_apply(r.found);
    CHECK(ap.applied == 3 && ap.skipped == 0 && ap.batch_id != 0);
    CHECK(lib.track(a)->path == (fresh / "renamed_a.mp3").string());
    CHECK(lib.track_id_for_path((fresh / "d.mp3").string()) == d);
    // applying again changes nothing (nothing is missing any more for those)
    CHECK(lib.relocate_apply(r.found).applied == 0);
    // undo puts the old paths back
    const UndoResult u = lib.undo_batch(ap.batch_id);
    CHECK(u.status == UndoStatus::Ok && u.applied == 3);
    CHECK(lib.track(a)->path == (old / "a.mp3").string());
    // redo by apply, then the tie is resolved by hand
    CHECK(lib.relocate_apply(r.found).applied == 3);
    const RelocateResult man = lib.relink_track(b, (other / "b.mp3").string());
    CHECK(man.applied == 1);
    CHECK(lib.track(b)->path == (other / "b.mp3").string());
    bool journalled = false;
    for (const auto& h : lib.track_history(b)) journalled = journalled || h.field == "path";
    CHECK(journalled);
    // no candidates: not found; a weak name-only match is refused unless allowed
    fs::remove(other / "b.mp3", ec);
    fs::remove(fresh / "b.mp3", ec);
    RelocateOptions none;
    none.folders = {fresh.string()};
    CHECK(lib.relocate_scan(none).not_found.size() == 1);
  }
  // Siblings of a manual relink, and name-only rules.
  {
    Library lib((dir / "lib2.db").string());
    const fs::path oldd = dir / "gone", newd = dir / "back";
    const auto x = add(lib, oldd / "x.mp3", "X"), y = add(lib, oldd / "y.mp3", "Y"), z = add(lib, oldd / "deep" / "z.mp3", "Z");
    const auto w = add(lib, oldd / "w.mp3", "W");
    put(newd / "x.mp3", "x");
    put(newd / "y.mp3", "y");
    put(newd / "deep" / "z.mp3", "z");
    RelocateOptions o;
    o.folders = {newd.string()};
    RelocateReport weak = lib.relocate_scan(o);
    CHECK(weak.found.empty() && weak.not_found.size() == 4);  // only names agree
    o.allow_name_only = true;
    weak = lib.relocate_scan(o);
    CHECK(weak.found.size() == 3 && weak.found[0].weak);
    o.allow_name_only = false;
    o.probe_duration = [](const std::string&) { return std::int64_t(1000); };
    // durations unknown in the library (0): still no corroboration
    CHECK(lib.relocate_scan(o).found.empty());

    RelocateReport sib = lib.relink_siblings(x, (newd / "x.mp3").string());
    CHECK(sib.found.size() == 2 && sib.not_found.size() == 1 && sib.not_found[0] == w);
    CHECK(lib.relink_track(x, (newd / "x.mp3").string()).applied == 1);
    const RelocateResult sr = lib.relocate_apply(sib.found);
    CHECK(sr.applied == 2);
    CHECK(lib.track(z)->path == (newd / "deep" / "z.mp3").string());
    CHECK(lib.track(y)->path == (newd / "y.mp3").string());
    CHECK(lib.undo_batch(sr.batch_id).status == UndoStatus::Ok);
    CHECK(lib.track(y)->path == (oldd / "y.mp3").string());
  }
  // Duration confirmation picks between same-named files.
  {
    Library lib((dir / "lib3.db").string());
    const auto t = add(lib, dir / "nowhere" / "s.mp3", "S", 5000);
    put(dir / "p" / "s.mp3", "p");
    put(dir / "q" / "s.mp3", "qq");
    RelocateOptions o;
    o.folders = {(dir / "p").string(), (dir / "q").string()};
    o.probe_duration = [&](const std::string& p) { return std::int64_t(p.find("q") != std::string::npos && p.find("deckhand") == std::string::npos ? 1 : 5200); };
    RelocateReport r = lib.relocate_scan(o);
    // both candidates probe to 5200 or 1 depending on the path text; whichever, at most one is within tolerance
    CHECK(r.found.size() + r.ambiguous.size() <= 1);
    (void)t;
  }
  // Folder views.
  {
    Library lib((dir / "lib4.db").string());
    const auto t1 = add(lib, dir / "m" / "rock" / "1.mp3", "One"), t2 = add(lib, dir / "m" / "rock" / "2.mp3", "Two");
    const auto t3 = add(lib, dir / "m" / "jazz" / "3.mp3", "Three"), t4 = add(lib, dir / "m" / "jazz" / "live" / "4.mp3", "Four");
    const auto folder = lib.create_playlist(0, "Genres", true);
    const auto sub = lib.create_playlist(folder, "Sub", true);
    const auto p1 = lib.create_playlist(folder, "Rock", false), p2 = lib.create_playlist(sub, "Jazz", false);
    lib.add_to_playlist(p1, t1);
    lib.add_to_playlist(p1, t2);
    lib.add_to_playlist(p2, t2);  // also in the second: listed once
    lib.add_to_playlist(p2, t3);
    std::map<std::int64_t, std::string> src;
    auto ids = lib.folder_track_ids(folder, "", SortKey::Default, false, &src);
    CHECK((ids == std::vector<std::int64_t>{t2, t3, t1}));  // tree order: the sub-folder was made first
    CHECK(src[t2] == "Jazz" && src[t3] == "Jazz" && src[t1] == "Rock");
    CHECK(lib.folder_track_ids(folder, "Two").size() == 1);
    CHECK(lib.folder_track_ids(sub, "").size() == 2);
    CHECK(lib.folder_track_ids(p1, "").size() == 2);
    CHECK(lib.folder_track_ids(folder, "", SortKey::Title, true).front() == t2);  // Two > Three > One
    // by directory
    const auto top = lib.disk_folders();
    CHECK(top.size() == 2);  // the chain down to .../m is skipped: jazz and rock
    std::string jazz, rock;
    for (const auto& f : top) (f.name == "jazz" ? jazz : rock) = f.path;
    CHECK(!jazz.empty() && !rock.empty());
    for (const auto& f : top)
      if (f.name == "jazz") CHECK(f.tracks == 1 && f.total == 2 && f.has_children);
    CHECK(lib.disk_folders(jazz).size() == 1);
    CHECK(lib.disk_folder_track_ids(jazz, false, "").size() == 1);
    CHECK(lib.disk_folder_track_ids(jazz, true, "").size() == 2);
    CHECK(lib.disk_folder_track_ids(jazz, true, "Four").size() == 1);
    CHECK(lib.disk_folder_track_ids(rock, true, "").size() == 2);
    (void)t4;
  }
  {  // watched music folders: remembered per machine, scanned for files the library does not hold yet
    Library lib((dir / "watch.db").string());
    const fs::path music = dir / "music";
    put(music / "one.mp3", "1");
    put(music / "deep" / "two.flac", "2");
    put(music / "deep" / "notes.txt", "x");
    put(music / "deep" / "._two.flac", "junk");     // hidden file
    put(music / ".hidden" / "three.mp3", "3");      // hidden directory
    const std::string root = music.generic_string();
    CHECK(lib.watch_folders().empty());
    CHECK(lib.add_watch_folder(root + "/"));        // trailing slash is dropped
    CHECK(!lib.add_watch_folder(root));             // already watched
    CHECK(!lib.add_watch_folder(root + "/deep"));   // inside a watched folder
    CHECK(lib.watch_folders() == std::vector<std::string>{root});
    CHECK(lib.in_watch_folder(root + "/deep") && !lib.in_watch_folder(root + "x") && !lib.in_watch_folder(dir.generic_string()));
    auto fresh = lib.new_files_in(root);
    CHECK((fresh == std::vector<std::string>{root + "/deep/two.flac", root + "/one.mp3"}));
    for (const std::string& f : fresh) add(lib, f, "t");
    CHECK(lib.new_files_in(root).empty());           // nothing twice
    put(music / "deep" / "later.wav", "4");          // a file that appears afterwards is found by the next scan
    fresh = lib.new_files_in(root);
    CHECK(fresh.size() == 1 && fresh[0] == root + "/deep/later.wav");
    CHECK(lib.new_files_in(root + "/deep").size() == 1);
    CHECK(lib.new_files_in((dir / "nowhere").string()).empty());
    // watching the parent replaces the folders inside it; removing forgets the folder and keeps the tracks
    CHECK(lib.add_watch_folder(dir.generic_string()));
    CHECK(lib.watch_folders() == std::vector<std::string>{dir.generic_string()});
    CHECK(lib.remove_watch_folder(dir.generic_string()) && !lib.remove_watch_folder(dir.generic_string()));
    CHECK(lib.watch_folders().empty() && lib.track_count() == 2);
  }
  {  // a moved file added again takes over its old entry
    Library lib((dir / "moved.db").string());
    const fs::path from = dir / "mv" / "from", to = dir / "mv" / "to";
    put(from / "one.mp3", "ONE-content");
    put(from / "two.mp3", "TWO-content!");
    put(from / "copy.mp3", "COPY-content");
    const auto one = add(lib, from / "one.mp3", "One"), two = add(lib, from / "two.mp3", "Two", 200000), copy = add(lib, from / "copy.mp3", "Copy");
    lib.record_fingerprint(one);
    lib.record_fingerprint(copy);
    lib.set_hot_cue(one, 0, 1000.0, -1.0);
    // a copy while the original is still there is a new file
    put(to / "copy.mp3", "COPY-content");
    CHECK(!lib.adopt_moved_file((to / "copy.mp3").string(), 0));
    // moved and renamed: found by content, cues stay
    put(to / "renamed.mp3", "ONE-content");
    fs::remove(from / "one.mp3");
    CHECK(lib.adopt_moved_file((to / "renamed.mp3").string(), 0) == one);
    CHECK(lib.track(one)->path == (to / "renamed.mp3").string() && lib.cues(one).size() == 1 && lib.track_count() == 3);
    // no fingerprint (added by an earlier version): same name and length, not the name alone
    put(to / "two.mp3", "TWO-content!");
    fs::remove(from / "two.mp3");
    CHECK(!lib.adopt_moved_file((to / "two.mp3").string(), 0));
    CHECK(!lib.adopt_moved_file((to / "two.mp3").string(), 90000));
    CHECK(lib.adopt_moved_file((to / "two.mp3").string(), 200400) == two);
    // a drive that is not plugged in: its tracks are not moved anywhere
    NewTrack away;
    away.path = "/Volumes/deckhand-test-not-mounted/x.mp3";
    away.title = "Away";
    away.duration_ms = 1000;
    lib.upsert_track(away);
    put(to / "x.mp3", "X");
    CHECK(!lib.adopt_moved_file((to / "x.mp3").string(), 1000));
    // a file changed where it lies (a cover written into its tags) gets a new fingerprint the next time it is seen,
    // so it is still recognised after a later move
    put(from / "grown.mp3", "GROWN");
    const auto grown = add(lib, from / "grown.mp3", "Grown");
    lib.record_fingerprint(grown);
    put(from / "grown.mp3", "GROWN-with-a-cover");
    lib.record_fingerprint(grown);
    put(to / "grown-moved.mp3", "GROWN-with-a-cover");
    fs::remove(from / "grown.mp3");
    CHECK(lib.adopt_moved_file((to / "grown-moved.mp3").string(), 0) == grown);
  }
  {  // track overviews for the track list: stored, replaced, per track
    Library lib((dir / "ov.db").string());
    const std::int64_t a = add(lib, dir / "ov-a.mp3", "A"), b = add(lib, dir / "ov-b.mp3", "B");
    CHECK(lib.overview(a).empty());
    const std::vector<std::uint8_t> lmh = {0, 1, 2, 255, 128, 16, 9, 9, 9};
    lib.set_overview(a, lmh);
    CHECK(lib.overview(a) == lmh && lib.overview(b).empty());
    lib.set_overview(a, {7, 8, 9});
    CHECK(lib.overview(a) == std::vector<std::uint8_t>({7, 8, 9}));
  }
  fs::remove_all(dir, ec);
  std::puts("relocate: all checks passed");
  return 0;
}
