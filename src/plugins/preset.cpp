#include "deckhand/core/utf8_path.hpp"
#include "deckhand/plugins/preset.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace deckhand::plugins {
namespace fs = std::filesystem;

namespace {
constexpr std::size_t kHeader = 48;
constexpr int kMaxChunks = 64;

void put32(std::vector<std::uint8_t>& o, std::uint32_t v) {
  for (int k = 0; k < 4; ++k) o.push_back((std::uint8_t)(v >> (8 * k)));
}
void put64(std::vector<std::uint8_t>& o, std::uint64_t v) {
  for (int k = 0; k < 8; ++k) o.push_back((std::uint8_t)(v >> (8 * k)));
}
std::uint32_t get32(const std::uint8_t* p) {
  return (std::uint32_t)p[0] | ((std::uint32_t)p[1] << 8) | ((std::uint32_t)p[2] << 16) | ((std::uint32_t)p[3] << 24);
}
std::uint64_t get64(const std::uint8_t* p) { return (std::uint64_t)get32(p) | ((std::uint64_t)get32(p + 4) << 32); }

bool is_hex32(const std::string& s) {
  if (s.size() != 32) return false;
  for (char c : s)
    if (!std::isxdigit((unsigned char)c)) return false;
  return true;
}
std::string upper(std::string s) {
  for (char& c : s) c = (char)std::toupper((unsigned char)c);
  return s;
}
std::string xml_escape(const std::string& s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '&': o += "&amp;"; break;
      case '<': o += "&lt;"; break;
      case '>': o += "&gt;"; break;
      case '"': o += "&quot;"; break;
      default:
        if ((unsigned char)c >= 0x20 || c == '\t') o += c;
    }
  }
  return o;
}
bool fail(std::string* err, const char* m) {
  if (err) *err = m;
  return false;
}

fs::path to_path(const std::string& s) { return deckhand::utf8_path(s); }
std::string u8(const fs::path& p) {
  const auto s = p.u8string();
  return std::string(s.begin(), s.end());
}
std::string safe_part(std::string s) {  // one folder or file name component
  std::string o;
  for (char c : s) {
    if ((unsigned char)c < 0x20 || std::strchr("/\\:*?\"<>|", c)) c = '_';
    o += c;
  }
  while (!o.empty() && (o.front() == '.' || o.front() == ' ')) o.erase(o.begin());
  while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
  if (o.size() > 100) o.resize(100);
  return o;
}
const char* env_value(const char* k) {
  const char* v = std::getenv(k);
  return v && *v ? v : nullptr;
}
bool no_standard() {
  const char* v = env_value("DECKHAND_VST3_NO_STANDARD");
  return v && std::strcmp(v, "0") != 0;
}
std::string lower_ext(const fs::path& p) {
  std::string e = u8(p.extension());
  for (char& c : e) c = (char)std::tolower((unsigned char)c);
  return e;
}
}  // namespace

std::string vst3_preset_info_xml(const std::string& plugin_name, const std::string& name) {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<MetaInfo>\n  <Attribute id=\"PlugInName\" value=\"" + xml_escape(plugin_name) +
         "\" type=\"string\" flags=\"writeProtected\"/>\n  <Attribute id=\"Name\" value=\"" + xml_escape(name) + "\" type=\"string\"/>\n</MetaInfo>\n";
}

std::vector<std::uint8_t> vst3_preset_encode(const Vst3PresetFile& f) {
  std::vector<std::uint8_t> o;
  o.reserve(kHeader + f.component.size() + f.controller.size() + f.info_xml.size() + 128);
  o.insert(o.end(), {'V', 'S', 'T', '3'});
  put32(o, 1);
  const std::string id = upper(f.class_id);
  for (std::size_t i = 0; i < 32; ++i) o.push_back(i < id.size() ? (std::uint8_t)id[i] : (std::uint8_t)'0');
  put64(o, 0);  // list offset, patched below
  struct Entry {
    char id[4];
    std::uint64_t off, size;
  };
  std::vector<Entry> list;
  auto add = [&](const char* tag, const std::uint8_t* d, std::size_t n) {
    Entry e{{tag[0], tag[1], tag[2], tag[3]}, (std::uint64_t)o.size(), (std::uint64_t)n};
    o.insert(o.end(), d, d + n);
    list.push_back(e);
  };
  add("Comp", f.component.data(), f.component.size());
  if (!f.controller.empty()) add("Cont", f.controller.data(), f.controller.size());
  if (!f.info_xml.empty()) add("Info", reinterpret_cast<const std::uint8_t*>(f.info_xml.data()), f.info_xml.size());
  const std::uint64_t at = o.size();
  for (int k = 0; k < 8; ++k) o[40 + (std::size_t)k] = (std::uint8_t)(at >> (8 * k));
  o.insert(o.end(), {'L', 'i', 's', 't'});
  put32(o, (std::uint32_t)list.size());
  for (const Entry& e : list) {
    o.insert(o.end(), e.id, e.id + 4);
    put64(o, e.off);
    put64(o, e.size);
  }
  return o;
}

bool vst3_preset_decode(const std::uint8_t* d, std::size_t n, Vst3PresetFile& out, std::string* err) {
  out = Vst3PresetFile{};
  if (!d || n < kHeader + 8) return fail(err, "this is not a preset file (too short)");
  if (n > kVst3PresetMax) return fail(err, "the preset file is too large");
  if (std::memcmp(d, "VST3", 4) != 0) return fail(err, "this is not a preset file (bad header)");
  if (get32(d + 4) != 1) return fail(err, "unsupported preset file version");
  std::string id((const char*)d + 8, 32);
  if (!is_hex32(id)) return fail(err, "the preset file has a bad plug-in id");
  const std::uint64_t list_at = get64(d + 40);
  if (list_at < kHeader || list_at > n || n - list_at < 8) return fail(err, "the preset file is truncated (no chunk list)");
  const std::uint8_t* l = d + list_at;
  if (std::memcmp(l, "List", 4) != 0) return fail(err, "the preset file has a bad chunk list");
  const std::uint32_t count = get32(l + 4);
  if (count > (std::uint32_t)kMaxChunks || (n - list_at - 8) / 20 < count) return fail(err, "the preset file is truncated (chunk list)");
  bool have_comp = false, have_cont = false, have_info = false;
  for (std::uint32_t i = 0; i < count; ++i) {
    const std::uint8_t* e = l + 8 + (std::size_t)i * 20;
    const std::uint64_t off = get64(e + 4), size = get64(e + 12);
    if (off < kHeader || off > list_at || size > list_at - off) return fail(err, "the preset file is damaged (chunk out of range)");
    const std::uint8_t* b = d + off;
    if (std::memcmp(e, "Comp", 4) == 0 && !have_comp) {
      out.component.assign(b, b + size);
      have_comp = true;
    } else if (std::memcmp(e, "Cont", 4) == 0 && !have_cont) {
      out.controller.assign(b, b + size);
      have_cont = true;
    } else if (std::memcmp(e, "Info", 4) == 0 && !have_info) {
      out.info_xml.assign((const char*)b, (std::size_t)size);
      have_info = true;
    }
  }
  if (!have_comp) return fail(err, "the preset file has no component state");
  out.class_id = upper(id);
  return true;
}

std::string preset_extension(Format f) { return f == Format::Vst3 ? ".vstpreset" : ".aupreset"; }

std::vector<std::pair<std::string, std::string>> preset_folders(const PluginInfo& info) {
  std::vector<std::pair<std::string, std::string>> out;
#if defined(_WIN32)
  const char sep = ';';
#else
  const char sep = ':';
#endif
  if (const char* ov = env_value("DECKHAND_PRESET_PATH")) {
    std::string s = ov;
    std::size_t at = 0;
    while (at <= s.size()) {
      std::size_t e = s.find(sep, at);
      if (e == std::string::npos) e = s.size();
      if (e > at) out.push_back({s.substr(at, e - at), "override"});
      at = e + 1;
    }
  }
  if (no_standard()) return out;
  const std::string maker = safe_part(info.maker.empty() ? std::string("Unknown") : info.maker), name = safe_part(info.name);
  if (name.empty()) return out;
  const fs::path tail = to_path(maker) / to_path(name);
  auto add = [&](const fs::path& base, const char* scope) { out.push_back({u8(base / tail), scope}); };
#if defined(__APPLE__)
  if (const char* h = env_value("HOME")) add(fs::path(h) / "Library/Audio/Presets", "user");
  add("/Library/Audio/Presets", "system");
#elif defined(_WIN32)
  if (const char* u = env_value("USERPROFILE")) add(fs::path(u) / "Documents" / "VST3 Presets", "user");
  if (const char* p = env_value("PROGRAMDATA")) add(fs::path(p) / "VST3 Presets", "system");
#else
  if (const char* h = env_value("HOME")) add(fs::path(h) / ".vst3/presets", "user");
  add("/usr/local/share/vst3/presets", "system");
  add("/usr/share/vst3/presets", "system");
#endif
  return out;
}

std::vector<PresetFile> list_preset_files(const PluginInfo& info) {
  std::vector<PresetFile> out;
  const std::string ext = preset_extension(info.format);
  for (const auto& [dir, scope] : preset_folders(info)) {
    std::error_code ec;
    const fs::path root = to_path(dir);
    if (!fs::is_directory(root, ec)) continue;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end && out.size() < 2000; it.increment(ec)) {
      if (it.depth() >= 2) it.disable_recursion_pending();  // three levels: <folder>/a/b/file
      std::error_code e2;
      if (!it->is_regular_file(e2) || lower_ext(it->path()) != ext) continue;
      out.push_back({u8(it->path().stem()), u8(it->path()), scope});
    }
  }
  std::stable_sort(out.begin(), out.end(), [](const PresetFile& a, const PresetFile& b) { return a.name < b.name; });
  return out;
}

std::string preset_save_path(const PluginInfo& info, const std::string& s, std::string* err) {
  const std::string ext = preset_extension(info.format);
  if (s.empty() || s.find('\0') != std::string::npos || s.size() > 1024) {
    fail(err, "bad preset name");
    return {};
  }
  const bool is_path = s.find('/') != std::string::npos || s.find('\\') != std::string::npos;
  if (is_path) {
    fs::path p = to_path(s);
    if (p.filename().empty()) {
      fail(err, "bad preset file name");
      return {};
    }
    if (lower_ext(p) != ext) p += ext;
    return u8(p);
  }
  const std::string name = safe_part(s);
  if (name.empty()) {
    fail(err, "bad preset name");
    return {};
  }
  for (const auto& [dir, scope] : preset_folders(info))
    if (scope == "override" || scope == "user") return u8(to_path(dir) / to_path(name + ext));
  fail(err, "there is no folder to save presets in");
  return {};
}

bool preset_read_file(const std::string& path, std::vector<std::uint8_t>& out, std::string* err) {
  out.clear();
  std::error_code ec;
  const fs::path p = to_path(path);
  if (!fs::is_regular_file(p, ec)) return fail(err, "no such preset file");
  const std::uintmax_t sz = fs::file_size(p, ec);
  if (ec || sz > kVst3PresetMax) return fail(err, "the preset file is empty or too large");
  std::ifstream in(p, std::ios::binary);
  if (!in) return fail(err, "cannot read the preset file");
  out.resize((std::size_t)sz);
  in.read(reinterpret_cast<char*>(out.data()), (std::streamsize)sz);
  if ((std::uintmax_t)in.gcount() != sz) {
    out.clear();
    return fail(err, "cannot read the preset file");
  }
  return true;
}

bool preset_write_file(const std::string& path, const std::uint8_t* d, std::size_t n, std::string* err) {
  std::error_code ec;
  const fs::path p = to_path(path);
  if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
  fs::path tmp = p;
  tmp += ".tmp";
  {
    std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
    if (!o) return fail(err, "cannot write the preset file");
    o.write(reinterpret_cast<const char*>(d), (std::streamsize)n);
    o.flush();
    if (!o) {
      o.close();
      fs::remove(tmp, ec);
      return fail(err, "cannot write the preset file");
    }
  }
  fs::rename(tmp, p, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return fail(err, "cannot write the preset file");
  }
  return true;
}

}  // namespace deckhand::plugins
