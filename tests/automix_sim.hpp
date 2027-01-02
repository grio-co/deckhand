#pragma once
// The automix simulator shared by test_automix and test_autodj: the real Engine rendered offline (no device, no
// real-time waiting), ticked between render blocks of 256 frames, with synthetic click tracks of a known tempo and grid.
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "deckhand/app/automix.hpp"
#include "deckhand/audio/engine.hpp"

namespace deckhand::testsim {

constexpr double kSr = 44100;
constexpr std::uint32_t kBlock = 256;

struct Tk {
  std::int64_t id = 0;
  double bpm = 120, first_ms = 100, dur_s = 60;
  bool grid = true;
  bool fail = false;
  AutomixPoints points;
};

struct Sim final : AutomixHost {
  Engine eng;
  std::map<std::int64_t, Tk> tracks;
  Library* links = nullptr;  // set: the host applies linked mix points from this library (the adapter's code)
  PlayQueue queue;
  std::unique_ptr<AutomixService> svc;
  std::vector<AutomixEvent> events;
  std::vector<EngineEvent> fired;
  std::vector<std::int64_t> loads;
  std::vector<std::int64_t> source;  // endless source
  std::map<int, std::int64_t> failed;
  std::function<void()> after_tick;  // runs after automix was ticked (AutoDJ's director in test_autodj)

  struct Sample {
    std::uint64_t clock;
    DeckView d[2];
    MixerView mx;
  };
  std::vector<Sample> samples;

  explicit Sim(Library* lib = nullptr) : links(lib), queue(lib) {
    eng.configure_offline(44100, 2);
    svc = std::make_unique<AutomixService>(*this, queue, nullptr);
    svc->set_listener([this](const AutomixEvent& e) { events.push_back(e); });
  }

  Tk& add(std::int64_t id, double bpm, double first_ms = 100, double dur_s = 60) {
    Tk& t = tracks[id];
    t.id = id;
    t.bpm = bpm;
    t.first_ms = first_ms;
    t.dur_s = dur_s;
    return t;
  }

  IEngine& engine() override { return eng; }
  TrackFacts facts(std::int64_t id) override {
    TrackFacts f;
    const auto it = tracks.find(id);
    if (it == tracks.end()) return f;
    const Tk& t = it->second;
    f.ok = true;
    f.id = id;
    f.bpm = t.grid ? t.bpm : 0;
    if (t.grid) f.grid.push_back({t.first_ms, t.bpm, 1});
    f.duration_ms = t.dur_s * 1000;
    f.cues.load_cue_ms = t.grid ? t.first_ms : 0;
    f.cues.last_sound_ms = f.duration_ms;
    f.points = t.points;
    if (links) apply_mix_links(*links, eng, f);
    return f;
  }
  bool request_load(int deck, std::int64_t id) override {
    loads.push_back(id);
    const Tk& t = tracks.at(id);
    if (t.fail) {
      failed[deck] = id;
      return true;
    }
    auto audio = std::make_shared<TrackAudio>();
    audio->sample_rate = 44100;
    audio->frames = static_cast<std::uint64_t>(t.dur_s * kSr);
    audio->pcm.assign(audio->frames * 2, 0.0f);
    const double bf = 60.0 / t.bpm * kSr;
    const double fb = t.first_ms / 1000 * kSr;
    for (double b = fb; b < static_cast<double>(audio->frames) - 500 && t.grid; b += bf) {
      const std::size_t s = static_cast<std::size_t>(b);
      for (int k = 0; k < 400; ++k) {
        const float v = static_cast<float>(0.7 * std::sin(6.2831853 * 1000.0 * k / kSr) * std::exp(-k / 60.0));
        audio->pcm[(s + static_cast<std::size_t>(k)) * 2] = v;
        audio->pcm[(s + static_cast<std::size_t>(k)) * 2 + 1] = v;
      }
    }
    if (!t.grid)  // a steady tone, no beats
      for (std::size_t i = 0; i < audio->frames; ++i) audio->pcm[i * 2] = audio->pcm[i * 2 + 1] = 0.2f * static_cast<float>(std::sin(i * 0.05));
    build_waveform(*audio);
    auto lt = std::make_unique<LoadedTrack>();
    lt->audio = audio;
    lt->track_id = id;
    lt->bpm = t.grid ? t.bpm : 0;
    if (t.grid) lt->grid.push_back({fb, t.bpm, 1});
    lt->cue_point = t.grid ? fb : 0;
    eng.load(deck, std::move(lt));
    failed.erase(deck);
    return true;
  }
  LoadState load_state(int deck, std::int64_t id) override {
    if (failed.count(deck) && failed[deck] == id) return LoadState::Failed;
    const DeckView v = eng.deck(deck);
    return v.loaded && v.track_id == id ? LoadState::Ready : LoadState::Pending;
  }
  std::vector<std::int64_t> source_tracks(const std::string&) override { return source; }
  std::int64_t now_ms() override { return static_cast<std::int64_t>(eng.clock_seconds() * 1000); }

  // One render block, then a tick; records the state.
  void step() {
    std::vector<float> buf(kBlock * 2);
    eng.render(buf.data(), kBlock);
    EngineEvent e;
    while (eng.poll(e)) {
      if (e.type == EventType::ScheduledFired) fired.push_back(e);
      svc->on_engine_event(e);
    }
    svc->tick();
    if (after_tick) after_tick();
    eng.collect_garbage();
    Sample s;
    s.clock = eng.clock_frames();
    s.d[0] = eng.deck(0);
    s.d[1] = eng.deck(1);
    s.mx = eng.mixer();
    samples.push_back(s);
  }
  // Renders `seconds`; `each` runs after every block.
  void run(double seconds, const std::function<void(Sim&)>& each = nullptr) {
    const std::uint64_t end = eng.clock_frames() + static_cast<std::uint64_t>(seconds * kSr);
    while (eng.clock_frames() < end) {
      step();
      if (each) each(*this);
    }
  }
  // Renders until `done` is true (checked after every block) or `max_seconds` have passed.
  bool run_until(double max_seconds, const std::function<bool(Sim&)>& done) {
    const std::uint64_t end = eng.clock_frames() + static_cast<std::uint64_t>(max_seconds * kSr);
    while (eng.clock_frames() < end) {
      step();
      if (done(*this)) return true;
    }
    return false;
  }
  int count_events(const char* type) const {
    int n = 0;
    for (const AutomixEvent& e : events) n += e.type == type;
    return n;
  }
  const AutomixEvent* find_event(const char* type, int nth = 0) const {
    for (const AutomixEvent& e : events)
      if (e.type == type && nth-- == 0) return &e;
    return nullptr;
  }
};

}  // namespace deckhand::testsim
