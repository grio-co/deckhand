// VST3 backend: module loading, discovery and the PluginInstance for effects. Written against the plain C API header
// (third_party/vst3_c_api); no other SDK code. Platform differences are limited to loading a module (bundle on macOS, DLL on
// Windows, shared object on Linux) and the standard folders.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include <unordered_map>

#include "backend.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/plugins/editor.hpp"
#include "deckhand/plugins/preset.hpp"
#include "deckhand/plugins/vst3.hpp"

#if DH_PLUGINS_VST3

#include "vst3_host.hpp"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace deckhand::plugins {
namespace {

using namespace vst3;

// ---- small helpers -------------------------------------------------------------------------------------------------
std::string to_u8(const fs::path& p) {
  const auto s = p.u8string();
  return std::string(s.begin(), s.end());
}
fs::path from_u8(const std::string& s) { return deckhand::utf8_path(s); }

std::string clean_field(std::string s) {
  for (char& c : s)
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  return s;
}

bool set_err(std::string* e, const std::string& m) {
  if (e) *e = m;
  return false;
}

std::string lower(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> o;
  std::size_t a = 0;
  for (;;) {
    const std::size_t b = s.find(sep, a);
    if (b == std::string::npos) {
      o.push_back(s.substr(a));
      break;
    }
    o.push_back(s.substr(a, b - a));
    a = b + 1;
  }
  return o;
}

// Class ids: 32 hex digits = the four 32-bit words of the class id in their logical order (the way a plug-in writes it
// in source and in moduleinfo.json); the TUID byte layout differs between the COM-compatible Windows ABI and the rest.
bool tuid_from_hex(const std::string& hex, Steinberg_TUID out) {
  if (hex.size() != 32) return false;
  std::uint32_t w[4];
  for (int i = 0; i < 4; ++i) {
    char* end = nullptr;
    const std::string part = hex.substr((std::size_t)i * 8, 8);
    for (char c : part)
      if (!std::isxdigit((unsigned char)c)) return false;
    w[i] = (std::uint32_t)std::strtoul(part.c_str(), &end, 16);
  }
  unsigned char* b = reinterpret_cast<unsigned char*>(out);
#if SMTG_COM_COMPATIBLE
  b[0] = (unsigned char)(w[0]);
  b[1] = (unsigned char)(w[0] >> 8);
  b[2] = (unsigned char)(w[0] >> 16);
  b[3] = (unsigned char)(w[0] >> 24);
  b[4] = (unsigned char)(w[1] >> 16);
  b[5] = (unsigned char)(w[1] >> 24);
  b[6] = (unsigned char)(w[1]);
  b[7] = (unsigned char)(w[1] >> 8);
  for (int k = 0; k < 4; ++k) {
    b[8 + k] = (unsigned char)(w[2] >> (24 - 8 * k));
    b[12 + k] = (unsigned char)(w[3] >> (24 - 8 * k));
  }
#else
  for (int i = 0; i < 4; ++i)
    for (int k = 0; k < 4; ++k) b[i * 4 + k] = (unsigned char)(w[i] >> (24 - 8 * k));
#endif
  return true;
}

std::string tuid_to_hex(const Steinberg_TUID in) {
  const unsigned char* b = reinterpret_cast<const unsigned char*>(in);
  std::uint32_t w[4];
#if SMTG_COM_COMPATIBLE
  w[0] = (std::uint32_t)b[0] | ((std::uint32_t)b[1] << 8) | ((std::uint32_t)b[2] << 16) | ((std::uint32_t)b[3] << 24);
  w[1] = (std::uint32_t)b[6] | ((std::uint32_t)b[7] << 8) | ((std::uint32_t)b[4] << 16) | ((std::uint32_t)b[5] << 24);
  for (int i = 2; i < 4; ++i)
    w[i] = ((std::uint32_t)b[i * 4] << 24) | ((std::uint32_t)b[i * 4 + 1] << 16) | ((std::uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
#else
  for (int i = 0; i < 4; ++i)
    w[i] = ((std::uint32_t)b[i * 4] << 24) | ((std::uint32_t)b[i * 4 + 1] << 16) | ((std::uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
#endif
  char t[40];
  std::snprintf(t, sizeof t, "%08X%08X%08X%08X", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
  return t;
}

std::uint32_t pack_version(const std::string& v) {
  std::uint32_t parts[4] = {0, 0, 0, 0};
  int n = 0;
  std::size_t i = 0;
  while (i < v.size() && n < 4) {
    if (!std::isdigit((unsigned char)v[i])) break;
    unsigned long x = 0;
    while (i < v.size() && std::isdigit((unsigned char)v[i])) x = std::min(255ul, x * 10 + (unsigned long)(v[i++] - '0'));
    parts[n++] = (std::uint32_t)x;
    if (i < v.size() && v[i] == '.') ++i;
    else break;
  }
  if (n > 0) return (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
  std::uint32_t h = 2166136261u;  // not numeric: a hash still changes when the text does
  for (unsigned char c : v) h = (h ^ c) * 16777619u;
  return h;
}

bool has_token(const std::string& cats, const char* tok) {
  for (const std::string& t : split(cats, '|'))
    if (t == tok) return true;
  return false;
}
// Effects are "Audio Module Class" entries whose sub-categories name "Fx" (or say nothing) and not "Instrument".
bool is_effect_class(const std::string& category, const std::string& cats) {
  if (category != "Audio Module Class") return false;
  if (has_token(cats, "Instrument")) return false;
  return cats.empty() || has_token(cats, "Fx");
}

PluginInfo make_info(const std::string& path, const std::string& hex, const std::string& name, const std::string& vendor,
                     const std::string& cats, const std::string& version) {
  PluginInfo p;
  p.format = Format::Vst3;
  p.id = "vst3:" + hex;
  p.name = clean_field(name);
  p.maker = clean_field(vendor);
  p.type = clean_field(cats);
  p.path = path;
  p.version = pack_version(version);
  return p;
}

// ---- a lenient JSON reader for moduleinfo.json (trailing commas appear in the wild) ----------------------------------
struct Json {
  enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
  std::string s;
  double n = 0;
  std::vector<Json> a;
  std::vector<std::pair<std::string, Json>> o;
  const Json* get(const char* k) const {
    for (const auto& kv : o)
      if (kv.first == k) return &kv.second;
    return nullptr;
  }
  std::string str(const char* k) const {
    const Json* j = get(k);
    return j && j->kind == Str ? j->s : std::string();
  }
};
struct JsonReader {
  const std::string& t;
  std::size_t i = 0;
  bool ok = true;
  void ws() {
    while (i < t.size() && (std::isspace((unsigned char)t[i]))) ++i;
  }
  bool parse_string(std::string& out) {
    if (i >= t.size() || t[i] != '"') return ok = false;
    ++i;
    while (i < t.size() && t[i] != '"') {
      char c = t[i++];
      if (c == '\\' && i < t.size()) {
        const char e = t[i++];
        switch (e) {
          case 'n': out += '\n'; break;
          case 't': out += '\t'; break;
          case 'r': out += '\r'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'u': {
            unsigned v = 0;
            for (int k = 0; k < 4 && i < t.size(); ++k, ++i) v = v * 16 + (unsigned)(std::isdigit((unsigned char)t[i]) ? t[i] - '0' : (std::tolower((unsigned char)t[i]) - 'a' + 10) & 15);
            if (v < 0x80) out += (char)v;
            else if (v < 0x800) {
              out += (char)(0xC0 | (v >> 6));
              out += (char)(0x80 | (v & 0x3F));
            } else {
              out += (char)(0xE0 | (v >> 12));
              out += (char)(0x80 | ((v >> 6) & 0x3F));
              out += (char)(0x80 | (v & 0x3F));
            }
            break;
          }
          default: out += e; break;
        }
      } else {
        out += c;
      }
    }
    if (i >= t.size()) return ok = false;
    ++i;
    return true;
  }
  Json value(int depth) {
    Json j;
    ws();
    if (!ok || depth > 24 || i >= t.size()) {
      ok = false;
      return j;
    }
    const char c = t[i];
    if (c == '{') {
      ++i;
      j.kind = Json::Obj;
      for (;;) {
        ws();
        if (i < t.size() && t[i] == '}') {
          ++i;
          break;
        }
        std::string k;
        if (!parse_string(k)) return j;
        ws();
        if (i >= t.size() || t[i] != ':') {
          ok = false;
          return j;
        }
        ++i;
        Json v = value(depth + 1);
        if (!ok) return j;
        j.o.emplace_back(std::move(k), std::move(v));
        ws();
        if (i < t.size() && t[i] == ',') ++i;
      }
    } else if (c == '[') {
      ++i;
      j.kind = Json::Arr;
      for (;;) {
        ws();
        if (i < t.size() && t[i] == ']') {
          ++i;
          break;
        }
        Json v = value(depth + 1);
        if (!ok) return j;
        j.a.push_back(std::move(v));
        ws();
        if (i < t.size() && t[i] == ',') ++i;
      }
    } else if (c == '"') {
      j.kind = Json::Str;
      parse_string(j.s);
    } else if (c == '-' || std::isdigit((unsigned char)c)) {
      j.kind = Json::Num;
      char* end = nullptr;
      j.n = std::strtod(t.c_str() + i, &end);
      if (end == t.c_str() + i) ok = false;
      else i = (std::size_t)(end - t.c_str());
    } else if (t.compare(i, 4, "true") == 0) {
      j.kind = Json::Bool;
      j.n = 1;
      i += 4;
    } else if (t.compare(i, 5, "false") == 0) {
      j.kind = Json::Bool;
      i += 5;
    } else if (t.compare(i, 4, "null") == 0) {
      i += 4;
    } else {
      ok = false;
    }
    return j;
  }
};

// Reads <module>/Contents/Resources/moduleinfo.json. Returns false when there is none or it cannot be understood.
bool read_moduleinfo(const std::string& module, std::vector<PluginInfo>& out) {
  std::error_code ec;
  const fs::path mi = from_u8(module) / "Contents" / "Resources" / "moduleinfo.json";
  if (!fs::is_regular_file(mi, ec) || fs::file_size(mi, ec) > (4u << 20)) return false;
  std::ifstream in(mi, std::ios::binary);
  if (!in) return false;
  std::stringstream ss;
  ss << in.rdbuf();
  const std::string text = ss.str();
  JsonReader r{text};
  const Json root = r.value(0);
  if (!r.ok || root.kind != Json::Obj) return false;
  const Json* classes = root.get("Classes");
  if (!classes || classes->kind != Json::Arr) return false;
  std::string factory_vendor;
  if (const Json* fi = root.get("Factory Info")) factory_vendor = fi->str("Vendor");
  for (const Json& c : classes->a) {
    if (c.kind != Json::Obj) continue;
    std::string cats;
    if (const Json* sc = c.get("Sub Categories"); sc && sc->kind == Json::Arr)
      for (const Json& t : sc->a)
        if (t.kind == Json::Str) cats += (cats.empty() ? "" : "|") + t.s;
    if (!is_effect_class(c.str("Category"), cats)) continue;
    std::string hex = c.str("CID");
    for (char& ch : hex) ch = (char)std::toupper((unsigned char)ch);
    Steinberg_TUID tmp;
    if (!tuid_from_hex(hex, tmp)) continue;
    const std::string vendor = c.str("Vendor").empty() ? factory_vendor : c.str("Vendor");
    out.push_back(make_info(module, hex, c.str("Name"), vendor, cats, c.str("Version")));
  }
  return true;
}

// ---- module loading ------------------------------------------------------------------------------------------------
struct Module {
  std::string path;
  Steinberg_IPluginFactory* factory = nullptr;
#if defined(__APPLE__)
  CFBundleRef bundle = nullptr;
  bool (*exit_fn)() = nullptr;
#elif defined(_WIN32)
  HMODULE lib = nullptr;
  bool (*exit_fn)() = nullptr;
#else
  void* lib = nullptr;
  bool (*exit_fn)() = nullptr;
#endif
  bool open(const std::string& p, std::string* err);
  ~Module();
};

typedef Steinberg_IPluginFactory*(SMTG_STDMETHODCALLTYPE* GetFactoryFn)();

#if defined(__APPLE__)
bool Module::open(const std::string& p, std::string* err) {
  path = p;
  CFStringRef s = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)p.data(), (CFIndex)p.size(), kCFStringEncodingUTF8, false);
  if (!s) return set_err(err, "bad module path");
  CFURLRef url = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, s, kCFURLPOSIXPathStyle, true);
  CFRelease(s);
  if (!url) return set_err(err, "bad module path");
  bundle = CFBundleCreate(kCFAllocatorDefault, url);
  CFRelease(url);
  if (!bundle) return set_err(err, "not a bundle");
  if (!CFBundleLoadExecutable(bundle)) {
    CFRelease(bundle);
    bundle = nullptr;
    return set_err(err, "the module's code did not load");
  }
  auto entry = (bool (*)(CFBundleRef))CFBundleGetFunctionPointerForName(bundle, CFSTR("bundleEntry"));
  exit_fn = (bool (*)())CFBundleGetFunctionPointerForName(bundle, CFSTR("bundleExit"));
  auto get = (GetFactoryFn)CFBundleGetFunctionPointerForName(bundle, CFSTR("GetPluginFactory"));
  if (!entry || !get) {
    CFBundleUnloadExecutable(bundle);
    CFRelease(bundle);
    bundle = nullptr;
    return set_err(err, "not a VST3 module (missing entry points)");
  }
  if (!entry(bundle)) {
    CFBundleUnloadExecutable(bundle);
    CFRelease(bundle);
    bundle = nullptr;
    return set_err(err, "the module refused to start");
  }
  factory = get();
  if (!factory) return set_err(err, "the module has no plug-in factory");  // ~Module runs bundleExit
  return true;
}
Module::~Module() {
  if (factory) factory->lpVtbl->release(factory);
  factory = nullptr;
  if (bundle) {
    if (exit_fn) exit_fn();
    CFBundleUnloadExecutable(bundle);
    CFRelease(bundle);
  }
}
#else
fs::path binary_of(const fs::path& mod) {
  std::error_code ec;
  if (!fs::is_directory(mod, ec)) return mod;  // a single-file module
  const std::string stem = to_u8(mod.stem());
#if defined(_WIN32)
#if defined(_M_ARM64)
  const char* arches[] = {"arm64-win", "arm64ec-win", "x86_64-win"};
#else
  const char* arches[] = {"x86_64-win", "arm64ec-win"};
#endif
  for (const char* a : arches) {
    const fs::path c = mod / "Contents" / a / mod.filename();
    if (fs::is_regular_file(c, ec)) return c;
    const fs::path d = mod / "Contents" / a / (stem + ".vst3");
    if (fs::is_regular_file(d, ec)) return d;
  }
#else
#if defined(__aarch64__)
  const char* arches[] = {"aarch64-linux"};
#elif defined(__arm__)
  const char* arches[] = {"armv7l-linux", "arm-linux"};
#elif defined(__i386__)
  const char* arches[] = {"i386-linux"};
#else
  const char* arches[] = {"x86_64-linux"};
#endif
  for (const char* a : arches) {
    const fs::path c = mod / "Contents" / a / (stem + ".so");
    if (fs::is_regular_file(c, ec)) return c;
  }
#endif
  return {};
}

#if defined(_WIN32)
bool Module::open(const std::string& p, std::string* err) {
  path = p;
  const fs::path bin = binary_of(from_u8(p));
  if (bin.empty()) return set_err(err, "no module binary for this platform");
  // A file that is not a loadable image (or a missing dependency) must fail with an error code, never with a modal "bad image" or
  // "missing DLL" box that nobody can answer (a headless CI machine, a scan running behind the UI).
  DWORD old_mode = 0;
  const BOOL have_mode = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &old_mode);
  lib = LoadLibraryW(bin.wstring().c_str());
  if (have_mode) SetThreadErrorMode(old_mode, nullptr);
  if (!lib) return set_err(err, "the module's code did not load");
  auto entry = (bool (*)())GetProcAddress(lib, "InitDll");
  exit_fn = (bool (*)())GetProcAddress(lib, "ExitDll");
  auto get = (GetFactoryFn)GetProcAddress(lib, "GetPluginFactory");
  if (!get) {
    FreeLibrary(lib);
    lib = nullptr;
    exit_fn = nullptr;
    return set_err(err, "not a VST3 module (no GetPluginFactory)");
  }
  if (entry && !entry()) {
    FreeLibrary(lib);
    lib = nullptr;
    exit_fn = nullptr;
    return set_err(err, "the module refused to start");
  }
  factory = get();
  if (!factory) return set_err(err, "the module has no plug-in factory");
  return true;
}
Module::~Module() {
  if (factory) factory->lpVtbl->release(factory);
  factory = nullptr;
  if (lib) {
    if (exit_fn) exit_fn();
    FreeLibrary(lib);
  }
}
#else
bool Module::open(const std::string& p, std::string* err) {
  path = p;
  const fs::path bin = binary_of(from_u8(p));
  if (bin.empty()) return set_err(err, "no module binary for this platform");
  lib = dlopen(bin.c_str(), RTLD_LAZY | RTLD_LOCAL);
  if (!lib) return set_err(err, "the module's code did not load");
  auto entry = (bool (*)(void*))dlsym(lib, "ModuleEntry");
  exit_fn = (bool (*)())dlsym(lib, "ModuleExit");
  auto get = (GetFactoryFn)dlsym(lib, "GetPluginFactory");
  if (!get) {
    dlclose(lib);
    lib = nullptr;
    exit_fn = nullptr;
    return set_err(err, "not a VST3 module (no GetPluginFactory)");
  }
  if (entry && !entry(lib)) {
    dlclose(lib);
    lib = nullptr;
    exit_fn = nullptr;
    return set_err(err, "the module refused to start");
  }
  factory = get();
  if (!factory) return set_err(err, "the module has no plug-in factory");
  return true;
}
Module::~Module() {
  if (factory) factory->lpVtbl->release(factory);
  factory = nullptr;
  if (lib) {
    if (exit_fn) exit_fn();
    dlclose(lib);
  }
}
#endif
#endif

// One loaded copy per path; instances share it and the last one out unloads it.
std::mutex g_mod_mx;
std::unordered_map<std::string, std::weak_ptr<Module>> g_mods;

std::shared_ptr<Module> acquire_module(const std::string& path, std::string* err) {
  std::lock_guard<std::mutex> lk(g_mod_mx);
  auto it = g_mods.find(path);
  if (it != g_mods.end())
    if (auto m = it->second.lock()) return m;
  auto m = std::make_shared<Module>();
  if (!m->open(path, err)) return nullptr;
  g_mods[path] = m;
  return m;
}

template <class T>
T* query(void* unk, const Steinberg_TUID iid) {
  if (!unk) return nullptr;
  auto* u = static_cast<Steinberg_FUnknown*>(unk);
  void* o = nullptr;
  if (u->lpVtbl->queryInterface(u, iid, &o) != Steinberg_kResultOk) return nullptr;
  return static_cast<T*>(o);
}
template <class T>
void rel(T*& p) {
  if (p) {
    auto* u = reinterpret_cast<Steinberg_FUnknown*>(p);
    u->lpVtbl->release(u);
    p = nullptr;
  }
}

// Lists the effect classes of a loaded module.
void list_factory(Module& m, std::vector<PluginInfo>& out) {
  Steinberg_IPluginFactory* f = m.factory;
  Steinberg_PFactoryInfo fi{};
  f->lpVtbl->getFactoryInfo(f, &fi);
  if (auto* f3 = query<Steinberg_IPluginFactory3>(f, Steinberg_IPluginFactory3_iid)) {
    f3->lpVtbl->setHostContext(f3, host_unknown());
    rel(f3);
  }
  auto* f2 = query<Steinberg_IPluginFactory2>(f, Steinberg_IPluginFactory2_iid);
  const int n = std::min<int>(f->lpVtbl->countClasses(f), 512);
  for (int i = 0; i < n; ++i) {
    std::string category, name, cats, vendor, version;
    Steinberg_TUID cid;
    bool got = false;
    if (f2) {
      Steinberg_PClassInfo2 ci{};
      if (f2->lpVtbl->getClassInfo2(f2, i, &ci) == Steinberg_kResultOk) {
        std::memcpy(cid, ci.cid, 16);
        category = std::string(ci.category, strnlen(ci.category, sizeof ci.category));
        name = std::string(ci.name, strnlen(ci.name, sizeof ci.name));
        cats = std::string(ci.subCategories, strnlen(ci.subCategories, sizeof ci.subCategories));
        vendor = std::string(ci.vendor, strnlen(ci.vendor, sizeof ci.vendor));
        version = std::string(ci.version, strnlen(ci.version, sizeof ci.version));
        got = true;
      }
    }
    if (!got) {
      Steinberg_PClassInfo ci{};
      if (f->lpVtbl->getClassInfo(f, i, &ci) != Steinberg_kResultOk) continue;
      std::memcpy(cid, ci.cid, 16);
      category = std::string(ci.category, strnlen(ci.category, sizeof ci.category));
      name = std::string(ci.name, strnlen(ci.name, sizeof ci.name));
    }
    if (!is_effect_class(category, cats)) continue;
    if (vendor.empty()) vendor = std::string(fi.vendor, strnlen(fi.vendor, sizeof fi.vendor));
    out.push_back(make_info(m.path, tuid_to_hex(cid), name, vendor, cats, version));
  }
  rel(f2);
}

// ---- discovery -----------------------------------------------------------------------------------------------------
std::mutex g_helper_mx;
std::string g_helper;
bool g_helper_set = false;

std::string running_exe_dir() {
#if defined(__APPLE__)
  char buf[4096];
  std::uint32_t n = sizeof buf;
  if (_NSGetExecutablePath(buf, &n) != 0) return {};
  std::error_code ec;
  const fs::path p = fs::weakly_canonical(fs::path(buf), ec);
  return to_u8((ec ? fs::path(buf) : p).parent_path());
#elif defined(_WIN32)
  wchar_t buf[4096];
  const DWORD n = GetModuleFileNameW(nullptr, buf, 4096);
  if (n == 0 || n >= 4096) return {};
  return to_u8(fs::path(buf).parent_path());
#else
  std::error_code ec;
  const fs::path p = fs::read_symlink("/proc/self/exe", ec);
  return ec ? std::string() : to_u8(p.parent_path());
#endif
}

std::string scan_helper_exe() {
  std::string exe;
  {
    std::lock_guard<std::mutex> lk(g_helper_mx);
    if (g_helper_set) exe = g_helper;
  }
  if (exe.empty() && !g_helper_set) {
    if (const char* e = std::getenv("DECKHAND_PLUGIN_PROBE")) exe = e;
    if (exe.empty()) {
      const std::string d = running_exe_dir();
      if (!d.empty())
#if defined(_WIN32)
        exe = d + "\\deckhand-plugin-probe.exe";
#else
        exe = d + "/deckhand-plugin-probe";
#endif
    }
  }
  std::error_code ec;
  if (exe.empty() || !fs::is_regular_file(from_u8(exe), ec)) return {};
  return exe;
}

bool is_vst3_name(const fs::path& p) { return lower(to_u8(p.extension())) == ".vst3"; }

void collect_modules(const fs::path& dir, int depth, std::vector<std::string>& out) {
  std::error_code ec;
  std::vector<fs::path> entries;
  for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
    entries.push_back(it->path());
  std::sort(entries.begin(), entries.end());
  for (const fs::path& p : entries) {
    std::error_code e2;
    if (is_vst3_name(p)) {
      out.push_back(to_u8(p));
    } else if (depth < 4 && fs::is_directory(p, e2) && !fs::is_symlink(p, e2)) {
      collect_modules(p, depth + 1, out);
    }
  }
}

// Class lines from the helper: "C\t<hex>\t<name>\t<vendor>\t<subcategories>\t<version>"
void parse_helper_lines(const std::string& module, const std::string& text, std::vector<PluginInfo>& out) {
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("C\t", 0) != 0) continue;
    const auto f = split(line, '\t');
    if (f.size() != 6) continue;
    Steinberg_TUID tmp;
    if (!tuid_from_hex(f[1], tmp)) continue;
    out.push_back(make_info(module, f[1], f[2], f[3], f[4], ""));
    out.back().version = (std::uint32_t)std::strtoul(f[5].c_str(), nullptr, 10);  // the helper prints the packed number
  }
}

std::string env_or_empty(const char* n) {
  const char* v = std::getenv(n);
  return v ? v : "";
}

}  // namespace

void set_scan_helper(const std::string& exe) {
  std::lock_guard<std::mutex> lk(g_helper_mx);
  g_helper = exe;
  g_helper_set = true;
}

std::vector<std::string> vst3_search_dirs() {
  std::vector<std::string> d;
  const bool standard = env_or_empty("DECKHAND_VST3_NO_STANDARD").empty();  // tests: only $DECKHAND_VST3_PATH
  if (standard) {
#if defined(__APPLE__)
  d.push_back("/Library/Audio/Plug-Ins/VST3");
  if (!env_or_empty("HOME").empty()) d.push_back(env_or_empty("HOME") + "/Library/Audio/Plug-Ins/VST3");
#elif defined(_WIN32)
  if (!env_or_empty("COMMONPROGRAMFILES").empty()) d.push_back(env_or_empty("COMMONPROGRAMFILES") + "\\VST3");
  if (!env_or_empty("LOCALAPPDATA").empty()) d.push_back(env_or_empty("LOCALAPPDATA") + "\\Programs\\Common\\VST3");
#else
  if (!env_or_empty("HOME").empty()) d.push_back(env_or_empty("HOME") + "/.vst3");
  d.push_back("/usr/lib/vst3");
  d.push_back("/usr/local/lib/vst3");
#endif
  }
  const std::string extra = env_or_empty("DECKHAND_VST3_PATH");
#if defined(_WIN32)
  const char sep = ';';
#else
  const char sep = ':';
#endif
  if (!extra.empty())
    for (const std::string& e : split(extra, sep))
      if (!e.empty()) d.push_back(e);
  return d;
}

bool vst3_list_module(const std::string& module_path, std::vector<PluginInfo>& out, std::string* err) {
  auto m = acquire_module(module_path, err);
  if (!m) return false;
  list_factory(*m, out);
  return true;
}

std::vector<PluginInfo> vst3_scan_folders(const std::vector<std::string>& dirs, bool allow_load) {
  std::vector<PluginInfo> all;
  std::vector<std::string> modules;
  for (const std::string& d : dirs) collect_modules(from_u8(d), 0, modules);
  const std::string helper = allow_load ? scan_helper_exe() : std::string();
  for (const std::string& mod : modules) {
    if (read_moduleinfo(mod, all)) continue;
    if (!allow_load) continue;
    if (!helper.empty()) {
      std::string text;
      int code = 0;
      if (run_helper(helper, {"--list-vst3", mod}, 8000, &text, &code).empty() && code == 0) parse_helper_lines(mod, text, all);
    }
    // No helper: a module without a moduleinfo.json is left out. The scanning process never loads a module itself.
  }
  return all;
}

std::vector<PluginInfo> vst3_scan() {
  std::vector<PluginInfo> all = vst3_scan_folders(vst3_search_dirs(), true);
  std::vector<PluginInfo> uniq;
  for (auto& p : all)
    if (std::none_of(uniq.begin(), uniq.end(), [&](const PluginInfo& q) { return q.id == p.id; })) uniq.push_back(std::move(p));
  return uniq;
}

std::string vst3_fingerprint() {
  std::vector<std::string> modules;
  for (const std::string& d : vst3_search_dirs()) collect_modules(from_u8(d), 0, modules);
  std::uint64_t h = 1469598103934665603ull;
  auto mix = [&](const std::string& s) {
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
  };
  for (const std::string& m : modules) {
    mix(m);
    std::error_code ec;
    const auto t = fs::last_write_time(from_u8(m), ec);
    if (!ec) mix(std::to_string((long long)t.time_since_epoch().count()));
  }
  char b[64];
  std::snprintf(b, sizeof b, "vst3.1|%zu|%016llx", modules.size(), (unsigned long long)h);
  return b;
}

bool vst3_describe(const std::string& path, const std::string& id, PluginInfo& out, std::string* err) {
  std::vector<PluginInfo> got;
  std::string e;
  if (!vst3_list_module(path, got, &e)) return set_err(err, e);
  for (const PluginInfo& p : got)
    if (p.id == id) {
      out = p;
      return true;
    }
  if (err) *err = "the module has no such effect class";
  return false;
}

// Helper-side: prints the classes of one module for the scanner.
int vst3_list_main(const std::string& module) {
  std::vector<PluginInfo> got;
  std::string err;
  if (!vst3_list_module(module, got, &err)) {
    std::printf("fail %s\n", err.c_str());
    return 1;
  }
  for (const PluginInfo& p : got)
    std::printf("C\t%s\t%s\t%s\t%s\t%s\n", p.id.substr(5).c_str(), clean_field(p.name).c_str(), clean_field(p.maker).c_str(), clean_field(p.type).c_str(),
                std::to_string(p.version).c_str());
  std::fflush(stdout);
  return 0;
}

// ---- the instance --------------------------------------------------------------------------------------------------
namespace {

constexpr int kOutQueues = 64;

#if defined(__APPLE__)
// ---- the plug-in's window (IPlugView) ------------------------------------------------------------------------------------
// Main thread only (PluginEditor contract). The view comes from the edit controller (createView("editor")); the window
// layer supplies the NSView it goes into. The frame object answers resizeView.
class Vst3Editor;
struct Vst3Frame {
  Steinberg_IPlugFrameVtbl* lpVtbl;
  std::atomic<int> rc{1};
  Vst3Editor* owner = nullptr;
};
Steinberg_tresult DH_STD fr_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_IPlugFrame_iid)) {
    ++static_cast<Vst3Frame*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_uint32 DH_STD fr_add(void* s) { return (Steinberg_uint32)++static_cast<Vst3Frame*>(s)->rc; }
Steinberg_uint32 DH_STD fr_rel(void* s) { return (Steinberg_uint32)--static_cast<Vst3Frame*>(s)->rc; }  // owned by the editor, never freed here
Steinberg_tresult DH_STD fr_resize(void* s, Steinberg_IPlugView* view, Steinberg_ViewRect* r);
Steinberg_IPlugFrameVtbl g_frame_vt = {&fr_qi, &fr_add, &fr_rel, &fr_resize};

class Vst3Editor final : public PluginEditor {
 public:
  explicit Vst3Editor(Steinberg_IPlugView* view) : view_(view) {
    frame_.lpVtbl = &g_frame_vt;
    frame_.owner = this;
    Steinberg_ViewRect r{};
    if (view_->lpVtbl->getSize(view_, &r) == Steinberg_kResultOk) size_ = {r.right - r.left, r.bottom - r.top};
    can_resize_ = view_->lpVtbl->canResize(view_) == Steinberg_kResultTrue;
  }
  ~Vst3Editor() override { close(); }

  bool attach(void* parent, std::string* err) override {
    if (!view_) return false;
    view_->lpVtbl->setFrame(view_, reinterpret_cast<Steinberg_IPlugFrame*>(&frame_));
    frame_set_ = true;
    if (view_->lpVtbl->attached(view_, parent, Steinberg_kPlatformTypeNSView) != Steinberg_kResultOk) {
      if (err) *err = "the plug-in refused to attach its view";
      return false;
    }
    attached_ = true;
    Steinberg_ViewRect r{};
    if (view_->lpVtbl->getSize(view_, &r) == Steinberg_kResultOk) size_ = {r.right - r.left, r.bottom - r.top};
    return true;
  }
  EditorSize size() const override { return size_; }
  bool resizable() const override { return can_resize_; }
  EditorSize constrain(EditorSize want) override {
    if (!view_ || !can_resize_) return size_;
    Steinberg_ViewRect r{0, 0, want.width, want.height};
    if (view_->lpVtbl->checkSizeConstraint(view_, &r) != Steinberg_kResultOk) return want;
    return {r.right - r.left, r.bottom - r.top};
  }
  void host_resized(EditorSize s) override {
    if (!view_ || !attached_) return;
    Steinberg_ViewRect r{0, 0, s.width, s.height};
    view_->lpVtbl->onSize(view_, &r);
    size_ = s;
  }
  void close() override {
    if (!view_) return;
    if (attached_) view_->lpVtbl->removed(view_);
    attached_ = false;
    if (frame_set_) view_->lpVtbl->setFrame(view_, nullptr);
    frame_set_ = false;
    view_->lpVtbl->release(view_);
    view_ = nullptr;
  }

  // IPlugFrame::resizeView
  Steinberg_tresult plugin_resized(const Steinberg_ViewRect& r) {
    const EditorSize want{r.right - r.left, r.bottom - r.top};
    if (want.width <= 0 || want.height <= 0) return Steinberg_kInvalidArgument;
    EditorSize got = want;
    if (on_plugin_resize) got = on_plugin_resize(want);
    size_ = got;
    if (view_ && attached_) {
      Steinberg_ViewRect n{0, 0, got.width, got.height};
      view_->lpVtbl->onSize(view_, &n);  // the host tells the view the size it ended up with
    }
    return Steinberg_kResultOk;
  }
  Steinberg_IPlugView* view() const { return view_; }

 private:
  Steinberg_IPlugView* view_ = nullptr;
  Vst3Frame frame_;
  EditorSize size_{};
  bool can_resize_ = false, attached_ = false, frame_set_ = false;
};
Steinberg_tresult DH_STD fr_resize(void* s, Steinberg_IPlugView* view, Steinberg_ViewRect* r) {
  Vst3Editor* e = static_cast<Vst3Frame*>(s)->owner;
  if (!e || !r || (view && e->view() && view != e->view())) return Steinberg_kInvalidArgument;
  return e->plugin_resized(*r);
}
#endif

class Vst3Instance final : public PluginInstance, public HandlerSink {
 public:
  ~Vst3Instance() override {
    detail::editor_release(this);  // the plug-in's window goes before the plug-in
    close();
  }

  bool open(const PluginInfo& info, double sr, int max_block, std::string* err);

  const PluginInfo& info() const override { return info_; }
  double sample_rate() const override { return sr_; }
  int max_block() const override { return max_block_; }

  void process(const float* const* in, float* const* out, int frames) override;
  void set_bypass(bool on) override { bypass_.store(on, std::memory_order_relaxed); }
  bool bypass() const override { return bypass_.load(std::memory_order_relaxed); }
  double tail_seconds() const override {
    if (!proc_) return 0;
    const std::uint32_t t = proc_->lpVtbl->getTailSamples(proc_);
    if (t == Steinberg_Vst_kNoTail) return 0;
    if (t == Steinberg_Vst_kInfiniteTail) return 10.0;
    return (double)t / sr_;
  }
  int latency_frames() const override { return proc_ ? (int)proc_->lpVtbl->getLatencySamples(proc_) : 0; }
  double latency_seconds() const override { return (double)latency_frames() / sr_; }
  void reset() override;
  std::uint64_t render_errors() const override { return errors_.load(std::memory_order_relaxed); }

  const std::vector<ParamInfo>& params() const override { return params_; }
  int param_index(std::uint32_t id) const override {
    const auto it = index_.find(id);
    return it == index_.end() ? -1 : it->second;
  }
  bool set_plain(std::uint32_t id, double v) override {
    const int i = param_index(id);
    return i >= 0 && set_norm(id, to_norm(id, v));
  }
  bool set_norm(std::uint32_t id, double n) override {
    const int i = param_index(id);
    if (i < 0 || !std::isfinite(n)) return false;
    n = n < 0 ? 0 : n > 1 ? 1 : n;
    cur_[(std::size_t)i].store(n, std::memory_order_relaxed);
    cdirty_[(std::size_t)i].store(1, std::memory_order_relaxed);
    dirty_[(std::size_t)i].store(1, std::memory_order_release);
    any_dirty_.store(true, std::memory_order_release);
    return true;
  }
  double get_plain(std::uint32_t id) const override { return to_plain(id, get_norm(id)); }
  double get_norm(std::uint32_t id) const override {
    const int i = param_index(id);
    return i < 0 ? 0 : cur_[(std::size_t)i].load(std::memory_order_relaxed);
  }
  double to_norm(std::uint32_t id, double plain) const override {
    return ctrl_ ? ctrl_->lpVtbl->plainParamToNormalized(ctrl_, id, plain) : plain;
  }
  double to_plain(std::uint32_t id, double norm) const override {
    return ctrl_ ? ctrl_->lpVtbl->normalizedParamToPlain(ctrl_, id, norm) : norm;
  }
  std::string value_string(std::uint32_t id, double plain) const override {
    if (!ctrl_) return {};
    const_cast<Vst3Instance*>(this)->sync_controller();
    Steinberg_Vst_String128 s{};
    if (ctrl_->lpVtbl->getParamStringByValue(ctrl_, id, to_norm(id, plain), s) != Steinberg_kResultOk) return {};
    return u16_to_u8(s, 128);
  }
  void flush_params() override;

  bool save_state(std::vector<std::uint8_t>& out) override;
  bool restore_state(const std::uint8_t* data, std::size_t size) override;
  std::vector<PresetInfo> presets() override;  // the program list of the unit that owns the program-change parameter (IUnitInfo)
  bool load_preset(int number) override;       // sets that parameter on controller and processor
  int current_preset() override;
  bool save_preset_file(const std::string& path, const std::string& name, std::string* err) override;
  bool load_preset_file(const std::string& path, std::string* err) override;

  void set_transport(const HostTransport& t) override {
    tempo_.store(t.tempo_bpm, std::memory_order_relaxed);
    beat_.store(t.beat, std::memory_order_relaxed);
    playing_.store(t.playing, std::memory_order_relaxed);
    transport_new_.store(true, std::memory_order_release);
  }
  bool query_host_transport(HostTransport& t) override {
    t.tempo_bpm = last_tempo_.load(std::memory_order_relaxed);
    t.beat = last_beat_.load(std::memory_order_relaxed);
    t.playing = last_playing_.load(std::memory_order_relaxed);
    return processed_.load(std::memory_order_relaxed);
  }

  EditorSupport editor_support(std::string* reason) const override {
#if defined(__APPLE__)
    if (ctrl_) return EditorSupport::Maybe;  // createView is a main-thread call: the answer comes with the first open
    if (reason) *reason = "this plug-in has no edit controller";
    return EditorSupport::No;
#else
    return PluginInstance::editor_support(reason);
#endif
  }
  std::unique_ptr<PluginEditor> create_editor(std::string* err) override {
#if defined(__APPLE__)
    if (!ctrl_) {
      if (err) *err = "this plug-in has no window";
      return nullptr;
    }
    Steinberg_IPlugView* v = ctrl_->lpVtbl->createView(ctrl_, "editor");
    if (!v) {
      if (err) *err = "this plug-in has no window";
      return nullptr;
    }
    if (v->lpVtbl->isPlatformTypeSupported(v, Steinberg_kPlatformTypeNSView) != Steinberg_kResultTrue) {
      v->lpVtbl->release(v);
      if (err) *err = "this plug-in's window does not support macOS";
      return nullptr;
    }
    return std::make_unique<Vst3Editor>(v);
#else
    return PluginInstance::create_editor(err);
#endif
  }
  void set_edit_listener(std::function<void()> f) override {
    auto p = f ? std::make_shared<std::function<void()>>(std::move(f)) : nullptr;
    std::lock_guard<std::mutex> lk(listener_mx_);
    listener_ = std::move(p);
  }

  // HandlerSink (controller -> host, any thread)
  void on_perform_edit(std::uint32_t id, double norm) override {
    const int i = param_index(id);
    if (i < 0) return;
    cur_[(std::size_t)i].store(norm < 0 ? 0 : norm > 1 ? 1 : norm, std::memory_order_relaxed);
    dirty_[(std::size_t)i].store(1, std::memory_order_release);
    any_dirty_.store(true, std::memory_order_release);
    std::shared_ptr<std::function<void()>> l;
    {
      std::lock_guard<std::mutex> lk(listener_mx_);
      l = listener_;
    }
    if (l) (*l)();
  }
  void on_restart(std::int32_t flags) override {
    if (flags & Steinberg_Vst_RestartFlags_kParamValuesChanged) reread_.store(true, std::memory_order_relaxed);
  }

 private:
  void close();
  bool read_params();
  void sync_controller();
  void reread_values();
  int run_block(const float* const* in, float* const* out, int n);  // one block <= max_block_, returns kResult

  PluginInfo info_;
  double sr_ = 48000;
  int max_block_ = 512;
  std::shared_ptr<Module> mod_;
  Steinberg_Vst_IComponent* comp_ = nullptr;
  Steinberg_Vst_IAudioProcessor* proc_ = nullptr;
  Steinberg_Vst_IEditController* ctrl_ = nullptr;
  Steinberg_Vst_IConnectionPoint* cp_comp_ = nullptr;
  Steinberg_Vst_IConnectionPoint* cp_ctrl_ = nullptr;
  bool separate_ctrl_ = false, comp_init_ = false, ctrl_init_ = false, active_ = false, processing_ = false, connected_ = false;
  int n_in_buses_ = 0, n_out_buses_ = 0;

  std::vector<ParamInfo> params_;
  std::unordered_map<std::uint32_t, int> index_;
  std::unique_ptr<std::atomic<double>[]> cur_;
  std::unique_ptr<std::atomic<std::uint8_t>[]> dirty_, cdirty_;  // dirty_: not yet sent to the processor; cdirty_: not yet on the controller
  std::atomic<bool> any_dirty_{false}, reread_{false};
  // the program-change parameter (not in params_): a selected program travels to the processor as one parameter-change point
  bool has_prog_ = false;
  std::uint32_t prog_param_ = 0;
  int prog_steps_ = 0;
  Steinberg_Vst_UnitID prog_unit_ = 0;
  std::atomic<bool> prog_pending_{false};
  std::atomic<double> prog_norm_{0};

  std::atomic<bool> bypass_{false};
  std::atomic<std::uint64_t> errors_{0};
  std::mutex proc_mx_;  // process() only try-locks it (a busy lock = this block passes through); flush_params() holds it
  std::mutex listener_mx_;
  std::shared_ptr<std::function<void()>> listener_;

  // process-side state (audio thread only after open)
  std::vector<float> ibuf_[2], obuf_[2];
  float* ip_[2] = {nullptr, nullptr};
  float* op_[2] = {nullptr, nullptr};
  std::vector<Steinberg_Vst_AudioBusBuffers> in_bufs_, out_bufs_;
  std::unique_ptr<PChanges> in_changes_, out_changes_;
  Steinberg_Vst_ProcessContext ctx_{};
  Steinberg_Vst_ProcessData data_{};
  Handler handler_;
  std::unordered_map<std::uint32_t, int> out_index_;

  std::atomic<double> tempo_{0}, beat_{0};
  std::atomic<bool> playing_{false}, transport_new_{false};
  double run_tempo_ = 0, run_beat_ = 0;
  bool run_playing_ = false;
  std::int64_t run_samples_ = 0;
  std::atomic<double> last_tempo_{0}, last_beat_{0};
  std::atomic<bool> last_playing_{false}, processed_{false};
};

std::string str_of(const Steinberg_Vst_String128 s) { return u16_to_u8(s, 128); }

bool Vst3Instance::open(const PluginInfo& info, double sr, int max_block, std::string* err) {
  auto fail = [&](const std::string& m) {
    if (err) *err = m;
    close();
    return false;
  };
  info_ = info;
  sr_ = sr;
  max_block_ = max_block;
  if (info.path.empty() || info.id.rfind("vst3:", 0) != 0) return fail("not a VST3 plug-in description");
  Steinberg_TUID cid;
  if (!tuid_from_hex(info.id.substr(5), cid)) return fail("bad class id");
  std::string merr;
  mod_ = acquire_module(info.path, &merr);
  if (!mod_) return fail(merr.empty() ? "the module did not load" : merr);
  handler_.sink = this;

  Steinberg_IPluginFactory* f = mod_->factory;
  if (auto* f3 = query<Steinberg_IPluginFactory3>(f, Steinberg_IPluginFactory3_iid)) {
    f3->lpVtbl->setHostContext(f3, host_unknown());
    rel(f3);
  }
  void* obj = nullptr;
  if (f->lpVtbl->createInstance(f, cid, Steinberg_Vst_IComponent_iid, &obj) != Steinberg_kResultOk || !obj) return fail("the plug-in could not be created");
  comp_ = static_cast<Steinberg_Vst_IComponent*>(obj);
  if (comp_->lpVtbl->initialize(comp_, host_unknown()) != Steinberg_kResultOk) return fail("the plug-in refused to initialise");
  comp_init_ = true;
  proc_ = query<Steinberg_Vst_IAudioProcessor>(comp_, Steinberg_Vst_IAudioProcessor_iid);
  if (!proc_) return fail("the plug-in is not an audio processor");

  // controller: the component itself, or a separate class
  ctrl_ = query<Steinberg_Vst_IEditController>(comp_, Steinberg_Vst_IEditController_iid);
  if (!ctrl_) {
    Steinberg_TUID ccid;
    if (comp_->lpVtbl->getControllerClassId(comp_, ccid) == Steinberg_kResultOk) {
      void* co = nullptr;
      if (f->lpVtbl->createInstance(f, ccid, Steinberg_Vst_IEditController_iid, &co) == Steinberg_kResultOk && co) {
        ctrl_ = static_cast<Steinberg_Vst_IEditController*>(co);
        separate_ctrl_ = true;
        if (ctrl_->lpVtbl->initialize(ctrl_, host_unknown()) != Steinberg_kResultOk) return fail("the plug-in's controller refused to initialise");
        ctrl_init_ = true;
      }
    }
  }
  if (!ctrl_) return fail("the plug-in has no controller");
  ctrl_->lpVtbl->setComponentHandler(ctrl_, reinterpret_cast<Steinberg_Vst_IComponentHandler*>(&handler_));
  if (separate_ctrl_) {
    cp_comp_ = query<Steinberg_Vst_IConnectionPoint>(comp_, Steinberg_Vst_IConnectionPoint_iid);
    cp_ctrl_ = query<Steinberg_Vst_IConnectionPoint>(ctrl_, Steinberg_Vst_IConnectionPoint_iid);
    if (cp_comp_ && cp_ctrl_) {
      cp_comp_->lpVtbl->connect(cp_comp_, cp_ctrl_);
      cp_ctrl_->lpVtbl->connect(cp_ctrl_, cp_comp_);
      connected_ = true;
    }
    MemStream ms;  // the controller learns the component's initial state
    if (comp_->lpVtbl->getState(comp_, reinterpret_cast<Steinberg_IBStream*>(&ms)) == Steinberg_kResultOk) {
      ms.pos = 0;
      ctrl_->lpVtbl->setComponentState(ctrl_, reinterpret_cast<Steinberg_IBStream*>(&ms));
    }
  }

  // buses: first audio input and output stereo, everything else off
  n_in_buses_ = comp_->lpVtbl->getBusCount(comp_, Steinberg_Vst_MediaTypes_kAudio, Steinberg_Vst_BusDirections_kInput);
  n_out_buses_ = comp_->lpVtbl->getBusCount(comp_, Steinberg_Vst_MediaTypes_kAudio, Steinberg_Vst_BusDirections_kOutput);
  if (n_in_buses_ < 1) return fail("the plug-in has no audio input");
  if (n_out_buses_ < 1) return fail("the plug-in has no audio output");
  if (n_in_buses_ > 16 || n_out_buses_ > 16) return fail("the plug-in has too many buses");
  std::vector<Steinberg_Vst_SpeakerArrangement> ins((std::size_t)n_in_buses_, 0), outs((std::size_t)n_out_buses_, 0);
  for (int i = 0; i < n_in_buses_; ++i) proc_->lpVtbl->getBusArrangement(proc_, Steinberg_Vst_BusDirections_kInput, i, &ins[(std::size_t)i]);
  for (int i = 0; i < n_out_buses_; ++i) proc_->lpVtbl->getBusArrangement(proc_, Steinberg_Vst_BusDirections_kOutput, i, &outs[(std::size_t)i]);
  ins[0] = outs[0] = Steinberg_Vst_SpeakerArr_kStereo;
  proc_->lpVtbl->setBusArrangements(proc_, ins.data(), n_in_buses_, outs.data(), n_out_buses_);
  Steinberg_Vst_SpeakerArrangement ai = 0, ao = 0;
  proc_->lpVtbl->getBusArrangement(proc_, Steinberg_Vst_BusDirections_kInput, 0, &ai);
  proc_->lpVtbl->getBusArrangement(proc_, Steinberg_Vst_BusDirections_kOutput, 0, &ao);
  if (ai != Steinberg_Vst_SpeakerArr_kStereo || ao != Steinberg_Vst_SpeakerArr_kStereo) return fail("the plug-in does not accept a stereo in / stereo out arrangement");
  for (int i = 0; i < n_in_buses_; ++i) comp_->lpVtbl->activateBus(comp_, Steinberg_Vst_MediaTypes_kAudio, Steinberg_Vst_BusDirections_kInput, i, i == 0);
  for (int i = 0; i < n_out_buses_; ++i) comp_->lpVtbl->activateBus(comp_, Steinberg_Vst_MediaTypes_kAudio, Steinberg_Vst_BusDirections_kOutput, i, i == 0);
  const int n_ev_in = comp_->lpVtbl->getBusCount(comp_, Steinberg_Vst_MediaTypes_kEvent, Steinberg_Vst_BusDirections_kInput);
  for (int i = 0; i < n_ev_in && i < 16; ++i) comp_->lpVtbl->activateBus(comp_, Steinberg_Vst_MediaTypes_kEvent, Steinberg_Vst_BusDirections_kInput, i, 0);

  if (proc_->lpVtbl->canProcessSampleSize(proc_, Steinberg_Vst_SymbolicSampleSizes_kSample32) != Steinberg_kResultOk) return fail("the plug-in cannot process 32-bit audio");
  if (!read_params()) return fail("the plug-in's parameters could not be read");

  Steinberg_Vst_ProcessSetup setup{};
  setup.processMode = Steinberg_Vst_ProcessModes_kRealtime;
  setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  setup.maxSamplesPerBlock = max_block;
  setup.sampleRate = sr;
  if (proc_->lpVtbl->setupProcessing(proc_, &setup) != Steinberg_kResultOk) return fail("the plug-in refused this sample rate or block size");
  if (comp_->lpVtbl->setActive(comp_, 1) != Steinberg_kResultOk) return fail("the plug-in could not be activated");
  active_ = true;
  proc_->lpVtbl->setProcessing(proc_, 1);  // optional: kNotImplemented is fine
  processing_ = true;

  for (int c = 0; c < 2; ++c) {
    ibuf_[c].assign((std::size_t)max_block, 0.0f);
    obuf_[c].assign((std::size_t)max_block, 0.0f);
  }
  ip_[0] = ibuf_[0].data();
  ip_[1] = ibuf_[1].data();
  op_[0] = obuf_[0].data();
  op_[1] = obuf_[1].data();
  in_bufs_.assign((std::size_t)n_in_buses_, Steinberg_Vst_AudioBusBuffers{});
  out_bufs_.assign((std::size_t)n_out_buses_, Steinberg_Vst_AudioBusBuffers{});
  in_bufs_[0].numChannels = 2;
  in_bufs_[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32 = ip_;
  out_bufs_[0].numChannels = 2;
  out_bufs_[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32 = op_;
  in_changes_ = std::make_unique<PChanges>(params_.size() + 1, false);
  out_changes_ = std::make_unique<PChanges>((std::size_t)kOutQueues, true);
  data_.processMode = Steinberg_Vst_ProcessModes_kRealtime;
  data_.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data_.numInputs = n_in_buses_;
  data_.numOutputs = n_out_buses_;
  data_.inputs = in_bufs_.data();
  data_.outputs = out_bufs_.data();
  data_.inputParameterChanges = reinterpret_cast<Steinberg_Vst_IParameterChanges*>(in_changes_.get());
  data_.outputParameterChanges = reinterpret_cast<Steinberg_Vst_IParameterChanges*>(out_changes_.get());
  data_.inputEvents = nullptr;
  data_.outputEvents = nullptr;
  data_.processContext = &ctx_;
  return true;
}

bool Vst3Instance::read_params() {
  const int n = std::min<int>(ctrl_->lpVtbl->getParameterCount(ctrl_), 8192);
  for (int i = 0; i < n; ++i) {
    Steinberg_Vst_ParameterInfo pi{};
    if (ctrl_->lpVtbl->getParameterInfo(ctrl_, i, &pi) != Steinberg_kResultOk) continue;
    if ((pi.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange) && !has_prog_) {
      has_prog_ = true;
      prog_param_ = pi.id;
      prog_steps_ = pi.stepCount;
      prog_unit_ = pi.unitId;
    }
    if (pi.flags & (Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden | Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange |
                    Steinberg_Vst_ParameterInfo_ParameterFlags_kIsBypass))
      continue;
    if (index_.count(pi.id)) continue;
    ParamInfo p;
    p.id = pi.id;
    p.name = str_of(pi.title);
    if (p.name.empty()) p.name = str_of(pi.shortTitle);
    p.unit = str_of(pi.units);
    p.group = pi.unitId > 0 ? "Unit " + std::to_string(pi.unitId) : std::string();
    p.min = ctrl_->lpVtbl->normalizedParamToPlain(ctrl_, pi.id, 0.0);
    p.max = ctrl_->lpVtbl->normalizedParamToPlain(ctrl_, pi.id, 1.0);
    p.def = ctrl_->lpVtbl->normalizedParamToPlain(ctrl_, pi.id, pi.defaultNormalizedValue);
    p.steps = pi.stepCount > 0 ? pi.stepCount + 1 : 0;
    p.read_only = (pi.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly) != 0;
    if (pi.stepCount > 0 && pi.stepCount < 64) {
      for (int k = 0; k <= pi.stepCount; ++k) {
        Steinberg_Vst_String128 s{};
        if (ctrl_->lpVtbl->getParamStringByValue(ctrl_, pi.id, (double)k / pi.stepCount, s) == Steinberg_kResultOk) p.value_strings.push_back(str_of(s));
        else p.value_strings.push_back(std::to_string(k));
      }
    }
    index_[p.id] = (int)params_.size();
    params_.push_back(std::move(p));
  }
  const std::size_t np = params_.size();
  cur_ = std::make_unique<std::atomic<double>[]>(np + 1);
  dirty_ = std::make_unique<std::atomic<std::uint8_t>[]>(np + 1);
  cdirty_ = std::make_unique<std::atomic<std::uint8_t>[]>(np + 1);
  for (std::size_t i = 0; i < np; ++i) {
    cur_[i].store(ctrl_->lpVtbl->getParamNormalized(ctrl_, params_[i].id), std::memory_order_relaxed);
    dirty_[i].store(0, std::memory_order_relaxed);
    cdirty_[i].store(0, std::memory_order_relaxed);
  }
  return true;
}

void Vst3Instance::sync_controller() {
  if (!ctrl_) return;
  if (reread_.exchange(false)) reread_values();
  for (std::size_t i = 0; i < params_.size(); ++i)
    if (cdirty_[i].exchange(0)) ctrl_->lpVtbl->setParamNormalized(ctrl_, params_[i].id, cur_[i].load(std::memory_order_relaxed));
}

void Vst3Instance::reread_values() {
  for (std::size_t i = 0; i < params_.size(); ++i) {
    cur_[i].store(ctrl_->lpVtbl->getParamNormalized(ctrl_, params_[i].id), std::memory_order_relaxed);
    cdirty_[i].store(0, std::memory_order_relaxed);
  }
}

int Vst3Instance::run_block(const float* const* in, float* const* out, int n) {
  // inputs are copied: plug-ins need not support in-place buffers, and `in` may alias `out`
  std::memcpy(ip_[0], in[0], (std::size_t)n * sizeof(float));
  std::memcpy(ip_[1], in[1], (std::size_t)n * sizeof(float));

  in_changes_->clear();
  if (any_dirty_.exchange(false, std::memory_order_acq_rel))
    for (std::size_t i = 0; i < params_.size(); ++i)
      if (dirty_[i].exchange(0, std::memory_order_acq_rel)) in_changes_->add(params_[i].id, cur_[i].load(std::memory_order_relaxed));
  if (prog_pending_.load(std::memory_order_relaxed) && prog_pending_.exchange(false, std::memory_order_acq_rel))
    in_changes_->add(prog_param_, prog_norm_.load(std::memory_order_relaxed));
  out_changes_->clear();

  if (transport_new_.exchange(false, std::memory_order_acquire)) {
    run_tempo_ = tempo_.load(std::memory_order_relaxed);
    run_beat_ = beat_.load(std::memory_order_relaxed);
    run_playing_ = playing_.load(std::memory_order_relaxed);
    if (run_tempo_ > 0) run_samples_ = (std::int64_t)(run_beat_ * 60.0 / run_tempo_ * sr_);
  }
  std::memset(&ctx_, 0, sizeof ctx_);
  ctx_.state = Steinberg_Vst_ProcessContext_StatesAndFlags_kContTimeValid;
  if (run_playing_) ctx_.state |= Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying;
  ctx_.sampleRate = sr_;
  ctx_.projectTimeSamples = run_samples_;
  ctx_.continousTimeSamples = run_samples_;
  if (run_tempo_ > 0) {
    ctx_.state |= Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid | Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid |
                  Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid | Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid;
    ctx_.tempo = run_tempo_;
    ctx_.timeSigNumerator = 4;
    ctx_.timeSigDenominator = 4;
    ctx_.projectTimeMusic = run_beat_;
    ctx_.barPositionMusic = std::floor(run_beat_ / 4.0) * 4.0;
  }
  last_tempo_.store(run_tempo_, std::memory_order_relaxed);
  last_beat_.store(run_beat_, std::memory_order_relaxed);
  last_playing_.store(run_playing_, std::memory_order_relaxed);
  processed_.store(true, std::memory_order_relaxed);

  data_.numSamples = n;
  in_bufs_[0].silenceFlags = 0;
  out_bufs_[0].silenceFlags = 0;
  const Steinberg_tresult r = proc_->lpVtbl->process(proc_, &data_);
  if (r == Steinberg_kResultOk) {
    // values the plug-in itself changed (output parameter queues) become the visible values
    for (int i = 0; i < out_changes_->count; ++i) {
      const PQueue& q = out_changes_->q[(std::size_t)i];
      if (q.points < 1) continue;
      const auto it = index_.find(q.id);
      if (it == index_.end()) continue;
      cur_[(std::size_t)it->second].store(q.value < 0 ? 0 : q.value > 1 ? 1 : q.value, std::memory_order_relaxed);
      cdirty_[(std::size_t)it->second].store(1, std::memory_order_relaxed);
    }
    std::memcpy(out[0], op_[0], (std::size_t)n * sizeof(float));
    std::memcpy(out[1], op_[1], (std::size_t)n * sizeof(float));
  }
  if (run_tempo_ > 0) run_beat_ += (double)n * run_tempo_ / (60.0 * sr_);
  run_samples_ += n;
  return (int)r;
}

void Vst3Instance::process(const float* const* in, float* const* out, int frames) {
  std::unique_lock<std::mutex> plk(proc_mx_, std::try_to_lock);
  if (!plk.owns_lock()) {  // a parameter flush from another thread is in flight: pass this block through, never wait
    for (int c = 0; c < 2; ++c)
      if (out[c] != in[c]) std::memmove(out[c], in[c], (std::size_t)frames * sizeof(float));
    return;
  }
  int done = 0;
  while (done < frames) {
    const int n = std::min(frames - done, max_block_);
    const float* bi[2] = {in[0] + done, in[1] + done};
    float* bo[2] = {out[0] + done, out[1] + done};
    if (bypass_.load(std::memory_order_relaxed) || !proc_) {
      if (bo[0] != bi[0]) std::memmove(bo[0], bi[0], (std::size_t)n * sizeof(float));
      if (bo[1] != bi[1]) std::memmove(bo[1], bi[1], (std::size_t)n * sizeof(float));
      if (run_tempo_ > 0) run_beat_ += (double)n * run_tempo_ / (60.0 * sr_);
      run_samples_ += n;
    } else if (run_block(bi, bo, n) != Steinberg_kResultOk) {
      errors_.fetch_add(1, std::memory_order_relaxed);
      if (bo[0] != bi[0]) std::memmove(bo[0], bi[0], (std::size_t)n * sizeof(float));
      if (bo[1] != bi[1]) std::memmove(bo[1], bi[1], (std::size_t)n * sizeof(float));
    }
    done += n;
  }
}

void Vst3Instance::flush_params() {
  sync_controller();
  if (!proc_ || !any_dirty_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> plk(proc_mx_);
  if (!any_dirty_.load(std::memory_order_acquire)) return;
  // A process call with no samples carries parameter changes to the processor (the documented flush).
  in_changes_->clear();
  any_dirty_.store(false, std::memory_order_release);
  for (std::size_t i = 0; i < params_.size(); ++i)
    if (dirty_[i].exchange(0, std::memory_order_acq_rel)) in_changes_->add(params_[i].id, cur_[i].load(std::memory_order_relaxed));
  if (prog_pending_.exchange(false, std::memory_order_acq_rel)) in_changes_->add(prog_param_, prog_norm_.load(std::memory_order_relaxed));
  out_changes_->clear();
  std::memset(&ctx_, 0, sizeof ctx_);
  ctx_.sampleRate = sr_;
  data_.numSamples = 0;
  proc_->lpVtbl->process(proc_, &data_);
}

void Vst3Instance::reset() {
  if (!comp_ || !proc_) return;
  proc_->lpVtbl->setProcessing(proc_, 0);
  comp_->lpVtbl->setActive(comp_, 0);
  comp_->lpVtbl->setActive(comp_, 1);
  proc_->lpVtbl->setProcessing(proc_, 1);
  // parameter values live on in the processor's state; send them again so a reset does not lose them
  for (std::size_t i = 0; i < params_.size(); ++i) dirty_[i].store(1, std::memory_order_relaxed);
  any_dirty_.store(true, std::memory_order_release);
}

namespace {
void put_u32(std::vector<std::uint8_t>& o, std::uint32_t v) {
  for (int k = 0; k < 4; ++k) o.push_back((std::uint8_t)(v >> (8 * k)));
}
bool get_u32(const std::uint8_t* d, std::size_t n, std::size_t& at, std::uint32_t& v) {
  if (at + 4 > n) return false;
  v = (std::uint32_t)d[at] | ((std::uint32_t)d[at + 1] << 8) | ((std::uint32_t)d[at + 2] << 16) | ((std::uint32_t)d[at + 3] << 24);
  at += 4;
  return true;
}
constexpr char kMagic[4] = {'D', 'H', 'V', '3'};
}  // namespace

// Blob: "DHV3", version 1, component state (length + bytes), controller state (length + bytes; 0 = none).
bool Vst3Instance::save_state(std::vector<std::uint8_t>& out) {
  if (!comp_) return false;
  flush_params();  // edits made in the plug-in's window reach the processor, so its state carries them even while the unit is idle
  MemStream cs, ks;
  if (comp_->lpVtbl->getState(comp_, reinterpret_cast<Steinberg_IBStream*>(&cs)) != Steinberg_kResultOk) return false;
  if (ctrl_ && separate_ctrl_) {
    if (ctrl_->lpVtbl->getState(ctrl_, reinterpret_cast<Steinberg_IBStream*>(&ks)) != Steinberg_kResultOk) ks.data.clear();
  }
  out.clear();
  out.insert(out.end(), kMagic, kMagic + 4);
  put_u32(out, 1);
  put_u32(out, (std::uint32_t)cs.data.size());
  out.insert(out.end(), cs.data.begin(), cs.data.end());
  put_u32(out, (std::uint32_t)ks.data.size());
  out.insert(out.end(), ks.data.begin(), ks.data.end());
  return true;
}

bool Vst3Instance::restore_state(const std::uint8_t* d, std::size_t n) {
  if (!comp_ || n < 16 || std::memcmp(d, kMagic, 4) != 0) return false;
  std::size_t at = 4;
  std::uint32_t ver = 0, clen = 0, klen = 0;
  if (!get_u32(d, n, at, ver) || ver != 1 || !get_u32(d, n, at, clen) || at + clen > n) return false;
  const std::size_t cstart = at;
  at += clen;
  if (!get_u32(d, n, at, klen) || at + klen > n) return false;
  const std::size_t kstart = at;
  MemStream cs;
  cs.data.assign(d + cstart, d + cstart + clen);
  if (comp_->lpVtbl->setState(comp_, reinterpret_cast<Steinberg_IBStream*>(&cs)) != Steinberg_kResultOk) return false;
  if (ctrl_) {
    cs.pos = 0;
    ctrl_->lpVtbl->setComponentState(ctrl_, reinterpret_cast<Steinberg_IBStream*>(&cs));
    if (separate_ctrl_ && klen) {
      MemStream ks;
      ks.data.assign(d + kstart, d + kstart + klen);
      ctrl_->lpVtbl->setState(ctrl_, reinterpret_cast<Steinberg_IBStream*>(&ks));
    }
  }
  // the processor now holds the restored values: forget queued edits and read what the controller shows
  for (std::size_t i = 0; i < params_.size(); ++i) dirty_[i].store(0, std::memory_order_relaxed);
  any_dirty_.store(false, std::memory_order_release);
  reread_values();
  return true;
}

// ---- programs and preset files ----------------------------------------------------------------------------------------
std::vector<PresetInfo> Vst3Instance::presets() {
  std::vector<PresetInfo> out;
  if (!ctrl_ || !has_prog_) return out;  // without a program-change parameter a program cannot be selected, so none is listed
  Steinberg_Vst_IUnitInfo* ui = query<Steinberg_Vst_IUnitInfo>(ctrl_, Steinberg_Vst_IUnitInfo_iid);
  if (!ui && comp_) ui = query<Steinberg_Vst_IUnitInfo>(comp_, Steinberg_Vst_IUnitInfo_iid);
  Steinberg_Vst_ProgramListID list = Steinberg_Vst_kNoProgramListId;
  int count = 0;
  if (ui) {
    const int nu = std::min<int>(ui->lpVtbl->getUnitCount(ui), 1024);
    for (int i = 0; i < nu; ++i) {
      Steinberg_Vst_UnitInfo u{};
      if (ui->lpVtbl->getUnitInfo(ui, i, &u) == Steinberg_kResultOk && u.id == prog_unit_) {
        list = u.programListId;
        break;
      }
    }
    if (list != Steinberg_Vst_kNoProgramListId) {
      const int nl = std::min<int>(ui->lpVtbl->getProgramListCount(ui), 1024);
      for (int i = 0; i < nl; ++i) {
        Steinberg_Vst_ProgramListInfo li{};
        if (ui->lpVtbl->getProgramListInfo(ui, i, &li) == Steinberg_kResultOk && li.id == list) {
          count = li.programCount;
          break;
        }
      }
    }
  }
  if (count <= 0 && prog_steps_ > 0) count = prog_steps_ + 1;
  count = std::min(count, 4096);
  for (int i = 0; i < count; ++i) {
    std::string name;
    if (ui && list != Steinberg_Vst_kNoProgramListId) {
      Steinberg_Vst_String128 n{};
      if (ui->lpVtbl->getProgramName(ui, list, i, n) == Steinberg_kResultOk) name = str_of(n);
    }
    if (name.empty()) name = "Program " + std::to_string(i + 1);
    out.push_back({i, name});
  }
  rel(ui);
  return out;
}

int Vst3Instance::current_preset() {
  if (!ctrl_ || !has_prog_) return -1;
  sync_controller();
  const int steps = prog_steps_ > 0 ? prog_steps_ : 1;
  const double n = ctrl_->lpVtbl->getParamNormalized(ctrl_, prog_param_);
  const int i = (int)std::floor(n * steps + 0.5);
  return i < 0 || i > steps ? -1 : i;
}

bool Vst3Instance::load_preset(int number) {
  if (!ctrl_ || !has_prog_) return false;
  const int count = (int)presets().size();
  if (number < 0 || number >= count) return false;
  const int steps = prog_steps_ > 0 ? prog_steps_ : std::max(1, count - 1);
  double norm = count > 1 ? (double)number / steps : 0.0;
  norm = norm < 0 ? 0 : norm > 1 ? 1 : norm;
  sync_controller();
  ctrl_->lpVtbl->setParamNormalized(ctrl_, prog_param_, norm);
  prog_norm_.store(norm, std::memory_order_relaxed);
  prog_pending_.store(true, std::memory_order_release);
  any_dirty_.store(true, std::memory_order_release);
  flush_params();  // the processor hears it now, so a saved state taken next carries the program
  reread_values();  // the controller shows the values the program set
  return true;
}

namespace {
// Splits a DHV3 blob (see save_state) into its component and controller state.
bool split_blob(const std::vector<std::uint8_t>& b, std::vector<std::uint8_t>& comp, std::vector<std::uint8_t>& ctrl) {
  std::size_t at = 8;
  std::uint32_t clen = 0, klen = 0;
  if (b.size() < 16 || std::memcmp(b.data(), kMagic, 4) != 0 || !get_u32(b.data(), b.size(), at, clen) || at + clen > b.size()) return false;
  comp.assign(b.begin() + (std::ptrdiff_t)at, b.begin() + (std::ptrdiff_t)(at + clen));
  at += clen;
  if (!get_u32(b.data(), b.size(), at, klen) || at + klen > b.size()) return false;
  ctrl.assign(b.begin() + (std::ptrdiff_t)at, b.begin() + (std::ptrdiff_t)(at + klen));
  return true;
}
std::string upper_hex(std::string s) {
  for (char& c : s) c = (char)std::toupper((unsigned char)c);
  return s;
}
}  // namespace

bool Vst3Instance::save_preset_file(const std::string& path, const std::string& name, std::string* err) {
  std::vector<std::uint8_t> blob;
  Vst3PresetFile f;
  if (!save_state(blob) || !split_blob(blob, f.component, f.controller)) {
    if (err) *err = "the plug-in could not save its state";
    return false;
  }
  f.class_id = upper_hex(info_.id.substr(5));
  f.info_xml = vst3_preset_info_xml(info_.name, name);
  const std::vector<std::uint8_t> bytes = vst3_preset_encode(f);
  return preset_write_file(path, bytes.data(), bytes.size(), err);
}

bool Vst3Instance::load_preset_file(const std::string& path, std::string* err) {
  std::vector<std::uint8_t> bytes;
  if (!preset_read_file(path, bytes, err)) return false;
  Vst3PresetFile f;
  if (!vst3_preset_decode(bytes.data(), bytes.size(), f, err)) return false;
  if (f.class_id != upper_hex(info_.id.substr(5))) {
    if (err) *err = "this preset was made for a different plug-in";
    return false;
  }
  std::vector<std::uint8_t> blob(kMagic, kMagic + 4);
  put_u32(blob, 1);
  put_u32(blob, (std::uint32_t)f.component.size());
  blob.insert(blob.end(), f.component.begin(), f.component.end());
  const std::size_t klen = separate_ctrl_ ? f.controller.size() : 0;
  put_u32(blob, (std::uint32_t)klen);
  if (klen) blob.insert(blob.end(), f.controller.begin(), f.controller.end());
  if (!restore_state(blob.data(), blob.size())) {
    if (err) *err = "the plug-in refused the preset";
    return false;
  }
  flush_params();
  return true;
}

void Vst3Instance::close() {
  if (proc_ && processing_) proc_->lpVtbl->setProcessing(proc_, 0);
  processing_ = false;
  if (comp_ && active_) comp_->lpVtbl->setActive(comp_, 0);
  active_ = false;
  if (connected_) {
    cp_comp_->lpVtbl->disconnect(cp_comp_, cp_ctrl_);
    cp_ctrl_->lpVtbl->disconnect(cp_ctrl_, cp_comp_);
    connected_ = false;
  }
  rel(cp_comp_);
  rel(cp_ctrl_);
  handler_.sink = nullptr;
  if (ctrl_) ctrl_->lpVtbl->setComponentHandler(ctrl_, nullptr);
  rel(proc_);
  if (separate_ctrl_) {
    if (ctrl_ && ctrl_init_) ctrl_->lpVtbl->terminate(ctrl_);
    ctrl_init_ = false;
    rel(ctrl_);
  } else {
    rel(ctrl_);  // the component's own second reference
  }
  if (comp_ && comp_init_) comp_->lpVtbl->terminate(comp_);
  comp_init_ = false;
  rel(comp_);
  mod_.reset();
}

}  // namespace

std::unique_ptr<PluginInstance> vst3_open(const PluginInfo& info, double sr, int max_block, std::string* err) {
  auto inst = std::make_unique<Vst3Instance>();
  if (!inst->open(info, sr, max_block, err)) return nullptr;
  return inst;
}

}  // namespace deckhand::plugins

#else  // VST3 off or unsupported platform

namespace deckhand::plugins {
void set_scan_helper(const std::string&) {}
int vst3_list_main(const std::string&) { return 1; }
bool vst3_describe(const std::string&, const std::string&, PluginInfo&, std::string* err) {
  if (err) *err = "VST3 hosting is not available in this build";
  return false;
}
std::vector<std::string> vst3_search_dirs() { return {}; }
std::vector<PluginInfo> vst3_scan_folders(const std::vector<std::string>&, bool) { return {}; }
bool vst3_list_module(const std::string&, std::vector<PluginInfo>&, std::string* err) {
  if (err) *err = "VST3 hosting is not available in this build";
  return false;
}
}  // namespace deckhand::plugins

#endif
