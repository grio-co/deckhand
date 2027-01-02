#!/bin/sh
# Builds DeckHand.app for macOS and signs it. Usage: scripts/build-macos.sh
#
# Signing identity (never ad-hoc): set DECKHAND_SIGN_IDENTITY, or put the identity name on
# the first line of .signing.local in the repository root (that file is not committed).
#
# CI only: DECKHAND_SKIP_SIGN=1 builds the bundle without any signing (no identity needed) and prints
# "UNSIGNED CI BUILD". Without it the script still refuses to build unsigned and never signs ad hoc.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
APP="$BUILD/DeckHand.app"
BUNDLE_ID=${DECKHAND_BUNDLE_ID:-org.deckhand.DeckHand}
VERSION=$(sed -n 's/^project(DeckHand VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")

IDENTITY=${DECKHAND_SIGN_IDENTITY:-}
if [ -z "$IDENTITY" ] && [ -f "$ROOT/.signing.local" ]; then
  IDENTITY=$(sed -n '1p' "$ROOT/.signing.local")
fi
SKIP_SIGN=0
[ "${DECKHAND_SKIP_SIGN:-}" = 1 ] && SKIP_SIGN=1
if [ -z "$IDENTITY" ] && [ "$SKIP_SIGN" = 0 ]; then
  echo "error: no signing identity. Set DECKHAND_SIGN_IDENTITY or create .signing.local" >&2
  exit 1
fi

# The pinned OpenSSL (scripts/openssl.env), built once into a cache by build-openssl.sh.
OSSL=$("$ROOT/scripts/build-openssl.sh")
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT="$OSSL" >/dev/null
# Stop on any compile error: never bundle a stale library.
LOG="$BUILD/build.log"
# Never a bare -j: with make that means unlimited compilers at once, which swamps the machine.
JOBS=${DECKHAND_JOBS:-$(sysctl -n hw.ncpu)}
if ! cmake --build "$BUILD" -j "$JOBS" >"$LOG" 2>&1; then
  grep -E "error|Error " -A3 "$LOG" | head -40 >&2
  echo "error: core build failed (full log: $LOG)" >&2
  exit 1
fi
grep -E "warning: [^i]" "$LOG" || true
[ -f "$BUILD/libdh_app.a" ] || { echo "error: core build failed" >&2; exit 1; }
[ -x "$BUILD/deckhand-engine" ] || { echo "error: engine helper build failed" >&2; exit 1; }

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/controllers"

# shellcheck disable=SC2046
swiftc -O -swift-version 5 \
  -Xcc -fmodule-map-file="$ROOT/platform/macos/DeckHandKit/Sources/CDeckHand/include/module.modulemap" \
  -I "$ROOT/platform/macos/DeckHandKit/Sources/CDeckHand/include" \
  "$ROOT"/platform/macos/DeckHandKit/Sources/DeckHandKit/*.swift "$ROOT"/platform/macos/Shell/main.swift \
  -o "$APP/Contents/MacOS/DeckHand" \
  -L "$BUILD" -ldh_app -ldh_video -ldh_lighting -ldh_plugins -ldh_stems -ldh_sync -ldh_services -ldh_broadcast -ldh_ai -ldh_metadata -ldh_api -ldh_skin -ldh_i18n -ldh_export -ldh_capture -ldh_analysis -ldh_midi -ldh_import \
  -ldh_library -ldh_audio -ldh_gfx -ldh_log -ldh_platform -ldh_power -ldh_miniaudio \
  $(cat "$BUILD/tls_link.txt") $(cat "$BUILD/sqlite_link.txt") -lc++ \
  -framework AppKit -framework Metal -framework MetalKit -framework QuartzCore -framework CoreText \
  -framework CoreMIDI -framework IOKit -framework CoreAudioKit -framework AudioToolbox -framework CoreAudio -framework CoreFoundation -framework Accelerate \
  -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework ImageIO -framework CoreGraphics -framework Foundation -framework Security

cp "$ROOT"/controllers/*.dhmap "$APP/Contents/Resources/controllers/"
cp "$ROOT/platform/macos/DeckHand.icns" "$APP/Contents/Resources/DeckHand.icns"
cp -R "$ROOT/resources/lang" "$ROOT/resources/skins" "$ROOT/resources/keymaps" "$ROOT/resources/stem-models" "$APP/Contents/Resources/"
sed -e "s/@BUNDLE_ID@/$BUNDLE_ID/" -e "s/@VERSION@/$VERSION/g" \
    -e "s/@MIN_OS@/$(sw_vers -productVersion | cut -d. -f1).0/" \
    "$ROOT/platform/macos/Info.plist" > "$APP/Contents/Info.plist"

# The audio engine runs as a helper process beside the app (see ARCHITECTURE.md). It is signed first, with the same
# identity and hardened runtime. Shared memory and Unix sockets between the two processes need no entitlements; the
# only one both binaries carry is audio input (microphone channel), which the hardened runtime requires on whichever
# binary opens the capture device (the helper normally, the app in in-process mode). The device is only ever opened
# after the user picks an input in the settings.
ENTITLEMENTS="$ROOT/platform/macos/DeckHand.entitlements"
# The engine helper and the plug-in probe load third-party Audio Units, so they alone also carry the entitlement that lets
# the hardened runtime load code signed by another team (disable-library-validation); the app itself does not.
HOST_ENTITLEMENTS="$ROOT/platform/macos/DeckHand.plugin-host.entitlements"
cp "$BUILD/deckhand-engine" "$APP/Contents/MacOS/deckhand-engine"
[ -x "$BUILD/deckhand-plugin-probe" ] && cp "$BUILD/deckhand-plugin-probe" "$APP/Contents/MacOS/deckhand-plugin-probe"
if [ "$SKIP_SIGN" = 1 ]; then
  echo "UNSIGNED CI BUILD (DECKHAND_SKIP_SIGN=1): $APP is not signed and must not be shipped"
  exit 0
fi
codesign --force --options runtime --timestamp --entitlements "$HOST_ENTITLEMENTS" --identifier "$BUNDLE_ID.engine" --sign "$IDENTITY" "$APP/Contents/MacOS/deckhand-engine"
if [ -f "$APP/Contents/MacOS/deckhand-plugin-probe" ]; then
  codesign --force --options runtime --timestamp --entitlements "$HOST_ENTITLEMENTS" --identifier "$BUNDLE_ID.plugin-probe" --sign "$IDENTITY" "$APP/Contents/MacOS/deckhand-plugin-probe"
fi
codesign --force --options runtime --timestamp --entitlements "$ENTITLEMENTS" --sign "$IDENTITY" "$APP"
codesign --verify --strict "$APP"
codesign --verify --strict "$APP/Contents/MacOS/deckhand-engine"
[ -f "$APP/Contents/MacOS/deckhand-plugin-probe" ] && codesign --verify --strict "$APP/Contents/MacOS/deckhand-plugin-probe"
echo "built and signed: $APP"
