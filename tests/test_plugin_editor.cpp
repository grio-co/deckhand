// Plug-in windows (src/plugins/editor.hpp) against the VST3 test module with a view (tests/vst3_fixture) and Apple's built-in units.
// Every window is created OFFSCREEN (DECKHAND_EDITOR_OFFSCREEN=1): the panel and the plug-in's NSView exist and are laid out, but
// nothing is ordered on screen, the process never becomes active and has no Dock tile. Nothing is played, no third-party plug-in
// of the machine is opened, no audio device is touched. Elsewhere the test checks that every call reports "not available".
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "deckhand/plugins/editor.hpp"
#include "deckhand/plugins/plugin.hpp"
#include "deckhand/plugins/vst3.hpp"

#if defined(__APPLE__) && defined(DH_VST3_FIXTURE_DIR) && !defined(DECKHAND_PLUGINS_DISABLED)
#include <dlfcn.h>
#include <unistd.h>

using namespace deckhand::plugins;
namespace fs = std::filesystem;

namespace {
enum Stat { kCreated, kAttached, kRemoved, kOnSize, kFrameSet, kFrameCleared, kLastW, kLastH, kResizeAccepted, kEdits, kViewReleased, kStatCount };
const char* kGainId = "vst3:D3C4A0014448434B54455354474E0001";
const char* kSingleId = "vst3:D3C4A0014448434B54455354474E0003";

using StatsFn = void (*)(long long*, int);
using EditFn = int (*)(double);
using ResizeFn = int (*)(int, int);
using ResetFn = void (*)();
StatsFn g_stats_fn = nullptr;
EditFn g_edit_fn = nullptr;
ResizeFn g_resize_fn = nullptr;
ResetFn g_reset_fn = nullptr;

std::vector<long long> stats() {
  std::vector<long long> v(kStatCount, 0);
  g_stats_fn(v.data(), kStatCount);
  return v;
}

struct Events {
  std::mutex mx;
  int user = 0, host = 0, edited = 0;
  const PluginInstance* last = nullptr;
  void install() {
    set_editor_event_sink([this](const PluginInstance* i, EditorEvent e) {
      std::lock_guard<std::mutex> lk(mx);
      last = i;
      if (e == EditorEvent::ClosedByUser) ++user;
      else if (e == EditorEvent::ClosedByHost) ++host;
      else ++edited;
    });
  }
  void get(int& u, int& h, int& e) {
    std::lock_guard<std::mutex> lk(mx);
    u = user;
    h = host;
    e = edited;
  }
};

void pump_for(double s) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(s);
  while (std::chrono::steady_clock::now() < end) editor_pump(0.01);
}

int pid_of(PluginInstance& in, const char* name) {
  for (const auto& p : in.params())
    if (p.name == name) return (int)p.id;
  return -1;
}

const PluginInfo* find(const std::vector<PluginInfo>& all, const std::string& id) {
  for (const auto& p : all)
    if (p.id == id) return &p;
  return nullptr;
}

void test_vst3(const std::vector<PluginInfo>& listed) {
  Events ev;
  ev.install();
  const PluginInfo* gi = find(listed, kGainId);
  const PluginInfo* si = find(listed, kSingleId);
  CHECK(gi && si);
  CHECK(editors_supported() && editors_unsupported_reason().empty());
  CHECK(editor_offscreen());

  std::string err;
  auto gain = open_plugin(*gi, 48000, 512, &err);
  CHECK(gain);
  std::string why;
  CHECK(gain->editor_support(&why) == EditorSupport::Maybe);  // only createView on the main thread can tell
  CHECK(!editor_is_open(gain.get()) && editor_open_count() == 0);
  g_reset_fn();

  // open: createView("editor"), isPlatformTypeSupported("NSView"), setFrame, attached
  CHECK(editor_open(gain.get(), "Dh Test Gain", &err));
  CHECK(editor_is_open(gain.get()) && editor_open_count() == 1);
  auto st = stats();
  CHECK(st[kCreated] == 1 && st[kAttached] == 1 && st[kFrameSet] == 1 && st[kRemoved] == 0);
  EditorWindowInfo w = editor_window_info(gain.get());
  CHECK(w.open && !w.visible);  // offscreen: never ordered front
  CHECK(w.content.width == 320 && w.content.height == 200 && w.resizable && w.title == "Dh Test Gain");
  CHECK(editor_open(gain.get(), "Dh Test Gain", &err) && editor_open_count() == 1);  // again: raised, not duplicated
  CHECK(stats()[kCreated] == 1);

  // host-initiated resize goes through the plug-in's size constraint (200x120 .. 800x600) and onSize
  EditorSize r = editor_resize(gain.get(), {50, 50});
  CHECK(r.width == 200 && r.height == 120);
  st = stats();
  CHECK(st[kOnSize] >= 1 && st[kLastW] == 200 && st[kLastH] == 120);
  r = editor_resize(gain.get(), {500, 300});
  CHECK(r.width == 500 && r.height == 300 && stats()[kLastW] == 500);
  r = editor_resize(gain.get(), {5000, 5000});
  CHECK(r.width == 800 && r.height == 600);
  w = editor_window_info(gain.get());
  CHECK(w.content.width == 800 && w.content.height == 600);

  // plug-in-initiated resize: IPlugFrame::resizeView -> window follows -> onSize tells the plug-in the size it got
  CHECK(g_resize_fn(640, 480) == 0);
  w = editor_window_info(gain.get());
  CHECK(w.content.width == 640 && w.content.height == 480);
  st = stats();
  CHECK(st[kLastW] == 640 && st[kLastH] == 480 && st[kResizeAccepted] == 1);
  CHECK(g_resize_fn(-5, 10) != 0);  // nonsense is refused

  // a parameter edited in the window (begin / perform / end on the host's component handler) reaches the host's mirror and state
  const int g = pid_of(*gain, "Gain");
  CHECK(g >= 0);
  int u0, h0, e0;
  ev.get(u0, h0, e0);
  CHECK(e0 == 0);
  CHECK(g_edit_fn(0.25) == 1);
  CHECK(std::fabs(gain->get_norm((std::uint32_t)g) - 0.25) < 1e-9);
  int u1, h1, e1;
  ev.get(u1, h1, e1);
  CHECK(e1 >= 1);  // the "edited" notification (the snapshot of the chain is taken from it)
  std::vector<std::uint8_t> blob;
  CHECK(gain->save_state(blob));  // flushes the edit to the processor first: the unit has never run process(), yet the state carries it
  auto other = open_plugin(*gi, 48000, 512, &err);
  CHECK(other && other->restore_state(blob.data(), blob.size()));
  CHECK(std::fabs(other->get_norm((std::uint32_t)g) - 0.25) < 1e-6);
  other.reset();

  // closing: removed(), setFrame(nullptr), release
  const long long rel0 = stats()[kViewReleased];
  CHECK(editor_close(gain.get()) && !editor_is_open(gain.get()));
  st = stats();
  CHECK(st[kRemoved] == 1 && st[kFrameCleared] == 1 && st[kViewReleased] > rel0);
  int u2, h2, e2;
  ev.get(u2, h2, e2);
  CHECK(h2 == h1 + 1);
  CHECK(editor_close(gain.get()));  // none open: fine
  CHECK(g_edit_fn(0.5) == 0);       // the fixture has no attached view any more

  // the user closes the window (the close button): the host is told, the plug-in's view goes
  CHECK(editor_open(gain.get(), "Dh Test Gain", &err));
  CHECK(editor_user_close(gain.get()));  // what the close button does (windowShouldClose); the teardown runs on the next turn
  pump_for(0.2);
  CHECK(!editor_is_open(gain.get()));
  ev.get(u2, h2, e2);
  CHECK(u2 == u0 + 1 && stats()[kRemoved] == 2);

  // destroying the instance with its window open closes the window first
  CHECK(editor_open(gain.get(), "Dh Test Gain", &err));
  const EditorWindowInfo before = editor_window_info(gain.get());
  CHECK(before.open);
  int ha, hb, hc;
  ev.get(ha, hb, hc);
  const int hostclosed = hb;
  gain.reset();
  CHECK(editor_open_count() == 0);
  CHECK(stats()[kRemoved] == 3);
  int u3, h3, e3;
  ev.get(u3, h3, e3);
  CHECK(h3 == hostclosed + 1);

  // another thread asks while the main thread pumps (this is how the engine helper's handler threads work)
  auto g2 = open_plugin(*gi, 48000, 512, &err);
  CHECK(g2);
  {
    std::atomic<int> state{0};
    std::string terr;
    std::thread th([&] {
      state = editor_open(g2.get(), "Dh Test Gain", &terr) ? 1 : 2;
      if (state == 1 && !editor_close(g2.get())) state = 3;
      if (state == 1) state = 4;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (state.load() < 2 && state.load() != 4 && std::chrono::steady_clock::now() < deadline) editor_pump(0.01);
    th.join();
    CHECK(state.load() == 4);
    CHECK(!editor_is_open(g2.get()) && stats()[kRemoved] == 4);
  }
  g2.reset();

  // a plug-in without a view: "this plug-in has no window", nothing is left behind
  auto single = open_plugin(*si, 48000, 512, &err);
  CHECK(single);
  std::string serr;
  CHECK(!editor_open(single.get(), "Dh Test Single", &serr));
  CHECK(serr == "this plug-in has no window");
  CHECK(!editor_is_open(single.get()) && editor_open_count() == 0);
  single.reset();

  editor_close_all();
  set_editor_event_sink({});
  std::printf("VST3 editor: open/attach/resize/edit/close ok (offscreen)\n");
}

void test_audio_units() {
  // Apple's own units only. Whatever each offers, the answer must be consistent and never crash; a unit that has a view must
  // attach and close cleanly.
  int with = 0, without = 0;
  for (const auto& p : scan_installed()) {
    if (p.format != Format::AudioUnit || p.manufacturer != "appl" || p.type != "aufx") continue;
    if (p.subtype != "dely" && p.subtype != "lpas" && p.subtype != "mcmp" && p.subtype != "gate" && p.subtype != "peak") continue;
    std::string err;
    auto in = open_plugin(p, 48000, 512, &err);
    if (!in) continue;
    std::string why;
    const EditorSupport sup = in->editor_support(&why);
    std::string oerr;
    const bool ok = editor_open(in.get(), p.name, &oerr);
    if (sup == EditorSupport::No) CHECK(!ok && !oerr.empty());
    if (ok) {
      ++with;
      CHECK(editor_is_open(in.get()));
      const EditorWindowInfo w = editor_window_info(in.get());
      CHECK(w.open && !w.visible && w.content.width > 0 && w.content.height > 0);
      CHECK(editor_close(in.get()) && !editor_is_open(in.get()));
    } else {
      ++without;
      CHECK(!oerr.empty() && !editor_is_open(in.get()));
    }
    std::printf("  Apple %s: support=%d window=%s%s%s\n", p.name.c_str(), (int)sup, ok ? "yes" : "no", ok ? "" : " (", ok ? "" : (oerr + ")").c_str());
  }
  std::printf("Audio Unit editors: %d with a window, %d without\n", with, without);
}

void* load_hook(void* h, const char* name) {
  void* f = dlsym(h, name);
  if (!f) std::fprintf(stderr, "fixture hook missing: %s\n", name);
  CHECK(f);
  return f;
}
}  // namespace

int main() {
  dh_test_no_machine_plugins();
  dh_test_setenv("DECKHAND_EDITOR_OFFSCREEN", "1");
  const fs::path tmp = fs::temp_directory_path() / ("dh_editor_test_" + std::to_string((long long)getpid()));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp / "plugs", ec);
  fs::copy(fs::path(DH_VST3_FIXTURE_DIR) / "DhTestPlug.vst3", tmp / "plugs" / "DhTestPlug.vst3", fs::copy_options::recursive, ec);
  CHECK(!ec);
  dh_test_setenv("DECKHAND_VST3_PATH", (tmp / "plugs").string().c_str());
  dh_test_setenv("DECKHAND_PLUGIN_PROBE", DH_PLUGIN_PROBE_EXE);
  CHECK(hosting_supported());

  const auto listed = vst3_scan_folders({(tmp / "plugs").string()}, true);
  const PluginInfo* gi = find(listed, kGainId);
  CHECK(gi != nullptr);
  // the module is loaded by the first open_plugin; its exports are reached through the same handle afterwards
  std::string err;
  { auto probe = open_plugin(*gi, 48000, 512, &err); CHECK(probe); }
  void* h = dlopen((tmp / "plugs" / "DhTestPlug.vst3" / "Contents" / "MacOS" / "DhTestPlug").c_str(), RTLD_NOW | RTLD_NOLOAD);
  if (!h) h = dlopen((tmp / "plugs" / "DhTestPlug.vst3" / "Contents" / "MacOS" / "DhTestPlug").c_str(), RTLD_NOW);
  CHECK(h);
  g_stats_fn = (StatsFn)load_hook(h, "dh_fixture_stats");
  g_edit_fn = (EditFn)load_hook(h, "dh_fixture_edit");
  g_resize_fn = (ResizeFn)load_hook(h, "dh_fixture_request_resize");
  g_reset_fn = (ResetFn)load_hook(h, "dh_fixture_reset");

  test_vst3(listed);
  test_audio_units();
  fs::remove_all(tmp, ec);
  std::puts("test_plugin_editor: ok");
  return 0;
}

#else
int main() {
  dh_test_no_machine_plugins();
  using namespace deckhand::plugins;
  // Elsewhere every call says so, and nothing opens.
  CHECK(!editors_supported());
  CHECK(editors_unsupported_reason() == "plug-in windows are not available on this platform yet");
  std::string err;
  CHECK(!editor_open(nullptr, "x", &err));
  CHECK(editor_open_count() == 0);
  std::puts("test_plugin_editor: plug-in windows are not available on this platform (stub) ok");
  return 0;
}
#endif
