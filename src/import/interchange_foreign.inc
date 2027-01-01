// Importing other DJ software's libraries: a Traktor collection (collection.nml) and a Serato folder (_Serato_, with the cue
// points Serato keeps inside the audio files). Included at the end of interchange_xml.cpp: both are read into the same
// entries and playlist tree as the DJ library XML, so matching, merging and dry runs behave the same. Written from publicly
// documented structure; no code or sample files from other projects. Nothing here writes to the other program's files.
namespace {

constexpr std::size_t kMaxForeignBytes = 512u << 20;  // a collection or database file
constexpr std::size_t kMaxTagBytes = 16u << 20;       // the tag block of one audio file

XNode node_of(const std::string& name, std::vector<std::pair<std::string, std::string>> attrs = {}) {
  XNode n;
  n.name = name;
  n.attrs = std::move(attrs);
  return n;
}

XNode folder_node(const std::string& name) { return node_of("NODE", {{"Name", name}, {"Type", "0"}}); }
XNode list_node(const std::string& name) { return node_of("NODE", {{"Name", name}, {"Type", "1"}}); }
void add_entry(XNode& list, const std::string& key) { list.kids.push_back(node_of("TRACK", {{"Key", key}})); }

bool path_exists(const std::string& p) {
  std::error_code ec;
  return fs::exists(from_utf8(p), ec);
}

// ---- Traktor ----------------------------------------------------------------------------------------------------------
const XNode* child(const XNode& n, const char* name) {
  for (const XNode& k : n.kids)
    if (k.name == name) return &k;
  return nullptr;
}

// VOLUME "Macintosh HD" (or whatever the start-up disk is called), "D:" on Windows; DIR with "/:" between the parts.
std::string traktor_path(const std::string& volume, std::string dir, const std::string& file) {
  std::string out;
  for (std::size_t i = 0; i < dir.size(); ++i) {
    if (dir[i] == '/' && i + 1 < dir.size() && dir[i + 1] == ':') {
      out += '/';
      ++i;
    } else {
      out += dir[i];
    }
  }
  if (out.empty() || out.back() != '/') out += '/';
  out += file;
  if (volume.size() == 2 && volume[1] == ':') return volume + out;
  if (volume.empty() || path_exists(out)) return out;
  const std::string mounted = "/Volumes/" + volume + out;
  return path_exists(mounted) || volume != "Macintosh HD" ? mounted : out;
}

std::string traktor_key_of(const std::string& joined) {  // a PRIMARYKEY: "VOLUME/:dir/:file"
  const auto first = joined.find("/:"), last = joined.rfind("/:");
  if (first == std::string::npos) return joined;
  return traktor_path(joined.substr(0, first), joined.substr(first, last + 2 - first), joined.substr(last + 2));
}

XTrack traktor_track(const XNode& e, int& ignored) {
  XTrack t;
  if (const XNode* l = child(e, "LOCATION")) t.path = traktor_path(l->str("VOLUME"), l->str("DIR"), l->str("FILE"));
  t.id = t.path;
  t.title = e.str("TITLE");
  t.artist = e.str("ARTIST");
  if (const XNode* a = child(e, "ALBUM")) t.album = a->str("TITLE");
  double v = 0;
  if (const XNode* i = child(e, "INFO")) {
    t.genre = i->str("GENRE");
    t.comment = i->str("COMMENT");
    t.key = i->str("KEY");
    if (parse_num(i->attr("RANKING"), v) && v > 0) t.rating = std::clamp(static_cast<int>(std::lround(std::min(v, 255.0) / 51.0)), 0, 5);
    if (parse_num(i->attr("PLAYTIME"), v) && v > 0 && v < 1e6) t.duration_ms = std::llround(v * 1000.0);
    if (parse_num(i->attr("BITRATE"), v) && v > 0 && v < 1e10) t.bitrate = static_cast<int>(v / 1000.0);
    if (parse_num(i->attr("PLAYCOUNT"), v) && v > 0 && v < 1e7) t.play_count = static_cast<int>(v);
  }
  if (const XNode* k = child(e, "MUSICAL_KEY"); k && t.key.empty() && parse_num(k->attr("VALUE"), v) && v >= 0 && v < 24) {
    static const char* const names[12] = {"C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
    const int n = static_cast<int>(v);
    t.key = std::string(names[n % 12]) + (n >= 12 ? "m" : "");
  }
  double bpm = 0;
  if (const XNode* tempo = child(e, "TEMPO"); tempo && parse_num(tempo->attr("BPM"), v) && v > 0 && v < 1000) bpm = v;
  t.bpm = bpm;
  for (const XNode& c : e.kids) {
    if (c.name != "CUE_V2") continue;
    double start = 0, len = 0, type = 0, hot = -1;
    if (!parse_num(c.attr("START"), start) || start < 0 || start > 1e9) {
      ++ignored;
      continue;
    }
    parse_num(c.attr("LEN"), len);
    parse_num(c.attr("TYPE"), type);
    parse_num(c.attr("HOTCUE"), hot);
    if (!(type >= 0 && type < 100)) type = -1;  // out of int range must not reach the casts below
    if (static_cast<int>(type) == 4) {  // the grid anchor: a beat that is the first of a bar
      if (t.grid.empty() && bpm > 0) {
        BeatSection b;
        b.first_beat_ms = round_ms(start);
        b.bpm = bpm;
        b.bar_beat = 1;
        t.grid.push_back(b);
      }
      continue;
    }
    if ((static_cast<int>(type) != 0 && static_cast<int>(type) != 5) || hot > 63) {  // fades and load marks
      ++ignored;
      continue;
    }
    XMark m;
    m.type = static_cast<int>(type) == 5 ? 4 : 0;
    m.num = hot >= 0 ? static_cast<int>(hot) : -1;
    m.start_ms = round_ms(start);
    if (m.type == 4 && len > 0 && len < 1e9) m.end_ms = round_ms(start + len);
    m.name = c.str("NAME") == "n.n." ? std::string() : c.str("NAME");
    t.marks.push_back(std::move(m));
  }
  return t;
}

void traktor_lists(const XNode& from, XNode& to, int depth) {
  const XNode* sub = child(from, "SUBNODES");
  if (!sub || depth > 64) return;
  for (const XNode& n : sub->kids) {
    if (n.name != "NODE") continue;
    if (n.str("TYPE") == "FOLDER") {
      XNode f = folder_node(n.str("NAME"));
      traktor_lists(n, f, depth + 1);
      to.kids.push_back(std::move(f));
    } else if (n.str("TYPE") == "PLAYLIST" && n.str("NAME") != "_LOOPS" && n.str("NAME") != "_RECORDINGS") {
      XNode l = list_node(n.str("NAME"));
      if (const XNode* p = child(n, "PLAYLIST"))
        for (const XNode& e : p->kids)
          if (const XNode* key = e.name == "ENTRY" ? child(e, "PRIMARYKEY") : nullptr) add_entry(l, traktor_key_of(key->str("KEY")));
      to.kids.push_back(std::move(l));
    }
  }
}

// ---- Serato: the files of its folder ----------------------------------------------------------------------------------
std::uint32_t be32(const std::string& d, std::size_t at) {
  std::uint32_t v = 0;
  for (std::size_t i = 0; i < 4; ++i) v = (v << 8) | static_cast<std::uint8_t>(d[at + i]);
  return v;
}

// A sequence of [4-byte name][u32 length][payload]; `use` gets each one. A truncated tail ends the walk.
template <class F>
void serato_fields(const std::string& d, std::size_t begin, std::size_t end, F&& use) {
  while (begin + 8 <= end) {
    const std::size_t n = be32(d, begin + 4);
    if (n > end - begin - 8) return;
    use(d.substr(begin, 4), begin + 8, n);
    begin += 8 + n;
  }
}

std::string utf16be(const std::string& d, std::size_t at, std::size_t n) {
  std::string out;
  for (std::size_t i = 0; i + 1 < n; i += 2) {
    unsigned cp = (static_cast<std::uint8_t>(d[at + i]) << 8) | static_cast<std::uint8_t>(d[at + i + 1]);
    if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < n) {
      const unsigned lo = (static_cast<std::uint8_t>(d[at + i + 2]) << 8) | static_cast<std::uint8_t>(d[at + i + 3]);
      if (lo >= 0xDC00 && lo < 0xE000) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        i += 2;
      }
    }
    if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;  // an unpaired surrogate would make invalid UTF-8
    if (cp != 0) append_utf8(out, cp);
  }
  return out;
}

// ---- Serato: the markers inside an audio file -------------------------------------------------------------------------
std::string base64_decode(const std::string& in) {
  std::string out;
  std::uint32_t acc = 0;
  int bits = 0;
  for (const char c : in) {
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else if (c == '=' || c == '\0') break;
    else continue;  // line breaks
    acc = ((acc << 6) | static_cast<std::uint32_t>(v)) & 0xFFFFFF;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((acc >> bits) & 255);
    }
  }
  return out;
}

struct SeratoTags {
  std::string markers, grid;  // "Serato Markers2" and "Serato BeatGrid" payloads
};

// The GEOB frames of an ID3v2.3 / 2.4 tag.
void id3_geobs(const std::string& tag, SeratoTags& out) {
  if (tag.size() < 10 || tag.compare(0, 3, "ID3") != 0) return;
  const int version = static_cast<std::uint8_t>(tag[3]);
  if (version != 3 && version != 4) return;
  std::size_t at = 10;
  while (at + 10 <= tag.size() && tag[at] != '\0') {
    std::size_t n = 0;
    if (version == 4)
      for (int i = 0; i < 4; ++i) n = (n << 7) | (static_cast<std::uint8_t>(tag[at + 4 + i]) & 127);
    else
      n = be32(tag, at + 4);
    if (n > tag.size() - at - 10) return;
    if (tag.compare(at, 4, "GEOB") == 0 && n > 4) {
      const std::string f = tag.substr(at + 10, n);
      std::size_t p = f.find('\0', 1);                                   // MIME type
      if (p != std::string::npos) p = f.find('\0', p + 1);               // file name
      const std::size_t q = p == std::string::npos ? p : f.find('\0', p + 1);  // description
      if (q != std::string::npos) {
        const std::string what = f.substr(p + 1, q - p - 1);
        if (what == "Serato Markers2") out.markers = f.substr(q + 1);
        else if (what == "Serato BeatGrid") out.grid = f.substr(q + 1);
      }
    }
    at += 10 + n;
  }
}

std::string read_at(std::ifstream& f, std::uint64_t at, std::size_t n) {
  std::string out(n, '\0');
  f.clear();
  f.seekg(static_cast<std::streamoff>(at));
  f.read(out.data(), static_cast<std::streamsize>(n));
  out.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, f.gcount())));
  return out;
}

std::string id3_block(std::ifstream& f, std::uint64_t at) {
  const std::string head = read_at(f, at, 10);
  if (head.size() < 10 || head.compare(0, 3, "ID3") != 0) return {};
  std::size_t n = 0;
  for (int i = 6; i < 10; ++i) n = (n << 7) | (static_cast<std::uint8_t>(head[i]) & 127);
  return n > kMaxTagBytes ? std::string() : read_at(f, at, n + 10);
}

// Serato's Vorbis comment values are base64 of "application/octet-stream\0\0<name>\0<data>".
std::string flac_payload(const std::string& value) {
  const std::string d = base64_decode(value);
  std::size_t p = d.find('\0');
  if (p == std::string::npos) return {};
  p = d.find('\0', p + 2);
  return p == std::string::npos ? std::string() : d.substr(p + 1);
}

SeratoTags serato_tags_of(const std::string& path) {
  SeratoTags out;
  std::ifstream f(from_utf8(path), std::ios::binary);
  if (!f) return out;
  const std::string head = read_at(f, 0, 12);
  if (head.size() < 12) return out;
  if (head.compare(0, 3, "ID3") == 0) {  // MP3 (and some AAC)
    id3_geobs(id3_block(f, 0), out);
  } else if (head.compare(0, 4, "FORM") == 0 || head.compare(0, 4, "RIFF") == 0) {  // AIFF, WAV: an ID3 chunk
    const bool big = head[0] == 'F';
    std::uint64_t at = 12;
    for (int chunks = 0; chunks < 256; ++chunks) {
      const std::string h = read_at(f, at, 8);
      if (h.size() < 8) break;
      std::uint32_t n = be32(h, 4);
      if (!big) n = (n >> 24) | ((n >> 8) & 0xFF00) | ((n << 8) & 0xFF0000) | (n << 24);
      if (h.compare(0, 4, "ID3 ") == 0 || h.compare(0, 4, "id3 ") == 0) {
        id3_geobs(id3_block(f, at + 8), out);
        break;
      }
      at += 8 + static_cast<std::uint64_t>(n) + (n & 1);
    }
  } else if (head.compare(0, 4, "fLaC") == 0) {
    std::uint64_t at = 4;
    for (int blocks = 0; blocks < 128; ++blocks) {
      const std::string h = read_at(f, at, 4);
      if (h.size() < 4) break;
      const std::size_t n = (static_cast<std::size_t>(static_cast<std::uint8_t>(h[1])) << 16) |
                            (static_cast<std::size_t>(static_cast<std::uint8_t>(h[2])) << 8) | static_cast<std::uint8_t>(h[3]);
      if ((h[0] & 127) == 4 && n <= kMaxTagBytes) {  // VORBIS_COMMENT
        const std::string c = read_at(f, at + 4, n);
        const auto le = [&c](std::size_t p) {
          std::uint32_t v = 0;
          for (int i = 3; i >= 0; --i) v = (v << 8) | static_cast<std::uint8_t>(c[p + static_cast<std::size_t>(i)]);
          return v;
        };
        if (c.size() >= 8) {
          std::size_t p = 4 + static_cast<std::size_t>(le(0));
          if (p + 4 <= c.size()) {
            std::uint32_t count = le(p);
            for (p += 4; count > 0 && p + 4 <= c.size(); --count) {
              const std::size_t len = le(p);
              p += 4;
              if (len > c.size() - p) break;
              const std::string kv = c.substr(p, len);
              p += len;
              const auto eq = kv.find('=');
              if (eq == std::string::npos) continue;
              const std::string key = lower(kv.substr(0, eq));
              if (key == "serato_markers_v2") out.markers = flac_payload(kv.substr(eq + 1));
              else if (key == "serato_beatgrid") out.grid = flac_payload(kv.substr(eq + 1));
            }
          }
        }
      }
      if (h[0] & 128) break;
      at += 4 + n;
    }
  }
  return out;
}

// "Serato Markers2": 01 01, then base64 of 01 01 and [name\0][u32 length][data] entries.
void serato_marks(const std::string& payload, XTrack& t) {
  if (payload.size() < 2) return;
  const std::string d = base64_decode(payload.substr(2));
  std::size_t at = 2;
  while (at < d.size() && d[at] != '\0') {
    const std::size_t nul = d.find('\0', at);
    if (nul == std::string::npos || nul + 5 > d.size()) return;
    const std::string type = d.substr(at, nul - at);
    const std::size_t n = be32(d, nul + 1);
    if (n > d.size() - nul - 5) return;
    const std::string e = d.substr(nul + 5, n);
    const auto text = [&e](std::size_t from) { return from < e.size() ? std::string(e.c_str() + from) : std::string(); };
    XMark m;
    if (type == "CUE" && e.size() >= 12) {  // 00 index position 00 r g b 00 00 name
      m.num = static_cast<std::uint8_t>(e[1]);
      m.start_ms = be32(e, 2);
      m.color = static_cast<int>(be32(e, 6) & 0xFFFFFF);
      m.name = text(12);
      if (m.num <= 63) t.marks.push_back(std::move(m));
    } else if (type == "LOOP" && e.size() >= 20) {  // 00 index start end ffffffff argb 00 locked name
      m.type = 4;
      m.num = -1;  // saved loops have their own numbers in Serato: they do not take hot cue slots here
      m.start_ms = be32(e, 2);
      m.end_ms = be32(e, 6);
      m.name = text(20);
      if (m.end_ms > m.start_ms) t.marks.push_back(std::move(m));
    }
    at = nul + 5 + n;
  }
}

// "Serato BeatGrid": 01 00, u32 count, then (f32 seconds, u32 beats to the next) ... and last (f32 seconds, f32 bpm).
void serato_grid(const std::string& d, XTrack& t) {
  if (d.size() < 14) return;
  const std::uint32_t count = be32(d, 2);
  if (count == 0 || count > 10000 || d.size() < 6 + 8ull * count) return;
  const auto f32 = [&d](std::size_t at) {
    const std::uint32_t v = be32(d, at);
    float out;
    std::memcpy(&out, &v, sizeof out);
    return static_cast<double>(out);
  };
  std::vector<BeatSection> grid;
  for (std::uint32_t i = 0; i < count; ++i) {
    const std::size_t at = 6 + 8ull * i;
    const double pos = f32(at);
    double bpm = 0;
    if (i + 1 < count) {
      const double span = f32(at + 8) - pos;
      if (span > 0) bpm = be32(d, at + 4) * 60.0 / span;
    } else {
      bpm = f32(at + 4);
    }
    if (!(pos > -3600 && pos < 1e6 && bpm > 0 && bpm < 1000)) return;  // a grid that does not make sense is not taken
    BeatSection b;
    b.first_beat_ms = round_ms(pos * 1000.0);
    b.bpm = bpm;
    b.bar_beat = 1;
    grid.push_back(b);
  }
  t.grid = std::move(grid);
}

// Runs the shared import over entries and a playlist tree already read.
InterchangeStats apply_foreign(Library& lib, const InterchangeImportOptions& opt, InterchangeStats st, const std::vector<XTrack>& tracks,
                               const XNode& tree, const char* what) {
  try {
    EditScope import_scope("import");
    Transaction tx(lib.db());
    Importer im(lib, opt, st);
    im.pls = lib.playlists();
    im.tracks(tracks);
    if (opt.import_playlists) im.node(tree, 0, 0);
    if (!opt.dry_run) tx.commit();
    st.ok = true;
    DH_LOG(Info, "%s: %d added, %d matched, %d playlists%s", what, st.tracks_added, st.tracks_matched_by_path + st.tracks_matched_by_name,
           st.playlists_created, opt.dry_run ? " (dry run)" : "");
  } catch (const std::exception& e) {
    st = InterchangeStats{};
    st.dry_run = opt.dry_run;
    st.error = std::string("import failed, nothing was changed: ") + e.what();
  }
  return st;
}

// ---- Serato: play history (experimental) -----------------------------------------------------------------------------
// History/Sessions/<n>.session holds the same tagged chunks as a crate: "oent" entries, each with an "adat" chunk of
// [u32 field id][u32 length][value] fields. There is no published specification: the ids below come from community
// notes and have not been checked against real files.
constexpr std::uint32_t kPlayPath = 2, kPlayTitle = 6, kPlayArtist = 7, kPlayStart = 28, kPlayEnd = 29, kPlayDeck = 31,
                        kPlaySeconds = 45;
constexpr std::uint32_t kLastSaneTime = 4102444800u;  // 2100-01-01
constexpr std::uint32_t kMaxPlaySeconds = 24 * 3600;

}  // namespace

std::vector<SeratoPlay> parse_serato_session(const std::string& d) {
  std::vector<SeratoPlay> out;
  serato_fields(d, 0, d.size(), [&](const std::string& tag, std::size_t p, std::size_t n) {
    if (tag != "oent") return;
    serato_fields(d, p, p + n, [&](const std::string& inner, std::size_t q, std::size_t m) {
      if (inner != "adat") return;
      SeratoPlay play;
      std::uint32_t start = 0, end = 0, seconds = 0;
      for (std::size_t at = q, stop = q + m; stop - at >= 8;) {
        const std::uint32_t id = be32(d, at);
        const std::size_t len = be32(d, at + 4);
        at += 8;
        if (len > stop - at) break;
        const std::uint32_t number = len == 4 ? be32(d, at) : 0;
        if (id == kPlayPath) play.path = utf16be(d, at, len);
        else if (id == kPlayTitle) play.title = utf16be(d, at, len);
        else if (id == kPlayArtist) play.artist = utf16be(d, at, len);
        else if (id == kPlayStart) start = number;
        else if (id == kPlayEnd) end = number;
        else if (id == kPlayDeck && number >= 1 && number <= 4) play.deck = static_cast<int>(number);
        else if (id == kPlaySeconds) seconds = number;
        at += len;
      }
      if (play.path.empty() || start == 0 || start >= kLastSaneTime) return;
      if ((seconds == 0 || seconds > kMaxPlaySeconds) && end > start) seconds = end - start;
      if (seconds > kMaxPlaySeconds) seconds = 0;
      if (play.path.size() > 2 && play.path[1] == ':') std::replace(play.path.begin(), play.path.end(), '\\', '/');
      else if (play.path[0] != '/') play.path.insert(play.path.begin(), '/');
      play.started_at_ms = static_cast<std::int64_t>(start) * 1000;
      play.played_ms = static_cast<std::int64_t>(seconds) * 1000;
      out.push_back(std::move(play));
    });
  });
  return out;
}

InterchangeStats import_serato_history(Library& lib, const std::string& path, const InterchangeImportOptions& opt) {
  InterchangeStats st;
  st.dry_run = opt.dry_run;
  try {
    const fs::path given = from_utf8(path);
    std::error_code ec;
    std::vector<fs::path> files;
    if (fs::is_regular_file(given, ec)) {
      files.push_back(given);
    } else {
      for (const fs::path& dir : {given / "_Serato_" / "History" / "Sessions", given / "History" / "Sessions", given}) {
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
          if (it->path().extension() == ".session") files.push_back(it->path());
        if (!files.empty()) break;
      }
      std::sort(files.begin(), files.end());
    }
    EditScope import_scope("import");
    Transaction tx(lib.db());
    Db& db = lib.db();
    const auto mapped = [&](const char* entity, const std::string& key) {
      Stmt s(db, "SELECT local_id FROM import_map WHERE source = 'serato-history' AND entity = ?1 AND source_id = ?2");
      s.bind(1, entity).bind(2, key);
      return s.step() ? s.i64(0) : std::int64_t{0};
    };
    const auto remember = [&](const char* entity, const std::string& key, std::int64_t id) {
      Stmt s(db, "INSERT OR REPLACE INTO import_map(source, source_id, entity, local_id) VALUES ('serato-history', ?1, ?2, ?3)");
      s.bind(1, key).bind(2, entity).bind(3, id);
      s.run();
    };
    for (const fs::path& file : files) {
      std::error_code e2;
      if (fs::file_size(file, e2) > kMaxForeignBytes || e2) continue;
      const std::u8string full = file.u8string(), name = file.filename().u8string();
      std::string bytes, error;
      if (!read_file(std::string(full.begin(), full.end()), bytes, error)) {
        if (st.warnings.size() < 50) st.warnings.push_back(error);
        continue;
      }
      std::vector<SeratoPlay> plays = parse_serato_session(bytes);
      if (plays.empty()) continue;
      std::stable_sort(plays.begin(), plays.end(),
                       [](const SeratoPlay& a, const SeratoPlay& b) { return a.started_at_ms < b.started_at_ms; });
      const std::string session_key = std::string(name.begin(), name.end()) + ":" + std::to_string(plays.front().started_at_ms);
      std::int64_t session = mapped("session", session_key);
      for (const SeratoPlay& play : plays) {
        ++st.tracks_in_file;
        const auto track = lib.track_id_for_path(play.path);
        if (!track) {  // not in the library: nothing to attach the play to; a later run picks it up
          ++st.tracks_skipped;
          if (st.missing_paths.size() < 200) st.missing_paths.push_back(play.path);
          continue;
        }
        const std::string key = std::to_string(play.started_at_ms) + ":" + std::to_string(play.deck) + ":" + play.path;
        if (mapped("play", key)) continue;  // imported before
        if (!session) {
          Stmt i(db, "INSERT INTO history_sessions(started_at) VALUES (?1)");
          i.bind(1, plays.front().started_at_ms);
          i.run();
          session = db.last_insert_id();
          remember("session", session_key, session);
        }
        const std::string deck = play.deck ? std::string(1, static_cast<char>('A' + play.deck - 1)) : std::string("import");
        const std::int64_t id = lib.add_history(session, *track, deck, play.started_at_ms);
        lib.set_history_played(id, play.played_ms);
        remember("play", key, id);
        ++st.history_entries;
      }
    }
    if (st.tracks_in_file == 0) {
      st.error = "no plays found in " + path + " (looked for Serato .session files)";
      return st;
    }
    if (st.history_entries > 0) lib.rebuild_transitions();
    if (!opt.dry_run) tx.commit();
    st.ok = true;
  } catch (const std::exception& e) {
    st = InterchangeStats{};
    st.dry_run = opt.dry_run;
    st.error = std::string("import failed, nothing was changed: ") + e.what();
  }
  return st;
}

InterchangeStats import_traktor_nml(Library& lib, const std::string& path, const InterchangeImportOptions& opt) {
  InterchangeStats st;
  st.dry_run = opt.dry_run;
  try {
    std::error_code ec;
    if (fs::file_size(from_utf8(path), ec) > kMaxForeignBytes && !ec) {
      st.error = "the collection file is too large";
      return st;
    }
    std::string text;
    if (!read_file(path, text, st.error)) return st;
    XNode root;
    XmlParser parser(text);
    if (!parser.parse(root)) {
      st.error = parser.error();
      return st;
    }
    if (root.name != "NML") {
      st.error = "not a Traktor collection (the root element is <" + root.name + ">, expected <NML>)";
      return st;
    }
    std::vector<XTrack> tracks;
    XNode tree = node_of("PLAYLISTS"), top = folder_node("Traktor");
    if (const XNode* c = child(root, "COLLECTION"))
      for (const XNode& e : c->kids)
        if (e.name == "ENTRY") tracks.push_back(traktor_track(e, st.marks_ignored));
    if (const XNode* p = child(root, "PLAYLISTS"))
      if (const XNode* r = child(*p, "NODE")) traktor_lists(*r, top, 0);  // "$ROOT" is not a folder of its own
    if (!top.kids.empty()) tree.kids.push_back(std::move(top));
    return apply_foreign(lib, opt, std::move(st), tracks, tree, "traktor");
  } catch (const std::exception& e) {
    st.error = std::string("import failed, nothing was changed: ") + e.what();
    return st;
  }
}

InterchangeStats import_serato(Library& lib, const std::string& folder, const InterchangeImportOptions& opt) {
  InterchangeStats st;
  st.dry_run = opt.dry_run;
  try {
    fs::path dir = from_utf8(folder);
    std::error_code ec;
    if (fs::is_directory(dir / "_Serato_", ec)) dir /= "_Serato_";
    const bool has_db = fs::is_regular_file(dir / "database V2", ec), has_crates = fs::is_directory(dir / "Subcrates", ec);
    if (!has_db && !has_crates) {
      st.error = "no Serato library in " + folder + " (looked for \"database V2\" and \"Subcrates\")";
      return st;
    }
    // Paths in Serato's files are relative to the drive its folder is on.
    const std::u8string full = fs::absolute(dir, ec).generic_u8string();
    const std::string at(full.begin(), full.end());
    std::string root = "/";
    if (at.rfind("/Volumes/", 0) == 0) root = at.substr(0, at.find('/', 9)) + "/";
    else if (at.size() > 2 && at[1] == ':') root = at.substr(0, 3);
    // A folder that was copied elsewhere: its parent, then its grandparent's drive root, are tried for each file.
    const std::u8string above = fs::absolute(dir, ec).parent_path().generic_u8string();
    const std::string beside = std::string(above.begin(), above.end()) + "/";
    const auto full_path = [&](const std::string& rel) {
      if (rel.empty() || rel[0] == '/' || (rel.size() > 1 && rel[1] == ':')) return rel;
      const std::string on_drive = root + rel;
      if (path_exists(on_drive) || !path_exists(beside + rel)) return on_drive;
      return beside + rel;
    };

    std::vector<XTrack> tracks;
    std::set<std::string> known;
    const auto take = [&](XTrack t) {
      if (t.path.empty() || !known.insert(t.path).second) return;
      t.id = t.path;
      const SeratoTags tags = serato_tags_of(t.path);
      serato_marks(tags.markers, t);
      serato_grid(tags.grid, t);
      tracks.push_back(std::move(t));
    };
    const auto slurp = [&](const fs::path& file, std::string& out) {
      std::error_code e2;
      if (fs::file_size(file, e2) > kMaxForeignBytes && !e2) return false;
      const std::u8string u = file.u8string();
      return read_file(std::string(u.begin(), u.end()), out, st.error);
    };
    if (has_db) {
      std::string d;
      if (!slurp(dir / "database V2", d)) return st;
      serato_fields(d, 0, d.size(), [&](const std::string& tag, std::size_t p, std::size_t n) {
        if (tag != "otrk") return;
        XTrack t;
        serato_fields(d, p, p + n, [&](const std::string& f, std::size_t q, std::size_t m) {
          if (f == "pfil") t.path = full_path(utf16be(d, q, m));
          else if (f == "tsng") t.title = utf16be(d, q, m);
          else if (f == "tart") t.artist = utf16be(d, q, m);
          else if (f == "talb") t.album = utf16be(d, q, m);
          else if (f == "tgen") t.genre = utf16be(d, q, m);
          else if (f == "tcom" && t.comment.empty()) t.comment = utf16be(d, q, m);
          else if (f == "tcmt") t.comment = utf16be(d, q, m);
          else if (f == "tkey") t.key = utf16be(d, q, m);
          else if (f == "tbpm") {
            const std::string s = utf16be(d, q, m);
            double v = 0;
            if (parse_num(&s, v) && v > 0 && v < 1000) t.bpm = v;
          }
        });
        take(std::move(t));
      });
    }

    // Crates: one file each, "Folder%%Crate.crate".
    XNode tree = node_of("PLAYLISTS"), top = folder_node("Serato");
    std::vector<fs::path> crates;
    for (fs::directory_iterator it(dir / "Subcrates", ec), end; has_crates && !ec && it != end; it.increment(ec))
      if (it->path().extension() == ".crate") crates.push_back(it->path());
    std::sort(crates.begin(), crates.end());
    for (const fs::path& file : crates) {
      std::string d;
      if (!slurp(file, d)) return st;
      const std::u8string stem = file.stem().u8string();
      std::vector<std::string> parts;
      std::string rest(stem.begin(), stem.end());
      for (std::size_t cut; (cut = rest.find("%%")) != std::string::npos; rest.erase(0, cut + 2)) parts.push_back(rest.substr(0, cut));
      parts.push_back(rest);
      XNode list = list_node(parts.back());
      serato_fields(d, 0, d.size(), [&](const std::string& tag, std::size_t p, std::size_t n) {
        if (tag != "otrk") return;
        serato_fields(d, p, p + n, [&](const std::string& f, std::size_t q, std::size_t m) {
          if (f != "ptrk") return;
          const std::string path = full_path(utf16be(d, q, m));
          XTrack t;
          t.path = path;
          take(std::move(t));  // a crate may hold a file the database does not
          add_entry(list, path);
        });
      });
      XNode* into = &top;
      for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        XNode* next = nullptr;
        for (XNode& k : into->kids)
          if (k.str("Type") == "0" && k.str("Name") == parts[i]) next = &k;
        if (!next) {
          into->kids.push_back(folder_node(parts[i]));
          next = &into->kids.back();
        }
        into = next;
      }
      into->kids.push_back(std::move(list));
    }
    st.error.clear();
    if (!top.kids.empty()) tree.kids.push_back(std::move(top));
    return apply_foreign(lib, opt, std::move(st), tracks, tree, "serato");
  } catch (const std::exception& e) {
    st.error = std::string("import failed, nothing was changed: ") + e.what();
    return st;
  }
}
