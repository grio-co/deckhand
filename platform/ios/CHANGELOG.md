# iOS changelog
## Unreleased
- Merged main (pull requests 16 and 19 to 21); links `dh_power`. The screen is not yet kept awake while a deck plays.
- Merged main (pull requests 10, 13 and 14): library backups, Traktor and Serato import, stem model changes. `DECKHAND_JOBS` limits the core build's parallel jobs.
- Merged claude/preview-column: pad modes and the Pads panel, cover art on the jog wheel, the Preview column, cue numbering order, scroll-speed lock, Settings tabs, AutoDJ and AI settings (keys in the Keychain), automatic stem separation and metadata fill, Missing files, copying files that are not on this device.
- Touch menus: hold a track or playlist still and lift for its menu; the Menu button, then a tap, opens the menu of a pad, waveform or knob. Menu rows are taller and a long menu uses columns. Pads, Pad mode and Menu are in the phone layouts; further fingers also play beat-jump and sampler pads.
- iPad trackpad: secondary click opens menus, hovering shows tips (fingers never do). A Paste button above the keyboard. Copies of files that are not on this device go to Documents/Local.
- Audio session is play-and-record; external-display video output; OpenSSL (API, metadata, sync encryption); one app window; the core is closed on quit.
- Files: "Add files", blocking choosers for the core's "Choose..." buttons, saved folder access, export targets, "Open in DeckHand", audio drop.
- Touch parity: gestures, multi-touch, trackpad scroll and pinch, tap counts; phone and portrait-iPad layouts in the default skin; the native Bluetooth overlay is replaced by the core's Settings button; 48 kHz preferred; simulator builds are signed and warning-free.
- Parity merge: dh_stems linked, keymaps + stem-models bundled, hardware keyboard shortcuts (dh_app_key_event), mic usage string, parity status in docs/IOS.md
- App icon asset catalog; link vendored SQLCipher (dh_sqlcipher) instead of system sqlite; merged origin/main
- Merged skin-driven core: DECKHAND_WITH_API=OFF, new libs linked, skins/lang bundled (controllers were not being bundled before); Bluetooth buttons moved bottom-left
- Bluetooth: native MIDI pairing sheet and audio route picker overlay; AirPlay allowed in the audio session
- Swift/UIKit shell: Metal draw-list renderer, CoreText rasteriser, multi-touch, keyboard, safe areas.
- AVAudioSession, CoreMIDI, document picker + bookmarks, background audio.
- XcodeGen project + `build.sh`; stub core to prove the shell until `capi.h` lands.
- Merged capi.h; real core linked for sim/device slices via CMake toolchain flags; removed stub and shell MIDI (core owns CoreMIDI); atlas region uploads, key events, text weight.
- Verified real core in the simulator: UI, import, load, playback. DEBUG-only DECKHAND_OPEN test hook.
- Device build signs via automatic provisioning with the Apple Development identity (needs DEVELOPMENT_TEAM).
