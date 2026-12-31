// The cover stored in a file's ID3v2 tag (versions 2.2, 2.3, 2.4; unsynchronised; truncated) and the disc made of it.
#include <cstdint>
#include <string>
#include <vector>

#include "check.hpp"
#include "cover_art.hpp"

using namespace deckhand;

namespace {
using Bytes = std::vector<std::uint8_t>;
void put(Bytes& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }
void be32(Bytes& b, std::size_t v) {
  for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<std::uint8_t>(v >> s));
}
void safe32(Bytes& b, std::size_t v) {
  for (int s = 21; s >= 0; s -= 7) b.push_back(static_cast<std::uint8_t>((v >> s) & 0x7F));
}
Bytes jpeg(std::uint8_t mark, std::size_t n = 40) {
  Bytes p = {0xFF, 0xD8, 0xFF, 0xE0};
  while (p.size() < n) p.push_back(mark);
  return p;
}
// APIC body: text encoding, MIME, picture type, description, picture.
Bytes apic(int encoding, int type, const Bytes& pic) {
  Bytes b = {static_cast<std::uint8_t>(encoding)};
  put(b, "image/jpeg");
  b.push_back(0);
  b.push_back(static_cast<std::uint8_t>(type));
  if (encoding == 1) b.insert(b.end(), {0xFF, 0xFE, 'c', 0, 0, 0});  // UTF-16 "c"
  else b.insert(b.end(), {'c', 0});
  b.insert(b.end(), pic.begin(), pic.end());
  return b;
}
Bytes tag(int major, int flags, const Bytes& frames) {
  Bytes t;
  put(t, "ID3");
  t.insert(t.end(), {static_cast<std::uint8_t>(major), 0, static_cast<std::uint8_t>(flags)});
  safe32(t, frames.size());
  t.insert(t.end(), frames.begin(), frames.end());
  return t;
}
void frame(Bytes& out, int major, const std::string& id, const Bytes& body, int flag2 = 0) {
  put(out, id);
  if (major == 4) safe32(out, body.size());
  else be32(out, body.size());
  out.insert(out.end(), {0, static_cast<std::uint8_t>(flag2)});
  out.insert(out.end(), body.begin(), body.end());
}
}  // namespace

int main() {
  EmbeddedPicture pic;
  {  // v2.3: a text frame, another picture, then the front cover (which wins); padding after
    Bytes f;
    frame(f, 3, "TIT2", {0, 'x'});
    frame(f, 3, "APIC", apic(0, 4, jpeg(1)));
    frame(f, 3, "APIC", apic(1, 3, jpeg(2, 300)));
    f.resize(f.size() + 64, 0);
    const Bytes t = tag(3, 0, f);
    CHECK(id3_picture(t.data(), t.size(), pic));
    CHECK(pic.format == "jpeg" && pic.data == jpeg(2, 300));
    for (std::size_t n = 0; n < t.size(); n += 7) id3_picture(t.data(), n, pic);  // truncated anywhere: no crash
    CHECK(!id3_picture(t.data(), 12, pic) && pic.data.empty());
  }
  {  // v2.3 without a front cover: the first picture
    Bytes f;
    frame(f, 3, "APIC", apic(0, 4, jpeg(1)));
    frame(f, 3, "APIC", apic(0, 6, jpeg(2)));
    const Bytes t = tag(3, 0, f);
    CHECK(id3_picture(t.data(), t.size(), pic) && pic.data == jpeg(1));
  }
  {  // v2.4: syncsafe frame sizes, a data length indicator and an unsynchronised frame (FF 00 E0 was FF E0)
    Bytes body = {0, 0, 0, 0};  // data length indicator
    const Bytes plain = apic(0, 3, jpeg(3, 200));
    for (std::size_t i = 0; i < plain.size(); ++i) {
      body.push_back(plain[i]);
      if (plain[i] == 0xFF && i + 1 < plain.size() && (plain[i + 1] >= 0xE0 || plain[i + 1] == 0)) body.push_back(0);
    }
    Bytes f;
    frame(f, 4, "APIC", body, 0x03);
    const Bytes t = tag(4, 0, f);
    CHECK(id3_picture(t.data(), t.size(), pic) && pic.data == jpeg(3, 200));
  }
  {  // v2.2: PIC with a three-letter format and three-byte sizes; a PNG
    Bytes png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.resize(32, 7);
    Bytes body = {0, 'P', 'N', 'G', 3, 0};
    body.insert(body.end(), png.begin(), png.end());
    Bytes f;
    put(f, "PIC");
    f.insert(f.end(), {0, 0, static_cast<std::uint8_t>(body.size())});
    f.insert(f.end(), body.begin(), body.end());
    const Bytes t = tag(2, 0, f);
    CHECK(id3_picture(t.data(), t.size(), pic) && pic.format == "png" && pic.data == png);
  }
  {  // not a tag, no picture, a frame longer than the tag
    const Bytes none = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!id3_picture(none.data(), none.size(), pic));
    Bytes f;
    frame(f, 3, "TIT2", {0, 'x'});
    Bytes t = tag(3, 0, f);
    CHECK(!id3_picture(t.data(), t.size(), pic));
    Bytes g;
    put(g, "APIC");
    be32(g, 5000);
    g.insert(g.end(), {0, 0, 0, 1, 2});
    t = tag(3, 0, g);
    CHECK(!id3_picture(t.data(), t.size(), pic));
    CHECK(!embedded_picture("/nonexistent/deckhand/file.mp3", pic));
  }
  {  // the disc: centre square of a wide picture, opaque in the middle, transparent in the corners
    gfx::Image src;
    src.width = 8, src.height = 4;
    src.rgba.assign(8 * 4 * 4, 255);
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 8; ++x) src.rgba[static_cast<std::size_t>(y * 8 + x) * 4] = x < 2 || x >= 6 ? 0 : 200;  // red only in the middle
    const gfx::Image d = cover_disc(src, 16);
    CHECK(d.width == 16 && d.height == 16 && d.rgba.size() == 16u * 16u * 4u);
    const auto px = [&](int x, int y) { return &d.rgba[static_cast<std::size_t>(y * 16 + x) * 4]; };
    CHECK(px(8, 8)[3] == 255 && px(8, 8)[0] == 200);
    CHECK(px(1, 8)[0] == 200);  // the cut-off sides are not in it
    CHECK(px(0, 0)[3] == 0 && px(15, 15)[3] == 0 && px(15, 0)[3] == 0);
    CHECK(cover_disc(gfx::Image{}, 16).width == 0 && cover_disc(src, 1).width == 0);
  }
  std::puts("cover art ok");
  return 0;
}
