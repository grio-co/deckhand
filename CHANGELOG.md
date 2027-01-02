# Changelog

All notable changes to DeckHand. Format follows [Keep a Changelog](https://keepachangelog.com/);
versions follow [Semantic Versioning](https://semver.org/) once releases begin.

## [Unreleased]

### Added
- Cloud storage: music folders from iCloud Drive, Google Drive, Box, Dropbox, OneDrive and other providers, through their own
  apps (docs/CLOUD.md). Files that are only in the cloud are listed by name and downloaded when they are loaded, no longer
  all at once when the folder is added. Settings, Library shows the cloud drives found and has a way to ask for another.
  Tracks in a cloud drive now count as not being on this computer, so "Keep on this computer" and automatic copying
  (off by default) include them.
- Beat grid tempo: Steady, Automatic (the default) or Dynamic, in Settings and per track from the right-click menu.
  Automatic gives one grid unless more of the track than a chosen percentage (15 %) clearly leaves one tempo. Tracks
  with more than one tempo are marked "~" in the list and collected under "Dynamic tempo" below the Collection.
- "Analyse again" for many tracks at once: the selected tracks, and from the list on the left a playlist, folder, smart
  playlist or the whole collection. It runs in the background, can be stopped, and skips locked grids and tracks on a
  playing deck. Cues, keys and loudness stay.
- On the Mac a Control-click opens the same menu as a right-click, in DeckHand's own window and inside Rig.
- DeckHand opens where it was closed: the playlist or folder shown, its sort and search, the selected track, each
  deck's pad mode, and the tracks on the decks, paused where they stood (nothing starts playing by itself). Settings,
  General, "Load the decks again at start" turns the decks part off (`session.restore_decks` = `0`).

### Fixed
- Beat grid: half a beat dropped or added part way through a track (an edit) was found by the analysis and then lost
  when the grid was stored, because sections at one tempo were always joined into one grid. That left part of the track
  half a beat off. Sections are now joined only when their beats also fall on the same grid (within 30 ms), as after a
  breakdown. Tracks analysed earlier keep their stored grid until "Analyse again".
- Stem separation no longer stalls while the Mac is busy (the worker ran at macOS background priority).
- Sync: retagging a file no longer moves the track to the trash on your other devices (Ogg files excepted).

### Added (experimental where noted in docs/EXPERIMENTAL.md)
- Local crash report; library backup before a new version opens it; export waveform cache and read-back check.
- `deckhandctl check-stick`; Serato history import; cue-on-load setting; pitch bend in controller mappings.
- Experimental controller mappings from the makers' published MIDI lists, not tested on hardware.

### Fixed
- Stem separation no longer stalls while the Mac is busy (the worker ran at macOS background priority).
- Windows: files on a second hard disk (D:, E: ...) no longer count as "not on this computer". Only mapped shares,
  memory sticks and cards, and discs do.
- Sync: starting a new track no longer moves the deck already on air to its tempo; a follower matches the tempo actually playing.
- Scratching back through a loop start no longer leaves the platter stuck; damaged audio samples no longer stay in the filters.
- Removed cues and loops stay removed when a library is imported again; playlist edits and folder moves are safer.
- Re-exporting skips unchanged analysis files and no longer adds duplicate converted files.
- Separating stems for a whole folder no longer freezes the screen.
- A pulled export drive is named in the error; damaged video and stem files are handled; recording keeps its last moment.

### Added
- Right-click a playlist or folder: separate the stems of all its tracks.

### Fixed
- A playing synced deck keeps its tempo when the other deck is stopped; loading a track on the stopped deck no longer
  changes it.
- USB export writes its files through to the drive before reporting that it is finished.
- After a crash, power cut or force quit, the tracks that were on the decks are loaded again at the next start.
- An unplugged audio output is now noticed, reopened and reported; before, a chosen device that went away left silence.
- A very long or damaged audio file is refused with a message instead of exhausting memory (limit about 3 h 20 min at
  44.1 kHz).
- The computer and its screen no longer idle-sleep while a deck is playing (macOS and Windows).
- "Analyse again": quitting during a run dropped the waiting tracks without a word, and the last status line did not add
  up to what had been asked for. That line now counts every track, with those not analysed (quit, stopped, or gone from
  the library). A track that was being analysed for the first time when the run was asked for is analysed again too.
- USB export: an export writes the stick's library anew, which silently dropped playlists that were on it and not in the
  selection. The check before exporting now names them, and says when the library there cannot be read or when a
  OneLibrary from another program is on the stick. (The API and command line export as before.)
- Exporting from the app now keeps the playlists already on the stick that the selection does not hold, with their tracks
  and analysis (cover art written by another program is not carried over). The check lists them and has a switch to
  replace the library instead.
- A file moved or renamed inside a watched folder (or added again from its new place) now takes over its old entry, with
  cues, grid and playlists, instead of being added a second time. Tracks on an unplugged drive are left alone.

### Added
- macOS: Cmd-V (and a host application's Edit > Paste) pastes the clipboard's text into the text field that has the
  keyboard, so a key such as the AcoustID or an AI key no longer has to be typed.
- Controller mapping for the DDJ-SB2 (`controllers/ddj-sb2.dhmap`): all four decks, jog wheels, mixer, browse, the
  pads in hot cue, auto loop, manual loop, sampler / stems and roll modes, and the two effect sections. Written from
  the manufacturer's MIDI message list and not yet tried on the hardware (docs/TESTING-SB2.md).
- The cover on the jog wheel turns with the platter. Settings, General, "Cover art on the jog wheel": hidden, still, or
  turning with the wheel (the default). Setting `jog.art` = `off` | `static` | `rotate`.
- iOS / iPadOS: touch forms of the desktop menus (hold a list row and lift, or the Menu button then a tap), trackpad
  secondary click and hover tips, a Paste button above the keyboard, and narrow layouts for the track list and Pads
  panel (`dh_app_hover`). Also fixes the Pads panel's values being drawn over the step buttons on every platform.
- iOS / iPadOS: microphone, talk-over and capture inputs; video output on an external display; OpenSSL built from the
  pinned source, so the remote control API, the metadata lookup and encrypted sync folders are in the app. Servers are
  verified with the system's trust evaluation (desktop tests check that it refuses a self-signed certificate).
- iOS / iPadOS files: an "Add files" button (tracks and whole folders), folder and file choosers for sync, relink, video
  and export, export to any folder or USB stick picked in Files, "Open in DeckHand", drag and drop of audio, and stem
  model downloads through the system's networking. `dh_app_set_add_files` is new in the C API.
- iOS / iPadOS touch use: layouts for iPhone portrait, iPhone landscape and iPad portrait (pages for decks, mixer, effects
  and library on the phone); swipe to scroll lists, press and hold to drag tracks, double tap, pinch to zoom and two-finger
  pan on the waveforms, several controls at once, a Shift button, iPad trackpad and mouse scrolling, and the Bluetooth
  MIDI button in Settings. Multi-touch, pinch and double tap are covered by unit tests only, not tried on a device.
- iOS: merged main again (video decks, VST3, capture, metadata, shared playlists); link `dh_video`, `dh_capture`, `dh_metadata`, `dh_api` (JSON only, server off); nil for the new platform callbacks; the vendored VST3 header is on the include path for every platform. Playback re-verified on the iPad simulator.
- iOS: link `dh_plugins` and Accelerate (stems inference engine); verified on the iPad simulator after merging main (effect chain, sampler, browser panes).
- Covers for matched tracks: the metadata fill and the background tagger fetch the front cover of the matched release from
  the Cover Art Archive (sends the database's release id, nothing of yours), keep it in the data folder, and write it into
  MP3s that have no picture. Files that already have a picture, and tags that cannot be extended safely, are left alone;
  the audio is never touched. The platter shows a kept cover for a file without one. Two switches in Settings, Library,
  "Metadata fill" (both on once the lookup is on); `deckhandctl metadata covers|embed-covers on|off`. Undo does not remove
  a cover from a file. Tracks the tagger matched earlier get their covers without a new lookup.
- macOS: Cmd-V (and a host application's Edit > Paste) pastes the clipboard's text into the text field that has the
  keyboard, so a key such as the AcoustID or an AI key no longer has to be typed.
- Experimental: USB export can also write a OneLibrary database (`exportLibrary.db`). Off unless you supply the key file.
  Never checked against rekordbox's own output or on a player.
- Import from Traktor (collection.nml) and Serato (database, crates, and the cue points, loops and grid stored in MP3,
  AIFF, WAV and FLAC files): Settings > Library, or `deckhandctl import-traktor` / `import-serato`. Built from public
  format descriptions; not yet tried on a real Traktor or Serato library.
- Background analysis runs up to three tracks at once on a machine with the cores for it (one while a deck plays).
- Library backups: DeckHand checks the library at start and keeps a copy from each of the last 7 days it ran. Settings >
  Library lists the copies, makes one on demand and restores one (at the next start; the current library is saved first).
- Files that are not on this computer (a network share, an external drive) can be copied here. Settings, Library,
  "Files not on this computer": three ways (a local copy that can be given up again, moving the library here for good,
  or only the playlists and folders marked "Keep on this computer"), the folder for the copies, an automatic step that
  copies in the background, "Copy everything now" and "Give up local copies". The track points at the copy from then
  on and where it came from is remembered; the original is never changed. Such tracks carry a mark in the track list,
  and so do the playlists that hold one. Right-click a track: "Copy to this computer", "Use the original file again";
  a playlist or folder: "Copy its files to this computer", "Keep on this computer". Settings `local.mode`,
  `local.auto`, `local.folder`.
- Missing files: a built-in list under the Collection in the playlist tree shows every track whose file is not where
  the library has it, with its count.
- Right-click menus: on a track (load to a deck, pre-listen, play next, queue, add to a playlist, edit, detect cues,
  redo detected cues, analyse again), a playlist or folder (new, rename, delete), a deck's waveform and controls
  (detect or redo cues, analyse again, grid edit, scroll-speed lock), a hot cue pad (delete, loop, set), a sampler pad
  (load, clear) and a knob or fader (reset to default).
- Redo detected cues: the hot cues that carry a detection name (Drop, Mix out ...) are deleted and detected again; cues
  set by hand stay. Nothing is deleted when the track has no phrase analysis to detect from.
- Mouseover tips: a control says what it does once the pointer rests on it (the skin's `tooltip=`, else the control's
  description). Settings, General: "Show tips ..." switches them off.
- macOS: a Controls menu in the menu bar (called DeckHand inside a host application such as Rig) holds what the row of buttons at the top of the window did (settings, MIDI
  learn, 2 / 4 decks, pad mode, pads, sampler, recording, export, import, language, skin); the default skin leaves the
  row out when the host shows that menu (`dh_app_set_host_menu`, `dh_app_menu`, `dh_app_menu_run`). DeckHandKit's
  `DeckHandMenu` gives an embedding application the same menu.
- Settings are split into tabs: General, Audio, Library, Controllers, Video and streaming.
- Scrolling waveforms: a scroll-speed lock. Locked, every deck's waveform has the same zoom and passes at the same
  speed on screen (a deck playing faster shows that much more of its track), so matched beats line up. A padlock beside
  the zoom buttons, the backslash key (`deckN.wave_lock`) and a right-click on the waveform switch it; the right-click
  menu also puts one deck's zoom on every deck and resets the zoom.
- Right-clicks reach the core (`dh_app_context_click`, `dh_app_window_context_click`); the macOS shell sends them.
- AutoDJ (Mod+Alt+G, or "AutoDJ" on the play queue tab): builds its own playlists from the analysis of the library
  (tempo, key, energy and rating, along an energy curve you choose: rises and falls, builds up, peaks in the middle or
  stays level, for 30 minutes to 3 hours), keeps each as an ordinary playlist in the folder "AutoDJ" (a new one every
  time, never overwriting), and plays it unattended through automix. Tracks under a minute (samples, loops) and tracks
  whose file is gone are left out. For every pair of tracks it chooses the transition:
  a long crossfade when the energy drops or both are quiet, a filter sweep when the next track hits harder or the keys
  clash, an echo out or a fade when the tempos are too far apart or there is no beat grid. A track's or queue entry's
  own transition still wins. Controls `automix.autodj`, `automix.autodj_start`, `automix.autodj_stop`,
  `automix.autodj_generate`.
- New automix transition `filter`: the outgoing track's filter sweeps up while the next comes in, and is open again
  afterwards (global setting, per track, per queue entry and per mix link).
- The controls automix operates light up on screen while it moves them (faders, bass, filter, tempo, play, effect,
  crossfader), for as long as a ramp runs, and the AutoDJ panel shows a running log: every move with its time, deck and
  length, every track pick and transition with the reason, and when you take a control over. The same lines go to the
  log file, and each move is the WebSocket event `automix.action`.
- While AutoDJ is on, the edge of the DeckHand window glows and sparkles, every control it presses or turns sparkles
  with more sparkles dripping off it, and a box in the bottom right corner shows "AutoDJ: ON", who decides on each
  deck (the rules or which agent and model, and when an agent is being asked), what it is doing right now, the next
  track and transition, and the reason for that decision in its maker's own words.
- Settings > AI: an optional agent per deck that advises AutoDJ (Claude, OpenAI, Gemini, or any OpenAI-compatible
  server at an https address of your own). The agent picks the next track for its deck from the rules' best candidates
  and the transition from DeckHand's own list, with its reason in the log; a slow, failed or invalid answer leaves the
  choice to the built-in rules, and no agent ever moves a control itself. Off until switched on: when on, only title,
  artist, tempo, key, genre and energy of the playing track and of up to eight candidates are sent. API keys are kept
  in the macOS Keychain only (never in the library, the synced settings, the logs or the REST API); the AI and AutoDJ
  settings are per machine and are not synced. Windows and Linux have no key store yet, so services that need a key
  cannot be used there.
- Stem models: choose which installed model separates (**Use**), with each one's time and licence shown; STEMS redoes
  a track made with another model. Source opens a model's web page, **Open models folder** and in-app steps cover adding
  your own ONNX model, and a refused model says why.
- Stems from the application: "Separate stems automatically when a track is loaded on a deck" (setting
  `stems.auto_separate`, off by default), and a STEMS button and `Mod+Shift+V` (`ui.separate_stems`) that separate the
  selected tracks with the setting on or off. A STEMS column shows waiting, progress, ready or failed (click a failure
  for the reason). A track that is on a deck goes first and is separated even while a deck plays; the others wait until
  playback stops. Until now only the REST API could start a separation. The fourth stem is now labelled INST.
- Settings, Library, "Metadata fill": a bar shows how far the background tagger is through the watched folders, with its last
  problem, and the AcoustID key can be typed in (shown as dots, never shown again once saved).
- Track list: a Preview column shows every track's whole waveform with its hot cues (coloured) and memory cues, the
  pre-listen position and where the decks holding it are. A click in the waveform pre-listens from that point. The
  picture is stored when a track is loaded or pre-listened, and made for the tracks of the playlist or folder that is open in the list (one at
  a time) and for the highlighted track. The whole collection is never worked through.
- Cue detection numbers the hot cues it adds in track order (1-8 from the start to the end, in the free slots). The
  old order (by importance: load, mix in, first drop, ...) is the setting "Number detected cues ..." switched off
  (`cue.suggest_order = rank`).
- Performance pads on screen follow each deck's pad mode: hot cue, pad FX, beat jump and sampler, chosen by the
  controller's mode buttons or "Pad mode" in the top bar (default skin). "Pads" beside it opens the new Pads panel:
  one row for each of the 16 pads in every mode (which hot cue, which effect and how long, how far to jump and which
  way), and for the sampler what every slot holds at a glance, with loop / one-shot, load (drop a file on the row or
  take the selected track) and clear. The set-up is kept per machine and the controller's pads follow it.
- DDJ-FLX4: SHIFT + pad now does what the unit's own diagram shows: hot cue = delete the cue, pad FX = pads 9-16,
  beat jump pads 7 / 8 = every jump size halves / doubles, sampler = load the selected track into an empty slot or stop
  the slot (a loop only: a one-shot plays on).
- DDJ-FLX4: SMART CFX (96 00, SHIFT 96 08) steps the effect the CFX knobs drive on both decks. The mapping had no rule
  for it although the test notes said so. The platter shows the effect's name while it is not the plain filter.
- The cover stored in a file's ID3v2 tag (MP3) is shown on the platter of the deck the track is loaded on.
- Automatic metadata fill (off by default, a second opt-in on top of the MusicBrainz lookup): tracks that watched folders
  bring in are looked up by themselves; matches of 90 % or better fill empty fields as undoable batches, weaker ones wait
  for review, and so does a sure match whose release is not the album the track already names. Settings, `deckhandctl metadata auto on|off`, `PUT /v1/metadata {"auto": true}`. docs/METADATA.md.
- Naming tracks without an artist or title by their sound (off by default, a third opt-in): the `fpcalc` helper, when
  installed, makes a fingerprint and AcoustID names the recording. Needs your own AcoustID application key. Not tried against
  the real service.
- `deckhand-tagger`, a background program that looks up the watched folders' files while DeckHand is closed and keeps the
  answers for DeckHand to apply; it never opens the library, follows DeckHand's opt-ins, and serves the answers on a local,
  token-protected API (docs/TAGGER.md). `scripts/install-tagger-macos.sh` runs it at login on macOS.
- Watched music folders: drop a folder on the window, or click "+" on the Folders row of the playlist tree, and its
  audio files (sub-folders included) are added to the library. Every watched folder is scanned again when DeckHand
  starts and when it is opened in the tree, so new files come in by themselves; a green dot marks it, and Delete on it
  stops watching (the tracks stay). The list is kept per machine and is not synced.
- Playlist tree: shift-click and command/control-click select several playlists, folders and smart playlists; Delete
  moves all of them to the playlist trash. Remove takes every selected track out of a playlist, not only one.
- Track details: edit album, genre, comment and the colour tag, not only title, artist, key and rating.
- Scrolling waveforms have a glossy, see-through finish: each band is shaded with a highlight and a crisp bright edge,
  and the columns are thinner.
- Two effects: Sweep on the filter knob (a moving notch to the left, a resonant band-pass to the right; mappings:
  `color_fx effect=sweep`) and Layer Freeze (a beat-length loop that stacks what plays over it and freezes at the top
  of its knob). Engine protocol 16. Neither has been listened to.
- Waveforms are drawn in three colours (blue lows, orange mids, white highs), from a sharper band split scaled to
  each track's level. In the default skin the scrolling strips are taller, and the beat grid is drawn as ticks above
  and below them with red bar marks.
- A master effect row in the default skin's mixer (effect, ON, level): the beat FX of a two-deck controller shows
  there with its channel switch on 1&2.
- Controls light up on screen when used: a button, knob, fader or hot-cue pad touched on a controller or from the
  keyboard gets a ring in its deck's colour that fades after half a second; a knob or fader dragged with the mouse is
  ringed while held. Jog movement is left out (the platter already turns).

### Fixed
- Beat grid on steady-tempo tracks: in breakdowns and syncopated parts the detector moved onto off-beat hits (up to
  half a beat away) and read that as tempo changes, so one track could come out as a dozen sections at made-up tempos
  and the grid on the deck waveform did not sit on the beats. When one tempo holds from start to end, the whole track
  now gets one grid at that tempo, placed on the attack of the beats. Drifting tempo, tempo changes and half-beat
  edits are followed as before. A long intro or breakdown with no clear beat, or a breakdown that plays off the beat,
  no longer splits the grid, and a tempo change late in a track is no longer carried over by the first tempo. Tracks analysed earlier keep their stored grid: load the track on a deck, right-click
  its waveform and choose "Analyse again" (the grid must not be locked).
- The popped-out library window squashed its toolbar buttons to unreadable stubs; it now opens wide enough for them.
- The effect chain window sent a failing "move effect" request every frame, filling the log and the status line.
- The Export USB menu opened past the right edge of the window, and listed volumes that cannot be written to.
- Edit history showed cue, grid and mix point changes as raw stored data; it now names the change. The keyboard
  shortcuts window is wider so action names are not cut off.
- Tempo analysis: a track whose off-beat hi-hats register harder than the kick could be read at two thirds of its
  tempo (124 as 82.67), at double speed, or with the grid on the off-beats. Alternative tempos now have to be carried by
  the low band too, and the grid moves onto the kicks. Tested on synthetic patterns only; re-analyse affected tracks.
- DDJ-FLX4: the BEAT FX channel switch now picks the right channel (2 went to the master, 1&2 to deck 2), so the
  effect controls reach deck 2.
- DDJ-FLX4: the MASTER LEVEL knob sets the master level, so it works when the sound comes from another device.
- Embedded view (Rig and other hosts): keyboard shortcuts now work, and the view takes the keyboard when shown, so keys
  no longer go to the host's sidebar. A host can read why DeckHand did not start (`DeckHandSession.lastStartError`).

### Changed
- Waveforms redrawn: solid nested bass, mid and high bands, one column per screen pixel with a soft outline; phrase bars moved to the bottom edge.
- OpenSSL: every platform links one pinned version, OpenSSL 3.5.10 (LTS), built from source as static libraries
  (`scripts/openssl.env`, `scripts/build-openssl.sh`, docs/OPENSSL.md) instead of Homebrew's on macOS and the
  distribution's on Linux. On macOS it is built for macOS 14.4, like the embed library, and HTTPS trust comes from the
  system roots in the Keychain.

### Added
- Fuzzing for the USB export readers (`tests/fuzz`, docs/EXPORT.md "Fuzzing"): targets for the export.pdb
  page/table parsers, the ANLZ parser (.DAT, .EXT, .2EX), the audio header sniffer and a whole stick (read-back,
  validator, comparison); real libFuzzer builds with `DECKHAND_FUZZ=ON` (ASan + UBSan), and a portable
  standalone driver (corpus replay plus deterministic and seeded mutations) that ctest runs on every platform.
  Seeds come from DeckHand's own writer. Build option `DECKHAND_SANITIZE` builds everything with ASan + UBSan.
- Gig soak tool (`tools/soak/soak.py`, docs/hardware/SOAK.md): samples a running app for hours through the API, can play a
  playlist with automix while moving effects, records, and reports dropouts, late callbacks, memory trend, overlay
  availability and lost or repeated buffers in the recording as PASS, FAIL or INCOMPLETE.
- Output health for soak tests: the engine measures every audio callback (no locks, relaxed atomics) and counts
  dropouts (xruns, inferred from the device timeline because the audio backend reports none) and late callbacks
  (longer than their period), with the longest and recent mean callback time. `GET /v1/engine/health` (scope
  `read`; 223 operations) returns them with the period, rate, buffer size, the engine process's resident memory
  and uptime; the engine process logs a summary once a minute and warns within a second of a dropout. Engine
  protocol 15.
- `deckhandctl compare-export REFERENCE OURS [--validate 1]`: compares another program's stick export with
  DeckHand's field by field (reads both only; exit code 0 identical, 1 differences, 2 unreadable), so the reference
  comparison in docs/EXPORT.md needs no code.
- docs/hardware/CDJ-TEST-SHEET.md: printable step-by-step check of a DeckHand stick on a club player (formats,
  names, cues and loops, conversion, stems, file systems), with what to photograph and what to bring back.
- Tracks are analysed in the background as soon as they are added (drop, add dialog, API, import,
  sync): tempo, grid, key, gain, load cue, phrases, then suggested hot cues in free slots only
  (undoable). Never-analysed tracks are caught up at start-up, newest first. Setting
  `library.analyse_on_add` (default on); `GET /v1/status` has an `analysis` object and a
  `track.analysed` event is sent.
- Plug-in programs and preset files: factory programs for VST3 and Audio Units, `.vstpreset` and
  `.aupreset` load and save, in the chain editor and five API routes (222 operations). The API
  loads only files from the preset list and saves only by name into the user preset folder. Engine
  protocol 14.
- Optional disk-backed storage for decoded tracks and stems (`audio.track_storage`, default
  `memory`): only the audio near play heads, cues and loops stays in memory; the audio callback
  never waits on the disk (docs/TRACK-STORAGE.md).
- Video rotation: clips with rotation metadata play upright on macOS, Linux and Windows; stills
  honour EXIF orientation on macOS.
- Linux: shaped and multi-window skins under X11 (one window per skin window, transparency with a
  compositor, shape cut-out without one); Wayland stays single-window by default.
- Plug-in windows on macOS for VST3 and Audio Unit plug-ins: Open window / Close window per unit in
  the chain editor, `GET/POST /v1/fx/chains/{target}/units/{id}/plugin/window` (217 operations).
  The window is shown by the engine helper as a floating panel; edits made in it are saved with
  the chain. A plug-in whose window crashes the helper has its window disabled afterwards (audio
  and parameters keep working; re-enable in Settings). Engine protocol 13. Tested off-screen with
  test modules and three of Apple's units only; no window has been seen on screen.
- Video on Linux (FFmpeg decoder and stills, container-tested) and Windows (Media Foundation
  decoder, WIC stills; compiled in CI only). Video mixer about 8x faster: 2-6 ms per 1080p frame.
- Windows shell: file dialog, video output window, shortcuts through the keymap (Mod = Ctrl;
  AltGr and dead keys never trigger shortcuts), single-instance guard that hands files to the
  running copy. Never run; manual test list in docs/SHELL-WINDOWS.md.
- Linux shell: file dialog (portal, zenity or kdialog), video output window (checked under a
  virtual display), pinch zoom, shortcuts for non-ASCII layouts. Untested on a real desktop.
- Video decks, first slice (off by default): a clip or still per deck follows that deck's audio
  position, rate and direction, with a per-link offset and loop-or-hold; clips can be linked to
  tracks (`video-links.json`); a mixer blends up to four decks by video crossfader and faders with
  cut, fade, additive and luma-key transitions; output window with full screen on macOS; Video
  panel (`ui.video`, Mod+Alt+Shift+G); `/v1/video/*` and `/v1/decks/{n}/video` routes (215
  operations). Decoding on macOS only (AVFoundation); no camera input yet. Unseen on screen; only
  a tiny generated test movie has been decoded. docs/VIDEO.md.
- VST3 effect plug-ins beside Audio Units: folder scan, crash-isolated probe in the helper,
  parameters, host tempo and position, bypass, latency, state saved with the chain; the chooser
  shows the format and type. Interface header vendored under its BSD 3-Clause licence
  (`third_party/vst3_c_api`). No editor windows, presets or MIDI. Runs on macOS; Windows and Linux
  code is compiled in CI only; tried only with test modules, no commercial plug-in.
- Mixer settings: channel fader law (audio taper, linear, dB-linear with a range), crossfader law
  (engine curve, constant power, linear, sharp cut with adjustable cut-in), EQ kill depth, boost
  and crossover points, trim range. Settings panel section, `GET/PUT /v1/mixer/laws`. Defaults
  are the previous curves.
  Engine protocol 12. Unheard.
- Metadata fill from the open MusicBrainz database, off by default: select tracks, fetch
  proposals for album, year and genre (Cmd/Ctrl+Alt+Shift+M), accept or reject each, undo the
  batch. Only the artist and title of the selected tracks are sent, as `DeckHand/<version>`
  ([docs/METADATA.md](docs/METADATA.md)). `deckhandctl metadata`, REST routes. Never tried
  against the real service; no key data there.
- FLAC export for recordings and edited copies, through an encoder written for DeckHand from
  the format specification; output decodes bit-exactly in three independent decoders.
- Status-row indicators for a running input or mix recording; quitting or closing the window
  while recording asks first (Windows and Linux shell changes are uncompiled).
- USB export shows a compatibility report first when a selected track has a problem.
- Shared playlists panel (Cmd/Ctrl+Shift+S): share, join, sync now, leave.
- A confirm dialog, used for quit, leaving a shared playlist and "cues follow the grid".
- Record from an input (vinyl): a panel (Cmd/Ctrl+Alt+Shift+V) with input chooser, level meter and
  clip count, record/pause/stop to a crash-safe WAV (RF64 beyond 4 GB); after recording, the side
  is split into tracks at the gaps with draggable split points, optional click repair, rumble
  filter, DC removal, normalise and fades, and exported as tagged WAV or AIFF. "Export an edited
  copy" of a library track. `deckhandctl capture`, 15 REST routes
  ([docs/CAPTURE.md](docs/CAPTURE.md)). Tested on synthetic audio and a fake input only; no
  FLAC export. Engine protocol 11.
- Playlist trash: deleting a playlist, smart playlist or folder (also when the deletion arrives
  through sync) moves it to a restorable trash with its contents, order and place in the tree;
  undoable; rows in the trash panel, REST routes, `deckhandctl playlist-trash`. Library schema 11.
- Four effects: Riser (builds over a set number of beats, returns to dry on the next beat when
  released), Band Kill (three-band isolator with full kill), Reverser, Auto Pan. Unheard.
- Sequencer steps can trigger a slice of a sliced sample (slice row in the sampler panel).
- Hosted plug-ins receive the host tempo and beat position.
- Sync: stored audio no playlist uses is removed after a grace period (`sync.audio_cleanup_days`,
  default 30).
- Vocal regions on the overview waveform; loop in/out buttons on the `skull` skin.
- Tests that call every REST route added since the chain editor (196 operations in all).

- Effect chain editor: a panel (CHAIN button on each deck, Cmd/Ctrl+Alt+Shift+C) to add, remove,
  reorder, switch and mix the effects of a deck, the master, the microphone, the sampler or a stem
  bus, with named presets. Never seen on screen.
- Audio Unit plug-ins in effect chains (macOS): each plug-in is test-loaded in a separate process
  first and blocklisted if it fails; parameters appear as sliders; state is saved with chain
  presets and restored after an engine restart ([docs/PLUGINS.md](docs/PLUGINS.md)). The engine
  helper carries the `disable-library-validation` entitlement so plug-ins signed by other makers
  can load. No plug-in windows, no host tempo, no VST3. Only Apple's built-in units have been
  loaded; unheard. Engine protocol 9.
- Three effects: Tape Echo, Beat Reverb, Tape Stop. Unheard.
- Browser: layout presets, a second browser pane, recursive folder and on-disk folder views,
  finding moved files (`deckhandctl relocate`, a Locate panel, relink a track and its
  neighbours), and trash and edit-history panels. Never seen on screen.
- Sync: linked mix points; optional analysis data (phrases, vocal regions, analysis cues; about
  1.9 KB per track, off by default); optional audio files per playlist, de-duplicated,
  hash-verified, resumable, within size budgets, encrypted with the sync passphrase
  ([docs/SYNC.md](docs/SYNC.md)). Settings in the sync panel; `GET /v1/sync`,
  `POST /v1/sync/run`, `PUT /v1/sync/config`. Tested on macOS with test data only.
- 24 new REST operations (176 in all) for chains, plug-ins, browser and sync.
- Sampler step sequencer: 8 patterns of 16 steps over the 16 slots, locked to the playing deck's
  beat grid (or a set tempo), swing, record from pads, pattern changes queued to the next bar;
  grid in the sampler panel, shortcuts, REST routes; patterns are saved and survive an engine
  restart ([docs/SEQUENCER.md](docs/SEQUENCER.md)). Loop slicing (8 or 16 slices) and sample
  scratch for sampler slots. Engine protocol 8. Unheard.
- Linked mix points: tie a position in one track to a position in another, with an optional
  transition length and type. Automix uses the link, suggestions rank linked tracks higher,
  links follow grid edits, are undoable, and move to the kept track when duplicates are merged.
  Markers on the waveform, a list in track details, Cmd+Shift+L / B to link the two playheads.
  Library schema 10. Not synced between devices yet.
- Vocal regions: found from a track's cached vocal stem after separation and drawn as a thin
  band on the main waveform. Tested on synthetic audio only.
- Controller settings: deck side (1/2, 3/4, or switchable with a mapped button or "Switch decks
  now"), jog touch behaviour (vinyl or bend-only; let a scratch finish on release), crossfader
  curve, EQ kill, filter centre snap, fader inverts. Fake MIDI only.
- One copy per data folder: a second copy started on the same folder says so and exits before
  touching the audio engine.
- Controller settings: click the controller's name in the status row (or Cmd/Ctrl+Shift+C) to open
  a panel for that device: mapping in use with a chooser, decks, pad modes, jog sensitivity and a
  ticks-per-turn calibration helper, soft takeover, LED feedback, Learn, reload mapping, and a jump
  to the audio settings. Settings are stored per controller. `GET /v1/controllers`. Tested with
  fake MIDI only; deck side (1/2 vs 3/4), jog touch and per-knob behaviour are not settable yet.
- Key sync: match a deck's key to the master or to a compatible key, per deck, with a status line
  and shortcuts (Cmd+Alt chords); REST routes and `keysync.*` settings. Engine protocol 7. Unheard.
- 16 hot cues per track, with a BANK button for 9-16. USB export still writes the first eight;
  the rest are reported by the export check (`cues.not_exported`), never dropped silently.
- Controllers: alternate pad modes and a stems pad mode (DDJ-FLX4: second press of SAMPLER).
- Track suggestions: what to play next from tempo, key, genre, energy and what you have mixed
  before (library schema 9 keeps transition counts). Panel, routes and shortcuts.
- Preparation mode: two extra players on decks 3/4 that are heard only in the headphones (the
  engine guarantees silence on the master), for trying a mix without touching the main output.
- Shared playlists through the sync folder; play history that arrives by sync updates the
  transition counts.
- USB export: stems on the stick (optional), and backup, verify and restore of an exported
  device library (`deckhandctl` and REST; restore needs admin scope and an explicit folder).
- Lighting (off by default): a show engine driven by beats, phrases and energy of the deck on
  air, with Art-Net, sACN and serial DMX outputs, `.dhfix` fixture profiles and safety limits;
  "Lights" tab in the Tools panel ([docs/LIGHTING.md](docs/LIGHTING.md)). Never run against a
  real fixture or node.
- Pre-listen: replacing a playing preview fades the old one out instead of cutting it off.
- Tests for the library-to-USB export step.
- Skull skin (`skull`): a shaped, transparent skull with the decks in the eye sockets, one waveform
  ribbon through both eyes, hot cues and stems on the teeth, the mixer in the open mouth, effects
  down the spine, and a ribcage library, femur sampler and bone trays as floating windows.
  Rendered offscreen only; not yet tried with a mouse.
- Track table: drag a column header to move the column (a click still sorts).
- macOS: pinch on a waveform to zoom it.
- Stems: the Mel-Band RoFormer vocal model runs on the built-in engine (vocals within 1.5e-5 of
  the reference implementation), and a combined recipe uses it for vocals with Demucs for drums,
  bass and other; the four stems still sum to the input. About 0.7x real time on an Apple silicon
  laptop under load. Faster portable matrix kernel for Windows and Linux.
- Stem playback: a deck whose track has cached stems plays the four stems in sample lock; mute,
  solo, hold-to-isolate and level per stem with click-free ramps, acapella / instrumental /
  drums-only presets, and an effect chain per stem. With all stems at unity the output is
  bit-identical to normal playback. Stems attach automatically on load, or live when a
  separation finishes. Stem buttons in the default skin, shortcuts, REST routes. Engine
  protocol 6. Nobody has listened to it yet.
- Automix and play queue: add to end or "play next", reorder, endless fill from a playlist; per-track
  mix-in/mix-out points, transition length and type, maximum play time; crossfade with bass swap,
  cut, fade and echo-out, started on a bar line with the incoming beat aligned (0.3 samples in the
  offline simulation) and the tempo ramped back to the track's own; controls you touch are handed
  back. Queue tab in the Tools panel. Library schema 7. Nobody has listened to a transition yet.
- Phrase analysis: sections (intro, build, drop, breakdown, outro...) with an energy level, drawn
  on the waveform; cue suggestions written to free slots only as one undoable step, biased toward
  the user's own cue habits; phrase-based mix points for automix. Library schema 8. Tuned on
  synthetic arrangements only.
- Effect chains: up to eight effects in any order on each deck, the master, the microphone and
  the sampler, edited without clicks (tails ring out); new isolator, slicer, build-up and one-knob
  filter; chain presets; controls and REST routes (`/v1/fx/chains/...`). Engine protocol 5.
- Cues follow the grid: committing a grid change offers to move on-beat cues and loops with it, as
  one undoable step (`cues_follow_grid` setting). Off-beat cues stay.
- Selective analysis removal across many tracks (grid, key, loudness, waveform, first sound, stems).
- Duplicate finder (same audio, or same artist/title/length) with merge of cues, playlists and
  history into the kept track; removed entries go to the trash; audio files are never touched.
  Library schema 6.
- "Library tools" panel: stem models, trash, edit history, duplicates. Keymap over the API.
- Stem separation groundwork: seamless chunked separation that sums back to the input, a
  content-keyed disk cache, a background queue that pauses while a deck plays, and a model
  installer that fetches weights from their authors on the user's request after showing the
  licence ([docs/STEMS.md](docs/STEMS.md)). No model ships.
- Stems: a built-in inference engine (no outside runtime; Accelerate on macOS, portable fallback
  elsewhere) runs the two Demucs four-stem models offline; results agree with a reference
  implementation to about 5e-4 on synthetic audio. Roughly 3x real time for the standard model on
  an Apple silicon laptop under load.
- Metadata safety: every tag edit is journalled per field (up to 200 per track) and can be undone
  singly or as a batch; imports no longer overwrite fields edited by hand unless asked; deleted
  tracks go to a trash that keeps cues, grid and playlist places for 30 days. Library schema 5.
  DeckHand never writes to audio files ([docs/BACKUP.md](docs/BACKUP.md)).
- Library interchange: import and export of the whole library (tags, cues, loops, grids, playlist
  tree) through the common DJ library XML, and M3U8 playlists in and out
  ([docs/INTERCHANGE.md](docs/INTERCHANGE.md)). Not yet tried against files from other applications.
- USB export compatibility check: reports before export which files a club player will not read
  (for example 32-bit float WAV), and can write a 24-bit copy to the stick instead. The rule table
  is unverified against hardware ([docs/EXPORT.md](docs/EXPORT.md)).
- Analysis finds the first audible sound and suggests a load cue on the first downbeat; tracks load
  at the user's own main cue (now remembered), else at that suggestion (`load_cue_mode` setting).
- Customisable keyboard shortcuts (`.dhkeys`), two-handed defaults for the whole workflow, a
  shortcuts panel with rebinding and a printable cheat sheet ([docs/SHORTCUTS.md](docs/SHORTCUTS.md)).
  macOS and Linux forward full key events; Windows keeps the fixed keys for now. Untested on screen.
- Sync: grid locks, smart playlists (including rules that name a playlist) and the browser
  column and key-notation settings now carry between devices.
- Free-form skins on macOS: transparent, shaped windows whose empty areas let clicks through
  to the desktop; modules (library, sampler, panels) as separate floating windows with
  remembered positions, snapping and group dragging, uniform scaling; sliders along a path
  and arc meters; the `orbit` example skin; optional pop-out library in the default skin.
  Shells that do not support this keep the single-window layout ([docs/SHELL-WINDOWS.md](docs/SHELL-WINDOWS.md)).
- Application icon: a ship's helm whose rim is a record. macOS .icns, Windows .ico, Linux
  desktop icons and window icon, an iOS icon set, overlay favicon; `tools/make_icons.sh`
  regenerates everything ([docs/BRAND.md](docs/BRAND.md)).
- Skin concepts: ten skull skin mockups in `design/skull-skins/` (designs only, not yet skins).
- Windows: the engine runs as a separate process by default (music survives a UI crash or
  kill; the UI re-attaches); `deckhandctl hid` lists HID devices; engine-check scripts.
- SQLCipher is now built from a pinned, vendored source on every platform with full-text
  search enabled; the Homebrew, distribution and vcpkg database packages are no longer used.
  The macOS app uses the system crypto for it. CI checks a screenshot on Linux and Windows.
- Track preparation: beat-grid editing (shift, first beat and downbeat at the playhead, BPM
  nudge, halve/double, tap tempo, tempo sections, lock, undo) with a headphone-only metronome;
  memory cues, saved loops, named and coloured hot cues, draggable cue markers.
- Waveform zoom and scrubbing; overview with cue and loop markers.
- Pre-listen from the browser on the headphone bus only (never on master unless enabled).
- Browser: configurable columns, ratings, colour tags, multi-select, drag onto playlists and
  reorder, compatible-key filter, missing-file marker; smart playlists (exportable to USB).
- Library schema 4 (copy made before upgrading); engine IPC protocol 4; new API routes and
  controls; `tools/check_openapi.py` keeps the OpenAPI file in step with the routes.
- Continuous integration on GitHub for macOS, Linux and Windows (build and all test suites).
- Microphone channel: input device chooser, level, EQ, noise gate, talkover ducking, optional
  headphone monitoring; included in recordings and the stream output; controls in the API,
  skin and controller mappings. The input is only opened after a device is chosen.
- HID controllers: `.dhmap` rules for HID reports (buttons, absolute values, wrapping jog
  counters, touch, LED output reports, init reports), learn for HID, platform layers for macOS,
  Linux and Windows. Keyboards and mice are always refused.
- USB export: structural validator, comparison tool for a reference export, experimental
  `exportExt.pdb`, atomic staging with rollback; index-page header and colour-preview layout
  corrected against the public documentation.
- Library sync keeps what it had published when a library is restored from an older backup; the source-library
  import no longer starts by itself without its key file
- Library sync: optional passphrase encryption of the sync folder (AES-256-GCM, scrypt; Settings, Library sync);
  logs compact by themselves past 64 files, dropping the details of items deleted over 180 days ago
- Library backups: an automatic copy before any schema upgrade, and `deckhandctl backup | backups | restore` (docs/BACKUP.md)
- Windows: first fixes for the Visual Studio (MSVC) build found on a real PC (atomic store, 64-bit seek, duplicate manifest); not yet rebuilt there
- Library search uses an FTS5 trigram index (schema 3); falls back to the LIKE scan for 1-2 character terms or an SQLite without FTS5
- `Library::track_ids()`; the track table holds ids and loads only visible rows (large libraries refresh in tens of ms)
- Embedding on macOS: `DeckHandKit` Swift package (inline view, pop-out window, helper path and folders set by the host),
  `scripts/build-embed.sh`, `DECKHAND_ENGINE_HELPER` override; the standalone app builds from the same sources (docs/EMBEDDING.md)
- macOS application: Swift shell (window, Metal renderer, CoreText text, input, drag and drop)
  over the C++ core; build, bundle and signing script.
- Audio engine: four decks, varispeed playback with scratch and nudge, cue and hot cues, loops,
  beat jump, tempo ranges, beat sync with phase alignment, trim, three-band EQ, filter, faders,
  crossfader, master, separate headphone cue bus, level meters, soft clipping.
- Decoding of MP3, AAC, FLAC, WAV and AIFF through the system codecs; three-band waveforms;
  tempo and beat-phase detection for tracks without analysis.
- Library storage (SQLite) with playlists, cues and beat grids; repeatable read-only importer
  for another DJ library's database; `deckhandctl` command-line tool.
- Generic controller layer: declarative `.dhmap` mapping files, automatic device matching, LED
  and meter feedback, automatic switch to a controller's audio interface. DDJ-FLX4 mapping.
- UI drawn by the core: scrolling waveforms with beat grid and cue markers, deck panels, mixer,
  playlist tree, searchable track table.
- Portable mode, file and console logging with four levels plus trace.
- Shell interface header (`capi.h`) shared by the macOS and iOS shells.
- Tests: library, engine (offline rendering), controller mapping.
- Design docs: architecture, roadmap, API, skins, internationalisation, logging, controllers.

- Library editing: playlists and folders (create, rename, delete, move, reorder), sort by column,
  tag edits, path relinking, play history, settings store, schema migrations.
- Analysis module: beat tracking with variable tempo, downbeat, key and loudness; results are
  stored on first load and the loudness trim is applied automatically.
- Engine: key lock and key shift, quantise, slip, reverse, loop move; three effect slots per
  channel and master with 14 effects, six colour effects, 16-slot sampler; master recording to
  24-bit WAV; a stream tap for broadcast output; short crossfades at loop wraps and jumps.
- USB export for club players (database, analysis files, audio) with a read-back parser;
  `deckhandctl export`; Export USB in the app. Offline-verified only.
- REST + WebSocket API server with bearer tokens, scopes, TLS, rate limiting, scheduled
  commands and live deck, mixer and event topics; `deckhandctl token`.
- One table of named controls shared by the API (and later skins and scripts).
- Language packs (`.dhlang`) with plural rules; English, German, French, Spanish, Japanese.
- Skin format (`.dhskin`): parser, validator, layout solver, default and example skins.
- Streaming: now-playing text files and tracklist, a browser overlay for OBS, an OBS WebSocket
  client with track-change rules ([docs/STREAMING.md](docs/STREAMING.md)); settings routes in the API.
- Controllers: pad modes (hot cue, beat loop, beat jump, sampler, keyboard, key shift, pad FX),
  modifiers and `when=` conditions, soft takeover, dead zones, mapping actions and LED states for
  every engine function, MIDI learn support, two example mappings.
- Effect slot controls on each deck panel; REC button; key lock, quantise and slip buttons.
- The UI is drawn from skins: default skin with two- and four-deck layouts, an example skin,
  live skin switching; a minimal built-in layout remains as a fallback.
- Panels: settings (language, skin, audio device and buffer, API, streaming), sampler, MIDI
  learn, track details (tags, relink, remove); key shift, reverse, tempo range and tempo fader.
- Scheduled commands execute in the engine on the exact output sample: at a clock time, at a
  deck position, or on a beat or bar of a deck's grid.
- DDJ-FLX4 mapping completed from the published MIDI list: all pad modes, shift layer, beat FX,
  CFX button.
- OpenAPI 3.1 description of the REST API (`docs/openapi.yaml`).
- Linux port: CMake support, FFmpeg decoder, ALSA sequencer MIDI, SDL3 + OpenGL shell with
  Pango text, build scripts and a container build ([docs/LINUX.md](docs/LINUX.md)).
- Controllers: effect units assignable to a deck or the master, master cue, learn choices.
- The audio engine runs in its own signed helper process on macOS (`deckhand-engine`): it owns
  the output device, recorder and controllers, keeps playing if the UI crashes or is killed, and
  a relaunched UI re-attaches to the running decks. In-process mode remains (`engine.process`).
- Library sync without a server: per-device change logs in any replicated folder or USB stick,
  merged field by field with convergent playlist ordering ([docs/SYNC.md](docs/SYNC.md)).
- Windows port: Win32 shell with a Direct3D 11 renderer and DirectWrite text, Media Foundation
  decoding, WinMM MIDI, Winsock and shared-memory layers, cross-build container and a native
  build script ([docs/WINDOWS.md](docs/WINDOWS.md)). Tests pass under Wine; not yet run on Windows.
- Build option `DECKHAND_WITH_API` to leave out the API server where OpenSSL is unavailable.
- Tests for the library, analysis, API, export, effects, scheduling, languages, skins and streaming.

### Fixed
- Separating stems no longer hangs: queueing the first track after a start waited for a lock its own thread held, which
  blocked that request and every later stem request.
- USB export readers on hostile sticks (found by code review while writing the fuzz targets): an analysis path
  climbing out of the stick (`../../dev/zero`) made `read_export`, `validate_export` and `compare_exports` read a
  device until memory ran out; files are now read only when regular, below a size cap and inside the stick
  (validator code `path.outside`). Rows sharing long strings could make a small database decode into gigabytes; what the readers
  keep is now bounded (twice the file size plus 64 MiB; validator code `pdb.row_budget`). Quadratic work removed:
  playlist entries matched against every playlist, the validator comparing every row with every page, n-th tag
  lookups in analysis files, parent-folder walks of very long paths, and comparison playlist paths growing with
  self-parented rows. `read_export` refuses two tracks sharing one analysis file; the validator lists at most
  100 000 issues (the rest are counted); `probe_format` no longer opens FIFOs (which can block) or folders.
- macOS build scripts no longer start an unlimited number of compilers: one job per core, or `DECKHAND_JOBS`.
- Dropped files are easy to find: the status line says how many tracks were added and the list
  jumps to the last one (Collection view, no search text) instead of leaving them scattered.
- Changing EQ kill depth, boost, crossover points, fader and crossfader laws or trim range while
  audio plays no longer clicks (old and new filter sets crossfade over 16 ms; gains are smoothed).
- Tempo: the metrical level is now chosen from the onset pattern (beat salience, kick band), not a
  preferred BPM range, so 2:3 / 3:2 / 3:4 / 4:3 and octave mistakes are resolved: a 180 BPM track
  no longer reads as 120 or 90, 160 as 106.67, 200 as 100. Synthetic patterns only.
- Smart playlist rules that name a playlist follow it through the trash and back.
- Suggested cues the user left untouched no longer count as the user's habits.
- Phrase analysis: builds at 150-165 BPM were read as drops.
- `test_engine_stems` depended on machine load.
- Sync: a locked beat grid is no longer replaced by a re-analysis from another device.
- Engine: the beat position given to chain effects was taken at the end of each rendered chunk,
  so beat-locked effects drifted by the chunk size.
- `DELETE /v1/library/trash` with a malformed `older_than_days` emptied the whole trash; it now
  answers 400. The relocate scan route ran without the library lock. Relocate, relink and the
  sync music folder rejected Windows paths.
- `docs/openapi.yaml` now parses with a strict YAML parser.
- Engine helper: a busy UI is no longer reported as lost after 3 s (now 10 s, or 1 s if the UI
  process is gone), and repeated loss/attach log lines are summarised.
- Engine helper: a second controller-settings request could hang the helper's service thread.
- Automix: the playing track's own mix-out point was read too early to see a linked mix point.
- Engine helper: if the helper misses the start-up wait and the app falls back to in-process
  audio, the late helper now exits by itself instead of staying attached to the controller; the
  status line says the engine is starting while the app waits.
- Tempos within 0.05 of a whole number were rounded, drifting about 20 ms over six minutes
  (174.02 BPM); they now snap only when the drift stays under 3 ms.
- Windows: minimum window size no longer exceeds the screen at high display scaling; the
  `--screenshot` canvas scales with `DECKHAND_SCALE`; quit on session end stops the helper.
- Tests: the analysis speed check is a real-time-factor bound; the export test uses its own temp folder.
- API server: a WebSocket close frame is no longer lost on Windows when the client is still sending.
- `build-windows.ps1`: an existing build folder keeps its CMake generator, so configuring no
  longer fails after a newer Visual Studio is installed.
- Windows paths are no longer stored with a leading slash in the library and sync code.
- The macOS build script no longer bundles a stale core library after a compile error.
- iOS: the engine no longer overrides the audio session the shell configures.

### Changed
- Automix fader and EQ moves are single sample-accurately started ramps, no longer quarter-beat
  steps; the bass swap takes half a beat.
- `cues_follow_grid = always` now moves the cues (it used to ask); grid and cues undo together.
- Core language is C++20 with thin platform shells (was a single-language plan).
