// Tempo level (metrical level) tests on synthetic drum patterns: kick, snare and hat patterns made of a click, band-limited
// noise bursts and a swept sine, in straight, swung and triplet feel, with and without a breakdown, from 70 to 200 BPM.
// The beat tracker must read the beat at the right level (within 0.1 BPM) from the onset pattern; a 2:3, 3:2, 3:4 or 4:3
// relative (120 for a 180 BPM pattern) is a failure. Octave readings are accepted only where the pattern is ambiguous (stated
// at each use). Fluid grids (drift, a tempo jump) must still be followed.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/analysis/analysis.hpp"

using namespace deckhand;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kRate = 44100;

struct Pcm {
  std::vector<float> d;  // interleaved stereo
  std::uint64_t frames = 0;
  explicit Pcm(double seconds) : d(static_cast<std::size_t>(seconds * kRate) * 2, 0.f), frames(d.size() / 2) {}
  void add(double t, std::size_t i, float v) {
    const std::size_t idx = static_cast<std::size_t>(std::max(0.0, t) * kRate) + i;
    if (idx < frames) {
      d[2 * idx] += v;
      d[2 * idx + 1] += v;
    }
  }
};

std::uint32_t g_seed = 987654321u;
float noise() {
  g_seed = g_seed * 1664525u + 1013904223u;
  return float(int32_t(g_seed)) / 2147483648.f;
}

// Drum voices. The click is a short 1.5 kHz ping; the snare and hat are noise bursts through a band-pass (two one-pole filters).
void add_click(Pcm& p, double t, float amp) {
  const std::size_t n = kRate / 50;
  for (std::size_t i = 0; i < n; ++i)
    p.add(t, i, amp * float(std::sin(2 * kPi * 1500.0 * double(i) / kRate) * std::exp(-double(i) / (0.003 * kRate))));
}
void add_kick(Pcm& p, double t, float amp) {
  const std::size_t n = kRate / 4;
  double ph = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const double x = double(i) / kRate;
    ph += 2 * kPi * (45.0 + 105.0 * std::exp(-x / 0.03)) / kRate;
    float v = float(std::sin(ph) * std::exp(-x / 0.09));
    if (i < 100) v += 0.5f * noise() * float(1.0 - double(i) / 100.0);
    p.add(t, i, amp * 0.8f * v);
  }
}
void add_band_noise(Pcm& p, double t, double dur, double decay, double lo_hz, double hi_hz, float amp) {
  const std::size_t n = static_cast<std::size_t>(dur * kRate);
  const double a_lo = std::exp(-2 * kPi * lo_hz / kRate), a_hi = std::exp(-2 * kPi * hi_hz / kRate);
  double lp = 0, hp_state = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const double x = noise();
    lp = (1 - a_hi) * x + a_hi * lp;          // low-pass at hi_hz
    hp_state = (1 - a_lo) * lp + a_lo * hp_state;  // slow low-pass at lo_hz, subtracted: high-pass
    const double v = lp - hp_state;
    p.add(t, i, amp * float(v * std::exp(-double(i) / (decay * kRate))));
  }
}
void add_snare(Pcm& p, double t, float amp) {
  add_band_noise(p, t, 0.12, 0.04, 800.0, 6000.0, amp * 2.2f);
  const std::size_t n = kRate / 12;
  for (std::size_t i = 0; i < n; ++i)
    p.add(t, i, amp * 0.5f * float(std::sin(2 * kPi * 190.0 * double(i) / kRate) * std::exp(-double(i) / (0.03 * kRate))));
}
void add_hat(Pcm& p, double t, float amp) { add_band_noise(p, t, 0.04, 0.008, 5000.0, 12000.0, amp * 2.0f); }
void add_pad(Pcm& p, double t, double dur, float amp) {
  const std::size_t n = static_cast<std::size_t>(dur * kRate);
  for (std::size_t i = 0; i < n; ++i) {
    const double x = double(i) / kRate;
    p.add(t, i, amp * float(std::sin(2 * kPi * 220.0 * x) + 0.7 * std::sin(2 * kPi * 277.2 * x) + 0.5 * std::sin(2 * kPi * 329.6 * x)));
  }
}

enum class Feel { Straight, Break, Swing, Triplet, LoudHat };
const char* feel_name(Feel f) {
  switch (f) {
    case Feel::Straight: return "four-on-floor";
    case Feel::Break: return "breakbeat";
    case Feel::Swing: return "swung";
    case Feel::Triplet: return "triplet";
    case Feel::LoudHat: return "loud hats";
  }
  return "";
}

// One beat of drums. `u` = position of the beat in its bar (0..3). Positions inside the beat are fractions of its length.
void play_beat(Pcm& p, Feel feel, int u, double t, double T) {
  const bool back = (u == 1 || u == 3);
  switch (feel) {
    case Feel::Straight:  // kick on every beat, snare on 2 and 4, hat on the off-beats, a rim click on the last sixteenth of the bar
      add_kick(p, t, 0.9f);
      if (back) add_snare(p, t, 0.5f);
      add_hat(p, t + 0.5 * T, 0.5f);
      if (u == 3) add_click(p, t + 0.75 * T, 0.2f);
      break;
    case Feel::Break:  // kick on 1, the "and" of 2 and 3; snare on 2 and 4; hat on every eighth
      if (u == 0 || u == 2) add_kick(p, t, 0.9f);
      if (u == 1) add_kick(p, t + 0.5 * T, 0.8f);
      if (back) add_snare(p, t, 0.6f);
      add_hat(p, t, 0.35f);
      add_hat(p, t + 0.5 * T, 0.5f);
      break;
    case Feel::Swing:  // swung eighths: the off-beat hat sits two thirds into the beat
      add_kick(p, t, 0.9f);
      if (back) add_snare(p, t, 0.5f);
      add_hat(p, t, 0.3f);
      add_hat(p, t + T * 2.0 / 3.0, 0.5f);
      break;
    case Feel::Triplet:  // shuffle: hats on the second and third triplet, snare on 2 and 4
      add_kick(p, t, 0.9f);
      if (back) add_snare(p, t, 0.5f);
      add_hat(p, t + T / 3.0, 0.4f);
      add_hat(p, t + 2.0 * T / 3.0, 0.5f);
      break;
    case Feel::LoudHat:  // house with off-beat hats that are louder onsets than a soft kick
      add_kick(p, t, 0.45f);
      if (back) add_snare(p, t, 0.6f);
      add_hat(p, t + 0.5 * T, 0.95f);
      break;
  }
}

struct Render {
  Pcm pcm;
  std::vector<double> beat_s;  // true time of every beat
  explicit Render(double seconds) : pcm(seconds) {}
};

// Beats at `bpm_at(beat_index)` from `offset` for about `seconds`; `breakdown` silences the drums for 4 bars in the middle
// (a pad plays instead).
Render render(Feel feel, const std::function<double(int)>& bpm_at, double offset, double seconds, bool breakdown) {
  Render R(seconds + 1.0);
  std::vector<double> beats;
  double t = offset;
  for (int k = 0; t < seconds; ++k) {
    beats.push_back(t);
    t += 60.0 / bpm_at(k);
  }
  beats.push_back(t);
  const int nb = static_cast<int>(beats.size()) - 1;
  const int bd_a = (nb / 8) * 4 + 4, bd_b = bd_a + 16;  // beats of the breakdown: bars in the middle, aligned to bars
  for (int k = 0; k < nb; ++k) {
    const double T = beats[static_cast<std::size_t>(k + 1)] - beats[static_cast<std::size_t>(k)];
    if (breakdown && k >= bd_a && k < bd_b) {
      if (k == bd_a) add_pad(R.pcm, beats[static_cast<std::size_t>(k)], beats[static_cast<std::size_t>(bd_b)] - beats[static_cast<std::size_t>(k)], 0.08f);
      continue;
    }
    play_beat(R.pcm, feel, k % 4, beats[static_cast<std::size_t>(k)], T);
  }
  R.beat_s = beats;
  return R;
}

double phase_err_ms(double first_ms, double period_ms, double offset_ms) {
  double d = std::fmod(first_ms - offset_ms, period_ms);
  if (d > period_ms / 2) d -= period_ms;
  if (d < -period_ms / 2) d += period_ms;
  return std::fabs(d);
}

double analyse_s(const Render& R, AnalysisResult& out) {
  AnalysisOptions o;
  o.key = false;
  o.loudness = false;
  o.phrases = false;
  const auto t0 = std::chrono::steady_clock::now();
  out = analyse(R.pcm.d.data(), R.pcm.frames, kRate, o);
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

int g_fail = 0;
double g_audio_s = 0, g_analysis_s = 0;

// `ambiguous`: also accept half or double the tempo (stated by the caller).
bool level_ok(double got, double want, bool ambiguous) {
  if (std::fabs(got - want) < 0.1) return true;
  return ambiguous && (std::fabs(got - 2 * want) < 0.2 || std::fabs(got - want / 2) < 0.1);
}

void steady_case(Feel feel, double bpm, bool breakdown, bool ambiguous) {
  const double offset = 0.317;
  const double seconds = std::max(48.0, 16 * 4 * 60.0 / bpm);  // at least 16 bars
  Render R = render(feel, [&](int) { return bpm; }, offset, seconds, breakdown);
  AnalysisResult r;
  const double s = analyse_s(R, r);
  g_audio_s += seconds;
  g_analysis_s += s;
  const bool ok = r.beats.ok && level_ok(r.beats.bpm, bpm, ambiguous);
  double perr = r.beats.ok && !r.beats.beats_ms.empty() ? phase_err_ms(r.beats.beats_ms[0], 60000.0 / bpm, offset * 1000.0) : 1e9;
  if (r.beats.ok && std::fabs(r.beats.bpm - bpm) > 0.1) perr = 0;  // phase is only judged at the right level
  const bool exact = r.beats.ok && std::fabs(r.beats.bpm - bpm) < 0.1;
  std::printf("  %-13s %6.1f BPM %-9s -> %8.3f%s phase_err=%.1f ms%s\n", feel_name(feel), bpm, breakdown ? "breakdown" : "", r.beats.bpm,
              exact ? "" : (ok ? " (octave, accepted: ambiguous)" : ""), perr < 1e8 ? perr : -1.0, ok ? "" : "  FAIL");
  if (!ok || (exact && perr >= 25.0)) ++g_fail;
}

// Every beat of the grid must sit near a true beat (mean error, in ms), allowing a constant offset of the whole grid by whole beats.
double grid_error_ms(const Render& R, const BeatGrid& g) {
  double sum = 0;
  int n = 0;
  for (double bms : g.beats_ms) {
    const double ts = bms / 1000.0;
    if (ts < R.beat_s.front() + 1.0 || ts > R.beat_s[R.beat_s.size() - 2] - 1.0) continue;
    double best = 1e9;
    for (double b : R.beat_s) best = std::min(best, std::fabs(b - ts));
    sum += best;
    ++n;
  }
  return n ? 1000.0 * sum / n : 1e9;
}

void fluid_cases() {
  std::printf("fluid grids\n");
  // Slow drift 118 -> 122 over four minutes, straight pattern.
  {
    const double total = 200.0;
    Render R = render(Feel::Straight, [&](int k) { return 118.0 + 4.0 * (k * 0.5) / total; }, 0.4, total, false);
    AnalysisResult r;
    g_analysis_s += analyse_s(R, r);
    g_audio_s += total;
    const double err = grid_error_ms(R, r.beats);
    std::printf("  drift 118->122: ok=%d sections=%zu bpm=%.2f grid error %.1f ms\n", r.beats.ok, r.beats.sections.size(), r.beats.bpm, err);
    CHECK(r.beats.ok);
    CHECK(r.beats.bpm > 117.5 && r.beats.bpm < 122.5);
    CHECK(err < 12.0);
  }
  // A tempo jump 126 -> 140 and one 150 -> 174 (levels well away from each other), swung and straight.
  for (int variant = 0; variant < 2; ++variant) {
    const double b0 = variant ? 150.0 : 126.0, b1 = variant ? 174.0 : 140.0;
    const double total = 120.0;
    int jump_beat = 0;
    {
      double t = 0.4;
      while (t < 60.0) {
        t += 60.0 / b0;
        ++jump_beat;
      }
    }
    Render R = render(variant ? Feel::Swing : Feel::Straight, [&](int k) { return k < jump_beat ? b0 : b1; }, 0.4, total, false);
    AnalysisResult r;
    g_analysis_s += analyse_s(R, r);
    g_audio_s += total;
    const double err = grid_error_ms(R, r.beats);
    std::printf("  jump %.0f->%.0f: ok=%d steady=%d sections=%zu", b0, b1, r.beats.ok, r.beats.steady, r.beats.sections.size());
    for (const auto& s : r.beats.sections) std::printf(" %.2f", s.bpm);
    std::printf(" grid error %.1f ms\n", err);
    CHECK(r.beats.ok);
    CHECK(!r.beats.steady);
    CHECK(r.beats.sections.size() >= 2);
    CHECK(std::fabs(r.beats.sections.front().bpm - b0) < 0.3);
    CHECK(std::fabs(r.beats.sections.back().bpm - b1) < 0.3);
    CHECK(err < 12.0);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 3) {  // one case: feel (0..3) and BPM, for investigation
    steady_case(static_cast<Feel>(std::atoi(argv[1])), std::atof(argv[2]), argc > 3, false);
    return 0;
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);  // unbuffered: MSVC rejects a zero-size line buffer (invalid parameter, fast-fail 0xc0000409)
  std::printf("tempo levels (synthetic drum patterns)\n");
  const double tempi[] = {70, 87, 100, 120, 128, 140, 150, 160, 174, 180, 200};
  for (double bpm : tempi) {
    // 70 BPM: a kick on every beat with off-beat hats is a steady 140 pulse as much as a 70 beat (the existing tests read it as
    // 140, folding below the preferred range), so the octave is accepted at 70 BPM only. The swung and triplet patterns carry
    // a clear 70 and must read 70. Everywhere else the exact level is required: the 3:2 family (105 for 70, 120 for 180) and
    // the octave (90 for 180, 200 for 100) both fail.
    const bool straight_70 = bpm == 70.0;
        for (Feel f : {Feel::Straight, Feel::Break, Feel::Swing, Feel::Triplet}) {
      const bool amb = straight_70 && (f == Feel::Straight || f == Feel::Break);
      steady_case(f, bpm, false, amb);
      steady_case(f, bpm, true, amb);
    }
  }
  for (double bpm : {100.0, 124.0, 128.0}) {  // loud off-beat hats must not turn the beat into two thirds of it
    steady_case(Feel::LoudHat, bpm, false, false);
    steady_case(Feel::LoudHat, bpm, true, false);
  }
  fluid_cases();
  std::printf("analysis time: %.2f s for %.0f s of audio = %.2f s per minute of audio\n", g_analysis_s, g_audio_s,
              60.0 * g_analysis_s / std::max(1.0, g_audio_s));
  if (g_fail) {
    std::fprintf(stderr, "test_tempo_levels: %d wrong tempo level(s)\n", g_fail);
    return 1;
  }
  std::printf("test_tempo_levels: all checks passed\n");
  return 0;
}
