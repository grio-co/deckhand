// Cover pictures: the Cover Art Archive request, the store in <data>/covers, and the ID3v2 picture frame (cover.hpp).
#include "deckhand/metadata/cover.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

#include "deckhand/core/utf8_path.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <copyfile.h>
#endif

namespace deckhand::metadata {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kMaxPictureBytes = 8u << 20;
constexpr std::size_t kMaxTagBytes = 64u << 20;     // a larger tag is left alone
constexpr std::size_t kPaddingBytes = 1024;
constexpr std::int64_t kNoCoverDays = 30;           // "the archive has none" is asked again after this

std::string slashes(std::string p) {
  for (char& c : p)
    if (c == '\\') c = '/';
  return p;
}

// A release id as the database writes it: 36 characters of hex digits and dashes. Anything else never becomes a file name or a URL.
bool release_id_ok(const std::string& id) {
  if (id.size() != 36) return false;
  for (std::size_t i = 0; i < id.size(); ++i) {
    const char c = id[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// FNV-1a, 64 bit: the same on every platform and in every run, unlike std::hash.
std::string path_key(const std::string& path) {
  std::uint64_t h = 1469598103934665603ull;
  for (const char c : slashes(path)) {
    h ^= static_cast<unsigned char>(c);
    h *= 1099511628211ull;
  }
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

bool read_file(const fs::path& p, std::string& out, std::size_t cap) {
  out.clear();
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  std::error_code ec;
  const auto size = fs::file_size(p, ec);
  if (ec || size > cap) return false;
  out.resize(static_cast<std::size_t>(size));
  in.read(out.data(), static_cast<std::streamsize>(out.size()));
  return static_cast<std::size_t>(in.gcount()) == out.size();
}

bool write_file(const fs::path& target, const std::string& bytes) {
  std::error_code ec;
  fs::create_directories(target.parent_path(), ec);
  fs::path tmp = target;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    if (!out) {
      fs::remove(tmp, ec);
      return false;
    }
  }
  fs::rename(tmp, target, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return false;
  }
  return true;
}

std::uint32_t synchsafe(const unsigned char* p) {
  return (static_cast<std::uint32_t>(p[0]) << 21) | (static_cast<std::uint32_t>(p[1]) << 14) | (static_cast<std::uint32_t>(p[2]) << 7) | p[3];
}
bool is_synchsafe(const unsigned char* p) { return ((p[0] | p[1] | p[2] | p[3]) & 0x80) == 0; }
void put_synchsafe(std::string& out, std::uint32_t v) {
  for (int shift = 21; shift >= 0; shift -= 7) out.push_back(static_cast<char>((v >> shift) & 0x7F));
}
void put_be32(std::string& out, std::uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>((v >> shift) & 0xFF));
}

// What the start of an MP3 holds.
struct Tag {
  TagPicture state = TagPicture::Unreadable;
  std::string why;
  int version = 3;              // of the tag found, or the one to write
  std::string frames;           // the existing frames, byte for byte (no padding)
  std::uint64_t audio_at = 0;   // where everything after the tag starts
  std::uint64_t file_size = 0;
};

Tag read_tag(const fs::path& p) {
  Tag t;
  const auto no = [&](TagPicture s, const char* why) {
    t.state = s;
    t.why = why;
    return t;
  };
  std::error_code ec;
  const auto size = fs::file_size(p, ec);
  std::ifstream in(p, std::ios::binary);
  if (ec || !in) return no(TagPicture::Unreadable, "cannot read the file");
  t.file_size = size;
  unsigned char h[10] = {};
  in.read(reinterpret_cast<char*>(h), 10);
  if (in.gcount() != 10) return no(TagPicture::Unsupported, "too short to be an MP3");
  if (!(h[0] == 'I' && h[1] == 'D' && h[2] == '3')) {
    // No tag: only a file that plainly starts with MPEG audio gets one put in front of it.
    if (!(h[0] == 0xFF && (h[1] & 0xE0) == 0xE0)) return no(TagPicture::Unsupported, "no ID3v2 tag and no MPEG audio at the start");
    t.state = TagPicture::HasNot;
    return t;
  }
  if (h[3] != 3 && h[3] != 4) return no(TagPicture::Unsupported, "an ID3v2 tag of a version other than 2.3 or 2.4");
  if (h[5] != 0) return no(TagPicture::Unsupported, "a tag with unsynchronisation, an extended header or a footer");
  if (!is_synchsafe(h + 6)) return no(TagPicture::Unsupported, "a malformed tag header");
  const std::uint32_t body = synchsafe(h + 6);
  if (body > kMaxTagBytes || 10ull + body > size) return no(TagPicture::Unsupported, "a tag that is too large or cut short");
  std::string b(body, '\0');
  in.read(b.data(), static_cast<std::streamsize>(body));
  if (static_cast<std::uint32_t>(in.gcount()) != body) return no(TagPicture::Unreadable, "cannot read the tag");
  const auto* d = reinterpret_cast<const unsigned char*>(b.data());
  std::size_t pos = 0;
  bool picture = false;
  while (pos + 10 <= body && d[pos] != 0) {
    for (int i = 0; i < 4; ++i) {
      const unsigned char c = d[pos + static_cast<std::size_t>(i)];
      if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return no(TagPicture::Unsupported, "a tag with a malformed frame");
    }
    if (h[3] == 4 && !is_synchsafe(d + pos + 4)) return no(TagPicture::Unsupported, "a tag with a malformed frame size");
    const std::uint32_t n = h[3] == 4 ? synchsafe(d + pos + 4)
                                      : (static_cast<std::uint32_t>(d[pos + 4]) << 24) | (static_cast<std::uint32_t>(d[pos + 5]) << 16) |
                                            (static_cast<std::uint32_t>(d[pos + 6]) << 8) | d[pos + 7];
    if (n == 0 || n > body || pos + 10 + n > body) return no(TagPicture::Unsupported, "a tag with a malformed frame size");
    if (d[pos] == 'A' && d[pos + 1] == 'P' && d[pos + 2] == 'I' && d[pos + 3] == 'C') picture = true;
    pos += 10 + n;
  }
  for (std::size_t i = pos; i < body; ++i)
    if (d[i] != 0) return no(TagPicture::Unsupported, "a tag with something other than padding after its frames");
  t.version = h[3];
  t.frames.assign(b, 0, pos);
  t.audio_at = 10ull + body;
  t.state = picture ? TagPicture::Has : TagPicture::HasNot;
  return t;
}

}  // namespace

bool covers_enabled(Library& lib) { return lib.setting(kSettingCovers, "1") != "0"; }
void set_covers_enabled(Library& lib, bool on) { lib.set_setting(kSettingCovers, on ? "1" : "0"); }
bool covers_embed(Library& lib) { return lib.setting(kSettingCoversEmbed, "1") != "0"; }
void set_covers_embed(Library& lib, bool on) { lib.set_setting(kSettingCoversEmbed, on ? "1" : "0"); }

std::string covers_dir(const std::string& data_dir) { return slashes(data_dir) + "/covers"; }

std::string picture_format(const std::string& b) {
  if (b.size() >= 3 && static_cast<unsigned char>(b[0]) == 0xFF && static_cast<unsigned char>(b[1]) == 0xD8 && static_cast<unsigned char>(b[2]) == 0xFF)
    return "jpeg";
  if (b.size() >= 8 && b.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0) return "png";
  return {};
}

bool is_mp3_name(const std::string& path) {
  if (path.size() < 4) return false;
  std::string e = path.substr(path.size() - 4);
  for (char& c : e)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return e == ".mp3";
}

TagPicture id3_picture_state(const std::string& path, std::string* why) {
  const Tag t = read_tag(utf8_path(path));
  if (why) *why = t.why;
  return t.state;
}

Embed embed_id3_picture(const std::string& path, const std::string& picture, std::string* message) {
  const auto say = [&](Embed e, const std::string& why) {
    if (message) *message = why;
    return e;
  };
  const std::string format = picture_format(picture);
  if (format.empty() || picture.size() > kMaxPictureBytes) return say(Embed::Error, "the picture is not a JPEG or PNG of a usable size");
  const fs::path file = utf8_path(path);
  std::error_code ec;
  const auto mtime_before = fs::last_write_time(file, ec);
  if (ec) return say(Embed::Error, "cannot read the file");
  const Tag t = read_tag(file);
  if (t.state == TagPicture::Has) return say(Embed::HasPicture, "the file has a picture of its own");
  if (t.state == TagPicture::Unsupported) return say(Embed::Unsupported, "left unchanged: the file has " + t.why);
  if (t.state != TagPicture::HasNot) return say(Embed::Error, t.why);

  // The picture frame: text encoding 0, MIME type, picture type 3 (front cover), an empty description, the picture.
  std::string content(1, '\0');
  content += "image/" + format;
  content.push_back('\0');
  content.push_back('\x03');
  content.push_back('\0');
  content += picture;
  std::string body = t.frames;
  body += "APIC";
  if (t.version == 4) put_synchsafe(body, static_cast<std::uint32_t>(content.size()));
  else put_be32(body, static_cast<std::uint32_t>(content.size()));
  body.append(2, '\0');
  body += content;
  body.append(kPaddingBytes, '\0');
  if (body.size() >= (1u << 28)) return say(Embed::Error, "the tag would be too large");
  std::string head = "ID3";
  head.push_back(static_cast<char>(t.version));
  head.append(2, '\0');
  put_synchsafe(head, static_cast<std::uint32_t>(body.size()));

  // Written beside the file (a hidden name, so a folder scan never takes it for music), then renamed over it.
  fs::path tmp = file.parent_path() / fs::path(u8"." + file.filename().u8string() + u8".dhcover.tmp");
  const auto fail = [&](const std::string& why) {
    std::error_code e2;
    fs::remove(tmp, e2);
    return say(Embed::Error, why);
  };
  const std::uint64_t rest = t.file_size - t.audio_at;
  {
    std::ifstream in(file, std::ios::binary);
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!in || !out) return fail("cannot write beside the file");
    out.write(head.data(), static_cast<std::streamsize>(head.size()));
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    in.seekg(static_cast<std::streamoff>(t.audio_at));
    std::vector<char> buf(1u << 20);
    std::uint64_t copied = 0;
    while (copied < rest) {
      const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), rest - copied));
      in.read(buf.data(), static_cast<std::streamsize>(want));
      const std::streamsize got = in.gcount();
      if (got <= 0) break;
      out.write(buf.data(), got);
      copied += static_cast<std::uint64_t>(got);
    }
    out.flush();
    if (!out || copied != rest) return fail("cannot copy the file");
  }
  const auto written = fs::file_size(tmp, ec);
  if (ec || written != head.size() + body.size() + rest) return fail("the copy is not complete");
  // The file must still be the one that was read: a download or a recording that is still being written is left alone.
  const auto size_now = fs::file_size(file, ec);
  const auto mtime_now = ec ? mtime_before : fs::last_write_time(file, ec);
  if (ec || size_now != t.file_size || mtime_now != mtime_before) return fail("the file changed while its cover was written");
  const auto perms = fs::status(file, ec).permissions();
  if (!ec) fs::permissions(tmp, perms, fs::perm_options::replace, ec);
#if defined(__APPLE__)
  // Finder tags, "where from" and the other extended attributes, and the access list, go with the file.
  copyfile(file.c_str(), tmp.c_str(), nullptr, COPYFILE_XATTR | COPYFILE_ACL);
#endif
#if !defined(_WIN32)
  if (const int fd = ::open(tmp.c_str(), O_RDONLY); fd >= 0) {
    ::fsync(fd);
    ::close(fd);
  }
#endif
  fs::rename(tmp, file, ec);
  if (ec) return fail("cannot replace the file (is it open in another program?)");
  return say(Embed::Done, "");
}

const char* cover_state_name(CoverState s) {
  switch (s) {
    case CoverState::None: return "none";
    case CoverState::Stored: return "stored";
    case CoverState::Own: return "own";
    case CoverState::Embedded: return "embedded";
    case CoverState::Unsupported: return "unsupported";
    case CoverState::Failed: return "failed";
    case CoverState::Unknown: break;
  }
  return "";
}

CoverState cover_state_from_name(const std::string& name) {
  for (CoverState s : {CoverState::None, CoverState::Stored, CoverState::Own, CoverState::Embedded, CoverState::Unsupported, CoverState::Failed})
    if (name == cover_state_name(s)) return s;
  return CoverState::Unknown;
}

Covers::Covers(std::string dir, std::shared_ptr<RateLimitedClient> http, std::string base_url)
    : dir_(slashes(std::move(dir))), http_(std::move(http)), base_(std::move(base_url)) {
  // The archive answers with a redirect to the Internet Archive's download servers, where the picture is.
  if (http_) http_->set_redirect_hosts({"archive.org"});
}

std::string Covers::url_of(const std::string& release_id) const { return base_ + "release/" + release_id + "/front-500"; }

std::string Covers::file_of(const std::string& release_id) const {
  if (!release_id_ok(release_id)) return {};
  std::error_code ec;
  for (const char* ext : {".jpg", ".png"}) {
    const std::string f = dir_ + "/" + release_id + ext;
    if (fs::is_regular_file(utf8_path(f), ec)) return f;
  }
  return {};
}

std::string Covers::file_for_track(const std::string& path) const {
  std::string id;
  if (!read_file(utf8_path(dir_ + "/by-file/" + path_key(path) + ".txt"), id, 64)) return {};
  return file_of(id);
}

bool Covers::fetch(const std::string& release_id, Outcome& out, const std::atomic<bool>* cancel) {
  const fs::path none = utf8_path(dir_ + "/" + release_id + ".none");
  std::error_code ec;
  if (const auto t = fs::last_write_time(none, ec); !ec) {
    if (fs::file_time_type::clock::now() - t < std::chrono::hours(24 * kNoCoverDays)) {
      out = {CoverState::None, "the archive has no front cover for this release"};
      return false;
    }
  }
  if (!http_) {
    out = {CoverState::Failed, "no network"};
    return false;
  }
  const HttpResponse r = http_->get(url_of(release_id), cancel);
  if (r.status == 200) {
    const std::string format = picture_format(r.body);
    if (!format.empty() && r.body.size() <= kMaxPictureBytes) {
      if (!write_file(utf8_path(dir_ + "/" + release_id + (format == "png" ? ".png" : ".jpg")), r.body)) {
        out = {CoverState::Failed, "cannot write to " + dir_};
        return false;
      }
      fs::remove(none, ec);
      return true;
    }
  }
  if (r.status == 404 || r.status == 200) {  // none, or something that is not a usable picture
    write_file(none, "");
    out = {CoverState::None, "the archive has no front cover for this release"};
    return false;
  }
  out = {CoverState::Failed, !r.error.empty() ? r.error : "HTTP " + std::to_string(r.status)};
  return false;
}

Covers::Outcome Covers::cover(const std::string& path, const std::string& release_id, bool embed, const std::atomic<bool>* cancel) {
  Outcome out;
  if (!release_id_ok(release_id)) return {CoverState::None, "no release"};
  const bool into_file = embed && is_mp3_name(path);
  std::string why;
  TagPicture tag = TagPicture::HasNot;
  if (into_file) {
    // Looked at before anything is asked: a file with its own picture needs none.
    tag = id3_picture_state(path, &why);
    if (tag == TagPicture::Has) return {CoverState::Own, "the file has a picture of its own"};
    if (tag == TagPicture::Unreadable) return {CoverState::Failed, why};
  }
  std::string file = file_of(release_id);
  if (file.empty()) {
    if (!fetch(release_id, out, cancel)) return out;
    file = file_of(release_id);
    if (file.empty()) return {CoverState::Failed, "cannot read " + dir_};
  }
  write_file(utf8_path(dir_ + "/by-file/" + path_key(path) + ".txt"), release_id);
  if (!into_file) return {CoverState::Stored, ""};
  if (tag == TagPicture::Unsupported) return {CoverState::Unsupported, "left unchanged: the file has " + why};
  std::string picture, message;
  if (!read_file(utf8_path(file), picture, kMaxPictureBytes)) return {CoverState::Failed, "cannot read " + file};
  switch (embed_id3_picture(path, picture, &message)) {
    case Embed::Done: return {CoverState::Embedded, ""};
    case Embed::HasPicture: return {CoverState::Own, message};
    case Embed::Unsupported: return {CoverState::Unsupported, message};
    case Embed::Error: break;
  }
  return {CoverState::Failed, message};
}

}  // namespace deckhand::metadata
