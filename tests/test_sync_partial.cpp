// Sync when files arrive late or in pieces, and cue removals that arrive by sync.
#include <algorithm>
#include <string>
#include <vector>

#include "../src/sync/format.hpp"
#include "sync_dev.hpp"

using namespace syncdev;
namespace dt = deckhand::sync::detail;

namespace {
Cue memory(double start_ms) {
  Cue c;
  c.kind = CueKind::Memory;
  c.start_ms = start_ms;
  return c;
}

dt::RegRec reg(char kind, const std::string& eid, const std::string& field, const dt::Val& v) {
  dt::RegRec r;
  r.kind = kind;
  r.eid = eid;
  r.field = field;
  r.st = {1'700'000'000'500ll, 0, "feedfeedfeedfeed"};
  r.v = v;
  return r;
}
std::string file_of(std::uint64_t seq, const std::vector<dt::RegRec>& regs) {
  dt::FileHeader h;
  h.device_id = "feedfeedfeedfeed";
  h.device_name = "Other";
  h.seq = seq;
  dt::FileWriter w(h);
  for (const auto& r : regs) w.add(r);
  return w.finish();
}

void test_removed_cue_stays_removed() {
  Scenario s("cuegone");
  Dev& a = s.add("A");
  Dev& b = s.add("B");
  const auto ia = add_track(a, 1, "One");
  const auto ib = add_track(b, 1, "One");
  a.lib->set_hot_cue(ia, 0, 1000);
  a.lib->replace_memory_cues(ia, {memory(3000)});
  s.sync_all();
  CHECK(b.lib->cues(ib).size() == 2);
  adv();
  a.lib->clear_hot_cue(ia, 0);
  a.lib->replace_memory_cues(ia, {});
  s.sync_all();
  CHECK(b.lib->cues(ib).empty());
  Cue hot = memory(1000);
  hot.slot = 0;
  CHECK(b.lib->cue_was_removed(ib, hot));
  CHECK(b.lib->cue_was_removed(ib, memory(3000)));
}

void test_cues_before_their_track() {
  Scenario s("split");
  Dev& a = s.add("A", false);
  a.cfg.max_log_bytes = 200;  // many small files
  a.start();
  Dev& b = s.add("B");
  for (int i = 1; i <= 3; ++i) a.lib->set_hot_cue(add_track(a, i, "T" + std::to_string(i)), 0, 1000.0 * i);
  a.lib->add_history(a.lib->begin_history_session(), 1, "A", 5);  // the first track added
  a.sync();
  // The files naming tracks are still on their way.
  const fs::path dir = fs::path(s.folder) / "DeckHandSync" / "v1" / a.eng->status().device_id;
  const fs::path hold = fs::path(s.root) / "hold";
  fs::create_directories(hold);
  std::vector<fs::path> late;
  for (const auto& e : fs::directory_iterator(dir)) {
    const auto pf = dt::parse_file(read_bytes(e.path().string()));
    if (std::any_of(pf.regs.begin(), pf.regs.end(), [](const dt::RegRec& r) { return r.kind == 'T'; })) late.push_back(e.path());
  }
  CHECK(!late.empty());
  for (const auto& p : late) fs::rename(p, hold / p.filename());
  b.sync();
  b.sync();
  for (const auto& p : late) fs::rename(hold / p.filename(), p);
  b.sync();
  b.sync();
  a.sync();
  CHECK(b.count("SELECT count(*) FROM cues") == 3);
  CHECK(a.count("SELECT count(*) FROM cues") == 3);
  CHECK(b.count("SELECT count(*) FROM history WHERE track_id IS NOT NULL") == 1);
}

void test_full_size_but_unfinished_file() {
  Scenario s("zeros");
  Dev& a = s.add("A");
  const fs::path dir = fs::path(s.folder) / "DeckHandSync" / "v1" / "feedfeedfeedfeed";
  fs::create_directories(dir);
  const std::string whole = file_of(1, {reg('G', "ui.skin", "v", dt::Val::text("neon"))});
  write_bytes((dir / "00000001.dhlog").string(), std::string(whole.size(), '\0'));
  CHECK(a.sync().files_corrupt == 1);
  write_bytes((dir / "00000001.dhlog").string(), whole);
  a.sync();
  CHECK(a.lib->setting("ui.skin") == "neon");
}

void test_folder_arrives_after_its_child() {
  Scenario s("parent");
  Dev& a = s.add("A");
  const fs::path dir = fs::path(s.folder) / "DeckHandSync" / "v1" / "feedfeedfeedfeed";
  fs::create_directories(dir);
  write_bytes((dir / "00000001.dhlog").string(),
              file_of(1, {reg('P', "feedfeedfeedfeed:2", "name", dt::Val::text("Child")),
                          reg('P', "feedfeedfeedfeed:2", "parent", dt::Val::text("feedfeedfeedfeed:1")),
                          reg('P', "feedfeedfeedfeed:2", "pos", dt::Val::text("V"))}));
  a.sync();
  a.sync();
  write_bytes((dir / "00000002.dhlog").string(),
              file_of(2, {reg('P', "feedfeedfeedfeed:1", "name", dt::Val::text("Folder")),
                          reg('P', "feedfeedfeedfeed:1", "is_folder", dt::Val::integer(1)),
                          reg('P', "feedfeedfeedfeed:1", "pos", dt::Val::text("V"))}));
  a.sync();
  a.sync();
  CHECK(a.count("SELECT count(*) FROM playlists c JOIN playlists p ON p.id = c.parent_id"
                " WHERE c.name = 'Child' AND p.name = 'Folder'") == 1);
}
}  // namespace

int main() {
  test_removed_cue_stays_removed();
  test_cues_before_their_track();
  test_full_size_but_unfinished_file();
  test_folder_arrives_after_its_child();
  std::puts("sync partial: all checks passed");
  return 0;
}
