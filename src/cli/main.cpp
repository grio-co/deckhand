// deckhandctl: library tools without the UI.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <string>
#include <vector>

#include <chrono>
#include <thread>

#include "deckhand/api/auth.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/import/import.hpp"
#include "deckhand/import/interchange.hpp"
#include "deckhand/library/backup.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/midi/controller.hpp"
#include "deckhand/log/log.hpp"
#include "deckhand/export/export_check.hpp"
#include "deckhand/export/export_device.hpp"
#include "deckhand/export/export_stems.hpp"
#include "deckhand/services/usb_export.hpp"

using namespace deckhand;

namespace {

#if defined(_WIN32)
std::string env_or(const char* name, const std::string& fallback) {
  const char* v = std::getenv(name);
  return v && *v ? v : fallback;
}
std::string home() { return env_or("USERPROFILE", "."); }
std::string default_data_dir() { return env_or("APPDATA", home()) + "\\DeckHand"; }
// The source library lives in the roaming profile on Windows.
std::string source_library_dir() { return env_or("APPDATA", home()) + "\\Pioneer\\rekordbox"; }
#else
std::string home() {
  const char* h = std::getenv("HOME");
  return h ? h : ".";
}
std::string default_data_dir() { return home() + "/Library/Application Support/DeckHand"; }
std::string source_library_dir() { return home() + "/Library/Pioneer/rekordbox"; }
#endif

std::string read_file_trimmed(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
  return s;
}

const char* arg_value(int argc, char** argv, const char* name, const char* fallback) {
  for (int i = 2; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
  return fallback;
}

int usage() {
  std::fprintf(stderr,
               "usage: deckhandctl <command> [options]\n"
               "  import     [--source DB] [--key-file FILE] [--analysis DIR] [--data DIR] [--overwrite-edits]\n"
               "  playlists  [--data DIR]\n"
               "  playlist-trash   [--data DIR]   deleted playlists, folders and smart playlists kept for restore (30 days)\n"
               "  restore-playlist TRASH_ID   [--data DIR]   put one back (contents, order, place, rules; the top level if its folder is gone)\n"
               "  purge-playlist-trash [--id TRASH_ID] [--days N]   drop one entry, or those older than N days (default 0 = all)   [--data DIR]\n"
               "  list       [--playlist ID] [--search TEXT] [--data DIR]\n"
               "  export DIR [--playlist ID] [--no-copy 1] [--convert 1] [--profile ID] [--data DIR]   write a club-player USB export\n"
               "      [--onelibrary-key FILE]   experimental: also write the OneLibrary database, with the key in FILE\n"
               "         [--stems off|acapella+instrumental|all|LIST] [--stem-bits 16|24] [--stems-inline 1] [--stems-folder NAME]   stems as extra tracks\n"
               "  verify-device DIR [--no-audio 1]   pre-gig check of an exported stick\n"
               "  check-stick DIR [--profile ID]   experimental: missing files, playlists that lose tracks, formats a player cannot read\n"
               "  compare-export REFERENCE OURS [--validate 1]   field-by-field comparison with another program's export (reads both only)\n"
               "  backup-device DIR BACKUPS [--audio 1]   dated, verified backup of the stick's library (and audio)\n"
               "  restore-device BACKUP DIR [--force 1] [--no-audio 1]   put a backup back (refuses over an existing library)\n"
               "  list-device-backups BACKUPS\n"
               "  export-xml FILE [--playlist ID]     write the library as DJ library XML (collection, grids, cues, playlists)\n"
               "  import-xml FILE [--dry-run 1] [--overwrite-metadata 1] [--overwrite-cues 1] [--overwrite-grid 1] [--no-merge 1]\n"
               "  export-m3u8 FILE|DIR [--playlist ID] [--relative 1]   one playlist to a file, or (no --playlist) all into a folder\n"
               "  import-m3u8 FILE [--name NAME] [--parent ID] [--dry-run 1]\n"
               "  import-traktor COLLECTION.nml [--dry-run 1]\n"
               "  import-serato FOLDER [--dry-run 1]   the _Serato_ folder or the folder that holds it\n"
               "  import-serato-history PATH [--dry-run 1]   experimental: Serato session files into the play history\n"
               "  duplicates [--mode exact|likely|all] [--same-bpm 1] [--same-key 1] [--no-hash 1]   list duplicate groups (hashes files that share a size first)\n"
               "  relocate FOLDER... [--apply 1] [--name-only 1]   find moved files of missing tracks (dry run unless --apply 1)\n"
               "  merge-duplicates KEEP_ID REMOVE_ID[,ID...] [--copy-cues missing|all|none] [--dry-run 1]   removed tracks go to the trash; files stay\n"
               "  strip-analysis --kinds grid,key,loudness,waveform,first_sound,phrases,vocals,stems  (--ids 1,2 | --playlist ID | --search TEXT | --all 1) [--force 1] [--dry-run 1]\n"
               "  backup                       copy the library into backups/   [--data DIR]\n"
               "  backups                      list the copies, newest first    [--data DIR]\n"
               "  restore FILE                 replace the library with a copy (quit DeckHand first)   [--data DIR]\n"
               "  token list | create NAME SCOPE[,SCOPE...] | revoke ID   [--data DIR]   API access tokens\n"
               "  devices                      list audio outputs\n"
               "  midi                         list connected MIDI input devices\n"
               "  capture    info|repair|split|edit ...   analogue-input recordings: stats, header repair, track splitting, edited export (see docs/CAPTURE.md)\n"
               "  metadata   status|enable|disable|fill ...   opt-in tag fill from MusicBrainz (off by default; see docs/METADATA.md)\n"
               "  hid                          list HID devices (vid:pid, usage, product); keyboards and mice are left out, nothing is opened\n"
               "  play FILE  [--seconds N] [--silent 1] [--device NAME]   decode and play through the engine\n");
  return 2;
}

}  // namespace

int capture_command(int argc, char** argv);  // src/cli/capture_cmd.cpp
int metadata_command(int argc, char** argv);  // src/cli/metadata_cmd.cpp

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string cmd = argv[1];
  if (cmd == "capture") return capture_command(argc, argv);
  if (cmd == "metadata") return metadata_command(argc, argv);
  if (cmd == "devices") {
    for (const auto& d : Engine::output_devices()) std::printf("%s\n", d.c_str());
    return 0;
  }
  if (cmd == "midi") {
    auto io = create_midi_io([](const std::string&, const std::uint8_t*, std::size_t) {}, [] {});
    if (!io) return 1;
    for (const auto& d : io->devices()) std::printf("%s\n", d.c_str());
    return 0;
  }
  if (cmd == "hid") {
    auto io = create_hid_io([](const std::string&, int, const std::uint8_t*, std::size_t) {}, [] {});
    if (!io) {
      std::fprintf(stderr, "HID is not available on this platform\n");
      return 1;
    }
    io->set_matches({HidMatch{}});  // every device; enumerating opens nothing
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // the platform lists devices in the background
    for (const auto& d : io->devices()) {
      if (hid_usage_refused(d.usage_page, d.usage)) continue;  // keyboards, keypads, mice and pointers are never listed
      std::printf("%04x:%04x  usage %04x/%04x  %s%s%s\n", d.vid, d.pid, d.usage_page, d.usage, d.product.c_str(),
                  d.manufacturer.empty() ? "" : "  by ", d.manufacturer.c_str());
    }
    return 0;
  }
  if (cmd == "verify-device" && argc >= 3) {
    usbexport::DeviceReport rep;
    usbexport::VerifyOptions vo;
    vo.check_audio = !std::atoi(arg_value(argc, argv, "--no-audio", "0"));
    usbexport::verify_device(argv[2], rep, vo);
    std::printf("%s", rep.text().c_str());
    return rep.ok ? 0 : 1;
  }
  if (cmd == "check-stick" && argc >= 3) {
    usbexport::DeviceReport rep;
    usbexport::check_stick(argv[2], arg_value(argc, argv, "--profile", "club"), rep);
    std::printf("experimental: not checked against player hardware\n%s", rep.text().c_str());
    return rep.ok ? 0 : 1;
  }
  if (cmd == "compare-export" && argc >= 4) {
    // Reads both trees only. Exit code: 0 identical, 1 differences, 2 a tree could not be read.
    usbexport::CompareReport rep;
    std::string error;
    if (!usbexport::compare_exports(argv[2], argv[3], rep, error)) {
      std::fprintf(stderr, "error: %s\n", error.c_str());
      return 2;
    }
    std::printf("%s", rep.text().c_str());
    if (std::atoi(arg_value(argc, argv, "--validate", "0"))) {
      for (int i = 2; i <= 3; ++i) {
        usbexport::ValidationReport vr;
        usbexport::validate_export(argv[i], vr);
        std::printf("\n== validate %s\n%s", argv[i], vr.text().c_str());
      }
    }
    return rep.identical() ? 0 : 1;
  }
  if (cmd == "backup-device" && argc >= 4) {
    usbexport::BackupOptions bo;
    bo.include_audio = std::atoi(arg_value(argc, argv, "--audio", "0")) != 0;
    std::string path, error;
    if (!usbexport::backup_device(argv[2], argv[3], bo, path, error)) {
      std::fprintf(stderr, "error: %s\n", error.c_str());
      return 1;
    }
    std::printf("backup written to %s\n", path.c_str());
    return 0;
  }
  if (cmd == "list-device-backups" && argc >= 3) {
    for (const auto& b : usbexport::list_device_backups(argv[2]))
      std::printf("%s  %s  %zu files, %llu bytes%s%s\n", b.name.c_str(), b.created.c_str(), b.files,
                  static_cast<unsigned long long>(b.bytes), b.has_audio ? ", with audio" : "", b.valid ? "" : "  (unfinished or damaged)");
    return 0;
  }
  if (cmd == "restore-device" && argc >= 4) {
    usbexport::RestoreOptions ro;
    ro.force = std::atoi(arg_value(argc, argv, "--force", "0")) != 0;
    ro.restore_audio = !std::atoi(arg_value(argc, argv, "--no-audio", "0"));
    usbexport::RestoreResult rr;
    std::string error;
    if (!usbexport::restore_device(argv[2], argv[3], ro, rr, error)) {
      std::fprintf(stderr, "error: %s\n", error.c_str());
      return 1;
    }
    std::printf("restored %zu files (%llu bytes)%s\n", rr.files, static_cast<unsigned long long>(rr.bytes),
                rr.removed_stale ? "; stale library files of the old export were removed" : "");
    return 0;
  }
  if (cmd == "play" && argc >= 3) {
    std::string error;
    const auto t0 = std::chrono::steady_clock::now();
    auto audio = decode_file(argv[2], error);
    if (!audio) {
      std::fprintf(stderr, "error: %s\n", error.c_str());
      return 1;
    }
    const double decode_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("decoded %.1f s at %u Hz in %.2f s (%zu waveform points)\n",
                static_cast<double>(audio->frames) / audio->sample_rate, audio->sample_rate, decode_s, audio->wave.size());
    Engine e;
    OutputConfig oc;
    oc.device_hint = arg_value(argc, argv, "--device", "");
    if (!e.start(oc, error)) {
      std::fprintf(stderr, "error: %s\n", error.c_str());
      return 1;
    }
    Command c;
    if (std::atoi(arg_value(argc, argv, "--silent", "0"))) {
      c.op = Op::MasterLevel;
      c.f = 0;
      e.send(c);
    }
    auto track = std::make_unique<LoadedTrack>();
    track->audio = audio;
    e.load(0, std::move(track));
    c = Command{};
    c.op = Op::PlayToggle;
    e.send(c);
    const double seconds = std::atof(arg_value(argc, argv, "--seconds", "3"));
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    const DeckView v = e.deck(0);
    std::printf("device %s, %d ch, %u Hz; played %.2f s of %.2f s wall time; level %.3f\n", e.device_name().c_str(),
                e.output_channels(), e.sample_rate(), v.position / v.sample_rate, seconds, v.level);
    e.stop();
    return 0;
  }
  const std::string data = arg_value(argc, argv, "--data", default_data_dir().c_str());
  try {
    std::filesystem::create_directories(data);
    // These work on the file, before (or instead of) opening the library, so that nothing upgrades it first.
    if (cmd == "backup") {
      std::printf("%s\n", backup_library(data + "/library.db").c_str());
      return 0;
    }
    if (cmd == "backups") {
      for (const auto& b : library_backups(data + "/library.db"))
        std::printf("%s\t%s\tschema %d\t%lld tracks\n", b.path.c_str(), b.reason.c_str(), b.schema_version,
                    static_cast<long long>(b.tracks));
      return 0;
    }
    if (cmd == "restore" && argc >= 3) {
      const std::string saved = restore_library(data + "/library.db", argv[2]);
      if (!saved.empty()) std::printf("the replaced library is at %s\n", saved.c_str());
      std::printf("restored\n");
      return 0;
    }
    Library lib(data + "/library.db");
    if (cmd == "import") {
      ImportOptions o;
      const std::string src_dir = source_library_dir();
      o.source_db = arg_value(argc, argv, "--source", (src_dir + "/master.db").c_str());
      o.analysis_root = arg_value(argc, argv, "--analysis", (src_dir + "/share").c_str());
      o.key = read_file_trimmed(arg_value(argc, argv, "--key-file", (data + "/source-v6.key").c_str()));
      o.scratch_dir = data + "/scratch";
      for (int i = 2; i < argc; ++i) o.overwrite_edited = o.overwrite_edited || std::string(argv[i]) == "--overwrite-edits";
      const ImportStats s = import_library_v6(lib, o);
      std::printf("tracks added %d, updated %d; playlists %d; cues %d; beatgrids %d\n", s.tracks_added,
                  s.tracks_updated, s.playlists, s.cues, s.beatgrids);
    } else if ((cmd == "export-xml" || cmd == "export-m3u8") && argc >= 3) {
      const std::int64_t playlist = std::atoll(arg_value(argc, argv, "--playlist", "0"));
      InterchangeExportStats st;
      if (cmd == "export-xml") {
        InterchangeExportOptions o;
        o.playlist_id = playlist;
        st = export_library_xml(lib, argv[2], o);
      } else if (playlist) {
        st = export_playlist_m3u8(lib, playlist, argv[2], std::atoi(arg_value(argc, argv, "--relative", "0")) != 0);
      } else {
        st = export_all_playlists_m3u8(lib, argv[2], std::atoi(arg_value(argc, argv, "--relative", "1")) != 0);
      }
      if (!st.ok) {
        std::fprintf(stderr, "error: %s\n", st.error.c_str());
        return 1;
      }
      std::printf("wrote %d tracks, %d playlists, %d cues, %d files\n", st.tracks, st.playlists, st.cues, st.files);
    } else if ((cmd == "import-xml" || cmd == "import-m3u8" || cmd == "import-traktor" || cmd == "import-serato" ||
                cmd == "import-serato-history") && argc >= 3) {
      const bool dry = std::atoi(arg_value(argc, argv, "--dry-run", "0")) != 0;
      InterchangeStats st;
      if (cmd == "import-serato-history") {
        InterchangeImportOptions o;
        o.dry_run = dry;
        st = import_serato_history(lib, argv[2], o);
        std::printf("history entries %d of %d plays\n", st.history_entries, st.tracks_in_file);
      } else if (cmd == "import-traktor" || cmd == "import-serato") {
        InterchangeImportOptions o;
        o.dry_run = dry;
        st = cmd == "import-traktor" ? import_traktor_nml(lib, argv[2], o) : import_serato(lib, argv[2], o);
      } else if (cmd == "import-xml") {
        InterchangeImportOptions o;
        o.dry_run = dry;
        o.merge = !std::atoi(arg_value(argc, argv, "--no-merge", "0"));
        o.overwrite_metadata = std::atoi(arg_value(argc, argv, "--overwrite-metadata", "0")) != 0;
        o.overwrite_cues = std::atoi(arg_value(argc, argv, "--overwrite-cues", "0")) != 0;
        o.overwrite_grid = std::atoi(arg_value(argc, argv, "--overwrite-grid", "0")) != 0;
        st = import_library_xml(lib, argv[2], o);
      } else {
        M3uImportOptions o;
        o.dry_run = dry;
        o.playlist_name = arg_value(argc, argv, "--name", "");
        o.parent = std::atoll(arg_value(argc, argv, "--parent", "0"));
        st = import_playlist_m3u8(lib, argv[2], o);
      }
      if (!st.ok) {
        std::fprintf(stderr, "error: %s\n", st.error.c_str());
        return 1;
      }
      std::printf("%s: %d tracks in file, %d added, %d matched, %d playlists created, %d entries added, %d cues%s\n",
                  dry ? "dry run" : "imported", st.tracks_in_file, st.tracks_added,
                  st.tracks_matched_by_path + st.tracks_matched_by_name, st.playlists_created, st.playlist_entries_added,
                  st.cues, dry ? " (nothing written)" : "");
    } else if (cmd == "token" && argc >= 3) {
      api::TokenStore store(data + "/api-tokens.json");
      std::string error;
      if (!store.load(&error)) std::fprintf(stderr, "warning: %s\n", error.c_str());
      const std::string sub = argv[2];
      if (sub == "list") {
        for (const auto& t : store.list()) {
          std::string scopes;
          for (const auto& sc : t.scopes) scopes += (scopes.empty() ? "" : ",") + sc;
          std::printf("%s\t%s\t%s\n", t.id.c_str(), t.name.c_str(), scopes.c_str());
        }
      } else if (sub == "create" && argc >= 5) {
        std::vector<std::string> scopes;
        std::string list = argv[4];
        for (std::size_t a = 0; a <= list.size();) {
          const std::size_t b = std::min(list.find(',', a), list.size());
          if (b > a) scopes.push_back(list.substr(a, b - a));
          a = b + 1;
        }
        api::TokenStore::Created c;
        if (!store.create(argv[3], scopes, 0, {}, &c, &error)) {
          std::fprintf(stderr, "error: %s\n", error.c_str());
          return 1;
        }
        std::printf("id %s\ntoken %s\n(shown once; restart DeckHand to pick it up)\n", c.info.id.c_str(), c.secret.c_str());
      } else if (sub == "revoke" && argc >= 4) {
        if (!store.revoke(argv[3])) {
          std::fprintf(stderr, "error: no such token\n");
          return 1;
        }
      } else {
        return usage();
      }
    } else if (cmd == "export" && argc >= 3) {
      UsbExportRequest req;
      req.destination = argv[2];
      for (int i = 3; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--playlist") == 0) req.playlist_ids.push_back(std::atoll(argv[i + 1]));
      req.copy_audio = !std::atoi(arg_value(argc, argv, "--no-copy", "0"));
      req.convert_incompatible = std::atoi(arg_value(argc, argv, "--convert", "0")) != 0;
      req.player_profile = arg_value(argc, argv, "--profile", "");
      req.onelibrary_key_file = arg_value(argc, argv, "--onelibrary-key", "");
      {
        std::string stem_error;
        if (!usbexport::parse_stem_mixes(arg_value(argc, argv, "--stems", "off"), req.stem_mixes, stem_error)) {
          std::fprintf(stderr, "error: %s\n", stem_error.c_str());
          return 1;
        }
        req.stem_bits = std::atoi(arg_value(argc, argv, "--stem-bits", "24"));
        req.stems_inline = std::atoi(arg_value(argc, argv, "--stems-inline", "0")) != 0;
        req.stems_folder = arg_value(argc, argv, "--stems-folder", "Stems");
        if (req.stem_mixes) req.stem_lookup = stem_lookup_from_data_dir(data);
      }
      UsbExportResult res;
      std::string error;
      if (!export_library_to_usb(lib, req, res, error)) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
      }
      std::printf("exported %d tracks, %d playlists; %d files missing\n", res.tracks, res.playlists, res.missing_files);
      for (const auto& m : res.missing) std::printf("  missing: %s\n", m.c_str());
      if (res.converted) std::printf("%d tracks written as 24-bit WAV\n", res.converted);
      if (req.stem_mixes) {
        std::printf("%d stem tracks on the stick\n", res.stem_tracks);
        for (const auto& n : res.no_stems) std::printf("  no stems: %s\n", n.c_str());
      }
      if (res.remaining_will_not_play) std::printf("warning: %d tracks a club player will not play (see docs/EXPORT.md)\n", res.remaining_will_not_play);
    } else if (cmd == "duplicates") {
      const std::string mode = arg_value(argc, argv, "--mode", "all");
      if (!std::strcmp(arg_value(argc, argv, "--no-hash", "0"), "0")) {
        for (HashProgress p = lib.hash_pending(200); p.remaining > 0 && (p.sized + p.hashed + p.missing) > 0; p = lib.hash_pending(200))
          std::fprintf(stderr, "hashing, %d left\n", p.remaining);
      }
      DuplicateOptions o;
      o.exact = mode != "likely";
      o.likely = mode != "exact";
      o.same_bpm = !std::strcmp(arg_value(argc, argv, "--same-bpm", "0"), "1");
      o.same_key = !std::strcmp(arg_value(argc, argv, "--same-key", "0"), "1");
      const auto groups = lib.find_duplicates(o);
      for (const auto& g : groups) {
        std::printf("%s group, confidence %.2f, suggest keeping %lld (%s)", g.kind.c_str(), g.confidence,
                    static_cast<long long>(g.suggested_keep), g.suggestion_reason.c_str());
        for (const auto& d : g.differences) std::printf(" [%s differs]", d.c_str());
        std::printf("\n");
        for (const auto& m : g.members)
          std::printf("  %lld\t%s\t%d kbps\t%d plays\t%d cues\t%s\n", static_cast<long long>(m.row.id), m.row.format.c_str(), m.row.bitrate,
                      m.row.play_count, m.cue_count, m.row.path.c_str());
      }
      std::printf("%zu groups\n", groups.size());
    } else if (cmd == "relocate" && argc >= 3) {
      RelocateOptions o;
      for (int i = 2; i < argc && std::strncmp(argv[i], "--", 2) != 0; ++i) o.folders.push_back(argv[i]);
      o.allow_name_only = !std::strcmp(arg_value(argc, argv, "--name-only", "0"), "1");
      const RelocateReport r = lib.relocate_scan(o);
      std::printf("%d missing, %d files looked at\n", r.missing, r.scanned);
      for (const auto& m : r.found)
        std::printf("  %lld\t%s\t%s\t-> %s%s\n", static_cast<long long>(m.track_id), m.how.c_str(), m.old_path.c_str(), m.new_path.c_str(), m.weak ? "\t(name only)" : "");
      for (const auto& a : r.ambiguous) std::printf("  %lld\tambiguous, %zu candidates: %s\n", static_cast<long long>(a.track_id), a.candidates.size(), a.old_path.c_str());
      std::printf("%zu found, %zu ambiguous, %zu not found\n", r.found.size(), r.ambiguous.size(), r.not_found.size());
      if (!std::strcmp(arg_value(argc, argv, "--apply", "0"), "1")) {
        const RelocateResult a = lib.relocate_apply(r.found);
        std::printf("moved %d, skipped %d; edit batch %lld (undo it to put the old paths back)\n", a.applied, a.skipped, static_cast<long long>(a.batch_id));
      } else {
        std::printf("dry run: add --apply 1 to move them\n");
      }
    } else if (cmd == "merge-duplicates" && argc >= 4) {
      std::vector<std::int64_t> remove;
      std::string list = argv[3];
      for (std::size_t at = 0; at < list.size();) {
        const auto comma = list.find(',', at);
        remove.push_back(std::atoll(list.substr(at, comma == std::string::npos ? std::string::npos : comma - at).c_str()));
        at = comma == std::string::npos ? list.size() : comma + 1;
      }
      MergeOptions o;
      const std::string c = arg_value(argc, argv, "--copy-cues", "missing");
      o.cues = c == "all" ? MergeOptions::Cues::All : c == "none" ? MergeOptions::Cues::None : MergeOptions::Cues::Missing;
      o.dry_run = !std::strcmp(arg_value(argc, argv, "--dry-run", "0"), "1");
      const MergeResult m = lib.merge_duplicates(std::atoll(argv[2]), remove, o);
      if (!m.ok) {
        std::fprintf(stderr, "error: %s\n", m.error.c_str());
        return 1;
      }
      std::printf("%skept %lld, %zu to the trash; %d playlists re-pointed (%d already had it); cues copied: %d hot, %d memory, %d loops; grid %s; %d plays moved; edit batch %lld\n",
                  m.dry_run ? "dry run: " : "", static_cast<long long>(m.kept), m.removed.size(), m.playlists_repointed, m.playlists_already_had,
                  m.hot_cues_copied, m.memory_cues_copied, m.loops_copied, m.grid_copied ? "copied" : "kept", m.history_moved,
                  static_cast<long long>(m.batch_id));
    } else if (cmd == "strip-analysis") {
      StripKinds k;
      std::string kinds = arg_value(argc, argv, "--kinds", "");
      for (std::size_t at = 0; at < kinds.size();) {
        const auto comma = kinds.find(',', at);
        const std::string n = kinds.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        at = comma == std::string::npos ? kinds.size() : comma + 1;
        if (n == "grid") k.grid = true;
        else if (n == "key") k.key = true;
        else if (n == "loudness") k.loudness = true;
        else if (n == "waveform") k.waveform = true;
        else if (n == "first_sound") k.first_sound = true;
        else if (n == "phrases") k.phrases = true;
        else if (n == "vocals") k.vocals = true;
        else if (n == "stems") k.stems = true;
        else {
          std::fprintf(stderr, "unknown kind: %s\n", n.c_str());
          return 2;
        }
      }
      std::vector<std::int64_t> ids;
      const std::string idlist = arg_value(argc, argv, "--ids", "");
      if (!idlist.empty()) {
        for (std::size_t at = 0; at < idlist.size();) {
          const auto comma = idlist.find(',', at);
          ids.push_back(std::atoll(idlist.substr(at, comma == std::string::npos ? std::string::npos : comma - at).c_str()));
          at = comma == std::string::npos ? idlist.size() : comma + 1;
        }
      } else if (std::strcmp(arg_value(argc, argv, "--playlist", ""), "") || std::strcmp(arg_value(argc, argv, "--search", ""), "")) {
        ids = lib.track_ids(std::atoll(arg_value(argc, argv, "--playlist", "0")), arg_value(argc, argv, "--search", ""));
      } else if (!std::strcmp(arg_value(argc, argv, "--all", "0"), "1")) {
        ids = lib.track_ids(0, "");
      } else {
        return usage();
      }
      if (!(k.grid || k.key || k.loudness || k.waveform || k.first_sound || k.phrases || k.vocals || k.stems)) return usage();
      const StripResult r = lib.strip_analysis(ids, k, !std::strcmp(arg_value(argc, argv, "--force", "0"), "1"),
                                               !std::strcmp(arg_value(argc, argv, "--dry-run", "0"), "1"));
      std::printf("%s%d tracks looked at, %d changed; grid locked and skipped: %d; keys set by hand and skipped: %d\n", r.dry_run ? "dry run: " : "",
                  r.tracks, r.tracks_changed, r.skipped_grid_locked, r.skipped_user_key);
      for (const auto& [kind, n] : r.cleared) std::printf("  %s: %d\n", kind.c_str(), n);
      for (const auto& n : r.notes) std::printf("  note: %s\n", n.c_str());
    } else if (cmd == "playlists") {
      for (const auto& p : lib.playlists())
        std::printf("%lld\t%s%s\t(%d)\n", static_cast<long long>(p.id), p.is_folder ? "[folder] " : "",
                    p.name.c_str(), p.track_count);
    } else if (cmd == "playlist-trash") {
      for (const auto& d : lib.deleted_playlists()) {
        std::printf("%lld\t%s\t%s\t%d playlists, %d folders, %d tracks%s\tdeleted %lld\n", static_cast<long long>(d.id), d.kind.c_str(),
                    d.name.c_str(), d.playlists, d.folders, d.tracks, d.shared ? ", shared" : "", static_cast<long long>(d.deleted_at));
      }
    } else if (cmd == "restore-playlist" && argc >= 3) {
      std::int64_t id = 0;
      if (!lib.restore_playlist(std::atoll(argv[2]), &id)) {
        std::fprintf(stderr, "error: no such entry in the playlist trash\n");
        return 1;
      }
      std::printf("restored as %lld\n", static_cast<long long>(id));
    } else if (cmd == "purge-playlist-trash") {
      const std::int64_t one = std::atoll(arg_value(argc, argv, "--id", "0"));
      if (one) {
        if (!lib.purge_deleted_playlist(one)) {
          std::fprintf(stderr, "error: no such entry in the playlist trash\n");
          return 1;
        }
        std::printf("purged 1\n");
      } else {
        std::printf("purged %d\n", lib.purge_deleted_playlists(std::atoi(arg_value(argc, argv, "--days", "0"))));
      }
    } else if (cmd == "list") {
      const auto rows = lib.tracks(std::atoll(arg_value(argc, argv, "--playlist", "0")),
                                   arg_value(argc, argv, "--search", ""));
      for (const auto& t : rows)
        std::printf("%lld\t%.1f\t%s\t%s - %s\n", static_cast<long long>(t.id), t.bpm, t.key.c_str(),
                    t.artist.c_str(), t.title.c_str());
      std::printf("%zu tracks\n", rows.size());
    } else {
      return usage();
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}
