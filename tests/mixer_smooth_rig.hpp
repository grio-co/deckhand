// Shared by test_mixer_smooth.cpp and test_mixer_smooth_bench.cpp: synthetic tracks and an offline engine rig.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/ipc.hpp"
#include "deckhand/audio/mixer_laws.hpp"

namespace msr {
using namespace deckhand;
namespace mx = deckhand::mixer;
constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kSr = 44100;
constexpr std::uint32_t kBlock = 256;

// Sine (noise = false) or white noise from a fixed generator.
inline std::unique_ptr<LoadedTrack> make_track(double hz, double seconds, float amp, bool noise = false) {
  auto audio = std::make_shared<TrackAudio>();
  audio->sample_rate = kSr;
  audio->frames = static_cast<std::uint64_t>(seconds * kSr);
  audio->pcm.resize(audio->frames * 2);
  std::uint32_t r = 12345;
  for (std::uint64_t i = 0; i < audio->frames; ++i) {
    float v;
    if (noise) {
      r = r * 1664525u + 1013904223u;
      v = amp * (static_cast<float>(r >> 8) / 8388608.0f - 1.0f);
    } else {
      v = amp * static_cast<float>(std::sin(2 * kPi * hz * static_cast<double>(i) / kSr));
    }
    audio->pcm[i * 2] = audio->pcm[i * 2 + 1] = v;
  }
  build_waveform(*audio);
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio;
  t->bpm = 120;
  t->grid.push_back({0, 120, 1});
  return t;
}
inline Command cmd(Op op, int deck, float f = 0, int i = 0) {
  Command c;
  c.op = op;
  c.deck = static_cast<std::uint8_t>(deck);
  c.f = f;
  c.i = i;
  return c;
}
inline Command setting(mx::MixerField f, float v) { return cmd(Op::MixerSetting, 0, v, static_cast<int>(f)); }

struct Rig {
  Engine e;
  Rig(double hz, bool noise = false, int decks = 1, float amp = 0.5f) {
    e.configure_offline(kSr, 2);
    for (int d = 0; d < decks; ++d) {
      e.load(d, make_track(hz, 120, amp, noise));
      e.send(cmd(Op::PlayToggle, d));
    }
    run(kSr / 4);  // let the start-up ramps settle
  }
  // Renders `frames` in kBlock-frame callbacks; returns the master left channel.
  std::vector<float> run(std::uint32_t frames) {
    std::vector<float> out, blk(kBlock * 2);
    for (std::uint32_t done = 0; done < frames;) {
      const std::uint32_t n = std::min<std::uint32_t>(kBlock, frames - done);
      e.render(blk.data(), n);
      for (std::uint32_t k = 0; k < n; ++k) out.push_back(blk[k * 2]);
      done += n;
    }
    return out;
  }
};
}  // namespace msr
