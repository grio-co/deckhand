// Controller mapping tests: parse the shipped mapping and drive it with fake MIDI.
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "check.hpp"
#include "deckhand/midi/controller.hpp"

using namespace deckhand;

namespace {

struct FakeIO : MidiIO {
  std::vector<std::string> names{"DDJ-FLX4"};
  std::vector<std::vector<std::uint8_t>> sent;
  std::vector<std::string> devices() override { return names; }
  void send(const std::string&, const std::uint8_t* d, std::size_t n) override { sent.emplace_back(d, d + n); }
  bool has(std::uint8_t a, std::uint8_t b, std::uint8_t c) const {
    for (const auto& m : sent)
      if (m.size() == 3 && m[0] == a && m[1] == b && m[2] == c) return true;
    return false;
  }
};

struct Sink : ControlSink {
  std::vector<Command> commands;
  int browsed = 0, presses = 0, loaded = -1;
  void command(const Command& c) override { commands.push_back(c); }
  void browse(int steps) override { browsed += steps; }
  void browse_press() override { ++presses; }
  void load_selected(int deck) override { loaded = deck; }
  const Command& last() const { return commands.back(); }
};

}  // namespace

int main(int argc, char** argv) {
  const std::string path = argc > 1 ? argv[1] : "controllers/ddj-flx4.dhmap";
  std::ifstream f(path);
  CHECK(f.good());
  std::stringstream text;
  text << f.rdbuf();
  Mapping m;
  std::string error;
  if (!parse_mapping(text.str(), m, error)) std::fprintf(stderr, "%s\n", error.c_str());
  CHECK(error.empty());
  CHECK(m.name == "DDJ-FLX4" && m.master_channel == 0 && m.phones_channel == 2 && m.init.size() == 2);

  Mapping bad;
  CHECK(!parse_mapping("name \"x\"\nmatch \"x\"\nin button 90 ZZ play\n", bad, error));
  CHECK(error.find("line 3") != std::string::npos);

  {  // pitch bend (a tempo slider on many controllers): both data bytes are the position
    Mapping bend;
    CHECK(!parse_mapping("name \"b\"\nmatch \"b\"\nin bend B0 tempo deck=1\n", bend, error));  // not a bend status
    CHECK(parse_mapping("name \"b\"\nmatch \"DDJ-FLX4\"\nin bend E0 tempo deck=1\n", bend, error));
    Sink s;
    FakeIO bend_io;
    ControllerHub h(s, {bend});
    h.set_io(&bend_io);
    const auto at = [&](std::uint8_t lsb, std::uint8_t msb) {
      const std::uint8_t msg[3] = {0xE0, lsb, msb};
      h.midi("DDJ-FLX4", msg, 3);
      return s.last();
    };
    CHECK(at(0x00, 0x00).op == Op::Tempo && s.last().deck == 0 && s.last().f == -1.0f);
    CHECK(at(0x7F, 0x7F).f == 1.0f);
    CHECK(std::fabs(at(0x00, 0x40).f) < 0.001f);
    const float coarse = s.last().f;
    CHECK(at(0x7F, 0x40).f > coarse);  // the low byte counts too
  }

  Sink sink;
  FakeIO io;
  ControllerHub hub(sink, {m});
  hub.set_io(&io);
  CHECK(hub.connected().size() == 1);
  CHECK(io.has(0x90, 0x17, 0x7F) && io.has(0x91, 0x17, 0x7F));  // vinyl mode sent on connect
  std::string match;
  int master = -1, phones = -1;
  CHECK(hub.audio_hint(match, master, phones) && match == "ddj-flx4" && master == 0 && phones == 2);

  const auto send = [&](std::uint8_t a, std::uint8_t b, std::uint8_t c) {
    const std::uint8_t msg[3] = {a, b, c};
    hub.midi("DDJ-FLX4", msg, 3);
  };

  send(0x90, 0x0B, 0x7F);  // PLAY deck 1
  CHECK(sink.last().op == Op::PlayToggle && sink.last().deck == 0);
  const std::size_t n = sink.commands.size();
  send(0x90, 0x0B, 0x00);  // release does nothing
  CHECK(sink.commands.size() == n);

#ifdef DECKHAND_ENGINE_HAS_MIC
  send(0xB6, 0x05, 0x7F);  // MIC LEVEL (14-bit)
  send(0xB6, 0x25, 0x7F);
  CHECK(sink.last().op == Op::MicLevel && std::fabs(sink.last().f - 1.0f) < 1e-4f);
#endif
  send(0x91, 0x0C, 0x7F);  // CUE deck 2 press / release
  CHECK(sink.last().op == Op::CueDown && sink.last().deck == 1);
  send(0x91, 0x0C, 0x00);
  CHECK(sink.last().op == Op::CueUp);

  send(0xB0, 0x00, 0x7F);  // tempo deck 1: maximum is the "+" end
  send(0xB0, 0x20, 0x7F);
  CHECK(sink.last().op == Op::Tempo && sink.last().f > 0.999f);
  send(0xB0, 0x00, 0x40);
  send(0xB0, 0x20, 0x00);
  CHECK(std::fabs(sink.last().f) < 0.001f);

  send(0xB6, 0x1F, 0x00);  // crossfader hard left
  send(0xB6, 0x3F, 0x00);
  CHECK(sink.last().op == Op::Crossfader && sink.last().f == 0.0f);
  send(0xB6, 0x18, 0x7F);  // filter knob, deck 2
  CHECK(sink.last().op == Op::Filter && sink.last().deck == 1);
  send(0xB1, 0x0F, 0x00);  // EQ low deck 2
  CHECK(sink.last().op == Op::EqLow && sink.last().deck == 1);

  send(0x90, 0x36, 0x7F);  // jog touch + turn clockwise on the platter
  CHECK(sink.last().op == Op::JogTouch && sink.last().i == 1);
  send(0xB0, 0x22, 0x43);
  CHECK(sink.last().op == Op::JogTurn && sink.last().i == 1 && std::fabs(sink.last().d - 3.0 / 720.0) < 1e-9);
  send(0xB0, 0x21, 0x3E);  // wheel side, counter-clockwise
  CHECK(sink.last().i == 0 && sink.last().d < 0);

  send(0x97, 0x02, 0x7F);  // hot cue pad 3, deck 1
  CHECK(sink.last().op == Op::HotCueDown && sink.last().i == 2 && sink.last().deck == 0);
  send(0x9A, 0x07, 0x7F);  // SHIFT + pad 8, deck 2
  CHECK(sink.last().op == Op::HotCueClear && sink.last().i == 7 && sink.last().deck == 1);
  send(0x99, 0x64, 0x7F);  // beat loop pad 5, deck 2 = 4 beats
  CHECK(sink.last().op == Op::BeatLoop && sink.last().f == 4.0f && sink.last().deck == 1);
  send(0x97, 0x20, 0x7F);  // beat jump pad 1 = back one beat
  CHECK(sink.last().op == Op::BeatJump && sink.last().f == -1.0f);
  send(0x90, 0x4D, 0x7F);  // 4 BEAT / EXIT
  CHECK(sink.last().op == Op::LoopToggle && sink.last().f == 4.0f);
  send(0x80, 0x0C, 0x40);  // a real note-off also releases CUE
  CHECK(sink.last().op == Op::CueUp && sink.last().deck == 0);

  send(0xB6, 0x40, 0x02);  // browse two steps down, then one up
  send(0xB6, 0x40, 0x7F);
  CHECK(sink.browsed == 1);
  send(0x96, 0x47, 0x7F);  // LOAD deck 2
  CHECK(sink.loaded == 1);
  send(0x96, 0x41, 0x7F);
  CHECK(sink.presses == 1);

  // LED feedback follows deck state and only sends changes.
  DeckView decks[kMaxDecks];
  decks[0].loaded = decks[0].playing = true;
  decks[0].hot_cue[1] = 1000;
  decks[0].level = 1.0f;
  decks[1].sync = true;
  io.sent.clear();
  hub.tick(decks, kMaxDecks, 0.0);
  CHECK(io.has(0x90, 0x0B, 0x7F));  // play lit
  CHECK(io.has(0x97, 0x01, 0x7F));  // hot cue 2 lit
  CHECK(io.has(0x97, 0x00, 0x00));  // hot cue 1 dark
  CHECK(io.has(0x91, 0x58, 0x7F));  // sync deck 2
  CHECK(io.has(0x9F, 0x00, 0x7F));  // deck 1 loaded illumination
  CHECK(io.has(0xB0, 0x02, 0x7F));  // level meter full
  CHECK(io.has(0x90, 0x1B, 0x7F));  // hot cue pad mode selected by default
  io.sent.clear();
  hub.tick(decks, kMaxDecks, 0.0);
  CHECK(io.sent.empty());
  decks[0].playing = false;
  hub.tick(decks, kMaxDecks, 0.3);  // paused: blink phase off
  CHECK(io.has(0x90, 0x0B, 0x00));

  // Unplugging removes the controller.
  io.names.clear();
  hub.devices_changed();
  CHECK(hub.connected().empty());

  // ---- shipped and example mappings parse cleanly ----
  for (const char* file : {"controllers/ddj-flx4.dhmap", "controllers/ddj-sb2.dhmap", "controllers/generic-2deck.dhmap.example",
                           "controllers/shift-layer.dhmap.example"}) {
    std::ifstream ef(file);
    CHECK(ef.good());
    std::stringstream et;
    et << ef.rdbuf();
    Mapping em;
    std::string err;
    const bool ok = parse_mapping(et.str(), em, err);
    if (!ok) std::fprintf(stderr, "%s: %s\n", file, err.c_str());
    CHECK(ok);
  }
  Mapping flx;
  CHECK(parse_mapping(text.str(), flx, error));
  {  // beat loop pad LED follows the active loop length
    Sink s2;
    FakeIO i2;
    ControllerHub h2(s2, {flx});
    h2.set_io(&i2);
    DeckView dv[kMaxDecks];
    dv[0].loaded = dv[0].loop_active = true;
    dv[0].bpm = 120;
    dv[0].loop_in = 0;
    dv[0].loop_out = 88200;  // 2 s at 120 BPM = 4 beats
    i2.sent.clear();
    h2.tick(dv, kMaxDecks, 0.0);
    CHECK(i2.has(0x97, 0x64, 0x7F) && i2.has(0x97, 0x63, 0x00));
  }

  // ---- new actions ----
  const auto make = [](const char* body, std::string dev) {
    Mapping mm;
    std::string err;
    const std::string t = "name \"T\"\nmatch \"" + dev + "\"\n" + body;
    if (!parse_mapping(t, mm, err)) std::fprintf(stderr, "%s\n", err.c_str());
    CHECK(err.empty());
    return mm;
  };
  struct Rig {
    Sink sink;
    FakeIO io;
    std::unique_ptr<ControllerHub> hub;
    std::string dev;
    Rig(Mapping mm, std::string d) : dev(d) {
      io.names = {d};
      hub = std::make_unique<ControllerHub>(sink, std::vector<Mapping>{std::move(mm)});
      hub->set_io(&io);
    }
    void send(std::uint8_t a, std::uint8_t b, std::uint8_t c) {
      const std::uint8_t msg[3] = {a, b, c};
      hub->midi(dev, msg, 3);
    }
  };
  {
    Rig r(make(R"(
in button 90 01 key_lock deck=1
in button 90 02 key_shift deck=1 dir=1
in button 90 03 key_shift deck=1 semitones=0
in button 90 04 quantize deck=1
in button 90 05 slip deck=2 hold=1
in button 90 06 reverse deck=1 value=1
in button 90 07 loop_move deck=1 beats=-2
in button 90 08 loop_exit deck=1
in button 90 09 loop_halve deck=1
in button 90 0A loop_double deck=1
in button 90 0B color_fx deck=1 effect=crush
in button 90 0C fx_select unit=master slot=2 dir=1
in button 90 0D fx_on deck=1 slot=3
in button 90 0E fx_time unit=master slot=1 dir=1
in button 90 0F fx_time unit=master slot=1 dir=-1
in abs B0 01 fx_wet unit=master slot=1
in abs B0 02 fx_param deck=1 slot=2
in button 90 10 sampler slot=3
in button 90 11 sampler_stop
in abs B0 03 sampler_level
in button 90 12 master_bpm value=128
in abs B0 04 auto_gain deck=1 lo=-12 hi=6
in rel B0 05 key_shift deck=1
in rel B0 06 fx_select deck=1 slot=1
in button 90 13 sampler_stop slot=2
in abs B0 07 key_shift deck=1 lo=-6 hi=6
out 90 01 key_lock deck=1
out 90 04 quantize deck=1
out 90 05 slip deck=2
out 90 06 reverse deck=1
)", "Act Test"), "Act Test");
    Sink& k = r.sink;
    r.send(0x90, 1, 0x7F);
    CHECK(k.last().op == Op::KeyLock && k.last().i == -1 && k.last().deck == 0);
    r.send(0x90, 2, 0x7F);
    CHECK(k.last().op == Op::KeyShift && k.last().f == 1.0f);
    r.send(0x90, 2, 0x7F);
    CHECK(k.last().f == 2.0f);
    r.send(0x90, 3, 0x7F);
    CHECK(k.last().op == Op::KeyShift && k.last().f == 0.0f);
    r.send(0x90, 4, 0x7F);
    CHECK(k.last().op == Op::Quantize && k.last().i == -1);
    r.send(0x90, 5, 0x7F);
    CHECK(k.last().op == Op::Slip && k.last().i == 1 && k.last().deck == 1);
    r.send(0x90, 5, 0x00);
    CHECK(k.last().op == Op::Slip && k.last().i == 0);
    r.send(0x90, 6, 0x7F);
    CHECK(k.last().op == Op::Reverse && k.last().i == 1);
    r.send(0x90, 7, 0x7F);
    CHECK(k.last().op == Op::LoopMove && k.last().f == -2.0f);
    r.send(0x90, 8, 0x7F);
    CHECK(k.last().op == Op::LoopExit);
    r.send(0x90, 9, 0x7F);
    CHECK(k.last().op == Op::LoopScale && k.last().f == 0.5f);
    r.send(0x90, 10, 0x7F);
    CHECK(k.last().op == Op::LoopScale && k.last().f == 2.0f);
    r.send(0x90, 11, 0x7F);
    CHECK(k.last().op == Op::ColorFx && k.last().i == int(ColorFx::Crush));
    r.send(0x90, 12, 0x7F);
    CHECK(k.last().op == Op::FxSelect && k.last().deck == kFxMaster && k.last().i == 1 &&
          k.last().d == double(EffectKind::Echo));
    r.send(0x90, 13, 0x7F);
    CHECK(k.last().op == Op::FxEnable && k.last().deck == 0 && k.last().i == 2 && k.last().f == 1.0f);
    r.send(0x90, 13, 0x7F);  // toggles off
    CHECK(k.last().f == 0.0f);
    r.send(0x90, 14, 0x7F);  // 1 beat -> 2
    CHECK(k.last().op == Op::FxTime && k.last().deck == kFxMaster && k.last().f == 2.0f);
    r.send(0x90, 15, 0x7F);
    CHECK(k.last().f == 1.0f);
    r.send(0x90, 15, 0x7F);
    CHECK(k.last().f == 0.5f);
    r.send(0xB0, 1, 0x7F);
    CHECK(k.last().op == Op::FxWet && k.last().deck == kFxMaster && k.last().i == 0 && k.last().f == 1.0f);
    r.send(0xB0, 2, 0x00);
    CHECK(k.last().op == Op::FxParam && k.last().deck == 0 && k.last().i == 1 && k.last().f == 0.0f);
    r.send(0x90, 16, 0x7F);
    CHECK(k.last().op == Op::SamplerTrigger && k.last().deck == 2);
    r.send(0x90, 17, 0x7F);
    CHECK(k.last().op == Op::SamplerStop && k.last().i == -1);
    r.send(0x90, 19, 0x7F);
    CHECK(k.last().op == Op::SamplerStop && k.last().i == 0 && k.last().deck == 1);
    r.send(0xB0, 3, 0x7F);
    CHECK(k.last().op == Op::SamplerLevel && k.last().f == 1.0f);
    r.send(0x90, 18, 0x7F);
    CHECK(k.last().op == Op::MasterBpm && k.last().f == 128.0f);
    r.send(0xB0, 4, 0x00);
    CHECK(k.last().op == Op::AutoGain && k.last().f == -12.0f);
    r.send(0xB0, 4, 0x7F);
    CHECK(std::fabs(k.last().f - 6.0f) < 1e-4f);
    r.send(0xB0, 5, 0x41);  // encoder: one semitone up from 0
    CHECK(k.last().op == Op::KeyShift && k.last().f == 1.0f);
    r.send(0xB0, 6, 0x41);
    CHECK(k.last().op == Op::FxSelect && k.last().deck == 0 && k.last().d == double(EffectKind::Echo));
    r.send(0xB0, 6, 0x41);
    CHECK(k.last().d == double(EffectKind::PingPong));
    r.send(0xB0, 7, 0x7F);
    CHECK(k.last().op == Op::KeyShift && k.last().f == 6.0f);

    DeckView dv[kMaxDecks];
    dv[0].key_lock = dv[0].reverse = true;
    dv[1].slip = true;
    r.io.sent.clear();
    r.hub->tick(dv, kMaxDecks, 0.0);
    CHECK(r.io.has(0x90, 1, 0x7F) && r.io.has(0x90, 4, 0x00) && r.io.has(0x90, 5, 0x7F) && r.io.has(0x90, 6, 0x7F));
  }

  // ---- pad modes ----
  {
    Rig r(make(R"(
in button 90 70 pad_mode deck=1 mode=beatloop
in button 90 71 pad_mode deck=1 mode=hotcue
in button 90 72 pad_mode deck=1 mode=sampler
in button 90 73 pad_mode deck=1 mode=keyboard
in button 90 74 pad_mode deck=1 mode=padfx1
in button 90 75 pad_mode deck=1 mode=beatjump
in button 90 76 pad_mode deck=1 mode=keyshift
in button 97 00 hotcue deck=1 slot=1 mode=hotcue
in button 97 00 beatloop deck=1 slot=1 mode=beatloop
in button 97 01 beatloop deck=1 slot=2 mode=beatloop beats=3
in button 97 00 beatjump deck=1 slot=1 mode=beatjump
in button 97 01 beatjump deck=1 slot=2 mode=beatjump
in button 97 02 beatjump deck=1 slot=3 mode=beatjump beats=16
in button 97 00 sampler deck=1 slot=1 mode=sampler offset=8
in button 97 00 keyboard deck=1 slot=3 mode=keyboard
in button 97 00 keyshift deck=1 slot=1 mode=keyshift
in button 97 00 padfx deck=1 pad=1 mode=padfx1 effect=echo beats=0.5 slot=2
out 97 00 loop_beats deck=1 beats=4 mode=beatloop
out 97 00 hotcue deck=1 slot=1 mode=hotcue
out 97 00 key_shift deck=1 slot=3 mode=keyboard
out 97 00 fx_on deck=1 slot=2 effect=echo mode=padfx1
out 97 00 sampler_playing slot=1 offset=8 mode=sampler
out 97 00 loaded deck=1 mode=beatjump
)", "Pad Test"), "Pad Test");
    Sink& k = r.sink;
    std::size_t sent = k.commands.size();
    r.send(0x97, 0, 0x7F);  // default mode is hot cue
    CHECK(k.commands.size() == sent + 1 && k.last().op == Op::HotCueDown && k.last().i == 0);
    r.send(0x90, 0x70, 0x7F);  // switch to beat loop while the pad is still down
    r.send(0x97, 0, 0x00);     // the release still reaches the hot cue
    CHECK(k.last().op == Op::HotCueUp && k.last().i == 0);
    sent = k.commands.size();
    r.send(0x97, 0, 0x7F);
    CHECK(k.commands.size() == sent + 1 && k.last().op == Op::BeatLoop && k.last().f == 0.25f);
    r.send(0x97, 1, 0x7F);
    CHECK(k.last().op == Op::BeatLoop && k.last().f == 3.0f);
    r.send(0x90, 0x75, 0x7F);
    r.send(0x97, 0, 0x7F);
    CHECK(k.last().op == Op::BeatJump && k.last().f == -1.0f);
    r.send(0x97, 1, 0x7F);
    CHECK(k.last().op == Op::BeatJump && k.last().f == 1.0f);
    r.send(0x97, 2, 0x7F);
    CHECK(k.last().f == 16.0f);
    r.send(0x90, 0x72, 0x7F);
    r.send(0x97, 0, 0x7F);
    CHECK(k.last().op == Op::SamplerTrigger && k.last().deck == 8);
    r.send(0x90, 0x73, 0x7F);  // keyboard: key shift, then the hot cue pressed last (slot 1)
    sent = k.commands.size();
    r.send(0x97, 0, 0x7F);
    CHECK(k.commands.size() == sent + 2 && k.commands[sent].op == Op::KeyShift && k.commands[sent].f == 2.0f);
    CHECK(k.last().op == Op::HotCueDown && k.last().i == 0);
    r.send(0x97, 0, 0x00);
    CHECK(k.last().op == Op::HotCueUp && k.last().i == 0);
    r.send(0x90, 0x76, 0x7F);
    r.send(0x97, 0, 0x7F);
    CHECK(k.last().op == Op::KeyShift && k.last().f == -4.0f);
    r.send(0x90, 0x74, 0x7F);  // pad FX: momentary effect
    sent = k.commands.size();
    r.send(0x97, 0, 0x7F);
    CHECK(k.commands.size() == sent + 3);
    CHECK(k.commands[sent].op == Op::FxSelect && k.commands[sent].i == 1 && k.commands[sent].d == double(EffectKind::Echo));
    CHECK(k.commands[sent + 1].op == Op::FxTime && k.commands[sent + 1].f == 0.5f);
    CHECK(k.last().op == Op::FxEnable && k.last().f == 1.0f);
    r.send(0x97, 0, 0x00);
    CHECK(k.last().op == Op::FxEnable && k.last().f == 0.0f);
    sent = k.commands.size();
    r.send(0x97, 0, 0x7F);  // the effect is already selected
    CHECK(k.commands.size() == sent + 2);

    // LEDs: the pad shows the state of its current mode.
    DeckView dv[kMaxDecks];
    SamplerView sv[kSamplerSlots];
    MixerView mv;
    dv[0].loop_active = true;
    dv[0].bpm = 120;
    dv[0].loop_in = 0;
    dv[0].loop_out = 88200;
    dv[0].hot_cue[0] = 100;
    dv[0].key_shift = 2;
    dv[0].fx[1].on = true;
    dv[0].fx[1].kind = EffectKind::Echo;
    sv[8].playing = true;
    int pad_led = -1;
    const auto lit = [&](int mode_note, std::uint8_t expect) {
      r.send(0x90, static_cast<std::uint8_t>(mode_note), 0x7F);
      r.io.sent.clear();
      r.hub->tick(dv, kMaxDecks, &mv, sv, kSamplerSlots, 0.0);
      for (const auto& m : r.io.sent)  // only changes are sent; keep the last value seen
        if (m.size() == 3 && m[0] == 0x97 && m[1] == 0x00) pad_led = m[2];
      return pad_led == expect;
    };
    CHECK(lit(0x70, 0x7F));   // beat loop: loop of 4 beats active
    dv[0].loop_out = 44100;
    CHECK(lit(0x70, 0x00));   // 2 beats: not this pad
    CHECK(lit(0x71, 0x7F));   // hot cue 1 set
    CHECK(lit(0x73, 0x7F));   // keyboard: key shift 2 = pad 3
    CHECK(lit(0x74, 0x7F));   // pad FX: echo running
    dv[0].fx[1].on = false;
    CHECK(lit(0x74, 0x00));
    CHECK(lit(0x72, 0x7F));   // sampler slot 9 playing
    sv[8].playing = false;
    CHECK(lit(0x72, 0x00));
  }

  // ---- modifiers and when= ----
  {
    Rig r(make(R"(
in button 90 7F modifier name=shift
in button 91 7F modifier name=shift deck=2
in button 90 0C cue deck=1 when=!shift
in button 90 0C seek_start deck=1 when=shift
in button 90 0D cue deck=2 when=!shift
in button 90 20 sampler slot=1
in abs B0 10 filter deck=1 when=!shift pickup=1
in abs B0 10 trim deck=1 when=shift pickup=1
out 90 7F modifier name=shift
)", "Shift Test"), "Shift Test");
    Sink& k = r.sink;
    r.send(0x90, 0x0C, 0x7F);
    CHECK(k.last().op == Op::CueDown);
    r.send(0x90, 0x0C, 0x00);
    CHECK(k.last().op == Op::CueUp);
    r.send(0x90, 0x0C, 0x7F);  // press, then shift, then release: the release still ends the cue
    r.send(0x90, 0x7F, 0x7F);
    r.send(0x90, 0x0C, 0x00);
    CHECK(k.last().op == Op::CueUp);
    std::size_t sent = k.commands.size();
    r.send(0x90, 0x0C, 0x7F);
    CHECK(k.commands.size() == sent + 1 && k.last().op == Op::Seek);
    r.send(0x90, 0x20, 0x7F);  // sampler + shift = stop
    CHECK(k.last().op == Op::SamplerStop && k.last().deck == 0);
    DeckView dv[kMaxDecks];
    r.io.sent.clear();
    r.hub->tick(dv, kMaxDecks, 0.0);
    CHECK(r.io.has(0x90, 0x7F, 0x7F));  // modifier LED
    r.send(0x90, 0x7F, 0x00);
    r.send(0x90, 0x20, 0x7F);
    CHECK(k.last().op == Op::SamplerTrigger);
    r.send(0x91, 0x7F, 0x7F);  // deck 2's shift does not touch deck 1's rules
    r.send(0x90, 0x0C, 0x7F);
    CHECK(k.last().op == Op::CueDown && k.last().deck == 0);
    r.send(0x90, 0x0D, 0x7F);  // ...but changes deck 2's
    r.send(0x91, 0x7F, 0x00);

    // soft takeover restarts after a layer change
    dv[0].filter = 0.8f;
    dv[0].trim = 0.2f;
    r.hub->tick(dv, kMaxDecks, 0.1);
    sent = k.commands.size();
    r.send(0xB0, 0x10, 0x7F);  // first sample far from the engine value: ignored
    CHECK(k.commands.size() == sent);
    r.send(0xB0, 0x10, 0x60);  // crosses 0.8: takes over
    CHECK(k.commands.size() == sent + 1 && k.last().op == Op::Filter);
    r.send(0xB0, 0x10, 0x00);
    CHECK(k.last().op == Op::Filter && k.last().f == 0.0f);
    r.send(0x90, 0x7F, 0x7F);  // shift layer drives trim (engine 0.2)
    sent = k.commands.size();
    r.send(0xB0, 0x10, 0x7F);
    CHECK(k.commands.size() == sent);
    r.send(0xB0, 0x10, 0x10);
    CHECK(k.last().op == Op::Trim);
    r.send(0x90, 0x7F, 0x00);  // back to the first layer: waits again
    sent = k.commands.size();
    r.send(0xB0, 0x10, 0x7F);
    CHECK(k.commands.size() == sent);
  }

  // ---- soft takeover default, dead zone ----
  {
    Rig r(make(R"(
defaults pickup=1
in abs B0 01 filter deck=1
in abs B0 02 trim deck=1 pickup=0
in abs B0 03 filter deck=2 deadzone=0.1 pickup=0
in abs B0 04 tempo deck=1
)", "Pickup Test"), "Pickup Test");
    Sink& k = r.sink;
    r.send(0xB0, 1, 0x00);  // before the first tick the engine value is unknown: takes effect at once
    CHECK(k.last().op == Op::Filter && k.last().f == 0.0f);
    DeckView dv[kMaxDecks];
    dv[0].filter = 0.5f;
    dv[0].tempo_range = 0.06;
    dv[0].tempo = 0.03;  // knob position 0.75
    r.hub->tick(dv, kMaxDecks, 0.0);
    std::size_t sent = k.commands.size();
    r.send(0xB0, 1, 0x00);
    r.send(0xB0, 1, 0x10);
    CHECK(k.commands.size() == sent);       // no jump
    r.send(0xB0, 1, 0x7F);               // crossed 0.5
    CHECK(k.commands.size() == sent + 1 && k.last().f == 1.0f);
    r.send(0xB0, 1, 0x20);
    CHECK(k.commands.size() == sent + 2);   // stays engaged
    r.send(0xB0, 2, 0x00);               // pickup=0 on a rule overrides the default
    CHECK(k.last().op == Op::Trim);
    sent = k.commands.size();
    r.send(0xB0, 4, 0x00);
    CHECK(k.commands.size() == sent);
    r.send(0xB0, 4, 0x60);  // 0.756 passes 0.75 from below? starts at 0, crosses 0.75 here
    CHECK(k.last().op == Op::Tempo && std::fabs(k.last().f - 0.512f) < 0.01f);
    r.send(0xB0, 3, 0x42);  // 0.52 is inside the +-0.1 dead zone around the centre
    CHECK(k.last().op == Op::Filter && k.last().deck == 1 && k.last().f == 0.5f);
    r.send(0xB0, 3, 0x7F);  // the ends stay reachable
    CHECK(std::fabs(k.last().f - 1.0f) < 1e-4f);
    r.send(0xB0, 3, 0x00);
    CHECK(std::fabs(k.last().f) < 1e-4f);
  }

  // ---- DDJ-FLX4 BEAT FX channel switch: the packets a real unit sends for each position ----
  {
    Rig r(flx, "DDJ-FLX4");
    const auto move = [&](bool one, bool two) {
      const std::uint8_t on1 = one ? 0x7F : 0x00, on2 = two ? 0x7F : 0x00;
      const std::uint8_t msg[12] = {0x94, 0x10, on1, 0x94, 0x11, 0x00, 0x95, 0x10, 0x00, 0x95, 0x11, on2};
      r.hub->midi(r.dev, msg, sizeof msg);
    };
    const auto select_goes_to = [&] {
      r.send(0x94, 0x63, 0x7F);
      r.send(0x94, 0x63, 0x00);
      CHECK(r.sink.last().op == Op::FxSelect);
      return static_cast<int>(r.sink.last().deck);
    };
    move(true, false);
    CHECK(select_goes_to() == 0);
    move(false, true);
    CHECK(select_goes_to() == 1);
    move(true, true);
    CHECK(select_goes_to() == kFxMaster);
    move(false, true);
    CHECK(select_goes_to() == 1);
    move(true, false);
    CHECK(select_goes_to() == 0);
  }

  // ---- effect unit assignment, master cue, colour-fx LED, learn choices ----
  {
    Rig r(make(R"(
in button 94 10 fx_assign unit=1 target=deck1
in button 94 11 fx_assign unit=1 target=deck2
in button 95 10 fx_assign unit=1 target=master
in button 94 63 fx_select unit=assigned slot=1 effect=echo
in button 94 47 fx_on unit=assigned slot=1
in button 94 4B fx_time unit=1 slot=1 dir=1
in abs 94 02 fx_wet unit=assigned slot=1
in button 94 70 master_cue
in button 94 71 fx_on unit=2 slot=1
out 94 47 fx_on unit=assigned slot=1
out 94 10 fx_assign unit=1 target=deck1
out 94 11 fx_assign unit=1 target=deck2
out 94 70 master_cue
out 94 72 color_fx deck=1
out 94 73 color_fx deck=1 effect=crush
)", "FxRig"), "FxRig");
    Sink& k = r.sink;
    const auto fx_cmds = [&](Op op, int deck) {
      int n = 0;
      for (const Command& c : k.commands) n += c.op == op && c.deck == deck;
      return n;
    };
    r.send(0x94, 0x63, 0x7F);  // unit 1 starts on master
    CHECK(k.last().op == Op::FxSelect && k.last().deck == kFxMaster && static_cast<int>(k.last().d) == int(EffectKind::Echo));
    r.send(0x94, 0x47, 0x7F);
    CHECK(k.last().op == Op::FxEnable && k.last().deck == kFxMaster && k.last().f == 1.0f);
    r.send(0x94, 0x4B, 0x7F);  // time longer: carried over later
    const float beats = k.last().f;
    r.send(0x94, 0x10, 0x7F);  // assign to deck 1 while on
    // old target switched off first, then the effect and time arrive on deck 1
    int off_at = -1, sel_at = -1;
    for (std::size_t i = 0; i < k.commands.size(); ++i) {
      const Command& c = k.commands[i];
      if (c.op == Op::FxEnable && c.deck == kFxMaster && c.f == 0.0f) off_at = static_cast<int>(i);
      if (c.op == Op::FxSelect && c.deck == 0) sel_at = static_cast<int>(i);
    }
    CHECK(off_at >= 0 && sel_at > off_at);
    CHECK(static_cast<int>(k.commands[sel_at].d) == int(EffectKind::Echo));
    CHECK(fx_cmds(Op::FxTime, 0) == 1 && fx_cmds(Op::FxWet, 0) == 1);
    bool carried = false;
    for (const Command& c : k.commands) carried |= c.op == Op::FxTime && c.deck == 0 && c.f == beats;
    CHECK(carried);
    k.commands.clear();
    r.send(0x94, 0x47, 0x7F);  // ON now addresses deck 1 (it was left off)
    CHECK(k.commands.size() == 1 && k.last().op == Op::FxEnable && k.last().deck == 0 && k.last().f == 1.0f);
    r.send(0x94, 0x10, 0x7F);  // same target again: nothing
    r.send(0x94, 0x10, 0x00);  // releases never assign
    CHECK(k.commands.size() == 1);
    r.send(0x94, 0x11, 0x7F);  // deck 2: deck 1 is switched off
    CHECK(k.commands[1].op == Op::FxEnable && k.commands[1].deck == 0 && k.commands[1].f == 0.0f);
    r.send(0x94, 0x02, 0x40);
    CHECK(k.last().op == Op::FxWet && k.last().deck == 1);
    r.send(0x94, 0x71, 0x7F);  // unit 2 is still on master
    CHECK(k.last().op == Op::FxEnable && k.last().deck == kFxMaster);

    // LEDs: assignment, assigned fx_on, master cue, colour effect
    DeckView dv[kMaxDecks];
    MixerView mx;
    mx.head_mix = 0.25f;
    dv[1].fx[0].on = true;
    r.hub->tick(dv, kMaxDecks, &mx, nullptr, 0, 0.0);
    CHECK(r.io.has(0x94, 0x11, 0x7F) && r.io.has(0x94, 0x10, 0x00));
    CHECK(r.io.has(0x94, 0x47, 0x7F));
    CHECK(r.io.has(0x94, 0x70, 0x00) && r.io.has(0x94, 0x72, 0x00) && r.io.has(0x94, 0x73, 0x00));
    dv[0].color_fx = int(ColorFx::DubEcho);
    r.hub->tick(dv, kMaxDecks, &mx, nullptr, 0, 1.0);
    CHECK(r.io.has(0x94, 0x72, 0x7F) && r.io.has(0x94, 0x73, 0x00));
    dv[0].color_fx = int(ColorFx::Crush);
    r.hub->tick(dv, kMaxDecks, &mx, nullptr, 0, 2.0);
    CHECK(r.io.has(0x94, 0x73, 0x7F));

    // master cue: remember head mix, go to master, restore
    k.commands.clear();
    r.send(0x94, 0x70, 0x7F);
    CHECK(k.last().op == Op::HeadMix && k.last().f == 1.0f);
    r.hub->tick(dv, kMaxDecks, &mx, nullptr, 0, 3.0);
    CHECK(r.io.has(0x94, 0x70, 0x7F));
    r.send(0x94, 0x70, 0x00);  // release does nothing
    CHECK(k.commands.size() == 1);
    r.send(0x94, 0x70, 0x7F);
    CHECK(k.last().op == Op::HeadMix && k.last().f == 0.25f && k.commands.size() == 2);
    r.hub->tick(dv, kMaxDecks, &mx, nullptr, 0, 4.0);
    CHECK(r.io.sent.back()[2] == 0x00);
  }
  {  // bad arguments and the reserved mic action
    Mapping bm;
    std::string err;
    CHECK(!parse_mapping("name \"x\"\nmatch \"x\"\nin button 90 01 fx_assign target=deck1\n", bm, err));
    CHECK(!parse_mapping("name \"x\"\nmatch \"x\"\nin button 90 01 fx_assign unit=1 target=deck9\n", bm, err));
    CHECK(!parse_mapping("name \"x\"\nmatch \"x\"\nin button 90 01 fx_on unit=9 slot=1\n", bm, err));
    // The mic actions parse (they send engine commands only when the engine has them: DECKHAND_ENGINE_HAS_MIC).
    CHECK(parse_mapping("name \"x\"\nmatch \"x\"\nin abs14 B6 05 25 mic_level\nin button 90 01 mic_on\n"
                        "in abs B6 06 mic_eq_low\nin abs B6 07 mic_eq_high\nin button 90 02 mic_talkover hold=1\n"
                        "out 90 01 mic_on\nout 90 02 mic_talkover\n", bm, err));
    CHECK(parse_mapping("name \"x\"\nmatch \"x\"\nout 90 01 master_cue\nout 90 02 fx_assign unit=2 target=deck2\n", bm, err));
  }
  {
    Sink k;
    ControllerHub h(k, {});
    for (int learn_decks : {2, 4}) {
      const std::vector<LearnChoice> choices = learn_choices(learn_decks);
      CHECK(choices.size() > 50);
      for (const LearnChoice& c : choices) {
        const bool ok = !c.label.empty() && !c.group.empty() && h.learn_begin(c.action);
        if (!ok) std::fprintf(stderr, "bad learn choice: %s / %s (%s)\n", c.group.c_str(), c.label.c_str(), c.action.c_str());
        CHECK(ok);
      }
    }
    h.learn_cancel();
    bool play = false, cue_master = false, assign = false;
    for (const LearnChoice& c : learn_choices())
      play |= c.group == "Deck 1" && c.label == "Play" && c.action == "play deck=1";
    for (const LearnChoice& c : learn_choices()) {
      cue_master |= c.action == "master_cue";
      assign |= c.action == "fx_assign unit=1 target=deck2";
    }
    CHECK(play && cue_master && assign);
  }

  // ---- MIDI learn on a device without a mapping ----
  {
    Rig r(make("", "Never Matches"), "Mystery Controller");
    ControllerHub& h = *r.hub;
    CHECK(h.connected().empty());  // an auto-created empty mapping is not listed
    Sink& k = r.sink;
    CHECK(!h.learn_begin("frobnicate deck=1") && h.learn_state() == LearnState::Failed);
    CHECK(!h.learn_begin("play deck=9"));

    CHECK(h.learn_begin("play deck=1") && h.learn_state() == LearnState::Waiting);
    r.send(0x80, 0x0B, 0x00);  // a note-off is not a control
    CHECK(h.learn_state() == LearnState::Waiting);
    r.send(0x90, 0x0B, 0x7F);
    CHECK(h.learn_state() == LearnState::Done && h.learn_device() == "Mystery Controller");
    CHECK(h.learn_result() == "in button 90 0B play deck=1");
    CHECK(k.commands.empty());  // captured, not dispatched
    CHECK(h.learn_commit());
    r.send(0x90, 0x0B, 0x7F);   // the learned rule is live
    CHECK(k.last().op == Op::PlayToggle);

    CHECK(h.learn_begin("filter deck=2"));  // 7-bit fader
    for (int v : {0, 20, 45, 70, 100, 127}) r.send(0xB0, 0x07, static_cast<std::uint8_t>(v));
    r.send(0xB0, 0x09, 0x10);               // another control: ignored
    CHECK(h.learn_result(true) == "in abs B0 07 filter deck=2");

    CHECK(h.learn_begin("tempo deck=1"));   // 14-bit fader: MSB 00, LSB 20
    for (int v : {1, 20, 60, 90}) {
      r.send(0xB0, 0x00, static_cast<std::uint8_t>(v));
      r.send(0xB0, 0x20, static_cast<std::uint8_t>(v / 2));
    }
    CHECK(h.learn_result(true) == "in abs14 B0 00 20 tempo deck=1");

    CHECK(h.learn_begin("jog deck=1"));     // relative, 0x40 centred
    for (int v : {0x41, 0x41, 0x3F, 0x42}) r.send(0xB1, 0x22, static_cast<std::uint8_t>(v));
    CHECK(h.learn_result(true) == "in rel B1 22 jog deck=1");

    CHECK(h.learn_begin("browse scale=3")); // relative, 0x01 / 0x7F
    for (int v : {0x01, 0x01, 0x7F, 0x02}) r.send(0xB6, 0x40, static_cast<std::uint8_t>(v));
    CHECK(h.learn_result(true) == "in rel2 B6 40 browse scale=3");

    CHECK(h.learn_begin("sync deck=1"));    // a button that sends control changes
    r.send(0xB0, 0x33, 0x7F);
    CHECK(h.learn_result() == "in button B0 33 sync deck=1");

    CHECK(h.learn_begin("fader deck=1"));   // a note cannot be a fader
    r.send(0x90, 0x01, 0x7F);
    CHECK(h.learn_state() == LearnState::Failed && h.learn_result().empty() && !h.learn_error().empty());
    h.learn_cancel();
    CHECK(h.learn_state() == LearnState::Idle);

    // Saving creates or updates a user mapping; a re-learned action replaces its old line.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "dh_test_learn";
    { std::error_code rm_ec; fs::remove_all(dir, rm_ec); }
    std::string err;
    CHECK(save_user_mapping("Mystery Controller", {"in button 90 0B play deck=1", "in abs B0 07 filter deck=2"},
                            dir.string(), &err));
    CHECK(save_user_mapping("Mystery Controller", {"in button 90 0C play deck=1", "in abs B0 08 filter deck=2 pickup=1"},
                            dir.string(), &err));
    CHECK(!save_user_mapping("Mystery Controller", {"in button 90 0C bogus"}, dir.string(), &err));
    const std::vector<Mapping> loaded = load_mappings({dir.string()});
    CHECK(loaded.size() == 1 && loaded[0].name == "Mystery Controller" && loaded[0].in.size() == 2);
    CHECK(loaded[0].in[0].data1 == 0x0C && loaded[0].in[1].data1 == 0x08 && loaded[0].in[1].pickup == 1);
    { std::error_code rm_ec; fs::remove_all(dir, rm_ec); }
  }

  // ---- per-controller options: jog feel, calibration, soft takeover, LEDs, last measured turn, mapping choice ----
  {
    Rig r(flx, "DDJ-FLX4");
    const std::string name = r.hub->connected().at(0);
    r.send(0x90, 0x36, 0x7F);  // touch the platter
    r.send(0xB0, 0x22, 0x43);  // +3 ticks
    const double plain = r.sink.last().d;
    CHECK(std::fabs(plain - 3.0 / 720.0) < 1e-9);
    DeviceOptions o;
    o.jog_scale = 2.0;
    r.hub->set_device_options(name, o);
    r.send(0xB0, 0x22, 0x43);
    CHECK(std::fabs(r.sink.last().d - 2.0 * plain) < 1e-9);
    o.ticks_per_rev = 1440;  // a calibration replaces the mapping's 720
    r.hub->set_device_options(name, o);
    r.send(0xB0, 0x22, 0x43);
    CHECK(std::fabs(r.sink.last().d - 2.0 * 3.0 / 1440.0) < 1e-9);
    r.send(0x90, 0x36, 0x00);  // let go: the turn is remembered for the calibration helper
    CHECK(r.hub->last_jog_ticks(name) == 9.0 && r.hub->last_jog_ticks("another") == 0.0);
    CHECK(r.hub->device_options(name).jog_scale == 2.0 && r.hub->device_options("another").jog_scale == 1.0);  // per controller
    o.jog_scale = 1000;  // out of range values are clamped, never trusted
    o.ticks_per_rev = -5;
    r.hub->set_device_options(name, o);
    CHECK(r.hub->device_options(name).jog_scale == 8.0 && r.hub->device_options(name).ticks_per_rev == 0.0);

    // LEDs off keeps them dark, and back on lights them again
    r.hub->set_device_options(name, DeviceOptions{});
    DeckView dv[kMaxDecks];
    dv[0].loaded = dv[0].playing = true;
    r.io.sent.clear();
    r.hub->tick(dv, kMaxDecks, 0.0);
    CHECK(r.io.has(0x90, 0x0B, 0x7F));
    DeviceOptions dark;
    dark.leds = false;
    r.hub->set_device_options(name, dark);
    r.io.sent.clear();
    r.hub->tick(dv, kMaxDecks, 0.1);
    CHECK(r.io.has(0x90, 0x0B, 0x00) && !r.io.has(0x90, 0x0B, 0x7F));
    r.hub->set_device_options(name, DeviceOptions{});
    r.io.sent.clear();
    r.hub->tick(dv, kMaxDecks, 0.2);
    CHECK(r.io.has(0x90, 0x0B, 0x7F));
  }
  {  // soft takeover per controller: an absolute control far from the engine's value waits until the knob passes it
    for (int mode : {-1, 0, 1}) {
      Rig r(make("in abs B0 01 filter deck=1\n", "padtest"), "padtest");
      DeviceOptions o;
      o.pickup = mode;
      r.hub->set_device_options("T", o);
      DeckView dv[kMaxDecks];
      dv[0].loaded = true;
      dv[0].filter = 0.5f;
      r.hub->tick(dv, kMaxDecks, 0.0);
      r.send(0xB0, 0x01, 0x7F);  // the knob is at the end, the engine at the middle
      const bool moved = !r.sink.commands.empty();
      CHECK(moved == (mode != 1));
      if (mode == 1) {
        r.send(0xB0, 0x01, 0x40);  // passes the engine's value: takes over
        CHECK(!r.sink.commands.empty());
      }
    }
  }
  {  // two mappings fit one device: the user's choice wins, a reload keeps it and the options
    Rig r(make("in button 90 01 play deck=1\n", "twin"), "twin");
    Mapping other = make("in button 90 02 play deck=1\n", "twin");
    other.name = "Twin B";
    std::vector<Mapping> both;
    both.push_back(make("in button 90 01 play deck=1\n", "twin"));
    both.push_back(other);
    r.hub->reload_mappings(both);
    CHECK(r.hub->connected().size() == 1 && r.hub->connected()[0] == "T");  // the first one by default
    r.hub->prefer_mappings({"Twin B"});
    r.hub->reload_mappings(both);
    CHECK(r.hub->connected().size() == 1 && r.hub->connected()[0] == "Twin B");
    r.sink.commands.clear();
    r.send(0x90, 0x02, 0x7F);
    CHECK(!r.sink.commands.empty());
  }
  {  // the user's pad set-up, SHIFT as the unit's own software has it, and SMART CFX (the shipped DDJ-FLX4 mapping)
    PadConfig pc;
    CHECK(PadConfig::from_text(pc.to_text()) == pc);
    CHECK(PadConfig::from_text("garbage;jump=x;fx=nothing:x;hotcue=99") == PadConfig());
    pc.hotcue[2] = 5;
    pc.jump[0] = -4;
    pc.fx[8] = pad_effect_kind("flanger");
    pc.fx_beats[8] = 2;
    CHECK(pad_effect_kind("flanger") > 0 && PadConfig::from_text(pc.to_text()) == pc && !(pc == PadConfig()));
    Sink s2;
    FakeIO i2;
    ControllerHub h2(s2, {m});
    h2.set_io(&i2);
    CHECK(h2.connected().size() == 1);
    const auto note = [&](std::uint8_t st, std::uint8_t d1, std::uint8_t v) {
      const std::uint8_t msg[3] = {st, d1, v};
      h2.midi("DDJ-FLX4", msg, 3);
    };
    const auto press = [&](std::uint8_t st, std::uint8_t d1) { note(st, d1, 0x7F); };
    const auto release = [&](std::uint8_t st, std::uint8_t d1) { note(st, d1, 0x00); };
    h2.set_pad_config(pc);
    press(0x97, 0x02);  // pad 3 now holds hot cue 6
    CHECK(s2.last().op == Op::HotCueDown && s2.last().i == 5);
    release(0x97, 0x02);
    press(0x98, 0x02);  // SHIFT + pad 3 deletes that cue
    CHECK(s2.last().op == Op::HotCueClear && s2.last().i == 5);
    h2.set_pad_mode(0, 2);
    CHECK(pad_state_mode(h2.pad_state(), 0) == 2 && pad_state_mode(h2.pad_state(), 1) == 0);
    press(0x97, 0x20);
    CHECK(s2.last().op == Op::BeatJump && s2.last().f == -4.0f);
    std::size_t before = s2.commands.size();
    press(0x98, 0x27);  // SHIFT + pad 8: every jump size doubles; no jump
    CHECK(s2.commands.size() == before && pad_state_jump_page(h2.pad_state()) == 1);
    press(0x97, 0x20);
    CHECK(s2.last().op == Op::BeatJump && s2.last().f == -8.0f);
    press(0x98, 0x26);  // and back
    press(0x98, 0x26);
    CHECK(pad_state_jump_page(h2.pad_state()) == -1);
    press(0x97, 0x21);
    CHECK(s2.last().op == Op::BeatJump && s2.last().f == 0.5f);
    h2.set_pad_mode(0, 1);
    before = s2.commands.size();
    press(0x98, 0x10);  // SHIFT + pad 1 in pad FX: pad 9
    bool picked = false, timed = false;
    for (std::size_t i = before; i < s2.commands.size(); ++i) {
      picked = picked || (s2.commands[i].op == Op::FxSelect && static_cast<int>(s2.commands[i].d) == pad_effect_kind("flanger"));
      timed = timed || (s2.commands[i].op == Op::FxTime && s2.commands[i].f == 2.0f);
    }
    CHECK(picked && timed && s2.last().op == Op::FxEnable && s2.last().f == 1.0f);
    release(0x98, 0x10);
    CHECK(s2.last().op == Op::FxEnable && s2.last().f == 0.0f);
    h2.set_pad_mode(0, 3);  // sampler: SHIFT + pad stops a loop, leaves a one-shot alone, loads into an empty slot
    DeckView dv[kMaxDecks]{};
    MixerView mx{};
    SamplerView sv[kSamplerSlots]{};
    sv[0].loaded = true;
    sv[1].loaded = sv[1].loop = true;
    h2.tick(dv, kMaxDecks, &mx, sv, kSamplerSlots, 0.0);
    before = s2.commands.size();
    press(0x98, 0x30);
    CHECK(s2.commands.size() == before && s2.loaded == -1);
    press(0x98, 0x31);
    CHECK(s2.commands.size() == before + 1 && s2.last().op == Op::SamplerStop && s2.last().deck == 1 && s2.last().i == 0);
    press(0x98, 0x32);
    CHECK(s2.commands.size() == before + 1 && s2.loaded == kLoadToSamplerSlot + 2);
    before = s2.commands.size();
    press(0x96, 0x00);  // SMART CFX: the next colour effect on both decks
    CHECK(s2.commands.size() == before + 2 && s2.commands[before].op == Op::ColorFx && s2.commands[before].deck == 0 && s2.last().op == Op::ColorFx && s2.last().deck == 1);
  }
  CHECK(std::string(pad_mode_name(3)) == "sampler" && std::string(pad_mode_name(8)) == "stems" && std::string(pad_mode_name(9)).empty());

  {  // ---- the shipped DDJ-SB2 mapping: the messages of the manufacturer's list do what the unit's labels say ----
    std::ifstream sf("controllers/ddj-sb2.dhmap");
    CHECK(sf.good());
    std::stringstream st;
    st << sf.rdbuf();
    Mapping sb;
    std::string err;
    if (!parse_mapping(st.str(), sb, err)) std::fprintf(stderr, "%s\n", err.c_str());
    CHECK(err.empty() && sb.name == "DDJ-SB2" && sb.master_channel == 0 && sb.phones_channel == 2 && sb.init.size() == 4);
    Rig r(sb, "PIONEER DDJ-SB2");  // matched by a part of the device's name
    Sink& k = r.sink;
    CHECK(r.hub->connected().size() == 1);
    for (std::uint8_t ch = 0; ch < 4; ++ch) CHECK(r.io.has(static_cast<std::uint8_t>(0x90 + ch), 0x17, 0x7F));  // vinyl mode, every deck
    // The unit switches a side to deck 3 / 4 by itself and then sends on that deck's channel.
    for (std::uint8_t d = 0; d < 4; ++d) {
      r.send(static_cast<std::uint8_t>(0x90 + d), 0x0B, 0x7F);  // PLAY
      CHECK(k.last().op == Op::PlayToggle && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x90 + d), 0x0C, 0x7F);  // CUE
      CHECK(k.last().op == Op::CueDown && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x90 + d), 0x0C, 0x00);
      CHECK(k.last().op == Op::CueUp && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x03, 0x7F);  // hot cue pad 4 (pads: channels 8..11)
      CHECK(k.last().op == Op::HotCueDown && k.last().i == 3 && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x0B, 0x7F);  // SHIFT + pad 4
      CHECK(k.last().op == Op::HotCueClear && k.last().i == 3 && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x41, 0x7F);  // hot cue 5-8 mode, pad 2 = hot cue 6
      CHECK(k.last().op == Op::HotCueDown && k.last().i == 5 && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x12, 0x7F);  // auto loop pad 3 = 4 beats
      CHECK(k.last().op == Op::BeatLoop && k.last().f == 4.0f && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x20, 0x7F);  // manual loop: in, out, exit, reloop
      CHECK(k.last().op == Op::LoopIn && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x21, 0x7F);
      CHECK(k.last().op == Op::LoopOut && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x22, 0x7F);
      CHECK(k.last().op == Op::LoopExit && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x97 + d), 0x23, 0x7F);
      CHECK(k.last().op == Op::Reloop && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0xB0 + d), 0x13, 0x7F);  // channel fader, 14-bit
      r.send(static_cast<std::uint8_t>(0xB0 + d), 0x33, 0x7F);
      CHECK(k.last().op == Op::Fader && k.last().deck == d && k.last().f > 0.999f);
      r.send(0xB6, static_cast<std::uint8_t>(0x17 + d), 0x7F);  // FILTER CH1..CH4
      CHECK(k.last().op == Op::Filter && k.last().deck == d);
      r.send(static_cast<std::uint8_t>(0x90 + d), 0x1A, 0x7F);  // KEY LOCK
      CHECK(k.last().op == Op::KeyLock && k.last().deck == d);
      r.send(0x96, static_cast<std::uint8_t>(0x46 + d), 0x7F);  // LOAD
      CHECK(k.loaded == d);
    }
    r.send(0x90, 0x36, 0x7F);  // jog: touch, then the platter clockwise (65 = one tick) and the wheel side back
    CHECK(k.last().op == Op::JogTouch && k.last().i == 1);
    r.send(0xB0, 0x22, 0x41);
    CHECK(k.last().op == Op::JogTurn && k.last().i == 1 && k.last().d > 0);
    r.send(0xB1, 0x21, 0x3F);
    CHECK(k.last().op == Op::JogTurn && k.last().i == 0 && k.last().d < 0 && k.last().deck == 1);
    r.send(0xB2, 0x00, 0x7F);  // tempo deck 3: maximum is the "+" end
    r.send(0xB2, 0x20, 0x7F);
    CHECK(k.last().op == Op::Tempo && k.last().deck == 2 && k.last().f > 0.999f);
    r.send(0xB6, 0x1F, 0x00);  // crossfader hard left
    r.send(0xB6, 0x3F, 0x00);
    CHECK(k.last().op == Op::Crossfader && k.last().f == 0.0f);
    const int before = k.browsed;
    r.send(0xB6, 0x40, 0x01);  // BROWSE one step clockwise, then press
    CHECK(k.browsed == before + 1);
    r.send(0xB6, 0x40, 0x7F);
    CHECK(k.browsed == before);
    r.send(0x96, 0x41, 0x7F);
    CHECK(k.presses == 1);
    std::size_t sent_before = k.commands.size();
    r.send(0x97, 0x30, 0x7F);  // sampler pad 1
    CHECK(k.commands.size() == sent_before + 1 && k.last().i == 0);
    r.send(0x94, 0x47, 0x7F);  // FX1 ON 1: deck 1's first effect slot; FX2 knob 3: deck 2's third
    CHECK(k.commands.size() == sent_before + 2 && k.last().deck == 0);
    r.send(0xB5, 0x06, 0x7F);
    r.send(0xB5, 0x26, 0x7F);
    CHECK(k.last().deck == 1);
    sent_before = k.commands.size();
    r.send(0x90, 0x72, 0x7F);  // DECK: the unit's own business
    r.send(0x90, 0x70, 0x7F);  // PAD TRANS: not mapped
    CHECK(k.commands.size() == sent_before);
  }

  std::puts("controller ok");
  return 0;
}
