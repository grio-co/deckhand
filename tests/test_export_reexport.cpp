// A re-export of unchanged tracks leaves their analysis files alone. Prints how long it takes.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/export/export.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;

int main() {
  const fs::path tmp = fs::temp_directory_path() / ("deckhand_reexport_test_" + std::to_string(std::random_device{}()));
  fs::create_directories(tmp / "src");
  std::vector<ExportTrack> tracks;
  ExportPlaylist list;
  list.id = 1;
  list.name = "All";
  for (int i = 1; i <= 200; ++i) {
    ExportTrack t;
    t.id = i;
    const fs::path p = tmp / "src" / ("song" + std::to_string(i) + ".mp3");
    std::ofstream(p, std::ios::binary) << "audio" << i;
    t.source_path = p.string();
    t.title = "Track " + std::to_string(i);
    t.artist = "Artist " + std::to_string(i % 20);
    t.bpm = 120;
    t.duration_ms = 240000;
    t.sample_rate = 44100;
    t.waveform.resize(36000);
    for (int b = 0; b < 480; ++b) t.beats.push_back({static_cast<std::int64_t>(b) * 500, 120.0, b % 4 + 1});
    list.track_ids.push_back(i);
    tracks.push_back(std::move(t));
  }

  ExportOptions o;
  o.destination = (tmp / "stick").string();
  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(export_usb(tracks, {list}, o, err));
  const auto t1 = std::chrono::steady_clock::now();

  // Dated back, so that a rewrite would show.
  const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(48);
  std::vector<fs::path> analysis;
  for (const auto& e : fs::recursive_directory_iterator(tmp / "stick" / "PIONEER" / "USBANLZ"))
    if (e.is_regular_file()) analysis.push_back(e.path());
  CHECK(analysis.size() >= tracks.size() * 2);
  for (const auto& p : analysis) fs::last_write_time(p, old_time);
  const auto stamped = fs::last_write_time(analysis.front());

  const auto t2 = std::chrono::steady_clock::now();
  CHECK(export_usb(tracks, {list}, o, err));
  const auto t3 = std::chrono::steady_clock::now();
  for (const auto& p : analysis) CHECK(fs::last_write_time(p) == stamped);

  const double first = std::chrono::duration<double>(t1 - t0).count(), again = std::chrono::duration<double>(t3 - t2).count();
  std::printf("export of %zu tracks: %.2f s, again unchanged: %.2f s\n", tracks.size(), first, again);
  CHECK(again < 60.0);

  // A changed cue is still written.
  ExportCue cue;
  cue.time_ms = 1000;
  tracks.front().cues.push_back(cue);
  CHECK(export_usb(tracks, {list}, o, err));
  std::size_t rewritten = 0;
  for (const auto& p : analysis) rewritten += fs::last_write_time(p) != stamped;
  CHECK(rewritten >= 1 && rewritten <= 3);

  std::error_code ec;
  fs::remove_all(tmp, ec);
  return 0;
}
