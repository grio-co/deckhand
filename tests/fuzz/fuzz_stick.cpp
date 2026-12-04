// Fuzz target: a whole small stick synthesised from the input, read with read_export, validate_export and
// compare_exports. The input is length-prefixed parts (fuzz_common.hpp): export.pdb, .DAT, .EXT, .2EX,
// exportExt.pdb. The analysis files are placed at the paths the database names (first four tracks, paths confined
// to the scratch folder). Files go to a per-process folder under the system temp folder. See docs/EXPORT.md.
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

#include "bytes.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/export/export_check.hpp"
#include "fuzz_common.hpp"
#include "readback.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const fs::path stick = dh_fuzz::scratch_dir() / "stick";
  std::error_code ec;
  fs::remove_all(stick, ec);
  const dh_fuzz::Parts p = dh_fuzz::split_parts(data, size, 5);
  if (p.present[0]) dh_fuzz::write_file(stick / "PIONEER/rekordbox/export.pdb", p.part[0]);
  if (p.present[4]) dh_fuzz::write_file(stick / "PIONEER/rekordbox/exportExt.pdb", p.part[4]);
  {
    ReadExport db;
    std::string error;
    detail::parse_export_pdb(p.part[0], db, error);
    std::set<std::string> placed;
    for (const ReadTrack& t : db.tracks) {
      if (placed.size() >= 4) break;
      const std::string rel = dh_fuzz::confined(t.analyze_path);
      if (rel.empty() || !placed.insert(rel).second) continue;
      fs::path dat = stick / rel, ext = dat, ex2 = dat;
      ext.replace_extension(".EXT");
      ex2.replace_extension(".2EX");
      if (p.present[1]) dh_fuzz::write_file(dat, p.part[1]);
      if (p.present[2]) dh_fuzz::write_file(ext, p.part[2]);
      if (p.present[3]) dh_fuzz::write_file(ex2, p.part[3]);
    }
  }
  const std::string root = stick.string();
  {
    ReadExport out;
    std::string error;
    read_export(root, out, error);
  }
  {
    ValidationReport rep;
    validate_export(root, rep);
    const std::string text = rep.text();
    (void)text;
  }
  {
    CompareReport rep;
    std::string error;
    if (compare_exports(root, root, rep, error)) {
      const std::string text = rep.text();
      (void)text;
    }
  }
  fs::remove_all(stick, ec);
  return 0;
}
