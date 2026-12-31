#!/bin/sh
# Installs the background tagger (docs/TAGGER.md) as a login item on macOS, or removes it.
#   scripts/install-tagger-macos.sh [--data DIR]      sign build/deckhand-tagger, copy it to <data>/bin and start it
#   scripts/install-tagger-macos.sh --uninstall       stop it and remove the login item; settings and results stay
#
# Signing identity (never ad-hoc): DECKHAND_SIGN_IDENTITY, or the first line of .signing.local, as scripts/build-macos.sh.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LABEL=org.deckhand.tagger
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
DATA="$HOME/Library/Application Support/DeckHand"
UNINSTALL=0
while [ $# -gt 0 ]; do
  case "$1" in
    --uninstall) UNINSTALL=1 ;;
    --data) shift; DATA=$1 ;;
    *) echo "usage: $0 [--data DIR] [--uninstall]" >&2; exit 2 ;;
  esac
  shift
done
BIN="$DATA/bin/deckhand-tagger"
DOMAIN="gui/$(id -u)"

# Stop the one that runs now, if any (it is ours: the label is this script's own).
launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true
if [ "$UNINSTALL" = 1 ]; then
  rm -f "$PLIST" "$BIN"
  echo "removed the login item; settings and results stay in $DATA/tagger"
  exit 0
fi

BUILT="$ROOT/build/deckhand-tagger"
[ -x "$BUILT" ] || { echo "error: $BUILT is not built (cmake --build build --target deckhand-tagger)" >&2; exit 1; }
IDENTITY=${DECKHAND_SIGN_IDENTITY:-}
if [ -z "$IDENTITY" ] && [ -f "$ROOT/.signing.local" ]; then
  IDENTITY=$(sed -n '1p' "$ROOT/.signing.local")
fi
[ -n "$IDENTITY" ] || { echo "error: no signing identity. Set DECKHAND_SIGN_IDENTITY or create .signing.local" >&2; exit 1; }

mkdir -p "$DATA/bin" "$HOME/Library/LaunchAgents" "$HOME/Library/Logs/DeckHand"
cp "$BUILT" "$BIN"
# Hardened runtime, a timestamp, no entitlements: it reads files and makes HTTPS requests, nothing more.
codesign --force --options runtime --timestamp --identifier "$LABEL" --sign "$IDENTITY" "$BIN"
codesign --verify --strict "$BIN"

cat >"$PLIST" <<PLIST_END
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>$BIN</string>
    <string>run</string>
    <string>--data</string>
    <string>$DATA</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>ThrottleInterval</key><integer>30</integer>
  <key>ProcessType</key><string>Background</string>
  <key>LowPriorityIO</key><true/>
  <key>Nice</key><integer>10</integer>
  <key>StandardErrorPath</key><string>$HOME/Library/Logs/DeckHand/tagger.log</string>
  <key>StandardOutPath</key><string>$HOME/Library/Logs/DeckHand/tagger.log</string>
</dict>
</plist>
PLIST_END
plutil -lint "$PLIST" >/dev/null
launchctl bootstrap "$DOMAIN" "$PLIST"
echo "installed: $BIN"
echo "login item: $PLIST"
echo "log: $HOME/Library/Logs/DeckHand/tagger.log"
