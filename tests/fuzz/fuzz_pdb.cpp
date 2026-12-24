// Fuzz target: export.pdb / exportExt.pdb page and table parsers (read-back parser, and the page walker the
// validator and the comparison harness share). In memory only. See docs/EXPORT.md, "Fuzzing".
#include <cstddef>
#include <cstdint>
#include <string>

#include "bytes.hpp"
#include "rawio.hpp"
#include "readback.hpp"

using namespace deckhand::usbexport;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const detail::Bytes db(data, data + size);
  {
    ReadExport out;
    std::string error;
    detail::parse_export_pdb(db, out, error);
  }
  {
    ReadExport out;
    detail::parse_ext_db(db, out);
  }
  {
    // Every present row's strings, as the validator and the comparison harness read them.
    detail::PdbFile f;
    if (f.load(db)) {
      std::size_t sink = 0;
      for (const auto& t : f.tables)
        for (const auto& row : t.rows) {
          if (!row.present) continue;
          const detail::View r{f.data, row.abs};
          for (int i = 0; i < 21; ++i) sink += detail::dsql_read(r, r.le16(0x5E + 2 * i), i == 0).text.size();
          sink += detail::dsql_read(r, 4).text.size() + detail::dsql_read(r, 8).text.size();
        }
      (void)sink;
    }
  }
  return 0;
}
