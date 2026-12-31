// The compatibility report before a USB export (export_report.hpp).
#include "export_report.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>

#include "deckhand/core/utf8_path.hpp"
#include "deckhand/export/export.hpp"

namespace deckhand {

using namespace usbexport;

namespace {

// The same selection as export_library_to_usb: chosen playlists with their folders, a chosen folder with its contents.
std::set<std::int64_t> wanted_nodes(const std::vector<PlaylistNode>& nodes, const UsbExportRequest& request) {
  std::map<std::int64_t, const PlaylistNode*> by_id;
  for (const auto& n : nodes) by_id[n.id] = &n;

  std::set<std::int64_t> wanted;
  if (request.playlist_ids.empty()) {
    for (const auto& n : nodes) wanted.insert(n.id);
  } else {
    for (const auto id : request.playlist_ids)
      for (std::int64_t p = id; p != 0 && by_id.count(p) && !wanted.count(p); p = by_id[p]->parent) wanted.insert(p);
    bool grew = true;
    while (grew) {
      grew = false;
      for (const auto& n : nodes)
        if (!wanted.count(n.id) && wanted.count(n.parent) && by_id[n.parent]->is_folder &&
            std::find(request.playlist_ids.begin(), request.playlist_ids.end(), n.parent) != request.playlist_ids.end())
          grew = wanted.insert(n.id).second || grew;
    }
  }
  return wanted;
}

// "Folder/Sub/Name" for a playlist whose parents are in `parents` (id -> name, parent id).
std::string path_of(const std::map<std::int64_t, std::pair<std::string, std::int64_t>>& parents, const std::string& name, std::int64_t parent) {
  std::string out = name;
  for (int depth = 0; depth < 64; ++depth) {  // a damaged stick can hold a cycle
    const auto it = parents.find(parent);
    if (it == parents.end()) break;
    out = it->second.first + "/" + out;
    parent = it->second.second;
  }
  return out;
}

}  // namespace

void check_destination_library(Library& lib, const UsbExportRequest& request, ExportReport& report) {
  namespace fs = std::filesystem;
  report.other_playlists.clear();
  report.keep_playlists = request.keep_existing;
  report.extras_dropped = false;
  report.unreadable_library = report.other_library = report.onelibrary_replaced = false;
  const fs::path dir = fs::path(utf8_path(request.destination)) / "PIONEER" / "rekordbox";
  std::error_code ec;
  const bool one = fs::exists(dir / "exportLibrary.db", ec);
  report.other_library = one && request.onelibrary_key_file.empty();
  report.onelibrary_replaced = one && !request.onelibrary_key_file.empty();
  if (!fs::exists(dir / "export.pdb", ec)) return;
  ReadExport stick;
  std::string error;
  if (!read_export_index(request.destination, stick, error)) {
    report.unreadable_library = true;
    return;
  }

  const std::vector<PlaylistNode> nodes = lib.playlists();
  const std::set<std::int64_t> wanted = wanted_nodes(nodes, request);
  std::map<std::int64_t, std::pair<std::string, std::int64_t>> mine, theirs;
  for (const PlaylistNode& n : nodes) mine[n.id] = {n.name, n.parent};
  for (const ExportPlaylist& p : stick.playlists) theirs[p.id] = {p.name, p.parent_id};
  std::set<std::string> kept;
  for (const PlaylistNode& n : nodes)
    if (!n.is_folder && wanted.count(n.id)) kept.insert(path_of(mine, n.name, n.parent));
  const bool everything = request.playlist_ids.empty() && request.smart_playlist_ids.empty();
  for (const SmartPlaylist& sp : lib.smart_playlists())
    if (everything || std::find(request.smart_playlist_ids.begin(), request.smart_playlist_ids.end(), sp.id) != request.smart_playlist_ids.end())
      kept.insert(sp.name);
  const bool stems = request.stem_mixes != 0 || !request.stem_mixes_by_playlist.empty();
  for (const ExportPlaylist& p : stick.playlists) {
    if (p.is_folder) continue;
    const std::string path = path_of(theirs, p.name, p.parent_id);
    if (stems && path.rfind(request.stems_folder + "/", 0) == 0) continue;  // the stem mirror is written again
    if (!kept.count(path)) report.other_playlists.push_back(path);
  }
  constexpr std::size_t kArtworkTable = 13;
  report.extras_dropped = report.keep_playlists && !report.other_playlists.empty() && stick.table_rows.size() > kArtworkTable &&
                          stick.table_rows[kArtworkTable] > 0;
}

std::string onelibrary_key_file(const std::string& data_dir) {
  const std::string path = data_dir + "/onelibrary.key";
  std::error_code ec;
  return std::filesystem::exists(utf8_path(path), ec) ? path : std::string();
}

std::vector<usbexport::ExportTrack> export_selection_tracks(Library& lib, const UsbExportRequest& request) {
  const std::vector<PlaylistNode> nodes = lib.playlists();
  const std::set<std::int64_t> wanted = wanted_nodes(nodes, request);
  std::vector<std::int64_t> order;
  std::set<std::int64_t> seen;
  bool any_playlist = false;
  for (const auto& n : nodes) {
    if (!wanted.count(n.id)) continue;
    any_playlist = true;
    if (n.is_folder) continue;
    for (const auto id : lib.playlist_track_ids(n.id))
      if (seen.insert(id).second) order.push_back(id);
  }
  {
    const bool everything = request.playlist_ids.empty() && request.smart_playlist_ids.empty();
    for (const SmartPlaylist& sp : lib.smart_playlists()) {
      if (!everything && std::find(request.smart_playlist_ids.begin(), request.smart_playlist_ids.end(), sp.id) == request.smart_playlist_ids.end()) continue;
      any_playlist = true;
      for (const auto id : lib.query_ids(sp.rules, sp.match_all))
        if (seen.insert(id).second) order.push_back(id);
    }
  }
  if (!any_playlist && request.playlist_ids.empty() && request.smart_playlist_ids.empty())
    for (const auto& row : lib.tracks(0, "")) order.push_back(row.id);

  std::vector<usbexport::ExportTrack> out;
  for (const auto id : order) {
    const auto row = lib.track(id);
    if (!row) continue;
    ExportTrack t;
    t.id = static_cast<int>(id);
    t.source_path = row->path;
    t.title = row->title;
    t.artist = row->artist;
    t.album = row->album;
    for (const Cue& c : lib.cues(id)) {
      ExportCue e;
      e.hot = c.kind != CueKind::Memory && c.slot >= 0;
      e.slot = e.hot ? c.slot + 1 : 0;
      e.time_ms = static_cast<std::int64_t>(c.start_ms);
      t.cues.push_back(std::move(e));
    }
    out.push_back(std::move(t));
  }
  return out;
}

ExportReport build_export_report(const PreflightReport& rep, const std::vector<usbexport::ExportTrack>& tracks, const PlayerProfile& profile, bool convert) {
  ExportReport out;
  out.profile = rep.profile_id;
  out.convert = convert;
  out.tracks = tracks.size();
  std::map<int, const ExportTrack*> by_id;
  for (const ExportTrack& t : tracks) by_id[t.id] = &t;
  std::map<int, const TrackPreflight*> checked;
  for (const TrackPreflight& t : rep.tracks) checked[t.track_id] = &t;
  for (const ExportTrack& et : tracks) {
    ExportReportRow row;
    row.track_id = et.id;
    row.title = et.title;
    row.artist = et.artist;
    row.cues_beyond = static_cast<int>(hot_cues_beyond_format(et));
    const auto it = checked.find(et.id);
    if (it != checked.end()) {
      const TrackPreflight& t = *it->second;
      bool fixable_issue = false;
      for (const PreflightIssue& i : t.issues) {
        if (i.id != "cues.not_exported") row.problems.push_back(i.message);
        if (i.verdict > row.verdict && i.id != "cues.not_exported") row.verdict = i.verdict;
        fixable_issue = fixable_issue || (i.fixable && i.verdict == Verdict::WillNotPlay);
      }
      if (row.verdict == Verdict::WillNotPlay) {
        ConversionPlan plan;
        if (t.fixable || fixable_issue) {
          if (convert && plan_pcm24_conversion(t.format, profile, plan)) {
            row.fix = ExportReportRow::Fix::Convert;
            char b[96];
            std::snprintf(b, sizeof b, "%.1f kHz, %d ch, 24-bit, %.1f MB", plan.sample_rate / 1000.0, plan.channels,
                          static_cast<double>(plan.out_bytes) / 1048576.0);
            row.fix_detail = b;
          } else {
            row.fix = convert ? ExportReportRow::Fix::CannotFix : ExportReportRow::Fix::ConvertOff;
          }
        } else {
          row.fix = ExportReportRow::Fix::CannotFix;
        }
      }
      if (row.verdict == Verdict::WillNotPlay) {
        ++out.will_not_play;
        if (row.fix != ExportReportRow::Fix::CannotFix) ++out.fixable;
      } else if (row.verdict == Verdict::Warning) {
        ++out.warnings;
      }
    }
    if (row.cues_beyond > 0) {
      ++out.cue_tracks;
      out.cues_total += static_cast<std::size_t>(row.cues_beyond);
    }
    if (!row.problems.empty() || row.cues_beyond > 0) out.rows.push_back(std::move(row));
  }
  return out;
}

ExportReport check_export(Library& lib, const UsbExportRequest& request) {
  const std::vector<ExportTrack> tracks = export_selection_tracks(lib, request);
  const PlayerProfile* profile = request.player_profile.empty() ? nullptr : find_player_profile(request.player_profile);
  if (!profile) profile = &default_player_profile();
  const PreflightReport rep = preflight_export(tracks, *profile);
  ExportReport out = build_export_report(rep, tracks, *profile, request.convert_incompatible);
  check_destination_library(lib, request, out);
  return out;
}

}  // namespace deckhand
