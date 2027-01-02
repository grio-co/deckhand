#include "deckhand/app/local_sync.hpp"

#include "deckhand/library/cloud.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace deckhand::local_sync {

namespace fs = std::filesystem;

namespace {

std::string home_dir() {
#ifdef _WIN32
  const char* h = std::getenv("USERPROFILE");
#else
  const char* h = std::getenv("HOME");
#endif
  return h ? std::string(h) : std::string();
}

// The nearest parent that exists (the path itself when it does).
fs::path existing_parent(fs::path p) {
  std::error_code ec;
  while (!p.empty() && !fs::exists(p, ec)) {
    const fs::path up = p.parent_path();
    if (up == p) break;
    p = up;
  }
  return p;
}

std::string key(const char* what, std::int64_t id) { return std::string("local.") + what + "." + std::to_string(id); }

// FNV-1a over a file's bytes (0 with ok = false when it cannot be read).
std::uint64_t file_sum(const fs::path& p, bool& ok) {
  std::ifstream in(p, std::ios::binary);
  ok = static_cast<bool>(in);
  std::uint64_t h = 1469598103934665603ull;
  std::vector<char> buf(1 << 16);
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize n = in.gcount();
    for (std::streamsize i = 0; i < n; ++i) h = (h ^ static_cast<unsigned char>(buf[static_cast<std::size_t>(i)])) * 1099511628211ull;
  }
  if (in.bad()) ok = false;
  return h;
}

// Copies src to dst, returning the sum of the bytes read from src.
bool copy_summed(const fs::path& src, const fs::path& dst, std::uint64_t& sum) {
  std::ifstream in(src, std::ios::binary);
  std::ofstream out(dst, std::ios::binary | std::ios::trunc);
  if (!in || !out) return false;
  sum = 1469598103934665603ull;
  std::vector<char> buf(1 << 16);
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const std::streamsize n = in.gcount();
    for (std::streamsize i = 0; i < n; ++i) sum = (sum ^ static_cast<unsigned char>(buf[static_cast<std::size_t>(i)])) * 1099511628211ull;
    out.write(buf.data(), n);
    if (!out) return false;
  }
  out.flush();
  return !in.bad() && static_cast<bool>(out);
}

}  // namespace

Mode parse_mode(const std::string& s) { return s == "move" ? Mode::Move : s == "playlists" ? Mode::Playlists : Mode::Copy; }
const char* mode_name(Mode m) { return m == Mode::Move ? "move" : m == Mode::Playlists ? "playlists" : "copy"; }

bool is_local(const std::string& path) {
  if (!cloud_provider_of(path, home_dir()).empty()) return false;  // the provider's app may take the file off this disk any time
  if (path.empty()) return true;
#ifdef _WIN32
  const fs::path p(path);
  const std::string root = p.root_name().string();
  if (root.size() >= 2 && root[0] == '\\' && root[1] == '\\') return false;  // a share
  std::string sys = fs::path(home_dir()).root_name().string();
  if (sys.empty()) sys = "C:";
  const auto low = [](std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
  };
  if (root.empty() || low(root) == low(sys)) return true;
  // Another drive letter: a disk fixed in (or to) this computer is local; a mapped share, a memory stick or card, a disc
  // and a letter with nothing behind it are not. A USB hard disk reports as fixed, so it counts as local here.
  const std::wstring drive = p.root_name().wstring() + L"\\";
  const UINT type = GetDriveTypeW(drive.c_str());
  return type == DRIVE_FIXED || type == DRIVE_RAMDISK;
#else
  struct stat a {}, b {};
  if (::stat(existing_parent(fs::path(path)).c_str(), &a) != 0) return true;
  if (::stat("/", &b) == 0 && a.st_dev == b.st_dev) return true;
  const std::string home = home_dir();
  return !home.empty() && ::stat(home.c_str(), &b) == 0 && a.st_dev == b.st_dev;
#endif
}

std::string dest_for(const std::string& folder, const std::string& origin) {
  std::string rel = fs::path(origin).generic_string();
  const std::string vol = "/Volumes/";
  if (rel.compare(0, vol.size(), vol) == 0) rel = rel.substr(vol.size());
  rel.erase(std::remove(rel.begin(), rel.end(), ':'), rel.end());  // "D:/a" -> "D/a"
  while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
  return (fs::path(folder) / fs::path(rel)).make_preferred().string();
}

std::string origin_of(Library& lib, std::int64_t track_id) { return lib.setting(key("origin", track_id)); }
bool is_linked(Library& lib, std::int64_t track_id) { return !origin_of(lib, track_id).empty() && lib.setting(key("linked", track_id), "1") != "0"; }

Result make_local(Library& lib, std::int64_t track_id, const std::string& folder, bool keep_link, std::uint64_t min_free_bytes,
                  const std::function<bool(const std::string&)>& local) {
  Result r;
  const auto row = lib.track(track_id);
  if (!row) {
    r.status = Result::Status::NoSuchTrack;
    return r;
  }
  const fs::path src(row->path);
  std::error_code ec;
  const std::string into = fs::path(folder).generic_string() + "/";
  if (!folder.empty() && src.generic_string().compare(0, into.size(), into) == 0 && fs::exists(src, ec)) {  // a copy already, also when
    r.status = Result::Status::AlreadyLocal;                                                                // that folder is in a cloud drive
    return r;
  }
  if (local(row->path) && fs::exists(src, ec)) {
    r.status = Result::Status::AlreadyLocal;
    return r;
  }
  const std::uintmax_t size = fs::file_size(src, ec);
  if (ec) {
    r.status = Result::Status::SourceMissing;
    r.detail = row->path;
    return r;
  }
  const fs::path dst(dest_for(folder, row->path));
  fs::create_directories(dst.parent_path(), ec);
  const bool have = fs::exists(dst, ec) && fs::file_size(dst, ec) == size;  // copied on an earlier run
  if (!have) {
    const fs::space_info sp = fs::space(dst.parent_path(), ec);
    if (ec || sp.available < size + min_free_bytes) {
      r.status = Result::Status::NoSpace;
      r.detail = dst.parent_path().string();
      return r;
    }
    fs::path part = dst;
    part += ".part";
    std::uint64_t sum = 0;
    bool read_ok = false;
    if (!copy_summed(src, part, sum) || file_sum(part, read_ok) != sum || !read_ok || fs::file_size(part, ec) != size) {
      fs::remove(part, ec);
      r.status = Result::Status::CopyFailed;
      r.detail = row->path;
      return r;
    }
    fs::rename(part, dst, ec);
    if (ec) {
      fs::remove(part, ec);
      r.status = Result::Status::CopyFailed;
      r.detail = dst.string();
      return r;
    }
  }
  if (lib.relink_track(track_id, dst.string()).applied != 1) {  // another track already has that path
    r.status = Result::Status::PathTaken;
    r.detail = dst.string();
    return r;
  }
  if (origin_of(lib, track_id).empty()) lib.set_setting(key("origin", track_id), row->path);  // the first origin is the one to remember
  lib.set_setting(key("linked", track_id), keep_link ? "1" : "0");
  r.local_path = dst.string();
  return r;
}

Result restore_origin(Library& lib, std::int64_t track_id, bool delete_copy) {
  Result r;
  const auto row = lib.track(track_id);
  const std::string origin = origin_of(lib, track_id);
  if (!row) {
    r.status = Result::Status::NoSuchTrack;
    return r;
  }
  if (origin.empty()) {
    r.status = Result::Status::NoOrigin;
    return r;
  }
  std::error_code ec;
  if (!fs::exists(fs::path(origin), ec)) {
    r.status = Result::Status::SourceMissing;
    r.detail = origin;
    return r;
  }
  if (lib.relink_track(track_id, origin).applied != 1) {
    r.status = Result::Status::PathTaken;
    r.detail = origin;
    return r;
  }
  lib.set_setting(key("origin", track_id), "");
  lib.set_setting(key("linked", track_id), "");
  if (delete_copy) fs::remove(fs::path(row->path), ec);
  r.local_path = origin;
  return r;
}

std::vector<std::int64_t> kept_playlists(Library& lib) {
  std::vector<std::int64_t> ids;
  std::stringstream ss(lib.setting("local.playlists"));
  std::string part;
  while (std::getline(ss, part, ','))
    if (!part.empty()) ids.push_back(std::strtoll(part.c_str(), nullptr, 10));
  return ids;
}

void set_kept(Library& lib, std::int64_t playlist_id, bool keep) {
  std::vector<std::int64_t> ids = kept_playlists(lib);
  ids.erase(std::remove(ids.begin(), ids.end(), playlist_id), ids.end());
  if (keep) ids.push_back(playlist_id);
  std::string s;
  for (const std::int64_t id : ids) s += (s.empty() ? "" : ",") + std::to_string(id);
  lib.set_setting("local.playlists", s);
}

}  // namespace deckhand::local_sync
