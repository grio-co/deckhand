// Touch input (dh_config.touch) turned into the single-pointer input the UI reads, plus extra fingers for the skin's
// controls. The first finger is the pointer. On a list (track browser, playlist tree, overlay) it is held back until it
// is clear what it means: lifted = tap, moved up or down = scroll, moved sideways or held still = an ordinary press
// (drag and drop); held still and then lifted, it also asks for that row's menu (a right-click). Two fingers on one list
// or waveform pinch to zoom and drag to scroll. Any other further finger drives a knob, fader, button, pad or jog wheel
// of its own. Desktop shells never go through this.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>

#include "skin_view.hpp"

namespace deckhand {

class TouchGesture {
 public:
  enum class Area { Control, Wave, List };
  static constexpr float kSlop = 10;      // layout points a finger may wander and still be a tap
  static constexpr double kHold = 0.45;   // seconds: a finger held still on a list presses (and can then drag)
  static constexpr int kExtra = 4;        // extra fingers tracked for controls

  struct Extra {
    ui::Input in;
    std::int64_t id = -1;
    float x = 0, y = 0;  // where the finger is; `in` starts where it landed, however far it moved before the first frame
    bool fresh = false, ended = false;
  };

  // Events, in layout coordinates. `region` identifies the list or waveform under the finger (two fingers pinch only
  // when both are on the same one).
  void down(std::uint32_t id, float x, float y, int clicks, Area area, int region, double now) {
    if (primary_ < 0 && (mode_ == Mode::None || mode_ == Mode::Menu)) {  // a new finger drops a menu not yet asked for
      primary_ = id;
      x_ = x0_ = x;
      y_ = y0_ = last_y_ = y;
      clicks_ = clicks;
      area_ = area;
      region_ = region;
      t0_ = now;
      ended_ = cancelled_ = moved_ = false;
      mode_ = area == Area::List ? Mode::Pending : Mode::Press;
      return;
    }
    const bool pair = second_ < 0 && primary_ >= 0 && !ended_ && area != Area::Control && region == region_ &&
                      (mode_ == Mode::Pending || mode_ == Mode::Press || mode_ == Mode::Direct);
    if (pair) {
      second_ = id;
      x2_ = x;
      y2_ = y;
      lift_ = mode_ == Mode::Direct;  // the press already reached the UI: let go of it first
      mode_ = Mode::Pinch;
      dist_ = distance();
      cy_ = (y_ + y2_) / 2;
      return;
    }
    for (Extra& e : extra_) {
      if (e.id >= 0) continue;
      e = Extra{};
      e.id = id;
      e.in.x = e.x = x;
      e.in.y = e.y = y;
      e.in.clicks = clicks;
      e.fresh = true;
      return;
    }
  }

  void move(std::uint32_t id, float x, float y) {
    if (primary_ == id) {
      x_ = x;
      y_ = y;
    } else if (second_ == id) {
      x2_ = x;
      y2_ = y;
    } else {
      for (Extra& e : extra_)
        if (e.id == id && !e.ended) {
          e.x = x;
          e.y = y;
        }
    }
  }

  void up(std::uint32_t id, float x, float y, bool cancelled) {
    if (!cancelled) move(id, x, y);
    if (primary_ == id) {
      ended_ = true;
      cancelled_ = cancelled;
      primary_ = -1;
    } else if (second_ == id) {
      second_ = -1;
    } else {
      for (Extra& e : extra_)
        if (e.id == id) e.ended = true;
    }
  }

  // Once per frame, before the UI reads `raw` (whose pressed / released / scroll / magnify the caller clears after it).
  void step(double now, ui::Input& raw) {
    if (tap_release_) {  // the frame after a tap: let go
      tap_release_ = false;
      raw.down = false;
      raw.released = true;
      if (mode_ == Mode::Release) finish();
    } else {
      step_primary(now, raw);
    }
    for (Extra& e : extra_) {
      if (e.id < 0) continue;
      e.in.pressed = e.in.released = false;
      if (e.fresh) {
        e.fresh = false;
        e.in.down = e.in.pressed = true;
        continue;
      }
      e.in.x = e.x;
      e.in.y = e.y;
      if (e.ended) {
        if (e.in.down) {
          e.in.down = false;
          e.in.released = true;
        } else {
          e.id = -1;  // its release has been seen
        }
      }
    }
  }

  bool idle() const { return mode_ == Mode::None; }
  const std::array<Extra, kExtra>& extra() const { return extra_; }

 private:
  enum class Mode { None, Pending, Press, Direct, Scroll, Pinch, Release, Menu };

  float distance() const { return std::hypot(x2_ - x_, y2_ - y_); }
  void finish() {
    mode_ = Mode::None;
    ended_ = false;
  }
  void press(ui::Input& raw, float x, float y) {
    raw.x = x;
    raw.y = y;
    raw.down = raw.pressed = true;
    raw.clicks = clicks_;
  }
  void let_go(ui::Input& raw) {
    raw.down = false;
    raw.released = true;
    finish();
  }

  void step_primary(double now, ui::Input& raw) {
    switch (mode_) {
      case Mode::None: break;
      case Mode::Release:  // tap_release_ handles it
        finish();
        break;
      case Mode::Pending: {
        const float dx = x_ - x0_, dy = y_ - y0_;
        const bool still = std::fabs(dx) <= kSlop && std::fabs(dy) <= kSlop;
        if (ended_ && still) {
          if (cancelled_) {
            finish();
          } else {
            press(raw, x0_, y0_);
            tap_release_ = true;
            mode_ = Mode::Release;
          }
        } else if (!still && std::fabs(dy) >= std::fabs(dx)) {
          mode_ = Mode::Scroll;
          step_primary(now, raw);
        } else if (!still || now - t0_ >= kHold) {
          press(raw, x0_, y0_);
          mode_ = Mode::Direct;
        } else {
          raw.x = x0_;
          raw.y = y0_;
        }
        break;
      }
      case Mode::Press:  // a control: the press goes through at once
        press(raw, x0_, y0_);
        mode_ = Mode::Direct;
        break;
      case Mode::Direct:
        raw.x = x_;
        raw.y = y_;
        moved_ = moved_ || std::fabs(x_ - x0_) > kSlop || std::fabs(y_ - y0_) > kSlop;
        if (ended_) {
          const bool menu = area_ == Area::List && !moved_ && !cancelled_ && now - t0_ >= kHold;
          let_go(raw);
          if (menu) mode_ = Mode::Menu;  // the frame after the release
        }
        break;
      case Mode::Menu:
        raw.x = x0_;
        raw.y = y0_;
        raw.context = true;
        finish();
        break;
      case Mode::Scroll:
        raw.x = x0_;
        raw.y = y0_;
        raw.scroll += y_ - last_y_;
        last_y_ = y_;
        if (ended_) finish();
        break;
      case Mode::Pinch: {
        if (lift_) {
          lift_ = false;
          raw.down = false;
          raw.released = true;
        }
        if (primary_ >= 0 && second_ >= 0) {
          const float d = distance(), cy = (y_ + y2_) / 2;
          raw.x = x0_;
          raw.y = y0_;
          if (dist_ > 1) raw.magnify += d / dist_ - 1;
          if (area_ == Area::List) raw.scroll += cy - cy_;
          dist_ = d;
          cy_ = cy;
        } else if (primary_ < 0 && second_ < 0) {
          finish();
        }
        break;
      }
    }
  }

  Mode mode_ = Mode::None;
  Area area_ = Area::Control;
  int region_ = 0, clicks_ = 0;
  std::int64_t primary_ = -1, second_ = -1;
  float x_ = 0, y_ = 0, x0_ = 0, y0_ = 0, x2_ = 0, y2_ = 0, last_y_ = 0, dist_ = 0, cy_ = 0;
  double t0_ = 0;
  bool ended_ = false, cancelled_ = false, lift_ = false, tap_release_ = false, moved_ = false;
  std::array<Extra, kExtra> extra_{};
};

}  // namespace deckhand
