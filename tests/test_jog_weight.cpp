// A jog wheel turned on a touch screen (JogWeight) moves the track by what the finger turned, held still at the end or
// flicked and let go.
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "../src/app/haptics.hpp"
#include "check.hpp"
#include "deckhand/audio/engine.hpp"

using namespace deckhand;

namespace {
constexpr double kTurn = 2 * 3.14159265358979323846, kFrame = 1 / 60.0;

std::unique_ptr<LoadedTrack> flat_track(double seconds, std::vector<GridSection> grid = {{0, 120, 1}}, double bpm = 120) {
  auto audio = std::make_shared<TrackAudio>();
  audio->sample_rate = 44100;
  audio->frames = static_cast<std::uint64_t>(seconds * 44100);
  audio->pcm.assign(audio->frames * 2, 0.5f);
  build_waveform(*audio);
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio;
  t->bpm = bpm;
  t->grid = std::move(grid);
  return t;
}


int g_rate = 48000;

// Time passes in whole device buffers, as in the app: what is left over waits for the next call.
void run(Engine& e, double seconds) {
  constexpr std::uint32_t kBuffer = 512;
  static double owed = 0;
  std::vector<float> buf(kBuffer * 2);
  for (owed += seconds * g_rate; owed >= kBuffer; owed -= kBuffer) e.render(buf.data(), kBuffer);
}
void jog(Engine& e, Op op, int i, double turns = 0) {
  Command c;
  c.op = op;
  c.deck = 0;
  c.i = i;
  c.d = turns;
  e.send(c);
}
double at_ms(Engine& e) { return e.deck(0).position / e.deck(0).sample_rate * 1000; }

// Milliseconds the track moved for a wheel turned by `turns` in `seconds`, lifted right after.
double flick(Engine& e, double turns, double seconds) {
  const double before = at_ms(e);
  JogWeight w;
  jog(e, Op::JogTouch, 1);
  const int frames = static_cast<int>(seconds / kFrame), settle = static_cast<int>(JogWeight::kSettle / kFrame);
  for (int f = 0; f < frames + settle; ++f) {
    jog(e, Op::JogTurn, 1, w.move(f < frames ? turns * kTurn / frames : 0, kFrame) / kTurn);
    run(e, kFrame);
  }
  jog(e, Op::JogTouch, 0);
  for (int i = 0; i < 25; ++i) run(e, 0.02);
  return at_ms(e) - before;
}
}  // namespace

int main() {
  for (const int rate : {48000, 44100, 16000}) {  // 16 kHz: a Bluetooth headset in call mode, where a chunk lasts 32 ms
    g_rate = rate;
    Engine e;
    e.configure_offline(static_cast<std::uint32_t>(rate), 2);
    e.load(0, flat_track(60));
    for (int i = 0; i < 10; ++i) run(e, 0.02);
    CHECK(std::fabs(flick(e, 4, 2.0) - 7200) < 20);  // four turns in, at 1.8 s a turn
    for (const double seconds : {0.15, 0.6, 2.8})
      for (const double turns : {0.25, -0.25}) {
        const double moved = flick(e, turns, seconds);
        std::printf("%d Hz, %+.2f turns in %.2f s: %+.1f ms\n", rate, turns, seconds, moved);
        CHECK(std::fabs(moved - turns * 1800) < 5);
      }
  }
  std::puts("test_jog_weight: ok");
  return 0;
}
