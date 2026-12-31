// Importing a Traktor collection and a Serato folder built here byte by byte: paths, tags, cues, loops, grid, playlists.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/import/interchange.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

namespace {
void put(const fs::path& p, const std::string& data) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << data;
}
std::string be32(std::uint32_t v) {
  std::string s;
  for (int i = 3; i >= 0; --i) s += static_cast<char>((v >> (8 * i)) & 255);
  return s;
}
std::string bef(float f) {
  std::uint32_t v;
  std::memcpy(&v, &f, 4);
  return be32(v);
}
std::string field(const char* tag, const std::string& body) { return std::string(tag, 4) + be32(static_cast<std::uint32_t>(body.size())) + body; }
std::string wide(const std::string& ascii) {
  std::string s;
  for (const char c : ascii) {
    s += '\0';
    s += c;
  }
  return s;
}
std::string base64(const std::string& in) {
  static const char* const a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  std::uint32_t acc = 0;
  int bits = 0;
  for (const char c : in) {
    acc = ((acc << 8) | static_cast<std::uint8_t>(c)) & 0xFFFFFF;
    for (bits += 8; bits >= 6; bits -= 6) out += a[(acc >> (bits - 6)) & 63];
    if (out.size() % 72 == 0) out += '\n';
  }
  if (bits > 0) out += a[(acc << (6 - bits)) & 63];
  return out;
}
std::string entry(const char* type, const std::string& body) {
  return std::string(type) + '\0' + be32(static_cast<std::uint32_t>(body.size())) + body;
}
std::string geob(const std::string& what, const std::string& data) {
  const std::string body = std::string(1, '\0') + "application/octet-stream" + '\0' + '\0' + what + '\0' + data;
  return "GEOB" + be32(static_cast<std::uint32_t>(body.size())) + std::string(2, '\0') + body;  // ID3v2.3: plain sizes
}
// An ID3v2.3 tag with Serato's markers and grid, followed by "audio".
std::string serato_mp3() {
  std::string cue = std::string(1, '\0') + '\2' + be32(12500) + '\0' + "\xcc\x10\x20" + std::string(2, '\0') + "Drop" + '\0';
  std::string loop = std::string(1, '\0') + '\0' + be32(20000) + be32(24000) + "\xff\xff\xff\xff" + be32(0x0027aae1) + '\0' + '\0' + "Out" + '\0';
  const std::string marks = std::string("\x01\x01", 2) + entry("COLOR", std::string("\0\xff\xff\xff", 4)) + entry("CUE", cue) + entry("LOOP", loop) + '\0';
  const std::string grid = std::string("\x01\x00", 2) + be32(1) + bef(0.5f) + bef(126.0f) + '\0';
  const std::string frames = geob("Serato Markers2", std::string("\x01\x01", 2) + base64(marks)) + geob("Serato BeatGrid", grid);
  std::string tag = std::string("ID3\x03\x00\x00", 6);
  const auto n = static_cast<std::uint32_t>(frames.size());
  for (int i = 3; i >= 0; --i) tag += static_cast<char>((n >> (7 * i)) & 127);
  return tag + frames + std::string(64, 'A');
}
std::int64_t playlist_named(Library& lib, const std::string& name) {
  for (const PlaylistNode& p : lib.playlists())
    if (p.name == name) return p.id;
  return 0;
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_foreign_import";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);
  {  // Traktor
    put(dir / "traktor" / "a b.mp3", "x");
    std::string folder = (dir / "traktor").generic_string();
    // Traktor keeps the disk apart from the folders: the start-up disk's name on a Mac, the drive ("C:") on Windows.
    std::string volume = "Macintosh HD";
    if (folder.size() >= 2 && folder[1] == ':') {
      volume = folder.substr(0, 2);
      folder.erase(0, 2);
    }
    std::string traktor_dir;
    for (const char c : folder) traktor_dir += c == '/' ? std::string("/:") : std::string(1, c);
    traktor_dir += "/:";
    const std::string nml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\" ?><NML VERSION=\"19\"><COLLECTION ENTRIES=\"1\">"
        "<ENTRY TITLE=\"Song &amp; Dance\" ARTIST=\"Someone\"><LOCATION DIR=\"" + traktor_dir + "\" FILE=\"a b.mp3\" VOLUME=\"" + volume + "\"/>"
        "<ALBUM TITLE=\"LP\"/><INFO GENRE=\"House\" PLAYTIME=\"200\" RANKING=\"204\"/><TEMPO BPM=\"124.000000\"/><MUSICAL_KEY VALUE=\"21\"/>"
        "<CUE_V2 NAME=\"AutoGrid\" TYPE=\"4\" START=\"150.5\" LEN=\"0\" HOTCUE=\"-1\"/>"
        "<CUE_V2 NAME=\"Drop\" TYPE=\"0\" START=\"16000\" LEN=\"0\" HOTCUE=\"1\"/>"
        "<CUE_V2 NAME=\"n.n.\" TYPE=\"5\" START=\"32000\" LEN=\"4000\" HOTCUE=\"-1\"/>"
        "<CUE_V2 NAME=\"fade\" TYPE=\"1\" START=\"1\" LEN=\"0\" HOTCUE=\"-1\"/></ENTRY></COLLECTION>"
        "<PLAYLISTS><NODE TYPE=\"FOLDER\" NAME=\"$ROOT\"><SUBNODES COUNT=\"1\"><NODE TYPE=\"FOLDER\" NAME=\"Gigs\"><SUBNODES COUNT=\"1\">"
        "<NODE TYPE=\"PLAYLIST\" NAME=\"Friday\"><PLAYLIST ENTRIES=\"1\"><ENTRY><PRIMARYKEY TYPE=\"TRACK\" KEY=\"" + volume + traktor_dir +
        "a b.mp3\"/></ENTRY></PLAYLIST></NODE></SUBNODES></NODE></SUBNODES></NODE></PLAYLISTS></NML>";
    put(dir / "traktor" / "collection.nml", nml);
    Library lib((dir / "t.db").string());
    InterchangeImportOptions dry;
    dry.dry_run = true;
    const InterchangeStats would = import_traktor_nml(lib, (dir / "traktor" / "collection.nml").string(), dry);
    CHECK(would.ok && would.tracks_added == 1 && lib.track_count() == 0);
    const InterchangeStats st = import_traktor_nml(lib, (dir / "traktor" / "collection.nml").string());
    CHECK(st.ok && st.tracks_added == 1 && st.cues == 2 && st.grids == 1 && st.marks_ignored == 1);
    CHECK(st.tracks_missing_file == 0 && st.playlist_entries_added == 1);
    const std::int64_t list = playlist_named(lib, "Friday");
    CHECK(playlist_named(lib, "Traktor") && playlist_named(lib, "Gigs") && list);
    const auto ids = lib.playlist_track_ids(list);
    CHECK(ids.size() == 1);
    const auto row = lib.track(ids[0]);
    CHECK(row && row->title == "Song & Dance" && row->artist == "Someone" && row->album == "LP" && row->genre == "House");
    CHECK(row->key == "Am" && row->bpm == 124.0 && row->rating == 4);
    CHECK(lib.beatgrid(ids[0]).size() == 1 && lib.beatgrid(ids[0])[0].first_beat_ms == 150.5);
    CHECK(lib.cues(ids[0]).size() == 2);
    const InterchangeStats again = import_traktor_nml(lib, (dir / "traktor" / "collection.nml").string());
    CHECK(again.ok && again.tracks_added == 0 && again.tracks_matched_by_path == 1 && again.cues == 0);
    CHECK(lib.playlist_track_ids(list).size() == 1);
    CHECK(!import_traktor_nml(lib, (dir / "missing.nml").string()).ok);
  }
  {  // Serato: a folder that was copied beside its music, so paths resolve from its parent
    const fs::path home = dir / "serato";
    put(home / "music" / "one.mp3", serato_mp3());
    put(home / "music" / "two.mp3", "plain");
    const std::string track = field("otrk", field("pfil", wide("music/one.mp3")) + field("tsng", wide("One")) + field("tart", wide("Artist")) +
                                                field("tkey", wide("Em")) + field("tbpm", wide("126.00")));
    put(home / "_Serato_" / "database V2", field("vrsn", wide("2.0/Serato Scratch LIVE Database")) + track);
    put(home / "_Serato_" / "Subcrates" / "Clubs%%Late.crate",
        field("vrsn", wide("1.0/Serato ScratchLive Crate")) + field("otrk", field("ptrk", wide("music/one.mp3"))) +
            field("otrk", field("ptrk", wide("music/two.mp3"))) + field("otrk", field("ptrk", wide("music/gone.mp3"))));
    Library lib((dir / "s.db").string());
    const InterchangeStats st = import_serato(lib, home.string());
    CHECK(st.ok && st.tracks_added == 3 && st.tracks_missing_file == 1);
    CHECK(st.cues == 2 && st.grids == 1 && st.playlist_entries_added == 3);
    const std::int64_t late = playlist_named(lib, "Late");
    CHECK(playlist_named(lib, "Serato") && playlist_named(lib, "Clubs") && late);
    const auto ids = lib.playlist_track_ids(late);
    CHECK(ids.size() == 3);
    const auto one = lib.track(ids[0]);
    CHECK(one && one->title == "One" && one->key == "Em" && one->bpm == 126.0);
    CHECK(lib.beatgrid(ids[0]).size() == 1 && lib.beatgrid(ids[0])[0].first_beat_ms == 500.0);
    bool hot = false, loop = false;
    for (const Cue& c : lib.cues(ids[0])) {
      if (c.slot == 2 && c.start_ms == 12500 && c.label == "Drop" && c.color == 0xcc1020) hot = true;
      if (c.kind == CueKind::Loop && c.start_ms == 20000 && c.end_ms == 24000 && c.label == "Out") loop = true;
    }
    CHECK(hot && loop);
    CHECK(!import_serato(lib, (dir / "traktor").string()).ok);
    // damaged files do not crash or half-import
    put(home / "_Serato_" / "database V2", "otrk\xff\xff\xff\xff junk");
    put(home / "music" / "two.mp3", serato_mp3().substr(0, 60));
    CHECK(import_serato(lib, home.string()).ok);
  }
  fs::remove_all(dir, ec);
  std::puts("test_foreign_import: ok");
  return 0;
}
