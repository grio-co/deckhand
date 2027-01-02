// Stem files that are damaged or written by another version: never served when unreadable, a newer format is kept.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "check.hpp"
#include "deckhand/stems/cache.hpp"

using namespace deckhand::stems;
namespace fs = std::filesystem;

namespace {
void patch(const fs::path& p, std::streamoff at, unsigned char value) {
  std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
  f.seekp(at);
  const char c = static_cast<char>(value);
  f.write(&c, 1);
}
Stems silence(std::size_t frames) {
  Stems s;
  for (auto& a : s) {
    a.sample_rate = 44100;
    a.l.assign(frames, 0.f);
    a.r.assign(frames, 0.f);
  }
  return s;
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_stems_damaged";
  std::error_code ec;
  fs::remove_all(dir, ec);
  CacheConfig cfg;
  cfg.root = dir;
  const std::string key(64, 'a');

  {  // a frame count damaged in its top bits gives the same size modulo 2^64: still refused
    StemCache c(cfg);
    CHECK(c.store(key, silence(1000)));
    patch(c.path_for(key), 39, 0x10);  // the highest byte of the 64-bit frame count at offset 32
    CHECK(!c.open(key));
    c.rescan();
    CHECK(!c.has_stems(key));
    CHECK(!fs::exists(c.path_for(key)));
  }
  {  // a format from a newer version: not served, not deleted
    StemCache c(cfg);
    CHECK(c.store(key, silence(1000)));
    patch(c.path_for(key), 8, 2);  // format version
    c.rescan();
    CHECK(!c.has_stems(key));
    CHECK(!c.open(key));
    CHECK(fs::exists(c.path_for(key)));
    CHECK(c.store(key, silence(1000)));  // this version can still write its own
    CHECK(c.has_stems(key));
  }

  fs::remove_all(dir, ec);
  std::puts("test_stems_damaged: ok");
  return 0;
}
