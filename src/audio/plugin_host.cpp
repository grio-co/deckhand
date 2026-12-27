#include "deckhand/core/utf8_path.hpp"
#include "deckhand/audio/plugin_host.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <map>
#include <mutex>
#include <set>

#include "deckhand/audio/ipc.hpp"
#include "fx_plugin.hpp"
#include "deckhand/plugins/catalog.hpp"
#include "deckhand/plugins/plugin.hpp"
#include "deckhand/plugins/probe.hpp"

namespace deckhand {
namespace {
std::mutex g_mx;      // the settings below
std::mutex g_vet_mx;  // one probe at a time (not held by the settings accessors)
std::string g_dir, g_probe;

bool probed_ok(const std::string& dir, const plugins::PluginInfo& p) {
  std::ifstream in(dir + "/plugins.probed", std::ios::binary);
  std::string line;
  const std::string want = p.id + "\t" + std::to_string(p.version);
  while (std::getline(in, line))
    if (line == want) return true;
  return false;
}
}  // namespace

void plugin_host_set_dir(const std::string& dir) {
  std::lock_guard<std::mutex> lk(g_mx);
  g_dir = dir;
}
std::string plugin_host_dir() {
  std::lock_guard<std::mutex> lk(g_mx);
  return g_dir;
}
void plugin_host_set_probe_exe(const std::string& exe) {
  std::lock_guard<std::mutex> lk(g_mx);
  g_probe = exe;
}
std::string plugin_host_probe_exe() {
  std::lock_guard<std::mutex> lk(g_mx);
  if (!g_probe.empty()) return g_probe;
  if (const char* e = std::getenv("DECKHAND_PLUGIN_PROBE")) return e;
  const std::string d = ipc::executable_dir();
  if (d.empty()) return {};
#if defined(_WIN32)
  return d + "\\deckhand-plugin-probe.exe";
#else
  return d + "/deckhand-plugin-probe";
#endif
}

bool plugin_host_vet(const std::string& id, plugins::PluginInfo& out, std::string& error) {
  if (!plugins::hosting_supported()) return error = "plug-ins are not available in this build", false;
  std::string dir;
  {
    std::lock_guard<std::mutex> lk(g_mx);
    dir = g_dir;
  }
  if (dir.empty()) return error = "the plug-in folder is not set", false;
  const std::string exe = plugin_host_probe_exe();
  std::lock_guard<std::mutex> lk(g_vet_mx);
  std::error_code ec;
  std::filesystem::create_directories(deckhand::utf8_path(dir), ec);
  plugins::PluginCatalog cat(dir + "/plugins.cache");
  if (!exe.empty()) plugins::set_scan_helper(exe);  // VST3 modules that must be loaded to be listed are listed in the helper, not here
  cat.refresh(false);
  const plugins::PluginInfo* p = cat.find(id);
  if (!p) return error = "plug-in not found: " + id, false;
  if (cat.blocked(id)) {
    error = "the plug-in is blocked";
    for (const auto& b : cat.blocklist())
      if (b.id == id && !b.reason.empty()) error += " (" + b.reason + ")";
    return false;
  }
  if (!probed_ok(dir, *p)) {
    std::error_code fe;
    if (exe.empty() || !std::filesystem::exists(deckhand::utf8_path(exe), fe)) return error = "the plug-in probe helper was not found", false;
    const plugins::ProbeResult r = plugins::probe_out_of_process(exe, id, 8000, 48000, 512, p->path);
    if (!r.ok) {
      cat.block(id, r.error);
      error = "the plug-in failed its safety probe (" + r.error + ") and was blocked";
      return false;
    }
    std::ofstream o(dir + "/plugins.probed", std::ios::binary | std::ios::app);
    o << p->id << '\t' << p->version << '\n';
  }
  out = *p;
  return true;
}

bool plugin_host_is_vetted(const std::string& id) {
  if (!plugins::hosting_supported()) return false;
  const std::string dir = plugin_host_dir();
  if (dir.empty()) return false;
  plugins::PluginCatalog cat(dir + "/plugins.cache");
  cat.load();
  const plugins::PluginInfo* p = cat.find(id);
  return p && !cat.blocked(id) && probed_ok(dir, *p);
}

namespace {
std::mutex g_ed_mx;
std::map<std::string, int> g_ed_open;  // id -> windows open now

std::set<std::string> read_lines(const std::string& path) {
  std::set<std::string> r;
  std::ifstream in(deckhand::utf8_path(path), std::ios::binary);
  std::string line;
  while (std::getline(in, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (!line.empty()) r.insert(line);
  }
  return r;
}
void write_lines(const std::string& path, const std::set<std::string>& lines) {
  std::error_code ec;
  if (lines.empty()) {
    std::filesystem::remove(deckhand::utf8_path(path), ec);
    return;
  }
  std::ofstream o(deckhand::utf8_path(path), std::ios::binary | std::ios::trunc);
  for (const auto& l : lines) o << l << '\n';
}
}  // namespace

bool plugin_host_editor_allowed(const std::string& id, std::string& error) {
  const std::string dir = plugin_host_dir();
  if (dir.empty()) return true;
  std::lock_guard<std::mutex> lk(g_ed_mx);
  if (read_lines(dir + "/plugins.editor.blocklist").count(id)) {
    error = "this plug-in's window crashed the audio engine earlier, so its window is disabled (its parameters can still be edited in the chain panel)";
    return false;
  }
  return true;
}

void plugin_host_editor_mark(const std::string& id, bool open) {
  const std::string dir = plugin_host_dir();
  if (dir.empty()) return;
  std::lock_guard<std::mutex> lk(g_ed_mx);
  int& n = g_ed_open[id];
  n = std::max(0, n + (open ? 1 : -1));
  if (n == 0) g_ed_open.erase(id);
  std::set<std::string> now;
  for (const auto& kv : g_ed_open) now.insert(kv.first);
  std::error_code ec;
  std::filesystem::create_directories(deckhand::utf8_path(dir), ec);
  write_lines(dir + "/plugins.editor.open", now);
}

std::vector<std::string> plugin_host_editor_recover() {
  std::vector<std::string> crashed;
  const std::string dir = plugin_host_dir();
  if (dir.empty()) return crashed;
  std::lock_guard<std::mutex> lk(g_ed_mx);
  const std::set<std::string> left = read_lines(dir + "/plugins.editor.open");
  if (left.empty()) return crashed;
  std::set<std::string> block = read_lines(dir + "/plugins.editor.blocklist");
  for (const auto& id : left) {
    block.insert(id);
    crashed.push_back(id);
  }
  write_lines(dir + "/plugins.editor.blocklist", block);
  std::error_code ec;
  std::filesystem::remove(deckhand::utf8_path(dir + "/plugins.editor.open"), ec);
  g_ed_open.clear();
  return crashed;
}

void plugin_host_editor_unblock(const std::string& id) {
  const std::string dir = plugin_host_dir();
  if (dir.empty()) return;
  std::lock_guard<std::mutex> lk(g_ed_mx);
  std::set<std::string> block = id.empty() ? std::set<std::string>() : read_lines(dir + "/plugins.editor.blocklist");
  block.erase(id);
  write_lines(dir + "/plugins.editor.blocklist", block);
}

void plugin_host_editor_set_notify(PluginEditorNotify fn) { fx_plugin_editor_set_notify(std::move(fn)); }
void plugin_host_editor_close_all() { fx_plugin_editor_close_all(); }

}  // namespace deckhand
