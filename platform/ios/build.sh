#!/bin/bash
# Usage: platform/ios/build.sh [sim|device] [run]
# sim: builds for the iOS Simulator, signed with the Apple Development identity (DECKHAND_SIGN_IDENTITY overrides)
# device: signs with the Apple Development identity from ~/.claude/CLAUDE.md. Requires a provisioning profile
#         (set DEVELOPMENT_TEAM) -- not verifiable without a physical device.
set -euo pipefail
cd "$(dirname "$0")"
mode=${1:-sim}
xcodegen generate --quiet
scripts/build-core.sh $([ "$mode" = sim ] && echo sim || echo device)
OUT="$PWD/build"
if [ "$mode" = sim ]; then
  xcodebuild -project DeckHand.xcodeproj -scheme DeckHand -configuration Debug -sdk iphonesimulator \
    -destination 'generic/platform=iOS Simulator' -derivedDataPath "$OUT" CODE_SIGN_IDENTITY="${DECKHAND_SIGN_IDENTITY:-Apple Development}" CODE_SIGN_STYLE=Manual build
  APP="$OUT/Build/Products/Debug-iphonesimulator/DeckHand.app"
  # Xcode signs Simulator builds ad hoc ("Sign to Run Locally") whatever identity it is given, so sign again:
  # the code inside first, then the bundle, keeping the entitlements Xcode put there.
  ID="${DECKHAND_SIGN_IDENTITY:-Apple Development}"
  find "$APP" -name '*.dylib' -exec codesign --force --sign "$ID" --timestamp=none {} +
  codesign --force --sign "$ID" --timestamp=none --preserve-metadata=entitlements "$APP"
  codesign --verify --strict "$APP"
  signed=$(codesign -dvv "$APP" 2>&1)  # not piped straight into grep: it closes the pipe early and pipefail objects
  grep '^Authority=Apple Development' <<<"$signed" || { echo "error: $APP is not signed with an Apple Development identity" >&2; exit 1; }
  if [ "${2:-}" = run ]; then
    DEV=${SIM_DEVICE:-$(xcrun simctl list devices available | grep -m1 'iPhone' | grep -o '[0-9A-F-]\{36\}')}
    xcrun simctl boot "$DEV" 2>/dev/null || true
    xcrun simctl terminate "$DEV" co.grio.deckhand 2>/dev/null || true
    xcrun simctl install "$DEV" "$APP"
    xcrun simctl launch "$DEV" co.grio.deckhand
  fi
else
  xcodebuild -project DeckHand.xcodeproj -scheme DeckHand -configuration Debug -sdk iphoneos \
    -destination 'generic/platform=iOS' -derivedDataPath "$OUT" \
    CODE_SIGN_IDENTITY="Apple Development" ${DEVELOPMENT_TEAM:+DEVELOPMENT_TEAM=$DEVELOPMENT_TEAM} \
    CODE_SIGN_STYLE=Automatic -allowProvisioningUpdates build
fi
