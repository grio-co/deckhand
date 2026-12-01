#!/bin/sh
# Headless check of shaped, multi-window skins on a virtual display (Xvfb): no sound, no real desktop, no GPU.
# It loads the repository's `skull` skin (one transparent, shaped window per skin window) and checks, per phase:
#   A  with a compositing manager (platform/linux/tests/mini-compositor.c, started here): windows are ARGB (X depth 32, GL alpha
#      bits 8), borderless, there are as many as the skin shows, their sizes keep the skin's aspect ratios, a click on a
#      transparent pixel reaches the window behind (X input shape), a drag from a skin drag region moves the window;
#   B  without a compositor: transparency is not announced and the windows are cut out with the X shape extension (bounding
#      shape; they still have an alpha channel, the shape is made from it), click-through still works;
#   C  restarts find the windows where the run before left them (positions are remembered by the core).
# It also writes screenshots of every window (checkerboard behind transparency) and of the desktop into OUT_DIR for a person to
# look at. The shell prints WINDOW / WINDOWS-TEST lines when DECKHAND_TEST_WINDOWS=<dir> is set (skin_windows.cpp).
# Usage: platform/linux/tests/windows-check.sh BUILD_DIR OUT_DIR   (needs xvfb-run, xdotool, xwininfo, xprop, ImageMagick `import`, cc)
set -eu

if [ "${1:-}" = "--phase" ]; then   # inner mode: runs inside one Xvfb session
  NAME=$2; COMP=$3; BUILD=$4; OUT=$5; HOLD=$6
  D="$OUT/$NAME"
  mkdir -p "$D"
  cpid=
  if [ "$COMP" = 1 ]; then "$OUT/mini-compositor" 2a6f97 >"$D/compositor.log" 2>&1 & cpid=$!; sleep 2; fi
  DECKHAND_TEST_WINDOWS="$D" DECKHAND_TEST_HOLD="$HOLD" "$BUILD/deckhand" 2>"$D/log.txt" &
  pid=$!
  i=0
  while [ $i -lt 300 ] && ! grep -q "WINDOWS-TEST phase=initial" "$D/log.txt" 2>/dev/null; do sleep 0.5; i=$((i + 1)); kill -0 $pid 2>/dev/null || break; done
  grep -q "WINDOWS-TEST phase=initial" "$D/log.txt" || { echo "phase $NAME: no initial dump"; tail -5 "$D/log.txt"; [ -n "$cpid" ] && kill $cpid; exit 1; }
  main=$(grep "WINDOW phase=initial " "$D/log.txt" | grep " name=main " | head -1)
  field() { echo "$1" | tr ' ' '\n' | grep "^$2=" | head -1 | cut -d= -f2; }
  xwin=$(field "$main" xwin); pos=$(field "$main" pos); drag_at=$(field "$main" drag_at); none_at=$(field "$main" none_at)
  px=${pos%,*}; py=${pos#*,}
  # X facts for every window of the skin: depth, decorations, shape
  : >"$D/xinfo.txt"
  [ "$HOLD" -gt 0 ] && for w in $(grep "WINDOW phase=initial " "$D/log.txt" | tr ' ' '\n' | grep '^xwin=' | cut -d= -f2); do
    {
      echo "== $w"
      xwininfo -id "$w" | grep -E "Absolute|Width|Height|Depth|Map State|Window id"
      xprop -id "$w" _MOTIF_WM_HINTS _NET_WM_STATE _NET_WM_WINDOW_TYPE WM_NAME 2>&1
      xwininfo -id "$w" -shape 2>&1 | grep -i -E "shape|rect" | head -3
    } >>"$D/xinfo.txt" 2>&1
  done
  import -window root "$D/desktop-before.png" 2>/dev/null || true
  if [ "$HOLD" -gt 0 ]; then
    # a point on a transparent pixel of the main window: the pointer must be over another window (or the root), not this one
    nx=$((px + ${none_at%,*})); ny=$((py + ${none_at#*,}))
    xdotool mousemove "$nx" "$ny"; sleep 0.5
    under_none=$(xdotool getmouselocation --shell | grep '^WINDOW=' | cut -d= -f2)
    dx=$((px + ${drag_at%,*})); dy=$((py + ${drag_at#*,}))
    xdotool mousemove "$dx" "$dy"; sleep 0.5
    under_drag=$(xdotool getmouselocation --shell | grep '^WINDOW=' | cut -d= -f2)
    echo "pointer_over_transparent=$under_none pointer_over_drag_region=$under_drag main_window=$(printf '%d' "$xwin")" >"$D/pointer.txt"
    # drag the main window by a skin drag region: press, five moves, release
    xdotool mousedown 1; sleep 0.3
    for s in 1 2 3 4 5; do xdotool mousemove_relative -- 12 8; sleep 0.15; done
    xdotool mouseup 1; sleep 1
    import -window root "$D/desktop-after.png" 2>/dev/null || true
  fi
  i=0
  while kill -0 $pid 2>/dev/null && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
  kill -0 $pid 2>/dev/null && { kill -TERM $pid; echo "phase $NAME: shell did not finish"; }
  [ -n "$cpid" ] && kill $cpid
  exit 0
fi

BUILD=${1:?build dir}
OUT=${2:?output dir}
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
rm -rf "$OUT/data" "$OUT/A" "$OUT/B" "$OUT/C"
export LIBGL_ALWAYS_SOFTWARE=1 LANG=C.UTF-8 XDG_DATA_HOME="$OUT/data" DECKHAND_LOG=warn DECKHAND_ENGINE_PROCESS=inprocess
: > "$OUT/empty-alsa.conf"
export ALSA_CONFIG_PATH="$OUT/empty-alsa.conf" PULSE_SERVER=unix:/nonexistent/dh-pulse
SCREEN="-screen 0 2400x1600x24"
fail=0
bad() { echo "FAIL: $*"; fail=1; }
cc "$HERE/mini-compositor.c" -o "$OUT/mini-compositor" -lX11 -l:libXrender.so.1 -l:libXcomposite.so.1

echo "== choose the skull skin (settings are read at start-up)"
DATA="$XDG_DATA_HOME/DeckHand"
xvfb-run -a -s "$SCREEN" sh -c '
  "$1/deckhand" >/dev/null 2>&1 &
  pid=$!
  i=0; while [ $i -lt 100 ] && ! [ -f "$2/api-admin-token.txt" ]; do sleep 0.3; i=$((i+1)); done
  sleep 1.5
  tok=$(cat "$2/api-admin-token.txt")
  curl -s -m 3 -X PUT -H "Authorization: Bearer $tok" -d "{\"value\":\"skull\"}" "http://127.0.0.1:7373/v1/settings/ui.skin" >/dev/null
  sleep 1
  kill -TERM $pid; wait $pid || true' sh "$BUILD" "$DATA"

echo "== phase A: with a compositing manager"
xvfb-run -a -s "$SCREEN" "$0" --phase A 1 "$BUILD" "$OUT" 14
echo "== phase B: no compositing manager"
xvfb-run -a -s "$SCREEN" "$0" --phase B 0 "$BUILD" "$OUT" 14
echo "== phase C: restart, windows where phase A left them"
xvfb-run -a -s "$SCREEN" "$0" --phase C 1 "$BUILD" "$OUT" 0

line() { grep "$2" "$OUT/$1/log.txt" | grep "phase=$3 " ; }
f() { echo "$1" | tr ' ' '\n' | grep "^$2=" | head -1 | cut -d= -f2; }
for p in A B; do
  echo "-- $p"
  grep -h "WINDOWS-TEST\|DeckHand windows" "$OUT/$p/log.txt" | sed 's/^/   /'
  grep -h "WINDOW phase=initial" "$OUT/$p/log.txt" | sed 's/^/   /' | cut -c1-260
done
for p in A B C; do
  n=$(grep "WINDOWS-TEST phase=initial" "$OUT/$p/log.txt" | sed 's/.* count=\([0-9]*\).*/\1/')
  [ "${n:-0}" -ge 2 ] || bad "phase $p: expected at least 2 skin windows (main and browser), got ${n:-0}"
done
# per window facts
for p in A B; do
  grep "WINDOW phase=initial" "$OUT/$p/log.txt" | while read -r l; do
    name=$(f "$l" name); size=$(f "$l" size); w=${size%x*}; h=${size#*x}
    case $name in
      main) want="1100 1440" ;; browser) want="800 470" ;; *) want= ;;
    esac
    if [ -n "$want" ]; then
      set -- $want
      ok=$(awk -v w="$w" -v h="$h" -v ww="$1" -v wh="$2" 'BEGIN { r = (w / h) / (ww / wh); print (r > 0.98 && r < 1.02) ? 1 : 0 }')
      [ "$ok" = 1 ] || echo "FAIL: phase $p window $name is ${size}, aspect differs from the skin's ${1}x${2}"
    fi
    [ "$(f "$l" borderless)" = 1 ] || echo "FAIL: phase $p window $name is not borderless"
  done | tee "$OUT/$p/facts.txt"
  grep -q FAIL "$OUT/$p/facts.txt" && fail=1
done
# A: ARGB. B: opaque and cut out.
grep -q "transparent=1" "$OUT/A/log.txt" || bad "phase A: transparency not announced although a compositor runs"
grep "WINDOW phase=initial" "$OUT/A/log.txt" | grep -q "alpha_bits=8" || bad "phase A: no GL alpha channel"
grep -q "Depth: 32" "$OUT/A/xinfo.txt" || bad "phase A: no window has the 32-bit X visual"
grep -q "shape=input" "$OUT/A/log.txt" || bad "phase A: no input shape (click-through) was set"
grep -q "transparent=0" "$OUT/B/log.txt" || bad "phase B: transparency announced without a compositor"
grep -q "shape=input+bounding" "$OUT/B/log.txt" || bad "phase B: the window was not cut out with the bounding shape"
grep "WINDOW phase=initial" "$OUT/A/log.txt" | grep " name=main " | grep -q "clear_px=0 " && bad "phase A: the main window has no transparent pixel"
for p in A B; do
  cat "$OUT/$p/pointer.txt"
  m=$(sed 's/.*main_window=\([0-9]*\).*/\1/' "$OUT/$p/pointer.txt")
  over_none=$(sed 's/.*pointer_over_transparent=\([0-9]*\).*/\1/' "$OUT/$p/pointer.txt")
  over_drag=$(sed 's/.*pointer_over_drag_region=\([0-9]*\).*/\1/' "$OUT/$p/pointer.txt")
  [ "$over_drag" = "$m" ] || bad "phase $p: the pointer over a drag region is not over the main window"
  [ "$over_none" != "$m" ] || bad "phase $p: a click on a transparent pixel would not fall through"
  # the drag moved the main window
  a=$(grep "WINDOW phase=initial" "$OUT/$p/log.txt" | grep " name=main " | head -1); b=$(grep "WINDOW phase=final" "$OUT/$p/log.txt" | grep " name=main " | head -1)
  pa=$(f "$a" pos); pb=$(f "$b" pos)
  echo "   phase $p: main window moved $pa -> $pb by dragging"
  [ "$pa" != "$pb" ] || bad "phase $p: dragging did not move the main window"
done
# positions are remembered: every phase starts where the one before left the main window (and the browser)
prev=A
for p in B C; do
  for n in main browser; do
    pa=$(f "$(grep "WINDOW phase=final" "$OUT/$prev/log.txt" | grep " name=$n " | head -1)" pos)
    pc=$(f "$(grep "WINDOW phase=initial" "$OUT/$p/log.txt" | grep " name=$n " | head -1)" pos)
    echo "   $n window: left at $pa in phase $prev, restarted at $pc in phase $p"
    [ "$pa" = "$pc" ] || bad "the $n window position is not remembered ($pa then $pc)"
  done
  prev=$p
  [ "$p" = B ] || break
done
echo "screenshots: $OUT/{A,B,C}/*.png (per window, checkerboard behind transparency) and desktop-*.png (what the X server shows)"
[ "$fail" = 0 ] && echo "windows check ok" || { echo "windows check FAILED"; exit 1; }
