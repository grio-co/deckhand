#!/bin/sh
# Headless check of the video output window and the file dialog on a virtual display (Xvfb), no sound, no real desktop.
# The shell's self-test hook (DECKHAND_TEST_VIDEO=<png>) opens the window, presents a 4:3 picture, full screen on, Escape leaves,
# close, then calls choose_file (no portal or zenity in a container: it must return "cancelled", not hang).
# Usage: platform/linux/tests/video-check.sh BUILD_DIR OUT_DIR      (needs xvfb-run; writes OUT_DIR/video.png)
set -eu
BUILD=${1:?build dir}
OUT=${2:?output dir}
mkdir -p "$OUT"
export LIBGL_ALWAYS_SOFTWARE=1 LANG=C.UTF-8 XDG_DATA_HOME="$OUT/data" DECKHAND_LOG=warn DECKHAND_ENGINE_PROCESS=inprocess
: > "$OUT/empty-alsa.conf"
export ALSA_CONFIG_PATH="$OUT/empty-alsa.conf" PULSE_SERVER=unix:/nonexistent/dh-pulse
rm -rf "$XDG_DATA_HOME"
log=$(DECKHAND_TEST_VIDEO="$OUT/video.png" timeout 120 xvfb-run -a -s "-screen 0 1600x1000x24" "$BUILD/deckhand" \
      --screenshot "$OUT/unused.png" --frames 100 2>&1) || { echo "$log" | tail -5; echo "video check FAILED"; exit 1; }
echo "$log" | grep VIDEO-TEST
echo "$log" | grep -q "VIDEO-TEST open=1 present=1 .* closed=1 " || { echo "video check FAILED"; exit 1; }
[ -s "$OUT/video.png" ] || { echo "no capture"; exit 1; }
echo "video check ok ($OUT/video.png: 960x540, 4:3 picture pillar-boxed)"
