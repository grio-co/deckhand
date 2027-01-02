#include "deckhand/library/cloud.hpp"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <system_error>

#include "deckhand/core/utf8_path.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/stat.h>
#endif

namespace deckhand {

namespace {

struct Known {
  const char* dir;   // the folder's name in the home folder, or its start in a Mac's CloudStorage folder
  const char* name;
};
// Folder names the providers' apps use. In CloudStorage a name may be followed by "-<account>".
constexpr Known kKnown[] = {
    {"iCloudDrive", "iCloud Drive"}, {"iCloud Drive", "iCloud Drive"}, {"GoogleDrive", "Google Drive"}, {"Google Drive", "Google Drive"},
    {"My Drive", "Google Drive"},    {"Box", "Box"},                   {"Box Sync", "Box"},             {"Dropbox", "Dropbox"},
    {"OneDrive", "OneDrive"},        {"ProtonDrive", "Proton Drive"},  {"Proton Drive", "Proton Drive"}, {"pCloudDrive", "pCloud"},
    {"pCloud Drive", "pCloud"},      {"MEGA", "MEGA"},                 {"Nextcloud", "Nextcloud"},      {"ownCloud", "ownCloud"},
};
constexpr const char* kMacStorage = "/Library/CloudStorage/";
constexpr const char* kMacICloud = "/Library/Mobile Documents/";

std::string slashed(std::string p) {
#if defined(_WIN32)
  std::replace(p.begin(), p.end(), '\\', '/');
#endif
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}

// "GoogleDrive-me@example.com" -> "GoogleDrive", "OneDrive - Company" -> "OneDrive"
std::string before_account(const std::string& dir) {
  const auto at = dir.find('-');
  std::string s = at == std::string::npos ? dir : dir.substr(0, at);
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s.empty() ? dir : s;
}

const char* known_name(const std::string& dir) {
  for (const Known& k : kKnown)
    if (dir == k.dir) return k.name;
  return nullptr;
}

std::string first_part(const std::string& path, std::size_t from) {
  const auto end = path.find('/', from);
  return path.substr(from, end == std::string::npos ? std::string::npos : end - from);
}

bool starts(const std::string& s, const std::string& with) { return s.compare(0, with.size(), with) == 0; }

std::mutex g_probe_m;
std::function<bool(const std::string&)> g_probe;

}  // namespace

std::string cloud_provider_of(const std::string& path_in, const std::string& home_in) {
  const std::string path = slashed(path_in), home = slashed(home_in);
#if defined(__APPLE__)
  // iOS: what the Files picker hands out. iCloud's container is the same on a Mac.
  if (path.find(kMacICloud) != std::string::npos) return "iCloud Drive";
  if (path.find("/File Provider Storage/") != std::string::npos) return "Files";
#endif
  if (home.empty()) return {};
  if (const std::string storage = home + kMacStorage; starts(path, storage)) {
    const std::string dir = before_account(first_part(path, storage.size()));
    if (dir.empty()) return {};
    const char* name = known_name(dir);
    return name ? name : dir;  // an app DeckHand has never heard of works like the others
  }
  if (!starts(path, home + "/")) return {};
  const std::string dir = first_part(path, home.size() + 1);
  const char* name = known_name(dir);
  if (!name && starts(dir, "OneDrive - ")) name = "OneDrive";  // a work account
  return name ? name : std::string();
}

std::vector<CloudPlace> cloud_places(const std::string& home_in) {
  std::vector<CloudPlace> out;
  const std::string home = slashed(home_in);
  if (home.empty()) return out;
  const auto add = [&](const std::string& path) {
    std::error_code ec;
    if (!std::filesystem::is_directory(utf8_path(path), ec)) return;
    // An app's old folder in the home folder is often a link to its new place: one entry.
    const auto real = std::filesystem::canonical(utf8_path(path), ec);
    for (const CloudPlace& p : out) {
      std::error_code e2;
      if (!ec && std::filesystem::canonical(utf8_path(p.path), e2) == real && !e2) return;
    }
    const std::string name = cloud_provider_of(path + "/", home);
    out.push_back({name.empty() ? "iCloud Drive" : name, path});
  };
  const auto each_dir = [&](const std::string& dir, const std::function<void(const std::string&)>& fn) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(utf8_path(dir), ec), end; !ec && it != end; it.increment(ec)) {
      const std::u8string n = it->path().filename().u8string();
      if (!n.empty() && n[0] != u8'.') fn(std::string(n.begin(), n.end()));
    }
  };
#if defined(__APPLE__)
  add(home + kMacICloud + "com~apple~CloudDocs");
#endif
  each_dir(home + "/Library/CloudStorage", [&](const std::string& n) { add(home + kMacStorage + n); });
  for (const Known& k : kKnown) add(home + "/" + k.dir);
  each_dir(home, [&](const std::string& n) {
    if (starts(n, "OneDrive - ")) add(home + "/" + n);
  });
  std::stable_sort(out.begin(), out.end(), [](const CloudPlace& a, const CloudPlace& b) { return a.name < b.name; });
  return out;
}

bool cloud_only(const std::string& path) {
  {
    std::lock_guard<std::mutex> lock(g_probe_m);
    if (g_probe) return g_probe(path);
  }
#if defined(__APPLE__)
  struct stat st {};
#ifndef SF_DATALESS
#define SF_DATALESS 0x40000000
#endif
  return ::stat(path.c_str(), &st) == 0 && (st.st_flags & SF_DATALESS) != 0;
#elif defined(_WIN32)
  constexpr DWORD kOffline = 0x00001000, kRecallOnOpen = 0x00040000, kRecallOnDataAccess = 0x00400000;
  const DWORD a = GetFileAttributesW(utf8_path(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & (kOffline | kRecallOnOpen | kRecallOnDataAccess)) != 0;
#else
  (void)path;
  return false;
#endif
}

void set_cloud_only_for_testing(std::function<bool(const std::string&)> probe) {
  std::lock_guard<std::mutex> lock(g_probe_m);
  g_probe = std::move(probe);
}

std::string cloud_request_url() {
  return "https://github.com/grio-co/deckhand/issues/new?title=Cloud%20provider%20request%3A%20"
         "&body=Provider%3A%20%0AComputer%20or%20phone%3A%20%0ADoes%20it%20have%20an%20app%20that%20shows%20its%20files%20as%20a%20folder%3F%20%0A";
}

}  // namespace deckhand
