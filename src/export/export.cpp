// export.pdb / exportExt.pdb writer (DeviceSQL pages) and the USB export driver. Layout per the public DJ Link
// Ecosystem Analysis "rekordbox export" page and the crate-digger Kaitai description; the audit trail and the
// remaining guesses are in docs/EXPORT.md. Pages are streamed to disk, every file is staged under a temporary
// name and moved into place in one commit phase; a failed run removes what it created.
#include "deckhand/export/export.hpp"

#include <deque>
#include <algorithm>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

#include "anlz_writer.hpp"
#include "bytes.hpp"
#include "onelibrary.hpp"
#include "readback.hpp"
#include "deckhand/export/export_check.hpp"
#include "deckhand/export/export_preflight.hpp"
#include "deckhand/export/export_stems.hpp"
#include "stem_wav.hpp"
#include "deckhand/log/log.hpp"

namespace deckhand::usbexport {
namespace {

using namespace detail;
namespace fs = std::filesystem;

constexpr std::size_t kPage = 4096;
constexpr std::size_t kHeap = 0x28;
constexpr std::uint32_t kNumTables = 20;
constexpr std::uint32_t kNoNext = 0x03FFFFFF;
constexpr std::size_t kMaxDbPath = 500;  // DB path strings are never truncated; longer paths are an error

enum TableType : std::uint32_t {
  kTracks = 0, kGenres = 1, kArtists = 2, kAlbums = 3, kLabels = 4, kKeys = 5, kColors = 6,
  kPlaylistTree = 7, kPlaylistEntries = 8, kArtwork = 13, kColumns = 16
};
enum ExtTableType : std::uint32_t { kExtTags = 3, kExtTagTracks = 4 };

// ---- DeviceSQL strings -------------------------------------------------------------------------------------

Bytes dsql(const std::string& s, std::size_t cap = 254) {
  Bytes b;
  const std::string c = cap_utf8(s, cap);
  const bool ascii = std::all_of(c.begin(), c.end(), [](char ch) { return static_cast<unsigned char>(ch) < 0x80; });
  if (ascii && c.size() <= 126) {
    put_u8(b, ((c.size() + 1) << 1) | 1);
    b.insert(b.end(), c.begin(), c.end());
  } else if (ascii) {
    put_u8(b, 0x40);
    put_le16(b, static_cast<std::uint32_t>(c.size() + 4));
    put_u8(b, 0);
    b.insert(b.end(), c.begin(), c.end());
  } else {
    const std::u16string u = utf8_to_utf16(c);
    put_u8(b, 0x90);
    put_le16(b, static_cast<std::uint32_t>(u.size() * 2 + 4));
    put_u8(b, 0);
    for (char16_t ch : u) put_le16(b, ch);
  }
  return b;
}

void pad4(Bytes& b) {
  while (b.size() % 4) b.push_back(0);
}

// ---- rows --------------------------------------------------------------------------------------------------

struct Row {
  Bytes data;
  bool shift = false;  // patch index_shift (offset 2) with 0x20 * position in page
};

Row id_name_row(std::uint32_t id, const std::string& name) {
  Row r;
  put_le32(r.data, id);
  Bytes s = dsql(name);
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

Row key_row(std::uint32_t id, const std::string& name) {
  Row r;
  put_le32(r.data, id);
  put_le32(r.data, id);
  Bytes s = dsql(name);
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

Row color_row(std::uint32_t id, const std::string& name) {
  Row r;
  put_le32(r.data, 0);  // unknown1 (5 bytes: u32 + u8)
  put_u8(r.data, 1);
  put_le16(r.data, id);
  put_u8(r.data, 0);
  Bytes s = dsql(name);
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

// "about 200 bytes" is where the documentation says the far-name variants start.
constexpr std::size_t kFarNameBytes = 200;

Row artist_row(std::uint32_t id, const std::string& name) {
  Row r;
  r.shift = true;
  const Bytes s = dsql(name);
  const bool far = s.size() > kFarNameBytes;
  put_le16(r.data, far ? 0x64 : 0x60);
  put_le16(r.data, 0);
  put_le32(r.data, id);
  if (far) {
    put_le16(r.data, 3);
    put_le16(r.data, 12);
  } else {
    put_u8(r.data, 3);
    put_u8(r.data, 10);
  }
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

Row album_row(std::uint32_t id, std::uint32_t artist_id, const std::string& name) {
  Row r;
  r.shift = true;
  const Bytes s = dsql(name);
  const bool far = s.size() > kFarNameBytes;
  put_le16(r.data, far ? 0x84 : 0x80);
  put_le16(r.data, 0);
  put_le32(r.data, 0);
  put_le32(r.data, artist_id);
  put_le32(r.data, id);
  put_le32(r.data, 0);
  if (far) {
    put_le16(r.data, 3);
    put_le16(r.data, 0x18);
  } else {
    put_u8(r.data, 3);
    put_u8(r.data, 0x16);
  }
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

// exportExt.pdb tag / tag category row (export page "Tag Rows"). The unknown string is an empty string that sits
// directly after the fixed part; the name follows it.
Row tag_row(std::uint32_t index, std::uint32_t category, std::uint32_t category_pos, std::uint32_t id,
            bool is_category, const std::string& name) {
  Row r;
  const Bytes s = dsql(name);
  const bool far = s.size() > kFarNameBytes;
  put_le16(r.data, far ? 0x0684 : 0x0680);
  put_le16(r.data, 0x20 * index);
  put_le32(r.data, 0);
  put_le32(r.data, 0);
  put_le32(r.data, category);
  put_le32(r.data, category_pos);
  put_le32(r.data, id);
  put_le32(r.data, is_category ? 1 : 0);
  if (far) {
    put_le16(r.data, 3);
    put_le16(r.data, 0x23);  // name
    put_le16(r.data, 0x22);  // always-empty string
    put_u8(r.data, 3);       // the empty string
  } else {
    put_u8(r.data, 3);
    put_u8(r.data, 0x20);  // name
    put_u8(r.data, 0x1F);  // always-empty string
    put_u8(r.data, 3);     // the empty string
  }
  r.data.insert(r.data.end(), s.begin(), s.end());
  pad4(r.data);
  return r;
}

Row tag_track_row(std::uint32_t track_id, std::uint32_t tag_id) {
  Row r;
  put_le32(r.data, 0);
  put_le32(r.data, track_id);
  put_le32(r.data, tag_id);
  put_le32(r.data, 3);
  return r;
}

struct TrackRec {
  const ExportTrack* t;
  std::uint32_t artist = 0, album = 0, genre = 0, key = 0;
  std::uint64_t file_size = 0;
  std::string file_path, file_name, analyze_path, date;
  unsigned file_type = 0;
  // Set when the audio is written as a converted 24-bit WAV instead of a plain copy.
  bool converted = false;
  bool generated = false;  // stem track: the audio is rendered from the stem cache
  bool kept = false;       // already on the stick (ExportOptions::keep_existing): its files are left as they are
  int bitrate_kbps = 0, sample_rate = 0, depth = 16;
  ConversionPlan plan;
  FormatInfo fmt;
};

Row track_row(const TrackRec& r) {
  const ExportTrack& t = *r.t;
  Row row;
  row.shift = true;
  Bytes& b = row.data;
  b.assign(0x88, 0);
  set_le16(b, 0x00, 0x24);
  set_le32(b, 0x04, 0x000C0700);  // bitmask: meaning unknown, copied from observed exports (guess)
  set_le32(b, 0x08, static_cast<std::uint32_t>(std::max(0, (r.converted || r.generated) ? r.sample_rate : t.sample_rate)));
  set_le32(b, 0x10, static_cast<std::uint32_t>(r.file_size));
  set_le16(b, 0x18, 19048);
  set_le16(b, 0x1A, 30967);
  set_le32(b, 0x20, r.key);
  set_le32(b, 0x30, static_cast<std::uint32_t>(std::max(0, (r.converted || r.generated) ? r.bitrate_kbps : t.bitrate)));
  set_le32(b, 0x34, static_cast<std::uint32_t>(std::max(0, t.track_number)));
  set_le32(b, 0x38, static_cast<std::uint32_t>(std::max(0.0, t.bpm) * 100.0 + 0.5));
  set_le32(b, 0x3C, r.genre);
  set_le32(b, 0x40, r.album);
  set_le32(b, 0x44, r.artist);
  set_le32(b, 0x48, static_cast<std::uint32_t>(t.id));
  set_le16(b, 0x50, static_cast<std::uint32_t>(std::max(0, t.year)));
  set_le16(b, 0x52, static_cast<std::uint32_t>(r.depth));
  set_le16(b, 0x54, static_cast<std::uint32_t>(std::min<std::int64_t>(0xFFFF, std::max<std::int64_t>(0, t.duration_ms) / 1000)));
  set_le16(b, 0x56, 0x29);
  b[0x58] = static_cast<std::uint8_t>(std::clamp(t.color_id, 0, 8));
  b[0x59] = static_cast<std::uint8_t>(std::clamp(t.rating, 0, 5));
  set_le16(b, 0x5A, r.file_type);
  set_le16(b, 0x5C, 3);
  std::string str[21];
  str[2] = "1";
  str[10] = r.date;
  str[14] = r.analyze_path;
  str[15] = r.date;
  str[16] = t.comment;
  str[17] = t.title;
  str[19] = r.file_name;
  str[20] = r.file_path;
  for (int i = 0; i < 21; ++i) {
    set_le16(b, 0x5E + 2 * i, static_cast<std::uint32_t>(b.size()));
    const Bytes s = dsql(str[i], i == 20 || i == 14 ? kMaxDbPath : (i == 19 ? 255 : 254));
    b.insert(b.end(), s.begin(), s.end());
  }
  pad4(b);
  return row;
}

// ---- pages -------------------------------------------------------------------------------------------------

struct Table {
  std::uint32_t type = 0;
  std::vector<Row> rows;
  std::vector<std::pair<std::size_t, std::size_t>> pages;  // row ranges
  std::uint32_t index_page = 0, last_page = 0, empty_page = 0;
};

std::size_t index_bytes(std::size_t n) {
  if (n == 0) return 0;
  const std::size_t full = (n - 1) / 16;
  return full * 36 + 4 + 2 * (n - full * 16);
}

bool paginate(Table& t, std::string& error) {
  std::size_t begin = 0;
  while (begin < t.rows.size()) {
    std::size_t end = begin, heap = 0;
    while (end < t.rows.size()) {
      const std::size_t n = end - begin + 1;
      if (kHeap + heap + t.rows[end].data.size() + index_bytes(n) > kPage) break;
      heap += t.rows[end].data.size();
      ++end;
    }
    if (end == begin) {
      error = "export: a database row does not fit in one page";
      return false;
    }
    t.pages.emplace_back(begin, end);
    begin = end;
  }
  return true;
}

using Page = std::vector<std::uint8_t>;

void write_header(Page& f, std::uint32_t page, std::uint32_t type, std::uint32_t next, std::uint32_t seq,
                  std::uint32_t nrows, std::uint32_t flags) {
  set_le32(f, 4, page);
  set_le32(f, 8, type);
  set_le32(f, 12, next);
  set_le32(f, 16, seq);
  // num_row_offsets: low 13 bits, num_rows: next 11 bits (little-endian bit order, Kaitai `bit-endian: le`).
  const std::uint32_t packed = (nrows & 0x1FFF) | ((nrows & 0x7FF) << 13);
  f[0x18] = static_cast<std::uint8_t>(packed);
  f[0x19] = static_cast<std::uint8_t>(packed >> 8);
  f[0x1A] = static_cast<std::uint8_t>(packed >> 16);
  f[0x1B] = static_cast<std::uint8_t>(flags);
}

void write_data_page(Page& f, std::uint32_t page, const Table& t, std::size_t begin, std::size_t end,
                     std::uint32_t next, std::uint32_t seq) {
  const std::size_t n = end - begin;
  write_header(f, page, t.type, next, seq, static_cast<std::uint32_t>(n), 0x24);
  std::size_t heap = 0;
  std::vector<std::uint32_t> pf((n + 15) / 16 + 1, 0);
  for (std::size_t k = 0; k < n; ++k) {
    const Row& src = t.rows[begin + k];
    std::copy(src.data.begin(), src.data.end(), f.begin() + kHeap + heap);
    if (src.shift) set_le16(f, kHeap + heap + 2, static_cast<std::uint32_t>(0x20 * k));
    const std::size_t g = k / 16, i = k % 16;
    const std::size_t base = kPage - 36 * g;
    set_le16(f, base - 6 - 2 * i, static_cast<std::uint32_t>(heap));
    pf[g] |= 1u << i;
    set_le16(f, base - 4, pf[g]);
    set_le16(f, base - 2, pf[g]);  // transaction row flags: all rows touched
    heap += src.data.size();
  }
  set_le16(f, 0x1C, static_cast<std::uint32_t>(kPage - kHeap - index_bytes(n) - heap));  // free_size
  set_le16(f, 0x1E, static_cast<std::uint32_t>(heap));                                    // used_size
  set_le16(f, 0x20, static_cast<std::uint32_t>(n));  // transaction_row_count
  set_le16(f, 0x22, 0);
}

// Index page: the index-specific header follows the common 0x20-byte header (page "Index Pages").
void write_index_page(Page& f, std::uint32_t page, std::uint32_t type, std::uint32_t next, std::uint32_t seq) {
  write_header(f, page, type, next, seq, 0, 0x64);
  set_le16(f, 0x20, 0x1FFF);  // unknowna
  set_le16(f, 0x22, 0x1FFF);  // unknownb
  set_le16(f, 0x24, 0x03EC);  // magic
  set_le16(f, 0x26, 0);       // next_offset
  set_le32(f, 0x28, page);
  set_le32(f, 0x2C, next);
  set_le32(f, 0x30, 0x03FFFFFF);
  set_le32(f, 0x34, 0);
  set_le16(f, 0x38, 0);       // num_entries
  set_le16(f, 0x3A, 0x1FFF);  // first_empty
  for (std::size_t p = 0x3C; p + 4 <= kPage; p += 4) set_le32(f, p, 0x1FFFFFF8);
}

// Plans the page layout of a database made of `tables`, then streams it to `path`. Page 0 carries the header.
bool stream_pdb(const fs::path& path, std::vector<Table>& tables, std::uint32_t& total_pages, std::string& error) {
  std::uint32_t next = 1;
  for (auto& t : tables) {
    if (!paginate(t, error)) return false;
    t.index_page = next++;
    next += static_cast<std::uint32_t>(t.pages.size());
    t.last_page = t.pages.empty() ? t.index_page : next - 1;
    t.empty_page = next++;
  }
  total_pages = next;
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    error = "export: cannot write " + path.string();
    return false;
  }
  auto emit = [&](const Page& p) { out.write(reinterpret_cast<const char*>(p.data()), static_cast<std::streamsize>(p.size())); };
  Page head(kPage, 0);
  set_le32(head, 4, kPage);
  set_le32(head, 8, static_cast<std::uint32_t>(tables.size()));
  set_le32(head, 12, total_pages);
  set_le32(head, 16, 1);
  set_le32(head, 20, total_pages + 1);  // sequence counter: "next" page sequence number
  for (std::size_t i = 0; i < tables.size(); ++i) {
    const Table& t = tables[i];
    const std::size_t p = 0x1C + 16 * i;
    set_le32(head, p, t.type);
    set_le32(head, p + 4, t.empty_page);
    set_le32(head, p + 8, t.index_page);
    set_le32(head, p + 12, t.last_page);
  }
  emit(head);
  Page pg(kPage);
  for (const Table& t : tables) {
    std::fill(pg.begin(), pg.end(), 0);
    write_index_page(pg, t.index_page, t.type, t.pages.empty() ? t.empty_page : t.index_page + 1, t.index_page);
    emit(pg);
    for (std::size_t k = 0; k < t.pages.size(); ++k) {
      const std::uint32_t page = t.index_page + 1 + static_cast<std::uint32_t>(k);
      const std::uint32_t nx = k + 1 < t.pages.size() ? page + 1 : t.empty_page;
      std::fill(pg.begin(), pg.end(), 0);
      write_data_page(pg, page, t, t.pages[k].first, t.pages[k].second, nx, page);
      emit(pg);
    }
    std::fill(pg.begin(), pg.end(), 0);
    write_header(pg, t.empty_page, t.type, kNoNext, t.empty_page, 0, 0x24);
    set_le16(pg, 0x1C, static_cast<std::uint32_t>(kPage - kHeap));
    emit(pg);
  }
  out.flush();
  if (!out) {
    error = "export: cannot write " + path.string() + " (disk full?)";
    return false;
  }
  return true;
}

// ---- helpers -----------------------------------------------------------------------------------------------

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string lower_ext(const std::string& path) {
  const auto dot = path.find_last_of('.');
  const auto slash = path.find_last_of("/\\");
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
  return lower(path.substr(dot + 1));
}

unsigned file_type_of(const std::string& ext) {
  if (ext == "mp3") return 1;
  if (ext == "m4a" || ext == "aac" || ext == "mp4") return 4;
  if (ext == "flac") return 5;
  if (ext == "wav") return 0x0B;
  if (ext == "aif" || ext == "aiff") return 0x0C;
  return 0;
}

std::string hex(std::uint32_t v, int width) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%0*X", width, v);
  return buf;
}

std::string analyze_dir(int id) {
  const std::uint32_t uid = static_cast<std::uint32_t>(id);
  std::uint32_t h = uid * 2246822519u;
  h ^= h >> 15;
  return "P" + hex(h & 0xFFF, 3) + "/" + hex(uid * 2654435761u, 8);  // odd multiplier: unique per id
}

std::string today() {
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  char buf[16];
  std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
  return buf;
}

const char* const kColorNames[8] = {"Pink", "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple"};

// Column names: undocumented table (type 0x10); contents are a best-effort guess, see docs/EXPORT.md.
const char* const kColumnNames[] = {"GENRE", "ARTIST", "ALBUM", "TRACK", "BPM", "RATING", "YEAR", "REMIXER",
                                    "LABEL", "ORIGINAL ARTIST", "KEY", "CUE", "COLOR", "TIME", "BITRATE",
                                    "FILE NAME", "PLAYLIST", "HOT CUE BANK", "HISTORY", "SEARCH", "COMMENTS",
                                    "DATE ADDED", "DJ PLAY COUNT", "FOLDER", "DEFAULT", "ALPHABET", "MATCHING"};

bool validate_input(const std::vector<ExportTrack>& tracks, const std::vector<ExportPlaylist>& lists, std::string& error) {
  std::set<int> ids;
  for (const auto& t : tracks) {
    if (t.id <= 0 || !ids.insert(t.id).second) {
      error = "export: track ids must be unique and > 0";
      return false;
    }
  }
  std::map<int, const ExportPlaylist*> byid;
  for (const auto& p : lists) {
    if (p.id <= 0 || !byid.emplace(p.id, &p).second) {
      error = "export: playlist ids must be unique and > 0";
      return false;
    }
  }
  for (const auto& p : lists) {
    if (p.parent_id != 0) {
      const auto it = byid.find(p.parent_id);
      if (it == byid.end() || !it->second->is_folder) {
        error = "export: playlist parent is not a folder: " + p.name;
        return false;
      }
    }
    int depth = 0;
    for (int cur = p.parent_id; cur != 0; cur = byid[cur]->parent_id) {
      if (++depth > 64) {
        error = "export: playlist folder cycle at " + p.name;
        return false;
      }
    }
    if (!p.is_folder) {
      for (int id : p.track_ids) {
        if (!ids.count(id)) {
          error = "export: playlist '" + p.name + "' references an unknown track id";
          return false;
        }
      }
    }
  }
  return true;
}

// Cheap content check for "is this already the same audio file": size, first and last 64 KiB.
bool same_file_content(const fs::path& a, const fs::path& b) {
  std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
  if (!fa || !fb) return false;
  auto sample = [](std::ifstream& f, std::streamoff pos) {
    std::vector<char> buf(65536);
    f.clear();
    f.seekg(pos);
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<std::size_t>(std::max<std::streamsize>(0, f.gcount())));
    return buf;
  };
  std::error_code ec;
  const auto size = static_cast<std::streamoff>(fs::file_size(a, ec));
  if (ec) return false;
  if (sample(fa, 0) != sample(fb, 0)) return false;
  const std::streamoff tail = std::max<std::streamoff>(0, size - 65536);
  return tail == 0 || sample(fa, tail) == sample(fb, tail);
}

// True when the file already holds exactly these bytes.
bool same_bytes(const fs::path& path, const Bytes& data) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) != data.size() || ec) return false;
  std::ifstream f(path, std::ios::binary);
  Bytes on_disk(data.size());
  if (!f || !f.read(reinterpret_cast<char*>(on_disk.data()), static_cast<std::streamsize>(on_disk.size()))) return false;
  return on_disk == data;
}

// ---- transaction: stage under temporary names, commit by rename, roll back on failure -----------------------

// Asks the system to put one file's data on the device.
bool flush_file(const fs::path& path) {
#if defined(_WIN32)
  const int fd = _wopen(path.c_str(), _O_RDWR | _O_BINARY);
  if (fd < 0) return false;
  const bool ok = _commit(fd) == 0;
  _close(fd);
#else
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
#endif
  return ok;
}

class Txn {
 public:
  bool mkdirs(const fs::path& dir, std::string& error) {
    if (known_.count(dir.string())) return true;
    std::error_code ec;
    std::vector<fs::path> missing;
    for (fs::path p = dir; !p.empty() && !fs::exists(p, ec); p = p.parent_path()) {
      missing.push_back(p);
      if (p == p.parent_path()) break;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
      ec.clear();
      if (!fs::create_directory(*it, ec) || ec) {
        error = "export: cannot create folder " + it->string() + (ec ? ": " + ec.message() : "");
        return false;
      }
      created_dirs_.push_back(*it);
    }
    known_.insert(dir.string());
    return true;
  }

  // True when this run had to create the folder.
  bool created(const fs::path& dir) const {
    return std::find(created_dirs_.begin(), created_dirs_.end(), dir) != created_dirs_.end();
  }

  // Registers `final` and returns the temporary path to write to.
  fs::path stage(const fs::path& final) {
    entries_.push_back({final, fs::path(final.string() + ".dhtmp"), false, false, false});
    return entries_.back().tmp;
  }

  // Registers `final` for a file the caller writes itself; returns the temporary path.
  bool stage_file(const fs::path& final, fs::path& tmp, std::string& error) {
    if (!mkdirs(final.parent_path(), error)) return false;
    tmp = stage(final);
    return true;
  }

  bool write(const fs::path& final, const Bytes& data, std::string& error) {
    if (!mkdirs(final.parent_path(), error)) return false;
    // A re-export finds most analysis files as they were: reading them back is far quicker than writing them again.
    // They are still flushed with the rest.
    if (same_bytes(final, data)) {
      std::error_code ec;
      fs::remove(fs::path(final.string() + ".dhtmp"), ec);  // left by an interrupted export
      entries_.push_back({final, fs::path(), false, false, true});
      return true;
    }
    const fs::path tmp = stage(final);
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (f) f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!f || !f.flush()) {
      error = "export: cannot write " + final.string() + " (disk full or not writable?)";
      return false;
    }
    return true;
  }

  bool copy(const fs::path& src, const fs::path& final, std::string& error) {
    if (!mkdirs(final.parent_path(), error)) return false;
    const fs::path tmp = stage(final);
    std::error_code ec;
    fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) {
      error = "export: cannot copy " + src.string() + ": " + ec.message();
      return false;
    }
    return true;
  }

  // After commit(): make the system write the new files to the drive now, not at its leisure. A stick pulled right after
  // "export finished" then holds what was written.
  bool flush_to_drive(std::string& error) const {
    for (const Entry& e : entries_)
      if (!flush_file(e.final)) {
        error = "export: cannot finish writing " + e.final.string() + " (was the stick removed?)";
        return false;
      }
    return true;
  }

  bool commit(int fail_after, std::string& error) {
    int done = 0;
    for (Entry& e : entries_) {
      std::error_code ec;
      if (fail_after >= 0 && done >= fail_after) {
        error = "export: simulated failure while finishing " + e.final.string();
        return false;
      }
      if (e.unchanged) {
        ++done;
        continue;
      }
      if (fs::exists(e.final, ec)) {
        fs::rename(e.final, e.final.string() + ".dhold", ec);
        if (ec) {
          error = "export: cannot replace " + e.final.string() + ": " + ec.message();
          return false;
        }
        e.had_old = true;
      }
      fs::rename(e.tmp, e.final, ec);
      if (ec) {
        if (e.had_old) fs::rename(e.final.string() + ".dhold", e.final, ec);
        e.had_old = false;
        error = "export: cannot move " + e.final.string() + " into place: " + ec.message();
        return false;
      }
      e.committed = true;
      ++done;
    }
    std::error_code ec;
    for (const Entry& e : entries_)
      if (e.had_old) fs::remove(e.final.string() + ".dhold", ec);
    entries_.clear();
    created_dirs_.clear();
    return true;
  }

  void rollback() {
    std::error_code ec;
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
      if (it->unchanged) continue;  // nothing was done to it
      if (it->committed) {
        fs::remove(it->final, ec);
        if (it->had_old) fs::rename(it->final.string() + ".dhold", it->final, ec);
      } else {
        fs::remove(it->tmp, ec);
      }
    }
    for (auto it = created_dirs_.rbegin(); it != created_dirs_.rend(); ++it) fs::remove(*it, ec);  // only if empty
    entries_.clear();
    created_dirs_.clear();
  }

 private:
  struct Entry {
    fs::path final, tmp;
    bool committed = false, had_old = false, unchanged = false;
  };
  std::vector<Entry> entries_;
  std::vector<fs::path> created_dirs_;
  std::set<std::string> known_;
};

std::uintmax_t available_space(const fs::path& root) {
  std::error_code ec;
  fs::path q = root;
  while (!q.empty() && !fs::exists(q, ec) && q != q.parent_path()) q = q.parent_path();
  if (q.empty()) q = ".";
  const auto info = fs::space(q, ec);
  return ec ? ~std::uintmax_t{0} : info.available;
}

struct CopyPlan {
  fs::path from, to;
  std::uint64_t size = 0;
  bool convert = false;  // write as 24-bit WAV instead of copying
  std::shared_ptr<const StemRender> stem;  // render this stem mix instead of copying
  FormatInfo fmt;
  ConversionPlan plan;
};

// "Folder/Sub/Name" of every list, by id. A damaged library can hold a cycle: the walk is bounded.
std::map<int, std::string> list_paths(const std::vector<ExportPlaylist>& lists) {
  std::map<int, const ExportPlaylist*> by_id;
  for (const auto& p : lists) by_id[p.id] = &p;
  std::map<int, std::string> out;
  for (const auto& p : lists) {
    std::string path = p.name;
    int parent = p.parent_id;
    for (int depth = 0; depth < 64; ++depth) {
      const auto it = by_id.find(parent);
      if (it == by_id.end()) break;
      path = it->second->name + "/" + path;
      parent = it->second->parent_id;
    }
    out[p.id] = std::move(path);
  }
  return out;
}

// ---- read-back check: nothing is moved into place until what was written reads back as intended ----------------

// Where a file of this run can be read before the commit: its temporary name, or itself when it was left as it was.
fs::path written_path(const fs::path& final) {
  const fs::path tmp = final.string() + ".dhtmp";
  std::error_code ec;
  return fs::exists(tmp, ec) ? tmp : final;
}

// One analysis file (kind 0 = .DAT, 1 = .EXT, 2 = .2EX): the bytes on the drive are the bytes meant, and they parse.
bool verify_anlz(const fs::path& final, const Bytes& meant, int kind, const ExportOptions& opt, std::string& error) {
  const fs::path file = written_path(final);
  if (opt.before_verify) opt.before_verify(file.string());
  ReadTrack parsed;
  std::string why;
  if (!same_bytes(file, meant)) why = "it does not hold what was written";
  else if (!detail::parse_anlz(meant, parsed, kind, why)) why = "it cannot be read back: " + why;
  if (why.empty()) return true;
  error = "export: check of " + final.string() + " failed (" + why + "); the library on the stick was not changed";
  return false;
}

bool pdb_matches(const Bytes& db, const std::vector<TrackRec>& recs, const std::vector<ExportPlaylist>& lists,
                 std::string& why) {
  ReadExport back;
  if (!detail::parse_export_pdb(db, back, why)) return false;
  if (back.tracks.size() != recs.size() || back.playlists.size() != lists.size()) {
    why = "it holds " + std::to_string(back.tracks.size()) + " tracks and " + std::to_string(back.playlists.size()) +
          " playlists instead of " + std::to_string(recs.size()) + " and " + std::to_string(lists.size());
    return false;
  }
  std::map<int, const ReadTrack*> tracks;
  for (const ReadTrack& t : back.tracks) tracks[t.track.id] = &t;
  for (const TrackRec& r : recs) {
    const auto it = tracks.find(r.t->id);
    if (it == tracks.end() || it->second->file_path != r.file_path || it->second->analyze_path != r.analyze_path ||
        it->second->file_size != static_cast<std::uint32_t>(r.file_size)) {
      why = "track " + std::to_string(r.t->id) + " is missing or differs";
      return false;
    }
  }
  std::map<int, const ExportPlaylist*> playlists;
  for (const ExportPlaylist& p : back.playlists) playlists[p.id] = &p;
  for (const ExportPlaylist& p : lists) {
    const auto it = playlists.find(p.id);
    if (it == playlists.end() || it->second->parent_id != p.parent_id || it->second->is_folder != p.is_folder ||
        (!p.is_folder && it->second->track_ids != p.track_ids)) {
      why = "playlist " + std::to_string(p.id) + " is missing or differs";
      return false;
    }
  }
  return true;
}

bool verify_pdb(const fs::path& final, const std::vector<TrackRec>& recs, const std::vector<ExportPlaylist>& lists,
                const ExportOptions& opt, std::string& error) {
  const fs::path file = written_path(final);
  if (opt.before_verify) opt.before_verify(file.string());
  std::ifstream f(file, std::ios::binary);
  const Bytes db{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
  std::string why = "it cannot be read";
  if (f && pdb_matches(db, recs, lists, why)) return true;
  error = "export: check of " + final.string() + " failed (" + why + "); the library on the stick was not changed";
  return false;
}

bool export_impl(const std::vector<ExportTrack>& tracks_in, const std::vector<ExportPlaylist>& lists_in,
                 const ExportOptions& opt, Txn& txn, std::string& error, ExportResult* result) {
  if (opt.destination.empty()) {
    error = "export: no destination";
    return false;
  }
  if (result) result->stems.bytes = 0, result->stems.reused = 0;
  if (!validate_input(tracks_in, lists_in, error)) return false;
  std::string onelibrary_key;  // read before anything is written, so a bad key file changes nothing
  if (!opt.onelibrary_key_file.empty() && !detail::read_onelibrary_key(opt.onelibrary_key_file, onelibrary_key, error)) return false;
  std::vector<ExportPlaylist> lists = lists_in;
  std::vector<const ExportTrack*> tracks;
  for (const auto& t : tracks_in) tracks.push_back(&t);
  std::sort(tracks.begin(), tracks.end(), [](auto* a, auto* b) { return a->id < b->id; });

  const fs::path root = opt.destination;
  std::error_code ec;
  const std::string date = today();

  // Compatibility check (bounded header reads) and, when asked, the 24-bit WAV fix.
  const PlayerProfile* profile = find_player_profile(opt.player_profile);
  if (!profile) {
    error = "export: unknown player profile '" + opt.player_profile + "'";
    return false;
  }
  PreflightReport pre;
  std::map<int, std::size_t> pre_index;  // track id -> index in pre.tracks
  if (result || opt.convert_incompatible) {
    pre = preflight_export(tracks_in, *profile);
    for (std::size_t i = 0; i < pre.tracks.size(); ++i) pre_index[pre.tracks[i].track_id] = i;
  }

  // Dictionary tables.
  std::map<std::string, std::uint32_t> artists, genres, keys;
  std::map<std::pair<std::uint32_t, std::string>, std::uint32_t> albums;
  auto intern = [](std::map<std::string, std::uint32_t>& m, const std::string& s) -> std::uint32_t {
    if (s.empty()) return 0;
    return m.emplace(s, static_cast<std::uint32_t>(m.size() + 1)).first->second;
  };

  std::vector<TrackRec> recs;
  recs.reserve(tracks.size());
  std::set<std::string> used_paths;                 // case-insensitive destination paths taken in this run
  std::map<std::string, std::string> artist_dirs;   // lower -> first spelling (FAT is case-insensitive)
  std::map<std::string, std::string> album_dirs;
  std::map<std::string, std::string> source_rel;    // same source file exported twice shares one copy
  std::vector<CopyPlan> copies;
  std::uint64_t audio_bytes = 0;
  for (const ExportTrack* t : tracks) {
    TrackRec r;
    r.t = t;
    r.artist = intern(artists, t->artist);
    r.genre = intern(genres, t->genre);
    r.key = intern(keys, t->key);
    if (!t->album.empty()) {
      r.album = albums.emplace(std::make_pair(r.artist, t->album), static_cast<std::uint32_t>(albums.size() + 1))
                    .first->second;
    }
    std::error_code fe;
    const fs::path src = t->source_path;
    if (!t->source_path.empty()) {
      const auto sz = fs::file_size(src, fe);
      r.file_size = fe ? 0 : static_cast<std::uint64_t>(sz);
    }
    std::string ext = lower_ext(t->source_path);
    r.file_type = file_type_of(ext);
    std::string fname = src.filename().string();
    bool convert_this = false;
    const bool is_stem = t->stem != nullptr;
    if (is_stem) {
      ext = "wav";
      r.generated = true;
      r.file_type = file_type_of("wav");
      r.file_size = detail::wav_bytes(t->stem->frames, t->stem->bits);
      r.bitrate_kbps = t->bitrate;
      r.sample_rate = t->stem->sample_rate;
      r.depth = t->stem->bits;
      fname = t->title + ".wav";
    }
    if (opt.convert_incompatible && !t->source_path.empty()) {
      const auto pi = pre_index.find(t->id);
      if (pi != pre_index.end()) {
        const TrackPreflight& tp = pre.tracks[pi->second];
        if (tp.verdict == Verdict::WillNotPlay && tp.fixable && plan_pcm24_conversion(tp.format, *profile, r.plan, nullptr)) {
          convert_this = true;
          r.converted = true;
          r.fmt = tp.format;
          r.file_size = r.plan.out_bytes;
          r.bitrate_kbps = r.plan.bitrate_kbps;
          r.sample_rate = r.plan.sample_rate;
          r.depth = 24;
          r.file_type = file_type_of("wav");
          ext = "wav";
          if (fname.empty()) fname = "track" + std::to_string(t->id);
          fname = fs::path(fname).stem().string() + ".wav";
        }
      }
    }
    if (fname.empty()) fname = "track" + std::to_string(t->id) + (ext.empty() ? "" : "." + ext);
    fname = sanitize_fs_name(fname, 255, "track");
    std::string rel;
    const fs::path rel_under = fs::path(t->source_path).lexically_relative(root);
    bool reuse_existing = false;
    if (!opt.copy_audio && !t->source_path.empty() && !rel_under.empty() && *rel_under.begin() != "..") {
      rel = rel_under.generic_string();  // already on the stick
      r.file_name = fs::path(rel).filename().string();
    } else {
      const auto known = t->source_path.empty() ? source_rel.end() : source_rel.find(t->source_path);
      if (known != source_rel.end()) {
        rel = known->second;
        r.file_name = fs::path(rel).filename().string();
      } else {
        auto canon = [](std::map<std::string, std::string>& m, const std::string& k, const std::string& v) {
          return m.emplace(lower(k), v).first->second;
        };
        const std::string adir = canon(artist_dirs, sanitize_fs_name(t->artist, 60, "Unknown Artist"),
                                       sanitize_fs_name(t->artist, 60, "Unknown Artist"));
        const std::string aname = sanitize_fs_name(t->album, 60, "Unknown Album");
        const std::string bdir = canon(album_dirs, adir + "/" + aname, aname);
        const std::string dir = "Contents/" + adir + "/" + bdir + "/";
        const fs::path fp = fname;
        std::string stem = fp.stem().string();
        const std::string fext = fp.extension().string();
        rel = dir + fname;
        for (int n = 2;; ++n) {
          const bool taken = used_paths.count(lower(rel)) != 0;
          bool clash_on_disk = false;
          if (!taken) {
            std::error_code xe;
            const fs::path dest = root / rel;
            if (fs::exists(dest, xe)) {
              // Never touch a pre-existing file: reuse it only when it is the same audio, otherwise pick a new name.
              // Stem files have a stable name: identical content is reused, a stale stem WAV of the same shape (an
              // earlier export, re-separated since) is replaced, anything else gets a new name.
              if (is_stem) {
                if (fs::is_regular_file(dest, xe) && detail::stem_wav_matches(*t->stem, dest.string()))
                  reuse_existing = true;
                else if (!(fs::is_regular_file(dest, xe) &&
                           detail::looks_like_stem_wav(dest.string(), t->stem->sample_rate, t->stem->bits)))
                  clash_on_disk = true;
              } else if (!convert_this && !t->source_path.empty() && fs::is_regular_file(dest, xe) &&
                  fs::file_size(dest, xe) == r.file_size && same_file_content(src, dest))
                reuse_existing = true;
              else if (convert_this && fs::is_regular_file(dest, xe) && fs::file_size(dest, xe) == r.file_size) {
                // An earlier export's converted copy: convert again aside and reuse it only if every byte matches.
                const fs::path again = fs::temp_directory_path(xe) / ("deckhand-convert-" + std::to_string(t->id) + ".wav");
                std::string convert_error;
                reuse_existing = convert_to_pcm24_wav(t->source_path, r.fmt, r.plan, again.string(), convert_error) &&
                                 same_file_content(again, dest);
                fs::remove(again, xe);
                clash_on_disk = !reuse_existing;
              } else
                clash_on_disk = true;
            }
          }
          if (!taken && !clash_on_disk) break;
          const std::string suffix = " (" + std::to_string(n) + ")";
          rel = dir + sanitize_fs_name(stem + suffix + fext, 255, "track");
          if (n > 100000) {
            error = "export: cannot find a free file name for " + t->source_path;
            return false;
          }
        }
        used_paths.insert(lower(rel));
        r.file_name = fs::path(rel).filename().string();
        if (!t->source_path.empty()) source_rel[t->source_path] = rel;
        if (is_stem) {
          if (reuse_existing) {
            if (result) ++result->stems.reused;
          } else {
            CopyPlan cp;
            cp.to = root / rel;
            cp.size = r.file_size;
            cp.stem = t->stem;
            copies.push_back(std::move(cp));
            audio_bytes += r.file_size;
            if (result) result->stems.bytes += r.file_size;
          }
        } else if (!opt.copy_audio) {
          DH_LOG(Warn, "export: %s is not on the stick; DB points at %s", t->source_path.c_str(), rel.c_str());
        } else if (!t->source_path.empty() && !reuse_existing) {
          CopyPlan cp;
          cp.from = src;
          cp.to = root / rel;
          cp.size = r.file_size;
          cp.convert = convert_this;
          cp.fmt = r.fmt;
          cp.plan = r.plan;
          copies.push_back(std::move(cp));
          audio_bytes += r.file_size;
        }
      }
    }
    if (rel.size() + 1 > kMaxDbPath) {
      error = "export: file path too long for the database: " + rel;
      return false;
    }
    r.file_path = "/" + rel;
    r.analyze_path = "/PIONEER/USBANLZ/" + analyze_dir(t->id) + "/ANLZ0000.DAT";
    r.date = date;
    recs.push_back(std::move(r));
  }

  // Playlists already on the stick that this export does not write: carried into the new database with their tracks.
  std::deque<ExportTrack> kept_tracks;
  ReadExport stick;
  std::string stick_error;
  if (opt.keep_existing && fs::exists(root / "PIONEER/rekordbox/export.pdb", ec) &&
      !read_export_index(opt.destination, stick, stick_error)) {
    DH_LOG(Warn, "export: the library on the stick is replaced, %s", stick_error.c_str());
    stick = ReadExport{};
  }
  if (!stick.playlists.empty()) {
    const std::map<int, std::string> mine = list_paths(lists), theirs = list_paths(stick.playlists);
    std::map<std::string, int> folders;  // path -> id in the new library
    std::set<std::string> written;
    int next_list = 0;
    for (const auto& p : lists) {
      next_list = std::max(next_list, p.id);
      if (p.is_folder) folders[mine.at(p.id)] = p.id;
      else written.insert(mine.at(p.id));
    }
    std::map<std::string, int> by_path;  // lower-cased stick path -> track id in the new library
    std::set<int> used_ids;
    int next_id = 0;
    for (const TrackRec& r : recs) {
      by_path.emplace(lower(r.file_path), r.t->id);
      used_ids.insert(r.t->id);
      next_id = std::max(next_id, r.t->id);
    }
    std::map<int, const ReadTrack*> old_tracks;
    for (const ReadTrack& t : stick.tracks) old_tracks[t.track.id] = &t;
    std::map<int, int> new_id;  // stick id -> id in the new library
    const auto carry = [&](int old) -> int {
      if (const auto it = new_id.find(old); it != new_id.end()) return it->second;
      const auto found = old_tracks.find(old);
      if (found == old_tracks.end()) return new_id[old] = 0;
      const ReadTrack& was = *found->second;
      if (const auto it = by_path.find(lower(was.file_path)); it != by_path.end()) return new_id[old] = it->second;
      ExportTrack t = was.track;
      t.source_path.clear();
      if (used_ids.count(t.id) != 0 || t.id <= 0) t.id = ++next_id;
      next_id = std::max(next_id, t.id);
      used_ids.insert(t.id);
      kept_tracks.push_back(std::move(t));
      TrackRec r;
      r.t = &kept_tracks.back();
      r.kept = true;
      r.artist = intern(artists, r.t->artist);
      r.genre = intern(genres, r.t->genre);
      r.key = intern(keys, r.t->key);
      if (!r.t->album.empty())
        r.album = albums.emplace(std::make_pair(r.artist, r.t->album), static_cast<std::uint32_t>(albums.size() + 1)).first->second;
      r.file_path = was.file_path;
      r.file_name = was.file_path.substr(was.file_path.find_last_of('/') + 1);
      r.analyze_path = was.analyze_path;
      r.date = was.date_added;
      r.file_size = was.file_size;
      r.file_type = was.file_type;
      r.depth = static_cast<int>(was.depth);
      by_path.emplace(lower(r.file_path), r.t->id);
      recs.push_back(std::move(r));
      return new_id[old] = recs.back().t->id;
    };
    // The stick's lists in an order where a folder comes before what it holds.
    std::vector<const ExportPlaylist*> order;
    for (const auto& p : stick.playlists) order.push_back(&p);
    std::stable_sort(order.begin(), order.end(), [&](const ExportPlaylist* a, const ExportPlaylist* b) {
      const std::string &x = theirs.at(a->id), &y = theirs.at(b->id);
      return std::count(x.begin(), x.end(), '/') < std::count(y.begin(), y.end(), '/');
    });
    const std::string stem_prefix = opt.stems.enabled() ? opt.stems.folder_name + "/" : std::string();
    const auto folder_for = [&](const auto& self, const std::string& path) -> int {  // id of the folder, made if needed
      if (path.empty()) return 0;
      if (const auto it = folders.find(path); it != folders.end()) return it->second;
      const auto cut = path.find_last_of('/');
      const int parent = self(self, cut == std::string::npos ? std::string() : path.substr(0, cut));
      ExportPlaylist f;
      f.id = ++next_list;
      f.parent_id = parent;
      f.name = cut == std::string::npos ? path : path.substr(cut + 1);
      f.is_folder = true;
      lists.push_back(f);
      return folders[path] = f.id;
    };
    for (const ExportPlaylist* p : order) {
      const std::string& path = theirs.at(p->id);
      if (p->is_folder || written.count(path) != 0) continue;
      if (!stem_prefix.empty() && path.rfind(stem_prefix, 0) == 0) continue;  // the stem mirror is written again
      const auto cut = path.find_last_of('/');
      ExportPlaylist copy;
      copy.parent_id = folder_for(folder_for, cut == std::string::npos ? std::string() : path.substr(0, cut));
      copy.id = ++next_list;
      copy.name = p->name;
      for (const int old : p->track_ids)
        if (const int id = carry(old); id > 0) copy.track_ids.push_back(id);
      lists.push_back(std::move(copy));
    }
    // A new track must not write over the analysis files a kept one still uses.
    std::set<std::string> taken;
    for (const TrackRec& r : recs)
      if (r.kept) taken.insert(lower(r.analyze_path));
    for (TrackRec& r : recs) {
      if (r.kept) continue;
      for (int n = 1; taken.count(lower(r.analyze_path)) != 0 && n < 1000; ++n)
        r.analyze_path = "/PIONEER/USBANLZ/" + analyze_dir(r.t->id + n * 1000003) + "/ANLZ0000.DAT";
      taken.insert(lower(r.analyze_path));
    }
    std::sort(recs.begin(), recs.end(), [](const TrackRec& a, const TrackRec& b) { return a.t->id < b.t->id; });
  }

  // Tables.
  std::vector<Table> tables(kNumTables);
  for (std::uint32_t i = 0; i < kNumTables; ++i) tables[i].type = i;
  for (const auto& r : recs) tables[kTracks].rows.push_back(track_row(r));
  auto by_id = [](const std::map<std::string, std::uint32_t>& m) {
    std::vector<std::pair<std::uint32_t, std::string>> v;
    for (const auto& [k, id] : m) v.emplace_back(id, k);
    std::sort(v.begin(), v.end());
    return v;
  };
  for (const auto& [id, n] : by_id(genres)) tables[kGenres].rows.push_back(id_name_row(id, n));
  for (const auto& [id, n] : by_id(artists)) tables[kArtists].rows.push_back(artist_row(id, n));
  {
    std::vector<std::pair<std::uint32_t, const std::pair<const std::pair<std::uint32_t, std::string>, std::uint32_t>*>> v;
    for (const auto& e : albums) v.emplace_back(e.second, &e);
    std::sort(v.begin(), v.end());
    for (const auto& [id, e] : v) tables[kAlbums].rows.push_back(album_row(id, e->first.first, e->first.second));
  }
  for (const auto& [id, n] : by_id(keys)) tables[kKeys].rows.push_back(key_row(id, n));
  for (std::uint32_t i = 0; i < 8; ++i) tables[kColors].rows.push_back(color_row(i + 1, kColorNames[i]));
  {
    std::map<int, std::uint32_t> sibling;
    for (const auto& p : lists) {
      Row r;
      put_le32(r.data, static_cast<std::uint32_t>(p.parent_id));
      put_le32(r.data, 0);
      put_le32(r.data, sibling[p.parent_id]++);
      put_le32(r.data, static_cast<std::uint32_t>(p.id));
      put_le32(r.data, p.is_folder ? 1 : 0);
      const Bytes s = dsql(p.name);
      r.data.insert(r.data.end(), s.begin(), s.end());
      pad4(r.data);
      tables[kPlaylistTree].rows.push_back(std::move(r));
      if (p.is_folder) continue;
      std::uint32_t idx = 1;
      for (int tid : p.track_ids) {
        Row e;
        put_le32(e.data, idx++);
        put_le32(e.data, static_cast<std::uint32_t>(tid));
        put_le32(e.data, static_cast<std::uint32_t>(p.id));
        tables[kPlaylistEntries].rows.push_back(std::move(e));
      }
    }
  }
  for (std::uint32_t i = 0; i < sizeof(kColumnNames) / sizeof(kColumnNames[0]); ++i) {
    Row r;
    put_le16(r.data, i + 1);
    put_le16(r.data, 0x80 + i);  // guess
    std::string name = kColumnNames[i];
    if (i < 4) name = "\xEF\xBF\xBA" + name + "\xEF\xBF\xBB";  // U+FFFA ... U+FFFB (guess)
    const Bytes s = dsql(name);
    r.data.insert(r.data.end(), s.begin(), s.end());
    pad4(r.data);
    tables[kColumns].rows.push_back(std::move(r));
  }

  // Optional exportExt.pdb (experimental).
  std::vector<Table> ext_tables;
  if (opt.write_ext_db) {
    ext_tables.resize(2);
    ext_tables[0].type = kExtTags;
    ext_tables[1].type = kExtTagTracks;
    std::map<std::string, std::uint32_t> tag_ids;  // name -> id, in first-use order
    std::vector<std::string> tag_names;
    for (const ExportTrack* t : tracks)
      for (const std::string& n : t->tags)
        if (!n.empty() && tag_ids.emplace(n, 1000000u + static_cast<std::uint32_t>(tag_names.size())).second)
          tag_names.push_back(n);
    if (!tag_names.empty()) {
      std::uint32_t index = 0;
      ext_tables[0].rows.push_back(tag_row(index++, 0, 0, 1, true, opt.tag_category.empty() ? "Tags" : opt.tag_category));
      std::sort(tag_names.begin(), tag_names.end());
      for (std::uint32_t k = 0; k < tag_names.size(); ++k)
        ext_tables[0].rows.push_back(tag_row(index++, 1, k, tag_ids[tag_names[k]], false, tag_names[k]));
      for (const ExportTrack* t : tracks) {
        std::set<std::uint32_t> done;
        for (const std::string& n : t->tags)
          if (!n.empty() && done.insert(tag_ids[n]).second)
            ext_tables[1].rows.push_back(tag_track_row(static_cast<std::uint32_t>(t->id), tag_ids[n]));
      }
    }
  }

  // Free space: audio plus an upper estimate of the database and analysis files.
  {
    std::uint64_t need = audio_bytes + 4u * kPage * kNumTables;
    if (!onelibrary_key.empty()) need += (1u << 20) + 2048ull * recs.size();
    for (const Table& t : tables) {
      std::uint64_t b = 0;
      for (const Row& r : t.rows) b += r.data.size() + 4;
      need += b + b / 8 + kPage;
    }
    for (const auto& r : recs) {
      if (r.kept) continue;
      const std::uint64_t n = std::max<std::uint64_t>(r.t->waveform.size(), static_cast<std::uint64_t>(std::max<std::int64_t>(0, r.t->duration_ms)) * 150 / 1000);
      need += 6 * n + 24000 + 40ull * r.t->cues.size() + 8ull * r.t->beats.size() + 400;
    }
    const std::uintmax_t avail =
        opt.available_bytes_override >= 0 ? static_cast<std::uintmax_t>(opt.available_bytes_override) : available_space(root);
    if (result) {
      result->required_bytes = need;
      result->available_bytes = avail;
    }
    if (need > avail) {
      error = "export: not enough free space on the destination (need about " + std::to_string(need / (1024 * 1024) + 1) +
              " MiB, " + std::to_string(avail / (1024 * 1024)) + " MiB free)";
      return false;
    }
  }

  // Stage everything.
  if (!txn.mkdirs(root, error)) return false;
  for (const auto& c : copies) {
    if (c.stem) {
      fs::path tmp;
      if (!txn.stage_file(c.to, tmp, error)) return false;
      std::string cerr;
      if (!detail::render_stem_wav(*c.stem, tmp.string(), cerr)) {
        error = "export: " + cerr;
        return false;
      }
      continue;
    }
    if (!c.convert) {
      if (!txn.copy(c.from, c.to, error)) return false;
      continue;
    }
    fs::path tmp;
    if (!txn.stage_file(c.to, tmp, error)) return false;
    std::string cerr;
    if (!convert_to_pcm24_wav(c.from.string(), c.fmt, c.plan, tmp.string(), cerr)) {
      error = "export: " + cerr;
      return false;
    }
  }
  if (result) {
    result->report = pre;
    for (const auto& r : recs)
      if (const std::size_t extra = hot_cues_beyond_format(*r.t)) {
        result->cues_not_exported += extra;
        ++result->tracks_with_cues_not_exported;
      }
    std::set<int> converted_ids;
    for (const auto& r : recs)
      if (r.converted) converted_ids.insert(r.t->id);
    for (auto& t : result->report.tracks) {
      if (converted_ids.count(t.track_id)) t.converted = true;
      if (t.converted) ++result->converted;
    }
  }
  for (const auto& r : recs) {
    if (r.kept) continue;
    const AnlzFiles a = build_anlz(*r.t, r.file_path, r.file_size, opt);
    fs::path base = root / r.analyze_path.substr(1);
    base.replace_extension();
    if (!txn.write(base.string() + ".DAT", a.dat, error) || !txn.write(base.string() + ".EXT", a.ext, error)) return false;
    if (!a.ex2.empty() && !txn.write(base.string() + ".2EX", a.ex2, error)) return false;
    if (!verify_anlz(base.string() + ".DAT", a.dat, 0, opt, error) || !verify_anlz(base.string() + ".EXT", a.ext, 1, opt, error))
      return false;
    if (!a.ex2.empty() && !verify_anlz(base.string() + ".2EX", a.ex2, 2, opt, error)) return false;
  }
  std::uint32_t total = 0;
  {
    const fs::path pdb = root / "PIONEER/rekordbox/export.pdb";
    if (!txn.mkdirs(pdb.parent_path(), error)) return false;
    if (!stream_pdb(txn.stage(pdb), tables, total, error)) return false;
    if (!verify_pdb(pdb, recs, lists, opt, error)) return false;
    if (opt.write_ext_db) {
      std::uint32_t ext_total = 0;
      if (!stream_pdb(txn.stage(root / "PIONEER/rekordbox/exportExt.pdb"), ext_tables, ext_total, error)) return false;
    }
  }
  if (!onelibrary_key.empty()) {
    std::vector<detail::OneLibraryTrack> one;
    one.reserve(recs.size());
    for (const TrackRec& r : recs)
      one.push_back({r.t, r.file_path, r.file_name, r.analyze_path, r.date, r.file_size, r.file_type,
                     r.bitrate_kbps ? r.bitrate_kbps : r.t->bitrate, r.sample_rate ? r.sample_rate : r.t->sample_rate, r.depth});
    const std::u8string staged = txn.stage(root / "PIONEER/rekordbox/exportLibrary.db").u8string();
    if (!detail::write_onelibrary(std::string(staged.begin(), staged.end()), onelibrary_key, one, lists, date, error)) return false;
  }
  if (!txn.commit(opt.fail_after_commits, error)) return false;
  if (!txn.flush_to_drive(error)) return false;
  if (!onelibrary_key.empty())  // journals left beside the database this one replaced do not belong to it
    for (const char* side : {"-wal", "-shm", "-journal"}) fs::remove(root / (std::string("PIONEER/rekordbox/exportLibrary.db") + side), ec);
  DH_LOG(Info, "export: wrote %zu tracks, %zu playlists, %u pages to %s", recs.size(), lists.size(), total,
         opt.destination.c_str());
  return true;
}

}  // namespace

static bool export_usb_impl(const std::vector<ExportTrack>& tracks, const std::vector<ExportPlaylist>& playlists,
                            const ExportOptions& options, std::string& error, ExportResult* result) {
  error.clear();
  Txn txn;
  std::error_code start_ec;
  const bool had_destination = !options.destination.empty() && fs::is_directory(fs::path(options.destination), start_ec);
  try {
    std::vector<ExportTrack> all;
    std::vector<ExportPlaylist> lists;
    const std::vector<ExportTrack>* tp = &tracks;
    const std::vector<ExportPlaylist>* lp = &playlists;
    if (options.stems.enabled()) {
      StemExpansion ex;
      if (!expand_stems(tracks, playlists, options, ex, error)) return false;
      if (result) result->stems = ex.report;
      if (!ex.tracks.empty()) {
        all.reserve(tracks.size() + ex.tracks.size());
        all.insert(all.end(), tracks.begin(), tracks.end());
        for (auto& t : ex.tracks) all.push_back(std::move(t));
        lists = std::move(ex.playlists);
        tp = &all;
        lp = &lists;
      }
    }
    if (export_impl(*tp, *lp, options, txn, error, result)) return true;
  } catch (const std::exception& e) {
    error = std::string("export: ") + e.what();
  } catch (...) {
    error = "export: unknown failure";
  }
  // A stick pulled mid-export shows up as whatever write failed next: say what happened instead. Asked before the
  // rollback; a destination this run had to create again was gone too.
  std::error_code end_ec;
  if (had_destination && (!fs::is_directory(fs::path(options.destination), end_ec) || txn.created(fs::path(options.destination))))
    error = "export: the destination " + options.destination + " is gone (was the USB stick removed?) - " + error;
  try {
    txn.rollback();
  } catch (...) {
  }
  return false;
}

bool export_usb(const std::vector<ExportTrack>& tracks, const std::vector<ExportPlaylist>& playlists,
                const ExportOptions& options, std::string& error) {
  return export_usb_impl(tracks, playlists, options, error, nullptr);
}

bool export_usb(const std::vector<ExportTrack>& tracks, const std::vector<ExportPlaylist>& playlists,
                const ExportOptions& options, std::string& error, ExportResult& result) {
  result = ExportResult{};
  return export_usb_impl(tracks, playlists, options, error, &result);
}

}  // namespace deckhand::usbexport
