// Touch screens: what fingers turn into (src/app/touch_gesture.hpp).
#include <cstdio>

#include "check.hpp"
#include "touch_gesture.hpp"

using deckhand::TouchGesture;
using Area = TouchGesture::Area;
using deckhand::ui::Input;

namespace {
// One UI frame: what the application does around step().
Input frame(TouchGesture& g, Input& raw, double now) {
  g.step(now, raw);
  const Input seen = raw;
  raw.pressed = raw.released = false;
  raw.clicks = 0;
  raw.scroll = raw.magnify = 0;
  return seen;
}
}  // namespace

int main() {
  {  // a control presses at once and follows the finger
    TouchGesture g;
    Input raw;
    g.down(1, 10, 10, 1, Area::Control, -1, 0);
    Input in = frame(g, raw, 0);
    CHECK(in.pressed && in.down && in.x == 10);
    g.move(1, 10, 60);
    in = frame(g, raw, 0.02);
    CHECK(!in.pressed && in.down && in.y == 60);
    g.up(1, 10, 60, false);
    in = frame(g, raw, 0.04);
    CHECK(!in.down && in.released);
  }
  {  // down and up between two frames: the press is still seen, the release a frame later
    TouchGesture g;
    Input raw;
    g.down(1, 10, 10, 2, Area::Control, -1, 0);
    g.up(1, 10, 10, false);
    Input in = frame(g, raw, 0);
    CHECK(in.pressed && in.down && in.clicks == 2);
    in = frame(g, raw, 0.02);
    CHECK(in.released && !in.down);
  }
  {  // a tap on a list arrives when the finger lifts
    TouchGesture g;
    Input raw;
    g.down(1, 50, 50, 2, Area::List, 3, 0);
    Input in = frame(g, raw, 0);
    CHECK(!in.pressed && !in.down);
    g.up(1, 52, 51, false);
    in = frame(g, raw, 0.1);
    CHECK(in.pressed && in.down && in.x == 50 && in.clicks == 2);
    in = frame(g, raw, 0.12);
    CHECK(in.released && !in.down);
  }
  {  // a swipe up on a list scrolls and presses nothing
    TouchGesture g;
    Input raw;
    g.down(1, 50, 200, 1, Area::List, 3, 0);
    frame(g, raw, 0);
    g.move(1, 52, 150);
    Input in = frame(g, raw, 0.02);
    CHECK(!in.pressed && !in.down && in.scroll == -50 && in.x == 50 && in.y == 200);
    g.move(1, 52, 130);
    in = frame(g, raw, 0.04);
    CHECK(in.scroll == -20);
    g.up(1, 52, 130, false);
    in = frame(g, raw, 0.06);
    CHECK(!in.pressed && !in.released && !in.down);
  }
  {  // held still, or moved sideways, is an ordinary press (drag and drop)
    TouchGesture g;
    Input raw;
    g.down(1, 50, 50, 1, Area::List, 3, 0);
    frame(g, raw, 0);
    Input in = frame(g, raw, TouchGesture::kHold);
    CHECK(in.pressed && in.down);
    g.up(1, 50, 50, false);
    CHECK(frame(g, raw, 1).released);
    g.down(1, 50, 50, 1, Area::List, 3, 2);
    g.move(1, 90, 52);
    in = frame(g, raw, 2);
    CHECK(in.pressed && in.x == 50);
    in = frame(g, raw, 2.02);
    CHECK(!in.pressed && in.down && in.x == 90);
  }
  {  // held still on a list and lifted: released first, then the row's menu (a right-click)
    TouchGesture g;
    Input raw;
    g.down(1, 50, 50, 1, Area::List, 3, 0);
    frame(g, raw, 0);
    frame(g, raw, TouchGesture::kHold);
    g.up(1, 50, 50, false);
    Input in = frame(g, raw, 1);
    CHECK(in.released && !in.context);
    in = frame(g, raw, 1.02);
    CHECK(in.context && in.x == 50 && in.y == 50);
  }
  {  // no menu after a drag, a quick tap, or a hold on a control
    TouchGesture g;
    Input raw;
    g.down(1, 50, 50, 1, Area::List, 3, 0);
    frame(g, raw, 0);
    frame(g, raw, TouchGesture::kHold);
    g.move(1, 90, 52);
    frame(g, raw, 0.8);
    g.up(1, 90, 52, false);
    frame(g, raw, 1);
    CHECK(!frame(g, raw, 1.02).context);
    g.down(1, 50, 50, 1, Area::Control, -1, 2);
    frame(g, raw, 2);
    g.up(1, 50, 50, false);
    frame(g, raw, 3);
    CHECK(!frame(g, raw, 3.02).context);
  }
  {  // a cancelled finger is no tap
    TouchGesture g;
    Input raw;
    g.down(1, 50, 50, 1, Area::List, 3, 0);
    g.up(1, 50, 50, true);
    const Input in = frame(g, raw, 0);
    CHECK(!in.pressed && !in.down);
  }
  {  // two fingers on a waveform pinch; the press that had started is let go
    TouchGesture g;
    Input raw;
    g.down(1, 100, 40, 1, Area::Wave, 7, 0);
    frame(g, raw, 0);
    g.down(2, 200, 40, 1, Area::Wave, 7, 0.01);
    Input in = frame(g, raw, 0.02);
    CHECK(in.released && !in.down && in.magnify == 0);
    g.move(2, 300, 40);
    in = frame(g, raw, 0.04);
    CHECK(in.magnify > 0.99f && in.magnify < 1.01f && !in.down && in.scroll == 0);
    g.up(1, 100, 40, false);
    g.up(2, 300, 40, false);
    in = frame(g, raw, 0.06);
    CHECK(!in.down && !in.pressed);
    g.down(3, 10, 10, 1, Area::Control, -1, 1);  // and the next finger is the pointer again
    CHECK(frame(g, raw, 1).pressed);
  }
  {  // a second finger on a control is its own
    TouchGesture g;
    Input raw;
    g.down(1, 10, 10, 1, Area::Control, -1, 0);
    frame(g, raw, 0);
    g.down(2, 400, 300, 1, Area::Control, -1, 0.01);
    Input in = frame(g, raw, 0.02);
    CHECK(in.down && in.x == 10);
    CHECK(g.extra()[0].id == 2 && g.extra()[0].in.pressed && g.extra()[0].in.x == 400);
    g.move(2, 400, 260);
    frame(g, raw, 0.04);
    CHECK(!g.extra()[0].in.pressed && g.extra()[0].in.down && g.extra()[0].in.y == 260);
    g.up(2, 400, 260, false);
    frame(g, raw, 0.06);
    CHECK(g.extra()[0].in.released && !g.extra()[0].in.down);
    frame(g, raw, 0.08);
    CHECK(g.extra()[0].id == -1);
  }
  {  // moves between two frames are not lost: it presses where it landed, and lifts where it was last
    TouchGesture g;
    Input raw;
    g.down(1, 10, 10, 1, Area::Control, -1, 0);
    frame(g, raw, 0);
    g.down(2, 400, 300, 1, Area::Control, -1, 0.01);
    g.move(2, 420, 310);
    frame(g, raw, 0.02);
    CHECK(g.extra()[0].in.pressed && g.extra()[0].in.x == 400 && g.extra()[0].in.y == 300);
    frame(g, raw, 0.04);
    CHECK(g.extra()[0].in.down && g.extra()[0].in.x == 420 && g.extra()[0].in.y == 310);
    g.move(2, 440, 320);
    g.up(2, 450, 330, false);
    frame(g, raw, 0.06);
    CHECK(g.extra()[0].in.released && g.extra()[0].in.x == 450 && g.extra()[0].in.y == 330);
  }
  std::printf("touch gestures: ok\n");
  return 0;
}
