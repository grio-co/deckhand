// What a finger should feel on the on-screen controls. The UI says what was touched; the shell of a device that can
// vibrate plays it (capi.h dh_app_take_haptic). Values rise with strength: the strongest of a frame wins.
#pragma once
#include <cmath>

namespace deckhand {

enum class Haptic { None, Tick, Tap, Detent, Pad };

// One finger on a fader or knob, its travel counted 0..1: light ticks along the way, a bump at the resting point
// (centre of an EQ, zero of the tempo) and at both ends. A finger trembling on the spot is not felt over and over.
struct HapticSlide {
  static constexpr double kStep = 0.1, kLeave = 0.03;
  double felt = 0, last = 0;
  bool resting = false;  // on the resting point or an end, already felt

  void start(double at) {
    felt = last = at;
    resting = true;  // where the finger landed is no news; it is once the finger has moved off it
  }
  // `rest`: the resting point; one at an end (a channel fader's 0) is just that end.
  Haptic move(double to, double rest) {
    const double from = last;
    last = to;
    if (from == to) return Haptic::None;
    const auto reached = [&](double p) { return (from < p && to >= p) || (from > p && to <= p); };
    if (!resting && (reached(0) || reached(1) || reached(rest))) {
      resting = true;
      felt = to;
      return Haptic::Detent;
    }
    if (resting && std::fabs(to) > kLeave && std::fabs(to - 1) > kLeave && std::fabs(to - rest) > kLeave) resting = false;
    if (std::fabs(to - felt) < kStep) return Haptic::None;
    felt = to;
    return Haptic::Tick;
  }
};

// A fader or knob on glass that sticks at its resting point, like the notch of a real one: it stops there, and only a
// push of a little more travel takes it on, from where it stood (no jump). A fast flick goes straight through.
struct StickySlide {
  static constexpr double kHold = 0.045, kFlick = 0.12;
  bool held = false;
  double push = 0;  // travel spent against the notch, signed

  void start(double at, double rest) {
    held = notched(rest) && std::fabs(at - rest) < 1e-4;
    push = 0;
  }
  // `from`: where the control stands; `by`: how far the finger asks it to go. Returns where it goes, 0..1.
  double move(double from, double by, double rest) {
    if (held) {
      push += by;
      if (std::fabs(push) <= kHold) return rest;
      held = false;
      return clamp(rest + push - std::copysign(kHold, push));
    }
    const double to = from + by;
    if (notched(rest) && std::fabs(by) < kFlick && ((from < rest && to >= rest) || (from > rest && to <= rest))) {
      held = true;
      push = to - rest;
      return rest;
    }
    return clamp(to);
  }
  // A control whose position is the finger's own (a curved track): drawn onto the notch when close to it.
  static double snap(double at, double rest) { return notched(rest) && std::fabs(at - rest) < kHold / 2 ? rest : at; }

 private:
  static bool notched(double rest) { return rest > 0.001 && rest < 0.999; }  // an end stops the control by itself
  static double clamp(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
};

// A finger turning a jog wheel: a tick every 15 degrees, either way, and harder the faster it spins.
struct HapticTurn {
  static constexpr double kStep = 3.14159265358979323846 / 12, kBrisk = 4, kFast = 10;  // radians, radians a second
  double travel = 0;
  Haptic move(double radians, double seconds) {
    travel += radians;
    if (std::fabs(travel) < kStep) return Haptic::None;
    travel = std::fmod(travel, kStep);
    const double speed = seconds > 0 ? std::fabs(radians) / seconds : 0;
    return speed >= kFast ? Haptic::Detent : speed >= kBrisk ? Haptic::Tap : Haptic::Tick;
  }
};

// The weight of a platter under a finger on glass: it follows a moment behind, and loses nothing of the turn.
struct JogWeight {
  static constexpr double kLag = 0.035;  // seconds
  static constexpr double kSettle = 0.2;  // after the finger lifts, a stopped deck is held this long so the platter gets there
  double owed = 0;                       // turned by the finger, not yet by the platter
  double move(double radians, double seconds) {
    owed += radians;
    const double out = std::fabs(owed) < 1e-4 ? owed : owed * (1 - std::exp(-(seconds > 0 ? seconds : 0) / kLag));
    owed -= out;
    return out;
  }
  double let_go() {
    const double out = owed;
    owed = 0;
    return out;
  }
};

}  // namespace deckhand
