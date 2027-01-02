// Background analysis of tracks that enter the library: what is stored without any deck load, cue suggestions in free
// slots only, a locked grid and existing cues left alone, a deck load during the queue, unreadable files, the start-up
// catch-up, quitting while a track is in flight, the setting, and the reveal / burst logic of the browser.
// No sound, no device: the audio is synthesised into WAV files here.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <mutex>
#include <string>
#include <vector>

#include "add_reveal.hpp"
#include "check.hpp"
#include "deckhand/app/auto_analyse.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/services/track_analysis.hpp"

using namespace deckhand;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kRate = 44100;

void le(std::ofstream& o, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i) o.put(static_cast<char>((v >> (8 * i)) & 255));
}

// 128 BPM, 8-bar sections: hats, kick + hats, a loud drop with a bass note, a breakdown, the drop again. Mono, 16-bit.
void write_track(const fs::path& p, int bars) {
  const double beat = 60.0 / 128.0;
  const double seconds = bars * 4 * beat + 0.5;
  std::vector<float> s(static_cast<std::size_t>(seconds * kRate), 0.0f);
  std::uint32_t seed = 12345;
  const auto noise = [&] {
    seed = seed * 1664525u + 1013904223u;
    return static_cast<float>(static_cast<std::int32_t>(seed)) / 2147483648.0f;
  };
  const auto add = [&](double t, std::size_t i, float v) {
    const std::size_t at = static_cast<std::size_t>(t * kRate) + i;
    if (at < s.size()) s[at] += v;
  };
  const auto section_of = [&](int bar) { return (bar / 8) % 5; };  // 0 hats, 1 kick, 2 drop, 3 break, 4 drop
  for (int b = 0; b < bars * 4; ++b) {
    const double t = 0.25 + b * beat;
    const int sec = section_of(b / 4);
    const float amp = sec == 2 || sec == 4 ? 1.0f : (sec == 1 ? 0.7f : 0.0f);
    if (amp > 0) {
      double ph = 0;
      for (std::size_t i = 0; i < kRate / 4; ++i) {
        const double x = static_cast<double>(i) / kRate;
        ph += 2 * kPi * (45.0 + 105.0 * std::exp(-x / 0.03)) / kRate;
        add(t, i, amp * 0.8f * static_cast<float>(std::sin(ph) * std::exp(-x / 0.09)));
      }
    }
    if (sec == 2 || sec == 4) {
      for (std::size_t i = 0; i < static_cast<std::size_t>(beat * 0.9 * kRate); ++i)
        add(t, i, 0.25f * static_cast<float>(std::sin(2 * kPi * 55.0 * i / kRate)));
    }
    if (sec != 3) {
      float prev = 0;
      for (std::size_t i = 0; i < kRate / 33; ++i) {
        const float n = noise();
        add(t + beat / 2, i, (sec == 0 ? 0.5f : 0.3f) * (n - prev) * static_cast<float>(std::exp(-static_cast<double>(i) / (0.008 * kRate))));
        prev = n;
      }
    }
  }
  const std::uint32_t data = static_cast<std::uint32_t>(s.size() * 2);
  std::ofstream o(p, std::ios::binary);
  o << "RIFF";
  le(o, 36 + data, 4);
  o << "WAVEfmt ";
  le(o, 16, 4), le(o, 1, 2), le(o, 1, 2), le(o, kRate, 4), le(o, kRate * 2, 4), le(o, 2, 2), le(o, 16, 2);
  o << "data";
  le(o, data, 4);
  for (const float f : s) le(o, static_cast<std::uint32_t>(static_cast<std::int16_t>(std::clamp(f, -1.0f, 1.0f) * 30000.0f)) & 0xFFFF, 2);
}

struct World {
  fs::path root;
  std::unique_ptr<Library> lib;
  explicit World(const char* name) {
    root = fs::temp_directory_path() / (std::string("dh_auto_analyse_") + name);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "music");
    lib = std::make_unique<Library>((root / "library.db").string());
  }
  ~World() {
    lib.reset();
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  std::string db() const { return (root / "library.db").string(); }
  std::int64_t add(const std::string& title, int bars, bool write = true) {
    NewTrack t;
    t.path = (root / "music" / (title + ".wav")).string();
    if (write) write_track(t.path, bars);
    t.title = title;
    t.duration_ms = static_cast<std::int64_t>(bars * 4 * 60000.0 / 128.0);
    return lib->upsert_track(t);
  }
};

struct Recorder {
  std::mutex m;
  std::vector<std::int64_t> order;
  std::vector<int> cues;
  std::vector<bool> ok;
  int progress_starts = 0, run_ends = 0, ended_analysed = 0;
  std::string last_title;
  int last_done = -1, last_total = -1;
  AutoAnalyser::Hooks hooks() {
    AutoAnalyser::Hooks h;
    h.done = [this](std::int64_t id, bool good, int c) {
      std::lock_guard<std::mutex> lock(m);
      order.push_back(id);
      ok.push_back(good);
      cues.push_back(c);
    };
    h.progress = [this](const AnalysisProgress& p) {
      std::lock_guard<std::mutex> lock(m);
      if (p.active) {
        ++progress_starts;
        last_title = p.current_title;
        last_done = p.done;
        last_total = p.total;
      } else {
        ++run_ends;
        ended_analysed = p.analysed;
      }
    };
    return h;
  }
};

int hot_cues(Library& lib, std::int64_t id) {
  int n = 0;
  for (const Cue& c : lib.cues(id))
    if (c.slot >= 0) ++n;
  return n;
}

// What the library stores for the analyser's sections: one grid only when they agree on tempo and on where the beats are.
void test_grid_for_library() {
  const double beat = 60000.0 / 140.0;
  auto sec = [](double first_ms, double bpm, int bar) {
    TempoSection s;
    s.first_beat_ms = first_ms;
    s.bpm = bpm;
    s.bar_beat = bar;
    return s;
  };
  {  // a breakdown: the beat comes back on the same grid, 10 ms late -> one grid from the start of the track
    const auto g = grid_for_library({sec(250, 140.0, 1), sec(250 + 400 * beat + 10, 140.01, 1)}, 140.0, 300000);
    CHECK(g.size() == 1);
    CHECK(g.front().first_beat_ms < beat && std::fabs(g.front().bpm - 140.0) < 1e-9);  // the longer (first) one
  }
  {  // half a beat dropped part way through: both sections stay, each on its own beats
    const auto g = grid_for_library({sec(250, 140.0, 1), sec(250 + 280.5 * beat, 140.0, 3)}, 140.0, 300000);
    CHECK(g.size() == 2);
    CHECK(std::fabs(g[0].first_beat_ms - 250) < 1e-9 && std::fabs(g[1].first_beat_ms - (250 + 280.5 * beat)) < 1e-9);
    CHECK(g[1].bar_beat == 3);
  }
  {  // just inside and just outside the tolerance
    CHECK(grid_for_library({sec(250, 140.0, 1), sec(250 + 100 * beat + kSameGridMs - 1, 140.0, 1)}, 140.0, 300000).size() == 1);
    CHECK(grid_for_library({sec(250, 140.0, 1), sec(250 + 100 * beat - kSameGridMs - 1, 140.0, 1)}, 140.0, 300000).size() == 2);
  }
  {  // different tempos are never merged; one section and none pass through
    CHECK(grid_for_library({sec(250, 126.0, 1), sec(60250, 140.0, 1)}, 140.0, 300000).size() == 2);
    const auto one = grid_for_library({sec(1000, 140.0, 2)}, 140.0, 300000);
    CHECK(one.size() == 1 && one.front().first_beat_ms < beat && one.front().first_beat_ms >= 0);
    CHECK(grid_for_library({}, 140.0, 300000).empty());
  }
}

void test_tempo_choice() {
  std::printf("  the tempo setting, and a track's own choice over it\n");
  World w("tempo");
  const std::int64_t id = w.add("one", 8);
  Library lib(w.db());
  CHECK(analysis_options(lib, id).tempo_mode == TempoMode::Automatic);
  CHECK(std::fabs(analysis_options(lib, id).dynamic_share - 0.15) < 1e-9);
  lib.set_setting("grid.tempo_mode", "steady");
  lib.set_setting("grid.dynamic_percent", "90");
  CHECK(analysis_options(lib, id).tempo_mode == TempoMode::Steady);
  CHECK(std::fabs(analysis_options(lib, id).dynamic_share - 0.50) < 1e-9);  // held to the slider's range
  lib.set_setting(tempo_override_key(id), "dynamic");
  CHECK(analysis_options(lib, id).tempo_mode == TempoMode::Dynamic);
  lib.set_setting(tempo_override_key(id), "auto");  // Automatic for this track, whatever the setting says
  CHECK(analysis_options(lib, id).tempo_mode == TempoMode::Automatic);
}

void test_added_file_is_analysed() {
  std::printf("  an added file gets grid, tempo, key, gain, load cue, phrases and suggested cues\n");
  World w("added");
  const std::int64_t id = w.add("one", 48);
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue(id);
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  Library lib(w.db());
  const auto row = lib.track(id);
  CHECK(row);
  CHECK(!lib.beatgrid(id).empty());
  CHECK(lib.gain_db(id).has_value());
  CHECK(row->bpm > 100 && row->bpm < 160);
  const TrackCues tc = lib.track_cues(id);
  CHECK(tc.first_sound_ms.has_value());
  CHECK(tc.load_cue_ms.has_value());
  CHECK(tc.last_sound_ms.has_value());
  CHECK(lib.phrases(id).has_value());
  std::printf("    bpm %.2f key '%s' gain %+.1f hot cues %d\n", row->bpm, row->key.c_str(), *lib.gain_db(id), hot_cues(lib, id));
  CHECK(hot_cues(lib, id) > 0);
  {
    std::lock_guard<std::mutex> lock(rec.m);
    CHECK(rec.order.size() == 1 && rec.order[0] == id && rec.ok[0]);
    CHECK(rec.cues[0] == hot_cues(lib, id));
    CHECK(rec.progress_starts == 1 && rec.run_ends == 1 && rec.ended_analysed == 1);
    CHECK(rec.last_title == "one" && rec.last_done == 0 && rec.last_total == 1);  // "Analysing 1 of 1: one"
  }
  an.stop();
}

void test_nothing_replaced() {
  std::printf("  a locked grid, existing cues and existing analysis are left alone\n");
  World w("keep");
  const std::int64_t locked = w.add("locked", 48);
  const std::int64_t done_already = w.add("done", 48);
  Library& lib = *w.lib;
  const std::vector<BeatSection> mine = {{777.0, 101.5, 1}};
  lib.replace_beatgrid(locked, mine);
  lib.set_bpm(locked, 101.5);
  lib.set_grid_locked(locked, true);
  lib.set_hot_cue(locked, 0, 1234.0);
  lib.set_hot_cue_style(locked, 0, "mine", 0xE62828);
  lib.replace_beatgrid(done_already, {{10.0, 90.0, 1}});
  lib.set_gain_db(done_already, -3.0);
  lib.set_key(done_already, "5B");
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue(locked);
  an.enqueue(done_already);
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  Library check(w.db());
  const std::vector<BeatSection> g = check.beatgrid(locked);
  CHECK(g.size() == 1 && std::fabs(g[0].first_beat_ms - 777.0) < 1e-6 && std::fabs(g[0].bpm - 101.5) < 1e-6);
  CHECK(check.grid_locked(locked));
  CHECK(std::fabs(check.track(locked)->bpm - 101.5) < 1e-6);
  CHECK(check.gain_db(locked).has_value());  // the missing parts were filled in
  bool mine_ok = false;
  for (const Cue& c : check.cues(locked))
    if (c.slot == 0 && std::fabs(c.start_ms - 1234.0) < 1e-6 && c.label == "mine") mine_ok = true;
  CHECK(mine_ok);
  int slot0 = 0;
  for (const Cue& c : check.cues(locked))
    if (c.slot == 0 && c.kind != CueKind::Memory) ++slot0;
  CHECK(slot0 == 1);
  // an analysed track is not decoded again: its grid, gain and key stay as they were
  const std::vector<BeatSection> g2 = check.beatgrid(done_already);
  CHECK(g2.size() == 1 && std::fabs(g2[0].bpm - 90.0) < 1e-6);
  CHECK(std::fabs(*check.gain_db(done_already) + 3.0) < 1e-9);
  CHECK(check.track(done_already)->key == "5B");
  CHECK(hot_cues(check, done_already) == 0);
  an.stop();
}

void test_deck_load_during_queue() {
  std::printf("  a track a deck analysed meanwhile is not analysed or stored twice\n");
  World w("deck");
  const std::int64_t a1 = w.add("a1", 24), a2 = w.add("a2", 24), a3 = w.add("a3", 48);
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue(a1);
  an.enqueue(a2);
  an.enqueue(a3);
  an.deck_took(a3);  // the deck-load path: analyse and store it itself
  {
    Library deck(w.db());
    std::string error;
    const auto audio = decode_file(w.root.string() + "/music/a3.wav", error);
    CHECK(audio);
    const TrackAnalysis a = analyse_track(*audio);
    CHECK(needs_analysis(deck, a3));
    const AnalysisState st = store_analysis(deck, a3, a, false);
    CHECK(st.stored && st.grid_written && !st.grid.empty());
    CHECK(!needs_analysis(deck, a3));
    // a second store from the queue's side writes nothing
    const AnalysisState again = store_analysis(deck, a3, a, true);
    CHECK(!again.stored && !again.grid_written);
  }
  CHECK(an.wait_idle(std::chrono::seconds(180)));
  CHECK(an.queue_decodes() == 2);  // a1 and a2 only
  Library lib(w.db());
  CHECK(!needs_analysis(lib, a1) && !needs_analysis(lib, a2) && !needs_analysis(lib, a3));
  CHECK(hot_cues(lib, a3) > 0);  // the deck path stores no cues: the queue adds them afterwards
  an.stop();
}

void test_bad_files_skipped() {
  std::printf("  a missing or undecodable file is skipped, logged and not retried\n");
  World w("bad");
  const std::int64_t good = w.add("good", 16);
  const std::int64_t missing = w.add("missing", 16, false);
  const std::int64_t junk = w.add("junk", 16, false);
  {
    std::ofstream j(w.root / "music" / "junk.wav", std::ios::binary);
    j << "this is not audio at all";
  }
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue(missing);
  an.enqueue(junk);
  an.enqueue(good);
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  Library lib(w.db());
  CHECK(!needs_analysis(lib, good));
  CHECK(needs_analysis(lib, missing) && needs_analysis(lib, junk));
  std::size_t finished;
  {
    std::lock_guard<std::mutex> lock(rec.m);
    finished = rec.order.size();
    CHECK(finished == 3);
    CHECK(rec.ended_analysed == 1);
  }
  an.enqueue_unanalysed();  // the catch-up scan finds the two again but must not queue them
  CHECK(an.wait_idle(std::chrono::seconds(30)));
  {
    std::lock_guard<std::mutex> lock(rec.m);
    CHECK(rec.order.size() == finished);
  }
  an.stop();
}

void test_startup_catch_up() {
  std::printf("  start-up queues what was never analysed, newest first\n");
  World w("catchup");
  const std::int64_t t1 = w.add("t1", 16), t2 = w.add("t2", 16), t3 = w.add("t3", 16), analysed = w.add("old", 16);
  w.lib->replace_beatgrid(analysed, {{10.0, 120.0, 1}});
  w.lib->set_gain_db(analysed, 0.0);
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue_unanalysed();
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  Library lib(w.db());
  CHECK(!needs_analysis(lib, t1) && !needs_analysis(lib, t2) && !needs_analysis(lib, t3));
  std::lock_guard<std::mutex> lock(rec.m);
  CHECK(rec.order.size() == 3);
  CHECK(rec.order[0] == t3 && rec.order[1] == t2 && rec.order[2] == t1);
  CHECK(rec.last_total == 3);
  an.stop();
}

void test_quit_while_analysing() {
  std::printf("  quitting while a track is in flight returns after that track, without working through the queue\n");
  World w("quit");
  std::vector<std::int64_t> ids;
  for (int i = 0; i < 6; ++i) ids.push_back(w.add("q" + std::to_string(i), 32));
  HabitCache habit;
  Recorder rec;
  auto an = std::make_unique<AutoAnalyser>(w.db(), &habit, rec.hooks());
  for (const std::int64_t id : ids) an->enqueue(id);
  const auto deadline = Clock::now() + std::chrono::seconds(60);
  while (an->progress().current_id == 0 && Clock::now() < deadline) std::this_thread::yield();
  CHECK(an->progress().current_id != 0);
  const auto t0 = Clock::now();
  an.reset();
  const double s = std::chrono::duration<double>(Clock::now() - t0).count();
  std::printf("    stopped in %.2f s\n", s);
  CHECK(s < 60.0);
  std::lock_guard<std::mutex> lock(rec.m);
  CHECK(rec.order.size() < ids.size());
}

void test_setting_off() {
  std::printf("  library.analyse_on_add = 0: nothing is analysed\n");
  World w("off");
  const std::int64_t id = w.add("x", 16);
  w.lib->set_setting("library.analyse_on_add", "0");
  HabitCache habit;
  Recorder rec;
  AutoAnalyser an(w.db(), &habit, rec.hooks());
  an.enqueue(id);
  an.enqueue_unanalysed();
  CHECK(an.wait_idle(std::chrono::seconds(30)));
  Library lib(w.db());
  CHECK(needs_analysis(lib, id));
  std::lock_guard<std::mutex> lock(rec.m);
  CHECK(rec.order.empty() && rec.progress_starts == 0);
  an.stop();
}

struct FakeRows {
  std::vector<std::int64_t> v;
  std::size_t size() const { return v.size(); }
  std::int64_t id(std::size_t i) const { return v[i]; }
};

void test_reveal_and_burst() {
  std::printf("  the table reveals the last added track only where it can be; one drop counts as one burst\n");
  const FakeRows rows{{40, 12, 99, 7, 63}};  // the user's sort order: left as it is
  CHECK(reveal_row(true, "", rows, 99).value_or(-1) == 2);
  CHECK(reveal_row(true, "", rows, 63).value_or(-1) == 4);
  CHECK(!reveal_row(false, "", rows, 99));      // a playlist, history or folder view
  CHECK(!reveal_row(true, "techno", rows, 99));  // a search is active
  CHECK(!reveal_row(true, "", rows, 5));         // not in the table
  CHECK(!reveal_row(true, "", rows, 0));
  CHECK(!reveal_row(true, "", FakeRows{}, 1));

  AddBurst b(2.0);
  CHECK(b.note(100.0, true) == 1);
  CHECK(b.note(100.1, true) == 2);
  CHECK(b.note(100.2, false) == 2);  // already in the library: not counted
  for (int i = 0; i < 29; ++i) b.note(100.3 + i * 0.01, true);
  CHECK(b.note(101.0, true) == 32);
  CHECK(b.note(110.0, true) == 1);  // a later drop starts a new count
}

// A track that looks analysed by an older version: a grid and a BPM that are wrong, loudness, a key and a hot cue.
std::int64_t add_old(World& w, const std::string& title) {
  const std::int64_t id = w.add(title, 24);
  w.lib->replace_beatgrid(id, {{10.0, 99.0, 1}});
  w.lib->set_bpm(id, 99.0);
  w.lib->set_gain_db(id, -1.25);
  w.lib->set_key(id, "7A");
  w.lib->set_hot_cue(id, 2, 1234.0);
  w.lib->set_hot_cue_style(id, 2, "mine", -1);
  return id;
}

bool old_grid(Library& lib, std::int64_t id) {
  const auto g = lib.beatgrid(id);
  return g.size() == 1 && g[0].bpm == 99.0;
}

void test_reanalyse() {
  std::printf("  analyse again: the grid is replaced; locked and playing tracks, cues, key and loudness are left alone\n");
  World w("again");
  const std::int64_t plain = add_old(w, "plain"), locked = add_old(w, "locked"), playing = add_old(w, "playing");
  const std::int64_t gone = w.add("gone", 16, false);
  w.lib->set_grid_locked(locked, true);
  w.lib->set_setting("library.analyse_on_add", "0");  // does not apply to what the user asks for
  HabitCache habit;
  Recorder rec;
  std::vector<std::int64_t> refreshed;
  AnalysisProgress end;
  AutoAnalyser::Hooks h = rec.hooks();
  h.on_playing_deck = [playing](std::int64_t id) { return id == playing; };
  h.reanalysed = [&refreshed](std::int64_t id) { refreshed.push_back(id); };
  h.progress = [&end](const AnalysisProgress& p) {
    if (!p.active) end = p;
  };
  AutoAnalyser an(w.db(), &habit, std::move(h));
  an.reanalyse({plain, locked, playing, gone, plain});
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  an.stop();
  CHECK(end.again_total == 4 && end.again_done == 4);
  CHECK(end.again_updated == 1 && end.again_locked == 1 && end.again_playing == 1 && end.again_failed == 1);
  CHECK(refreshed == std::vector<std::int64_t>{plain});
  Library lib(w.db());
  CHECK(!old_grid(lib, plain));
  CHECK(std::fabs(lib.track(plain)->bpm - 128.0) < 0.5);
  CHECK(old_grid(lib, locked) && old_grid(lib, playing));
  CHECK(lib.track(plain)->key == "7A");
  CHECK(lib.gain_db(plain).value_or(0) == -1.25);
  CHECK(lib.cues(plain).size() == 1 && lib.cues(plain)[0].label == "mine" && lib.cues(plain)[0].start_ms == 1234.0);
}

void test_cancel_reanalyse() {
  std::printf("  stopping an analyse-again run: nothing more is stored, and the queue ends idle\n");
  World w("again_stop");
  std::vector<std::int64_t> ids;
  for (int i = 0; i < 3; ++i) ids.push_back(add_old(w, "c" + std::to_string(i)));
  HabitCache habit;
  Recorder rec;
  std::atomic<bool> in_hook{false}, release{false};
  AutoAnalyser::Hooks h = rec.hooks();
  AnalysisProgress end;
  h.progress = [&](const AnalysisProgress& p) {
    if (!p.active) end = p;
  };
  h.on_playing_deck = [&](std::int64_t) {  // holds the worker on the first track until the run is stopped
    in_hook = true;
    while (!release) std::this_thread::yield();
    return false;
  };
  AutoAnalyser an(w.db(), &habit, std::move(h));
  an.reanalyse(ids);
  const auto deadline = Clock::now() + std::chrono::seconds(60);
  while (!in_hook && Clock::now() < deadline) std::this_thread::yield();
  CHECK(in_hook.load());
  CHECK(an.cancel_reanalyse() == 2);  // the two waiting ones
  release = true;
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  CHECK(!an.progress().active);
  Library lib(w.db());
  for (const std::int64_t id : ids) CHECK(old_grid(lib, id));
  CHECK(end.again_left == 3 && end.again_updated == 0);  // the waiting ones and the one in flight
  CHECK(an.cancel_reanalyse() == 0);  // with nothing running
  CHECK(an.idle());
  an.stop();
}

// Every track that was asked for is in exactly one of the counts of the run's last report.
int accounted(const AnalysisProgress& p) { return p.again_updated + p.again_locked + p.again_playing + p.again_failed + p.again_left; }

void test_quit_during_reanalyse() {
  std::printf("  quitting during an analyse-again run: the last report counts the tracks that were not analysed\n");
  World w("again_quit");
  std::vector<std::int64_t> ids;
  for (int i = 0; i < 4; ++i) ids.push_back(add_old(w, "q" + std::to_string(i)));
  HabitCache habit;
  Recorder rec;
  std::atomic<bool> in_hook{false}, release{false};
  AnalysisProgress end;
  AutoAnalyser::Hooks h = rec.hooks();
  h.progress = [&](const AnalysisProgress& p) {
    if (!p.active) end = p;
  };
  h.on_playing_deck = [&](std::int64_t) {  // holds the worker on the first track until the queue has been told to quit
    in_hook = true;
    while (!release) std::this_thread::yield();
    return false;
  };
  AutoAnalyser an(w.db(), &habit, std::move(h));
  an.reanalyse(ids);
  const auto deadline = Clock::now() + std::chrono::seconds(60);
  while (!in_hook && Clock::now() < deadline) std::this_thread::yield();
  CHECK(in_hook.load());
  std::thread quit([&] { an.stop(); });
  while (an.progress().queued != 0 && Clock::now() < deadline) std::this_thread::yield();
  release = true;
  quit.join();
  CHECK(end.again_total == 4);
  CHECK(accounted(end) == 4);
  CHECK(end.again_left == 4);
}

void test_reanalyse_gone_and_in_flight() {
  std::printf("  analyse again: a track gone from the library is counted, one being analysed for the first time is done again\n");
  World w("again_gone");
  const std::int64_t first = w.add("first", 24);  // no grid: the queue analyses it for the first time
  HabitCache habit;
  Recorder rec;
  std::atomic<bool> in_hook{false}, release{false};
  AnalysisProgress end;
  AutoAnalyser::Hooks h = rec.hooks();
  h.progress = [&](const AnalysisProgress& p) {
    if (!p.active) end = p;
    else if (!in_hook.exchange(true))
      while (!release) std::this_thread::yield();
  };
  AutoAnalyser an(w.db(), &habit, std::move(h));
  an.enqueue(first);
  const auto deadline = Clock::now() + std::chrono::seconds(60);
  while (!in_hook && Clock::now() < deadline) std::this_thread::yield();
  CHECK(in_hook.load());
  an.reanalyse({first, 999999});  // no track has the second id
  release = true;
  CHECK(an.wait_idle(std::chrono::seconds(120)));
  an.stop();
  CHECK(end.again_total == 2);
  CHECK(accounted(end) == 2);
  CHECK(end.again_updated == 1 && end.again_left == 1);
}

}  // namespace

void test_several_workers() {
  std::printf("  several workers: every track once, one run, and only one worker takes work while a deck plays\n");
  CHECK(AutoAnalyser::default_workers() >= 1 && AutoAnalyser::default_workers() <= 3);
  World w("workers");
  std::vector<std::int64_t> ids;
  for (int i = 0; i < 5; ++i) ids.push_back(w.add("t" + std::to_string(i), 24));
  for (const bool playing : {false, true}) {
    for (const std::int64_t id : ids) {
      Library lib(w.db());
      lib.replace_beatgrid(id, {});
    }
    HabitCache habit;
    Recorder rec;
    AutoAnalyser::Hooks h = rec.hooks();
    h.playing = [playing] { return playing; };
    AutoAnalyser an(w.db(), &habit, std::move(h), 3);
    for (const std::int64_t id : ids) an.enqueue(id);
    CHECK(an.wait_idle(std::chrono::seconds(300)));
    std::lock_guard<std::mutex> lock(rec.m);
    std::vector<std::int64_t> got = rec.order;
    std::sort(got.begin(), got.end());
    CHECK(got == ids);
    if (playing) CHECK(rec.order == ids);  // one at a time: the order given
    CHECK(rec.run_ends >= 1);
    Library lib(w.db());
    for (const std::int64_t id : ids) CHECK(!lib.beatgrid(id).empty());
    an.stop();
  }
}

int main() {
  test_several_workers();
  test_reveal_and_burst();
  test_reanalyse();
  test_cancel_reanalyse();
  test_quit_during_reanalyse();
  test_reanalyse_gone_and_in_flight();
  test_added_file_is_analysed();
  test_nothing_replaced();
  test_deck_load_during_queue();
  test_bad_files_skipped();
  test_startup_catch_up();
  test_setting_off();
  test_tempo_choice();
  test_grid_for_library();
  test_quit_while_analysing();
  std::printf("auto analyse: ok\n");
  return 0;
}
