#include <algorithm>
#include <cmath>
#include <vector>

#include "deckhand/audio/track.hpp"
#include "deckhand/core/waveform_bands.hpp"

namespace deckhand {

namespace {

// Second-order Butterworth section; two in a row give 24 dB per octave, so a kick does not show up among the highs.
struct Biquad {
  float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  float run(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

Biquad pass(double hz, double sample_rate, bool high) {
  const double w = 2.0 * 3.14159265358979 * std::min(hz, sample_rate * 0.45) / sample_rate;
  const double c = std::cos(w), alpha = std::sin(w) / std::sqrt(2.0), a0 = 1.0 + alpha;
  Biquad q;
  q.b0 = static_cast<float>((high ? 1.0 + c : 1.0 - c) / 2.0 / a0);
  q.b1 = static_cast<float>((high ? -(1.0 + c) : 1.0 - c) / a0);
  q.b2 = q.b0;
  q.a1 = static_cast<float>(-2.0 * c / a0);
  q.a2 = static_cast<float>((1.0 - alpha) / a0);
  return q;
}

struct Chain {
  Biquad a, b;
  float run(float x) { return b.run(a.run(x)); }
};

void build_view(TrackAudio& a) {
  const std::size_t points = a.wave.size();
  const double sr = a.sample_rate, per_point = sr / a.wave_rate;
  Chain low{pass(180, sr, false), pass(180, sr, false)}, mid_h{pass(180, sr, true), pass(180, sr, true)},
      mid_l{pass(3000, sr, false), pass(3000, sr, false)}, high{pass(3000, sr, true), pass(3000, sr, true)};
  std::vector<float> peaks(points * 3, 0.0f);
  std::size_t frame = 0;
  for (std::size_t p = 0; p < points; ++p) {
    const std::size_t end = std::min<std::size_t>(static_cast<std::size_t>(a.frames), static_cast<std::size_t>((p + 1) * per_point));
    float* k = &peaks[p * 3];
    for (; frame < end; ++frame) {
      const float x = 0.5f * (a.pcm[frame * 2] + a.pcm[frame * 2 + 1]);
      k[0] = std::max(k[0], std::fabs(low.run(x)));
      k[1] = std::max(k[1], std::fabs(mid_l.run(mid_h.run(x))));
      k[2] = std::max(k[2], std::fabs(high.run(x)));
    }
  }
  // One gain for all three bands, so their balance is kept: the loudest half percent reaches full height.
  std::vector<float> loudest(points);
  for (std::size_t p = 0; p < points; ++p) loudest[p] = std::max({peaks[p * 3], peaks[p * 3 + 1], peaks[p * 3 + 2]});
  const auto at = loudest.begin() + static_cast<std::ptrdiff_t>((points - 1) * 995 / 1000);
  std::nth_element(loudest.begin(), at, loudest.end());
  const float gain = 255.0f / std::max(*at, 0.05f);  // a near-silent file is not blown up
  const auto q = [gain](float v) { return static_cast<std::uint8_t>(std::min(255.0f, v * gain)); };
  a.view.resize(points);
  for (std::size_t p = 0; p < points; ++p) a.view[p] = {q(peaks[p * 3]), q(peaks[p * 3 + 1]), q(peaks[p * 3 + 2])};
}

}  // namespace

// Three-band peak waveform: one-pole splits at roughly 200 Hz and 2.5 kHz (shared with the USB exporter's stem
// tracks through core/waveform_bands.hpp).
void build_waveform(TrackAudio& a) {
  a.wave.clear();
  a.view.clear();
  if (a.frames == 0 || a.sample_rate == 0) return;
  a.wave.resize(waveform::band_points(a.frames, a.sample_rate, a.wave_rate));
  waveform::band_waveform(
      a.frames, a.sample_rate, a.wave_rate, [&](std::size_t f) { return 0.5f * (a.pcm[f * 2] + a.pcm[f * 2 + 1]); },
      [&](std::size_t p, std::uint8_t lo, std::uint8_t mi, std::uint8_t hi) { a.wave[p] = {lo, mi, hi}; });
  build_view(a);
}

}  // namespace deckhand
