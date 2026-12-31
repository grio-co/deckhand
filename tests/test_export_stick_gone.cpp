// A destination that disappears while the export runs is reported as gone, not as whatever write failed next.
#include <filesystem>
#include <fstream>
#include <string>

#include "check.hpp"
#include "deckhand/export/export.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_stick_gone";
  const fs::path stick = dir / "stick";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(stick, ec);
  std::ofstream(dir / "a.mp3", std::ios::binary) << "not really audio";

  ExportTrack t;
  t.id = 1;
  t.source_path = (dir / "a.mp3").string();
  t.title = "a";

  ExportOptions opt;
  opt.destination = stick.string();
  opt.copy_audio = false;
  opt.stems.mixes = kMixAcapella;
  // The lookup runs inside the export: "pull the stick" there, leaving something that cannot be written into.
  opt.stems.lookup = [&](const ExportTrack&) {
    std::error_code e;
    fs::remove_all(stick, e);
    std::ofstream(stick, std::ios::binary) << "gone";
    return std::string();
  };
  std::string error;
  CHECK(!export_usb({t}, {ExportPlaylist{1, "List", 0, false, {1}}}, opt, error));
  CHECK(error.find("is gone") != std::string::npos);

  // A destination that was never there keeps the plain error.
  opt.stems = StemOptions{};
  opt.destination = (stick / "below").string();
  CHECK(!export_usb({t}, {}, opt, error));
  CHECK(!error.empty() && error.find("is gone") == std::string::npos);
  fs::remove_all(dir, ec);
  return 0;
}
