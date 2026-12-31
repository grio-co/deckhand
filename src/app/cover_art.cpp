#include "cover_art.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "deckhand/core/utf8_path.hpp"

#ifndef DECKHAND_WITH_VIDEO
#define DECKHAND_WITH_VIDEO 0
#endif
#if DECKHAND_WITH_VIDEO
#include "deckhand/video/source.hpp"
#endif

namespace deckhand {

namespace {

constexpr std::size_t kMaxTag = 32u << 20;

std::size_t be(const std::uint8_t* p, int n) {
  std::size_t v = 0;
  for (int i = 0; i < n; ++i) v = v << 8 | p[i];
  return v;
}
bool syncsafe_ok(const std::uint8_t* p) { return ((p[0] | p[1] | p[2] | p[3]) & 0x80) == 0; }
std::size_t syncsafe(const std::uint8_t* p) {
  return static_cast<std::size_t>(p[0] & 0x7F) << 21 | static_cast<std::size_t>(p[1] & 0x7F) << 14 |
         static_cast<std::size_t>(p[2] & 0x7F) << 7 | static_cast<std::size_t>(p[3] & 0x7F);
}
// Undoes ID3 "unsynchronisation": every FF 00 was an FF.
std::vector<std::uint8_t> resync(const std::uint8_t* p, std::size_t n) {
  std::vector<std::uint8_t> out;
  out.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    out.push_back(p[i]);
    if (p[i] == 0xFF && i + 1 < n && p[i + 1] == 0x00) ++i;
  }
  return out;
}
const char* sniff(const std::uint8_t* p, std::size_t n) {
  if (n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return "jpeg";
  if (n >= 8 && p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') return "png";
  return "";
}
// Skips a text terminated by one zero (Latin-1, UTF-8) or by two on an even offset (UTF-16). False when it does not end.
bool skip_text(const std::uint8_t* p, std::size_t n, std::size_t& at, int encoding) {
  if (encoding == 1 || encoding == 2) {
    for (std::size_t i = at; i + 1 < n; i += 2)
      if (p[i] == 0 && p[i + 1] == 0) {
        at = i + 2;
        return true;
      }
    return false;
  }
  for (std::size_t i = at; i < n; ++i)
    if (p[i] == 0) {
      at = i + 1;
      return true;
    }
  return false;
}
// The body of an APIC (v2.3 / v2.4) or PIC (v2.2) frame. `type` is the picture type (3 = front cover).
bool picture_frame(const std::uint8_t* p, std::size_t n, bool v22, int& type, const std::uint8_t*& pic, std::size_t& pic_n) {
  if (n < 6) return false;
  const int encoding = p[0];
  std::size_t at = 1;
  if (v22) {
    at += 3;  // "JPG" / "PNG"
  } else if (!skip_text(p, n, at, 0)) {  // the MIME type is always Latin-1
    return false;
  }
  if (at >= n) return false;
  type = p[at++];
  if (!skip_text(p, n, at, encoding)) return false;
  if (at >= n) return false;
  pic = p + at;
  pic_n = n - at;
  return true;
}

}  // namespace

bool id3_picture(const std::uint8_t* data, std::size_t size, EmbeddedPicture& out) {
  out = EmbeddedPicture{};
  if (!data || size < 10 || data[0] != 'I' || data[1] != 'D' || data[2] != '3') return false;
  const int major = data[3], flags = data[5];
  if (major < 2 || major > 4 || !syncsafe_ok(data + 6)) return false;
  std::size_t body_n = std::min(syncsafe(data + 6), size - 10);
  const std::uint8_t* body = data + 10;
  std::vector<std::uint8_t> plain;
  if ((flags & 0x80) && major < 4) {  // the whole tag is unsynchronised (v2.4 does it frame by frame)
    plain = resync(body, body_n);
    body = plain.data();
    body_n = plain.size();
  }
  std::size_t at = 0;
  if ((flags & 0x40) && major >= 3) {  // extended header
    if (body_n < 4) return false;
    const std::size_t ext = major == 4 ? syncsafe(body) : be(body, 4) + 4;
    if (ext > body_n) return false;
    at = ext;
  }
  const bool v22 = major == 2;
  const std::size_t head = v22 ? 6 : 10;
  bool found = false;
  while (at + head <= body_n) {
    const std::uint8_t* f = body + at;
    if (f[0] == 0) break;  // padding
    std::size_t n = 0;
    if (v22) n = be(f + 3, 3);
    else if (major == 4 && syncsafe_ok(f + 4)) n = syncsafe(f + 4);
    else n = be(f + 4, 4);  // v2.3, and v2.4 tags written with plain sizes
    at += head;
    if (n == 0 || n > body_n - at) break;
    const std::uint8_t* p = body + at;
    std::size_t pn = n;
    at += n;
    const bool is_pic = v22 ? (f[0] == 'P' && f[1] == 'I' && f[2] == 'C') : (f[0] == 'A' && f[1] == 'P' && f[2] == 'I' && f[3] == 'C');
    if (!is_pic) continue;
    std::vector<std::uint8_t> frame_plain;
    if (major == 3) {
      if (f[9] & 0xC0) continue;  // compressed or encrypted
      if (f[9] & 0x20) {          // group byte
        if (pn < 1) continue;
        ++p, --pn;
      }
    } else if (major == 4) {
      if (f[9] & 0x0C) continue;  // compressed or encrypted
      if (f[9] & 0x40) {          // group byte
        if (pn < 1) continue;
        ++p, --pn;
      }
      if (f[9] & 0x01) {          // data length indicator
        if (pn < 4) continue;
        p += 4, pn -= 4;
      }
      if (f[9] & 0x02) {
        frame_plain = resync(p, pn);
        p = frame_plain.data();
        pn = frame_plain.size();
      }
    }
    int type = 0;
    const std::uint8_t* pic = nullptr;
    std::size_t pic_n = 0;
    if (!picture_frame(p, pn, v22, type, pic, pic_n) || pic_n < 16) continue;
    if (found && type != 3) continue;  // keep the first picture unless this one is the front cover
    out.data.assign(pic, pic + pic_n);
    out.format = sniff(pic, pic_n);
    found = true;
    if (type == 3) break;
  }
  return found;
}

bool embedded_picture(const std::string& path, EmbeddedPicture& out) {
  out = EmbeddedPicture{};
  std::ifstream in(utf8_path(path), std::ios::binary);
  std::uint8_t head[10];
  if (!in || !in.read(reinterpret_cast<char*>(head), 10)) return false;
  if (head[0] != 'I' || head[1] != 'D' || head[2] != '3' || !syncsafe_ok(head + 6)) return false;
  const std::size_t n = syncsafe(head + 6);
  if (n == 0 || n > kMaxTag) return false;
  std::vector<std::uint8_t> tag(10 + n);
  std::copy(head, head + 10, tag.begin());
  in.read(reinterpret_cast<char*>(tag.data() + 10), static_cast<std::streamsize>(n));
  tag.resize(10 + static_cast<std::size_t>(std::max<std::streamsize>(0, in.gcount())));
  return id3_picture(tag.data(), tag.size(), out);
}

gfx::Image cover_disc(const gfx::Image& src, int size) {
  gfx::Image out;
  if (size < 2 || src.width < 1 || src.height < 1 || src.rgba.size() < static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height) * 4)
    return out;
  out.width = out.height = size;
  out.rgba.assign(static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4, 0);
  const int side = std::min(src.width, src.height), ox = (src.width - side) / 2, oy = (src.height - side) / 2;
  const float half = static_cast<float>(size) / 2;
  for (int y = 0; y < size; ++y) {
    const int y0 = oy + y * side / size, y1 = std::max(y0 + 1, oy + (y + 1) * side / size);
    for (int x = 0; x < size; ++x) {
      const float dx = static_cast<float>(x) + 0.5f - half, dy = static_cast<float>(y) + 0.5f - half;
      const float edge = std::clamp(half - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);  // 1 inside, fading over the last pixel
      const int x0 = ox + x * side / size, x1 = std::max(x0 + 1, ox + (x + 1) * side / size);
      unsigned long sum[4] = {0, 0, 0, 0}, count = 0;  // box filter over the source pixels this one covers
      for (int sy = y0; sy < y1 && sy < src.height; ++sy)
        for (int sx = x0; sx < x1 && sx < src.width; ++sx) {
          const std::uint8_t* p = &src.rgba[(static_cast<std::size_t>(sy) * static_cast<std::size_t>(src.width) + static_cast<std::size_t>(sx)) * 4];
          for (int c = 0; c < 4; ++c) sum[c] += p[c];
          ++count;
        }
      if (count == 0) continue;
      std::uint8_t* o = &out.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(size) + static_cast<std::size_t>(x)) * 4];
      for (int c = 0; c < 3; ++c) o[c] = static_cast<std::uint8_t>(sum[c] / count);
      o[3] = static_cast<std::uint8_t>(std::lround(static_cast<float>(sum[3] / count) * edge));
    }
  }
  return out;
}

namespace {
std::shared_ptr<const gfx::Image> disc_of(const EmbeddedPicture& pic, const std::string& path, int size);
}

std::shared_ptr<const gfx::Image> load_cover_disc(const std::string& path, int size) {
  EmbeddedPicture pic;
  if (!embedded_picture(path, pic)) return nullptr;
  return disc_of(pic, path, size);
}

std::shared_ptr<const gfx::Image> load_picture_disc(const std::string& picture_file, int size) {
  EmbeddedPicture pic;
  std::ifstream f(utf8_path(picture_file), std::ios::binary);
  if (!f) return nullptr;
  pic.data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  if (pic.data.size() < 8 || pic.data.size() > (32u << 20)) return nullptr;
  pic.format = pic.data[0] == 0x89 ? "png" : pic.data[0] == 0xFF && pic.data[1] == 0xD8 ? "jpeg" : "";
  return disc_of(pic, picture_file, size);
}

namespace {
// `path` only names the temporary file the platform decoder is given.
std::shared_ptr<const gfx::Image> disc_of(const EmbeddedPicture& pic, const std::string& path, int size) {
  gfx::Image img;
  std::string error;
  if (pic.format == "png") {
    if (!gfx::decode_png(pic.data.data(), pic.data.size(), img, error)) return nullptr;
  } else {
#if DECKHAND_WITH_VIDEO
    // The platform decoder reads files: the picture goes through a temporary one, removed at once.
    std::error_code ec;
    const std::filesystem::path tmp = std::filesystem::temp_directory_path(ec) /
        ("deckhand-cover-" + std::to_string(std::hash<std::string>{}(path)) + (pic.format == "jpeg" ? ".jpg" : ".png"));
    if (ec) return nullptr;
    {
      std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
      if (!f.write(reinterpret_cast<const char*>(pic.data.data()), static_cast<std::streamsize>(pic.data.size()))) return nullptr;
    }
    const std::u8string u8 = tmp.u8string();
    const auto still = video::open_still(std::string(reinterpret_cast<const char*>(u8.data()), u8.size()), &error);
    const video::FramePtr frame = still ? still->frame_at(0, 0, true) : nullptr;
    std::filesystem::remove(tmp, ec);
    if (!frame || !frame->valid()) return nullptr;
    img.width = frame->width;
    img.height = frame->height;
    img.rgba.resize(frame->bgra.size());
    for (std::size_t i = 0; i + 3 < frame->bgra.size(); i += 4) {
      img.rgba[i] = frame->bgra[i + 2];
      img.rgba[i + 1] = frame->bgra[i + 1];
      img.rgba[i + 2] = frame->bgra[i];
      img.rgba[i + 3] = 255;
    }
#else
    return nullptr;
#endif
  }
  gfx::Image disc = cover_disc(img, size);
  if (disc.width == 0) return nullptr;
  return std::make_shared<const gfx::Image>(std::move(disc));
}
}  // namespace

}  // namespace deckhand
