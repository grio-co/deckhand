# TODO

Living list; milestones match [ROADMAP.md](ROADMAP.md). Tick items as they land and mirror
them in [CHANGELOG.md](CHANGELOG.md).

## Now: first hardware test
- [ ] Run docs/TESTING-FLX4.md on a real DDJ-FLX4; calibrate jog `ticks_per_rev`
- [ ] Confirm master / headphone level knob behaviour and output channel order
- [ ] Read controls' initial positions at connect (needs a documented method)

## Done
- [x] Library search through an FTS5 trigram index (schema 3, triggers keep it current; LIKE scan below 3 characters or without FTS5): 100k tracks ~200 ms -> ~17 ms
- [x] Track table keeps ids and fetches only the visible rows: 100k-track refresh 0.2-0.3 s -> 10-50 ms (tools/bench_library.cpp)
- [x] Repository, CMake skeleton, module layout, licence, schema
- [x] M1 Library storage and read-only importer, `deckhandctl`
- [x] Audio engine (in-process), decoding, waveforms
- [x] Generic controller mappings + DDJ-FLX4 mapping (untested on hardware)
- [x] macOS shell, core-drawn UI, signed app bundle, portable mode
- [x] Playlist editing, column sorting, tag editing (API), relinking (library), play history
- [x] Analysis: variable tempo, downbeat, key, loudness / auto-gain
- [x] Key lock, key shift, quantise, slip, reverse; effect slots, colour effects, sampler (engine)
- [x] Recording to WAV
- [x] REST + WebSocket API: tokens, scopes, TLS, scheduled commands, live events
- [x] Language packs (en, de, fr, es, ja) and runtime switching
- [x] Skin format: parser, validator, layout solver, default and example skins
- [x] USB export writer and read-back parser (offline-verified only)
- [x] Streaming: now-playing files, browser overlay, OBS WebSocket client and rules (mock-tested only)
- [x] Controllers: pad modes, modifiers, soft takeover, actions for every engine function, learn (library)
- [x] Effect slot controls on the deck panels
- [x] UI drawn from skins (default two- and four-deck layouts, example skin), live skin chooser
- [x] Settings, sampler, MIDI learn and track details panels; key shift, reverse, tempo fader
- [x] Sample-accurate scheduled commands (clock, deck position, beat) through the API
- [x] DDJ-FLX4 mapping completed from the published MIDI list (untested on hardware)
- [x] OpenAPI document
- [x] Engine in its own process on macOS: audio, recording and controllers survive a UI crash;
      the UI re-attaches
- [x] Library sync through any replicated folder or USB stick (no server)
- [x] Windows port: Win32 + Direct3D 11 shell, DirectWrite text, Media Foundation decoder, WinMM
      MIDI, Windows IPC layer (cross-compiled; tests pass under Wine; not yet run on Windows)
- [x] Linux on the current tree with the engine helper, audio fallback and a portable tarball
- [x] macOS: Bluetooth MIDI pairing window, sync settings, skin images and rotation
- [x] Linux port: build, FFmpeg decoder, ALSA MIDI, SDL3 + OpenGL shell (container-tested only)
- [x] Controllers: effect unit assignment, master cue, learn choices by name

## Next
- [x] Soak instrumentation: xrun and late-callback counters, callback timing, engine memory and uptime in the engine
      snapshot, `GET /v1/engine/health`, a minute summary in the engine log
- [ ] 2-hour gig soak on the real interface: poll `GET /v1/engine/health`, expect 0 xruns, 0 late callbacks and flat
      `engine_rss_bytes` (xruns are inferred from callback timing; CoreAudio's own overload reports are not read)
- [x] Embedding (docs/EMBEDDING.md): input, audio through the engine, Pop Out, start/stop tested inside Rig with a
      DDJ-FLX4 attached (mouse and keyboard driven; audio checked by meters and engine health, not by ear)
- [ ] Embedding: listen to the audio inside Rig; trackpad pinch; install the updated Rig build
- [x] Controls light up on use: confirmed by the owner on a physical DDJ-FLX4 (stand-alone app)
- [ ] Linux: test on a real machine (audio, MIDI, Wayland, GPU drivers)
- [ ] Windows on the real PC: WASAPI audio (incl. the Remote Desktop device), MIDI, HID, sleep/resume,
      DPI change while running; run the manual list in docs/SHELL-WINDOWS.md (dialogs, video window, shortcuts, single instance)
- [x] Sync: passphrase encryption, tombstone clean-up (long-deleted details dropped at compaction)
- [x] Sync: encrypted sync checked between a Mac and a Windows PC with test data (docs/SYNC.md)
- [ ] Sync: passphrase encryption on iOS (no OpenSSL there);
      removing tombstones altogether needs per-device acknowledgements
- [x] Sync grid locks, smart playlists and the browser settings
- [x] Reorder columns by dragging headers; pinch zoom on the waveform (macOS; not yet tried on a trackpad)
- [x] Preview fades out when another replaces it; tests for the USB export glue
- [ ] Preparation follow-ups: try pinch zoom on a real Linux touchpad (Wayland may report scale cumulatively) and a Windows touchpad
- [ ] Bluetooth MIDI pairing: try with a real device
- [ ] Skins: port shaped and multi-window skins to the Windows shell (docs/SHELL-WINDOWS.md); Linux has them
      under X11 (container-checked only; Wayland single-window; manual list in docs/LINUX.md);
      drag tracks between windows; Window menu and shortcuts are untested; the `skull` skin exists (try it on
      screen; default scale and module positions need a look; loop teeth need loop in/out bindings)
- [ ] Microphone: try a real input device (macOS permission prompt from the helper process is untested)
- [ ] HID: try a real HID controller; Windows HID code is compile-checked only; no HID mappings shipped yet
- [ ] Listening test of key lock on real mixes; transient handling if needed
- [ ] Test against a real OBS
- [x] USB export readers fuzzed (`tests/fuzz`, standalone driver with ASan + UBSan on macOS; ctest runs a
      short pass everywhere); hangs, unbounded allocations and quadratic work on hostile sticks fixed
- [x] USB export fuzzing, coverage-guided: libFuzzer targets (`DECKHAND_FUZZ=ON`) on Linux x86-64, 2 hours each,
      no findings (pdb 780 000 runs, whole stick 114 000, the others 15 to 200 million)
- [ ] Two-hour soak on a real sound card (docs/hardware/SOAK.md); so far only short silent runs on the null device
- [ ] USB export: run `deckhandctl compare-export` against a reference stick (docs/EXPORT.md says how to make one),
      then the player test (docs/hardware/CDJ-TEST-SHEET.md); 11 format details are still undocumented guesses
- [ ] Vendored dependencies for portable builds; CI does not yet run the shell screenshot checks
- [ ] iOS app: feature parity with the desktop build (owner, 2026-11-26); see "iOS and iPadOS parity" below (every gap there is closed or marked blocked; not yet run on a device)

## iOS and iPadOS parity (gaps against the desktop build, listed 2026-12-27)
Already there: the shared core UI and features in iPad landscape, the app icon, bundled skins / languages / controller
maps / keymaps / stem manifests, CoreMIDI controllers, Bluetooth MIDI pairing, AirPlay / Bluetooth audio routes.

Layout and touch
- [x] iPhone layouts (portrait and landscape): the desktop skin is scaled down until decks collapse and labels truncate
- [x] iPad portrait layout: deck buttons and library toolbar truncate to "..."
- [x] Double tap (double click: load a track, reset a knob, edit a cue); the shell always sends single clicks (unit test only)
- [x] Swipe to scroll the library, tree and panel lists; press and hold, then drag, to move tracks
- [x] Pinch to zoom the waveform; two-finger pan to scroll (unit test only)
- [x] Multi-touch: two controls at once (crossfader and a knob); the core follows one pointer (unit test only)
- [x] iPad trackpad / mouse (hover, scroll wheel) and hardware keyboard modifiers (compiled; not exercised)
- [x] Shortcuts with no touch equivalent (shift-click to stop a sampler slot, multi-select): a Shift button on the touch layouts
- [x] Bluetooth buttons are native overlays on top of the status bar: use the core's own settings button

Files
- [x] Folder and file choosers (sync folder, relink, video source, export "Other folder..."): a folder export tried in the simulator
- [x] Export to a USB stick through the Files picker (tried with a folder on the device; no real stick)
- [x] "Add files" through the Files picker, "Open in DeckHand" from other apps, drag and drop from Files (the last two not exercised)

Audio, video, system
- [x] Microphone / talk-over and audio capture (the built-in mic opens in the simulator; not listened to)
- [x] Keep a recording safe in the background (the audio background mode keeps the engine running; the core is closed properly on quit; not exercised on a device)
- [x] Video output on an external display (not tried: no external display here)
- [x] Stem model download (NSURLSession; no model downloaded on iOS yet)
- [x] OpenSSL for iOS: API / remote control server (answers in the simulator), metadata lookup and sync encryption (built; not exercised on iOS)

Blocked or not possible on iOS
- Lighting (Art-Net / sACN): needs Apple's multicast networking entitlement, requested by the account owner
- Audio Unit / VST3 plug-ins: iOS only hosts AUv3 app extensions, a different host; VST3 cannot be loaded
- HID controllers: iOS has no IOHID access (MIDI controllers work)
- Separate audio engine process: iOS does not allow helper processes
- Importing another app's installed library: its database is in that app's own sandbox; the desktop build looks for it
  at a fixed path, which does not exist on iOS

## Target feature set (owner's list, 2026-11-26: parity with the leading club-standard prep and
## performance software, and more). `[x]` exists, `[~]` partly or in progress, `[ ]` not started.

Library and discovery
- [x] Analysis: BPM, variable beat grid, key, loudness, three-band waveforms
- [~] Background analysis and cue suggestions as soon as a track is added (owner, 2026-12-01; synthetic tests only; suggested cues seen on screen)
- [x] First-sound load cue (user's main cue remembered), grid drift fix, downbeat tests (synthetic audio only)
- [~] Phrase analysis shown on the waveform (tuned on synthetic tracks; not checked against real music)
- [~] Tempo metrical level chosen from the onset pattern (synthetic patterns only; thresholds untuned on real music)
- [~] Vocal regions on the main and overview waveforms from cached stems (synthetic tests only; unseen)
- [~] Cue suggestions from phrases and the user's habits (free slots only, undoable; unseen)
- [~] Track suggestions from the library by tempo, key, genre, energy and play history (unseen on screen)
- [~] Two-player audition for set preparation: preparation mode on decks 3/4, headphones only (unheard)
- [~] Browser: column view, filters, smart playlists, layout presets, a second pane, recursive folder
      view, relocation of missing files (panels seen on screen 2026-12-26; not exercised with a large library)
- [~] Shared (collaborative) playlists through the sync folder (API and panel; untried with a real replicated folder)
- [x] Metadata safety: edit history, undo, restorable trash (API, CLI, panels)
- [x] Library import/export through the common DJ library XML and M3U8 (untested against other applications' files)
- [ ] Streaming services and promo pools: each needs a partner agreement and account; pick services
      with the owner before any work
- [x] USB export for club players (offline-verified; hardware test pending)
- [x] Export compatibility check and on-stick 24-bit conversion (rule table unverified against hardware; report panel unseen)
- [~] Backup, verify and restore of an exported device library (API and CLI; untested on a real stick); SD card export

Performance
- [x] Four decks, beat sync, key shift/lock, quantise, slip, loops, sampler, effect slots, colour effects
- [~] Key sync and 16 hot cue slots (unheard, unseen; USB export writes the first eight cues and reports the rest)
- [~] Stems: offline separation with a disk cache (in progress); then per-deck stem playback,
      mute/solo/FX per stem, stem pads on controllers
- [~] Linked mix points between tracks, used by automix and suggestions (unseen, unheard; synced between devices)
- [~] Sampler: 16 slots, 8-pattern step sequencer, sample scratch, loop slicing (unheard; steps can play slices)
- [~] More effects: Tape Echo, Beat Reverb, Tape Stop, Riser (build-up/release), Band Kill (isolator), Reverser, Auto Pan, Sweep, Layer Freeze (all unheard)
- [ ] Timecode vinyl control (DVS): needs an audio interface with phono inputs to test
- [x] MIDI learn, custom mappings (`.dhmap`), master output from the computer
- [~] Custom keyboard shortcuts: keymap, defaults, panel (panel seen; keys not exercised by hand; Windows keymap code never run)

Visuals, lighting, recording
- [~] Video decks: clips and stills follow the decks, four-layer mixer, macOS output window and panel (unseen;
      only generated test movies decoded; Windows decoder and window never run; no camera input; rotation honoured,
      direction on Windows unverified)
- [~] Lighting: DMX output (Art-Net / sACN / serial) driven by beats and phrases (off by default; no real fixture or node tried)
- [x] Mix recording
- [~] Record from an analogue input (vinyl) with track splitting; export an edited track (synthetic audio and a fake
      input only; never tried with a real input or record)

Sync
- [x] Library sync through any replicated folder, passphrase-encrypted
- [~] Sync the audio files themselves (optional, per playlist) and analysis data (macOS test data
      only; grid, key, tempo and gain travel with the track, not the analysis bundle; unused stored
      audio is removed after a grace period, judged by the devices' clocks)
- [ ] Loading from cloud storage directly on club players is a closed vendor service: not possible
      clean-room; the answer here is fast, verified USB/SD export

Gaps in the incumbent that DeckHand should close (owner's list, 2026-11-26)
- [~] Pre-analysed stems: built-in inference engine (no outside runtime) runs the two Demucs models
      offline, verified numerically against a reference on synthetic audio (nobody has listened yet);
      cache, queue, installer and catalogue exist; no model ships (user installs from the authors'
      host). Stem playback on the decks with per-stem mute/solo/level/effects exists (unheard;
      42 MB of memory per minute per deck). The RoFormer vocal model and the RoFormer + Demucs recipe run (slower than
      real time; unheard). A stems pad mode for
      controllers and stems on the USB stick exist (untested on hardware)
      Queueing a track in the running app is checked end to end (one synthetic track, silent output; it used to hang)
- [~] Fluid beat grid: drifting tempo, live drummers and tempo jumps become as many sections as
      needed (within ~10 ms on synthetic tests); untested on real recordings
- [x] Cues follow the grid (API and confirm dialog; dialog unseen)
- [x] Remove analysis selectively across many tracks (API and CLI)
- [~] Automix and play queue with per-track points and "play next" (simulation-tested; never heard;
      untested with the separate engine process)
- [~] AutoDJ: playlists generated from the analysis, a transition chosen per pair of tracks (incl. the new filter
      transition), on-screen controls lit as automix operates them, an action log, and an optional AI agent per deck
      (Claude, OpenAI, Gemini, OpenAI-compatible; keys in the Keychain). Simulation-tested with fake agents; never heard,
      no real AI service called, panel and settings unseen
- [x] Duplicate finder with merge (panel, API, CLI)
- [~] Opt-in metadata fill from an open music database (album, year, genre; never tried against the real
      service; that database has no key data, so key stays with local analysis)
- [~] Effect chains per deck/master/mic/sampler/stem bus with a chain editor and Audio Unit
      plug-ins on macOS, and VST3 plug-ins (unseen, unheard; only Apple's built-in units and test
      modules loaded so far; plug-in windows on macOS never seen on screen; VST3 on Windows/Linux compiled only;
      programs and preset files untried with a real plug-in)
- [~] Any controller: open `.dhmap` mappings and learn exist; ship mappings for common controllers
      from other makers (each untested until someone has the hardware)
- [x] No paid tiers: recording, two-player preparation, filters and sync are in the one free build
- [x] Sync through any replicated folder, not tied to one cloud provider

Beyond the list
- [x] Skins with shaped, floating windows; REST + WebSocket API; engine in its own process;
      OBS integration; portable mode; no account, no subscription

## Known limits of the current build
- A plug-in's first load holds chain edits for up to 8 s while it is test-loaded.
- If the engine helper misses its start-up limit (60 s), the app falls back to in-process audio
  and the late helper exits by itself; the wait shows only in the status line and the log.
- No mappings for other makers' controllers yet (each needs the maker's MIDI document).
- The quit-while-recording guard is uncompiled on Windows and Linux; language-pack strings added
  since 26 Nov are unreviewed machine translations.
- The single-instance lock and the shell messages are compile-checked only on Windows; the Swift
  shell change has not been run.
- Tracks are decoded fully into memory unless `audio.track_storage` is `disk` (off by default; unheard; Windows and
  Linux paths compiled only; the UI process still keeps one decoded copy per loaded deck; a seek to a cold spot
  plays a few milliseconds of silence).
- A silent file that yields no grid is re-queued for background analysis at each start.
- Analysis can split a steady track at a long breakdown; such splits are merged when the tempo agrees.
- HID controllers and MIDI learn are not supported yet.
- The database library is vendored and statically linked; the app still links the host's Homebrew OpenSSL (API server, sync), so it runs on this macOS version and newer.
