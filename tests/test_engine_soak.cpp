// Long-set behaviour on the offline engine: sync never moves a playing deck, stem decks stay in step, loops can be
// scratched, bad samples do not poison the mixer, and a long run of loads / loops / sync / scratch / effects / sampler
// stays finite, frees what it replaces and leaves no deck stuck.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <random>
#include <vector>

#include "../src/audio/stemset.hpp"
#include "check.hpp"
#include "deckhand/audio/engine.hpp"

using namespace deckhand;

namespace {

constexpr int kSr = 44100;
constexpr int kCh = 4;
const double kPi = 3.14159265358979323846;

std::shared_ptr<TrackAudio> sine_audio(double hz, double seconds) {
  auto a = std::make_shared<TrackAudio>();
  a->sample_rate = kSr;
  a->frames = static_cast<std::uint64_t>(seconds * kSr);
  a->pcm.resize(a->frames * 2);
  for (std::uint64_t i = 0; i < a->frames; ++i)
    a->pcm[i * 2] = a->pcm[i * 2 + 1] = 0.4f * static_cast<float>(std::sin(2 * kPi * hz * static_cast<double>(i) / kSr));
  build_waveform(*a);
  return a;
}

std::unique_ptr<LoadedTrack> track(std::shared_ptr<const TrackAudio> a, double bpm) {
  auto t = std::make_unique<LoadedTrack>();
  t->audio = std::move(a);
  t->bpm = bpm;
  t->grid.push_back({0, bpm, 1});
  return t;
}

Command cmd(Op op, int deck, float f = 0, int i = 0, double d = 0) {
  Command c;
  c.op = op;
  c.deck = static_cast<std::uint8_t>(deck);
  c.f = f;
  c.i = i;
  c.d = d;
  return c;
}

// Renders in device-sized callbacks; every sample must be finite and within full scale.
void run(Engine& e, double seconds) {
  float out[256 * kCh];
  for (int left = static_cast<int>(seconds * kSr); left > 0;) {
    const int n = std::min(256, left);
    e.render(out, static_cast<std::uint32_t>(n));
    for (int i = 0; i < n * kCh; ++i) CHECK(std::isfinite(out[i]) && std::fabs(out[i]) <= 1.0001f);
    left -= n;
  }
  e.collect_garbage();
}

bool about(double a, double b) { return std::fabs(a - b) < 0.1; }

void sync_load_does_not_jump() {
  Engine e;
  e.configure_offline(kSr, kCh);
  e.load(1, track(sine_audio(220, 30), 100));
  e.send(cmd(Op::PlayToggle, 1));
  e.send(cmd(Op::SyncToggle, 1));
  e.send(cmd(Op::SyncToggle, 0));
  run(e, 0.5);
  e.load(0, track(sine_audio(330, 30), 130));  // both sync lit, new track on the free deck
  run(e, 0.2);
  CHECK(about(e.deck(1).bpm, 100) && about(e.deck(0).bpm, 100));
  e.send(cmd(Op::PlayToggle, 0));
  run(e, 0.5);
  CHECK(about(e.deck(1).bpm, 100) && about(e.deck(0).bpm, 100));
}

void synced_chain_follows_what_is_heard() {
  Engine e;
  e.configure_offline(kSr, kCh);
  e.load(0, track(sine_audio(220, 30), 100));
  e.load(1, track(sine_audio(330, 30), 90));
  e.load(2, track(sine_audio(440, 30), 130));
  for (int d = 0; d < 3; ++d) e.send(cmd(Op::PlayToggle, d));
  e.send(cmd(Op::SyncToggle, 0));
  e.send(cmd(Op::SyncToggle, 1));
  run(e, 0.5);
  CHECK(about(e.deck(0).bpm, 130) && about(e.deck(1).bpm, 130));
}

void reverse_scratch_in_a_loop_settles() {
  Engine e;
  e.configure_offline(kSr, kCh);
  e.load(0, track(sine_audio(220, 30), 120));
  e.send(cmd(Op::PlayToggle, 0));
  run(e, 2.0);
  e.send(cmd(Op::BeatLoop, 0, 1.0f));
  run(e, 0.1);
  e.send(cmd(Op::JogTouch, 0, 0, 1));
  e.send(cmd(Op::JogTurn, 0, 0, 1, -0.5));
  run(e, 1.0);
  const double p = e.deck(0).position;
  run(e, 0.1);
  CHECK(std::fabs(e.deck(0).position - p) < 500.0);  // the held platter has come to rest
}

void bad_samples_do_not_poison() {
  Engine e;
  e.configure_offline(kSr, kCh);
  auto bad = sine_audio(220, 5);
  bad->pcm[2000] = std::numeric_limits<float>::quiet_NaN();
  bad->pcm[4001] = std::numeric_limits<float>::infinity();
  e.load(0, track(bad, 120));
  e.send(cmd(Op::PlayToggle, 0));
  run(e, 0.5);
  e.load(0, track(sine_audio(220, 5), 120));
  e.send(cmd(Op::PlayToggle, 0));
  run(e, 0.2);
  float out[256 * kCh];
  e.render(out, 256);
  float peak = 0;
  for (int i = 0; i < 256; ++i) peak = std::max(peak, std::fabs(out[i * kCh]));
  CHECK(peak > 0.1f);
}

std::unique_ptr<StemSet> stems_of(const TrackAudio& a) {
  std::vector<float> q(a.frames);
  for (std::size_t i = 0; i < q.size(); ++i) q[i] = a.pcm[i * 2] * 0.25f;
  const float* ch[kStems] = {q.data(), q.data(), q.data(), q.data()};
  auto s = std::make_unique<StemSet>();
  s->assign_from_float(ch, ch, static_cast<std::int64_t>(a.frames), kSr);
  return s;
}

void synced_stem_deck_stays_in_step() {
  Engine e;
  e.configure_offline(kSr, kCh);
  const auto a = sine_audio(220, 90);
  e.load(0, track(sine_audio(330, 90), 126));
  e.load(1, track(a, 120));
  e.load(2, track(a, 120));
  run(e, 0.1);
  CHECK(e.stems_attach_set(1, stems_of(*a)));
  for (int d = 1; d < 3; ++d) e.send(cmd(Op::KeyLock, d, 0, 1));
  for (int d = 0; d < 3; ++d) e.send(cmd(Op::PlayToggle, d));
  e.send(cmd(Op::SyncToggle, 1));
  e.send(cmd(Op::SyncToggle, 2));
  for (int k = 0; k < 60; ++k) {
    e.send(cmd(Op::Tempo, 0, static_cast<float>(k % 5 - 2) * 0.4f));
    run(e, 1.0);
    CHECK(e.deck(1).stems_state == 2);
    CHECK(std::fabs(e.deck(1).position - e.deck(2).position) < 1.0);
    CHECK(about(e.deck(1).bpm, e.deck(0).bpm));
  }
}

void long_set() {
  Engine e;
  e.configure_offline(kSr, kCh);
  std::mt19937 rng(7);
  const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  std::vector<std::weak_ptr<const TrackAudio>> loaded;
  const auto load = [&](int d) {
    auto a = sine_audio(200 + pick(600), 4 + pick(8));
    loaded.push_back(a);
    const TrackAudio& ref = *a;
    auto stems = pick(4) == 0 ? stems_of(ref) : nullptr;
    e.load(d, track(std::move(a), 90 + pick(50)));
    run(e, 0.01);
    if (stems) CHECK(e.stems_attach_set(d, std::move(stems)));
  };
  for (int slot = 0; slot < 4; ++slot) {
    auto s = std::make_unique<LoadedSample>();
    s->audio = sine_audio(500 + 100 * slot, 0.4);
    s->bpm = 120;
    s->loop = slot == 0;
    s->sync = slot < 2;
    e.sampler_load(slot, std::move(s));
  }
  for (int d = 0; d < 4; ++d) load(d);
  EngineEvent ev;
  for (int step = 0; step < 1200; ++step) {
    const int d = pick(4);
    switch (pick(16)) {
      case 0: load(d); break;
      case 1: e.send(cmd(Op::PlayToggle, d)); break;
      case 2: e.send(cmd(Op::SyncToggle, d)); break;
      case 3: e.send(cmd(Op::BeatLoop, d, static_cast<float>(1 << pick(4)) / 8.0f)); break;
      case 4: e.send(cmd(Op::LoopExit, d)); break;
      case 5:
        e.send(cmd(Op::JogTouch, d, 0, 1));
        e.send(cmd(Op::JogTurn, d, 0, 1, (pick(21) - 10) / 20.0));
        break;
      case 6: e.send(cmd(Op::JogTouch, d, 0, 0)); break;
      case 7: e.send(cmd(Op::Reverse, d, 0, -1)); break;
      case 8: e.send(cmd(Op::KeyLock, d, 0, -1)); break;
      case 9: e.send(cmd(Op::Tempo, d, static_cast<float>(pick(201) - 100) / 100.0f)); break;
      case 10:
        e.send(cmd(Op::FxSelect, d, 0, pick(3), 1 + pick(6)));
        e.send(cmd(Op::FxEnable, d, static_cast<float>(pick(2)), pick(3)));
        break;
      case 11: e.send(cmd(Op::SamplerTrigger, pick(4))); break;
      case 12: e.send(cmd(Op::HotCueDown, d, 0, pick(4))); break;
      case 13: e.send(cmd(Op::BeatJump, d, static_cast<float>(pick(9) - 4))); break;
      case 14: e.send(cmd(Op::Eject, d)); break;
      default: e.send(cmd(Op::Slip, d, 0, -1)); break;
    }
    run(e, 0.2);
    while (e.poll(ev)) {}
  }
  for (int d = 0; d < 4; ++d) {
    load(d);
    e.send(cmd(Op::JogTouch, d, 0, 0));
    e.send(cmd(Op::Reverse, d, 0, 0));
    e.send(cmd(Op::PlayToggle, d));
  }
  run(e, 1.0);
  for (int d = 0; d < 4; ++d) CHECK(e.deck(d).playing && e.deck(d).position > 20000.0);
  const auto alive = std::count_if(loaded.begin(), loaded.end(), [](const auto& w) { return !w.expired(); });
  CHECK(alive == 4);  // only what is on the decks: every replaced track was freed
}

}  // namespace

int main() {
  sync_load_does_not_jump();
  synced_chain_follows_what_is_heard();
  reverse_scratch_in_a_loop_settles();
  bad_samples_do_not_poison();
  synced_stem_deck_stays_in_step();
  long_set();
  std::puts("engine soak ok");
  return 0;
}
