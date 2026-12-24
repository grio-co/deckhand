// Fuzz target: one ANLZ file (.DAT, .EXT or .2EX by DH_FUZZ_ANLZ_KIND 0/1/2) through the read-back parser and
// the tag walker the validator and the comparison harness share. In memory only. See docs/EXPORT.md, "Fuzzing".
#include <cstddef>
#include <cstdint>
#include <string>

#include "bytes.hpp"
#include "rawio.hpp"
#include "readback.hpp"

#ifndef DH_FUZZ_ANLZ_KIND
#define DH_FUZZ_ANLZ_KIND 0
#endif

using namespace deckhand::usbexport;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const detail::Bytes bytes(data, data + size);
  {
    ReadTrack rt;
    std::string error;
    detail::parse_anlz(bytes, rt, DH_FUZZ_ANLZ_KIND, error);
  }
  {
    detail::AnlzInfo a;
    a.load(bytes);
    for (const char* cc : {"PPTH", "PQTZ", "PCOB", "PCO2", "PWV3"}) a.find(cc);
  }
  return 0;
}
