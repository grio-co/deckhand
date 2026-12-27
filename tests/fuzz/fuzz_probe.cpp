// Fuzz target: the audio header sniffer (probe_format) on an in-memory file. See docs/EXPORT.md, "Fuzzing".
#include <cstddef>
#include <cstdint>
#include <string>

#include "deckhand/export/format_probe.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const deckhand::usbexport::FormatInfo f = deckhand::usbexport::probe_format_bytes(data, size);
  const std::string d = deckhand::usbexport::describe_format(f);
  (void)d;
  return 0;
}
