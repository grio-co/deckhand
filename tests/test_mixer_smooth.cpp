// Changing a mixer setting while audio plays must not click: EQ kill / boost depth and crossover points crossfade between
// filter sets, law / range / trim changes ramp their gains. Checked on a held low tone, a high tone and noise.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "check.hpp"
#include "mixer_smooth_rig.hpp"

using namespace msr;

namespace {

// 4th-order Butterworth-ish high-pass (two RBJ biquads, double precision) to isolate clicks from a low tone.
struct Hp {
  double b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
  Hp(double f0, double q) {
    const double w = 2 * kPi * f0 / kSr, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
    b0 = (1 + c) / 2 / a0;
    b1 = -(1 + c) / a0;
    b2 = b0;
    a1 = -2 * c / a0;
    a2 = (1 - al) / a0;
  }
  double run(double x) {
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};
std::vector<double> highpass(const std::vector<float>& v, double f0) {
  Hp a(f0, 0.5412), b(f0, 1.3066);
  std::vector<double> o;
  o.reserve(v.size());
  for (float x : v) o.push_back(b.run(a.run(x)));
  return o;
}
double max_jump(const std::vector<float>& v, std::size_t from, std::size_t to) {
  double m = 0;
  for (std::size_t i = std::max<std::size_t>(from, 1); i < to && i < v.size(); ++i) m = std::max(m, std::fabs(static_cast<double>(v[i]) - v[i - 1]));
  return m;
}
double peak(const std::vector<float>& v, std::size_t from, std::size_t to) {
  double m = 0;
  for (std::size_t i = from; i < to && i < v.size(); ++i) m = std::max(m, std::fabs(static_cast<double>(v[i])));
  return m;
}
bool all_finite_bounded(const std::vector<float>& v, double bound) {
  for (float x : v)
    if (!std::isfinite(x) || std::fabs(x) > bound) return false;
  return true;
}

struct Case {
  const char* name;
  double tone_hz;
  std::vector<Command> pre;  // sent before the stream starts (engine state to change from) and also to the fresh engine
  mx::MixerField field;
  float to;
  std::vector<Command> knobs;  // sent to every engine before the stream starts
  float amp = 0.5f;            // source level (kept low where the setting boosts, so the master soft clip is not what is measured)
};

constexpr std::uint32_t kPreFrames = kSr / 4, kPostFrames = kSr * 3 / 2;
constexpr std::uint32_t kBlk = kBlock;

void apply(Rig& r, const std::vector<Command>& cs) {
  for (const Command& c : cs) r.e.send(c);
}

// Worst numbers over the change region of one case: jump relative to the steady-state jump of old and new, and the
// high-pass residual relative to the steady-state peak.
struct Result { double jump_ratio, residual, conv_err; };

Result run_case(const Case& c, bool noise) {
  // engine under test: settings to change from, run, change, run
  Rig a(c.tone_hz, noise, 1, c.amp);
  apply(a, c.knobs);
  apply(a, c.pre);
  const auto before = a.run(kPreFrames);
  a.e.send(setting(c.field, c.to));
  const auto after = a.run(kPostFrames);
  // fresh engine with the new setting from the start
  Rig b(c.tone_hz, noise, 1, c.amp);
  apply(b, c.knobs);
  apply(b, c.pre);
  b.e.send(setting(c.field, c.to));
  b.run(kPreFrames);
  const auto fresh = b.run(kPostFrames);

  Result res{};
  const std::size_t tail = after.size() - kSr / 4;
  // convergence: the last quarter second equals the fresh engine's
  double err = 0;
  for (std::size_t i = tail; i < after.size(); ++i) err = std::max(err, std::fabs(static_cast<double>(after[i]) - fresh[i]));
  res.conv_err = err / std::max(1e-6, std::max(peak(fresh, tail, fresh.size()), peak(before, before.size() - kSr / 10, before.size())));  // relative to the larger of the two levels
  if (noise) return res;

  // jump: over the first 100 ms after the change vs the larger of the old / new steady jumps
  const double j_old = max_jump(before, before.size() - kSr / 10, before.size());
  const double j_new = max_jump(after, tail, after.size());
  const double j = max_jump(after, 0, kSr / 10);
  res.jump_ratio = j / std::max(1e-9, std::max(j_old, j_new));
  // residual: the high-pass of the stream across the change, against the steady-state peak
  std::vector<float> all = before;
  all.insert(all.end(), after.begin(), after.end());
  const auto hp = highpass(all, std::max(1500.0, c.tone_hz * 6.0));
  double r = 0;
  for (std::size_t i = before.size() - 64; i < before.size() + kSr / 10; ++i) r = std::max(r, std::fabs(hp[i]));
  const double ref = std::max(peak(before, before.size() - kSr / 10, before.size()), peak(after, tail, after.size()));
  res.residual = r / std::max(1e-9, ref);
  return res;
}

}  // namespace

int main() {
  using F = mx::MixerField;
  const std::vector<Command> lowkill = {cmd(Op::EqLow, 0, 0.0f)};
  const std::vector<Command> highboost = {cmd(Op::EqHigh, 0, 1.0f)};
  const std::vector<Case> cases = {
      {"EqKillDb", 90, {}, F::EqKillDb, 60, lowkill},
      {"EqKillDb full kill", 90, {}, F::EqKillDb, 120, lowkill},
      {"EqKillDb shallower", 90, {setting(F::EqKillDb, 60)}, F::EqKillDb, 12, lowkill},
      {"EqBoostDb", 90, {}, F::EqBoostDb, 12, {cmd(Op::EqLow, 0, 1.0f)}, 0.1f},
      {"EqLowHz up", 150, {}, F::EqLowHz, 400, {cmd(Op::EqLow, 0, 0.1f)}},
      {"EqLowHz down", 150, {}, F::EqLowHz, 60, {cmd(Op::EqLow, 0, 0.1f)}},
      {"EqHighHz", 4000, {}, F::EqHighHz, 2000, {cmd(Op::EqHigh, 0, 0.0f)}},
      {"EqHighHz up", 4000, {}, F::EqHighHz, 9000, {cmd(Op::EqHigh, 0, 0.0f)}},
      {"FaderLaw", 90, {}, F::FaderLaw, 1, {cmd(Op::Fader, 0, 0.6f)}},
      {"FaderLaw dB", 90, {}, F::FaderLaw, 2, {cmd(Op::Fader, 0, 0.6f)}},
      {"FaderRangeDb", 90, {setting(F::FaderLaw, 2)}, F::FaderRangeDb, 30, {cmd(Op::Fader, 0, 0.6f)}},
      {"CrossfaderLaw", 90, {}, F::CrossfaderLaw, 1, {cmd(Op::Crossfader, 0, 0.75f)}},
      {"CrossfaderLaw sharp", 90, {}, F::CrossfaderLaw, 3, {cmd(Op::Crossfader, 0, 0.9f)}},
      {"CrossfaderCutIn", 90, {setting(F::CrossfaderLaw, 3)}, F::CrossfaderCutIn, 0.4f, {cmd(Op::Crossfader, 0, 0.75f)}},
      {"TrimMaxDb", 90, {}, F::TrimMaxDb, 24, {cmd(Op::Trim, 0, 1.0f)}, 0.04f},
      {"TrimCutDb", 90, {}, F::TrimCutDb, 30, {cmd(Op::Trim, 0, 0.25f)}},
  };

  double worst_jump = 0, worst_res = 0, worst_conv = 0;
  for (const Case& c : cases) {
    const Result r = run_case(c, false);
    std::printf("  %-22s jump x%.3f  residual %.5f  convergence %.2e (relative)\n", c.name, r.jump_ratio, r.residual, r.conv_err);
    CHECK(r.jump_ratio < 1.6);   // no sample-to-sample step beyond 1.6x the steady-state slope of the old or new signal
    CHECK(r.residual < 0.01);    // high-pass residual under 1% of the signal peak
    CHECK(r.conv_err < 5e-4);    // identical to a fresh engine with the setting, to within the engine's own 1e-4 knob step before a coefficient is rebuilt
    worst_jump = std::max(worst_jump, r.jump_ratio);
    worst_res = std::max(worst_res, r.residual);
    worst_conv = std::max(worst_conv, r.conv_err);
    const Result n = run_case(c, true);
    CHECK(n.conv_err < 1e-3);  // noise: float rounding of the two filter histories differs at the 1e-4 level, which is not a change of sound
  }
  std::printf("worst: jump x%.3f residual %.5f convergence %.2e\n", worst_jump, worst_res, worst_conv);

  // ---- defaults: sending the default values (no real change) is bit-identical to not sending them --------------------------
  {
    for (int noise = 0; noise < 2; ++noise) {
      Rig a(440, noise != 0), b(440, noise != 0);
      for (Rig* r : {&a, &b}) {
        r->e.send(cmd(Op::EqLow, 0, 0.2f));
        r->e.send(cmd(Op::EqHigh, 0, 0.9f));
        r->e.send(cmd(Op::Fader, 0, 0.7f));
      }
      const auto x1 = a.run(kSr / 2);
      const auto y1 = b.run(kSr / 2);
      const mx::Settings d;
      b.e.send(setting(F::EqKillDb, d.eq_kill_db));
      b.e.send(setting(F::EqLowHz, d.eq_low_hz));
      b.e.send(setting(F::EqHighHz, d.eq_high_hz));
      b.e.send(setting(F::TrimMaxDb, d.trim_max_db));
      b.e.send(setting(F::FaderLaw, 0));
      for (Rig* r : {&a, &b}) r->e.send(cmd(Op::EqMid, 0, 0.3f));  // knob motion still smooths the usual way
      const auto x2 = a.run(kSr / 2);
      const auto y2 = b.run(kSr / 2);
      CHECK(x1.size() == y1.size() && std::memcmp(x1.data(), y1.data(), x1.size() * sizeof(float)) == 0);
      CHECK(x2.size() == y2.size() && std::memcmp(x2.data(), y2.data(), x2.size() * sizeof(float)) == 0);
    }
  }

  // ---- a held low tone: kill depth sweeps in small steps (a slider drag) stay smooth and settle -----------------------------
  {
    Rig a(90);
    a.e.send(cmd(Op::EqLow, 0, 0.0f));
    a.run(kSr / 4);
    std::vector<float> all;
    for (int i = 0; i < 200; ++i) {
      a.e.send(setting(F::EqKillDb, 6.0f + 114.0f * static_cast<float>(i) / 199.0f));
      const auto v = a.run(kBlk);
      all.insert(all.end(), v.begin(), v.end());
    }
    const auto hp = highpass(all, 600);
    double r = 0;
    for (std::size_t i = 64; i < hp.size(); ++i) r = std::max(r, std::fabs(hp[i]));
    std::printf("kill-depth drag: high-pass residual %.5f\n", r);
    CHECK(r < 0.005);
    CHECK(all_finite_bounded(all, 1.0));
    a.run(kSr / 2);
    Rig b(90);
    b.e.send(cmd(Op::EqLow, 0, 0.0f));
    b.e.send(setting(F::EqKillDb, 120));
    b.run(kSr / 4 + 200 * kBlk + kSr / 2);
    const auto fa = a.run(kSr / 4), fb = b.run(kSr / 4);
    double e = 0;
    for (std::size_t i = 0; i < fa.size(); ++i) e = std::max(e, std::fabs(static_cast<double>(fa[i]) - fb[i]));
    CHECK(e < 2e-5);
  }

  // ---- fuzz: 1000 random changes of every setting (and knobs) stay finite and bounded, and settle to a fresh engine --------
  for (int noise = 0; noise < 2; ++noise) {
    Rig a(noise ? 0 : 110, noise != 0, 2);
    std::uint32_t rs = 777;
    auto rnd = [&]() { rs = rs * 1664525u + 1013904223u; return static_cast<float>(rs >> 8) / 16777216.0f; };
    std::vector<float> all;
    a.e.send(cmd(Op::Crossfader, 0, 0.5f));
    for (int i = 0; i < 1000; ++i) {
      const int f = static_cast<int>(rnd() * static_cast<float>(static_cast<int>(F::Count)));
      float v = rnd() * 130.0f;
      if (f == static_cast<int>(F::FaderLaw) || f == static_cast<int>(F::CrossfaderLaw)) v = rnd() * 3.0f;
      if (rnd() < 0.1f) v = rnd() < 0.5f ? -50.0f : 1e9f;  // out-of-range values clamp
      a.e.send(setting(static_cast<F>(f), v));
      if (i % 7 == 0) a.e.send(cmd(static_cast<Op>(static_cast<int>(Op::Trim) + static_cast<int>(rnd() * 5.0f)), static_cast<int>(rnd() * 2.0f), rnd()));
      const auto v2 = a.run(i % 5 == 0 ? 37 : kBlk);  // odd block sizes too
      all.insert(all.end(), v2.begin(), v2.end());
    }
    std::printf("fuzz (%s): peak %.3f over %zu frames\n", noise ? "noise" : "sine", peak(all, 0, all.size()), all.size());
    CHECK(all_finite_bounded(all, 60.0));
    // settle: set everything back to a known state and compare with a fresh engine in that state
    const mx::Settings d;
    const float vals[] = {static_cast<float>(d.fader_law), d.fader_range_db, static_cast<float>(d.crossfader_law), d.crossfader_cut_in, d.eq_kill_db,
                          d.eq_boost_db, d.eq_low_hz, d.eq_high_hz, d.trim_max_db, d.trim_cut_db};
    for (int f = 0; f < static_cast<int>(F::Count); ++f) a.e.send(setting(static_cast<F>(f), vals[f]));
    for (int dk = 0; dk < 2; ++dk) {
      a.e.send(cmd(Op::Trim, dk, 0.5f));
      a.e.send(cmd(Op::EqHigh, dk, 0.5f));
      a.e.send(cmd(Op::EqMid, dk, 0.5f));
      a.e.send(cmd(Op::EqLow, dk, 0.5f));
      a.e.send(cmd(Op::Filter, dk, 0.5f));
      a.e.send(cmd(Op::Fader, dk, 1.0f));
    }
    a.e.send(cmd(Op::Crossfader, 0, 0.5f));
    const auto settle = a.run(kSr);
    CHECK(all_finite_bounded(settle, 8.0));
    Rig b(noise ? 0 : 110, noise != 0, 2);
    b.e.send(cmd(Op::Crossfader, 0, 0.5f));
    b.run(kSr);
    // the two engines started at different playheads: compare steady levels (rms) instead of samples
    const auto sa = a.run(kSr / 2), sb = b.run(kSr / 2);
    auto rms = [](const std::vector<float>& v) { double s = 0; for (float x : v) s += static_cast<double>(x) * x; return std::sqrt(s / static_cast<double>(v.size())); };
    std::printf("fuzz settle (%s): rms %.4f vs fresh %.4f\n", noise ? "noise" : "sine", rms(sa), rms(sb));
    CHECK(std::fabs(rms(sa) - rms(sb)) < 0.02 * rms(sb) + 1e-4);
  }
  std::printf("test_mixer_smooth: OK\n");
  return 0;
}
