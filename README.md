# DeckHand

<img src="design/icon/deckhand-icon-512.png" width="128" alt="DeckHand icon">

[![CI](https://github.com/grio-co/deckhand/actions/workflows/ci.yml/badge.svg)](https://github.com/grio-co/deckhand/actions/workflows/ci.yml)

A stable, skinnable, cross-platform DJ application with CDJ-compatible USB export and a
full control API.

> **Status: working pre-alpha on macOS.** Decks, mixer, effects, library, USB export, API and
> recording work and are covered by automated tests. It has not yet been tested with controller
> hardware or on a club player. See [ROADMAP.md](ROADMAP.md) and [TODO.md](TODO.md).

## What works today (macOS)
- Library: DeckHand's own SQLite library; read-only import from another DJ library (tracks,
  playlists, hot cues, beat grids); drag and drop; search; sort by column; playlists and folders
  (create, rename, delete, reorder); play history per session.
- Preparation: beat-grid editing with a headphone metronome, memory cues, saved loops, named
  and coloured hot cues, waveform zoom, headphone pre-listen, smart playlists, configurable
  browser columns.
- Analysis: tempo with variable-tempo grids, downbeat, musical key and loudness (auto-gain), run
  once per track on first load; grids follow drifting tempo; tracks load at the first sound or
  your own main cue.
- Metadata safety: per-field edit history with undo, imports that leave hand-edited fields alone,
  a 30-day trash for deleted tracks (API and command line for now). Audio files are never written.
- Moving in and out: whole-library import/export as DJ library XML, M3U8 playlists
  ([docs/INTERCHANGE.md](docs/INTERCHANGE.md)).
- Export check: names the files a club player will not read before you leave home, and can put a
  24-bit copy on the stick instead.
- Effects: chains of up to eight effects in any order per deck, master, microphone and sampler.
- Library tools: cues that follow a grid change, selective removal of analysis, duplicate finder
  with merge, trash and edit history.
- Automix: a play queue with "play next", per-track mix points and beat-matched transitions.
- Structure: phrase sections on the waveform and cue suggestions.
- Stems: offline four-stem separation with a built-in engine and a cache (you install a model
  yourself; none ships). Not yet playable on the decks.
- Sampler with a step sequencer, loop slicing and sample scratch; linked mix points between tracks.
- Effect chain editor with Audio Unit (macOS) and VST3 plug-ins (each plug-in is test-loaded in a
  separate process first). Two browser panes, layout presets, finding moved files.
- Optional sync of analysis data and of audio files per playlist, encrypted with the sync passphrase.
- Tracks are analysed (tempo, key, grid, suggested cues) in the background as soon as they are added.
- Video decks (first slice, off by default): clips and stills follow the decks; see
  docs/VIDEO.md.
- Record a vinyl side from an input, split it into tracks, clean it up and export tagged files.
- Restorable trash for tracks, playlists and folders.
- Selectable fader, crossfader, EQ and trim laws. Opt-in metadata fill from an open database. FLAC export.
- Key sync, 16 hot cues, track suggestions and a headphones-only preparation mode.
- Controller settings per device: click the controller's name in the status row.
- Lighting: beat- and phrase-driven DMX over Art-Net, sACN or serial (off by default; untested on fixtures).
- Keyboard: customisable shortcuts with two-handed defaults ([docs/SHORTCUTS.md](docs/SHORTCUTS.md)).
- Decks: MP3, AAC, FLAC, WAV, AIFF; scrolling three-band waveforms with beat grid; cue, hot cues,
  loops, beat jump, tempo, beat sync, scratch and nudge; key lock and key shift; quantise; slip;
  reverse.
- Mixer and effects: trim, three-band EQ, filter and six other colour effects, faders,
  crossfader, master, separate headphone cue bus; three effect slots per channel and on the
  master (14 beat effects); 16-slot sampler.
- Crash isolation: the audio engine is a separate process that owns the sound device,
  recorder and controllers. If the UI crashes the music keeps playing, and the UI re-attaches.
- Library backups: copied before any upgrade; back up and restore with `deckhandctl` ([docs/BACKUP.md](docs/BACKUP.md)).
- Library sync between machines through any folder your cloud drive or a USB stick replicates
  ([docs/SYNC.md](docs/SYNC.md)); set `sync.folder` (no settings screen for it yet).
- Recording of the master output to 24-bit WAV (the file stays playable if the app is killed).
- USB export for club players: database, analysis files and audio, from the app, the command
  line or the API. Written from public format documentation and verified by a read-back parser;
  **not yet tested on a player** (see [docs/EXPORT.md](docs/EXPORT.md)).
- API: REST + WebSocket with bearer tokens, per-scope access, TLS and sample-accurate scheduled
  commands ([docs/API.md](docs/API.md), [docs/openapi.yaml](docs/openapi.yaml)).
- Streaming: now-playing files, a browser overlay and an OBS WebSocket connection
  ([docs/STREAMING.md](docs/STREAMING.md)); tested against a mock, not yet a real OBS.
- Languages: English, German, French, Spanish and Japanese packs; switch from the top bar.
- Controllers: declarative mapping files for MIDI and HID devices; DDJ-FLX4 mapping included.
- Microphone channel with talkover.
- Linux: builds and passes its tests in an Ubuntu container and renders under a virtual
  display ([docs/LINUX.md](docs/LINUX.md)); not yet run on a real Linux machine.
- Windows: cross-compiles and passes its tests under Wine, and renders correctly there
  ([docs/WINDOWS.md](docs/WINDOWS.md)); not yet built or run on a real Windows machine.
- Portable mode: put a file named `portable` beside the app and all data stays next to it.

- Skins: the whole UI is drawn from declarative skin files ([docs/SKINS.md](docs/SKINS.md));
  two- and four-deck default layouts, one example skin, switchable while running.
- Panels for settings, sampler, MIDI learn and track details.
- Free-form skins on macOS: shaped transparent windows and detachable floating modules (try
  the `orbit` skin). Windows and Linux still use one rectangular window.

## Goals
- **Stable.** The audio path never blocks; the engine runs as its own process.
- **Skinnable.** Winamp-style themes, from familiar to exotic. A skin is declarative data, never code.
- **Portable.** Run it from a USB stick.
- **Compatible.** Export playlists and analysis to CDJ-3000 USB drives.
- **Scriptable.** Everything available through a REST + WebSocket API, with sample-accurate scheduling.
- **International.** Language packs install as modules, including help docs.
- **Streamer-friendly.** OBS integration for now-playing and scene control.
- **Cross-platform.** macOS first, then Windows and Linux; iOS in tandem ([docs/IOS.md](docs/IOS.md)).

## Building (macOS)
Requires Xcode, CMake and Perl (macOS has it). OpenSSL is the pinned version from `scripts/openssl.env`, built from source by
`scripts/build-openssl.sh` (the build scripts run it; see [docs/OPENSSL.md](docs/OPENSSL.md)). SQLCipher with full-text search
is built from the vendored source in `third_party/sqlcipher` using CommonCrypto, so no SQLCipher install is needed on any
platform (`-DDECKHAND_SYSTEM_SQLITE=ON` uses a system library instead).

    scripts/build-macos.sh          # builds, bundles and signs build/DeckHand.app
    ctest --test-dir build          # core tests
    # plain CMake: cmake -S . -B build -DOPENSSL_ROOT="$(scripts/build-openssl.sh)"

The script needs a code-signing identity: set `DECKHAND_SIGN_IDENTITY` or put its name in
`.signing.local` (not committed).

## Documentation
[ARCHITECTURE.md](ARCHITECTURE.md) · [ROADMAP.md](ROADMAP.md) · [TODO.md](TODO.md) ·
[CHANGELOG.md](CHANGELOG.md) · [docs/](docs/) ([controllers](docs/CONTROLLERS.md),
[first hardware test](docs/TESTING-FLX4.md), [API](docs/API.md), [USB export](docs/EXPORT.md),
[skins](docs/SKINS.md), [languages](docs/I18N.md))

## Licence
MIT. See [LICENSE](LICENSE). Bundled third-party code: miniaudio (public domain / MIT-0).
The Linux build links dynamically to FFmpeg, Pango/Cairo (LGPL) and SDL3 (zlib); see
[docs/LINUX.md](docs/LINUX.md).
DeckHand is an independent project, not affiliated with or endorsed by any DJ hardware or
software vendor. Product names are used only to state compatibility.
