// The export's cache of decoded length and waveform (services/usb_export): an unchanged file is not decoded again, a
// changed file or a damaged cache entry is.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/services/usb_export.hpp"

using namespace deckhand;
namespace fs = std::filesystem;
namespace ux = deckhand::usbexport;

namespace {

void le(std::ofstream& o, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) o.put(static_cast<char>((v >> (8 * i)) & 255));
}
// 16-bit stereo at 44.1 kHz.
void write_wav(const fs::path& p, std::uint32_t seconds) {
  const std::uint32_t frames = seconds * 44100, data = frames * 4;
  std::ofstream o(p, std::ios::binary | std::ios::trunc);
  o << "RIFF";
  le(o, 36 + data, 4);
  o << "WAVEfmt ";
  le(o, 16, 4), le(o, 1, 2), le(o, 2, 2), le(o, 44100, 4), le(o, 44100 * 4, 4), le(o, 4, 2), le(o, 16, 2);
  o << "data";
  le(o, data, 4);
  for (std::uint32_t i = 0; i < frames; ++i) {
    const auto v = static_cast<std::uint32_t>(static_cast<std::int16_t>(8000 * std::sin(i * 0.05)));
    le(o, v, 2), le(o, v, 2);
  }
}

}  // namespace

int main() {
  const fs::path root = fs::temp_directory_path() / ("dh_export_cache_" + std::to_string(std::hash<std::string>{}(__FILE__ __TIME__)));
  fs::remove_all(root);
  fs::create_directories(root / "music");
  {  // the library closes before the folder is removed: Windows will not delete an open file
  Library lib((root / "library.db").string());
  for (const char* name : {"One", "Two"}) {
    const std::string title = name;
    NewTrack t;
    t.path = (root / "music" / (title + ".wav")).string();
    write_wav(t.path, 2);
    t.title = title;
    t.artist = "Artist";
    lib.upsert_track(t);
  }

  int run_number = 0;
  const auto run = [&](UsbExportResult& res) {
    UsbExportRequest q;
    q.destination = (root / ("stick" + std::to_string(++run_number))).string();
    q.cache_dir = (root / "cache").string();
    fs::create_directories(q.destination);
    std::string error;
    const bool ok = export_library_to_usb(lib, q, res, error);
    if (!ok) std::fprintf(stderr, "export failed: %s\n", error.c_str());
    CHECK(ok);
    ux::ReadExport back;
    CHECK(ux::read_export(q.destination, back, error));
    CHECK(back.tracks.size() == 2);
    return back;
  };
  const auto entries = [&] {
    std::vector<fs::path> out;
    for (const auto& e : fs::directory_iterator(root / "cache")) out.push_back(e.path());
    return out;
  };

  UsbExportResult res;
  const ux::ReadExport first = run(res);
  CHECK(res.decoded == 2 && res.cached == 0);
  CHECK(entries().size() == 2);  // nothing temporary left behind

  const ux::ReadExport second = run(res);
  CHECK(res.decoded == 0 && res.cached == 2);
  for (std::size_t i = 0; i < 2; ++i) {
    CHECK(second.tracks[i].track.duration_ms == first.tracks[i].track.duration_ms);
    CHECK(second.tracks[i].track.sample_rate == first.tracks[i].track.sample_rate);
    CHECK(!second.tracks[i].pwv3.empty() && second.tracks[i].pwv3 == first.tracks[i].pwv3);
    CHECK(second.tracks[i].pwv5 == first.tracks[i].pwv5);
  }

  // Damaged entries: one cut short, one with a flipped byte.
  const std::vector<fs::path> files = entries();
  fs::resize_file(files[0], fs::file_size(files[0]) / 2);
  {
    std::fstream f(files[1], std::ios::binary | std::ios::in | std::ios::out);
    f.seekg(40);
    const char c = static_cast<char>(f.get() ^ 0x5A);
    f.seekp(40);
    f.put(c);
  }
  run(res);
  CHECK(res.decoded == 2 && res.cached == 0);
  run(res);
  CHECK(res.decoded == 0 && res.cached == 2);

  // A changed source is decoded again, the other one is not.
  write_wav(root / "music" / "One.wav", 3);
  run(res);
  CHECK(res.decoded == 1 && res.cached == 1);

  }
  fs::remove_all(root);
  std::printf("export cache ok\n");
  return 0;
}
