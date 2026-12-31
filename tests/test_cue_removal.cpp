// Removed cues and loops stay removed: after a reload, after the track is analysed or added again, and after the same
// file is imported again.
#include <filesystem>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/import/interchange.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

namespace {
Cue memory(double start_ms, double end_ms = -1) {
  Cue c;
  c.kind = end_ms > start_ms ? CueKind::Loop : CueKind::Memory;
  c.start_ms = start_ms;
  c.end_ms = end_ms;
  return c;
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_cue_removal";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const std::string db = (dir / "library.db").string(), xml = (dir / "all.xml").string();
  NewTrack t;
  t.path = "/music/a.mp3";
  t.title = "a";
  t.duration_ms = 200000;
  std::int64_t id = 0;
  {
    Library lib(db);
    id = lib.upsert_track(t);
    lib.set_hot_cue(id, 0, 1000);
    lib.set_hot_cue(id, 1, 2000, 4000);
    lib.replace_memory_cues(id, {memory(3000), memory(5000, 6000)});
    CHECK(export_library_xml(lib, xml).ok);

    lib.clear_hot_cue(id, 1);
    lib.replace_memory_cues(id, {memory(3000)});  // one memory loop removed
    CHECK(lib.cues(id).size() == 2);
    CHECK(import_library_xml(lib, xml).ok);
    CHECK(lib.cues(id).size() == 2);
    lib.replace_memory_cues(id, {});  // the last memory cue too
  }
  {
    Library lib(db);  // reload
    CHECK(lib.cues(id).size() == 1);
    CHECK(lib.upsert_track(t) == id);  // added again
    lib.set_analysis_cues(id, 1500.0, 10.0);  // analysed again
    CHECK(lib.cues(id).size() == 1);
    const auto again = import_library_xml(lib, xml);
    CHECK(again.ok && again.cues == 0);
    CHECK(lib.cues(id).size() == 1);
    lib.clear_hot_cue(id, 0);
    CHECK(import_library_xml(lib, xml).ok);
    CHECK(lib.cues(id).empty());
    InterchangeImportOptions overwrite;  // asking for the file's cues brings them back
    overwrite.overwrite_cues = true;
    CHECK(import_library_xml(lib, xml, overwrite).ok);
    CHECK(lib.cues(id).size() == 4);
  }
  fs::remove_all(dir, ec);
  return 0;
}
