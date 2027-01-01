#include "deckhand/sync/sync.hpp"

#include <utility>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "analysis_codec.hpp"
#include "audio_store.hpp"
#include "crypto.hpp"
#include "deckhand/log/log.hpp"
#include "format.hpp"
#include "frac.hpp"
#include "state.hpp"

namespace fs = std::filesystem;

namespace deckhand::sync {
namespace {

using namespace detail;

struct Crash {
  std::string stage;
};

constexpr std::int64_t kSystemRoot = 1;

struct FieldDef {
  const char* name;
  Val::Type type;
};
// Track columns that sync, in SELECT order. Everything else about a track row is device-specific.
const FieldDef kTrackFields[] = {
    {"title", Val::Text},      {"artist", Val::Text},     {"album", Val::Text},      {"genre", Val::Text},
    {"label", Val::Text},      {"comment", Val::Text},    {"key", Val::Text},        {"format", Val::Text},
    {"year", Val::Int},        {"rating", Val::Int},      {"color", Val::Int},       {"duration_ms", Val::Int},
    {"bitrate", Val::Int},     {"sample_rate", Val::Int}, {"date_added", Val::Int},  {"bpm", Val::Real},
    {"gain_db", Val::Real},
    {"grid_locked", Val::Int},
};
constexpr int kNumTrackFields = static_cast<int>(sizeof kTrackFields / sizeof kTrackFields[0]);

// A Windows path ("C:\x", "C:/x", "\\server\share") stored under the system root '/' stands for itself.
bool is_windows_absolute(const std::string& p) {
  return (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) ||
         (p.size() >= 3 && p[0] == '\\' && p[1] == '\\');
}

std::string join_path(const std::string& root, const std::string& rel) {
  if (root == "/" && is_windows_absolute(rel)) return rel;
  if (root.empty() || root.back() == '/') return root + rel;
  return root + "/" + rel;
}
std::string rel_of(const std::string& abs) { return abs.size() > 1 && abs[0] == '/' ? abs.substr(1) : abs; }
std::string base_name(const std::string& path) {
  const auto s = path.find_last_of("/\\");
  return s == std::string::npos ? path : path.substr(s + 1);
}
std::string hex_of(std::uint64_t v) {
  char b[24];
  std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
  return b;
}

Val read_val(const Stmt& s, int col, Val::Type t) {
  if (s.is_null(col)) return Val::null();
  switch (t) {
    case Val::Int: return Val::integer(s.i64(col));
    case Val::Real: return Val::real(s.f64(col));
    default: return Val::text(s.text(col));
  }
}
void bind_val(Stmt& s, int col, const Val& v) {  // binds four consecutive parameters: type, int, real, text
  s.bind(col, static_cast<std::int64_t>(v.t));
  v.t == Val::Int ? s.bind(col + 1, v.i) : s.bind_null(col + 1);
  v.t == Val::Real ? s.bind(col + 2, v.d) : s.bind_null(col + 2);
  v.t == Val::Text ? s.bind(col + 3, std::string_view(v.s)) : s.bind_null(col + 3);
}
void bind_opt(Stmt& s, int col, const Val& v) {  // a column value: NULL, integer, real or text
  switch (v.t) {
    case Val::Null: s.bind_null(col); break;
    case Val::Int: s.bind(col, v.i); break;
    case Val::Real: s.bind(col, v.d); break;
    case Val::Text: s.bind(col, std::string_view(v.s)); break;
  }
}

std::string encode_grid(const std::vector<BeatSection>& g) {
  std::string out;
  char b[96];
  for (const auto& s : g) {
    std::snprintf(b, sizeof b, "%.17g,%.17g,%d;", s.first_beat_ms, s.bpm, s.bar_beat);
    out += b;
  }
  return out;
}
std::vector<BeatSection> decode_grid(const std::string& text) {
  std::vector<BeatSection> out;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const auto end = text.find(';', pos);
    if (end == std::string::npos) break;
    const std::string item = text.substr(pos, end - pos);
    pos = end + 1;
    char* p = nullptr;
    BeatSection s;
    s.first_beat_ms = std::strtod(item.c_str(), &p);
    if (*p != ',') continue;
    s.bpm = std::strtod(p + 1, &p);
    if (*p != ',') continue;
    s.bar_beat = static_cast<int>(std::strtol(p + 1, nullptr, 10));
    out.push_back(s);
  }
  return out;
}

bool setting_allowed(const std::string& key, const std::vector<std::string>& allow) {
  std::string lower = key;
  std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
  for (const char* deny : {"token", "password", "secret", "api", "audio", "midi", "device", "path", "sync."})
    if (lower.find(deny) != std::string::npos) return false;
  for (const auto& p : allow)
    if (key.compare(0, p.size(), p) == 0) return true;
  return false;
}

bool parse_name(const std::string& name, std::uint64_t& seq, bool& snapshot) {
  const auto dot = name.find('.');
  if (dot == std::string::npos || dot == 0 || dot > 18) return false;
  const std::string ext = name.substr(dot);
  if (ext != ".dhlog" && ext != ".dhsnap") return false;
  for (std::size_t i = 0; i < dot; ++i)
    if (name[i] < '0' || name[i] > '9') return false;
  seq = std::strtoull(name.substr(0, dot).c_str(), nullptr, 10);
  snapshot = ext == ".dhsnap";
  return true;
}
std::string from_hex(const std::string& h) {
  const auto nib = [](char c) { return c >= 'a' ? c - 'a' + 10 : c - '0'; };
  std::string out;
  for (std::size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<char>(nib(h[i]) << 4 | nib(h[i + 1])));
  return out;
}
std::string to_hex(const std::string& bytes) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (const unsigned char c : bytes) {
    out.push_back(digits[c >> 4]);
    out.push_back(digits[c & 15]);
  }
  return out;
}

std::string file_name_for(std::uint64_t seq, bool snapshot) {
  char b[32];
  std::snprintf(b, sizeof b, "%08llu", static_cast<unsigned long long>(seq));
  return std::string(b) + (snapshot ? ".dhsnap" : ".dhlog");
}

// ---- order helpers ----------------------------------------------------------------------------------------

// Longest common subsequence (as index pairs) of two string sequences; trims common ends first.
std::vector<std::pair<int, int>> lcs_pairs(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<std::pair<int, int>> out;
  const int n = static_cast<int>(a.size()), m = static_cast<int>(b.size());
  int lo = 0;
  while (lo < n && lo < m && a[static_cast<std::size_t>(lo)] == b[static_cast<std::size_t>(lo)]) {
    out.emplace_back(lo, lo);
    ++lo;
  }
  int ha = n, hb = m;
  while (ha > lo && hb > lo && a[static_cast<std::size_t>(ha - 1)] == b[static_cast<std::size_t>(hb - 1)]) {
    --ha;
    --hb;
  }
  const std::size_t rows = static_cast<std::size_t>(ha - lo), cols = static_cast<std::size_t>(hb - lo);
  if (rows && cols && rows * cols <= 4u * 1024 * 1024) {
    std::vector<std::uint32_t> t((rows + 1) * (cols + 1), 0);
    const auto at = [&](std::size_t i, std::size_t j) -> std::uint32_t& { return t[i * (cols + 1) + j]; };
    for (std::size_t i = rows; i-- > 0;)
      for (std::size_t j = cols; j-- > 0;)
        at(i, j) = a[lo + i] == b[lo + j] ? at(i + 1, j + 1) + 1 : std::max(at(i + 1, j), at(i, j + 1));
    std::size_t i = 0, j = 0;
    while (i < rows && j < cols) {
      if (a[lo + i] == b[lo + j]) {
        out.emplace_back(lo + static_cast<int>(i), lo + static_cast<int>(j));
        ++i;
        ++j;
      } else if (at(i + 1, j) >= at(i, j + 1)) {
        ++i;
      } else {
        ++j;
      }
    }
  }
  for (int k = 0; k < n - ha; ++k) out.emplace_back(ha + k, hb + k);
  return out;
}

// Indexes (into ranks) of a longest strictly increasing subsequence, ignoring entries < 0.
std::vector<bool> lis_keep(const std::vector<int>& ranks) {
  std::vector<int> tails, tail_idx, prev(ranks.size(), -1);
  for (std::size_t i = 0; i < ranks.size(); ++i) {
    if (ranks[i] < 0) continue;
    const auto it = std::lower_bound(tails.begin(), tails.end(), ranks[i]);
    const auto pos = static_cast<std::size_t>(it - tails.begin());
    if (it == tails.end()) {
      tails.push_back(ranks[i]);
      tail_idx.push_back(static_cast<int>(i));
    } else {
      *it = ranks[i];
      tail_idx[pos] = static_cast<int>(i);
    }
    prev[i] = pos ? tail_idx[pos - 1] : -1;
  }
  std::vector<bool> keep(ranks.size(), false);
  for (int i = tail_idx.empty() ? -1 : tail_idx.back(); i >= 0; i = prev[static_cast<std::size_t>(i)])
    keep[static_cast<std::size_t>(i)] = true;
  return keep;
}

// Given the desired order, which items may keep their key (anchors), their current keys and ids, returns a new key
// for every item that must change ("" = unchanged). Items are ordered by (key, id), so equal keys are fine for
// anchors; one is only re-keyed when something has to be inserted between two equal keys.
std::vector<std::string> plan_keys(const std::vector<bool>& anchor, const std::vector<std::string>& keys,
                                   const std::vector<std::string>& ids) {
  const std::size_t n = anchor.size();
  std::vector<bool> keep(n, false);
  std::string last_key, last_id;
  for (std::size_t i = 0; i < n; ++i)
    if (anchor[i] && !keys[i].empty() && std::tie(keys[i], ids[i]) > std::tie(last_key, last_id)) {
      keep[i] = true;
      last_key = keys[i];
      last_id = ids[i];
    }
  std::vector<std::string> out(n);
  std::string prev;
  for (std::size_t i = 0; i < n;) {
    if (keep[i]) {
      prev = keys[i];
      ++i;
      continue;
    }
    std::size_t j = i;
    while (j < n && !keep[j]) ++j;
    while (j < n && prev == keys[j]) {  // no room between equal keys: re-key the right-hand one too
      keep[j] = false;
      ++j;
      while (j < n && !keep[j]) ++j;
    }
    const std::string next = j < n ? keys[j] : std::string();
    std::vector<std::string> fresh;
    keys_between(prev, next, j - i, fresh);
    for (std::size_t k = i; k < j; ++k) out[k] = fresh[k - i];
    if (!fresh.empty()) prev = fresh.back();
    i = j;
  }
  return out;
}

// ---- effective playlist tree --------------------------------------------------------------------------------

struct Tree {
  std::unordered_map<std::string, std::string> parent;  // effective parent ("" = top level); cycles broken
  std::unordered_set<std::string> dead;                  // deleted, or inside a deleted folder
  std::unordered_map<std::string, std::vector<std::string>> kids;  // alive children in order
  std::vector<std::string> order;                        // alive nodes, parents before children
};

Tree build_tree(const State& st) {
  const auto& nodes = st.ent[State::idx('P')];
  Tree t;
  for (const auto& [eid, e] : nodes) {
    (void)e;
    std::string p = st.text('P', eid, "parent");
    if (p == eid || !nodes.count(p)) p.clear();
    t.parent[eid] = p;
  }
  // Break cycles deterministically: the edge with the oldest stamp loses and its node goes to the top level.
  std::unordered_map<std::string, int> color;
  for (const auto& [eid, e] : nodes) {
    (void)e;
    for (;;) {
      std::vector<std::string> path;
      std::string cur = eid;
      bool cycle = false;
      while (!cur.empty() && color[cur] != 2) {
        if (color[cur] == 1) {
          const auto from = std::find(path.begin(), path.end(), cur);
          std::string victim = *from;
          for (auto it = from; it != path.end(); ++it) {
            const Reg* a = st.find('P', *it, "parent");
            const Reg* b = st.find('P', victim, "parent");
            if (a && b && a->st < b->st) victim = *it;
          }
          t.parent[victim].clear();
          for (const auto& p : path) color[p] = 0;
          cycle = true;
          break;
        }
        color[cur] = 1;
        path.push_back(cur);
        cur = t.parent[cur];
      }
      if (!cycle) {
        for (const auto& p : path) color[p] = 2;
        break;
      }
    }
  }
  std::unordered_map<std::string, int> memo;  // 1 dead, 2 alive
  const std::function<bool(const std::string&)> is_dead = [&](const std::string& n) -> bool {
    if (n.empty()) return false;
    int& m = memo[n];
    if (m) return m == 1;
    const bool d = !st.alive('P', n) || is_dead(t.parent[n]);
    memo[n] = d ? 1 : 2;
    return d;
  };
  for (const auto& [eid, e] : nodes) {
    (void)e;
    if (is_dead(eid)) {
      t.dead.insert(eid);
    } else {
      t.kids[t.parent[eid]].push_back(eid);
    }
  }
  for (auto& [p, list] : t.kids) {
    (void)p;
    std::sort(list.begin(), list.end(), [&](const std::string& x, const std::string& y) {
      const std::string px = st.text('P', x, "pos"), py = st.text('P', y, "pos");
      return px != py ? px < py : x < y;
    });
  }
  std::vector<std::string> queue{""};
  for (std::size_t i = 0; i < queue.size(); ++i) {
    const auto it = t.kids.find(queue[i]);
    if (it == t.kids.end()) continue;
    for (const auto& k : it->second) {
      t.order.push_back(k);
      queue.push_back(k);
    }
  }
  return t;
}

}  // namespace

std::vector<std::string> DefaultSettingsAllow() {
  return {"ui.language", "ui.skin", "browser.", "analysis.", "cue.", "mix.", "stream.template", "obs.text_template"};
}

std::string SyncEngine::fingerprint_file(const std::string& path) {
  std::error_code ec;
  const auto size = fs::file_size(fs::path(path), ec);
  if (ec) return {};
  std::ifstream in(fs::path(path), std::ios::binary);
  if (!in) return {};
  constexpr std::uintmax_t kWin = 64 * 1024;
  Hash128 h;
  std::vector<char> buf(kWin);
  const auto window = [&](std::uintmax_t at, std::uintmax_t len) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(buf.data(), static_cast<std::streamsize>(len));
    h.add(buf.data(), static_cast<std::size_t>(in.gcount()));
  };
  if (size <= 4 * kWin) {
    for (std::uintmax_t at = 0; at < size; at += kWin) window(at, std::min(kWin, size - at));
  } else {
    for (const std::uintmax_t at : {size / 4, size / 2, size / 4 * 3}) window(at, kWin);
  }
  return "f1-" + hex_of(size) + "-" + h.hex();
}

namespace {
// Where the audio itself lies in a file, leaving out the tag blocks that taggers rewrite: ID3 and APE tags, FLAC
// metadata blocks, and everything but the sample chunk of WAV / AIFF / MP4. A format not listed (Ogg rewrites its
// audio pages when retagged) counts as audio throughout.
std::pair<std::uint64_t, std::uint64_t> audio_range(std::ifstream& in, std::uint64_t size) {
  const auto read = [&](std::uint64_t at, unsigned char* out, std::size_t n) {
    if (at > size || size - at < n) return false;
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
    return static_cast<std::size_t>(in.gcount()) == n;
  };
  const auto is = [](const unsigned char* p, const char* tag) { return std::memcmp(p, tag, std::strlen(tag)) == 0; };
  const auto be = [](const unsigned char* p, int n) {
    std::uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
  };
  const auto le = [](const unsigned char* p, int n) {
    std::uint64_t v = 0;
    for (int i = n - 1; i >= 0; --i) v = v << 8 | p[i];
    return v;
  };
  std::uint64_t begin = 0, end = size;
  unsigned char h[32];
  while (read(begin, h, 10) && is(h, "ID3") && !((h[6] | h[7] | h[8] | h[9]) & 0x80)) {
    const std::uint64_t n = std::uint64_t(h[6]) << 21 | std::uint64_t(h[7]) << 14 | std::uint64_t(h[8]) << 7 | h[9];
    begin += 10 + n + ((h[5] & 0x10) ? 10 : 0);
  }
  if (end >= 128 && read(end - 128, h, 3) && is(h, "TAG")) end -= 128;
  if (end >= 32 && read(end - 32, h, 32) && is(h, "APETAGEX")) {
    const std::uint64_t n = le(h + 12, 4) + ((le(h + 20, 4) & 0x80000000u) ? 32 : 0);
    if (n <= end) end -= n;
  }
  if (!read(begin, h, 12)) return {std::min(begin, end), end};
  if (is(h, "fLaC")) {
    std::uint64_t at = begin + 4;
    while (read(at, h, 4)) {
      at += 4 + be(h + 1, 3);
      if (h[0] & 0x80) break;  // the last metadata block
    }
    begin = at;
  } else if ((is(h, "RIFF") && is(h + 8, "WAVE")) || (is(h, "FORM") && (is(h + 8, "AIFF") || is(h + 8, "AIFC")))) {
    const bool wav = is(h, "RIFF");
    for (std::uint64_t at = begin + 12; read(at, h, 8);) {
      const std::uint64_t n = wav ? le(h + 4, 4) : be(h + 4, 4);
      if (is(h, wav ? "data" : "SSND")) return {at + 8, std::min(at + 8 + n, size)};
      at += 8 + n + (n & 1);
    }
  } else if (is(h + 4, "ftyp")) {
    for (std::uint64_t at = begin; read(at, h, 8);) {
      std::uint64_t n = be(h, 4), head = 8;
      const bool mdat = is(h + 4, "mdat");
      if (n == 1 && read(at + 8, h + 8, 8)) n = be(h + 8, 8), head = 16;
      else if (n == 0) n = size - at;
      if (n < head || n > size - at) break;
      if (mdat) return {at + head, at + n};
      at += n;
    }
  }
  return {std::min(begin, end), end};
}

// Like fingerprint_file, over the audio only: equal before and after a file is retagged. "" if unreadable.
std::string audio_only_hash(const std::string& path) {
  std::error_code ec;
  const auto size = fs::file_size(fs::path(path), ec);
  if (ec) return {};
  std::ifstream in(fs::path(path), std::ios::binary);
  if (!in) return {};
  const auto [begin, end] = audio_range(in, size);
  const std::uint64_t length = end - begin;
  if (!length) return {};
  constexpr std::uint64_t kWin = 64 * 1024;
  Hash128 h;
  std::vector<char> buf(kWin);
  const auto window = [&](std::uint64_t at, std::uint64_t len) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(begin + at));
    in.read(buf.data(), static_cast<std::streamsize>(len));
    h.add(buf.data(), static_cast<std::size_t>(in.gcount()));
  };
  if (length <= 4 * kWin) {
    for (std::uint64_t at = 0; at < length; at += kWin) window(at, std::min(kWin, length - at));
  } else {
    for (const std::uint64_t at : {length / 4, length / 2, length / 4 * 3}) window(at, kWin);
  }
  return "a1-" + hex_of(length) + "-" + h.hex();
}
}  // namespace

// ==== engine ==================================================================================================

struct SyncEngine::Impl {
  Library& lib;
  Db& db;
  SyncConfig cfg;
  State st;
  std::string dev, dev_name, init_error;
  std::int64_t hlc_wall = 0;
  std::uint32_t hlc_ctr = 0;
  std::uint64_t next_seq = 1, eid_ctr = 0;
  std::int64_t last_sync = 0;
  std::string last_error;
  int changes = 0;
  int links_pending_n = 0, analysis_applied_n = 0;
  std::map<std::string, std::string> keys;  // salt -> derived key, for this passphrase
  Sealer sealer;                            // set while this device writes encrypted files

  struct TC {
    std::string fp, path;
    std::int64_t size = 0, mtime = 0;
    bool missing = false;
  };
  struct IdMap {
    std::unordered_map<std::int64_t, std::string> l2e;
    std::unordered_map<std::string, std::int64_t> e2l;
  };

  Impl(Library& l, SyncConfig c) : lib(l), db(l.db()), cfg(std::move(c)) {
    if (cfg.settings_allow.empty()) cfg.settings_allow = DefaultSettingsAllow();
    if (cfg.device_name.empty()) cfg.device_name = "DeckHand";
    try {
      init();
    } catch (const std::exception& e) {
      init_error = e.what();
      DH_LOG(Error, "sync: init failed: %s", e.what());
    }
  }

  std::int64_t now() const {
    if (cfg.clock) return cfg.clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
  }
  void fault(const char* stage) {
    if (cfg.fault && cfg.fault(stage)) throw Crash{stage};
  }

  // ---- storage ----------------------------------------------------------------------------------------------
  void init() {
    Transaction tx(db);
    db.exec(
        "CREATE TABLE IF NOT EXISTS sync_meta(key TEXT PRIMARY KEY, value TEXT);"
        "CREATE TABLE IF NOT EXISTS sync_reg(kind TEXT NOT NULL, eid TEXT NOT NULL, field TEXT NOT NULL,"
        " wall INTEGER NOT NULL, ctr INTEGER NOT NULL, dev TEXT NOT NULL, vt INTEGER NOT NULL, vi INTEGER, vr REAL,"
        " vs TEXT, pending INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(kind, eid, field)) WITHOUT ROWID;"
        "CREATE TABLE IF NOT EXISTS sync_map(kind TEXT NOT NULL, local_id INTEGER NOT NULL, eid TEXT NOT NULL,"
        " PRIMARY KEY(kind, local_id));"
        "CREATE INDEX IF NOT EXISTS idx_sync_map_eid ON sync_map(kind, eid);"
        "CREATE TABLE IF NOT EXISTS sync_track(track_id INTEGER PRIMARY KEY, fp TEXT NOT NULL, path TEXT,"
        " size INTEGER NOT NULL DEFAULT 0, mtime INTEGER NOT NULL DEFAULT 0, missing INTEGER NOT NULL DEFAULT 0);"
        "CREATE INDEX IF NOT EXISTS idx_sync_track_fp ON sync_track(fp);"
        // Local only: the hash of each file's audio without its tags, so that retagging keeps the track's identity.
        "CREATE TABLE IF NOT EXISTS sync_audio_id(track_id INTEGER PRIMARY KEY, afp TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS sync_files(dev TEXT NOT NULL, name TEXT NOT NULL, size INTEGER NOT NULL,"
        " status INTEGER NOT NULL, PRIMARY KEY(dev, name));"
        "CREATE TABLE IF NOT EXISTS sync_ana(fp TEXT NOT NULL, comp TEXT NOT NULL, h TEXT NOT NULL, PRIMARY KEY(fp, comp));");
    tx.commit();
    dev = meta_get("device_id");
    if (dev.empty()) {
      std::random_device rd;
      const std::uint64_t id = (static_cast<std::uint64_t>(rd()) << 32) ^ rd() ^
                               static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
      char b[20];
      std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(id));
      dev = b;
      meta_put("device_id", dev);
    }
    dev_name = cfg.device_name;
    meta_put("device_name", dev_name);
    reload();
    adopt_new_fields();
  }

  // An earlier version stored fields it did not know without applying them, and marked files holding unknown kinds as
  // read. Apply the former before the first capture (or this library's defaults would win) and read every file again.
  void adopt_new_fields() {
    if (meta_get("fields") == "2") return;
    Transaction tx(db);
    for (const auto& [fp, e] : st.ent[State::idx('T')]) {
      const auto r = e.f.find("grid_locked");
      if (r == e.f.end() || r->second.v.empty()) continue;
      Stmt u(db, "UPDATE tracks SET grid_locked = 1 WHERE id IN (SELECT track_id FROM sync_track WHERE fp = ?1)");
      u.bind(1, fp);
      u.run();
    }
    db.exec("DELETE FROM sync_files");
    meta_put("fields", "2");
    tx.commit();
  }

  std::string meta_get(const char* key) {
    Stmt s(db, "SELECT value FROM sync_meta WHERE key = ?1");
    s.bind(1, key);
    return s.step() ? s.text(0) : std::string();
  }
  void meta_put(const char* key, const std::string& value) {
    Stmt s(db, "INSERT INTO sync_meta(key, value) VALUES (?1, ?2) ON CONFLICT(key) DO UPDATE SET value = excluded.value");
    s.bind(1, key).bind(2, value);
    s.run();
  }
  void save_meta() {
    meta_put("hlc_wall", std::to_string(hlc_wall));
    meta_put("hlc_ctr", std::to_string(hlc_ctr));
    meta_put("next_seq", std::to_string(next_seq));
    meta_put("eid_ctr", std::to_string(eid_ctr));
    meta_put("last_sync_ms", std::to_string(last_sync));
  }
  void reload() {
    const auto num = [&](const char* k) {
      const std::string v = meta_get(k);
      return v.empty() ? 0ll : std::strtoll(v.c_str(), nullptr, 10);
    };
    hlc_wall = num("hlc_wall");
    hlc_ctr = static_cast<std::uint32_t>(num("hlc_ctr"));
    next_seq = static_cast<std::uint64_t>(std::max(1ll, num("next_seq")));
    eid_ctr = static_cast<std::uint64_t>(num("eid_ctr"));
    last_sync = num("last_sync_ms");
    for (auto& e : st.ent) e.clear();
    st.pending.clear();
    st.dirty.clear();
    Stmt s(db, "SELECT kind, eid, field, wall, ctr, dev, vt, vi, vr, vs, pending FROM sync_reg");
    while (s.step()) {
      const std::string kind = s.text(0);
      const int k = kind.size() == 1 ? State::idx(kind[0]) : -1;
      if (k < 0) continue;
      Reg& r = st.ent[k][s.text(1)].f[s.text(2)];
      r.st = {s.i64(3), static_cast<std::uint32_t>(s.i64(4)), s.text(5)};
      switch (static_cast<Val::Type>(s.i64(6))) {
        case Val::Int: r.v = Val::integer(s.i64(7)); break;
        case Val::Real: r.v = Val::real(s.f64(8)); break;
        case Val::Text: r.v = Val::text(s.text(9)); break;
        default: r.v = Val::null(); break;
      }
      r.pending = s.i64(10) != 0;
      if (r.pending) st.pending.insert(Key{kind[0], s.text(1), s.text(2)});
    }
  }
  void flush_regs() {
    if (st.dirty.empty()) return;
    Stmt s(db,
           "INSERT OR REPLACE INTO sync_reg(kind, eid, field, wall, ctr, dev, vt, vi, vr, vs, pending)"
           " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)");
    for (const auto& [kind, eid, field] : st.dirty) {
      const Reg* r = st.find(kind, eid, field);
      if (!r) continue;
      s.bind(1, std::string_view(&kind, 1)).bind(2, eid).bind(3, field);
      s.bind(4, r->st.wall).bind(5, static_cast<std::int64_t>(r->st.ctr)).bind(6, r->st.dev);
      bind_val(s, 7, r->v);
      s.bind(11, static_cast<std::int64_t>(r->pending ? 1 : 0));
      s.run();
    }
    st.dirty.clear();
  }

  IdMap load_map(char kind) {
    IdMap m;
    Stmt s(db, "SELECT local_id, eid FROM sync_map WHERE kind = ?1");
    s.bind(1, std::string_view(&kind, 1));
    while (s.step()) {
      m.l2e[s.i64(0)] = s.text(1);
      m.e2l[s.text(1)] = s.i64(0);
    }
    return m;
  }
  void map_put(IdMap& m, char kind, std::int64_t id, const std::string& eid) {
    Stmt s(db, "INSERT OR REPLACE INTO sync_map(kind, local_id, eid) VALUES (?1, ?2, ?3)");
    s.bind(1, std::string_view(&kind, 1)).bind(2, id).bind(3, eid);
    s.run();
    m.l2e[id] = eid;
    m.e2l[eid] = id;
  }
  void map_drop(IdMap& m, char kind, std::int64_t id) {
    Stmt s(db, "DELETE FROM sync_map WHERE kind = ?1 AND local_id = ?2");
    s.bind(1, std::string_view(&kind, 1)).bind(2, id);
    s.run();
    const auto it = m.l2e.find(id);
    if (it != m.l2e.end()) {
      m.e2l.erase(it->second);
      m.l2e.erase(it);
    }
  }

  // ---- clock and ids ------------------------------------------------------------------------------------------
  Stamp tick() {
    const std::int64_t t = now();
    if (t > hlc_wall) {
      hlc_wall = t;
      hlc_ctr = 0;
    } else {
      ++hlc_ctr;
    }
    return {hlc_wall, hlc_ctr, dev};
  }
  void observe(const Stamp& s) {
    if (s.wall > hlc_wall || (s.wall == hlc_wall && s.ctr > hlc_ctr)) {
      hlc_wall = s.wall;
      hlc_ctr = s.ctr;
    }
  }
  // Never below the clock: a library restored from an older backup must not hand out an id it already used.
  std::string new_eid() {
    eid_ctr = std::max<std::uint64_t>(eid_ctr + 1, static_cast<std::uint64_t>(std::max<std::int64_t>(0, now())));
    return dev + ":" + hex_of(eid_ctr);
  }

  // Emit a local register if the live value differs from what the merged state says.
  // `force` emits it regardless: used when an entity comes back, because other devices may have pruned its fields.
  bool put(char kind, const std::string& eid, const std::string& field, const Val& v, bool force = false) {
    const Reg* r = st.find(kind, eid, field);
    if (!force && (r ? same(r->v, v) : v.empty())) return false;
    st.set_local(kind, eid, field, tick(), v);
    ++changes;
    return true;
  }

  fs::path root_dir() const { return fs::path(cfg.folder) / "DeckHandSync" / "v1"; }
  fs::path own_dir() const { return root_dir() / dev; }

  // ---- local track identity -------------------------------------------------------------------------------------
  std::string compute_fp(const std::string& path) {
    return cfg.fingerprint ? cfg.fingerprint(path) : SyncEngine::fingerprint_file(path);
  }
  std::unordered_map<std::int64_t, TC> load_track_cache() {
    std::unordered_map<std::int64_t, TC> m;
    Stmt s(db, "SELECT track_id, fp, path, size, mtime, missing FROM sync_track");
    while (s.step()) m[s.i64(0)] = {s.text(1), s.text(2), s.i64(3), s.i64(4), s.i64(5) != 0};
    return m;
  }
  void save_track_cache(std::int64_t id, const TC& c) {
    Stmt s(db, "INSERT OR REPLACE INTO sync_track(track_id, fp, path, size, mtime, missing) VALUES (?1,?2,?3,?4,?5,?6)");
    s.bind(1, id).bind(2, c.fp).bind(3, c.path).bind(4, c.size).bind(5, c.mtime).bind(6, static_cast<std::int64_t>(c.missing));
    s.run();
  }
  // Empty with a host-supplied fingerprint (its paths need not be readable files) and for unreadable files.
  std::string audio_hash(const std::string& path) { return cfg.fingerprint ? std::string() : audio_only_hash(path); }
  std::string stored_audio_hash(std::int64_t id) {
    Stmt s(db, "SELECT afp FROM sync_audio_id WHERE track_id = ?1");
    s.bind(1, id);
    return s.step() ? s.text(0) : std::string();
  }
  void save_audio_hash(std::int64_t id, const std::string& afp) {
    if (afp.empty()) return;  // keep the last one known
    Stmt s(db, "INSERT OR REPLACE INTO sync_audio_id(track_id, afp) VALUES (?1,?2)");
    s.bind(1, id).bind(2, afp);
    s.run();
  }
  static std::int64_t mtime_of(const std::string& path, std::int64_t& size) {
    std::error_code ec;
    size = static_cast<std::int64_t>(fs::file_size(fs::path(path), ec));
    if (ec) return -1;
    const auto t = fs::last_write_time(fs::path(path), ec);
    return ec ? -1 : static_cast<std::int64_t>(t.time_since_epoch().count());
  }
  struct Maps {
    std::unordered_map<std::string, std::int64_t> fp2id;  // canonical local row per fingerprint
    std::unordered_map<std::int64_t, std::string> id2fp;
  };
  Maps track_maps() {
    Maps m;
    Stmt s(db, "SELECT s.fp, s.track_id, s.missing FROM sync_track s JOIN tracks t ON t.id = s.track_id ORDER BY s.missing, s.track_id");
    while (s.step()) {
      m.id2fp[s.i64(1)] = s.text(0);
      m.fp2id.emplace(s.text(0), s.i64(1));  // first (non-missing, lowest id) wins
    }
    return m;
  }
  static std::string placeholder_rel(const std::string& fp, const std::string& name) {
    std::string n = name.empty() ? "track" : name;
    for (char& c : n)
      if (c == '/' || c == '\\' || c == ':') c = '_';
    return ".deckhand-sync-missing/" + fp + "/" + n;
  }

  // ---- capture ----------------------------------------------------------------------------------------------------
  struct LiveTrack {
    std::int64_t id = 0;
    std::string path, fp;
    bool missing = false;
    std::vector<Val> vals;
  };

  void relink_by_hints() {
    if (!cfg.trust_path_hints) return;
    std::vector<std::pair<std::int64_t, std::string>> missing;
    {
      Stmt s(db, "SELECT s.track_id, s.fp FROM sync_track s JOIN tracks t ON t.id = s.track_id WHERE s.missing = 1");
      while (s.step()) missing.emplace_back(s.i64(0), s.text(1));
    }
    for (const auto& [id, fp] : missing) {
      const std::string hint = st.text('T', fp, "hint");
      std::error_code ec;
      if (hint.empty() || !fs::is_regular_file(fs::path(hint), ec)) continue;
      if (compute_fp(hint) == fp) link_track(id, fp, hint);
    }
  }
  bool link_track(std::int64_t id, const std::string& fp, const std::string& path) {
    {
      Stmt u(db, "UPDATE OR IGNORE tracks SET root_id = ?1, rel_path = ?2 WHERE id = ?3");
      u.bind(1, kSystemRoot).bind(2, rel_of(path)).bind(3, id);
      u.run();
    }
    Stmt chk(db, "SELECT 1 FROM tracks WHERE id = ?1 AND root_id = ?2 AND rel_path = ?3");
    chk.bind(1, id).bind(2, kSystemRoot).bind(3, rel_of(path));
    if (!chk.step()) return false;  // another row already owns that path
    TC c;
    c.fp = fp;
    c.path = path;
    c.mtime = mtime_of(path, c.size);
    save_track_cache(id, c);
    save_audio_hash(id, audio_hash(path));
    return true;
  }

  void capture_tracks(std::unordered_map<std::string, std::int64_t>& fp2id_out) {
    db.exec("DELETE FROM sync_track WHERE track_id NOT IN (SELECT id FROM tracks)");
    db.exec("DELETE FROM sync_audio_id WHERE track_id NOT IN (SELECT track_id FROM sync_track)");
    auto cache = load_track_cache();
    std::vector<LiveTrack> live;
    {
      std::string sql = "SELECT t.id, r.last_seen_path, t.rel_path";
      for (const auto& f : kTrackFields) sql += std::string(", t.") + f.name;
      sql += " FROM tracks t JOIN library_roots r ON r.id = t.root_id ORDER BY t.id";
      Stmt s(db, sql.c_str());
      while (s.step()) {
        LiveTrack t;
        t.id = s.i64(0);
        t.path = join_path(s.text(1), s.text(2));
        for (int k = 0; k < kNumTrackFields; ++k) t.vals.push_back(read_val(s, 3 + k, kTrackFields[k].type));
        live.push_back(std::move(t));
      }
    }
    // Identity.
    for (auto& t : live) {
      const auto it = cache.find(t.id);
      const bool have = it != cache.end();
      const bool same_path = have && it->second.path == t.path;
      if (same_path && it->second.missing) {
        t.fp = it->second.fp;
        t.missing = true;
        continue;
      }
      std::error_code ec;
      const bool exists = fs::is_regular_file(fs::path(t.path), ec);
      if (same_path && exists) {
        std::int64_t size = 0;
        const std::int64_t mt = mtime_of(t.path, size);
        if (size == it->second.size && mt == it->second.mtime) {
          t.fp = it->second.fp;
          if (stored_audio_hash(t.id).empty()) save_audio_hash(t.id, audio_hash(t.path));  // libraries from before
          continue;
        }
      }
      std::string fp;
      if (exists || cfg.fingerprint) fp = compute_fp(t.path);
      // Only the tags changed: the same track, under the name the other devices know it by.
      const std::string afp = exists ? audio_hash(t.path) : std::string();
      if (have && !afp.empty() && afp == stored_audio_hash(t.id)) fp = it->second.fp;
      if (fp.empty() && have) fp = it->second.fp;  // offline drive: keep the identity we already know
      if (fp.empty()) continue;                      // never seen readable: not synced yet
      TC c;
      c.fp = fp;
      c.path = t.path;
      c.mtime = exists ? mtime_of(t.path, c.size) : 0;
      if (!exists && have && it->second.fp == fp) {  // keep the old size/mtime so a later stat still matches
        c.size = it->second.size;
        c.mtime = it->second.mtime;
      }
      save_track_cache(t.id, c);
      save_audio_hash(t.id, afp);
      t.fp = fp;
    }
    // Group by fingerprint: the best row is canonical, the others are aliases of it.
    std::unordered_map<std::string, std::size_t> canon;
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (live[i].fp.empty()) continue;
      const auto it = canon.find(live[i].fp);
      if (it == canon.end()) {
        canon[live[i].fp] = i;
      } else if (live[it->second].missing && !live[i].missing) {
        canon[live[i].fp] = i;
      }
    }
    // A "missing" placeholder next to a real row of the same file is redundant: fold it into the real one.
    for (auto& t : live) {
      if (t.fp.empty() || !t.missing) continue;
      const auto& c = live[canon[t.fp]];
      if (c.id == t.id || c.missing) continue;
      Stmt u(db, "UPDATE playlist_tracks SET track_id = ?1 WHERE track_id = ?2");
      u.bind(1, c.id).bind(2, t.id);
      u.run();
      Stmt d(db, "DELETE FROM tracks WHERE id = ?1");
      d.bind(1, t.id);
      d.run();
      Stmt d2(db, "DELETE FROM sync_track WHERE track_id = ?1");
      d2.bind(1, t.id);
      d2.run();
      t.fp.clear();
    }
    // Beat grids and cues of the canonical rows.
    std::unordered_map<std::int64_t, std::string> grids;
    {
      Stmt s(db, "SELECT track_id, first_beat_ms, bpm, bar_beat FROM beatgrids ORDER BY track_id, position");
      std::unordered_map<std::int64_t, std::vector<BeatSection>> raw;
      while (s.step()) raw[s.i64(0)].push_back({s.f64(1), s.f64(2), static_cast<int>(s.i64(3))});
      for (auto& [id, g] : raw) grids[id] = encode_grid(g);
    }
    struct LiveCue {
      std::string key;
      std::vector<Val> vals;  // kind, start_ms, end_ms, label, color
    };
    std::unordered_map<std::int64_t, std::vector<LiveCue>> cues;
    {
      Stmt s(db, "SELECT track_id, kind, slot, start_ms, end_ms, label, color FROM cues ORDER BY track_id, id");
      while (s.step()) {
        LiveCue c;
        const std::string kind = s.text(1);
        if (!s.is_null(2)) {
          c.key = "s" + std::to_string(s.i64(2));
        } else {
          char b[48];
          std::snprintf(b, sizeof b, "@%.3f", s.f64(3));
          c.key = std::string(kind == "loop" ? "l" : "m") + b;
        }
        c.vals = {Val::text(kind), Val::real(s.f64(3)), read_val(s, 4, Val::Real), read_val(s, 5, Val::Text),
                  read_val(s, 6, Val::Int)};
        cues[s.i64(0)].push_back(std::move(c));
      }
    }
    static const char* const kCueFields[] = {"kind", "start_ms", "end_ms", "label", "color"};

    std::unordered_set<std::string> live_fps;
    for (const auto& t : live) {
      if (t.fp.empty()) continue;
      fp2id_out.emplace(t.fp, t.id);
      if (canon[t.fp] != static_cast<std::size_t>(&t - live.data())) continue;
      live_fps.insert(t.fp);
      const std::string& fp = t.fp;
      const bool back = !st.alive('T', fp);
      if (back) put('T', fp, "_del", Val::integer(0));
      for (int k = 0; k < kNumTrackFields; ++k)
        put('T', fp, kTrackFields[k].name, t.vals[static_cast<std::size_t>(k)], back);
      if ((back || !st.find('T', fp, "hint")) && !t.missing) {
        put('T', fp, "file_name", Val::text(base_name(t.path)), back);
        put('T', fp, "hint", Val::text(t.path), back);
      }
      const auto g = grids.find(t.id);
      // The writer's lock state travels with the grid: while the grid is locked here, "lgrid" carries it (and is empty
      // otherwise). A locked track takes its grid from "lgrid", never from "grid", so a re-analysis from a device that had
      // not seen the lock cannot replace it; an explicit edit on a locking device rewrites "lgrid" and wins by stamp.
      const std::string grid_text = g == grids.end() ? std::string() : g->second;
      put('T', fp, "grid", Val::text(grid_text), back);
      put('T', fp, "lgrid", Val::text(t.vals[static_cast<std::size_t>(grid_locked_index())].i != 0 ? grid_text : std::string()), back);
      // Cues.
      std::unordered_set<std::string> seen;
      const auto ci = cues.find(t.id);
      if (ci != cues.end()) {
        for (const auto& c : ci->second) {
          if (!seen.insert(c.key).second) continue;
          const std::string eid = fp + "#" + c.key;
          const bool revived = st.entity('C', eid) && !st.alive('C', eid);
          if (revived) put('C', eid, "_del", Val::integer(0));
          for (int k = 0; k < 5; ++k) put('C', eid, kCueFields[k], c.vals[static_cast<std::size_t>(k)], revived);
        }
      }
      const std::string prefix = fp + "#";
      const auto& cs = st.ent[State::idx('C')];
      for (auto it = cs.lower_bound(prefix); it != cs.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it) {
        // A cue whose "kind" has not arrived yet (partial transfer) was never written here: its absence is no removal.
        if (!seen.count(it->first.substr(prefix.size())) && st.alive('C', it->first) && st.find('C', it->first, "kind"))
          put('C', it->first, "_del", Val::integer(1));
      }
    }
    // Tracks that were alive in the merged state but are gone from this library.
    for (const auto& [fp, e] : st.ent[State::idx('T')]) {
      (void)e;
      if (!live_fps.count(fp) && st.alive('T', fp)) put('T', fp, "_del", Val::integer(1));
    }
  }

  void capture_playlists(const Maps& maps) {
    struct Row {
      std::int64_t id, parent;
      std::string name;
      bool folder;
      std::int64_t pos;
    };
    std::vector<Row> rows;
    {
      Stmt s(db, "SELECT id, coalesce(parent_id, 0), name, is_folder, position FROM playlists ORDER BY id");
      while (s.step()) rows.push_back({s.i64(0), s.i64(1), s.text(2), s.i64(3) != 0, s.i64(4)});
    }
    IdMap pm = load_map('P');
    std::unordered_set<std::int64_t> live_ids;
    for (const auto& r : rows) live_ids.insert(r.id);
    std::vector<std::int64_t> gone;
    for (const auto& [id, eid] : pm.l2e)
      if (!live_ids.count(id)) gone.push_back(id);
    for (const auto id : gone) {
      const std::string eid = pm.l2e[id];
      if (st.alive('P', eid)) put('P', eid, "_del", Val::integer(1));
      map_drop(pm, 'P', id);
    }
    for (const auto& r : rows)
      if (!pm.l2e.count(r.id)) map_put(pm, 'P', r.id, new_eid());
    std::unordered_set<std::string> revived;
    for (const auto& r : rows) {
      const std::string& eid = pm.l2e[r.id];
      const bool back = !st.alive('P', eid);
      if (back) {
        put('P', eid, "_del", Val::integer(0));
        revived.insert(eid);
      }
      put('P', eid, "name", Val::text(r.name), back);
      put('P', eid, "is_folder", Val::integer(r.folder ? 1 : 0), back);
      // A parent that has not arrived yet (partial transfer) shows as top level here: that is not a move.
      const std::string known = st.text('P', eid, "parent");
      if (back || r.parent || known.empty() || st.entity('P', known))
        put('P', eid, "parent", Val::text(r.parent ? pm.l2e[r.parent] : std::string()), back);
    }
    // Order within each parent.
    Tree tree = build_tree(st);
    std::map<std::int64_t, std::vector<const Row*>> groups;
    for (const auto& r : rows) groups[r.parent].push_back(&r);
    for (auto& [parent, list] : groups) {
      std::stable_sort(list.begin(), list.end(), [](const Row* a, const Row* b) { return a->pos < b->pos; });
      const std::string peid = parent ? pm.l2e[parent] : std::string();
      std::unordered_map<std::string, int> rank;
      const auto ki = tree.kids.find(peid);
      if (ki != tree.kids.end())
        for (std::size_t i = 0; i < ki->second.size(); ++i) rank[ki->second[i]] = static_cast<int>(i);
      std::vector<int> ranks;
      for (const Row* r : list) {
        const auto it = rank.find(pm.l2e[r->id]);
        ranks.push_back(it == rank.end() ? -1 : it->second);
      }
      const auto keep = lis_keep(ranks);
      std::vector<std::string> order_keys;
      for (const Row* r : list) order_keys.push_back(st.text('P', pm.l2e[r->id], "pos"));
      std::vector<std::string> ids;
      for (const Row* r : list) ids.push_back(pm.l2e[r->id]);
      const auto fresh = plan_keys(keep, order_keys, ids);
      for (std::size_t i = 0; i < list.size(); ++i)
      {
          const std::string& eid = pm.l2e[list[i]->id];
          const bool back = revived.count(eid) != 0;
          if (back || !fresh[i].empty()) put('P', eid, "pos", Val::text(fresh[i].empty() ? order_keys[i] : fresh[i]), back);
        }
    }
    capture_entries(pm, maps);
  }

  void capture_entries(IdMap& pm, const Maps& maps) {
    std::unordered_map<std::int64_t, std::vector<std::int64_t>> live;
    {
      Stmt s(db, "SELECT playlist_id, track_id FROM playlist_tracks ORDER BY playlist_id, position");
      while (s.step()) live[s.i64(0)].push_back(s.i64(1));
    }
    std::unordered_map<std::string, std::vector<std::string>> by_pl;
    for (const auto& [eid, e] : st.ent[State::idx('E')]) {
      (void)e;
      const std::string pl = st.text('E', eid, "pl");
      if (!pl.empty()) by_pl[pl].push_back(eid);
    }
    Tree tree = build_tree(st);
    for (const auto& [id, peid] : pm.l2e) {
      if (tree.dead.count(peid)) continue;
      std::vector<std::string> live_fp;
      for (const auto tid : live[id]) {
        const auto it = maps.id2fp.find(tid);
        if (it != maps.id2fp.end()) live_fp.push_back(it->second);
      }
      struct Sh {
        std::string eid, fp, pos;
      };
      std::vector<Sh> sh;
      for (const auto& eid : by_pl[peid]) {
        if (!st.alive('E', eid)) continue;
        const std::string fp = st.text('E', eid, "trk");
        if (!st.entity('T', fp)) continue;
        sh.push_back({eid, fp, st.text('E', eid, "pos")});
      }
      std::sort(sh.begin(), sh.end(), [](const Sh& a, const Sh& b) { return a.pos != b.pos ? a.pos < b.pos : a.eid < b.eid; });
      std::vector<std::string> shadow_fp;
      for (const auto& x : sh) shadow_fp.push_back(x.fp);
      const auto pairs = lcs_pairs(live_fp, shadow_fp);
      std::vector<int> l2s(live_fp.size(), -1);
      std::vector<bool> used(sh.size(), false), anchor(live_fp.size(), false);
      for (const auto& [i, j] : pairs) {
        l2s[static_cast<std::size_t>(i)] = j;
        used[static_cast<std::size_t>(j)] = true;
        anchor[static_cast<std::size_t>(i)] = true;
      }
      // Leftovers with the same fingerprint are moves of the same entry.
      std::unordered_map<std::string, std::vector<int>> spare;
      for (std::size_t j = 0; j < sh.size(); ++j)
        if (!used[j]) spare[sh[j].fp].push_back(static_cast<int>(j));
      std::unordered_map<std::string, std::size_t> taken;
      for (std::size_t i = 0; i < live_fp.size(); ++i) {
        if (l2s[i] >= 0) continue;
        const auto it = spare.find(live_fp[i]);
        if (it == spare.end() || taken[live_fp[i]] >= it->second.size()) continue;
        const int j = it->second[taken[live_fp[i]]++];
        l2s[i] = j;
        used[static_cast<std::size_t>(j)] = true;
      }
      std::vector<std::string> eids(live_fp.size()), order_keys(live_fp.size());
      for (std::size_t i = 0; i < live_fp.size(); ++i) {
        if (l2s[i] >= 0) {
          eids[i] = sh[static_cast<std::size_t>(l2s[i])].eid;
          order_keys[i] = sh[static_cast<std::size_t>(l2s[i])].pos;
        } else {
          eids[i] = new_eid();
        }
      }
      const auto fresh = plan_keys(anchor, order_keys, eids);
      for (std::size_t i = 0; i < live_fp.size(); ++i) {
        if (l2s[i] < 0) {
          put('E', eids[i], "pl", Val::text(peid));
          put('E', eids[i], "trk", Val::text(live_fp[i]));
        }
        if (!fresh[i].empty()) put('E', eids[i], "pos", Val::text(fresh[i]));
      }
      for (std::size_t j = 0; j < sh.size(); ++j)
        if (!used[j]) put('E', sh[j].eid, "_del", Val::integer(1));
    }
  }

  void capture_history(const Maps& maps) {
    IdMap sm = load_map('S'), hm = load_map('H');
    {
      Stmt s(db, "SELECT id, started_at FROM history_sessions ORDER BY id");
      while (s.step()) {
        if (!sm.l2e.count(s.i64(0))) map_put(sm, 'S', s.i64(0), new_eid());
        put('S', sm.l2e[s.i64(0)], "started", Val::integer(s.i64(1)));
      }
    }
    Stmt s(db, "SELECT id, session_id, coalesce(track_id, 0), deck, started_at, played_ms FROM history ORDER BY id");
    while (s.step()) {
      const std::int64_t id = s.i64(0);
      const bool fresh = !hm.l2e.count(id);
      if (fresh) map_put(hm, 'H', id, new_eid());
      const std::string& eid = hm.l2e[id];
      if (fresh) {
        const auto se = sm.l2e.find(s.i64(1));
        const auto fp = maps.id2fp.find(s.i64(2));
        put('H', eid, "sess", Val::text(se == sm.l2e.end() ? std::string() : se->second));
        put('H', eid, "trk", Val::text(fp == maps.id2fp.end() ? std::string() : fp->second));
        put('H', eid, "deck", Val::text(s.text(3)));
        put('H', eid, "started", Val::integer(s.i64(4)));
      }
      put('H', eid, "played", Val::integer(s.i64(5)));
    }
  }

  void capture_settings() {
    Stmt s(db, "SELECT key, value FROM settings");
    while (s.step()) {
      const std::string key = s.text(0);
      if (setting_allowed(key, cfg.settings_allow)) put('G', key, "v", Val::text(s.text(1)));
    }
  }

  // ---- smart playlists ----------------------------------------------------------------------------------------------
  // An "in playlist" rule holds a local row id. In the folder the id is 0 and the text holds the playlist's entity id.
  static std::string shared_rules(std::vector<SmartRule> rules, const IdMap& pm) {
    for (auto& r : rules) {
      if (r.field != SmartRule::Field::InPlaylist) continue;
      const auto it = pm.l2e.find(r.id);
      r.text = it == pm.l2e.end() ? std::string() : it->second;
      r.id = 0;
    }
    return smart_rules_json(rules);
  }
  static std::string local_rules(std::vector<SmartRule> rules, const IdMap& pm) {
    for (auto& r : rules) {
      if (r.field != SmartRule::Field::InPlaylist) continue;
      const auto it = pm.e2l.find(r.text);
      r.id = it == pm.e2l.end() ? 0 : it->second;  // 0: a playlist this library does not have (yet): matches nothing
      r.text.clear();
    }
    return smart_rules_json(rules);
  }

  void capture_smart() {
    struct Row {
      std::int64_t id;
      std::string name;
      std::int64_t match_all;
      std::string rules;
      std::int64_t pos;
    };
    std::vector<Row> rows;
    {
      Stmt s(db, "SELECT id, name, match_all, rules, position FROM smart_playlists ORDER BY id");
      while (s.step()) rows.push_back({s.i64(0), s.text(1), s.i64(2), s.text(3), s.i64(4)});
    }
    const IdMap pm = load_map('P');
    IdMap qm = load_map('Q');
    std::unordered_set<std::int64_t> live_ids;
    for (const auto& r : rows) live_ids.insert(r.id);
    std::vector<std::int64_t> gone;
    for (const auto& [id, eid] : qm.l2e)
      if (!live_ids.count(id)) gone.push_back(id);
    for (const auto id : gone) {
      const std::string eid = qm.l2e[id];
      if (st.alive('Q', eid)) put('Q', eid, "_del", Val::integer(1));
      map_drop(qm, 'Q', id);
    }
    for (const auto& r : rows) {
      if (!qm.l2e.count(r.id)) map_put(qm, 'Q', r.id, new_eid());
      const std::string& eid = qm.l2e[r.id];
      const bool back = !st.alive('Q', eid);
      if (back) put('Q', eid, "_del", Val::integer(0));
      put('Q', eid, "name", Val::text(r.name), back);
      put('Q', eid, "match_all", Val::integer(r.match_all ? 1 : 0), back);
      put('Q', eid, "pos", Val::integer(r.pos), back);
      std::vector<SmartRule> live, shared;
      if (!smart_rules_from_json(r.rules, live)) continue;
      if (!back && st.find('Q', eid, "rules")) {
        if (!smart_rules_from_json(st.text('Q', eid, "rules"), shared)) continue;  // a newer version's: leave them
        if (local_rules(shared, pm) == smart_rules_json(live)) continue;           // not edited here
      }
      put('Q', eid, "rules", Val::text(shared_rules(live, pm)), back);
    }
  }

  void materialize_smart(const std::set<std::string>& dirty, bool playlists_changed) {
    const IdMap pm = load_map('P');
    IdMap qm = load_map('Q');
    for (const auto& [eid, e] : st.ent[State::idx('Q')]) {
      (void)e;
      if (!playlists_changed && !dirty.count(eid)) continue;
      const auto found = qm.e2l.find(eid);
      std::int64_t id = found == qm.e2l.end() ? 0 : found->second;
      if (!st.alive('Q', eid)) {
        if (!id) continue;
        Stmt d(db, "DELETE FROM smart_playlists WHERE id = ?1");
        d.bind(1, id);
        d.run();
        map_drop(qm, 'Q', id);
        continue;
      }
      std::vector<SmartRule> rules;
      if (!smart_rules_from_json(st.text('Q', eid, "rules"), rules)) continue;  // not here yet, or a newer version's
      const auto num = [&](const char* field) {
        const Reg* r = st.find('Q', eid, field);
        return r && r->v.t == Val::Int ? r->v.i : std::int64_t{0};
      };
      if (id) {
        Stmt q(db, "SELECT 1 FROM smart_playlists WHERE id = ?1");
        q.bind(1, id);
        if (!q.step()) id = 0;
      }
      Stmt w(db, id ? "UPDATE smart_playlists SET name = ?1, match_all = ?2, rules = ?3, position = ?4 WHERE id = ?5"
                    : "INSERT INTO smart_playlists(name, match_all, rules, position) VALUES (?1, ?2, ?3, ?4)");
      w.bind(1, st.text('Q', eid, "name")).bind(2, num("match_all")).bind(3, local_rules(rules, pm)).bind(4, num("pos"));
      if (id) w.bind(5, id);
      w.run();
      if (!id) map_put(qm, 'Q', db.last_insert_id(), eid);
    }
  }

  void do_capture() {
    relink_by_hints();
    std::unordered_map<std::string, std::int64_t> fp2id;
    capture_tracks(fp2id);
    const Maps maps = track_maps();
    capture_playlists(maps);
    capture_links(maps);
    capture_analysis(maps);
    capture_smart();
    capture_history(maps);
    capture_settings();
  }

  SyncResult run_capture(SyncResult& r) {
    changes = 0;
    {
      Transaction tx(db);
      do_capture();
      flush_regs();
      save_meta();
      fault("capture.commit");
      tx.commit();
    }
    r.changes_captured += changes;
    return r;
  }

  // ---- write ----------------------------------------------------------------------------------------------------
  std::uint64_t scan_max_seq(const fs::path& dir) {
    std::uint64_t mx = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      std::uint64_t seq;
      bool snap;
      if (parse_name(it->path().filename().string(), seq, snap)) mx = std::max(mx, seq);
    }
    return mx;
  }

  RegRec rec_of(const Key& k) const {
    const auto& [kind, eid, field] = k;
    const Reg* r = st.find(kind, eid, field);
    RegRec rec;
    rec.kind = kind;
    rec.eid = eid;
    rec.field = field;
    rec.st = r->st;
    rec.v = r->v;
    return rec;
  }

  static void write_file(const fs::path& path, FileWriter& w) {
    const std::string bytes = w.finish();
    if (bytes.empty()) throw std::runtime_error("encryption failed");
    std::string err;
    if (!write_file_atomic(path.string(), bytes, err)) throw std::runtime_error(err);
  }

  // ---- encryption -------------------------------------------------------------------------------------------------
  const std::string* key_for(const std::string& salt) {
    if (cfg.passphrase.empty() || salt.empty() || salt.size() > 64) return nullptr;
    auto it = keys.find(salt);
    if (it == keys.end()) {
      if (keys.size() >= 32) return nullptr;  // each derivation is deliberately slow: do not let a folder queue many
      std::string key;
      if (!derive_key(cfg.passphrase, salt, key)) return nullptr;
      it = keys.emplace(salt, std::move(key)).first;
    }
    return &it->second;
  }
  ParsedFile parse(const std::string& bytes) {
    return parse_file(bytes, [this](const std::string& salt) { return key_for(salt); });
  }
  // A file this device must not use: it cannot open it, or it is plain while this device requires encryption.
  bool unusable(const ParsedFile& pf) const {
    return pf.locked || (!cfg.passphrase.empty() && pf.header_ok && !pf.encrypted);
  }

  // The newest file of every other device that writes encrypted files.
  std::vector<fs::path> encrypted_peers() const {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator d(root_dir(), ec), dend; !ec && d != dend; d.increment(ec)) {
      std::error_code e2;
      if (!d->is_directory(e2) || d->path().filename().string() == dev) continue;
      std::uint64_t newest = 0;
      fs::path path;
      for (fs::directory_iterator f(d->path(), e2), fend; !e2 && f != fend; f.increment(e2)) {
        std::uint64_t seq;
        bool snap;
        if (parse_name(f->path().filename().string(), seq, snap) && seq >= newest) {
          newest = seq;
          path = f->path();
        }
      }
      if (path.empty()) continue;
      std::ifstream in(path, std::ios::binary);
      char prefix[8] = {};
      if (in.read(prefix, 8) && std::string(prefix, 4) == "DHLG" && (prefix[6] & kFlagEncrypted)) out.push_back(path);
    }
    return out;
  }

  // Chooses how this device writes. Returns the new "enc_mark" when it differs from the one its files were written
  // with ("" = unchanged); the caller rewrites its files and then calls commit_mode.
  std::string prepare_encryption() {
    const std::string old = meta_get("enc_mark");  // "" never encrypted, "off" turned off, else a key digest
    const bool never = old.empty() || old == "off";
    sealer = {};
    if (cfg.passphrase.empty()) {
      // A device that never had the passphrase must not add its library to an encrypted folder in the clear.
      if (old.empty() && !encrypted_peers().empty())
        throw std::runtime_error("this sync folder is encrypted: enter its passphrase (nothing was written)");
      return never ? std::string() : std::string("off");
    }
    if (!crypto_available()) throw std::runtime_error("this build cannot encrypt: remove the sync passphrase");
    std::string salt = from_hex(meta_get("enc_salt"));
    const std::string* key = key_for(salt);
    std::string mark = key ? key_mark(*key) : std::string();
    if (!key || mark != old) {  // new or changed passphrase: join the salt other devices already use
      bool joined = false, refused = false;
      for (const auto& path : encrypted_peers()) {
        std::string bytes;
        if (!read_file(path.string(), bytes)) continue;
        const ParsedFile pf = parse(bytes);
        if (pf.opened_batches > 0) {
          salt = pf.header.salt;
          joined = true;
          break;
        }
        refused = refused || pf.locked;
      }
      if (!joined && refused && never)
        throw std::runtime_error("wrong sync passphrase: it does not open the files in this folder (nothing was written)");
      if (salt.empty() && !random_bytes(salt, kSaltLen)) throw std::runtime_error("no random numbers available");
      key = key_for(salt);
      if (!key) throw std::runtime_error("cannot derive the sync key");
      mark = key_mark(*key);
    }
    sealer = {*key, salt};
    return mark == old ? std::string() : mark;
  }
  void commit_mode(const std::string& mark) {
    Transaction tx(db);
    meta_put("enc_mark", mark);
    meta_put("enc_salt", to_hex(sealer.salt));
    tx.commit();
  }

  int own_file_count() const {
    int n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(own_dir(), ec), end; !ec && it != end; it.increment(ec)) {
      std::uint64_t seq;
      bool snap;
      if (parse_name(it->path().filename().string(), seq, snap)) ++n;
    }
    return n;
  }

  // ---- tombstones ---------------------------------------------------------------------------------------------------
  // Long-deleted entities keep only what the merge still needs: the deletion, a playlist's parent (cycle breaking)
  // and an entry's playlist.
  void prune_tombstones(SyncResult& r) {
    if (cfg.tombstone_retention_ms < 0) return;
    const std::int64_t cutoff = now() - cfg.tombstone_retention_ms;
    Transaction tx(db);
    Stmt del(db, "DELETE FROM sync_reg WHERE kind = ?1 AND eid = ?2 AND field = ?3");
    for (int k = 0; kKinds[k]; ++k) {
      const char kind = kKinds[k];
      for (auto& [eid, e] : st.ent[k]) {
        const auto d = e.f.find("_del");
        if (d == e.f.end() || d->second.v.empty() || d->second.st.wall > cutoff) continue;
        bool unsent = false;
        for (const auto& f : e.f) unsent = unsent || f.second.pending;
        if (unsent) continue;
        for (auto it = e.f.begin(); it != e.f.end();) {
          if (it->first == "_del" || (kind == 'P' && it->first == "parent") || (kind == 'E' && it->first == "pl")) {
            ++it;
            continue;
          }
          del.bind(1, std::string_view(&kind, 1)).bind(2, eid).bind(3, it->first);
          del.run();
          st.dirty.erase(Key{kind, eid, it->first});
          it = e.f.erase(it);
          ++r.records_pruned;
        }
      }
    }
    tx.commit();
  }

  void write_pending(SyncResult& r) {
    const fs::path dir = own_dir();
    std::error_code ec;
    const bool first = !fs::exists(dir, ec);
    if (st.pending.empty() && !first) return;
    fs::create_directories(dir, ec);
    if (ec) throw std::runtime_error("cannot create " + dir.string() + ": " + ec.message());
    next_seq = std::max(next_seq, scan_max_seq(dir) + 1);
    auto it = st.pending.begin();
    do {
      FileHeader h;
      h.device_id = dev;
      h.device_name = dev_name;
      h.seq = next_seq;
      h.created_ms = now();
      h.kind = kFileLog;
      FileWriter w(h, sealer.key.empty() ? nullptr : &sealer);
      std::vector<Key> written;
      while (it != st.pending.end() && w.size() < cfg.max_log_bytes) {
        w.add(rec_of(*it));
        written.push_back(*it);
        ++it;
      }
      write_file(dir / file_name_for(next_seq, false), w);
      ++next_seq;
      ++r.files_written;
      r.records_written += static_cast<int>(written.size());
      fault("write.file");
      Transaction tx(db);
      for (const auto& k : written) {
        const auto& [kind, eid, field] = k;
        st.ent[State::idx(kind)][eid].f[field].pending = false;
        st.pending.erase(k);
        st.dirty.insert(k);
      }
      flush_regs();
      save_meta();
      tx.commit();
    } while (it != st.pending.end());
  }

  // ---- read ------------------------------------------------------------------------------------------------------
  struct Incoming {
    std::string dev, name;
    std::size_t size = 0;
    ParsedFile pf;
  };

  // Other devices' unread files, or with own_from > 0 this device's own files from that sequence number on.
  void read_remote(std::vector<Incoming>& out, std::unordered_set<std::string>& present, SyncResult& r,
                   std::uint64_t own_from = 0) {
    std::error_code ec;
    const fs::path root = root_dir();
    if (!fs::is_directory(root, ec)) return;
    std::map<std::pair<std::string, std::string>, std::pair<std::size_t, int>> known;
    {
      Stmt s(db, "SELECT dev, name, size, status FROM sync_files");
      while (s.step()) known[{s.text(0), s.text(1)}] = {static_cast<std::size_t>(s.i64(2)), static_cast<int>(s.i64(3))};
    }
    for (fs::directory_iterator d(root, ec), dend; !ec && d != dend; d.increment(ec)) {
      std::error_code e2;
      if (!d->is_directory(e2)) continue;
      const std::string device = d->path().filename().string();
      if ((device == dev) != (own_from > 0) || device.empty() || device[0] == '.') continue;
      struct F {
        std::uint64_t seq;
        bool snap;
        std::string name;
        std::size_t size;
      };
      std::vector<F> files;
      for (fs::directory_iterator f(d->path(), e2), fend; !e2 && f != fend; f.increment(e2)) {
        std::uint64_t seq;
        bool snap;
        const std::string name = f->path().filename().string();
        if (!parse_name(name, seq, snap) || seq < own_from) continue;
        std::error_code e3;
        const auto sz = fs::file_size(f->path(), e3);
        if (e3) continue;
        files.push_back({seq, snap, name, static_cast<std::size_t>(sz)});
        present.insert(device + "/" + name);
      }
      std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.seq < b.seq; });
      std::map<std::string, Incoming> parsed;
      const auto load = [&](const F& f) -> Incoming& {
        auto it = parsed.find(f.name);
        if (it != parsed.end()) return it->second;
        Incoming in;
        in.dev = device;
        in.name = f.name;
        in.size = f.size;
        std::string bytes;
        if (read_file((d->path() / f.name).string(), bytes)) {
          in.pf = parse(bytes);
          in.size = bytes.size();
        } else {
          in.pf.problem = "cannot read file";
        }
        ++r.files_read;
        return parsed.emplace(f.name, std::move(in)).first->second;
      };
      const auto done = [&](const F& f) {
        const auto k = known.find({device, f.name});
        // Only a file read completely is done: a sync tool may give a file its full size before all of its content.
        return k != known.end() && k->second.first == f.size && k->second.second == 1;
      };
      std::uint64_t cover = 0;  // logs older than the newest complete snapshot are covered by it
      for (auto it = files.rbegin(); it != files.rend(); ++it) {
        if (!it->snap) continue;
        const auto k = known.find({device, it->name});
        if (k != known.end() && k->second.first == it->size && k->second.second == 1) {
          cover = it->seq;
          break;
        }
        const ParsedFile& pf = load(*it).pf;
        if (pf.complete && !unusable(pf)) {
          cover = it->seq;
          break;
        }
      }
      for (const auto& f : files) {
        if (!f.snap && f.seq < cover) continue;
        if (done(f)) continue;
        Incoming& in = load(f);
        if (in.pf.header_ok && in.pf.header.device_id != device) {
          r.warnings.push_back("ignored " + device + "/" + f.name + ": it claims to belong to another device");
          in.pf.regs.clear();
          in.pf.header_ok = false;
        }
        out.push_back(in);
      }
    }
  }

  // This device's directory holding files its library does not know it wrote means the library is older than they
  // are (restored from a backup, or interrupted mid-write). They are merged back before anything is written, so
  // that nothing already published is lost to a later compaction.
  void recover_own(SyncResult& r) {
    const std::uint64_t newest = scan_max_seq(own_dir());
    if (newest < next_seq) return;
    std::vector<Incoming> in;
    std::unordered_set<std::string> present;
    read_remote(in, present, r, next_seq);
    Transaction tx(db);
    int recovered = 0;
    for (const auto& f : in) {
      if (unusable(f.pf) || f.pf.unsupported)
        throw std::runtime_error(
            "this library is older than what it wrote to the sync folder, and those files cannot be read: " +
            (f.pf.unsupported ? f.pf.problem
                              : std::string("set the passphrase they were written with (nothing was written)")));
      if (!f.pf.complete) r.warnings.push_back(f.dev + "/" + f.name + ": " + f.pf.problem);
      for (const auto& rec : f.pf.regs) {
        if (State::idx(rec.kind) < 0 || rec.field.empty()) continue;
        if (rec.kind == 'G' && !setting_allowed(rec.eid, cfg.settings_allow)) continue;
        observe(rec.st);
        if (st.merge(rec.kind, rec.eid, rec.field, rec.st, rec.v)) ++recovered;
      }
    }
    next_seq = newest + 1;
    materialize();
    flush_regs();
    save_meta();
    tx.commit();
    if (recovered > 0)
      r.warnings.push_back(std::to_string(recovered) + " changes read back from this library's own sync files");
    r.records_applied += recovered;
  }

  // ---- apply ------------------------------------------------------------------------------------------------------
  void apply(std::vector<Incoming>& in, const std::unordered_set<std::string>& present, SyncResult& r) {
    Transaction tx(db);
    std::unordered_set<std::string> devices_seen;
    std::set<std::string> skipped;
    for (auto& f : in) {
      const bool skip = unusable(f.pf);
      if (skip) {
        ++r.files_skipped;
        if (skipped.insert(f.dev).second)
          r.warnings.push_back("device " + f.dev + ": " +
                               (f.pf.locked ? "its files need the same passphrase here and there"
                                            : "it writes unencrypted files; enter the passphrase on it"));
        if (!f.pf.locked) continue;  // plain files are not trusted while encryption is on
      }
      for (const auto& rec : f.pf.regs) {  // from a locked file: only what authenticated
        if (State::idx(rec.kind) < 0 || rec.field.empty()) continue;
        if (rec.kind == 'G' && !setting_allowed(rec.eid, cfg.settings_allow)) continue;
        observe(rec.st);
        if (rec.st.wall > now() + 24ll * 3600 * 1000 && devices_seen.insert(rec.st.dev).second)
          r.warnings.push_back("device " + rec.st.dev + " has a clock more than a day ahead");
        if (st.merge(rec.kind, rec.eid, rec.field, rec.st, rec.v)) ++r.records_applied;
      }
      if (skip) continue;  // not recorded as read, so it is tried again once the passphrase matches
      if (f.pf.unsupported) {
        ++r.files_skipped;
        r.warnings.push_back(f.dev + "/" + f.name + ": " + f.pf.problem);
      } else if (!f.pf.complete) {
        ++r.files_corrupt;
        r.warnings.push_back(f.dev + "/" + f.name + ": " + f.pf.problem + "; " + std::to_string(f.pf.regs.size()) +
                             " valid records used");
      }
      Stmt s(db, "INSERT OR REPLACE INTO sync_files(dev, name, size, status) VALUES (?1, ?2, ?3, ?4)");
      s.bind(1, f.dev).bind(2, f.name).bind(3, static_cast<std::int64_t>(f.size)).bind(4, f.pf.complete ? 1 : f.pf.unsupported ? 3 : 2);
      s.run();
    }
    {  // forget files that were compacted away
      std::vector<std::pair<std::string, std::string>> stale;
      Stmt s(db, "SELECT dev, name FROM sync_files");
      while (s.step())
        if (!present.count(s.text(0) + "/" + s.text(1))) stale.emplace_back(s.text(0), s.text(1));
      Stmt d(db, "DELETE FROM sync_files WHERE dev = ?1 AND name = ?2");
      for (const auto& [a, b] : stale) {
        d.bind(1, a).bind(2, b);
        d.run();
      }
    }
    materialize();
    flush_regs();
    save_meta();
    fault("apply.commit");
    tx.commit();
  }

  // ---- materialize: merged state -> live tables ---------------------------------------------------------------------
  void materialize() {
    std::set<std::string> dirty_t, dirty_c, dirty_e_pl;
    bool dirty_p = false, dirty_hs = false;
    std::set<std::string> dirty_g, dirty_q;
    for (const auto& [kind, eid, field] : st.dirty) {
      (void)field;
      switch (kind) {
        case 'T': dirty_t.insert(eid); break;
        case 'C': dirty_c.insert(eid); break;
        case 'P': dirty_p = true; break;
        case 'E': dirty_e_pl.insert(st.text('E', eid, "pl")); break;
        case 'H':
        case 'S': dirty_hs = true; break;
        case 'G': dirty_g.insert(eid); break;
        case 'Q': dirty_q.insert(eid); break;
      }
    }
    std::set<std::string> created_t;
    if (!dirty_t.empty()) materialize_tracks(dirty_t, created_t);
    // Cues can arrive before their track (files transferred one by one): write them now that the track exists.
    const auto& all_cues = st.ent[State::idx('C')];
    for (const auto& fp : created_t) {
      const std::string prefix = fp + "#";
      for (auto it = all_cues.lower_bound(prefix); it != all_cues.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
        dirty_c.insert(it->first);
    }
    Maps maps = track_maps();
    for (const auto& eid : dirty_c) materialize_cue(eid, maps);
    std::set<std::int64_t> fresh_playlists;
    if (dirty_p) materialize_playlists(fresh_playlists);
    if (dirty_p || !dirty_q.empty()) materialize_smart(dirty_q, dirty_p);
    if (dirty_p || !dirty_e_pl.empty() || !dirty_t.empty()) materialize_entries(dirty_e_pl, dirty_t, fresh_playlists, maps);
    if (dirty_hs || !dirty_t.empty()) materialize_history(maps);
    materialize_links();
    materialize_analysis();
    for (const auto& key : dirty_g) {
      const Reg* r = st.find('G', key, "v");
      if (r && r->v.t == Val::Text) lib.set_setting(key, r->v.s);
    }
  }

  void materialize_tracks(const std::set<std::string>& fps, std::set<std::string>& created) {
    EditScope sync_scope("sync");  // field changes arriving from the other device are journalled as sync edits
    Maps maps = track_maps();
    std::unordered_map<std::string, std::vector<std::int64_t>> all_ids;
    {
      Stmt s(db, "SELECT fp, track_id FROM sync_track ORDER BY track_id");
      while (s.step()) all_ids[s.text(0)].push_back(s.i64(1));
    }
    for (const auto& fp : fps) {
      const Entity* e = st.entity('T', fp);
      if (!e) continue;
      auto& ids = all_ids[fp];
      if (!st.alive('T', fp)) {
        for (const auto id : ids) {
          lib.remove_track(id);  // to the trash (also drops its import_map rows)
          Stmt d(db, "DELETE FROM sync_track WHERE track_id = ?1");
          d.bind(1, id);
          d.run();
        }
        continue;
      }
      std::int64_t id = 0;
      const auto canon = maps.fp2id.find(fp);
      if (canon != maps.fp2id.end()) id = canon->second;
      const auto field = [&](const char* name) -> const Val* {
        const auto it = e->f.find(name);
        return it == e->f.end() ? nullptr : &it->second.v;
      };
      const bool existed = id != 0;
      if (!id) id = create_track_row(fp, e);
      if (!id) continue;
      if (!existed) created.insert(fp);
      const Library::FieldValues before = existed ? lib.edit_snapshot(id) : Library::FieldValues();
      std::string sql = "UPDATE tracks SET ";
      std::vector<const Val*> vals;
      for (const auto& f : kTrackFields) {
        const Val* v = field(f.name);
        if (!v) continue;
        sql += std::string(vals.empty() ? "" : ", ") + f.name + " = ?" + std::to_string(vals.size() + 1);
        vals.push_back(v);
      }
      if (!vals.empty()) {
        sql += " WHERE id = ?" + std::to_string(vals.size() + 1);
        Stmt u(db, sql.c_str());
        for (std::size_t i = 0; i < vals.size(); ++i) bind_opt(u, static_cast<int>(i + 1), *vals[i]);
        u.bind(static_cast<int>(vals.size() + 1), id);
        u.run();
        lib.edit_journal(id, before);
      }
      {
        const Val* g = field("grid");
        const Val* lg = field("lgrid");
        const bool lk = lib.grid_locked(id);  // already updated above: lock and grid arrive together
        std::string text;
        bool known = false;
        if (lk && lg && lg->t == Val::Text && !lg->s.empty()) {
          text = lg->s;
          known = true;
        } else if (lk && !lib.beatgrid(id).empty()) {
          known = false;  // locked here and nobody sent the locked grid (older folder): keep ours, the next capture sends it
        } else if (g) {
          text = g->t == Val::Text ? g->s : std::string();
          known = true;
        }
        if (known) {
          const auto want = decode_grid(text);
          if (encode_grid(lib.beatgrid(id)) != encode_grid(want)) lib.replace_beatgrid(id, want);
        }
      }
    }
  }

  static int grid_locked_index() {
    for (int k = 0; k < kNumTrackFields; ++k)
      if (std::string(kTrackFields[k].name) == "grid_locked") return k;
    return 0;
  }

  std::int64_t create_track_row(const std::string& fp, const Entity* e) {
    const auto text = [&](const char* k) {
      const auto it = e->f.find(k);
      return it != e->f.end() && it->second.v.t == Val::Text ? it->second.v.s : std::string();
    };
    std::string hint = cfg.trust_path_hints ? text("hint") : std::string();
    std::string rel = placeholder_rel(fp, text("file_name"));
    bool linked = false;
    std::error_code ec;
    if (!hint.empty() && fs::is_regular_file(fs::path(hint), ec) && compute_fp(hint) == fp) {
      Stmt chk(db, "SELECT 1 FROM tracks WHERE root_id = ?1 AND rel_path = ?2");
      chk.bind(1, kSystemRoot).bind(2, rel_of(hint));
      if (!chk.step()) {
        rel = rel_of(hint);
        linked = true;
      }
    }
    Stmt i(db, "INSERT INTO tracks(root_id, rel_path, date_added) VALUES (?1, ?2, 0)");
    i.bind(1, kSystemRoot).bind(2, rel);
    i.run();
    const std::int64_t id = db.last_insert_id();
    TC c;
    c.fp = fp;
    c.path = "/" + rel;
    c.missing = !linked;
    if (linked) c.mtime = mtime_of(c.path, c.size);
    save_track_cache(id, c);
    return id;
  }

  void materialize_cue(const std::string& eid, const Maps& maps) {
    const auto hash = eid.find('#');
    if (hash == std::string::npos) return;
    const std::string fp = eid.substr(0, hash), key = eid.substr(hash + 1);
    const auto t = maps.fp2id.find(fp);
    if (t == maps.fp2id.end() || !st.alive('T', fp) || key.empty()) return;
    const std::int64_t tid = t->second;
    const Entity* e = st.entity('C', eid);
    if (!e) return;
    const auto get = [&](const char* k) {
      const auto it = e->f.find(k);
      return it == e->f.end() ? Val::null() : it->second.v;
    };
    const Val kind = get("kind"), start = get("start_ms"), end = get("end_ms"), label = get("label"), color = get("color");
    std::int64_t row = 0;
    {
      std::string sql = "SELECT id FROM cues WHERE track_id = ?1 AND ";
      if (key[0] == 's') sql += "slot = ?2 AND kind IN ('hot', 'loop')";
      else sql += "slot IS NULL AND kind = ?2 AND abs(start_ms - ?3) < 0.0006";
      Stmt s(db, sql.c_str());
      s.bind(1, tid);
      if (key[0] == 's') {
        s.bind(2, static_cast<std::int64_t>(std::strtoll(key.c_str() + 1, nullptr, 10)));
      } else {
        s.bind(2, key[0] == 'l' ? "loop" : "memory").bind(3, std::strtod(key.c_str() + 2, nullptr));
      }
      if (s.step()) row = s.i64(0);
    }
    if (!st.alive('C', eid)) {
      std::vector<Cue> before = lib.cues(tid);
      if (row) {
        Stmt d(db, "DELETE FROM cues WHERE id = ?1");
        d.bind(1, row);
        d.run();
      }
      if (kind.t == Val::Text) {  // removed elsewhere before this library ever had it: remember that too
        Cue gone;
        gone.slot = key[0] == 's' ? static_cast<int>(std::strtol(key.c_str() + 1, nullptr, 10)) : -1;
        gone.start_ms = start.t == Val::Real ? start.d : key[0] == 's' ? 0.0 : std::strtod(key.c_str() + 2, nullptr);
        before.push_back(gone);
      }
      lib.note_removed_cues(tid, before);  // so importing the same file again does not bring it back
      return;
    }
    if (kind.t != Val::Text) return;  // the rest of this cue has not arrived yet
    const std::string k = kind.s;
    if (row) {
      const std::vector<Cue> before = lib.cues(tid);
      Stmt u(db, "UPDATE cues SET kind = ?1, start_ms = ?2, end_ms = ?3, label = ?4, color = ?5 WHERE id = ?6");
      u.bind(1, k);
      bind_opt(u, 2, start.t == Val::Null ? Val::real(0) : start);
      bind_opt(u, 3, end);
      bind_opt(u, 4, label);
      bind_opt(u, 5, color);
      u.bind(6, row);
      u.run();
      lib.note_removed_cues(tid, before);  // a moved cue: the old position stays removed, as for a move made here
    } else {
      Stmt i(db, "INSERT INTO cues(track_id, kind, slot, start_ms, end_ms, label, color) VALUES (?1,?2,?3,?4,?5,?6,?7)");
      i.bind(1, tid).bind(2, k);
      if (key[0] == 's') i.bind(3, static_cast<std::int64_t>(std::strtoll(key.c_str() + 1, nullptr, 10)));
      else i.bind_null(3);
      bind_opt(i, 4, start.t == Val::Null ? Val::real(std::strtod(key.c_str() + 2, nullptr)) : start);
      bind_opt(i, 5, end);
      bind_opt(i, 6, label);
      bind_opt(i, 7, color);
      i.run();
    }
  }

  void materialize_playlists(std::set<std::int64_t>& created) {
    EditScope sync_scope("sync");  // a playlist deleted on the other device goes to the trash here as a sync edit
    const Tree tree = build_tree(st);
    IdMap pm = load_map('P');
    struct Live {
      std::int64_t parent, pos;
      std::string name;
      bool folder;
    };
    std::unordered_map<std::int64_t, Live> live;
    {
      Stmt s(db, "SELECT id, coalesce(parent_id, 0), name, is_folder, position FROM playlists");
      while (s.step()) live[s.i64(0)] = {s.i64(1), s.i64(4), s.text(2), s.i64(3) != 0};
    }
    {  // deleted on the other device: to the playlist trash, outermost folders first so a folder takes its contents along
      std::vector<std::pair<int, std::int64_t>> doomed;  // (depth, local id)
      for (const auto& eid : tree.dead) {
        const auto it = pm.e2l.find(eid);
        if (it == pm.e2l.end()) continue;
        int depth = 0;
        for (std::int64_t p = it->second; live.count(p) && live[p].parent != 0 && depth < 1000; p = live[p].parent) ++depth;
        doomed.emplace_back(depth, it->second);
      }
      std::sort(doomed.begin(), doomed.end());
      for (const auto& [depth, id] : doomed) {
        (void)depth;
        if (live.count(id)) lib.delete_playlist(id);  // 0 and a no-op when a folder above it took it along
        live.erase(id);
      }
      for (auto it = doomed.empty() ? live.end() : live.begin(); it != live.end();) {  // what the folders took along
        Stmt e(db, "SELECT 1 FROM playlists WHERE id = ?1");
        e.bind(1, it->first);
        it = e.step() ? std::next(it) : live.erase(it);
      }
    }
    for (const auto& eid : tree.order) {
      const std::string peid = tree.parent.at(eid);
      std::int64_t parent = 0;
      if (!peid.empty()) parent = pm.e2l.count(peid) ? pm.e2l[peid] : 0;
      const std::string name = st.text('P', eid, "name");
      const Reg* fr = st.find('P', eid, "is_folder");
      const bool folder = fr && fr->v.t == Val::Int && fr->v.i != 0;
      const auto& sibs = tree.kids.at(peid);
      const std::int64_t pos = std::find(sibs.begin(), sibs.end(), eid) - sibs.begin();
      auto e2l = pm.e2l.find(eid);
      if (e2l == pm.e2l.end() || !live.count(e2l->second)) {
        Stmt i(db, "INSERT INTO playlists(parent_id, name, is_folder, position) VALUES (?1, ?2, ?3, ?4)");
        parent ? i.bind(1, parent) : i.bind_null(1);
        i.bind(2, name).bind(3, folder ? 1 : 0).bind(4, pos);
        i.run();
        const std::int64_t id = db.last_insert_id();
        map_put(pm, 'P', id, eid);
        live[id] = {parent, pos, name, folder};
        created.insert(id);
        continue;
      }
      const std::int64_t id = e2l->second;
      Live& l = live[id];
      if (l.parent != parent || l.name != name || l.folder != folder || l.pos != pos) {
        Stmt u(db, "UPDATE playlists SET parent_id = ?1, name = ?2, is_folder = ?3, position = ?4 WHERE id = ?5");
        parent ? u.bind(1, parent) : u.bind_null(1);
        u.bind(2, name).bind(3, folder ? 1 : 0).bind(4, pos).bind(5, id);
        u.run();
        l = {parent, pos, name, folder};
      }
    }
    db.exec("DELETE FROM sync_map WHERE kind = 'P' AND local_id NOT IN (SELECT id FROM playlists)");
  }

  void materialize_entries(const std::set<std::string>& dirty_pl, const std::set<std::string>& dirty_t,
                           const std::set<std::int64_t>& created, const Maps& maps) {
    const Tree tree = build_tree(st);
    IdMap pm = load_map('P');
    std::set<std::string> todo = dirty_pl;
    std::unordered_map<std::string, std::vector<std::string>> by_pl;
    for (const auto& [eid, e] : st.ent[State::idx('E')]) {
      (void)e;
      const std::string pl = st.text('E', eid, "pl");
      if (pl.empty()) continue;
      by_pl[pl].push_back(eid);
      if (!dirty_t.empty() && dirty_t.count(st.text('E', eid, "trk"))) todo.insert(pl);
    }
    for (const auto id : created)
      if (pm.l2e.count(id)) todo.insert(pm.l2e[id]);
    for (const auto& peid : todo) {
      const auto pl = pm.e2l.find(peid);
      if (pl == pm.e2l.end() || tree.dead.count(peid)) continue;
      struct Sh {
        std::string pos, eid;
        std::int64_t track;
      };
      std::vector<Sh> want;
      for (const auto& eid : by_pl[peid]) {
        if (!st.alive('E', eid)) continue;
        const std::string fp = st.text('E', eid, "trk");
        const auto t = maps.fp2id.find(fp);
        if (t == maps.fp2id.end() || !st.alive('T', fp)) continue;
        want.push_back({st.text('E', eid, "pos"), eid, t->second});
      }
      std::sort(want.begin(), want.end(), [](const Sh& a, const Sh& b) { return a.pos != b.pos ? a.pos < b.pos : a.eid < b.eid; });
      std::vector<std::int64_t> target, current = lib.playlist_track_ids(pl->second);
      for (const auto& w : want) target.push_back(w.track);
      for (const auto tid : current)  // rows that are not synced (no fingerprint yet) stay, at the end
        if (!maps.id2fp.count(tid)) target.push_back(tid);
      if (target != current) lib.set_playlist_tracks(pl->second, target);
    }
  }

  void materialize_history(const Maps& maps) {
    IdMap sm = load_map('S'), hm = load_map('H');
    bool played_changed = false;  // new rows or changed play times: the transition counts follow
    for (const auto& [eid, e] : st.ent[State::idx('S')]) {
      (void)e;
      if (sm.e2l.count(eid)) continue;
      const Reg* r = st.find('S', eid, "started");
      Stmt i(db, "INSERT INTO history_sessions(started_at) VALUES (?1)");
      i.bind(1, r && r->v.t == Val::Int ? r->v.i : 0);
      i.run();
      map_put(sm, 'S', db.last_insert_id(), eid);
    }
    for (const auto& [eid, e] : st.ent[State::idx('H')]) {
      (void)e;
      const Reg* pr = st.find('H', eid, "played");
      const std::int64_t played = pr && pr->v.t == Val::Int ? pr->v.i : 0;
      const auto have = hm.e2l.find(eid);
      if (have != hm.e2l.end()) {
        Stmt u(db, "UPDATE history SET played_ms = ?1 WHERE id = ?2 AND played_ms != ?1");
        u.bind(1, played).bind(2, have->second);
        u.run();
        const auto late = maps.fp2id.find(st.text('H', eid, "trk"));  // the play arrived before its track
        if (late != maps.fp2id.end()) {
          Stmt t(db, "UPDATE history SET track_id = ?1 WHERE id = ?2 AND track_id IS NULL");
          t.bind(1, late->second).bind(2, have->second);
          t.run();
        }
        continue;
      }
      const auto sess = sm.e2l.find(st.text('H', eid, "sess"));
      if (sess == sm.e2l.end()) continue;  // session not received yet; retried when it arrives
      const auto trk = maps.fp2id.find(st.text('H', eid, "trk"));
      const Reg* started = st.find('H', eid, "started");
      Stmt i(db, "INSERT INTO history(session_id, track_id, deck, started_at, played_ms) VALUES (?1,?2,?3,?4,?5)");
      i.bind(1, sess->second);
      trk == maps.fp2id.end() ? i.bind_null(2) : i.bind(2, trk->second);
      i.bind(3, st.text('H', eid, "deck")).bind(4, started && started->v.t == Val::Int ? started->v.i : 0).bind(5, played);
      i.run();
      map_put(hm, 'H', db.last_insert_id(), eid);
      played_changed = true;
    }
    // Which track follows which comes from the history, so plays that arrive through sync count for the suggestions too.
    // The rebuild is idempotent and keeps saved transitions and notes.
    if (played_changed) lib.rebuild_transitions();
  }

  // ---- public operations ------------------------------------------------------------------------------------------
  bool check_folder(SyncResult& r) {
    std::error_code ec;
    if (cfg.folder.empty() || !fs::is_directory(fs::path(cfg.folder), ec)) {
      r.error = "sync folder is not available: " + cfg.folder;
      return false;
    }
    fs::create_directories(root_dir(), ec);
    if (ec) {
      r.error = "cannot create " + root_dir().string() + ": " + ec.message();
      return false;
    }
    return true;
  }

  template <typename Fn>
  SyncResult guarded(Fn fn, bool needs_folder = true) {
    SyncResult r;
    try {
      if (!init_error.empty()) {
        r.error = init_error;
      } else if (needs_folder && !check_folder(r)) {
      } else {
        fn(r);
        r.ok = true;
      }
    } catch (const Crash& c) {
      r.error = std::string("simulated crash at ") + c.stage;
    } catch (const std::exception& e) {
      r.error = e.what();
    } catch (...) {
      r.error = "unknown error";
    }
    if (!r.ok) {
      DH_LOG(Warn, "sync: %s", r.error.c_str());
      try {
        reload();
      } catch (...) {
      }
    }
    last_error = r.error;
    try {
      r.tracks_missing = count_missing();
    } catch (...) {
    }
    return r;
  }

  int count_missing() {
    Stmt s(db, "SELECT count(*) FROM sync_track s JOIN tracks t ON t.id = s.track_id WHERE s.missing = 1");
    return s.step() ? static_cast<int>(s.i64(0)) : 0;
  }

  void cycle(SyncResult& r) {
    run_capture(r);
    fault("capture.done");
    const std::string mode = prepare_encryption();
    recover_own(r);
    if (!mode.empty()) {  // encryption turned on, off or re-keyed: replace every file this device has written
      if (own_file_count() > 0) write_snapshot(r);
      else write_pending(r);
      commit_mode(mode);
    } else {
      write_pending(r);
      if (cfg.compact_after_files > 0 && own_file_count() > cfg.compact_after_files) write_snapshot(r);
    }
    std::vector<Incoming> in;
    std::unordered_set<std::string> present;
    read_remote(in, present, r);
    last_sync = now();
    apply(in, present, r);
    r.links_pending = links_pending_n;
    r.analysis_applied = analysis_applied_n;
  }

  SyncResult sync_once() {
    return guarded([&](SyncResult& r) { cycle(r); });
  }

  SyncResult capture_only() {
    return guarded([&](SyncResult& r) { run_capture(r); }, false);
  }

  SyncResult compact() {
    return guarded([&](SyncResult& r) {
      run_capture(r);
      const std::string mode = prepare_encryption();
      recover_own(r);
      write_snapshot(r);
      if (!mode.empty()) commit_mode(mode);
    });
  }

  void write_snapshot(SyncResult& r) {
      write_pending(r);
      prune_tombstones(r);
      const fs::path dir = own_dir();
      next_seq = std::max(next_seq, scan_max_seq(dir) + 1);
      FileHeader h;
      h.device_id = dev;
      h.device_name = dev_name;
      h.seq = next_seq;
      h.created_ms = now();
      h.kind = kFileSnapshot;
      FileWriter w(h, sealer.key.empty() ? nullptr : &sealer);
      for (const auto& ents : st.ent)
        for (const auto& [eid, e] : ents)
          for (const auto& [field, reg] : e.f)
            if (reg.st.dev == dev) {
              RegRec rec;
              rec.kind = kKinds[&ents - st.ent];
              rec.eid = eid;
              rec.field = field;
              rec.st = reg.st;
              rec.v = reg.v;
              w.add(rec);
            }
      const std::uint64_t snap_seq = next_seq;
      r.records_written += static_cast<int>(w.count());
      write_file(dir / file_name_for(snap_seq, true), w);
      ++next_seq;
      ++r.files_written;
      fault("compact.snapshot");
      Transaction tx(db);
      save_meta();
      tx.commit();
      std::error_code ec;
      for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::uint64_t seq;
        bool snap;
        if (parse_name(it->path().filename().string(), seq, snap) && seq < snap_seq) {
          std::error_code e2;
          fs::remove(it->path(), e2);
        }
      }
  }

  // ---- linked mix points ---------------------------------------------------------------------------------------------
  // Entity kind L, id <device>:<counter>. Fields: _del, from / to (track fingerprints), from_ms, to_ms, beats, type,
  // label, created. The two ends name tracks by fingerprint, so a link whose track is not in this library yet simply
  // stays in the merged state ("pending") and is written into the library by the first pass after the track exists.
  struct LinkRow {
    std::int64_t from = 0, to = 0;
    double from_ms = 0, to_ms = 0;
    Val beats, type, label, created;
  };

  static double real_of(const Val& v) { return v.t == Val::Real ? v.d : v.t == Val::Int ? static_cast<double>(v.i) : 0.0; }

  std::map<std::int64_t, LinkRow> load_link_rows() {
    std::map<std::int64_t, LinkRow> rows;
    Stmt s(db, "SELECT id, from_track, from_ms, to_track, to_ms, transition_beats, transition_type, label, created_at FROM mix_links");
    while (s.step()) {
      LinkRow r;
      r.from = s.i64(1);
      r.from_ms = s.f64(2);
      r.to = s.i64(3);
      r.to_ms = s.f64(4);
      r.beats = read_val(s, 5, Val::Real);
      r.type = read_val(s, 6, Val::Text);
      r.label = read_val(s, 7, Val::Text);
      r.created = read_val(s, 8, Val::Int);
      rows[s.i64(0)] = std::move(r);
    }
    return rows;
  }

  void capture_links(const Maps& maps) {
    if (!cfg.sync_mix_links) return;
    IdMap lm = load_map('L');
    const auto rows = load_link_rows();
    for (const auto& [id, r] : rows) {
      const auto fa = maps.id2fp.find(r.from), fb = maps.id2fp.find(r.to);
      auto known = lm.l2e.find(id);
      if (known == lm.l2e.end()) {
        if (fa == maps.id2fp.end() || fb == maps.id2fp.end()) continue;  // an end has no identity yet: next time
        map_put(lm, 'L', id, new_eid());
        known = lm.l2e.find(id);
      }
      const std::string& eid = known->second;
      if (st.entity('L', eid) && !st.alive('L', eid)) continue;  // deleted elsewhere; the apply step removes the row
      if (fa != maps.id2fp.end()) put('L', eid, "from", Val::text(fa->second));
      if (fb != maps.id2fp.end()) put('L', eid, "to", Val::text(fb->second));
      put('L', eid, "from_ms", Val::real(r.from_ms));
      put('L', eid, "to_ms", Val::real(r.to_ms));
      put('L', eid, "beats", r.beats);
      put('L', eid, "type", r.type);
      put('L', eid, "label", r.label);
      put('L', eid, "created", r.created);
    }
    std::vector<std::int64_t> gone;
    for (const auto& [id, eid] : lm.l2e) {
      if (rows.count(id)) continue;
      gone.push_back(id);
      if (st.alive('L', eid)) put('L', eid, "_del", Val::integer(1));
    }
    for (const auto id : gone) map_drop(lm, 'L', id);
  }

  void materialize_links() {
    links_pending_n = 0;
    const int k = State::idx('L');
    if (!cfg.sync_mix_links || st.ent[k].empty()) return;
    const Maps maps = track_maps();
    IdMap lm = load_map('L');
    auto rows = load_link_rows();
    for (const auto& [eid, e] : st.ent[k]) {
      const auto mapped = lm.e2l.find(eid);
      if (!st.alive('L', eid)) {
        if (mapped != lm.e2l.end()) {
          Stmt d(db, "DELETE FROM mix_links WHERE id = ?1");
          d.bind(1, mapped->second);
          d.run();
          rows.erase(mapped->second);
          map_drop(lm, 'L', mapped->second);
        }
        continue;
      }
      const std::string fa = st.text('L', eid, "from"), fb = st.text('L', eid, "to");
      if (fa.empty() || fb.empty()) continue;
      const auto ia = maps.fp2id.find(fa), ib = maps.fp2id.find(fb);
      if (ia == maps.fp2id.end() || ib == maps.fp2id.end() || !st.alive('T', fa) || !st.alive('T', fb)) {
        ++links_pending_n;
        continue;
      }
      if (ia->second == ib->second) continue;
      const auto get = [&](const char* f) {
        const auto it = e.f.find(f);
        return it == e.f.end() ? Val::null() : it->second.v;
      };
      LinkRow want;
      want.from = ia->second;
      want.to = ib->second;
      want.from_ms = real_of(get("from_ms"));
      want.to_ms = real_of(get("to_ms"));
      if (want.from_ms < 0 || want.to_ms < 0) continue;
      want.beats = get("beats");
      want.type = get("type");
      want.label = get("label");
      want.created = get("created");
      const auto write = [&](std::int64_t id) {
        Stmt u(db, "UPDATE mix_links SET from_track = ?1, to_track = ?2, from_ms = ?3, to_ms = ?4, transition_beats = ?5,"
                   " transition_type = ?6, label = ?7 WHERE id = ?8");
        u.bind(1, want.from).bind(2, want.to).bind(3, want.from_ms).bind(4, want.to_ms);
        bind_opt(u, 5, want.beats.empty() ? Val::null() : want.beats);
        bind_opt(u, 6, want.type.empty() ? Val::null() : want.type);
        u.bind(7, std::string_view(want.label.t == Val::Text ? want.label.s : std::string()));
        u.bind(8, id);
        u.run();
        rows[id] = want;
      };
      const auto same_row = [&](const LinkRow& r) {
        return r.from == want.from && r.to == want.to && r.from_ms == want.from_ms && r.to_ms == want.to_ms &&
               same(r.beats, want.beats) && same(r.type, want.type) && same(r.label, want.label);
      };
      if (mapped != lm.e2l.end()) {
        const auto row = rows.find(mapped->second);
        if (row != rows.end() && !same_row(row->second)) write(mapped->second);
        continue;
      }
      // Not mapped yet. The same link may have been made on both devices: one row, owned by the lower id.
      std::int64_t twin = 0;
      for (const auto& [id, r] : rows)
        if (r.from == want.from && r.to == want.to && std::abs(r.from_ms - want.from_ms) <= 1.0 &&
            std::abs(r.to_ms - want.to_ms) <= 1.0) {
          twin = id;
          break;
        }
      if (twin) {
        const auto owner = lm.l2e.find(twin);
        if (owner != lm.l2e.end() && st.alive('L', owner->second)) {
          if (eid < owner->second) {  // this one is the survivor; the other id is retired
            const std::string loser = owner->second;
            map_put(lm, 'L', twin, eid);
            put('L', loser, "_del", Val::integer(1));
            if (!same_row(rows[twin])) write(twin);
          }
          continue;
        }
        map_put(lm, 'L', twin, eid);
        if (!same_row(rows[twin])) write(twin);
        continue;
      }
      Stmt i(db, "INSERT INTO mix_links(from_track, from_ms, to_track, to_ms, transition_beats, transition_type, label, created_at)"
                 " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
      i.bind(1, want.from).bind(2, want.from_ms).bind(3, want.to).bind(4, want.to_ms);
      bind_opt(i, 5, want.beats.empty() ? Val::null() : want.beats);
      bind_opt(i, 6, want.type.empty() ? Val::null() : want.type);
      i.bind(7, std::string_view(want.label.t == Val::Text ? want.label.s : std::string()));
      i.bind(8, want.created.t == Val::Int ? want.created.i : static_cast<std::int64_t>(0));
      i.run();
      const std::int64_t id = db.last_insert_id();
      rows[id] = want;
      map_put(lm, 'L', id, eid);
    }
  }

  // ---- analysis data ---------------------------------------------------------------------------------------------------
  // Entity kind A, id = track fingerprint. Fields phr (phrases), voc (vocal regions) and cue (analysis cue points), each
  // text starting "v<N>\n" with the algorithm version. sync_ana remembers, per track and part, the hash of the text this
  // device last wrote or applied, so a device never re-sends what it just received and never sends an older version
  // over a newer one.
  using AnaMap = std::map<std::pair<std::string, std::string>, std::string>;
  static std::string text_hash(const std::string& s) {
    Hash128 h;
    h.add(s.data(), s.size());
    return h.hex();
  }
  AnaMap ana_load() {
    AnaMap m;
    Stmt s(db, "SELECT fp, comp, h FROM sync_ana");
    while (s.step()) m[{s.text(0), s.text(1)}] = s.text(2);
    return m;
  }
  void ana_set(AnaMap& m, const std::string& fp, const std::string& comp, const std::string& h) {
    Stmt s(db, "INSERT OR REPLACE INTO sync_ana(fp, comp, h) VALUES (?1, ?2, ?3)");
    s.bind(1, fp).bind(2, comp).bind(3, h);
    s.run();
    m[{fp, comp}] = h;
  }
  struct AnaLocal {
    std::string text;
    int ver = -1;
  };
  AnaLocal ana_local(std::int64_t id, const std::string& comp) {
    if (comp == "phr") {
      const auto p = lib.phrases(id);
      return p ? AnaLocal{encode_phrases(*p), p->version} : AnaLocal{};
    }
    if (comp == "voc") {
      const auto v = lib.vocals(id);
      return v ? AnaLocal{encode_vocals(*v), v->version} : AnaLocal{};
    }
    const TrackCues tc = lib.track_cues(id);
    CueTimes c{tc.load_cue_ms, tc.first_sound_ms, tc.last_sound_ms};
    return c.any() ? AnaLocal{encode_cues(c), 1} : AnaLocal{};
  }
  static const std::vector<std::string>& ana_parts() {
    static const std::vector<std::string> p = {"phr", "voc", "cue"};
    return p;
  }

  void capture_analysis(const Maps& maps) {
    if (!cfg.sync_analysis) return;
    std::unordered_set<std::int64_t> has_phr, has_voc, has_cue;
    for (const auto id : lib.tracks_with_phrases()) has_phr.insert(id);
    for (const auto id : lib.tracks_with_vocals()) has_voc.insert(id);
    {
      Stmt s(db, "SELECT id FROM tracks WHERE load_cue_ms IS NOT NULL OR first_sound_ms IS NOT NULL OR last_sound_ms IS NOT NULL");
      while (s.step()) has_cue.insert(s.i64(0));
    }
    AnaMap applied = ana_load();
    for (const auto& [fp, id] : maps.fp2id) {
      if (!st.alive('T', fp)) continue;
      for (const auto& comp : ana_parts()) {
        if (!(comp == "phr" ? has_phr : comp == "voc" ? has_voc : has_cue).count(id)) continue;
        const AnaLocal l = ana_local(id, comp);
        if (l.text.empty()) continue;
        const std::string reg = st.text('A', fp, comp), h = text_hash(l.text);
        if (l.text == reg) {
          if (applied[{fp, comp}] != h) ana_set(applied, fp, comp, h);
          continue;
        }
        const int rver = encoded_version(reg);
        // Send when nothing is stored yet, when ours is a newer version, or (same version) when it changed here.
        if (reg.empty() || l.ver > rver || (l.ver == rver && applied[{fp, comp}] != h)) {
          put('A', fp, comp, Val::text(l.text));
          ana_set(applied, fp, comp, h);
        }
      }
    }
  }

  void materialize_analysis() {
    analysis_applied_n = 0;
    const int k = State::idx('A');
    if (!cfg.sync_analysis || st.ent[k].empty()) return;
    const Maps maps = track_maps();
    AnaMap applied = ana_load();
    for (const auto& [fp, e] : st.ent[k]) {
      const auto id = maps.fp2id.find(fp);
      if (id == maps.fp2id.end() || !st.alive('T', fp)) continue;
      for (const auto& comp : ana_parts()) {
        const std::string reg = st.text('A', fp, comp);
        if (reg.empty()) continue;
        const std::string h = text_hash(reg);
        if (applied[{fp, comp}] == h) continue;
        const AnaLocal l = ana_local(id->second, comp);
        if (l.text == reg) {
          ana_set(applied, fp, comp, h);
          continue;
        }
        const int rver = encoded_version(reg);
        if (rver < 0 || rver < l.ver) continue;  // ours is newer: the next capture sends it
        if (comp == "phr") {
          // Bars and sections belong to the grid they were measured on: a locked, different grid keeps its own.
          const std::string grid = st.text('T', fp, "grid");
          if (!l.text.empty() && !grid.empty() && encode_grid(lib.beatgrid(id->second)) != grid) {
            Stmt lk(db, "SELECT grid_locked FROM tracks WHERE id = ?1");
            lk.bind(1, id->second);
            if (lk.step() && lk.i64(0)) continue;
          }
          StoredPhrases p;
          if (!decode_phrases(reg, p)) continue;
          lib.set_phrases(id->second, p);
        } else if (comp == "voc") {
          StoredVocals v;
          if (!decode_vocals(reg, v)) continue;
          lib.set_vocals(id->second, v);
        } else {
          CueTimes c;
          if (!decode_cues(reg, c)) continue;
          lib.set_analysis_cues(id->second, c.load_cue_ms, c.first_sound_ms);
          lib.set_last_sound_ms(id->second, c.last_sound_ms);
        }
        ana_set(applied, fp, comp, h);
        ++analysis_applied_n;
      }
    }
  }

  // ---- audio files -------------------------------------------------------------------------------------------------------
  // The store lives next to v1/ (not inside it, where every directory is a device): DeckHandSync/audio/<xx>/<hash>.dhau.
  // The link from a track to its object is the track register "audio" = "<hash>:<size>", written by the device that
  // published it; other devices find the object by that name, so the register is encrypted with everything else.
  fs::path audio_root() const { return fs::path(cfg.folder) / "DeckHandSync" / "audio"; }

  static std::string safe_file_name(const std::string& name) {
    std::string n;
    for (const char c : name) {
      const unsigned char u = static_cast<unsigned char>(c);
      n.push_back(u < 32 || std::string("<>:\"/\\|?*").find(c) != std::string::npos ? '_' : c);
    }
    while (!n.empty() && (n.back() == '.' || n.back() == ' ')) n.pop_back();
    while (!n.empty() && n.front() == '.') n.erase(n.begin());
    return n.empty() ? std::string("track") : n;
  }

  static std::uint64_t fp_size(const std::string& fp) {
    const auto a = fp.find('-'), b = fp.find('-', a == std::string::npos ? 0 : a + 1);
    if (a == std::string::npos || b == std::string::npos) return 0;
    return std::strtoull(fp.substr(a + 1, b - a - 1).c_str(), nullptr, 16);
  }

  std::uint64_t store_size_bytes() const {
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(audio_root(), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      std::error_code e2;
      if (!it->is_regular_file(e2) || it->path().extension() != ".dhau") continue;
      const auto n = it->file_size(e2);
      if (!e2) total += static_cast<std::uint64_t>(n);
    }
    return total;
  }

  void remove_own_audio_temps() {
    std::error_code ec;
    std::vector<fs::path> old;
    for (fs::recursive_directory_iterator it(audio_root(), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      const std::string n = it->path().filename().string();
      if (n.size() > 1 && n[0] == '.' && n.size() > dev.size() + 4 && n.compare(n.size() - dev.size() - 4, dev.size() + 4, dev + ".tmp") == 0)
        old.push_back(it->path());
    }
    for (const auto& p : old) fs::remove(p, ec);
  }

  // Tracks of the chosen playlists (folders count with everything inside): id, fingerprint, path, missing.
  struct AudioSrc {
    std::int64_t id = 0;
    std::string fp, path;
    bool missing = false;
  };
  std::vector<AudioSrc> audio_sources() {
    std::set<std::int64_t> pls(cfg.audio_playlists.begin(), cfg.audio_playlists.end());
    std::vector<std::int64_t> queue(pls.begin(), pls.end());
    for (std::size_t i = 0; i < queue.size(); ++i) {
      Stmt s(db, "SELECT id FROM playlists WHERE parent_id = ?1");
      s.bind(1, queue[i]);
      while (s.step())
        if (pls.insert(s.i64(0)).second) queue.push_back(s.i64(0));
    }
    std::set<std::int64_t> ids;
    for (const auto pl : pls) {
      Stmt s(db, "SELECT track_id FROM playlist_tracks WHERE playlist_id = ?1");
      s.bind(1, pl);
      while (s.step()) ids.insert(s.i64(0));
    }
    std::vector<AudioSrc> out;
    Stmt s(db, "SELECT s.fp, s.path, s.missing FROM sync_track s JOIN tracks t ON t.id = s.track_id WHERE s.track_id = ?1");
    for (const auto id : ids) {
      s.bind(1, id);
      if (s.step()) out.push_back({id, s.text(0), s.text(1), s.i64(2) != 0});
      s.reset();
    }
    return out;
  }

  static bool parse_audio_reg(const std::string& v, std::string& hash, std::uint64_t& size) {
    const auto c = v.find(':');
    if (c != 32 || v.size() < 34) return false;
    hash = v.substr(0, 32);
    for (const char ch : hash)
      if (!std::isxdigit(static_cast<unsigned char>(ch))) return false;
    size = std::strtoull(v.c_str() + c + 1, nullptr, 10);
    return true;
  }

  AudioReport sync_audio() {
    AudioReport rep;
    bool published = false;
    try {
      if (!init_error.empty()) throw std::runtime_error(init_error);
      std::error_code ec;
      if (cfg.folder.empty() || !fs::is_directory(fs::path(cfg.folder), ec)) throw std::runtime_error("sync folder is not available: " + cfg.folder);
      const bool encrypt = !cfg.passphrase.empty() && !cfg.allow_unencrypted_audio;
      if (encrypt && !crypto_available())
        throw std::runtime_error("audio would be stored unencrypted: this build cannot encrypt it. Turn on \"allow unencrypted audio\" or remove the sync passphrase");
      Sealer seal_audio;
      if (encrypt) {
        const std::string salt = from_hex(meta_get("enc_salt"));
        const std::string* key = salt.empty() ? nullptr : key_for(salt);
        if (!key) throw std::runtime_error("run a normal sync first: this device has not set up the folder's encryption yet");
        seal_audio = {*key, salt};
      }
      if (!cfg.audio_playlists.empty() || !cfg.music_folder.empty()) {
        fs::create_directories(audio_root(), ec);
        if (ec) throw std::runtime_error("cannot create " + audio_root().string() + ": " + ec.message());
      }
      {
        SyncResult tmp;
        run_capture(tmp);  // fresh identities for what is on disk now
      }
      remove_own_audio_temps();
      rep.store_bytes = store_size_bytes();

      // -- publish
      if (!cfg.audio_playlists.empty()) {
        struct Pub {
          std::string fp, value;
        };
        std::vector<Pub> regs;
        std::set<std::string> done_fps;
        for (const auto& src : audio_sources()) {
          if (!done_fps.insert(src.fp).second) continue;
          std::string hash;
          std::uint64_t size = 0;
          const std::string have = st.text('T', src.fp, "audio");
          if (!have.empty() && parse_audio_reg(have, hash, size) && audio_object_size(audio_object_path(audio_root(), hash)) > 0) {
            ++rep.already_stored;
            continue;
          }
          std::error_code e1;
          if (src.missing || !st.alive('T', src.fp) || !fs::is_regular_file(fs::path(src.path), e1)) {
            ++rep.skipped;
            continue;
          }
          hash = hash_whole_file(fs::path(src.path), size);
          if (hash.empty()) {
            ++rep.skipped;
            continue;
          }
          const std::string value = hash + ":" + std::to_string(size);
          if (audio_object_size(audio_object_path(audio_root(), hash)) > 0) {  // same audio already stored (another track or device)
            ++rep.already_stored;
            regs.push_back({src.fp, value});
            continue;
          }
          const std::uint64_t cost = size + (encrypt ? (size / kAudioChunk + 1) * 28 + 32 : 16);
          if (cfg.audio_budget_bytes && rep.store_bytes + cost > cfg.audio_budget_bytes) {
            ++rep.waiting_budget;
            continue;
          }
          std::string err;
          const PutResult pr = audio_put(audio_root(), fs::path(src.path), hash, size, encrypt ? &seal_audio : nullptr, dev, err);
          if (pr == PutResult::Ok) {
            ++rep.exported;
            rep.exported_bytes += size;
            rep.store_bytes += audio_object_size(audio_object_path(audio_root(), hash));
            regs.push_back({src.fp, value});
          } else if (pr == PutResult::SourceChanged) {
            ++rep.skipped;
            rep.warnings.push_back(base_name(src.path) + ": the file changed while it was copied; it will be tried again");
          } else {
            ++rep.skipped;
            rep.warnings.push_back(base_name(src.path) + ": " + err);
          }
        }
        if (!regs.empty()) {
          Transaction tx(db);
          changes = 0;
          for (const auto& r : regs) put('T', r.fp, "audio", Val::text(r.value));
          flush_regs();
          save_meta();
          tx.commit();
          published = changes > 0;
        }
      }

      // -- fetch
      if (!cfg.music_folder.empty()) import_audio(rep, encrypt);
    } catch (const std::exception& e) {
      rep.error = e.what();
      rep.ok = false;
      return rep;
    }
    rep.ok = true;
    bool fresh = false, fresh_ok = false;
    SyncResult pub;
    if (published) {  // send the new "audio" registers now rather than at the next regular sync
      pub = guarded([&](SyncResult& r) { cycle(r); });
      fresh = true;
      fresh_ok = pub.ok;
      if (!pub.ok) rep.warnings.push_back("could not publish the audio list yet: " + pub.error);
    }
    if (cfg.audio_cleanup_grace_ms >= 0) {
      try {
        std::error_code ec;
        if (fs::is_directory(audio_root(), ec)) {
          // The decision needs every device's latest records, read completely, so read them now.
          if (!fresh) {
            pub = guarded([&](SyncResult& r) { cycle(r); });
            fresh_ok = pub.ok;
          }
          if (fresh_ok && pub.files_corrupt == 0 && pub.files_skipped == 0) cleanup_audio(rep);
          else rep.warnings.push_back("audio clean-up skipped: the other devices' records could not all be read");
        }
      } catch (const std::exception& e) {
        rep.warnings.push_back(std::string("audio clean-up stopped: ") + e.what());
      }
    }
    return rep;
  }

  // ---- audio clean-up ----------------------------------------------------------------------------------------------------
  // An object is referenced when a live track with an "audio" register naming it is in a live playlist (any device's, as
  // merged). The first device to find an object unreferenced writes DeckHandSync/audio/unref/<hash> (the time, ms); any device
  // that finds it referenced again removes that file. An object is deleted only when the file is older than the grace
  // period, the object is still unreferenced after a complete read of every device's records, and the file still says so
  // just before the delete. The delete is a rename to a name of our own followed by a remove, so a crash leaves a leftover
  // that the next call removes, and another device sees the whole object or none. A device that referenced the audio in the
  // meantime without having synced yet republishes it from its own copy (the track's file is then still on that device).
  static bool read_stamp(const fs::path& p, std::int64_t& ms) {
    std::ifstream in(p, std::ios::binary);
    std::string t;
    if (!in || !std::getline(in, t) || t.empty()) return false;
    char* end = nullptr;
    ms = std::strtoll(t.c_str(), &end, 10);
    return end && end != t.c_str();
  }

  void cleanup_audio(AudioReport& rep) {
    std::set<std::string> referenced;
    {
      Tree tree = build_tree(st);
      for (const auto& [eid, e] : st.ent[State::idx('E')]) {
        (void)e;
        if (!st.alive('E', eid) || tree.dead.count(st.text('E', eid, "pl"))) continue;
        const std::string fp = st.text('E', eid, "trk");
        std::string hash;
        std::uint64_t size = 0;
        if (st.entity('T', fp) && st.alive('T', fp) && parse_audio_reg(st.text('T', fp, "audio"), hash, size)) referenced.insert(hash);
      }
    }
    // Hashes of the stored objects (leftover temporary names start with '.').
    std::vector<std::pair<std::string, fs::path>> objs;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(audio_root(), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      std::error_code e2;
      if (!it->is_regular_file(e2) || it->path().extension() != ".dhau") continue;
      const std::string stem = it->path().stem().string();
      if (stem.size() == 32 && stem[0] != '.') objs.emplace_back(stem, it->path());
    }
    const fs::path marks = audio_root() / "unref";
    fs::create_directories(marks, ec);
    const std::int64_t t = now();
    std::set<std::string> have;
    for (const auto& [hash, path] : objs) {
      have.insert(hash);
      const fs::path mark = marks / hash;
      std::int64_t since = 0;
      const bool marked = read_stamp(mark, since);
      if (referenced.count(hash)) {
        if (fs::exists(mark, ec)) fs::remove(mark, ec);
        continue;
      }
      if (!marked) {
        const fs::path tmp = marks / ("." + hash + "." + dev + ".tmp");
        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
          out << t << "\n";
        }
        fs::rename(tmp, mark, ec);
        if (ec) {
          fs::remove(tmp, ec);
          continue;
        }
        since = t;
      }
      if (since > t) since = t;  // a clock set ahead never shortens the wait
      if (t - since < cfg.audio_cleanup_grace_ms) {
        ++rep.cleanup_pending;
        continue;
      }
      std::int64_t again = 0;
      if (!read_stamp(mark, again) || again != since) {  // changed under us: decide at the next call
        ++rep.cleanup_pending;
        continue;
      }
      const std::uint64_t bytes = audio_object_size(path);
      const fs::path gone = path.parent_path() / ("." + hash + "." + dev + ".tmp");
      fs::rename(path, gone, ec);
      if (ec) continue;
      fs::remove(gone, ec);
      fs::remove(mark, ec);
      ++rep.removed;
      rep.freed_bytes += bytes;
      rep.store_bytes = rep.store_bytes >= bytes ? rep.store_bytes - bytes : 0;
    }
    // Marks of objects that are gone (removed by another device) and our own cut-off mark files.
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(marks, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string n = it->path().filename().string();
      if (n.size() > 1 && n[0] == '.' && n.size() > dev.size() + 4 && n.compare(n.size() - dev.size() - 4, dev.size() + 4, dev + ".tmp") == 0) stale.push_back(it->path());
      else if (n.size() == 32 && !have.count(n)) stale.push_back(it->path());
    }
    for (const auto& p : stale) fs::remove(p, ec);
  }

  void import_audio(AudioReport& rep, bool require_encrypted) {
    std::error_code ec;
    const fs::path music(cfg.music_folder);
    fs::create_directories(music, ec);
    if (ec) throw std::runtime_error("cannot create " + cfg.music_folder + ": " + ec.message());
    for (fs::directory_iterator it(music, ec), end; !ec && it != end; it.increment(ec)) {  // our own cut-off copies
      const std::string n = it->path().filename().string();
      std::error_code e2;
      if (n.rfind(".dhimport-", 0) == 0) fs::remove(it->path(), e2);
    }
    struct Want {
      std::int64_t id;
      std::string fp, hash;
      std::uint64_t size;
    };
    std::vector<Want> wants;
    {
      Stmt s(db, "SELECT s.track_id, s.fp FROM sync_track s JOIN tracks t ON t.id = s.track_id WHERE s.missing = 1 ORDER BY s.track_id");
      std::set<std::string> seen;
      while (s.step()) {
        const std::string fp = s.text(1);
        std::string hash;
        std::uint64_t size = 0;
        if (!st.alive('T', fp) || !parse_audio_reg(st.text('T', fp, "audio"), hash, size) || !seen.insert(fp).second) continue;
        wants.push_back({s.i64(0), fp, hash, size});
      }
    }
    if (wants.empty()) return;
    // Files already in the music folder, by size, so a track whose file is there under another name is relinked.
    std::unordered_map<std::uint64_t, std::vector<fs::path>> by_size;
    for (fs::recursive_directory_iterator it(music, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
      std::error_code e2;
      if (!it->is_regular_file(e2)) continue;
      const auto n = it->file_size(e2);
      if (!e2) by_size[static_cast<std::uint64_t>(n)].push_back(it->path());
    }
    const KeyFor keyfor = [this](const std::string& salt) { return key_for(salt); };
    Transaction tx(db);
    for (const auto& w : wants) {
      // 1. Already here under some name.
      bool linked = false;
      const auto cand = by_size.find(fp_size(w.fp));
      if (cand != by_size.end())
        for (const auto& p : cand->second)
          if (compute_fp(p.string()) == w.fp && link_track(w.id, w.fp, p.string())) {
            ++rep.relinked;
            linked = true;
            break;
          }
      if (linked) continue;
      // 2. Fetch from the store.
      if (cfg.audio_import_budget_bytes && rep.imported_bytes + w.size > cfg.audio_import_budget_bytes) {
        ++rep.waiting_budget;
        continue;
      }
      const fs::path obj = audio_object_path(audio_root(), w.hash);
      const fs::path part = music / (".dhimport-" + w.hash + ".part");
      std::string err;
      const GetResult g = audio_get(obj, w.hash, w.size, keyfor, require_encrypted, part, err);
      if (g == GetResult::Missing || (g == GetResult::Corrupt && err == "object is cut off")) {
        ++rep.waiting_files;
        continue;
      }
      if (g != GetResult::Ok) {
        ++rep.failed;
        rep.warnings.push_back(st.text('T', w.fp, "file_name") + ": " +
                               (g == GetResult::PlainRefused ? std::string("stored unencrypted while this folder is encrypted; not used")
                                : g == GetResult::Locked ? std::string("cannot be opened with this passphrase")
                                                         : err));
        continue;
      }
      // 3. Name it without ever overwriting a different file.
      const std::string base = safe_file_name(st.text('T', w.fp, "file_name"));
      const fs::path bp(base);
      fs::path dest = music / base;
      for (int n = 0;; ++n) {
        std::error_code e2;
        if (!fs::exists(dest, e2)) break;
        if (compute_fp(dest.string()) == w.fp) break;  // the same audio is already there under this exact name
        dest = music / (bp.stem().string() + " (" + w.hash.substr(0, 8) + (n ? "-" + std::to_string(n) : std::string()) + ")" + bp.extension().string());
      }
      std::error_code e3;
      const bool existed = fs::exists(dest, e3);
      if (!existed) {
        fs::rename(part, dest, e3);
        if (e3) {
          ++rep.failed;
          rep.warnings.push_back(base + ": cannot move the copy into place: " + e3.message());
          fs::remove(part, e3);
          continue;
        }
      } else {
        fs::remove(part, e3);
      }
      // The bytes were checked against the stored object's own hash. They need not match the track's name, which stays
      // the same when a file is retagged before it was uploaded.
      if (!link_track(w.id, w.fp, dest.string())) {
        ++rep.failed;
        rep.warnings.push_back(base + ": the copied file does not match its track");
        continue;
      }
      if (existed) {
        ++rep.relinked;
      } else {
        ++rep.imported;
        rep.imported_bytes += w.size;
      }
    }
    tx.commit();
  }

  int relink_missing(const std::vector<std::string>& dirs) {
    int linked = 0;
    try {
      if (!init_error.empty()) return 0;
      std::unordered_map<std::int64_t, std::unordered_map<std::string, std::int64_t>> by_size;  // size -> fp -> track
      {
        Stmt s(db, "SELECT s.track_id, s.fp FROM sync_track s JOIN tracks t ON t.id = s.track_id WHERE s.missing = 1");
        while (s.step()) {
          const std::string fp = s.text(1);
          const auto a = fp.find('-'), b = fp.find('-', a + 1);
          if (a == std::string::npos || b == std::string::npos) continue;
          by_size[static_cast<std::int64_t>(std::strtoull(fp.substr(a + 1, b - a - 1).c_str(), nullptr, 16))][fp] = s.i64(0);
        }
      }
      if (by_size.empty()) return 0;
      Transaction tx(db);
      for (const auto& d : dirs) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(fs::path(d), fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
          std::error_code e2;
          if (!it->is_regular_file(e2)) continue;
          const auto size = static_cast<std::int64_t>(it->file_size(e2));
          const auto cand = by_size.find(size);
          if (e2 || cand == by_size.end()) continue;
          const std::string path = it->path().string();
          const std::string fp = compute_fp(path);
          const auto hit = cand->second.find(fp);
          if (hit == cand->second.end()) continue;
          if (link_track(hit->second, fp, path)) {
            ++linked;
            cand->second.erase(hit);
          }
        }
      }
      tx.commit();
    } catch (const std::exception& e) {
      DH_LOG(Warn, "sync: relink failed: %s", e.what());
    }
    return linked;
  }

  Status status() {
    Status s;
    s.device_id = dev;
    s.device_name = dev_name;
    s.folder = cfg.folder;
    s.pending_records = static_cast<int>(st.pending.size());
    s.last_sync_ms = last_sync;
    s.last_error = last_error.empty() ? init_error : last_error;
    try {
      s.tracks_missing = count_missing();
    } catch (...) {
    }
    return s;
  }

  std::vector<DeviceInfo> devices() {
    std::vector<DeviceInfo> out;
    std::error_code ec;
    for (fs::directory_iterator d(root_dir(), ec), dend; !ec && d != dend; d.increment(ec)) {
      std::error_code e2;
      if (!d->is_directory(e2)) continue;
      DeviceInfo info;
      info.id = d->path().filename().string();
      info.is_self = info.id == dev;
      std::string newest;
      for (fs::directory_iterator f(d->path(), e2), fend; !e2 && f != fend; f.increment(e2)) {
        std::uint64_t seq;
        bool snap;
        if (!parse_name(f->path().filename().string(), seq, snap)) continue;
        ++info.files;
        if (seq >= info.last_seq) {
          info.last_seq = seq;
          newest = f->path().string();
        }
      }
      if (info.files == 0) continue;
      std::string bytes;
      FileHeader h;
      if (read_file(newest, bytes, 1 << 20) && parse_header(bytes.substr(0, 4096), h)) {
        info.name = h.device_name;
        info.last_write_ms = h.created_ms;
      }
      out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const DeviceInfo& a, const DeviceInfo& b) { return a.id < b.id; });
    return out;
  }
};

SyncEngine::SyncEngine(Library& lib, SyncConfig cfg) : impl_(std::make_unique<Impl>(lib, std::move(cfg))) {}
SyncEngine::~SyncEngine() = default;
SyncResult SyncEngine::sync_once() { return impl_->sync_once(); }
SyncResult SyncEngine::capture() { return impl_->capture_only(); }
SyncResult SyncEngine::compact() { return impl_->compact(); }
AudioReport SyncEngine::sync_audio() { return impl_->sync_audio(); }
bool SyncEngine::encryption_available() { return crypto_available(); }
int SyncEngine::relink_missing(const std::vector<std::string>& dirs) { return impl_->relink_missing(dirs); }
Status SyncEngine::status() { return impl_->status(); }
std::vector<DeviceInfo> SyncEngine::devices() { return impl_->devices(); }

}  // namespace deckhand::sync
