// Hostile sticks for the USB export readers (read_export, validate_export, compare_exports): inputs too large to
// commit as fuzz corpus files (tests/fuzz/corpus holds the small ones), built here. Each case once made a reader
// hang, run in quadratic time or allocate thousands of times the file size; now each must finish quickly with a
// bounded result. See docs/EXPORT.md, "Fuzzing".
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/export/export_check.hpp"
#include "../src/export/readback.hpp"

using namespace deckhand::usbexport;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

namespace {

void set16(Bytes& b, std::size_t at, std::uint32_t v) {
  b[at] = static_cast<std::uint8_t>(v);
  b[at + 1] = static_cast<std::uint8_t>(v >> 8);
}
void set32(Bytes& b, std::size_t at, std::uint32_t v) {
  set16(b, at, v);
  set16(b, at + 2, v >> 16);
}
void be32(Bytes& b, std::uint32_t v) {
  for (int k = 3; k >= 0; --k) b.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}

// DeviceSQL long ASCII string.
Bytes dstr(const std::string& s) {
  Bytes b = {0x40, 0, 0, 0};
  set16(b, 1, static_cast<std::uint32_t>(s.size() + 4));
  b.insert(b.end(), s.begin(), s.end());
  return b;
}

struct Table {
  std::uint32_t type, first, last;
};

// A database of `pages` pages of `ps` bytes: page 0 is the header listing `tables`, the other pages are blank.
Bytes pdb(std::size_t ps, std::size_t pages, const std::vector<Table>& tables) {
  Bytes d(ps * pages, 0);
  set32(d, 4, static_cast<std::uint32_t>(ps));
  set32(d, 8, static_cast<std::uint32_t>(tables.size()));
  set32(d, 12, static_cast<std::uint32_t>(pages));
  set32(d, 20, static_cast<std::uint32_t>(pages + 1));
  for (std::size_t i = 0; i < tables.size(); ++i) {
    set32(d, 0x1C + 16 * i, tables[i].type);
    set32(d, 0x1C + 16 * i + 4, static_cast<std::uint32_t>(pages));  // empty candidate: none
    set32(d, 0x1C + 16 * i + 8, tables[i].first);
    set32(d, 0x1C + 16 * i + 12, tables[i].last);
  }
  return d;
}

// Data page `pg` of type `type` linking to `next`, heap = `heap`, `slots` row offsets (all present) taken from
// `offsets` in turn.
void data_page(Bytes& d, std::size_t ps, std::uint32_t pg, std::uint32_t type, std::uint32_t next, const Bytes& heap,
               std::size_t slots, const std::vector<std::uint32_t>& offsets) {
  const std::size_t b = pg * ps;
  set32(d, b + 4, pg);
  set32(d, b + 8, type);
  set32(d, b + 12, next);
  set32(d, b + 16, pg);
  const std::uint32_t packed = static_cast<std::uint32_t>(slots & 0x1FFF) | static_cast<std::uint32_t>((slots & 0x7FF) << 13);
  d[b + 0x18] = static_cast<std::uint8_t>(packed);
  d[b + 0x19] = static_cast<std::uint8_t>(packed >> 8);
  d[b + 0x1A] = static_cast<std::uint8_t>(packed >> 16);
  d[b + 0x1B] = 0x24;
  std::copy(heap.begin(), heap.end(), d.begin() + static_cast<std::ptrdiff_t>(b + 0x28));
  set16(d, b + 0x1E, static_cast<std::uint32_t>(heap.size()));
  for (std::size_t k = 0; k < slots; ++k) {
    const std::size_t g = k / 16, i = k % 16, base = b + ps - 36 * g;
    set16(d, base - 6 - 2 * i, offsets[k % offsets.size()]);
    set16(d, base - 4, 0xFFFF);
    set16(d, base - 2, 0xFFFF);
  }
}

// Track row (fixed part 0x88) with the given strings (index -> text), strings appended after the fixed part.
Bytes track_row(std::uint32_t id, const std::vector<std::pair<int, std::string>>& strings) {
  Bytes r(0x88, 0);
  set16(r, 0, 0x24);
  set32(r, 0x48, id);
  for (const auto& [idx, text] : strings) {
    set16(r, 0x5E + 2 * idx, static_cast<std::uint32_t>(r.size()));
    const Bytes s = dstr(text);
    r.insert(r.end(), s.begin(), s.end());
  }
  return r;
}

void write(const fs::path& p, const Bytes& b) {
  fs::create_directories(p.parent_path());
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
  CHECK(f.good());
}

double seconds_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

struct Run {
  bool read_ok = false, compare_ok = false;
  std::string read_error, compare_error;
  ValidationReport validation;
  double secs = 0;
};

Run run_all(const fs::path& stick) {
  Run r;
  const auto t0 = std::chrono::steady_clock::now();
  ReadExport rx;
  r.read_ok = read_export(stick.string(), rx, r.read_error);
  validate_export(stick.string(), r.validation);
  CompareReport cr;
  r.compare_ok = compare_exports(stick.string(), stick.string(), cr, r.compare_error);
  r.secs = seconds_since(t0);
  std::printf("  %s: %.2f s; read %s; validate %zu issues; compare %s\n", stick.filename().string().c_str(), r.secs,
              r.read_ok ? "ok" : r.read_error.c_str(), r.validation.issues.size(), r.compare_ok ? "ok" : r.compare_error.c_str());
  return r;
}

}  // namespace

int main() {
  const fs::path tmp = fs::temp_directory_path() / ("deckhand_export_hostile_" + std::to_string(std::random_device{}()));
  fs::create_directories(tmp);
  const double kLimit = 60;  // seconds per stick on a slow CI runner; each case took minutes or ran out of memory before

  // 1. Every track row of 64 tables points at one row with four 15 KB strings: 143 000 tracks, ~8.6 GB of text
  //    from a 128 KB file. Now the rows' text is charged against keep_budget() and the readers stop with an error.
  {
    const std::size_t ps = 65536;
    const std::string big(15000, 'x');
    std::vector<Table> tables(64, Table{0, 1, 1});
    Bytes d = pdb(ps, 2, tables);
    data_page(d, ps, 1, 0, 2, track_row(1, {{14, "/" + big}, {16, big}, {17, big}, {20, "/" + big}}), 2240, {0});
    const fs::path stick = tmp / "shared_strings";
    write(stick / "PIONEER/rekordbox/export.pdb", d);
    const Run r = run_all(stick);
    CHECK(!r.read_ok && r.read_error.find("size limit") != std::string::npos);
    CHECK(r.validation.has("pdb.row_budget"));
    CHECK(!r.compare_ok && r.compare_error.find("far more data") != std::string::npos);
    CHECK(r.secs < kLimit);
  }

  // 2. 32 playlist tables and 32 entry tables sharing one page each: 43 000 playlists with one id and 43 000
  //    entries for it. Matching entries to playlists was quadratic (1.8e9 steps); the per-id index plus the budget
  //    bound it.
  {
    const std::size_t ps = 4096;
    std::vector<Table> tables;
    for (int i = 0; i < 32; ++i) tables.push_back({7, 1, 1});
    for (int i = 0; i < 32; ++i) tables.push_back({8, 2, 2});
    Bytes d = pdb(ps, 3, tables);
    Bytes pl(0x18, 0);
    set32(pl, 0x0C, 5);
    pl[0x14] = 0x03;  // "" short ASCII
    data_page(d, ps, 1, 7, 2, pl, 1344, {0});
    Bytes en(12, 0);
    set32(en, 4, 1);
    set32(en, 8, 5);
    data_page(d, ps, 2, 8, 3, en, 1344, {0});
    ReadExport rx;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    detail::parse_export_pdb(d, rx, err);
    std::printf("  playlist entries: %.2f s (%s)\n", seconds_since(t0), err.empty() ? "ok" : err.c_str());
    CHECK(seconds_since(t0) < kLimit);
  }

  // 3. 8 000 pages of 512 bytes with 192 entry rows each (1.5 million rows): the validator compared every row of a
  //    table with every page of it (1.2e10 steps). Rows are now indexed by page.
  {
    const std::size_t ps = 512, pages = 8001;
    Bytes d = pdb(ps, pages, {{8, 1, static_cast<std::uint32_t>(pages - 1)}});
    Bytes en(12, 0);
    for (std::uint32_t pg = 1; pg < pages; ++pg) data_page(d, ps, pg, 8, pg + 1 < pages ? pg + 1 : 0, en, 192, {0});
    const fs::path stick = tmp / "many_pages";
    write(stick / "PIONEER/rekordbox/export.pdb", d);
    ValidationReport rep;
    const auto t0 = std::chrono::steady_clock::now();
    validate_export(stick.string(), rep);
    std::printf("  many pages: %.2f s, %zu issues (+%zu not listed)\n", seconds_since(t0), rep.issues.size(),
                rep.dropped_errors + rep.dropped_warnings);
    CHECK(seconds_since(t0) < kLimit);
    CHECK(rep.issues.size() <= ValidationReport::kMaxIssues);
  }

  // 4. Analysis files made of 43 000 empty PCOB / PCO2 tags: the validator and the comparison looked up the n-th tag
  //    of a kind by scanning from the start each time (quadratic). Two tracks share them (spelt differently), which read_export refuses
  //    and the validator checks once.
  {
    const std::size_t ps = 4096;
    Bytes d = pdb(ps, 2, {{0, 1, 1}});
    Bytes heap = track_row(1, {{14, "/PIONEER/USBANLZ/P000/00000001/ANLZ0000.DAT"}, {20, "/Contents/a.mp3"}});
    const std::uint32_t second = static_cast<std::uint32_t>(heap.size());
    const Bytes r2 = track_row(2, {{14, "//pioneer/./USBANLZ/P000/00000001/ANLZ0000.DAT"}, {20, "/Contents/b.mp3"}});
    heap.insert(heap.end(), r2.begin(), r2.end());
    data_page(d, ps, 1, 0, 2, heap, 2, {0, second});
    const fs::path stick = tmp / "many_tags";
    write(stick / "PIONEER/rekordbox/export.pdb", d);
    for (const char* kind : {"DAT", "EXT"}) {
      Bytes a = {'P', 'M', 'A', 'I'};
      be32(a, 0x1C);
      be32(a, 0);
      a.resize(0x1C, 0);
      while (a.size() < (1u << 20)) {
        a.insert(a.end(), {'P', 'C', 'O', kind[0] == 'D' ? std::uint8_t('B') : std::uint8_t('2')});
        be32(a, 0x18);
        be32(a, 0x18);
        a.resize(a.size() + 12, 0);  // no cue entries
      }
      for (int k = 0; k < 4; ++k) a[8 + k] = static_cast<std::uint8_t>(a.size() >> (8 * (3 - k)));
      write(stick / (std::string("PIONEER/USBANLZ/P000/00000001/ANLZ0000.") + kind), a);
    }
    const Run r = run_all(stick);
    CHECK(!r.read_ok && r.read_error.find("share the analysis file") != std::string::npos);
    CHECK(r.validation.has("anlz.dup_path"));
    CHECK(r.compare_ok);
    CHECK(r.secs < kLimit);
  }

  // 5. Playlist rows that are their own parent, 67 000 of them over 50 pages: compare_exports built each row's
  //    path from its parent's, so the paths grew by a step per row (about 6.7 GB). Parent paths are capped and the
  //    rows charged against the budget.
  {
    const std::size_t ps = 4096, pages = 51;
    Bytes d = pdb(ps, pages, {{7, 1, static_cast<std::uint32_t>(pages - 1)}});
    Bytes pl(0x18, 0);
    set32(pl, 0, 5);
    set32(pl, 0x0C, 5);
    pl[0x14] = 0x05;  // "ab" short ASCII
    pl[0x15] = 'a';
    pl[0x16] = 'b';
    for (std::uint32_t pg = 1; pg < pages; ++pg) data_page(d, ps, pg, 7, pg + 1 < pages ? pg + 1 : 0, pl, 1344, {0});
    const fs::path stick = tmp / "self_parent";
    write(stick / "PIONEER/rekordbox/export.pdb", d);
    const Run r = run_all(stick);
    CHECK(r.secs < kLimit);
  }

  // 6. A 60 KB track path made of "/a" pairs (one 64 KB page): the validator's case-collision walk copied the path
  //    once per parent folder (quadratic). Paths over 500 bytes, already an error, are not walked.
  {
    const std::size_t ps = 65536;
    std::string path;
    while (path.size() < 60000) path += "/a";
    Bytes d = pdb(ps, 2, {{0, 1, 1}});
    data_page(d, ps, 1, 0, 2, track_row(1, {{14, "/PIONEER/USBANLZ/x.DAT"}, {20, path}}), 1, {0});
    const fs::path stick = tmp / "long_path";
    write(stick / "PIONEER/rekordbox/export.pdb", d);
    ValidationReport rep;
    const auto t0 = std::chrono::steady_clock::now();
    validate_export(stick.string(), rep);
    std::printf("  long path: %.2f s\n", seconds_since(t0));
    CHECK(rep.has("fat.path"));
    CHECK(seconds_since(t0) < kLimit);
  }

  // 7. ANLZ tag whose header length exceeds its tag length (read as a huge PVBR entry count before).
  {
    Bytes a = {'P', 'M', 'A', 'I'};
    be32(a, 0x1C);
    be32(a, 0x1C + 16);
    a.resize(0x1C, 0);
    a.insert(a.end(), {'P', 'V', 'B', 'R'});
    be32(a, 0x100);  // len_header > len_tag
    be32(a, 16);
    be32(a, 0);
    ReadTrack rt;
    std::string err;
    CHECK(!detail::parse_anlz(a, rt, 0, err) && rt.pvbr_entries == 0);
  }

  std::error_code ec;
  fs::remove_all(tmp, ec);
  std::printf("hostile export inputs: ok\n");
  return 0;
}
