// Writes the seed corpora of the fuzz targets (tests/fuzz/corpus/<target>/) from DeckHand's own writer: a small
// synthetic export (two tracks, a playlist in a folder, tags) and hand-built audio headers. No vendor files.
//
//   fuzz_make_seeds <corpus folder>      (e.g. tests/fuzz/corpus; existing seed-* files are overwritten)
//
// The writer uses 4096-byte pages; to keep the seeds small the databases are re-paged to the smallest power-of-two
// page size (>= 512) that holds every page's header, heap and row index. See docs/EXPORT.md, "Fuzzing".
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "bytes.hpp"
#include "deckhand/export/export.hpp"
#include "fuzz_common.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

namespace {

Bytes slurp(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
std::uint32_t le16(const Bytes& b, std::size_t o) { return b[o] | (b[o + 1] << 8); }
std::uint32_t le32(const Bytes& b, std::size_t o) { return le16(b, o) | (le16(b, o + 2) << 16); }

std::size_t index_bytes(std::size_t n) {
  if (n == 0) return 0;
  const std::size_t full = (n - 1) / 16;
  return full * 36 + 4 + 2 * (n - full * 16);
}

// Re-pages a database written with 4096-byte pages. Data pages keep header, heap (used_size bytes) and the row
// index (moved to the new page end); index pages keep their first 0x3C bytes and the 0x1FFFFFF8 filler.
Bytes repage(const Bytes& db) {
  const std::size_t old = le32(db, 4);
  if (old == 0 || db.size() % old) return db;
  const std::size_t pages = db.size() / old;
  std::size_t need = 0x3C;
  for (std::size_t p = 1; p < pages; ++p) {
    const std::size_t b = p * old;
    if (db[b + 0x1B] & 0x40) continue;
    const std::size_t noff = (db[b + 0x18] | (db[b + 0x19] << 8) | (db[b + 0x1A] << 16)) & 0x1FFF;
    const std::size_t groups = noff ? (noff - 1) / 16 + 1 : 0;
    need = std::max(need, 0x28 + le16(db, b + 0x1E) + 36 * groups);
  }
  std::size_t ps = 512;
  while (ps < need) ps *= 2;
  if (ps >= old) return db;
  Bytes out(pages * ps, 0);
  std::copy(db.begin(), db.begin() + 0x1C + 16 * le32(db, 8), out.begin());
  detail::set_le32(out, 4, static_cast<std::uint32_t>(ps));
  for (std::size_t p = 1; p < pages; ++p) {
    const std::size_t b = p * old, nb = p * ps;
    if (db[b + 0x1B] & 0x40) {
      std::copy(db.begin() + b, db.begin() + b + 0x3C, out.begin() + nb);
      for (std::size_t q = 0x3C; q + 4 <= ps; q += 4) detail::set_le32(out, nb + q, 0x1FFFFFF8);
      continue;
    }
    const std::size_t used = le16(db, b + 0x1E);
    std::copy(db.begin() + b, db.begin() + b + 0x28 + used, out.begin() + nb);
    const std::size_t noff = (db[b + 0x18] | (db[b + 0x19] << 8) | (db[b + 0x1A] << 16)) & 0x1FFF;
    const std::size_t groups = noff ? (noff - 1) / 16 + 1 : 0;
    std::copy(db.begin() + b + old - 36 * groups, db.begin() + b + old, out.begin() + nb + ps - 36 * groups);
    detail::set_le16(out, nb + 0x1C, static_cast<std::uint32_t>(ps - 0x28 - index_bytes(noff) - used));
  }
  return out;
}

// ---- audio headers ---------------------------------------------------------------------------------------------

struct W {
  Bytes b;
  W& s(const char* t) { for (const char* p = t; *p; ++p) b.push_back(static_cast<std::uint8_t>(*p)); return *this; }
  W& u8(unsigned v) { b.push_back(static_cast<std::uint8_t>(v)); return *this; }
  W& le16(unsigned v) { return u8(v).u8(v >> 8); }
  W& le32(std::uint32_t v) { return le16(v).le16(v >> 16); }
  W& le64(std::uint64_t v) { return le32(static_cast<std::uint32_t>(v)).le32(static_cast<std::uint32_t>(v >> 32)); }
  W& be16(unsigned v) { return u8(v >> 8).u8(v); }
  W& be32(std::uint32_t v) { return be16(v >> 16).be16(v); }
  W& zeros(std::size_t n) { b.insert(b.end(), n, 0); return *this; }
  W& raw(const Bytes& x) { b.insert(b.end(), x.begin(), x.end()); return *this; }
};

Bytes wav(unsigned tag, unsigned bits, bool extensible) {
  W fmt;
  const unsigned ch = 2, rate = 44100, align = ch * bits / 8;
  fmt.le16(extensible ? 0xFFFE : tag).le16(ch).le32(rate).le32(rate * align).le16(align).le16(bits);
  if (extensible) fmt.le16(22).le16(bits).le32(3).le16(tag).raw({0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71});
  W body;
  body.s("WAVE").s("fmt ").le32(static_cast<std::uint32_t>(fmt.b.size())).raw(fmt.b).s("data").le32(4 * align).zeros(4 * align);
  W f;
  f.s("RIFF").le32(static_cast<std::uint32_t>(body.b.size())).raw(body.b);
  return f.b;
}

Bytes rf64() {
  W fmt;
  fmt.le16(1).le16(2).le32(48000).le32(48000 * 6).le16(6).le16(24);
  W f;
  f.s("RF64").le32(0xFFFFFFFF).s("WAVE").s("ds64").le32(28).le64(0).le64(24).le64(4).le32(0);
  f.s("fmt ").le32(16).raw(fmt.b).s("data").le32(0xFFFFFFFF).zeros(24);
  return f.b;
}

Bytes aiff(const char* comp, unsigned bits) {
  W comm;
  comm.be16(2).be32(4).be16(bits).raw({0x40, 0x0E, 0xAC, 0x44, 0, 0, 0, 0, 0, 0});  // 44100 Hz
  if (comp) comm.s(comp).u8(0).u8(0);
  const std::uint32_t frame = 2 * ((bits + 7) / 8);
  W body;
  body.s(comp ? "AIFC" : "AIFF");
  if (comp) body.s("FVER").be32(4).be32(0xA2805140);
  body.s("COMM").be32(static_cast<std::uint32_t>(comm.b.size())).raw(comm.b);
  body.s("SSND").be32(8 + 4 * frame).be32(0).be32(0).zeros(4 * frame);
  W f;
  f.s("FORM").be32(static_cast<std::uint32_t>(body.b.size())).raw(body.b);
  return f.b;
}

Bytes flac() {
  W f;
  f.s("fLaC").u8(0x80).u8(0).u8(0).u8(34);
  f.be16(4096).be16(4096).u8(0).u8(0).u8(0).u8(0).u8(0).u8(0);
  // 44100 Hz (20 bits), 2 channels (3 bits: 1), 16 bits (5 bits: 15), 36 bits of total samples.
  const std::uint64_t v = (std::uint64_t(44100) << 44) | (std::uint64_t(1) << 41) | (std::uint64_t(15) << 36) | 44100;
  for (int k = 7; k >= 0; --k) f.u8(static_cast<unsigned>(v >> (8 * k)));
  f.zeros(16);  // MD5
  f.u8(0xFF).u8(0xF8).zeros(14);  // start of a frame
  return f.b;
}

Bytes mp3(bool xing, bool id3, bool mpeg2_mono) {
  W f;
  if (id3) f.s("ID3").u8(4).u8(0).u8(0).u8(0).u8(0).u8(0).u8(10).zeros(10);
  const Bytes hdr = mpeg2_mono ? Bytes{0xFF, 0xF3, 0x80, 0xC4} : Bytes{0xFF, 0xFB, 0x90, 0x64};
  const std::size_t len = mpeg2_mono ? 72 * 64000 / 22050 : 144 * 128000 / 44100;
  for (int k = 0; k < 2; ++k) {
    W fr;
    fr.raw(hdr);
    fr.zeros(mpeg2_mono ? 9 : 32);
    if (xing && k == 0) fr.s("Xing").be32(3).be32(100).be32(41700);
    fr.zeros(len - fr.b.size());
    f.raw(fr.b);
  }
  return f.b;
}

W atom(const char* type, const Bytes& body) {
  W a;
  a.be32(static_cast<std::uint32_t>(8 + body.size())).s(type).raw(body);
  return a;
}

Bytes mp4(bool alac, bool protect) {
  W entry_body;
  entry_body.zeros(6).be16(1).zeros(8).be16(2).be16(16).zeros(4).be16(44100).be16(0);
  if (alac) {
    W k;
    k.be32(0).be32(4096).u8(0).u8(16).u8(40).u8(10).u8(14).u8(2).be16(255).be32(0).be32(0).be32(44100);
    entry_body.raw(atom("alac", k.b).b);
  } else if (protect) {
    entry_body.raw(atom("sinf", atom("frma", {'m', 'p', '4', 'a'}).b).b);
  }
  const W entry = atom(alac ? "alac" : "mp4a", entry_body.b);
  W stsd_body;
  stsd_body.be32(0).be32(1).raw(entry.b);
  W hdlr_body;
  hdlr_body.be32(0).be32(0).s("soun").zeros(12).u8(0);
  const W stbl = atom("stbl", atom("stsd", stsd_body.b).b);
  const W minf = atom("minf", stbl.b);
  W mdia_body;
  mdia_body.raw(atom("hdlr", hdlr_body.b).b).raw(minf.b);
  const W trak = atom("trak", atom("mdia", mdia_body.b).b);
  W ftyp_body;
  ftyp_body.s(protect ? "M4P " : "M4A ").be32(0).s("isom");
  W f;
  f.raw(atom("ftyp", ftyp_body.b).b).raw(atom("moov", trak.b).b).raw(atom("mdat", Bytes(16, 0)).b);
  return f.b;
}

Bytes ogg(bool opus) {
  W f;
  f.s("OggS").u8(0).u8(2).zeros(8).le32(1).le32(0).le32(0).u8(1).u8(opus ? 19 : 30);
  if (opus) f.s("OpusHead").u8(1).u8(2).le16(312).le32(48000).le16(0).u8(0);
  else f.u8(1).s("vorbis").le32(0).u8(2).le32(44100).le32(0).le32(128000).le32(0).u8(0xB8).u8(1);
  return f.b;
}

Bytes asf() {
  W f;
  f.raw({0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11, 0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C}).le64(30).le32(0).u8(1).u8(2);
  return f.b;
}

bool put(const fs::path& dir, const std::string& name, const Bytes& b) {
  if (!dh_fuzz::write_file(dir / name, b)) {
    std::fprintf(stderr, "cannot write %s\n", (dir / name).string().c_str());
    return false;
  }
  std::printf("%8zu  %s\n", b.size(), (dir / name).string().c_str());
  return true;
}

ExportTrack track(int i, const fs::path& src) {
  ExportTrack t;
  t.id = i;
  const fs::path p = src / ("seed" + std::to_string(i) + (i == 1 ? ".mp3" : ".flac"));
  std::ofstream(p, std::ios::binary) << "audio" << i;
  t.source_path = p.string();
  t.title = i == 1 ? "Seed one" : "Caf\xC3\xA9 \xE6\x9D\xB1\xE4\xBA\xAC";  // ASCII and UTF-16 strings
  t.artist = "Artist " + std::to_string(i);
  t.album = "Album";
  t.genre = "House";
  t.key = "8A";
  t.comment = i == 2 ? "comment \xE2\x82\xAC" : "";
  t.bpm = 124.5;
  t.duration_ms = 4000;
  t.bitrate = 320;
  t.year = 2020;
  t.rating = 3;
  t.track_number = i;
  t.color_id = i;
  for (int b = 0; b < 8; ++b) t.beats.push_back({std::int64_t(b) * 480 + 20, t.bpm, b % 4 + 1});
  ExportCue m;
  m.time_ms = 1000;
  m.label = "Drop";
  m.color_id = 3;
  t.cues.push_back(m);
  ExportCue loop;
  loop.time_ms = 1500;
  loop.loop_end_ms = 2500;
  t.cues.push_back(loop);
  ExportCue h;
  h.hot = true;
  h.slot = 1;
  h.time_ms = 500;
  h.label = "Hot \xE6\x9D\xB1";
  h.has_rgb = true;
  h.r = 200;
  h.g = 10;
  h.b = 7;
  t.cues.push_back(h);
  for (int s = 0; s < 600; ++s) t.waveform.push_back({static_cast<std::uint8_t>(s), static_cast<std::uint8_t>(255 - s % 256), 40});
  t.tags = {"Peak", i == 1 ? "Warm-up" : "Vocal"};
  return t;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: fuzz_make_seeds <corpus folder>\n");
    return 2;
  }
  const fs::path corpus = argv[1];
  const fs::path work = dh_fuzz::scratch_dir() / "seeds";
  std::error_code ec;
  fs::remove_all(work, ec);
  fs::create_directories(work / "src", ec);
  ExportOptions o;
  o.destination = (work / "stick").string();
  o.write_ext_db = true;
  std::vector<ExportTrack> tracks = {track(1, work / "src"), track(2, work / "src")};
  ExportPlaylist folder, list;
  folder.id = 1;
  folder.name = "Folder";
  folder.is_folder = true;
  list.id = 2;
  list.name = "Set \xE6\x9D\xB1";
  list.parent_id = 1;
  list.track_ids = {2, 1};
  std::string err;
  if (!export_usb(tracks, {folder, list}, o, err)) {
    std::fprintf(stderr, "export failed: %s\n", err.c_str());
    return 1;
  }
  ReadExport rx;
  if (!read_export(o.destination, rx, err) || rx.tracks.size() != 2) {
    std::fprintf(stderr, "read-back failed: %s\n", err.c_str());
    return 1;
  }
  const fs::path stick = o.destination;
  const Bytes pdb = repage(slurp(stick / "PIONEER/rekordbox/export.pdb"));
  const Bytes ext_db = repage(slurp(stick / "PIONEER/rekordbox/exportExt.pdb"));
  const fs::path dat = stick / rx.tracks[0].analyze_path.substr(1);
  fs::path ext = dat, ex2 = dat;
  ext.replace_extension(".EXT");
  ex2.replace_extension(".2EX");
  const Bytes d = slurp(dat), e = slurp(ext), x = slurp(ex2);
  bool ok = put(corpus / "pdb", "seed-export.pdb", pdb) && put(corpus / "pdb", "seed-exportExt.pdb", ext_db) &&
            put(corpus / "anlz_dat", "seed-ANLZ0000.DAT", d) && put(corpus / "anlz_ext", "seed-ANLZ0000.EXT", e) &&
            put(corpus / "anlz_2ex", "seed-ANLZ0000.2EX", x) &&
            put(corpus / "stick", "seed-stick", dh_fuzz::join_parts({pdb, d, e, x, ext_db}));
  const fs::path pr = corpus / "probe";
  ok = ok && put(pr, "seed-pcm16.wav", wav(1, 16, false)) && put(pr, "seed-float32.wav", wav(3, 32, false)) &&
       put(pr, "seed-extensible24.wav", wav(1, 24, true)) && put(pr, "seed-rf64.wav", rf64()) &&
       put(pr, "seed-pcm16.aiff", aiff(nullptr, 16)) && put(pr, "seed-sowt.aifc", aiff("sowt", 16)) &&
       put(pr, "seed-fl32.aifc", aiff("fl32", 32)) && put(pr, "seed.flac", flac()) &&
       put(pr, "seed-xing.mp3", mp3(true, false, false)) && put(pr, "seed-id3-mpeg2.mp3", mp3(false, true, true)) &&
       put(pr, "seed-aac.m4a", mp4(false, false)) && put(pr, "seed-alac.m4a", mp4(true, false)) &&
       put(pr, "seed-protected.m4p", mp4(false, true)) && put(pr, "seed-vorbis.ogg", ogg(false)) &&
       put(pr, "seed-opus.ogg", ogg(true)) && put(pr, "seed.wma", asf());
  fs::remove_all(dh_fuzz::scratch_dir(), ec);
  return ok ? 0 : 1;
}
