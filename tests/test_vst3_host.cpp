// VST3 hosting against the test modules built by CMake (tests/vst3_fixture): discovery (moduleinfo and factory through the
// helper), instantiation with a separate controller and with a single component, parameters through the audio-thread queue,
// process context (tempo, playing, beat), state round trip, bypass, the chain adapter, probing in a helper process, and a
// crashing and a broken module that must not take the test down. Plug-ins installed on the machine are only listed from
// their moduleinfo files, never loaded. No audio device, no sound.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/plugins/effect.hpp"
#include "deckhand/plugins/plugin.hpp"
#include "deckhand/plugins/probe.hpp"
#include "deckhand/plugins/vst3.hpp"

#if defined(DH_VST3_FIXTURE_DIR)

#if defined(_WIN32)
#include <process.h>
#define DH_PID _getpid()
#else
#include <unistd.h>
#define DH_PID getpid()
#endif

using namespace deckhand::plugins;
namespace fs = std::filesystem;

static constexpr double kSr = 48000;
static const char* kGainId = "vst3:D3C4A0014448434B54455354474E0001";
static const char* kSingleId = "vst3:D3C4A0014448434B54455354474E0003";
static const char* kCrashId = "vst3:D3C4A0014448434B54455354474E0011";

static void set_env(const char* k, const std::string& v) {
#if defined(_WIN32)
  _putenv_s(k, v.c_str());
#else
  setenv(k, v.c_str(), 1);
#endif
}

static const PluginInfo* find(const std::vector<PluginInfo>& all, const std::string& id) {
  for (const auto& p : all)
    if (p.id == id) return &p;
  return nullptr;
}

static int pid_of(PluginInstance& in, const char* name) {
  for (const auto& p : in.params())
    if (p.name == name) return (int)p.id;
  return -1;
}

static double peak_after(PluginInstance& in, float amp, int frames = 512) {
  std::vector<float> l((std::size_t)frames, amp), r((std::size_t)frames, amp), ol((std::size_t)frames, 0), orr((std::size_t)frames, 0);
  const float* ip[2] = {l.data(), r.data()};
  float* op[2] = {ol.data(), orr.data()};
  in.process(ip, op, frames);
  double pk = 0;
  for (int i = 0; i < frames; ++i) pk = std::fmax(pk, std::fabs((double)ol[(std::size_t)i]));
  return pk;
}

static void write_file(const fs::path& p, const std::string& body) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream o(p, std::ios::binary | std::ios::trunc);
  o << body;
}

static void test_discovery(const fs::path& tmp, std::vector<PluginInfo>& listed) {
  const fs::path dir = tmp / "plugs";
  std::error_code ec;
  fs::create_directories(dir / "sub", ec);
  fs::copy(fs::path(DH_VST3_FIXTURE_DIR) / "DhTestPlug.vst3", dir / "sub" / "DhTestPlug.vst3", fs::copy_options::recursive, ec);
  CHECK(!ec);
  fs::copy(fs::path(DH_VST3_FIXTURE_DIR) / "DhTestCrash.vst3", dir / "DhTestCrash.vst3", fs::copy_options::recursive, ec);
  CHECK(!ec);
  // A bundle whose code is not a module at all, and one with no code.
  write_file(dir / "Junk.vst3" / "Contents" / "Info.plist",
             "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Junk</string>"
             "<key>CFBundlePackageType</key><string>BNDL</string></dict></plist>");
  for (const char* d : {"MacOS", "x86_64-win", "arm64-win", "x86_64-linux", "aarch64-linux"}) {
    write_file(dir / "Junk.vst3" / "Contents" / d / "Junk", "this is not machine code");
    write_file(dir / "Junk.vst3" / "Contents" / d / "Junk.vst3", "this is not machine code");
    write_file(dir / "Junk.vst3" / "Contents" / d / "Junk.so", "this is not machine code");
  }
  fs::create_directories(dir / "Empty.vst3" / "Contents", ec);

  // Without permission to load, a module with no moduleinfo is invisible.
  CHECK(vst3_scan_folders({dir.string()}, false).empty());

  listed = vst3_scan_folders({dir.string()}, true);  // factory listing in the helper process
  const PluginInfo* g = find(listed, kGainId);
  CHECK(g != nullptr);
  CHECK(find(listed, kSingleId) != nullptr);
  CHECK(find(listed, kCrashId) != nullptr);
  CHECK(listed.size() == 4);  // two effect classes per module; controllers, Junk and Empty are not listed
  CHECK(g->format == Format::Vst3 && g->name == "Dh Test Gain" && g->maker == "DeckHand tests");
  CHECK(g->type == "Fx|Gain" && !g->path.empty() && g->version == ((1u << 24) | (2u << 16) | (3u << 8)));

  // moduleinfo.json (with the trailing commas some makers write) is read without loading anything.
  const fs::path info_dir = tmp / "withinfo";
  fs::create_directories(info_dir, ec);
  fs::copy(fs::path(DH_VST3_FIXTURE_DIR) / "DhTestPlug.vst3", info_dir / "DhTestPlug.vst3", fs::copy_options::recursive, ec);
  CHECK(!ec);
  write_file(info_dir / "DhTestPlug.vst3" / "Contents" / "Resources" / "moduleinfo.json",
             "{ \"Name\": \"x\", \"Factory Info\": { \"Vendor\": \"Maker Inc\", },\n"
             "  \"Classes\": [ { \"CID\": \"d3c4a0014448434b54455354474e0001\", \"Category\": \"Audio Module Class\", \"Name\": \"From Info\",\n"
             "      \"Version\": \"2.0\", \"Sub Categories\": [ \"Fx\", \"Delay\", ], },\n"
             "    { \"CID\": \"D3C4A0014448434B54455354474E0002\", \"Category\": \"Component Controller Class\", \"Name\": \"Ctl\" },\n"
             "    { \"CID\": \"D3C4A0014448434B54455354474E0003\", \"Category\": \"Audio Module Class\", \"Name\": \"Synth\",\n"
             "      \"Sub Categories\": [ \"Instrument\", \"Synth\" ] } ], }");
  const auto fi = vst3_scan_folders({info_dir.string()}, false);
  CHECK(fi.size() == 1 && fi[0].id == kGainId && fi[0].name == "From Info" && fi[0].maker == "Maker Inc" && fi[0].type == "Fx|Delay");
  // and a bad moduleinfo falls back to the factory
  write_file(info_dir / "DhTestPlug.vst3" / "Contents" / "Resources" / "moduleinfo.json", "{ nonsense");
  CHECK(vst3_scan_folders({info_dir.string()}, false).empty());
  CHECK(vst3_scan_folders({info_dir.string()}, true).size() == 2);
}

static void test_instance(const PluginInfo& info) {
  std::string err;
  auto in = open_plugin(info, kSr, 512, &err);
  CHECK(in != nullptr);
  CHECK(in->info().id == info.id && in->sample_rate() == kSr && in->max_block() == 512);
  CHECK(in->latency_frames() == 64 && std::fabs(in->latency_seconds() - 64.0 / kSr) < 1e-9 && in->tail_seconds() == 0);

  // Hidden and bypass parameters are not listed; read-only ones are flagged.
  CHECK(in->params().size() == 6);
  const int gain = pid_of(*in, "Gain"), mode = pid_of(*in, "Mode"), link = pid_of(*in, "Link"), tempo = pid_of(*in, "Tempo echo");
  CHECK(gain >= 0 && mode >= 0 && link >= 0 && tempo >= 0 && pid_of(*in, "Secret") < 0 && pid_of(*in, "Bypass") < 0);
  const ParamInfo& pg = in->params()[(std::size_t)in->param_index((std::uint32_t)gain)];
  CHECK(pg.unit == "dB" && pg.min == -24 && pg.max == 12 && std::fabs(pg.def) < 1e-9 && pg.steps == 0 && !pg.read_only);
  const ParamInfo& pm = in->params()[(std::size_t)in->param_index((std::uint32_t)mode)];
  CHECK(pm.steps == 3 && pm.value_strings.size() == 3 && pm.value_strings[0] == "Off" && pm.value_strings[2] == "High");
  CHECK(in->params()[(std::size_t)in->param_index((std::uint32_t)tempo)].read_only);
  CHECK(in->value_string((std::uint32_t)gain, 3.0) == "3.0 dB");
  CHECK(std::fabs(in->to_norm((std::uint32_t)gain, 0.0) - 24.0 / 36.0) < 1e-9);

  // Separate controller: the component's hello message reached it through the connection points (host-made message).
  if (info.id == kGainId) CHECK(in->get_norm((std::uint32_t)link) == 1.0);

  // Unity gain, then automation: the queued value reads back at once and takes effect at the next block.
  CHECK(std::fabs(peak_after(*in, 0.5f) - 0.5) < 1e-5);
  CHECK(in->set_plain((std::uint32_t)gain, -6.0205999));
  CHECK(std::fabs(in->get_plain((std::uint32_t)gain) + 6.0205999) < 1e-6);
  CHECK(std::fabs(peak_after(*in, 0.5f) - 0.25) < 1e-4);
  CHECK(in->set_norm((std::uint32_t)gain, 1.0) && std::fabs(peak_after(*in, 0.1f) - 0.1 * std::pow(10.0, 12.0 / 20.0)) < 1e-4);
  CHECK(!in->set_norm(99999, 0.5) && !in->set_norm((std::uint32_t)gain, NAN));

  // Large calls are split at max_block; the whole call renders.
  CHECK(std::fabs(peak_after(*in, 0.1f, 5000) - 0.1 * std::pow(10.0, 12.0 / 20.0)) < 1e-4);

  // Host tempo, playing flag and musical position reach the plug-in (read back through its output parameter queues).
  in->set_transport({120.0, 8.0, true});
  peak_after(*in, 0.1f);
  CHECK(std::fabs(in->get_norm((std::uint32_t)tempo) - 0.12) < 1e-9);
  CHECK(in->get_norm((std::uint32_t)pid_of(*in, "Playing echo")) == 1.0);
  CHECK(std::fabs(in->get_norm((std::uint32_t)pid_of(*in, "Beat echo")) - 0.008) < 1e-9);
  HostTransport ht;
  CHECK(in->query_host_transport(ht) && ht.tempo_bpm == 120.0 && ht.playing);
  peak_after(*in, 0.1f);  // the beat advances by itself: 512 frames at 120 bpm = 2.1333 beats
  CHECK(std::fabs(in->get_norm((std::uint32_t)pid_of(*in, "Beat echo")) - (8.0 + 512 * 2.0 / kSr) / 1000.0) < 1e-9);
  in->set_transport({90.0, 1.0, false});
  peak_after(*in, 0.1f);
  CHECK(std::fabs(in->get_norm((std::uint32_t)tempo) - 0.09) < 1e-9 && in->get_norm((std::uint32_t)pid_of(*in, "Playing echo")) == 0.0);

  // Bypass copies the input and does not run the plug-in.
  in->set_norm((std::uint32_t)gain, 0.0);
  in->set_bypass(true);
  CHECK(in->bypass() && std::fabs(peak_after(*in, 0.3f) - 0.3) < 1e-6);
  in->set_bypass(false);
  CHECK(std::fabs(peak_after(*in, 0.3f) - 0.3 * std::pow(10.0, -24.0 / 20.0)) < 1e-5);

  // In place processing.
  std::vector<float> a(256, 0.4f), b(256, 0.4f);
  float* io[2] = {a.data(), b.data()};
  in->set_norm((std::uint32_t)gain, 24.0 / 36.0);
  in->process(io, io, 256);
  CHECK(std::fabs(a[100] - 0.4f) < 1e-6 && std::fabs(b[255] - 0.4f) < 1e-6);

  // State round trip into a fresh instance (and the blob refuses garbage and another format).
  in->set_plain((std::uint32_t)gain, -12.0);
  in->set_norm((std::uint32_t)mode, 1.0);
  in->flush_params();
  std::vector<std::uint8_t> blob;
  CHECK(in->save_state(blob) && blob.size() > 16);
  auto other = open_plugin(info, kSr, 512, &err);
  CHECK(other != nullptr);
  CHECK(std::fabs(other->get_plain((std::uint32_t)gain)) < 1e-9);
  CHECK(!other->restore_state(blob.data(), 3));
  const std::uint8_t junk[32] = {1, 2, 3};
  CHECK(!other->restore_state(junk, sizeof junk));
  CHECK(other->restore_state(blob.data(), blob.size()));
  CHECK(std::fabs(other->get_plain((std::uint32_t)gain) + 12.0) < 1e-6 && other->get_norm((std::uint32_t)mode) == 1.0);
  CHECK(std::fabs(peak_after(*other, 0.5f) - 0.5 * std::pow(10.0, -12.0 / 20.0)) < 1e-4);
  other->reset();  // clears and re-activates; the values stay
  CHECK(std::fabs(peak_after(*other, 0.5f) - 0.5 * std::pow(10.0, -12.0 / 20.0)) < 1e-4);
  other.reset();
  in.reset();  // clean teardown, twice over the same module
}

static void test_adapter(const PluginInfo& info) {
  PluginEffect fx;
  std::string err;
  CHECK(fx.load(info, kSr, &err) && fx.loaded() && fx.param_count() == 6);
  fx.set_wet(1.0f);
  fx.set_on(true);
  fx.set_param(0, 0.0f);  // the first listed parameter is the gain: -24 dB
  std::vector<float> buf(2 * 4096, 0.5f);
  fx.run(buf.data(), 4096);
  CHECK(std::fabs(buf[2 * 4000] - 0.5f * (float)std::pow(10.0, -24.0 / 20.0)) < 1e-4f);
  CHECK(fx.busy());
  std::vector<std::uint8_t> st;
  CHECK(fx.save_state(st));
  PluginEffect fy;
  CHECK(fy.load(info, kSr, &err) && fy.restore_state(st.data(), st.size()));
  CHECK(fy.on() && std::fabs(fy.get_param(0)) < 1e-6);
  fx.set_on(false);
  for (int k = 0; k < 8; ++k) fx.run(buf.data(), 1024);
  CHECK(!fx.busy());
}

static void test_probe(const std::vector<PluginInfo>& listed) {
  const PluginInfo* g = find(listed, kGainId);
  const PluginInfo* c = find(listed, kCrashId);
  const ProbeResult in_proc = probe_plugin(*g);
  CHECK(in_proc.ok && in_proc.params == 6 && in_proc.out_peak > 0.2 && std::fabs(in_proc.latency_seconds - 64.0 / 48000) < 1e-6);
  const std::string exe = DH_PLUGIN_PROBE_EXE;
  const ProbeResult ok = probe_out_of_process(exe, g->id, 8000, 48000, 512, g->path);
  CHECK(ok.ok && ok.params == 6);
  CHECK(!probe_out_of_process(exe, "vst3:00000000000000000000000000000001", 8000, 48000, 512, g->path).ok);
  CHECK(!probe_out_of_process(exe, g->id, 8000, 48000, 512, g->path + "-missing").ok);
  // The crashing module takes the helper down, not this process; the catalogue blocks it.
  const ProbeResult bad = probe_out_of_process(exe, c->id, 8000, 48000, 512, c->path);
  CHECK(!bad.ok && bad.error.find("crash") != std::string::npos);
  const PluginInfo* s = find(listed, "vst3:D3C4A0014448434B54455354474E0013");
  CHECK(s != nullptr);
  CHECK(!probe_out_of_process(exe, s->id, 8000, 48000, 512, s->path).ok);
  // A module that does not load at all.
  PluginInfo broken = *g;
  broken.path = (fs::path(g->path).parent_path().parent_path() / "Junk.vst3").string();
  std::string err;
  CHECK(open_plugin(broken, kSr, 512, &err) == nullptr && !err.empty());
  CHECK(!probe_plugin(broken).ok);
  CHECK(!probe_out_of_process(exe, broken.id, 8000, 48000, 512, broken.path).ok);
  PluginInfo nopath = *g;
  nopath.path.clear();
  CHECK(open_plugin(nopath, kSr, 512, &err) == nullptr);
}

static void test_installed_listing() {
  // Whatever VST3 plug-ins this machine has: only listed from moduleinfo files, never loaded.
  set_env("DECKHAND_VST3_PATH", "");
  set_env("DECKHAND_VST3_NO_STANDARD", "");
  const auto found = vst3_scan_folders(vst3_search_dirs(), false);
  for (const auto& p : found) CHECK(p.id.rfind("vst3:", 0) == 0 && p.id.size() == 37 && !p.path.empty());
  std::printf("test_vst3_host: %zu installed effect classes listed from moduleinfo (not loaded)\n", found.size());
}

int main() {
  const fs::path tmp = fs::temp_directory_path() / ("dh_vst3_test_" + std::to_string((long long)DH_PID));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);
  set_env("DECKHAND_VST3_PATH", (tmp / "plugs").string());
  set_env("DECKHAND_VST3_NO_STANDARD", "1");
  set_env("DECKHAND_PLUGIN_PROBE", DH_PLUGIN_PROBE_EXE);

  CHECK(hosting_supported());
  // The pieces the test depends on must exist; report a missing one by name at once instead of waiting on a helper that is not there.
  {
    std::error_code fe;
    const fs::path fx = fs::path(DH_VST3_FIXTURE_DIR);
    if (!fs::is_regular_file(DH_PLUGIN_PROBE_EXE, fe)) {
      std::fprintf(stderr, "test_vst3_host: probe helper not found: %s\n", DH_PLUGIN_PROBE_EXE);
      return 1;
    }
    for (const char* b : {"DhTestPlug", "DhTestCrash"}) {
      if (!fs::is_directory(fx / (std::string(b) + ".vst3") / "Contents", fe)) {
        std::fprintf(stderr, "test_vst3_host: fixture bundle missing: %s\n", (fx / (std::string(b) + ".vst3")).string().c_str());
        return 1;
      }
    }
  }
  std::vector<PluginInfo> listed;
  test_discovery(tmp, listed);
  test_instance(*find(listed, kGainId));
  test_instance(*find(listed, kSingleId));
  test_adapter(*find(listed, kGainId));
  test_probe(listed);
  test_installed_listing();

  fs::remove_all(tmp, ec);
  std::puts("test_vst3_host: ok");
  return 0;
}

#else
int main() {
  std::puts("test_vst3_host: VST3 hosting not built (stub)");
  return 0;
}
#endif
