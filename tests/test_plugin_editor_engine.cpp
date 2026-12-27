// Plug-in windows through the engine (docs/PLUGINS.md "Plug-in windows"): the in-process Engine and the engine helper process, both
// with the VST3 test module that has a view (tests/vst3_fixture). Windows are created OFFSCREEN (DECKHAND_EDITOR_OFFSCREEN=1, inherited by
// the helper): nothing appears, no focus moves, no Dock tile. Null audio, nothing is played, no installed plug-in is opened.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/ipc.hpp"
#include "deckhand/audio/plugin_host.hpp"
#include "deckhand/audio/remote_engine.hpp"
#include "deckhand/plugins/editor.hpp"
#include "deckhand/plugins/plugin.hpp"

#if defined(__APPLE__) && defined(DH_VST3_FIXTURE_DIR) && !defined(DECKHAND_PLUGINS_DISABLED)
#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>

using namespace deckhand;
namespace fs = std::filesystem;

namespace {
enum Stat { kCreated, kAttached, kRemoved, kOnSize, kFrameSet, kFrameCleared, kLastW, kLastH, kResizeAccepted, kEdits, kViewReleased, kStatCount };
const char* kGainId = "vst3:D3C4A0014448434B54455354474E0001";
const char* kSingleId = "vst3:D3C4A0014448434B54455354474E0003";

using StatsFn = void (*)(long long*, int);
using EditFn = int (*)(double);
StatsFn g_stats_fn = nullptr;
EditFn g_edit_fn = nullptr;

long long stat(int i) {
  long long v[kStatCount] = {};
  g_stats_fn(v, kStatCount);
  return v[i];
}

bool wait_for(const std::function<bool()>& p, double seconds) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (p()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return p();
}
bool contains(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

int insert_plugin(IEngine& e, int target, const std::string& id, std::string* err = nullptr) {
  FxChainEdit ed;
  ed.verb = FxChainVerb::Insert;
  ed.target = target;
  ed.kind = EffectKind::Plugin;
  ed.text = id;
  ed.value = 0;
  FxChainResult r;
  const bool ok = e.fx_chain_edit(ed, r);
  if (err) *err = r.error;
  return ok ? r.id : 0;
}
bool op(IEngine& e, PluginOpKind k, int target, int id, std::string* data = nullptr, std::string* err = nullptr) {
  PluginOp o;
  o.kind = k;
  o.target = target;
  o.id = id;
  PluginOpResult r;
  const bool ok = e.plugin_op(o, r);
  if (data) *data = r.data;
  if (err) *err = r.error;
  return ok;
}
// The "norm" of the parameter called `name` in an Info JSON.
double norm_of(const std::string& info, const std::string& name) {
  const std::size_t at = info.find("\"name\":\"" + name + "\"");
  CHECK(at != std::string::npos);
  const std::size_t n = info.find("\"norm\":", at);
  CHECK(n != std::string::npos);
  return std::atof(info.c_str() + n + 7);
}
std::string read_all(const std::string& path) {
  std::ifstream in(deckhand::utf8_path(path), std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

struct Notes {
  std::mutex mx;
  std::vector<std::vector<int>> v;  // target, unit, what
  void add(int t, int u, int w) {
    std::lock_guard<std::mutex> lk(mx);
    v.push_back({t, u, w});
  }
  int count(int what) {
    std::lock_guard<std::mutex> lk(mx);
    int n = 0;
    for (const auto& e : v)
      if (e[2] == what) ++n;
    return n;
  }
};

void test_in_process(const std::string& dir) {
  plugin_host_set_dir(dir + "/inproc");
  plugin_host_set_probe_exe(DH_PLUGIN_PROBE_EXE);
  Notes notes;
  plugin_host_editor_set_notify([&](int t, int u, int w) { notes.add(t, u, w); });

  Engine e;
  e.configure_offline(48000, 2);
  std::string err, data;
  const int id = insert_plugin(e, 0, kGainId, &err);
  CHECK(id > 0);
  CHECK(op(e, PluginOpKind::Info, 0, id, &data));
  CHECK(contains(data, "\"editor\":\"maybe\"") && contains(data, "\"editor_open\":false"));
  CHECK(op(e, PluginOpKind::EditorQuery, 0, id, &data));
  CHECK(contains(data, "\"supported\":true") && contains(data, "\"open\":false") && contains(data, "\"support\":\"maybe\""));

  // a unit that is not a plug-in, and one that does not exist
  CHECK(!op(e, PluginOpKind::EditorOpen, 0, 999, nullptr, &err) && !err.empty());

  // open
  CHECK(op(e, PluginOpKind::EditorOpen, 0, id, nullptr, &err));
  CHECK(op(e, PluginOpKind::EditorQuery, 0, id, &data));
  CHECK(contains(data, "\"open\":true") && contains(data, "\"visible\":false") && contains(data, "\"width\":320") && contains(data, "\"height\":200") &&
        contains(data, "\"resizable\":true"));
  CHECK(op(e, PluginOpKind::Info, 0, id, &data) && contains(data, "\"editor_open\":true"));
  CHECK(stat(kAttached) == 1);
  const std::string marker = dir + "/inproc/plugins.editor.open";
  CHECK(contains(read_all(marker), kGainId));  // a crash from here on is remembered
  CHECK(op(e, PluginOpKind::EditorOpen, 0, id, nullptr, &err));  // again: raised
  CHECK(stat(kCreated) == 1);

  // an edit made in the window reaches the parameter mirror, the notifier and the saved chain
  CHECK(g_edit_fn(0.8) == 1);
  CHECK(op(e, PluginOpKind::Info, 0, id, &data));
  CHECK(std::fabs(norm_of(data, "Gain") - 0.8) < 1e-9);
  CHECK(notes.count(2) >= 1);
  const std::string full = fx_chain_save_full(e, 0);
  CHECK(contains(full, kGainId) && contains(full, "\"state\":\""));

  // closing it
  CHECK(op(e, PluginOpKind::EditorClose, 0, id));
  CHECK(stat(kRemoved) == 1 && notes.count(1) == 1);
  CHECK(op(e, PluginOpKind::EditorQuery, 0, id, &data) && contains(data, "\"open\":false"));
  CHECK(read_all(marker).empty());  // marker gone with the window
  CHECK(op(e, PluginOpKind::EditorClose, 0, id));  // none open: fine

  // clearing the chain with a window open closes it (the plug-in view first); loading the saved chain brings the edit back
  CHECK(op(e, PluginOpKind::EditorOpen, 0, id));
  CHECK(e.fx_chain_clear(0));
  // the retired unit is freed by the garbage pass once the audio side has swapped the chain (offline: render a block)
  std::vector<float> scratch(512 * 2);
  CHECK(wait_for([&] { e.render(scratch.data(), 512); e.collect_garbage(); return stat(kRemoved) == 2 && notes.count(1) == 2; }, 10));
  std::string lerr;
  CHECK(fx_chain_load_full(e, 0, full, &lerr));
  const FxChainInfo back = e.fx_chain(0);
  CHECK(back.count == 1);
  CHECK(op(e, PluginOpKind::Info, 0, back.unit[0].id, &data) && std::fabs(norm_of(data, "Gain") - 0.8) < 1e-6);

  // removing the unit with its window open
  CHECK(op(e, PluginOpKind::EditorOpen, 0, back.unit[0].id));
  CHECK(e.fx_remove(0, back.unit[0].id));
  CHECK(wait_for([&] { e.render(scratch.data(), 512); e.collect_garbage(); return stat(kRemoved) == 3; }, 10));
  CHECK(plugins::editor_open_count() == 0);

  // a plug-in without a window
  const int sid = insert_plugin(e, 1, kSingleId, &err);
  CHECK(sid > 0);
  CHECK(!op(e, PluginOpKind::EditorOpen, 1, sid, nullptr, &err) && err == "this plug-in has no window");
  CHECK(plugins::editor_open_count() == 0);

  // crash containment: a window that was open when the process died is remembered, and then refused
  {
    std::ofstream(deckhand::utf8_path(marker), std::ios::binary) << kGainId << "\n";
    const auto crashed = plugin_host_editor_recover();
    CHECK(crashed.size() == 1 && crashed[0] == kGainId);
    CHECK(!fs::exists(deckhand::utf8_path(marker)));
    const int again = insert_plugin(e, 2, kGainId, &err);
    CHECK(again > 0);
    CHECK(!op(e, PluginOpKind::EditorOpen, 2, again, nullptr, &err) && contains(err, "crashed"));
    CHECK(plugins::editor_open_count() == 0);
    plugin_host_editor_unblock(kGainId);
    CHECK(op(e, PluginOpKind::EditorOpen, 2, again, nullptr, &err));
    CHECK(op(e, PluginOpKind::EditorClose, 2, again));
  }
  plugin_host_editor_close_all();
  plugin_host_editor_set_notify({});
  std::printf("in-process engine: window ops ok\n");
}

void test_helper(const std::string& dir, const std::string& helper) {
  const std::string data_dir = dir + "/helper";
  fs::create_directories(data_dir);
  RemoteEngine::Options o;
  o.data_dir = data_dir;
  o.helper_path = helper;
  o.null_audio = true;
  o.log_level = 2;
  o.backoff_ms = 100;
  RemoteEngine eng(o);
  struct Ui {
    std::mutex mx;
    int closed_by_engine = 0, closed_by_user = 0, resets = 0, last_target = -1, last_unit = -1;
  } ui;
  eng.set_ui_request_handler([&](const RemoteEngine::UiRequest& r) {
    std::lock_guard<std::mutex> lk(ui.mx);
    if (r.kind == RemoteEngine::UiRequest::PluginEditorClosed) {
      (r.by_user ? ui.closed_by_user : ui.closed_by_engine)++;
      ui.last_target = r.target;
      ui.last_unit = r.value;
    } else if (r.kind == RemoteEngine::UiRequest::PluginEditorsReset) {
      ++ui.resets;
    }
  });
  std::vector<RemoteEngine::Status> statuses;
  std::mutex smx;
  eng.set_status_callback([&](RemoteEngine::Status s, const std::string&) {
    std::lock_guard<std::mutex> lock(smx);
    statuses.push_back(s);
  });
  std::string err;
  CHECK(eng.connect(err));
  OutputConfig oc;
  CHECK(eng.start(oc, err));
  auto get = [&](int& a, int& b, int& c) {
    EngineEvent drain;  // UI requests are delivered from poll(), as the application's main loop does
    while (eng.poll(drain)) {
    }
    std::lock_guard<std::mutex> lk(ui.mx);
    a = ui.closed_by_engine;
    b = ui.closed_by_user;
    c = ui.resets;
  };

  const int id = insert_plugin(eng, 0, kGainId, &err);
  CHECK(id > 0);
  std::string data;
  CHECK(op(eng, PluginOpKind::Info, 0, id, &data) && contains(data, "\"editor\":\"maybe\""));
  CHECK(op(eng, PluginOpKind::EditorQuery, 0, id, &data) && contains(data, "\"supported\":true") && contains(data, "\"open\":false"));

  // opened in the helper process, on its main thread
  CHECK(op(eng, PluginOpKind::EditorOpen, 0, id, nullptr, &err));
  CHECK(op(eng, PluginOpKind::EditorQuery, 0, id, &data));
  CHECK(contains(data, "\"open\":true") && contains(data, "\"width\":320") && contains(data, "\"visible\":false"));
  const std::string marker = data_dir + "/plugins/plugins.editor.open";
  CHECK(contains(read_all(marker), kGainId));
  CHECK(op(eng, PluginOpKind::EditorClose, 0, id));
  CHECK(op(eng, PluginOpKind::EditorQuery, 0, id, &data) && contains(data, "\"open\":false"));
  int a, b, c;
  CHECK(wait_for([&] { get(a, b, c); return a == 1; }, 10));  // "the engine closed it" reaches the UI as an event
  CHECK(ui.last_target == 0 && ui.last_unit == id && b == 0);

  // removing the unit with the window open
  CHECK(op(eng, PluginOpKind::EditorOpen, 0, id));
  CHECK(eng.fx_remove(0, id));
  CHECK(wait_for([&] { get(a, b, c); return a == 2; }, 15));
  CHECK(read_all(marker).empty());

  // the engine process dies with a window open: the chain comes back, the window is gone, and that plug-in's window is disabled
  const int id2 = insert_plugin(eng, 0, kGainId, &err);
  CHECK(id2 > 0);
  CHECK(op(eng, PluginOpKind::EditorOpen, 0, id2));
  CHECK(contains(read_all(marker), kGainId));
  eng.snapshot_chains_now();
  const std::uint32_t old_pid = eng.engine_pid();
  kill(static_cast<pid_t>(old_pid), SIGKILL);
  CHECK(wait_for([&] {
    std::lock_guard<std::mutex> lock(smx);
    for (auto s : statuses)
      if (s == RemoteEngine::Status::Restarted) return true;
    return false;
  }, 25));
  CHECK(eng.engine_pid() != old_pid);
  get(a, b, c);
  CHECK(c >= 1);  // the UI was told that no plug-in window is open any more
  CHECK(wait_for([&] { return eng.fx_chain(0).count == 1; }, 25));
  const int back = eng.fx_chain(0).unit[0].id;
  CHECK(op(eng, PluginOpKind::EditorQuery, 0, back, &data) && contains(data, "\"open\":false"));
  CHECK(!op(eng, PluginOpKind::EditorOpen, 0, back, nullptr, &err) && contains(err, "crashed"));
  CHECK(fs::exists(deckhand::utf8_path(data_dir + "/plugins/plugins.editor.blocklist")));
  // the plug-in itself still loads and plays (generic parameters keep working)
  CHECK(op(eng, PluginOpKind::Info, 0, back, &data) && contains(data, "\"loaded\":true"));
  eng.shutdown_remote(0);
  std::printf("engine helper: window ops, events and crash recovery ok\n");
}

}  // namespace

int main(int, char** argv) {
  dh_test_no_machine_plugins();
  dh_test_setenv("DECKHAND_EDITOR_OFFSCREEN", "1");
  dh_test_setenv("DECKHAND_VST3_PATH", DH_VST3_FIXTURE_DIR);
  dh_test_setenv("DECKHAND_PLUGIN_PROBE", DH_PLUGIN_PROBE_EXE);
  const std::string dir = (fs::temp_directory_path() / ("dh-plugin-editor-engine-" + std::to_string(ipc::current_pid()))).string();
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir + "/inproc", ec);

  // the module's test hooks come from the same loaded image the engine uses: load the module once here (the factory is cached)
  const std::string bin = std::string(DH_VST3_FIXTURE_DIR) + "/DhTestPlug.vst3/Contents/MacOS/DhTestPlug";
  void* h = dlopen(bin.c_str(), RTLD_NOW);
  CHECK(h);
  g_stats_fn = (StatsFn)dlsym(h, "dh_fixture_stats");
  g_edit_fn = (EditFn)dlsym(h, "dh_fixture_edit");
  CHECK(g_stats_fn && g_edit_fn);

  test_in_process(dir);
  std::string helper = (fs::absolute(argv[0]).parent_path() / "deckhand-engine").string();
  if (const char* hp = std::getenv("DECKHAND_ENGINE_BIN")) helper = hp;
  if (fs::exists(helper, ec)) test_helper(dir, helper);
  else std::printf("deckhand-engine not built: skipping the helper part\n");
  fs::remove_all(dir, ec);
  std::puts("test_plugin_editor_engine: ok");
  return 0;
}

#else
int main() {
  dh_test_no_machine_plugins();
  std::puts("test_plugin_editor_engine: plug-in windows are not available on this platform (stub) ok");
  return 0;
}
#endif
