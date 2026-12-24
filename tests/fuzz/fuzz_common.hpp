#pragma once
// Helpers shared by the fuzz targets (tests/fuzz/fuzz_*.cpp). See docs/EXPORT.md, "Fuzzing".
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace dh_fuzz {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

// A per-process scratch folder under the system temp folder (TMPDIR / TEMP), created on first use.
inline const fs::path& scratch_dir() {
  static const fs::path dir = [] {
#if defined(_WIN32)
    const long pid = static_cast<long>(_getpid());
#else
    const long pid = static_cast<long>(getpid());
#endif
    std::error_code ec;
    fs::path d = fs::temp_directory_path(ec);
    if (ec) d = ".";
    d /= "deckhand-fuzz-" + std::to_string(pid);
    fs::create_directories(d, ec);
    return d;
  }();
  return dir;
}

inline bool write_file(const fs::path& p, const std::uint8_t* data, std::size_t size) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  if (size) f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  return static_cast<bool>(f);
}
inline bool write_file(const fs::path& p, const Bytes& b) { return write_file(p, b.data(), b.size()); }

// Splits an input into length-prefixed parts: u32 little-endian length, then that many bytes (the last part may be
// cut short). Parts beyond the input are absent. The stick target uses: export.pdb, .DAT, .EXT, .2EX, exportExt.pdb.
struct Parts {
  std::vector<Bytes> part;
  std::vector<bool> present;
};

inline Parts split_parts(const std::uint8_t* data, std::size_t size, std::size_t count) {
  Parts p;
  p.part.resize(count);
  p.present.assign(count, false);
  std::size_t pos = 0;
  for (std::size_t i = 0; i < count && pos + 4 <= size; ++i) {
    const std::size_t len = data[pos] | (data[pos + 1] << 8) | (data[pos + 2] << 16) | (static_cast<std::size_t>(data[pos + 3]) << 24);
    pos += 4;
    const std::size_t n = len < size - pos ? len : size - pos;
    p.part[i].assign(data + pos, data + pos + n);
    p.present[i] = true;
    pos += n;
  }
  return p;
}

inline Bytes join_parts(const std::vector<Bytes>& parts) {
  Bytes out;
  for (const Bytes& b : parts) {
    const std::size_t n = b.size();
    for (int k = 0; k < 4; ++k) out.push_back(static_cast<std::uint8_t>(n >> (8 * k)));
    out.insert(out.end(), b.begin(), b.end());
  }
  return out;
}

// A stick path taken from fuzz input, reduced to something safe to create below the scratch folder: relative,
// no "." / ".." components, portable characters only, bounded length. Empty = refuse.
inline std::string confined(const std::string& stick_path) {
  std::string p = stick_path;
  while (!p.empty() && p[0] == '/') p.erase(0, 1);
  if (p.empty() || p.size() > 160) return {};
  std::size_t components = 0;
  std::size_t start = 0;
  while (start <= p.size()) {
    std::size_t end = p.find('/', start);
    if (end == std::string::npos) end = p.size();
    const std::string c = p.substr(start, end - start);
    if (c.empty() || c == "." || c == ".." || ++components > 8) return {};
    for (char ch : c) {
      const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' ||
                      ch == '-' || ch == '.';
      if (!ok) return {};
    }
    start = end + 1;
  }
  return p;
}

}  // namespace dh_fuzz
