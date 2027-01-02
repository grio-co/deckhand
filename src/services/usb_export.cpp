#include "deckhand/services/usb_export.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <map>
#include <set>

#include "deckhand/audio/track.hpp"
#include "deckhand/library/palette.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/export/export_preflight.hpp"
#include "deckhand/export/export_stems.hpp"
#include "deckhand/log/log.hpp"

namespace deckhand {
namespace {

// ---- cache of what the export takes from decoding a file -----------------------------------------------------
// One file per source path (named by a hash of it), so a changed source overwrites its old entry. Layout, little
// endian: "DHXC", u32 version, u64 source size, i64 source mtime, u32 path length, path, u32 sample rate, u64 frames,
// u32 waveform points, 3 bytes per point, u64 FNV-1a of everything before it.

// Bump when decode_file() or build_waveform() changes what they produce, or when the layout changes.
constexpr std::uint32_t kExportCacheVersion = 1;
constexpr std::uint64_t kMaxCacheFileBytes = std::uint64_t{64} << 20;

struct DerivedAudio {
  std::uint32_t sample_rate = 0;
  std::uint64_t frames = 0;
  std::vector<usbexport::WaveSample> wave;
};

struct SourceStamp {
  std::uint64_t size = 0;
  std::int64_t mtime = 0;
};

bool stamp_of(const std::string& path, SourceStamp& out) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec) return false;
  const auto time = std::filesystem::last_write_time(path, ec);
  if (ec) return false;
  out.size = static_cast<std::uint64_t>(size);
  out.mtime = static_cast<std::int64_t>(time.time_since_epoch().count());
  return true;
}

std::uint64_t fnv1a(const char* data, std::size_t size) {
  std::uint64_t h = 0xcbf29ce484222325ull;
  for (std::size_t i = 0; i < size; ++i) {
    h ^= static_cast<unsigned char>(data[i]);
    h *= 0x100000001b3ull;
  }
  return h;
}

std::filesystem::path cache_file(const std::string& cache_dir, const std::string& source) {
  static const char* const kHex = "0123456789abcdef";
  const std::uint64_t h = fnv1a(source.data(), source.size());
  std::string name(16, '0');
  for (int i = 0; i < 16; ++i) name[static_cast<std::size_t>(i)] = kHex[(h >> (60 - 4 * i)) & 15];
  return std::filesystem::path(cache_dir) / (name + ".dhxc");
}

void put(std::string& out, std::uint64_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 255));
}

bool take(const std::string& in, std::size_t& at, int bytes, std::uint64_t& v) {
  if (in.size() - at < static_cast<std::size_t>(bytes)) return false;
  v = 0;
  for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[at + static_cast<std::size_t>(i)])) << (8 * i);
  at += static_cast<std::size_t>(bytes);
  return true;
}

// False for anything that is not a complete, intact entry for exactly this source.
bool load_derived(const std::filesystem::path& file, const std::string& source, const SourceStamp& stamp, DerivedAudio& out) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(file, ec);
  if (ec || size < 12 || size > kMaxCacheFileBytes) return false;
  std::ifstream f(file, std::ios::binary);
  std::string data(static_cast<std::size_t>(size), '\0');
  if (!f || !f.read(data.data(), static_cast<std::streamsize>(data.size()))) return false;

  const std::size_t body = data.size() - 8;
  std::size_t at = body;
  std::uint64_t sum = 0;
  if (!take(data, at, 8, sum) || sum != fnv1a(data.data(), body)) return false;
  data.resize(body);
  if (data.compare(0, 4, "DHXC") != 0) return false;
  at = 4;
  std::uint64_t version = 0, source_size = 0, mtime = 0, path_length = 0, rate = 0, frames = 0, points = 0;
  if (!take(data, at, 4, version) || version != kExportCacheVersion) return false;
  if (!take(data, at, 8, source_size) || source_size != stamp.size) return false;
  if (!take(data, at, 8, mtime) || mtime != static_cast<std::uint64_t>(stamp.mtime)) return false;
  if (!take(data, at, 4, path_length) || path_length != source.size() || data.size() - at < source.size()) return false;
  if (data.compare(at, source.size(), source) != 0) return false;
  at += source.size();
  if (!take(data, at, 4, rate) || rate == 0 || !take(data, at, 8, frames) || !take(data, at, 4, points)) return false;
  if (data.size() - at != points * 3) return false;
  out.sample_rate = static_cast<std::uint32_t>(rate);
  out.frames = frames;
  out.wave.resize(static_cast<std::size_t>(points));
  for (usbexport::WaveSample& w : out.wave) {
    w.low = static_cast<std::uint8_t>(data[at++]);
    w.mid = static_cast<std::uint8_t>(data[at++]);
    w.high = static_cast<std::uint8_t>(data[at++]);
  }
  return true;
}

// Written aside and renamed, so an entry is either whole or absent. A cache that cannot be written is not an error.
void store_derived(const std::filesystem::path& file, const std::string& source, const SourceStamp& stamp, const DerivedAudio& d) {
  std::string data = "DHXC";
  put(data, kExportCacheVersion, 4);
  put(data, stamp.size, 8);
  put(data, static_cast<std::uint64_t>(stamp.mtime), 8);
  put(data, source.size(), 4);
  data += source;
  put(data, d.sample_rate, 4);
  put(data, d.frames, 8);
  put(data, d.wave.size(), 4);
  for (const usbexport::WaveSample& w : d.wave) {
    data.push_back(static_cast<char>(w.low));
    data.push_back(static_cast<char>(w.mid));
    data.push_back(static_cast<char>(w.high));
  }
  put(data, fnv1a(data.data(), data.size()), 8);

  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  static std::atomic<unsigned> serial{0};
  std::filesystem::path tmp = file;
  tmp += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(serial.fetch_add(1)) + ".tmp";
  bool written = false;
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    written = f && f.write(data.data(), static_cast<std::streamsize>(data.size())) && f.flush();
  }
  if (written) std::filesystem::rename(tmp, file, ec);
  if (!written || ec) std::filesystem::remove(tmp, ec);
}

// Sample rate, length and waveform of a file: from the cache when the file is unchanged, else by decoding it.
bool derive_audio(const std::string& cache_dir, const std::string& source, DerivedAudio& out, UsbExportResult& result,
                  std::string& error) {
  SourceStamp before;
  const bool keyed = !cache_dir.empty() && stamp_of(source, before);
  const std::filesystem::path file = keyed ? cache_file(cache_dir, source) : std::filesystem::path();
  if (keyed && load_derived(file, source, before, out)) {
    ++result.cached;
    return true;
  }
  const std::shared_ptr<TrackAudio> audio = decode_file(source, error);
  if (!audio) return false;
  ++result.decoded;
  out.sample_rate = audio->sample_rate;
  out.frames = audio->frames;
  out.wave.clear();
  out.wave.reserve(audio->wave.size());
  for (const WavePoint& w : audio->wave) out.wave.push_back({w.low, w.mid, w.high});
  SourceStamp after;  // a file that changed while it was being read is not remembered
  if (keyed && stamp_of(source, after) && after.size == before.size && after.mtime == before.mtime)
    store_derived(file, source, before, out);
  return true;
}

}  // namespace

std::string default_export_cache_dir() {
  const auto env = [](const char* name) {
    const char* v = std::getenv(name);
    return std::string(v ? v : "");
  };
#if defined(_WIN32)
  const std::string base = env("LOCALAPPDATA");
  return base.empty() ? std::string() : (std::filesystem::path(base) / "DeckHand" / "export-cache").string();
#elif defined(__APPLE__)
  const std::string home = env("HOME");
  return home.empty() ? std::string() : (std::filesystem::path(home) / "Library/Caches/DeckHand/export").string();
#else
  std::string base = env("XDG_CACHE_HOME");
  if (base.empty() && !env("HOME").empty()) base = env("HOME") + "/.cache";
  return base.empty() ? std::string() : (std::filesystem::path(base) / "deckhand/export").string();
#endif
}

std::function<std::string(std::int64_t, const std::string&)> stem_lookup_from_data_dir(const std::string& data_dir) {
  namespace fs = std::filesystem;
  std::map<std::int64_t, std::string> keys;
  std::ifstream in(fs::path(data_dir) / "stems" / "tracks.tsv");
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ss(line);
    std::string id, key;
    if (std::getline(ss, id, '\t') && std::getline(ss, key, '\t') && key.size() == 64) {
      try {
        keys[std::stoll(id)] = key;
      } catch (...) {
      }
    }
  }
  return [keys, data_dir](std::int64_t id, const std::string&) -> std::string {
    const auto it = keys.find(id);
    if (it == keys.end()) return {};
    const fs::path p = fs::path(data_dir) / "stems" / it->second.substr(0, 2) / (it->second + ".dhstems");
    std::error_code ec;
    return fs::is_regular_file(p, ec) ? p.string() : std::string();
  };
}

bool export_library_to_usb(Library& lib, const UsbExportRequest& request, UsbExportResult& result, std::string& error,
                           const std::function<bool(int, int, const std::string&)>& progress) {
  using namespace usbexport;
  result = {};
  try {
    const std::vector<PlaylistNode> nodes = lib.playlists();
    std::map<std::int64_t, const PlaylistNode*> by_id;
    for (const auto& n : nodes) by_id[n.id] = &n;

    // Selected playlists plus the folders that contain them.
    std::set<std::int64_t> wanted;
    if (request.playlist_ids.empty()) {
      for (const auto& n : nodes) wanted.insert(n.id);
    } else {
      for (const auto id : request.playlist_ids) {
        for (std::int64_t p = id; p != 0 && by_id.count(p) && !wanted.count(p); p = by_id[p]->parent) wanted.insert(p);
      }
      // A selected folder brings its contents.
      bool grew = true;
      while (grew) {
        grew = false;
        for (const auto& n : nodes)
          if (!wanted.count(n.id) && wanted.count(n.parent) && by_id[n.parent]->is_folder &&
              std::find(request.playlist_ids.begin(), request.playlist_ids.end(), n.parent) != request.playlist_ids.end())
            grew = wanted.insert(n.id).second || grew;
      }
    }

    std::vector<ExportPlaylist> playlists;
    std::vector<std::int64_t> track_order;
    std::set<std::int64_t> track_seen;
    for (const auto& n : nodes) {
      if (!wanted.count(n.id)) continue;
      ExportPlaylist p;
      p.id = static_cast<int>(n.id);
      p.name = n.name;
      p.parent_id = static_cast<int>(n.parent);
      p.is_folder = n.is_folder;
      if (!n.is_folder) {
        for (const auto id : lib.playlist_track_ids(n.id)) {
          p.track_ids.push_back(static_cast<int>(id));
          if (track_seen.insert(id).second) track_order.push_back(id);
        }
      }
      playlists.push_back(std::move(p));
    }
    // Smart playlists are written as ordinary playlists holding the tracks they match now.
    {
      const bool everything = request.playlist_ids.empty() && request.smart_playlist_ids.empty();
      for (const SmartPlaylist& sp : lib.smart_playlists()) {
        if (!everything && std::find(request.smart_playlist_ids.begin(), request.smart_playlist_ids.end(), sp.id) == request.smart_playlist_ids.end()) continue;
        ExportPlaylist p;
        p.id = static_cast<int>(kSmartExportIdBase + sp.id);
        p.name = sp.name;
        p.parent_id = 0;
        for (const auto id : lib.query_ids(sp.rules, sp.match_all)) {
          p.track_ids.push_back(static_cast<int>(id));
          if (track_seen.insert(id).second) track_order.push_back(id);
        }
        playlists.push_back(std::move(p));
      }
    }
    if (playlists.empty() && request.playlist_ids.empty() && request.smart_playlist_ids.empty()) {  // no playlists at all: export the collection
      for (const auto& row : lib.tracks(0, "")) track_order.push_back(row.id);
    }

    std::vector<ExportTrack> tracks;
    const std::string cache_dir = request.cache_dir.empty() ? default_export_cache_dir() : request.cache_dir;
    std::set<std::int64_t> dropped;
    const int total = static_cast<int>(track_order.size());
    int done = 0;
    for (const auto id : track_order) {
      const auto row = lib.track(id);
      if (progress && !progress(done++, total, row ? row->title : std::string())) {
        error = "cancelled";
        return false;
      }
      if (!row) {
        dropped.insert(id);
        continue;
      }
      std::string decode_error;
      DerivedAudio audio;
      if (!derive_audio(cache_dir, row->path, audio, result, decode_error)) {
        dropped.insert(id);
        ++result.missing_files;
        if (result.missing.size() < 10) result.missing.push_back(row->path);
        DH_LOG(Warn, "export: skipping %s (%s)", row->path.c_str(), decode_error.c_str());
        continue;
      }
      ExportTrack t;
      t.id = static_cast<int>(id);
      t.source_path = row->path;
      t.title = row->title;
      t.artist = row->artist;
      t.album = row->album;
      t.genre = row->genre;
      t.key = row->key;
      t.bpm = row->bpm;
      t.rating = row->rating;
      t.comment = row->comment;
      if (row->color > 0) t.color_id = palette_nearest(row->color, 0, 8) + 1;
      t.sample_rate = static_cast<int>(audio.sample_rate);
      const double length_ms = static_cast<double>(audio.frames) / audio.sample_rate * 1000.0;
      t.duration_ms = static_cast<std::int64_t>(length_ms);
      std::error_code ec;
      const auto bytes = std::filesystem::file_size(row->path, ec);
      if (!ec && length_ms > 0) t.bitrate = static_cast<int>(static_cast<double>(bytes) * 8.0 / length_ms);

      const std::vector<BeatSection> grid = lib.beatgrid(id);
      for (std::size_t s = 0; s < grid.size(); ++s) {
        if (grid[s].bpm <= 0) continue;
        const double interval = 60000.0 / grid[s].bpm;
        const double end = s + 1 < grid.size() ? grid[s + 1].first_beat_ms : length_ms;
        int bar = grid[s].bar_beat;
        for (double ms = grid[s].first_beat_ms; ms < end - interval * 0.5; ms += interval) {
          t.beats.push_back({static_cast<std::int64_t>(std::llround(ms)), grid[s].bpm, bar});
          bar = bar % 4 + 1;
        }
      }
      for (const Cue& c : lib.cues(id)) {
        ExportCue e;
        e.hot = c.kind != CueKind::Memory && c.slot >= 0;
        e.slot = e.hot ? c.slot + 1 : 0;
        e.time_ms = static_cast<std::int64_t>(std::llround(c.start_ms));
        e.loop_end_ms = c.end_ms >= 0 ? static_cast<std::int64_t>(std::llround(c.end_ms)) : -1;
        e.label = c.label;
        if (c.color >= 0) {
          if (e.hot) {  // hot cues: the colour the player's pads light up in
            e.has_rgb = true;
            e.r = static_cast<std::uint8_t>((c.color >> 16) & 255);
            e.g = static_cast<std::uint8_t>((c.color >> 8) & 255);
            e.b = static_cast<std::uint8_t>(c.color & 255);
          } else {  // memory cues and loops: the nearest of the player's eight colours (palette rows 1..8)
            e.color_id = static_cast<std::uint8_t>(palette_nearest(c.color, 0, 8) + 1);
          }
        }
        t.cues.push_back(std::move(e));
      }
      t.waveform = std::move(audio.wave);
      tracks.push_back(std::move(t));
    }
    for (auto& p : playlists)
      std::erase_if(p.track_ids, [&](int id) { return dropped.count(id) != 0; });

    if (progress) progress(total, total, "");
    ExportOptions options;
    options.destination = request.destination;
    options.copy_audio = request.copy_audio;
    options.keep_existing = request.keep_existing;
    options.onelibrary_key_file = request.onelibrary_key_file;
    options.convert_incompatible = request.convert_incompatible;
    if (!request.player_profile.empty()) options.player_profile = request.player_profile;
    if (request.stem_mixes != 0 || !request.stem_mixes_by_playlist.empty()) {
      options.stems.mixes = request.stem_mixes;
      for (const auto& [id, m] : request.stem_mixes_by_playlist) options.stems.mixes_by_playlist[static_cast<int>(id)] = m;
      options.stems.bits = request.stem_bits;
      options.stems.placement = request.stems_inline ? StemPlacement::Inline : StemPlacement::MirrorFolder;
      if (!request.stems_folder.empty()) options.stems.folder_name = request.stems_folder;
      if (request.stem_lookup) {
        options.stems.lookup = [&request](const ExportTrack& t) { return request.stem_lookup(t.id, t.source_path); };
      }
    }
    ExportResult report;
    const bool exported = export_usb(tracks, playlists, options, error, report);
    result.report_json = report.report.to_json();
    result.converted = static_cast<int>(report.converted);
    result.remaining_will_not_play = static_cast<int>(report.remaining_will_not_play());
    result.stem_tracks = static_cast<int>(report.stems.tracks);
    for (const auto& n : report.stems.no_stems) result.no_stems.push_back(n.title + ": " + n.reason);
    result.cues_not_exported = static_cast<int>(report.cues_not_exported);
    result.required_bytes = report.required_bytes;
    result.available_bytes = report.available_bytes;
    if (!exported) return false;
    result.tracks = static_cast<int>(tracks.size());
    for (const auto& p : playlists) result.playlists += p.is_folder ? 0 : 1;
    DH_LOG(Info, "exported %d tracks and %d playlists to %s (%d files missing)", result.tracks, result.playlists,
           request.destination.c_str(), result.missing_files);
    return true;
  } catch (const std::exception& e) {
    error = e.what();
    return false;
  }
}

}  // namespace deckhand
