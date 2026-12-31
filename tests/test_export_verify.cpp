// The export's read-back check (a mismatch fails the export and leaves the previous library alone) and the
// experimental stick check.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/export/export_device.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;

namespace {

void le(std::ofstream& o, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) o.put(static_cast<char>((v >> (8 * i)) & 255));
}
// A tenth of a second of silence, stereo at 44.1 kHz; format 1 = integer PCM, 3 = float.
void write_wav(const fs::path& p, std::uint32_t format, std::uint32_t bytes_per_sample) {
  const std::uint32_t frames = 4410, align = 2 * bytes_per_sample, data = frames * align;
  std::ofstream o(p, std::ios::binary);
  o << "RIFF";
  le(o, 36 + data, 4);
  o << "WAVEfmt ";
  le(o, 16, 4), le(o, format, 2), le(o, 2, 2), le(o, 44100, 4), le(o, 44100 * align, 4), le(o, align, 2), le(o, bytes_per_sample * 8, 2);
  o << "data";
  le(o, data, 4);
  for (std::uint32_t i = 0; i < data; ++i) o.put(0);
}

std::string bytes_of(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool ends_with(const std::string& s, const std::string& tail) {
  return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

bool has(const DeviceReport& r, const std::string& code) {
  return std::any_of(r.problems.begin(), r.problems.end(), [&](const DeviceProblem& p) { return p.code == code; });
}

bool leftovers(const fs::path& root) {
  for (const auto& e : fs::recursive_directory_iterator(root))
    if (ends_with(e.path().string(), ".dhtmp") || ends_with(e.path().string(), ".dhold")) return true;
  return false;
}

}  // namespace

int main() {
  const fs::path root = fs::temp_directory_path() / ("dh_export_verify_" + std::to_string(std::hash<std::string>{}(__FILE__ __TIME__)));
  fs::remove_all(root);
  fs::create_directories(root / "music");
  write_wav(root / "music" / "plain.wav", 1, 2);
  write_wav(root / "music" / "float.wav", 3, 4);

  const auto track = [&](int id, const std::string& name) {
    ExportTrack t;
    t.id = id;
    t.source_path = (root / "music" / (name + ".wav")).string();
    t.title = name;
    t.artist = "Artist";
    t.duration_ms = 100;
    t.beats = {{0, 120.0, 1}};
    t.waveform.assign(15, WaveSample{10, 20, 30});
    return t;
  };
  ExportPlaylist list;
  list.id = 1;
  list.name = "Set";
  list.track_ids = {1, 2};
  std::vector<ExportTrack> tracks = {track(1, "plain"), track(2, "float")};

  ExportOptions options;
  options.destination = (root / "stick").string();
  std::string error;
  CHECK(export_usb(tracks, {list}, options, error));
  const fs::path stick = options.destination, pdb = stick / "PIONEER/rekordbox/export.pdb";
  const std::string good = bytes_of(pdb);
  CHECK(!good.empty());

  // A database that does not read back.
  tracks[0].title = "renamed";
  options.before_verify = [](const std::string& file) {
    if (ends_with(file, "export.pdb.dhtmp")) std::ofstream(file, std::ios::binary | std::ios::trunc) << "garbage";
  };
  CHECK(!export_usb(tracks, {list}, options, error));
  CHECK(error.find("export.pdb") != std::string::npos);
  CHECK(bytes_of(pdb) == good && !leftovers(stick));

  // A database that reads back fine but is not the one meant (the previous one, with a shorter playlist wanted).
  options.before_verify = [&good](const std::string& file) {
    if (ends_with(file, "export.pdb.dhtmp")) std::ofstream(file, std::ios::binary | std::ios::trunc) << good;
  };
  ExportPlaylist shorter = list;
  shorter.track_ids = {1};
  CHECK(!export_usb(tracks, {shorter}, options, error));
  CHECK(bytes_of(pdb) == good && !leftovers(stick));

  // A damaged analysis file.
  tracks[0].beats = {{10, 120.0, 1}};
  options.before_verify = [](const std::string& file) {
    if (ends_with(file, ".DAT.dhtmp")) fs::resize_file(file, fs::file_size(file) / 2);
  };
  CHECK(!export_usb(tracks, {list}, options, error));
  CHECK(error.find(".DAT") != std::string::npos);
  CHECK(bytes_of(pdb) == good && !leftovers(stick));

  // The stick check: a float WAV the club profile refuses, then a file that has gone.
  DeviceReport report;
  CHECK(!check_stick(stick.string(), "club", report));
  CHECK(has(report, "format.pcm.float"));
  CHECK(!has(report, "audio.missing") && !has(report, "playlist.missing_tracks"));
  ReadExport back;
  CHECK(read_export(stick.string(), back, error));
  CHECK(back.tracks.size() == 2);
  for (const ReadTrack& t : back.tracks) fs::remove(stick / fs::path(t.file_path).relative_path());
  CHECK(!check_stick(stick.string(), "club", report));
  CHECK(has(report, "audio.missing") && has(report, "playlist.missing_tracks"));
  CHECK(!check_stick(stick.string(), "no such player", report) && has(report, "profile.unknown"));

  fs::remove_all(root);
  std::printf("export verify ok\n");
  return 0;
}
