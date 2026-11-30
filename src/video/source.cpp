#include "deckhand/video/source.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>

#include "image_internal.hpp"

namespace deckhand::video {

SyntheticSource::SyntheticSource(double duration, double fps, int width, int height) {
  info_.path = "synthetic";
  info_.duration = duration;
  info_.fps = fps;
  info_.width = width;
  info_.height = height;
}

FramePtr SyntheticSource::frame_at(double t, double velocity, bool jumped) {
  last_time = t;
  last_velocity = velocity;
  ++calls;
  if (jumped) ++jump_calls;
  const double fps = info_.fps > 0 ? info_.fps : 25.0;
  const std::int64_t n = static_cast<std::int64_t>(std::floor(std::max(0.0, t) * fps + 1e-9));
  if (!cached_ || cached_n_ != n) {  // like a decoder: the same picture object while the frame number is unchanged
    cached_ = make_solid_frame(info_.width, info_.height, static_cast<std::uint8_t>(n & 255),
                               static_cast<std::uint8_t>((n >> 8) & 255), static_cast<std::uint8_t>((n >> 16) & 255),
                               static_cast<double>(n) / fps);
    cached_n_ = n;
  }
  return cached_;
}

std::uint32_t SyntheticSource::synthetic_frame_index(const Frame& f) {
  if (!f.valid()) return 0;
  const std::uint8_t* p = f.px(0, 0);
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16);
}

StillSource::StillSource(FramePtr picture, std::string path) : pic_(std::move(picture)) {
  info_.path = std::move(path);
  info_.still = true;
  if (pic_) {
    info_.width = pic_->width;
    info_.height = pic_->height;
  }
}

static std::string lower_ext(const std::string& path) {
  const std::size_t dot = path.find_last_of('.');
  const std::size_t sep = path.find_last_of("/\\");
  if (dot == std::string::npos || (sep != std::string::npos && dot < sep)) return {};
  std::string e = path.substr(dot + 1);
  for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return e;
}

bool is_still_path(const std::string& path) {
  const std::string e = lower_ext(path);
  return e == "ppm" || e == "png" || e == "jpg" || e == "jpeg" || e == "bmp" || e == "gif" || e == "tif" ||
         e == "tiff" || e == "heic";
}

namespace {

// Binary PPM (P6, maxval 255).
bool read_ppm(const std::string& path, Frame* out, std::string* err) {
  std::ifstream in(detail::fs_path(path), std::ios::binary);
  if (!in) {
    if (err) *err = "cannot open picture";
    return false;
  }
  std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::size_t pos = 0;
  auto token = [&]() -> std::string {
    while (pos < data.size()) {
      if (data[pos] == '#') {
        while (pos < data.size() && data[pos] != '\n') ++pos;
      } else if (std::isspace(static_cast<unsigned char>(data[pos]))) {
        ++pos;
      } else {
        break;
      }
    }
    std::string t;
    while (pos < data.size() && !std::isspace(static_cast<unsigned char>(data[pos]))) t += data[pos++];
    return t;
  };
  if (token() != "P6") {
    if (err) *err = "not a binary PPM picture";
    return false;
  }
  const long w = std::strtol(token().c_str(), nullptr, 10);
  const long h = std::strtol(token().c_str(), nullptr, 10);
  const long maxv = std::strtol(token().c_str(), nullptr, 10);
  if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || maxv != 255) {
    if (err) *err = "unsupported PPM header";
    return false;
  }
  ++pos;  // the single whitespace after maxval
  const std::size_t need = static_cast<std::size_t>(w) * h * 3;
  if (data.size() < pos + need) {
    if (err) *err = "truncated PPM picture";
    return false;
  }
  out->width = static_cast<int>(w);
  out->height = static_cast<int>(h);
  out->bgra.resize(static_cast<std::size_t>(w) * h * 4);
  for (std::size_t i = 0, n = static_cast<std::size_t>(w) * h; i < n; ++i) {
    const auto* s = reinterpret_cast<const unsigned char*>(data.data()) + pos + i * 3;
    out->bgra[i * 4] = s[2];
    out->bgra[i * 4 + 1] = s[1];
    out->bgra[i * 4 + 2] = s[0];
    out->bgra[i * 4 + 3] = 255;
  }
  return true;
}

}  // namespace

std::unique_ptr<FrameSource> open_still(const std::string& path, std::string* error) {
  auto f = std::make_shared<Frame>();
  bool ok;
  if (lower_ext(path) == "ppm") ok = read_ppm(path, f.get(), error);
  else ok = detail::decode_image_platform(path, f.get(), error);
  if (!ok || !f->valid()) {
    if (error && error->empty()) *error = "cannot decode picture";
    return nullptr;
  }
  return std::make_unique<StillSource>(std::move(f), path);
}

std::unique_ptr<FrameSource> open_clip(const std::string& path, std::string* error) {
  return is_still_path(path) ? open_still(path, error) : open_video_file(path, error);
}

}  // namespace deckhand::video
