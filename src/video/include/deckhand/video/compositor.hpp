#pragma once
// CPU compositor: aspect-fit scaling of up to four deck layers and a mix by video crossfader. Deterministic (integer
// maths only). Decks 0 and 2 form the left side of the crossfader, decks 1 and 3 the right side.
#include <array>

#include "deckhand/video/frame.hpp"

namespace deckhand::video {

enum class Transition { Cut, Fade, Additive, LumaKey };
const char* transition_name(Transition t);
bool parse_transition(const char* name, Transition* out);

struct Layer {
  FramePtr frame;      // null = nothing on this deck
  double fader = 1.0;  // 0..1
};

struct CompositeSettings {
  int width = 1280;
  int height = 720;
  Transition transition = Transition::Fade;
  double crossfader = 0.5;  // 0 = left side only, 1 = right side only
};

// Scales `src` to fit inside width x height keeping its aspect ratio (bilinear, black bars). Returns `src` itself when it
// already has that size.
FramePtr fit_frame(const FramePtr& src, int width, int height);

// Side image: the sum of its faded layers, clamped. Null when the side has no visible layer.
// Transitions (x = crossfader, L and R the two side images, black where null):
//   Cut      x < 0.5 shows L, else R.
//   Fade     L*(1-x) + R*x.
//   Additive L*min(1, 2(1-x)) + R*min(1, 2x), clamped: both sides at full strength around the middle.
//   LumaKey  R is keyed over L by its brightness: x = 0 keeps L, x = 1 keeps R, between them the brighter parts of R
//            appear first (soft edge of 16/255).
// Returns an opaque width x height frame; black when no layer is visible.
FramePtr compose(const std::array<Layer, 4>& layers, const CompositeSettings& s);

}  // namespace deckhand::video
