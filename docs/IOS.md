# DeckHand on iOS

Thin Swift shell (`platform/ios/`) over the shared C++ core. iOS 17+, iPhone and iPad, arm64
(device and simulator). Same contract as the macOS shell: the core owns audio, library, mapping and
draws the whole UI into a draw list; the shell renders it with Metal and supplies platform services.

## Build and run
```bash
platform/ios/build.sh sim run      # xcodegen -> xcodebuild -> install + launch in a booted/first iPhone simulator
DEVELOPMENT_TEAM=<team> platform/ios/build.sh device   # automatic signing with the "Apple Development" identity
```
`SIM_DEVICE=<udid>` picks the simulator; `DEVELOPMENT_TEAM=<id>` is needed for device builds (provisioning profile).
The Xcode project is generated from `platform/ios/project.yml` (needs `brew install xcodegen`); it is not checked in.
`platform/ios/scripts/build-core.sh sim|device` builds the core for iOS via a CMake toolchain invocation (root CMake untouched).

## Design
- `Renderer.swift`: one Metal pipeline (MSL compiled at runtime from a string, so no `.metal` build step). Vertices in
  pixels, RGBA8 colour, 32-bit indices, per-command scissor, alpha-blended. A8 textures are swizzled to white+alpha.
- `TextRasteriser.swift`: CoreText callback: UTF-8 + pixel size -> 8-bit alpha bitmap (all scripts, RTL, font fallback).
- `DeckViewController.swift`: `MTKView` at 60 fps, multi-touch -> pointer down/move/up/cancel (ids 0-9, pixels), safe-area and
  scale passed to the core, keyboard via `UIKeyInput` shown while the core sets `wants_text_input`.
- `AudioSessionManager.swift`: `.playAndRecord` (speaker by default, A2DP and AirPlay allowed), 48 kHz and 5 ms preferred, interruption resume, route changes; requests 4 output
  channels when the route offers them and reports and calls `dh_app_audio_route` so the core reopens its output.
- MIDI: the core opens CoreMIDI itself (`platform/apple/midi_apple.cpp`); the shell does nothing. Bluetooth:
  Settings > Bluetooth MIDI opens `BluetoothControls.swift` (CoreAudioKit's pairing list, with the system audio route
  picker in its bar). Not verified with Bluetooth hardware. Bluetooth audio latency makes it unsuitable for cueing.
- Touch: `src/app/touch_gesture.hpp` turns fingers into the core's pointer and scroll input (swipe, hold-to-drag, pinch,
  two-finger pan, extra fingers on controls). Layouts `phone`, `phone_tall` and `tablet_tall` in the default skin.
- `FileAccess.swift`: document picker with security-scoped bookmarks (restored at launch, before the core is created: it
  reloads the decks of the last run straight away). "Add files" takes tracks and
  folders; the core's "Choose..." buttons wait for the picker in a nested run loop (`CoreBridge.modal` keeps the core from
  being entered again meanwhile). Folders picked this way are the export targets, so a USB stick is picked once through
  "Other folder...". Documents shows in Files (`UIFileSharingEnabled`); "Open in DeckHand" and audio drag and drop are
  supported. Background audio via `UIBackgroundModes: audio`.
- `Haptics.swift`: plays what the core says a finger should feel (`dh_app_take_haptic`, rules in `src/app/haptics.hpp`), once per
  frame. iPads have no haptic hardware. Off with the system's own switch (Settings > Sounds & Haptics > System Haptics).
- Closing: iOS ends an app in the background without calling `applicationWillTerminate` (memory pressure, an update, a
  reinstall from Xcode), so the core's "closed properly" marker (`session.running`) would stay and the next start would
  report a crash. The scene delegate tells the core when the window leaves the screen and comes back
  (`dh_app_set_background`): while it is off the screen and no deck plays, the decks are saved and the marker is off; it
  is back as soon as a deck plays or the window returns. A process ended on screen, or while playing, still counts as
  not closed properly.
- `CoreBridge.swift` is the only file touching the C API.

## Differs from macOS
Touch not mouse; no windowing or menus; scene lifecycle (required by the current SDK); security-scoped file access; audio
session instead of device enumeration (routes follow the OS); no separate engine process (iOS forbids helper processes).
DRM-protected streaming tracks cannot be read (apps do not expose them as files). 

- `VideoOutput.swift`: the core's video output callbacks, drawn full screen on a connected external display (there is no
  video window on the device itself).
- OpenSSL: `build-core.sh` builds the pinned version for the slice (`scripts/build-openssl.sh` with
  `DECKHAND_OPENSSL_IOS=iphonesimulator|iphoneos`). iOS does not list its root certificates, so `src/metadata/https.cpp`
  has the system judge the server's chain. The API listens on the device only unless you change its address.
- Before distributing through App Store Connect, answer its encryption export question (the app now links OpenSSL).

## Status
Builds without warnings and runs on the iPhone and iPad simulators. The gap list against the desktop build is in the root
`TODO.md`. Nothing has been run on a physical device: audio output, the 4-channel route, MIDI controllers, Bluetooth and
multi-touch are unverified there.

## Build notes (core updates)
- Core is configured with `-DDECKHAND_WITH_API=ON` against the pinned OpenSSL (see above); lighting and plug-in hosting are off.
- `controllers/`, `resources/lang` and `resources/skins` are bundled as folder resources (the core reads them from the bundle root). The real skinned UI now fits portrait with safe areas.
- App icon: `platform/ios/Assets.xcassets/AppIcon.appiconset` (copied from `design/icon/ios`; light/dark/tinted), `ASSETCATALOG_COMPILER_APPICON_NAME=AppIcon`.
- SQLite: the core's vendored SQLCipher (CommonCrypto, FTS5) is built for iOS (`dh_sqlcipher`, `-framework Security`); system sqlite is no longer linked. HID is a no-op on iOS.

## Touch equivalents of desktop input
- Right-click on a track or playlist row: hold it still and lift. Hold and move still drags.
- Right-click on a pad, waveform, knob or fader: tap **Menu** (beside Shift), then the control.
- iPad trackpad: secondary click opens the same menus; a resting pointer shows the tips. Fingers never show tips.
- Menu bar menu: none; the row of buttons stays in the window (the core's `dh_app_set_host_menu` is not called).
- Text fields: a **Paste** button sits above the keyboard.
- On a phone the track list leaves out Preview and STEMS; an upright tablet shows a narrower Preview.

## Parity with claude/preview-column (2026-12-31)
Seen in the Simulator (iPhone 17e and iPad Pro 11-inch, iOS 27.0): track menu by long press, load from it, playback,
detected cues on the pads, a pad's menu through the Menu button, Pads panel (Hot Cue, Pad FX, Sampler), Missing files
list, Preview column (iPad), Settings tabs General / Library / AI, the Paste button.

Built in from the shared core but not exercised on iOS: cover art on the jog wheel, scroll-speed lock, cue numbering
setting, AutoDJ, AI requests and Keychain storage, automatic stem separation, automatic metadata fill, copying files to
the device, Beat Jump tab, further fingers on beat-jump and sampler pads.
Built but not exercised: trackpad secondary click and hover, pasting, the menu in columns (too long for the window).
Not possible: naming tracks by their sound (it runs the `fpcalc` helper). Its switch still shows in Settings.

## Feature parity with macOS (status)
The core is shared, so everything drawn by the core is present on iOS; this lists what is verified vs. not.
- Built into the app and bundled: stems module (`dh_stems`; no ONNX runtime; the built-in graph engine is linked, separation itself not run on iOS), keymaps, stem-model manifests, skins, languages, controller maps.
- Same UI as macOS (verified on the iPad simulator 2026-11-26): decks, mixer/EQ, sampler, library, smart playlists, Library tools, Export USB button, MIC/TALK, effects rows.
- Hardware keyboard shortcuts: wired (`dh_app_key_event`, key-up and release-all on focus loss); compiled, not exercised yet.
- Cannot work / differs on iOS: separate engine process (iOS runs the engine in-process), HID controllers (`create_hid_io` is null; MIDI over USB/Bluetooth works), multi-window/shaped skins (single window), USB export to arbitrary drives (needs a security-scoped folder from the picker; unverified), on-device stem separation (no ONNX).
- Mic channel: the audio session is `.playAndRecord`; the built-in mic opens in the simulator (not listened to).
- Verified 2026-11-26 on the iPad Pro 11-inch simulator with the parity core: WAV imported, analysed (120.0 BPM, key 8A), loaded on deck A, played (waveform, jog, master meter moving). Pre-listen shows "needs a headphone output" because the simulator offers a 2-channel route; on a device with a 4-channel interface or Bluetooth headphones the core picks the pair. Hardware-keyboard shortcuts are wired but not exercised (the simulator input tool injects characters, not key presses).

## 2026-12-31: merge of main (pull requests 10, 13 and 14)
Builds with no warnings; iPhone and iPad simulators launch, and the iPad loads and plays a track. Library backups and the Traktor / Serato import buttons are in Settings > Library; "Import from Traktor" opens the folder picker (no real collection was imported). The Library tools' "Open folder" shows the folder in the Files app and "Source" opens the browser (`dh_platform.open_external`). `DECKHAND_JOBS` limits the parallel jobs of the core build.

## 2026-12-31: merge of main (pull requests 16 and 19 to 21)
`dh_power` is linked. `SleepGuard` does nothing on iOS; the shell turns the idle timer off for as long as the app is on
screen, playing or not, so the screen neither dims nor locks (`dh_app_keep_awake` is not used on iOS).

Notifications: iOS has no way for an app to hold back other apps' banners or to switch a Focus on. The user sets it once:
Settings > Focus > Do Not Disturb (or an own Focus) > Add Schedule > App > DeckHand. It is then on while DeckHand is open.

## 2026-11-27: merge of main (effect chain, plug-ins, stems engine)
Builds and launches on the iPad Pro 11-inch simulator. New link inputs: `dh_plugins` and the Accelerate framework (stems inference uses BLAS and vForce). Audio Unit plug-in hosting and the plug-in probe helper are desktop only on iOS. Not verified: playback after this merge (the library lists the test tracks; load and play were not repeated).

## 2026-11-30: merge of main (video decks, VST3, capture, metadata)
Builds, launches, loads a track on deck A and plays it (waveform, jog, master meter) on the iPad Pro 11-inch simulator. The new platform callbacks (`request_quit`, `choose_file`, the video output window) are nil on iOS, so the core reports video output as not available and has no file "Choose..." button. `dh_api` is linked only for its JSON type; the server stays off. "No audio output" in the status bar was the simulator's audio route being down after a reboot under load; on a normal boot the output opens ("system default, 2 ch", the simulator reports 8 kHz). The core's device-open error now includes miniaudio's result text.

## 2026-12-03: Mac mini (Xcode 27.2, iOS 27.2 simulator)
Clean build from scratch (`platform/ios/build.sh sim`, about 2.5 min; xcodegen, cmake and ninja from Homebrew) succeeds. On the
iPad Pro 13-inch (M5) simulator a generated WAV is imported, analysed (120.0 BPM), loaded on deck A and plays (waveform,
jog, master meter). `dh_api` is now built from `json.cpp` and `fileio.cpp` only on iOS: its TLS and server sources include
OpenSSL headers, which the iOS build used to pick up from Homebrew's openssl@4 by accident. Needed for main's pinned
OpenSSL change (`-DOPENSSL_ROOT`, Apple non-iOS only): a trial merge with that branch builds for the simulator with this fix.
After merging origin/main (background analysis on add, plug-in windows, video decoding) the app builds, analyses a newly
added track in the background, loads and plays it on the same simulator.

Found: the library stores absolute paths, and the app's data container moves when the app is reinstalled (iOS can also
move it on updates), so tracks in Documents show as missing ("File not found: .../Application/<old id>/Documents/...")
after a reinstall. Fixed: the core remembers its data folder in `.data-dir` and, when it starts from a new location,
rewrites track paths under the old one (`Library::relink_prefix`). Verified by reinstalling on the simulator: a track in
Documents stays playable. Tracks that went missing before this fix stay missing (relink them by hand).
