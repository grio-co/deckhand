// What a finger feels on faders, knobs and jog wheels (haptics.hpp).
#include <cmath>
#include <cstdio>

#include "../src/app/haptics.hpp"
#include "check.hpp"

int main() {
  using namespace deckhand;
  HapticSlide s;  // an EQ knob: rests in the middle
  s.start(0.2);
  CHECK(s.move(0.25, 0.5) == Haptic::None);
  CHECK(s.move(0.31, 0.5) == Haptic::Tick);
  CHECK(s.move(0.48, 0.5) == Haptic::Tick);
  CHECK(s.move(0.505, 0.5) == Haptic::Detent);  // through the middle
  CHECK(s.move(0.495, 0.5) == Haptic::None);    // trembling on it
  CHECK(s.move(0.505, 0.5) == Haptic::None);
  CHECK(s.move(0.56, 0.5) == Haptic::None);
  CHECK(s.move(0.5, 0.5) == Haptic::Detent);    // left it and came back
  CHECK(s.move(0.9, 0.5) == Haptic::Tick);
  CHECK(s.move(1.0, 0.5) == Haptic::Detent);    // the end
  CHECK(s.move(1.0, 0.5) == Haptic::None);      // and pushing on

  s.start(0.5);  // landing on the middle is not felt as reaching it
  CHECK(s.move(0.51, 0.5) == Haptic::None);
  CHECK(s.move(0.49, 0.5) == Haptic::None);
  CHECK(s.move(0.0, 0.5) == Haptic::Tick);      // one flick, never off the resting point in between
  s.start(0.3);  // a channel fader: rests at an end
  CHECK(s.move(0.25, 0.0) == Haptic::None);
  CHECK(s.move(0.0, 0.0) == Haptic::Detent);

  HapticTurn t;
  CHECK(t.move(0.2, 0.1) == Haptic::None);
  CHECK(t.move(0.1, 0.1) == Haptic::Tick);
  CHECK(t.move(-0.1, 0.1) == Haptic::None);     // back and forth on the spot
  CHECK(t.move(-0.3, 0.1) == Haptic::Tick);
  t = {};
  CHECK(t.move(0.3, 0.05) == Haptic::Tap);      // 6 radians a second
  CHECK(t.move(0.3, 0.016) == Haptic::Detent);  // spun hard
  CHECK(t.move(0.3, 0) == Haptic::Tick);        // no time passed: no speed

  const auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
  StickySlide k;  // a knob that rests in the middle
  k.start(0.4, 0.5);
  CHECK(near(k.move(0.4, 0.05, 0.5), 0.45));
  CHECK(k.move(0.45, 0.06, 0.5) == 0.5);        // would be past it: caught
  CHECK(k.move(0.5, 0.03, 0.5) == 0.5);         // pushing, still held
  CHECK(near(k.move(0.5, 0.01, 0.5), 0.505));   // breaks away from where it stood, no jump
  CHECK(near(k.move(0.505, 0.1, 0.5), 0.605));
  CHECK(k.move(0.605, -0.11, 0.5) == 0.5);      // caught from the other side
  CHECK(near(k.move(0.5, -0.05, 0.5), 0.49));   // what overshot counts as push
  CHECK(near(k.move(0.49, 0.3, 0.5), 0.79));   // a flick goes straight through
  k.start(0.5, 0.5);                            // taken hold of while on the notch
  CHECK(k.move(0.5, 0.02, 0.5) == 0.5);
  k.start(0.02, 0.0);                           // rests at an end: nothing to stick to
  CHECK(k.move(0.02, -0.05, 0.0) == 0.0);
  CHECK(near(k.move(0.0, 0.01, 0.0), 0.01));
  CHECK(StickySlide::snap(0.51, 0.5) == 0.5 && StickySlide::snap(0.55, 0.5) == 0.55);

  JogWeight w;
  double turned = w.move(1.0, 0.016);
  CHECK(turned > 0.2 && turned < 0.6);          // behind the finger
  for (int i = 0; i < 20; ++i) turned += w.move(0, 0.016);
  CHECK(std::fabs(turned - 1.0) < 1e-3);        // and there in a third of a second
  (void)w.move(1.0, 0.016);
  CHECK(w.let_go() > 0.3 && w.let_go() == 0);   // the rest is handed over once
  CHECK(Haptic::Pad > Haptic::Detent && Haptic::Detent > Haptic::Tap && Haptic::Tap > Haptic::Tick);
  std::puts("test_haptics: ok");
  return 0;
}
