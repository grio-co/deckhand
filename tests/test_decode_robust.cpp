// Bad audio files and awkward names: the decoder must answer with a message or with audio, never crash, and a track whose
// path holds quotes, shell characters and non-Latin text must decode and export like any other.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/audio/track.hpp"
#include "deckhand/export/export.hpp"

namespace fs = std::filesystem;
using namespace deckhand;

namespace {
void le(std::string& s, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) s += static_cast<char>(v >> (8 * i) & 0xff);
}
// 16-bit stereo; `claimed` is what the header says the data is, which need not be true.
std::string wav(std::uint32_t frames, std::uint32_t claimed) {
  std::string s = "RIFF";
  le(s, 36 + claimed, 4);
  s += "WAVEfmt ";
  le(s, 16, 4);
  le(s, 1, 2);
  le(s, 2, 2);
  le(s, 44100, 4);
  le(s, 44100 * 4, 4);
  le(s, 4, 2);
  le(s, 16, 2);
  s += "data";
  le(s, claimed, 4);
  for (std::uint32_t i = 0; i < frames; ++i) le(s, (i % 100) < 50 ? 0x20002000u : 0xE000E000u, 4);
  return s;
}
std::string utf8(const fs::path& p) {
  const std::u8string u = p.u8string();
  return std::string(u.begin(), u.end());
}
std::string put(const fs::path& p, const std::string& bytes) {
  std::ofstream(p, std::ios::binary) << bytes;
  return utf8(p);
}
// Never a crash: audio, or a message saying why not.
std::shared_ptr<TrackAudio> decode(const std::string& path) {
  std::string error;
  auto a = decode_file(path, error);
  CHECK(a ? a->frames > 0 : !error.empty());
  return a;
}
}  // namespace

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_decode_robust";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir);

  CHECK(!decode(put(dir / "empty.mp3", "")));
  CHECK(!decode(put(dir / "text.mp3", std::string(5000, 'x'))));
  CHECK(!decode(utf8(dir / "not-there.wav")));
  decode(put(dir / "header-only.wav", wav(0, 4000)));
  decode(put(dir / "cut-off.wav", wav(1000, 400000)));
  decode(put(dir / "liar.wav", wav(1000, 0xFFFFFF00u)));  // claims 4 GB

#if defined(_WIN32)  // Windows does not allow a double quote in a file name; the other awkward characters stay
  const fs::path odd = dir / fs::path(u8"Zoë's mix & $(rm) %s 100% — 日本語");
#else
  const fs::path odd = dir / fs::path(u8"Zoë's \"mix\" & $(rm) %s 100% — 日本語");
#endif
  fs::create_directories(odd);
  const std::string song = put(odd / fs::path(u8"Ünï;côdé 'π'.wav"), wav(44100, 44100 * 4));
  const auto audio = decode(song);
  CHECK(audio && audio->frames == 44100);

  max_decoded_frames() = 1000;
  std::string error;
  CHECK(!decode_file(song, error) && error.find("too long") != std::string::npos);
  max_decoded_frames() = kDefaultMaxDecodedFrames;

  usbexport::ExportTrack t;
  t.id = 1;
  t.source_path = song;
  t.title = "Zoë's \"mix\" & 日本語";
  t.artist = "a/b\\c:d*e?";
  t.duration_ms = 1000;
  usbexport::ExportOptions opt;
  opt.destination = utf8(dir / "stick");
  CHECK(usbexport::export_usb({t}, {}, opt, error));
  CHECK(fs::exists(dir / "stick" / "PIONEER" / "rekordbox" / "export.pdb"));

#if !defined(_WIN32)
  // Decoding must give back every file it opens: a long analysis run would otherwise run out of handles.
  const auto open_files = [] {
    std::size_t n = 0;
    for (auto it = fs::directory_iterator("/dev/fd"); it != fs::directory_iterator(); ++it) ++n;
    return n;
  };
  const std::string good = put(dir / "good.wav", wav(4000, 16000)), bad = put(dir / "bad.mp3", std::string(3000, 'y'));
  decode(good);
  decode(bad);
  const std::size_t before = open_files();
  for (int i = 0; i < 100; ++i) {
    decode(good);
    decode(bad);
  }
  CHECK(open_files() <= before + 2);
#endif

  fs::remove_all(dir, ec);
  std::puts("test_decode_robust: ok");
  return 0;
}
