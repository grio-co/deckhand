#pragma once
// What the 16 performance pads of a deck do in the pad modes the user can set up: hot cue, pad FX 1 and beat jump.
// Pads 1-8 are the pads themselves, 9-16 the same pads with SHIFT held. One set for every deck. The sampler pads are
// not in here: pad n plays sampler slot n, and what a slot holds is the sampler's own business.
// A mapping rule opts in with userpad=<1..16>; rules without it keep the values written in the mapping.
#include <string>

#include "deckhand/audio/engine.hpp"

namespace deckhand {

constexpr int kUserPads = 16;

struct PadConfig {
  int hotcue[kUserPads];        // hot cue slot, 0-based
  int fx[kUserPads];            // EffectKind (never None)
  float fx_beats[kUserPads];    // beat-synced time of the effect
  float jump[kUserPads];        // beats, negative = backwards

  PadConfig();                  // the defaults
  // "hotcue=1,2,...;fx=echo:1,ping_pong:1,...;jump=-1,1,..." - tolerant: what is missing or unreadable keeps its default.
  std::string to_text() const;
  static PadConfig from_text(const std::string& text);
  bool operator==(const PadConfig& o) const { return to_text() == o.to_text(); }
};

// Effect names as mappings and PadConfig write them ("echo", "ping_pong", ...). pad_effect_name: "" for None / unknown.
const char* pad_effect_name(int kind);
int pad_effect_kind(const std::string& name);  // -1 when unknown (and for "none")
// Every effect a pad can hold, in menu order.
int pad_effect_count();
int pad_effect_at(int i);

// Pad state as the hub publishes it in one word: bits 0..15 = the pad mode of decks 1..4 (4 bits each), bits 16..19 =
// SHIFT held for deck 1..4, bits 20..23 = the beat jump page + 8 (every configured jump is multiplied by 2^page).
constexpr int kJumpPageMin = -3, kJumpPageMax = 3;
inline int pad_state_mode(unsigned state, int deck) { return static_cast<int>((state >> (4 * deck)) & 0xFu); }
inline bool pad_state_shift(unsigned state, int deck) { return ((state >> (16 + deck)) & 1u) != 0; }
inline int pad_state_jump_page(unsigned state) {
  const int v = static_cast<int>((state >> 20) & 0xFu);
  return v == 0 ? 0 : v - 8;  // 0 = a hub that does not publish it
}
inline float pad_jump_scale(int page) { return page >= 0 ? static_cast<float>(1 << page) : 1.0f / static_cast<float>(1 << -page); }

// ControlSink::load_selected(kLoadToSamplerSlot + n): load the track selected in the browser into sampler slot n (0-based)
// instead of onto a deck (SHIFT + an empty sampler pad).
constexpr int kLoadToSamplerSlot = 100;

}  // namespace deckhand
