// Plug-in presets: programs (VST3 IUnitInfo program lists, Audio Unit factory presets) and preset files (.vstpreset, .aupreset),
// against the VST3 test module (tests/vst3_fixture, which has a three program list and a program-change parameter) and Apple's
// built-in units. The file codec is tested on its own with hand-built, truncated and corrupted files; the same operations then go
// through the in-process engine and through the engine helper process (with a preset that crashes the plug-in on load). Preset
// folders are a temporary override ($DECKHAND_PRESET_PATH); the machine's own folders and plug-ins are never read.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/plugins/plugin.hpp"
#include "deckhand/plugins/preset.hpp"

using namespace deckhand::plugins;
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

namespace {
bool contains(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

void le32(Bytes& o, std::uint32_t v) {
  for (int k = 0; k < 4; ++k) o.push_back((std::uint8_t)(v >> (8 * k)));
}
void le64(Bytes& o, std::uint64_t v) {
  for (int k = 0; k < 8; ++k) o.push_back((std::uint8_t)(v >> (8 * k)));
}
void text(Bytes& o, const char* s) { o.insert(o.end(), s, s + std::strlen(s)); }

// The fixture's component state: "DHT1", gain (normalised double), mode (normalised double).
Bytes fixture_comp_state(double gain, double mode) {
  Bytes b;
  text(b, "DHT1");
  const auto* g = reinterpret_cast<const std::uint8_t*>(&gain);
  const auto* m = reinterpret_cast<const std::uint8_t*>(&mode);
  b.insert(b.end(), g, g + 8);
  b.insert(b.end(), m, m + 8);
  return b;
}

// A preset file written out by hand, byte by byte, from the format description (not through vst3_preset_encode).
Bytes hand_built(const char* class_id, const Bytes& comp, const Bytes& cont, const char* info) {
  Bytes o;
  text(o, "VST3");
  le32(o, 1);
  text(o, class_id);  // 32 characters
  le64(o, 0);         // patched
  const std::uint64_t comp_at = o.size();
  o.insert(o.end(), comp.begin(), comp.end());
  const std::uint64_t cont_at = o.size();
  o.insert(o.end(), cont.begin(), cont.end());
  const std::uint64_t info_at = o.size();
  text(o, info);
  const std::uint64_t list_at = o.size();
  for (int k = 0; k < 8; ++k) o[40 + (std::size_t)k] = (std::uint8_t)(list_at >> (8 * k));
  text(o, "List");
  le32(o, cont.empty() ? 2 : 3);
  text(o, "Comp");
  le64(o, comp_at);
  le64(o, comp.size());
  if (!cont.empty()) {
    text(o, "Cont");
    le64(o, cont_at);
    le64(o, cont.size());
  }
  text(o, "Info");
  le64(o, info_at);
  le64(o, std::strlen(info));
  return o;
}

void write_bytes(const fs::path& p, const Bytes& b) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream o(p, std::ios::binary | std::ios::trunc);
  o.write(reinterpret_cast<const char*>(b.data()), (std::streamsize)b.size());
}
Bytes read_bytes(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void test_codec() {
  const char* kId = "D3C4A0014448434B54455354474E0001";
  Vst3PresetFile f;
  f.class_id = "d3c4a0014448434b54455354474e0001";
  f.component = {1, 2, 3, 4, 5};
  f.controller = {9, 8, 7};
  f.info_xml = vst3_preset_info_xml("A & B <x>", "Say \"hi\"");
  CHECK(contains(f.info_xml, "A &amp; B &lt;x&gt;") && contains(f.info_xml, "Say &quot;hi&quot;"));
  const Bytes enc = vst3_preset_encode(f);
  CHECK(enc.size() > 48 && std::memcmp(enc.data(), "VST3", 4) == 0 && enc[4] == 1 && std::memcmp(enc.data() + 8, kId, 32) == 0);
  Vst3PresetFile g;
  std::string err;
  CHECK(vst3_preset_decode(enc.data(), enc.size(), g, &err));
  CHECK(g.class_id == kId && g.component == f.component && g.controller == f.controller && g.info_xml == f.info_xml);
  // no controller state, no info
  Vst3PresetFile only;
  only.class_id = kId;
  only.component = {42};
  const Bytes e2 = vst3_preset_encode(only);
  CHECK(vst3_preset_decode(e2.data(), e2.size(), g, &err) && g.component == only.component && g.controller.empty() && g.info_xml.empty());

  // a file built by hand, with chunks in an unusual order and an unknown chunk id, decodes
  Bytes hb = hand_built(kId, {10, 11, 12}, {20, 21}, "<MetaInfo/>");
  CHECK(vst3_preset_decode(hb.data(), hb.size(), g, &err));
  CHECK(g.class_id == kId && g.component == Bytes({10, 11, 12}) && g.controller == Bytes({20, 21}) && g.info_xml == "<MetaInfo/>");

  // every truncation is refused, none reads out of range (run under the sanitizers' eyes in CI)
  for (std::size_t n = 0; n < hb.size(); ++n) {
    Vst3PresetFile t;
    CHECK(!vst3_preset_decode(hb.data(), n, t, &err));
    CHECK(!err.empty());
  }
  CHECK(!vst3_preset_decode(nullptr, 0, g, &err));

  auto patched = [&](std::size_t at, std::uint8_t v) {
    Bytes b = hb;
    b[at] = v;
    return b;
  };
  Vst3PresetFile t;
  CHECK(!vst3_preset_decode(patched(0, 'X').data(), hb.size(), t, &err));            // magic
  CHECK(!vst3_preset_decode(patched(4, 2).data(), hb.size(), t, &err));              // version
  CHECK(!vst3_preset_decode(patched(8, 'Z').data(), hb.size(), t, &err));            // class id not hex
  CHECK(!vst3_preset_decode(patched(47, 0x7f).data(), hb.size(), t, &err));          // list offset beyond the file
  CHECK(!vst3_preset_decode(patched(40, 10).data(), hb.size(), t, &err));            // list offset inside the header
  {
    Bytes b = hb;  // the list's first entry (Comp) points far outside
    const std::size_t list_at = hb.size() - (8 + 3 * 20);
    for (int k = 0; k < 8; ++k) b[list_at + 8 + 12 + (std::size_t)k] = 0xff;  // size = 2^64 - 1
    CHECK(!vst3_preset_decode(b.data(), b.size(), t, &err));
    b = hb;
    for (int k = 0; k < 8; ++k) b[list_at + 8 + 4 + (std::size_t)k] = 0xff;  // offset = 2^64 - 1
    CHECK(!vst3_preset_decode(b.data(), b.size(), t, &err));
    b = hb;
    b[list_at + 4] = 0xff;  // chunk count far beyond what fits
    b[list_at + 5] = 0xff;
    CHECK(!vst3_preset_decode(b.data(), b.size(), t, &err));
    b = hb;
    b[list_at + 8] = 'X';  // no "Comp" chunk any more
    CHECK(!vst3_preset_decode(b.data(), b.size(), t, &err) && contains(err, "component"));
  }
  // random damage never crashes and never reads outside the buffer; whatever decodes has a well-formed class id
  std::mt19937 rng(7);
  int accepted = 0;
  for (int i = 0; i < 4000; ++i) {
    Bytes b = hb;
    const int hits = 1 + (int)(rng() % 4);
    for (int h = 0; h < hits; ++h) b[rng() % b.size()] = (std::uint8_t)rng();
    if ((rng() % 4) == 0) b.resize(rng() % b.size());
    Vst3PresetFile r;
    if (vst3_preset_decode(b.data(), b.size(), r, nullptr)) {
      ++accepted;
      CHECK(r.class_id.size() == 32);
    }
  }
  (void)accepted;
  // pure noise
  for (int i = 0; i < 500; ++i) {
    Bytes b(rng() % 300);
    for (auto& c : b) c = (std::uint8_t)rng();
    Vst3PresetFile r;
    CHECK(!vst3_preset_decode(b.data(), b.size(), r, nullptr));
  }
  std::printf("preset codec: round trip, hand-built file, truncation and damage ok\n");
}

void test_folders(const fs::path& root) {
  PluginInfo info;
  info.format = Format::Vst3;
  info.name = "Some Plug-in";
  info.maker = "Some Maker";
  const fs::path ov = root / "folders";
  dh_test_setenv("DECKHAND_PRESET_PATH", ov.string().c_str());
  auto fo = preset_folders(info);
  CHECK(fo.size() == 1 && fo[0].second == "override");  // DECKHAND_VST3_NO_STANDARD keeps the machine's folders out
  CHECK(list_preset_files(info).empty());                // nothing created either
  CHECK(!fs::exists(ov));
  std::string err;
  const std::string p = preset_save_path(info, "My: Preset?", &err);
  CHECK(deckhand::utf8_path(p) == ov / "My_ Preset_.vstpreset");
  CHECK(preset_save_path(info, "..", &err).empty() && !err.empty());
  CHECK(preset_save_path(info, "", &err).empty());
  const std::string full = (root / "x" / "plain.dat").string();
  CHECK(deckhand::utf8_path(preset_save_path(info, full, &err)).filename() == "plain.dat.vstpreset");
  info.format = Format::AudioUnit;
  CHECK(deckhand::utf8_path(preset_save_path(info, "A", &err)).extension() == ".aupreset");
  info.format = Format::Vst3;
  write_bytes(ov / "b.vstpreset", {1});
  write_bytes(ov / "sub" / "a.VSTPRESET", {1});
  write_bytes(ov / "sub" / "deep" / "d1" / "d2" / "too_deep.vstpreset", {1});
  write_bytes(ov / "other.aupreset", {1});
  write_bytes(ov / "notes.txt", {1});
  const auto l = list_preset_files(info);
  CHECK(l.size() == 2 && l[0].name == "a" && l[1].name == "b" && l[0].scope == "override");
  dh_test_setenv("DECKHAND_PRESET_PATH", "");
  std::printf("preset folders ok\n");
}
}  // namespace

#if defined(DH_VST3_FIXTURE_DIR)
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/ipc.hpp"
#include "deckhand/audio/plugin_host.hpp"
#include "deckhand/audio/remote_engine.hpp"

using namespace deckhand;

namespace {
const char* kGainId = "vst3:D3C4A0014448434B54455354474E0001";
const char* kSingleId = "vst3:D3C4A0014448434B54455354474E0003";
const char* kGainHex = "D3C4A0014448434B54455354474E0001";
const char* kSingleHex = "D3C4A0014448434B54455354474E0003";

bool wait_for(const std::function<bool()>& p, double seconds) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (p()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return p();
}

PluginInfo find_info(const std::vector<PluginInfo>& all, const std::string& id) {
  for (const auto& p : all)
    if (p.id == id) return p;
  CHECK(!"fixture plug-in not found");
  return {};
}
int pid_of(PluginInstance& in, const char* name) {
  for (const auto& p : in.params())
    if (p.name == name) return (int)p.id;
  return -1;
}
double peak_after(PluginInstance& in, float amp, int frames = 512) {
  std::vector<float> l((std::size_t)frames, amp), r((std::size_t)frames, amp), ol((std::size_t)frames, 0), orr((std::size_t)frames, 0);
  const float* ip[2] = {l.data(), r.data()};
  float* op[2] = {ol.data(), orr.data()};
  in.process(ip, op, frames);
  double pk = 0;
  for (int i = 0; i < frames; ++i) pk = std::fmax(pk, std::fabs((double)ol[(std::size_t)i]));
  return pk;
}

void test_programs(const PluginInfo& info) {
  std::string err;
  auto in = open_plugin(info, 48000, 512, &err);
  CHECK(in != nullptr);
  CHECK(in->params().size() == 6);  // the program-change parameter is not a listed parameter
  const auto progs = in->presets();
  CHECK(progs.size() == 3 && progs[0].name == "Flat" && progs[1].name == "Boost" && progs[2].name == "Cut");
  CHECK(progs[0].number == 0 && progs[2].number == 2);
  CHECK(in->current_preset() == 0);
  const int gain = pid_of(*in, "Gain"), mode = pid_of(*in, "Mode");
  CHECK(!in->load_preset(-1) && !in->load_preset(3) && !in->load_preset(1000));
  CHECK(in->current_preset() == 0);

  CHECK(in->load_preset(1));
  CHECK(in->current_preset() == 1);
  CHECK(std::fabs(in->get_norm((std::uint32_t)gain) - 30.0 / 36.0) < 1e-9 && std::fabs(in->get_norm((std::uint32_t)mode) - 1.0) < 1e-9);
  CHECK(std::fabs(peak_after(*in, 0.1f) - 0.1 * std::pow(10.0, 6.0 / 20.0)) < 0.002);  // the processor heard it: +6 dB
  CHECK(in->load_preset(2));
  CHECK(std::fabs(peak_after(*in, 0.1f) - 0.1 * std::pow(10.0, -12.0 / 20.0)) < 0.002);
  CHECK(in->load_preset(1));

  // the saved state after a program is the state an edit of the same values gives (what a chain stores)
  std::vector<std::uint8_t> via_program, via_edit;
  CHECK(in->save_state(via_program));
  auto other = open_plugin(info, 48000, 512, &err);
  CHECK(other != nullptr);
  CHECK(other->set_norm((std::uint32_t)gain, 30.0 / 36.0) && other->set_norm((std::uint32_t)mode, 1.0));
  CHECK(other->save_state(via_edit));
  CHECK(via_program == via_edit);
  // and restoring it into a third instance reproduces the sound
  auto third = open_plugin(info, 48000, 512, &err);
  CHECK(third && third->restore_state(via_program.data(), via_program.size()));
  CHECK(std::fabs(peak_after(*third, 0.1f) - 0.1 * std::pow(10.0, 6.0 / 20.0)) < 0.002);

  // a single-component class lists and selects programs too
  auto one = open_plugin(find_info(scan_installed(), kSingleId), 48000, 512, &err);
  CHECK(one != nullptr);
  CHECK(one->presets().size() == 3 && one->load_preset(2) && one->current_preset() == 2);
  CHECK(std::fabs(peak_after(*one, 0.1f) - 0.1 * std::pow(10.0, -12.0 / 20.0)) < 0.002);
  std::printf("VST3 programs ok\n");
}

void test_files(const PluginInfo& info, const fs::path& root) {
  const fs::path dir = root / "files";
  dh_test_setenv("DECKHAND_PRESET_PATH", dir.string().c_str());
  std::string err;
  auto a = open_plugin(info, 48000, 512, &err);
  CHECK(a != nullptr);
  const int gain = pid_of(*a, "Gain"), mode = pid_of(*a, "Mode");
  CHECK(a->set_norm((std::uint32_t)gain, 0.3) && a->set_norm((std::uint32_t)mode, 0.5));

  const std::string path = preset_save_path(info, "My Sound", &err);
  CHECK(deckhand::utf8_path(path) == dir / "My Sound.vstpreset");
  CHECK(a->save_preset_file(path, "My Sound", &err));
  CHECK(fs::exists(deckhand::utf8_path(path)) && !fs::exists(deckhand::utf8_path(path + ".tmp")));
  const Bytes raw = read_bytes(deckhand::utf8_path(path));
  Vst3PresetFile pf;
  CHECK(vst3_preset_decode(raw.data(), raw.size(), pf, &err));
  CHECK(pf.class_id == kGainHex && pf.component == fixture_comp_state(0.3, 0.5));
  CHECK(pf.controller == Bytes({'C', 'T', 'R', 'L'}));  // the separate controller's own state
  CHECK(contains(pf.info_xml, "value=\"My Sound\"") && contains(pf.info_xml, "Dh Test Gain"));

  auto b = open_plugin(info, 48000, 512, &err);
  CHECK(b != nullptr);
  CHECK(b->load_preset_file(path, &err));
  CHECK(std::fabs(b->get_norm((std::uint32_t)gain) - 0.3) < 1e-9 && std::fabs(b->get_norm((std::uint32_t)mode) - 0.5) < 1e-9);
  std::vector<std::uint8_t> sa, sb;
  CHECK(a->save_state(sa) && b->save_state(sb) && sa == sb);  // loading gives the state the chain would have stored
  CHECK(std::fabs(peak_after(*b, 0.1f) - 0.1 * std::pow(10.0, (-24.0 + 36.0 * 0.3) / 20.0)) < 0.002);

  // the listing finds it (override folder only)
  const auto listed = list_preset_files(info);
  CHECK(listed.size() == 1 && listed[0].name == "My Sound" && listed[0].scope == "override");

  // a preset file written by hand (header, chunks, list) loads
  const Bytes hb = hand_built(kGainHex, fixture_comp_state(0.9, 1.0), {}, "<MetaInfo/>");
  write_bytes(dir / "hand.vstpreset", hb);
  auto c = open_plugin(info, 48000, 512, &err);
  CHECK(c && c->load_preset_file((dir / "hand.vstpreset").string(), &err));
  CHECK(std::fabs(c->get_norm((std::uint32_t)gain) - 0.9) < 1e-9 && std::fabs(c->get_norm((std::uint32_t)mode) - 1.0) < 1e-9);
  // lower case class id is accepted too
  std::string lower = kGainHex;
  for (char& ch : lower) ch = (char)std::tolower((unsigned char)ch);
  write_bytes(dir / "lower.vstpreset", hand_built(lower.c_str(), fixture_comp_state(0.2, 0.0), {}, "x"));
  CHECK(c->load_preset_file((dir / "lower.vstpreset").string(), &err));
  CHECK(std::fabs(c->get_norm((std::uint32_t)gain) - 0.2) < 1e-9);

  // refusals leave the plug-in as it was
  std::vector<std::uint8_t> before, after;
  CHECK(c->save_state(before));
  write_bytes(dir / "other.vstpreset", hand_built(kSingleHex, fixture_comp_state(0.7, 0.0), {}, "x"));  // another plug-in's preset
  CHECK(!c->load_preset_file((dir / "other.vstpreset").string(), &err) && contains(err, "different plug-in"));
  write_bytes(dir / "bad.vstpreset", Bytes(hb.begin(), hb.begin() + 70));  // truncated
  CHECK(!c->load_preset_file((dir / "bad.vstpreset").string(), &err) && !err.empty());
  write_bytes(dir / "junk.vstpreset", Bytes(200, 0x55));
  CHECK(!c->load_preset_file((dir / "junk.vstpreset").string(), &err));
  write_bytes(dir / "empty.vstpreset", {});
  CHECK(!c->load_preset_file((dir / "empty.vstpreset").string(), &err));
  CHECK(!c->load_preset_file((dir / "missing.vstpreset").string(), &err) && contains(err, "no such"));
  CHECK(!c->load_preset_file(dir.string(), &err));  // a folder
  Bytes wrong_state = fixture_comp_state(0.7, 0.0);
  wrong_state[0] = 'Q';  // component refuses its own state
  write_bytes(dir / "refused.vstpreset", hand_built(kGainHex, wrong_state, {}, "x"));
  CHECK(!c->load_preset_file((dir / "refused.vstpreset").string(), &err) && contains(err, "refused"));
  CHECK(c->save_state(after) && before == after);
  std::printf("VST3 preset files ok\n");
}
}  // namespace

namespace {
bool insert_ok(IEngine& e, int target, const std::string& id, int& unit, std::string* err = nullptr) {
  FxChainEdit ed;
  ed.verb = FxChainVerb::Insert;
  ed.target = target;
  ed.kind = EffectKind::Plugin;
  ed.text = id;
  FxChainResult r;
  const bool ok = e.fx_chain_edit(ed, r);
  if (err) *err = r.error;
  unit = ok ? r.id : 0;
  return ok;
}
bool op(IEngine& e, PluginOpKind k, int target, int id, std::string* data = nullptr, std::string* err = nullptr, const std::string& arg = {}) {
  PluginOp o;
  o.kind = k;
  o.target = target;
  o.id = id;
  o.data = arg;
  PluginOpResult r;
  const bool ok = e.plugin_op(o, r);
  if (data) *data = r.data;
  if (err) *err = r.error;
  return ok;
}
// Fixture state blobs (DHV3 + "DHT1" gain mode ...) equal up to float rounding of the two doubles (parameter edits arrive as floats).
bool states_close(const std::string& a, const std::string& b) {
  if (a.empty() || a.size() != b.size() || a.size() < 32) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if ((i < 16 || i >= 32) && a[i] != b[i]) return false;
  for (std::size_t off : {16u, 24u}) {
    double x, y;
    std::memcpy(&x, a.data() + off, 8);
    std::memcpy(&y, b.data() + off, 8);
    if (std::fabs(x - y) > 1e-6) return false;
  }
  return true;
}
bool set_param(IEngine& e, int target, int id, int index, double norm) {
  FxChainEdit ed;
  ed.verb = FxChainVerb::Set;
  ed.target = target;
  ed.id = id;
  ed.field = 16 + index;
  ed.value = norm;
  FxChainResult r;
  return e.fx_chain_edit(ed, r);
}
double norm_of(const std::string& info, const std::string& name) {
  const std::size_t at = info.find("\"name\":\"" + name + "\"");
  CHECK(at != std::string::npos);
  const std::size_t n = info.find("\"norm\":", at);
  CHECK(n != std::string::npos);
  return std::atof(info.c_str() + n + 7);
}

// The operations every engine (in process or helper) offers.
void engine_flow(IEngine& e, const fs::path& dir, bool helper) {
  std::string err, data, st1, st2;
  int a = 0, b = 0;
  CHECK(insert_ok(e, 0, kGainId, a, &err));
  CHECK(insert_ok(e, 0, kGainId, b, &err));

  CHECK(op(e, PluginOpKind::ProgramList, 0, a, &data));
  CHECK(contains(data, "\"supported\":true") && contains(data, "\"current\":0") && contains(data, "{\"number\":1,\"name\":\"Boost\"}") &&
        contains(data, "{\"number\":2,\"name\":\"Cut\"}"));
  CHECK(!op(e, PluginOpKind::ProgramSelect, 0, a, nullptr, &err, "7") && !err.empty());
  CHECK(!op(e, PluginOpKind::ProgramSelect, 0, a, nullptr, &err, "x1"));
  CHECK(!op(e, PluginOpKind::ProgramSelect, 0, a, nullptr, &err, ""));
  CHECK(op(e, PluginOpKind::ProgramSelect, 0, a, nullptr, &err, "1"));
  CHECK(op(e, PluginOpKind::ProgramList, 0, a, &data) && contains(data, "\"current\":1"));
  CHECK(op(e, PluginOpKind::Info, 0, a, &data));
  CHECK(std::fabs(norm_of(data, "Gain") - 30.0 / 36.0) < 1e-6 && std::fabs(norm_of(data, "Mode") - 1.0) < 1e-6);

  // the unit's saved state after a program equals the state after setting the same parameters on another unit
  CHECK(set_param(e, 0, b, 0, 30.0 / 36.0) && set_param(e, 0, b, 3, 1.0));
  CHECK(op(e, PluginOpKind::GetState, 0, a, &st1) && op(e, PluginOpKind::GetState, 0, b, &st2));
  CHECK(states_close(st1, st2));

  // save through the engine: a bare name goes to the (override) preset folder
  CHECK(op(e, PluginOpKind::PresetSave, 0, a, &data, &err, "Engine Sound") && deckhand::utf8_path(data) == dir / "Engine Sound.vstpreset");
  CHECK(fs::exists(deckhand::utf8_path(data)));
  const std::string saved = data;
  CHECK(op(e, PluginOpKind::PresetList, 0, a, &data));
  CHECK(contains(data, "\"extension\":\".vstpreset\"") && contains(data, "\"name\":\"Engine Sound\"") && contains(data, "\"scope\":\"override\""));
  CHECK(!op(e, PluginOpKind::PresetSave, 0, a, nullptr, &err, "..") && !err.empty());
  // load it into the other unit after changing that unit
  CHECK(op(e, PluginOpKind::ProgramSelect, 0, b, nullptr, &err, "2"));
  CHECK(op(e, PluginOpKind::GetState, 0, b, &st2) && st2 != st1);
  CHECK(op(e, PluginOpKind::PresetLoad, 0, b, nullptr, &err, saved));
  CHECK(op(e, PluginOpKind::GetState, 0, b, &st2) && st1 == st2);
  // damaged files are refused with a reason; the unit keeps its state
  std::string trunc = (dir / "trunc.vstpreset").string();
  Bytes full = read_bytes(deckhand::utf8_path(saved));
  write_bytes(deckhand::utf8_path(trunc), Bytes(full.begin(), full.begin() + 60));
  CHECK(!op(e, PluginOpKind::PresetLoad, 0, b, nullptr, &err, trunc) && !err.empty());
  CHECK(!op(e, PluginOpKind::PresetLoad, 0, b, nullptr, &err, (dir / "nothing.vstpreset").string()));
  CHECK(!op(e, PluginOpKind::PresetLoad, 0, b, nullptr, &err, ""));
  CHECK(op(e, PluginOpKind::GetState, 0, b, &st2) && st1 == st2);
  // not a plug-in unit / no such unit
  CHECK(!op(e, PluginOpKind::ProgramList, 0, 9999, nullptr, &err));
  std::printf("%s: programs and preset files ok\n", helper ? "engine helper" : "in-process engine");
}

void test_in_process(const fs::path& root) {
  const fs::path dir = root / "engine-files";
  dh_test_setenv("DECKHAND_PRESET_PATH", dir.string().c_str());
  plugin_host_set_dir((root / "inproc").string());
  plugin_host_set_probe_exe(DH_PLUGIN_PROBE_EXE);
  Engine e;
  e.configure_offline(48000, 2);
  engine_flow(e, dir, false);
}

void test_helper(const fs::path& root, const std::string& helper) {
  const fs::path dir = root / "helper-files";
  dh_test_setenv("DECKHAND_PRESET_PATH", dir.string().c_str());
  const fs::path data_dir = root / "helper";
  fs::create_directories(data_dir);
  RemoteEngine::Options o;
  o.data_dir = data_dir.string();
  o.helper_path = helper;
  o.null_audio = true;
  o.log_level = 2;
  o.backoff_ms = 100;
  RemoteEngine eng(o);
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
  CHECK(ipc::kProtocolVersion >= 14);
  engine_flow(eng, dir, true);

  // a preset that crashes the plug-in while loading takes the helper down, and only the helper: the chain is restored
  int c = 0;
  CHECK(insert_ok(eng, 1, kGainId, c, &err));
  std::string data, before;
  CHECK(op(eng, PluginOpKind::ProgramSelect, 1, c, nullptr, &err, "1"));
  CHECK(op(eng, PluginOpKind::GetState, 1, c, &before));
  const std::string crash_file = (dir / "crash.vstpreset").string();
  write_bytes(deckhand::utf8_path(crash_file), hand_built(kGainHex, fixture_comp_state(0.4242, 0.0), {}, "x"));
  eng.snapshot_chains_now();
  const std::uint32_t old_pid = eng.engine_pid();
  CHECK(!op(eng, PluginOpKind::PresetLoad, 1, c, nullptr, &err, crash_file));
  CHECK(wait_for([&] {
    std::lock_guard<std::mutex> lock(smx);
    for (auto s : statuses)
      if (s == RemoteEngine::Status::Restarted) return true;
    return false;
  }, 25));
  CHECK(eng.engine_pid() != old_pid);
  CHECK(wait_for([&] { return eng.fx_chain(1).count == 1; }, 25));
  const int back = eng.fx_chain(1).unit[0].id;
  CHECK(op(eng, PluginOpKind::Info, 1, back, &data) && contains(data, "\"loaded\":true"));
  CHECK(op(eng, PluginOpKind::GetState, 1, back, &data) && data == before);  // the program selected before the crash survived it
  CHECK(op(eng, PluginOpKind::ProgramSelect, 1, back, nullptr, &err, "2"));  // and the new process works
  eng.shutdown_remote(0);
  std::printf("engine helper: a preset that crashes the plug-in is contained ok\n");
}
}  // namespace
#endif  // DH_VST3_FIXTURE_DIR

#if defined(__APPLE__) && !defined(DECKHAND_PLUGINS_DISABLED)
namespace {
PluginInfo au_info(const char* sub) {
  for (const auto& p : scan_installed())
    if (p.format == Format::AudioUnit && p.type == "aufx" && p.subtype == sub && p.manufacturer == "appl") return p;
  return {};
}

void test_audio_units(const fs::path& root) {
  const PluginInfo delay = au_info("dely"), lowpass = au_info("lpas");
  if (delay.id.empty() || lowpass.id.empty()) {
    std::printf("Audio Unit presets: Apple's delay / low-pass not found, skipped\n");
    return;
  }
  const fs::path dir = root / "au";
  dh_test_setenv("DECKHAND_PRESET_PATH", dir.string().c_str());
  std::string err;
  auto a = open_plugin(delay, 48000, 512, &err);
  CHECK(a != nullptr);
  CHECK(a->params().size() >= 2);
  const auto progs = a->presets();
  if (!progs.empty()) {
    CHECK(a->load_preset(progs[0].number));
    CHECK(a->current_preset() == progs[0].number);
    CHECK(!a->load_preset(123456));
  }
  const ParamInfo& p0 = a->params()[0];
  const double v = p0.min + (p0.max - p0.min) * 0.37;
  CHECK(a->set_plain(p0.id, v));
  a->flush_params();
  const std::string path = preset_save_path(delay, "AU Sound", &err);
  CHECK(deckhand::utf8_path(path) == dir / "AU Sound.aupreset");
  CHECK(a->save_preset_file(path, "AU Sound", &err));
  const Bytes raw = read_bytes(deckhand::utf8_path(path));
  CHECK(raw.size() > 40 && std::memcmp(raw.data(), "<?xml", 5) == 0);  // XML property list
  const std::string body(raw.begin(), raw.end());
  CHECK(contains(body, "<key>name</key>") && contains(body, "AU Sound") && contains(body, "<key>manufacturer</key>"));
  CHECK(list_preset_files(delay).size() == 1);

  auto b = open_plugin(delay, 48000, 512, &err);
  CHECK(b != nullptr);
  CHECK(b->load_preset_file(path, &err));
  CHECK(std::fabs(b->get_plain(p0.id) - v) < std::fabs(p0.max - p0.min) * 1e-3 + 1e-6);

  // refusals: another unit's preset, a plain-text file, a missing file, an empty file, a VST3 preset
  auto l = open_plugin(lowpass, 48000, 512, &err);
  CHECK(l != nullptr);
  CHECK(!l->load_preset_file(path, &err) && contains(err, "different plug-in"));
  write_bytes(dir / "text.aupreset", Bytes{'h', 'e', 'l', 'l', 'o'});
  CHECK(!b->load_preset_file((dir / "text.aupreset").string(), &err) && !err.empty());
  CHECK(!b->load_preset_file((dir / "none.aupreset").string(), &err));
  write_bytes(dir / "empty.aupreset", {});
  CHECK(!b->load_preset_file((dir / "empty.aupreset").string(), &err));
  write_bytes(dir / "vst.aupreset", hand_built("D3C4A0014448434B54455354474E0001", fixture_comp_state(0.5, 0), {}, "x"));
  CHECK(!b->load_preset_file((dir / "vst.aupreset").string(), &err));
  write_bytes(dir / "dict.aupreset",
              Bytes{'<', '?', 'x', 'm', 'l', ' ', 'v', 'e', 'r', 's', 'i', 'o', 'n', '=', '"', '1', '.', '0', '"', '?', '>', '<', 'p', 'l', 'i', 's', 't', ' ', 'v', 'e',
                    'r', 's', 'i', 'o', 'n', '=', '"', '1', '.', '0', '"', '>', '<', 'd', 'i', 'c', 't', '/', '>', '<', '/', 'p', 'l', 'i', 's', 't', '>'});
  CHECK(!b->load_preset_file((dir / "dict.aupreset").string(), &err) && contains(err, "not an Audio Unit preset"));
  std::printf("Audio Unit programs and preset files ok\n");
}
}  // namespace
#endif

int main(int, char** argv) {
  dh_test_no_machine_plugins();
  dh_test_setenv("DECKHAND_EDITOR_OFFSCREEN", "1");
  const fs::path root = fs::temp_directory_path() / ("dh-plugin-presets-" + std::to_string(
#if defined(DH_VST3_FIXTURE_DIR)
                                                          deckhand::ipc::current_pid()
#else
                                                          0
#endif
                                                              ));
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);
  test_codec();
  test_folders(root);
#if defined(DH_VST3_FIXTURE_DIR)
  dh_test_setenv("DECKHAND_VST3_PATH", DH_VST3_FIXTURE_DIR);
  dh_test_setenv("DECKHAND_PLUGIN_PROBE", DH_PLUGIN_PROBE_EXE);
  const auto all = scan_installed();
  const PluginInfo gain = find_info(all, kGainId);
  test_programs(gain);
  test_files(gain, root);
  test_in_process(root);
  std::string helper = (fs::absolute(argv[0]).parent_path() / "deckhand-engine").string();
  if (const char* hp = std::getenv("DECKHAND_ENGINE_BIN")) helper = hp;
  if (fs::exists(helper, ec)) test_helper(root, helper);
  else std::printf("deckhand-engine not built: skipping the helper part\n");
#else
  (void)argv;
#endif
#if defined(__APPLE__) && !defined(DECKHAND_PLUGINS_DISABLED)
  test_audio_units(root);
#endif
  fs::remove_all(root, ec);
  std::puts("test_plugin_presets: ok");
  return 0;
}
