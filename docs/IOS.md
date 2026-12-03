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
- `AudioSessionManager.swift`: `.playback`, 5 ms preferred buffer, interruption resume, route changes; requests 4 output
  channels when the route offers them and reports and calls `dh_app_audio_route` so the core reopens its output.
- MIDI: the core opens CoreMIDI itself (`platform/apple/midi_apple.cpp`); the shell does nothing. Bluetooth: `BluetoothControls.swift` overlays two native buttons (bottom left): Bluetooth MIDI pairing (`CABTMIDICentralViewController`; paired BLE controllers then appear to the core's CoreMIDI like USB ones) and `AVRoutePickerView` for Bluetooth/AirPlay audio output. The `.playback` session allows A2DP and AirPlay; route changes reopen the core's output. Verified: both buttons render and the pairing sheet opens in the simulator (which has no Bluetooth hardware). Bluetooth audio latency makes it unsuitable for cueing (the core does not compensate). Unverified: actual BLE pairing, Bluetooth audio, latency over A2DP.
- `FileAccess.swift`: document picker (audio + folders) with security-scoped bookmarks persisted and restored; Documents folder
  exposed in Files (`UIFileSharingEnabled`, `LSSupportsOpeningDocumentsInPlace`). Background audio via `UIBackgroundModes: audio`.
- `CoreBridge.swift` is the only file touching the C API.

## Differs from macOS
Touch not mouse; no windowing or menus; scene lifecycle (required by the current SDK); security-scoped file access; audio
session instead of device enumeration (routes follow the OS); no separate engine process (iOS forbids helper processes).
DRM-protected streaming tracks cannot be read (apps do not expose them as files). 

## Status
The stub core is gone; the real core is linked (`scripts/build-core.sh`: CMake with `-DDECKHAND_WITH_SQLCIPHER=OFF`, `CMAKE_C_FLAGS=-x objective-c` for miniaudio, static libs, no CMake edits). Verified in the iPhone simulator with the real core: launches, core UI renders, a generated 20 s WAV (copied into the app's Documents; opened via `SIMCTL_CHILD_DECKHAND_OPEN=<path>`, a DEBUG-only hook) is imported, loaded on deck A, plays (position advancing, BPM 120 detected, master meter moving). Earlier verification with the stub: rendering, text incl. CJK/Cyrillic/Arabic, touch
buttons, drag slider, keyboard text entry; device-slice compile (unsigned). Not verified: real core, audio output, MIDI,
document picker, signing/install on a physical device, iPad layout, Bluetooth MIDI.

## Asks to the Mac session
Sent: (1) the contract I stubbed (see `platform/ios/Stub/deckhand_capi_stub.h`) so `capi.h` can match; (2) touch-first layout
variant / hit-target sizing, (3) safe-area insets in the display call, (4) audio route call (channel count, master/cue pairs) and
a way to hand the core an audio device config instead of miniaudio opening one itself (CoreAudio on iOS needs the session set first).

## Known gaps
- Core layout is desktop-only: in portrait the right side is cut off (safe-area and `touch` are ignored by the core for now). Pointer, text and keyboard paths work.
- The simulator reports its output at 8 kHz / 2 ch; audible output was not checked (meters and transport only). Real route/4-channel behaviour needs a device and the controller.
- Not verified: document picker, MIDI/DDJ-FLX4, background audio, device signing, iPad.
- Device build verified to build and sign with the Apple Development identity (automatic provisioning, `-allowProvisioningUpdates`); not installed or run on a device (the paired iPhone was offline).


## Build notes (core updates)
- Core is configured with `-DDECKHAND_WITH_API=OFF` (no OpenSSL/API server on iOS); the app links skin, services, i18n, analysis, export and broadcast libs.
- `controllers/`, `resources/lang` and `resources/skins` are bundled as folder resources (the core reads them from the bundle root). The real skinned UI now fits portrait with safe areas.
- Not yet wired: `dh_app_modifiers` (needs a hardware keyboard).
- App icon: `platform/ios/Assets.xcassets/AppIcon.appiconset` (copied from `design/icon/ios`; light/dark/tinted), `ASSETCATALOG_COMPILER_APPICON_NAME=AppIcon`.
- SQLite: the core's vendored SQLCipher (CommonCrypto, FTS5) is built for iOS (`dh_sqlcipher`, `-framework Security`); system sqlite is no longer linked. HID is a no-op on iOS.

## Feature parity with macOS (status)
The core is shared, so everything drawn by the core is present on iOS; this lists what is verified vs. not.
- Built into the app and bundled: stems module (`dh_stems`; no ONNX runtime, so separation is unavailable until one is vendored for iOS), keymaps, stem-model manifests, skins, languages, controller maps.
- Same UI as macOS (verified on the iPad simulator 2026-11-26): decks, mixer/EQ, sampler, library, smart playlists, Library tools, Export USB button, MIC/TALK, effects rows.
- Hardware keyboard shortcuts: wired (`dh_app_key_event`, key-up and release-all on focus loss); compiled, not exercised yet.
- Needs touch UI work (core): shortcuts without a keyboard, right-click/hover actions, shift-modifier gestures, drag-drop (use the picker meanwhile), dense toolbars at phone width.
- Cannot work / differs on iOS: separate engine process (iOS runs the engine in-process), HID controllers (`create_hid_io` is null; MIDI over USB/Bluetooth works), API server (OpenSSL off), multi-window/shaped skins (single window), USB export to arbitrary drives (needs a security-scoped folder from the picker; unverified), on-device stem separation (no ONNX).
- Mic channel: `NSMicrophoneUsageDescription` added; the audio session is `.playback`, so live mic input needs a `.playAndRecord` switch (open item; the earlier miniaudio session conflict is why the shell owns the session).
- Verified 2026-11-26 on the iPad Pro 11-inch simulator with the parity core: WAV imported, analysed (120.0 BPM, key 8A), loaded on deck A, played (waveform, jog, master meter moving). Pre-listen shows "needs a headphone output" because the simulator offers a 2-channel route; on a device with a 4-channel interface or Bluetooth headphones the core picks the pair. Hardware-keyboard shortcuts are wired but not exercised (the simulator input tool injects characters, not key presses).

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
