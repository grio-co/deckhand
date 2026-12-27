# DeckHand on Linux

The Linux port is the same C++20 core as the other platforms with a thin desktop shell
(`platform/linux/shell/`: SDL3 window, OpenGL 3.3 core or OpenGL ES 3.0 renderer, Pango text) and two
platform files (`platform/linux/decoder_linux.cpp`, `midi_linux.cpp`). The audio engine runs in a helper process,
`deckhand-engine`, installed beside `deckhand` (see "Engine process" below).

## Dependencies

| Need | Debian / Ubuntu | Fedora | Arch |
|---|---|---|---|
| Toolchain | `build-essential cmake ninja-build pkg-config` | `gcc-c++ cmake ninja-build pkgconf-pkg-config` | `base-devel cmake ninja` |
| OpenSSL (API server, sync and the library database's encryption) | none: `scripts/build-linux.sh` builds the pinned version (needs `perl`, `curl`) | | |
| FFmpeg (decoding) | `libavformat-dev libavcodec-dev libavutil-dev libswresample-dev libswscale-dev` | `ffmpeg-free-devel` (or RPM Fusion `ffmpeg-devel`) | `ffmpeg` |
| ALSA (MIDI) | `libasound2-dev` | `alsa-lib-devel` | `alsa-lib` |
| Text | `libpango1.0-dev libcairo2-dev` | `pango-devel cairo-devel` | `pango cairo` |
| Window and input | `libsdl3-dev` (Debian 13, Ubuntu 25.04 and later) | `SDL3-devel` | `sdl3` |
| Fonts (runtime) | `fonts-noto-core fonts-noto-cjk` | `google-noto-sans-fonts google-noto-sans-cjk-fonts` | `noto-fonts noto-fonts-cjk` |

Ubuntu 24.04 and older have no SDL3 package: build a release from <https://github.com/libsdl-org/SDL>
(`scripts/linux/Dockerfile` shows the exact steps). Audio output needs no development package, see below.
Without SDL3, Pango or a window system, build only the core and `deckhandctl` with
`-DDECKHAND_BUILD_SHELL=OFF`.

## Build

```sh
scripts/build-linux.sh --test            # build-linux/, runs ctest
scripts/build-linux.sh --install ~/.local
scripts/build-linux.sh --package         # also writes build-linux-artifacts/deckhand-linux-<arch>.tar.gz
```

`BUILD_DIR` and `CMAKE_ARGS` override the build folder and add configure options. The shell is
`build-linux/deckhand`, with `deckhand-engine` and `deckhandctl` beside it; resources are copied to
`build-linux/share/deckhand/` at build time.

Without a local toolchain, `scripts/linux/docker-build.sh` builds the Ubuntu 24.04 image
(`scripts/linux/Dockerfile`), copies the tree into a container (works with a remote or VM Docker daemon),
builds, runs every test, the Xvfb screenshot smoke test (`scripts/linux/smoke.sh`: default skin with two and
four decks, the example skin, German), the engine-process check (`scripts/linux/engine-check.sh`) and the
packaging step, and copies the artefacts (screenshots, logs, tarball) to `build-linux-artifacts/`. The build
container gets `--shm-size=1g` (the engine IPC test keeps a 300 s track in `/dev/shm`; Docker's default of 64 MB
is too small) and `--init`. `DECKHAND_SRC=<dir>` builds another tree, for example a `git archive` of a commit.

## Run

```sh
deckhand [--deck-a FILE] [--deck-b FILE] [FILE...]
```

* Data (library, settings, logs): `$XDG_DATA_HOME/DeckHand`, default `~/.local/share/DeckHand`.
* Portable mode: an empty file named `portable` beside the binary keeps everything in `DeckHandData/`
  next to it.
* Resources (`controllers/`, `lang/`, `skins/`) are read from `share/deckhand` beside the binary, then
  `../share/deckhand`, `/usr/local/share/deckhand`, `/usr/share/deckhand`; `DECKHAND_RESOURCE_DIR` overrides.
* `DECKHAND_LOG=error|warn|info|debug|trace` sets the log level (`deckhand.log` in the data folder).
* Debug: `--screenshot FILE.png [--frames N]` renders N frames, writes the window to a PNG and exits.
* Engine process: see below. `DECKHAND_ENGINE_PROCESS=separate|inprocess` overrides the setting
  `engine.process`.
* Keys: Ctrl (or Super) takes the role of Command on macOS. Files can be dropped on the window. The
  window picks X11 or Wayland through SDL (`SDL_VIDEODRIVER=x11|wayland` forces one) and follows the
  desktop's display scale.

## Engine process

The output device, recorder and controller (MIDI) hub live in `deckhand-engine`, started by `deckhand` from its own
folder, so the music keeps playing if the window crashes or hangs, and a restarted window re-attaches (ARCHITECTURE.md,
"Engine process"). Linux specifics, all in `src/audio/ipc_posix.cpp`:

* Shared memory: POSIX `shm_open` names `/dh<hash>.m` (main segment) and `/dh<hash>.b<NN>` (one per loaded track,
  unlinked as soon as the engine maps it), i.e. files in `/dev/shm`. Segments are reserved with `posix_fallocate`, so a
  full `/dev/shm` is a refused load ("no room in /dev/shm") and not a SIGBUS in the app. Budget about 21 MB of
  `/dev/shm` per minute of loaded audio per deck (decoded float stereo at 44.1 kHz); a default Linux `/dev/shm` is half
  of RAM, a default Docker one is 64 MB.
* Control socket and instance lock: a Unix domain socket and a lock file in `$XDG_RUNTIME_DIR/deckhand/`, falling
  back to `/tmp/dh-<uid>/` when the session has no runtime folder; `DECKHAND_IPC_DIR` overrides. The folder must be
  owned by the user (mode 0700). Names are hashed from the data folder, so two data folders (or a portable copy)
  run two independent engines.
* The helper is started with every inherited descriptor above stderr closed (Linux has no spawn-time close-on-exec
  default) and in its own session. A helper killed while nobody reaps it (a container whose PID 1 is not an init)
  is detected through `/proc/<pid>/stat`, not only `kill(pid, 0)`.
* A normal quit (window close, SIGTERM, SIGINT, SIGHUP) stops the helper; `kill -9` of the window does not (setting
  `engine.keep_alive_on_quit` also keeps it on a normal quit while a deck plays). A helper that dies is restarted with
  back-off; its decks come back empty.

## Audio output

* No sound card, no sound server, or a device that will not open (containers, headless boxes): the engine reports
  "No audio output" (status line, `deckhand.log`) but keeps running on miniaudio's null backend, which is paced like
  a real device. Decks play silently, the clock advances, the API and every test of the rest of the app work. The
  periodic device check (every 2 s, and whenever the shell calls `dh_app_audio_route`) retries the real device and
  switches over without a restart when one opens; while none does, the null stream is left untouched.
* The shell watches for audio devices coming and going every 2 s (ALSA card list plus the output device names the
  backends report, compared off the UI thread) and calls `dh_app_audio_route` on a change.
* The shell reports the held modifier keys with `dh_app_modifiers` (before pointer and key events, and cleared when
  the window loses focus), so Shift gives fine control on knobs and faders and Shift-click stops a sampler slot.

## Shell features (file dialogs, video output, pinch, shortcuts)

* **File and folder pickers** (`choose_file`, `choose_folder`): SDL3's dialog API (`platform/linux/shell/dialogs.cpp`), which
  uses the XDG desktop portal when there is one and falls back to zenity or kdialog. The call is modal for the core: it shows the
  dialog and keeps pumping SDL events until it is answered. No portal and no helper = the call returns "cancelled" (the user types
  the path).
* **Video output window** (`video_*`, `platform/linux/shell/video_output.cpp`): a second SDL window with an `SDL_Renderer`
  (GPU, else software) showing the BGRA picture aspect-fitted with black bars. Opened only by the explicit action, on the chosen
  display (index in `SDL_GetDisplays` order), full screen through `SDL_SetWindowFullscreen` (borderless desktop mode), Escape
  leaves full screen, a double-click toggles it, and closing the window closes the output (never the app). Callbacks may come from
  any thread: `present` copies the frame and the UI thread draws the newest one each loop turn; open, close and full screen wait
  (at most 3 s) for the UI thread. The picture is drawn without vertical sync (the main window's swap paces the loop), so a
  very fast display may show slight tearing on X11.
* **Pinch zoom** on the waveform: SDL 3.4's `SDL_EVENT_PINCH_*` (Wayland compositors with pointer-gestures, macOS-style
  trackpads) go to `dh_app_zoom` as scale-1 around the pointer. Desktops that report a touchpad pinch as Ctrl plus a fractional
  scroll (most X11 setups) are turned into the same call; a Ctrl + whole-notch wheel still zooms by steps as before.
* **Shortcuts**: every key down and up goes to `dh_app_key_event` with the USB HID usage (SDL3 scancode), the unmodified
  character (any Unicode, so accented layouts work) and the modifiers; Ctrl and Super both count as Command. Keys the keymap
  does not take go on to `dh_app_key` (arrows, Enter, Escape, Backspace, Tab) and text input. Focus loss releases held keys.

### Headless check

`platform/linux/tests/video-check.sh BUILD_DIR OUT_DIR` (needs `xvfb-run`; run in the container) starts the shell with
`DECKHAND_TEST_VIDEO=<png>`: it opens the video window, presents a 4:3 test picture, turns full screen on, sends Escape to the
window, closes it, calls `choose_file` and prints one `VIDEO-TEST` line; the PNG is a capture of the window (red left half,
blue right half, black bars 120 px wide each side). The hook is a test aid only: nothing happens without that variable.

### Manual test list (real desktops)

1. File dialog: Settings > Video (or any "Choose..." button): the native dialog opens modal to the window, a picked path
   (including non-ASCII and spaces) arrives intact, Cancel leaves the field unchanged. Try GNOME and KDE portals, and a bare
   X11 window manager with zenity.
2. Video window: nothing opens until the user turns video on and presses the open action. It opens on the chosen display
   (two monitors: pick the second), shows a loaded music video with correct colours (red and blue not swapped) and aspect
   (resize the window to wide and tall shapes), full screen toggles from the app and by double-click, Escape leaves full screen,
   closing the window leaves the app running, reopening works, and quitting the app with the window open exits cleanly.
3. Video window under Wayland: full screen and display choice (a compositor may place windows itself; note what happens).
4. Pinch: with a touchpad, a pinch over a waveform zooms it around the pointer, smoothly and in the right direction on X11
   and on Wayland; a pinch elsewhere does nothing harmful; the mouse wheel over a waveform still zooms by steps.
5. Shortcuts: play/pause, cue (hold), hot cues, loop keys, a rebound key from the keymap panel, a key while a text field has
   focus (it types), a non-US layout (AZERTY, German), Ctrl+key and Super+key, and alt-tab away while a cue key is held (the
   cue must release).
6. Drag and drop, HiDPI/fractional scaling, and a second monitor with a different scale for the video window.

## Shaped and multi-window skins

Done on X11 (`platform/linux/shell/skin_windows.*`, `x11_support.*`), following SHELL-WINDOWS.md and the macOS shell. Checked
headless with `platform/linux/tests/windows-check.sh` (Xvfb, a tiny compositing manager, `skull` skin); not yet on a real desktop.

* **Capabilities** (`probe_capabilities`, announced with `dh_app_set_capabilities` before the first frame): on X11
  `DH_CAP_MULTI_WINDOW`; `DH_CAP_TRANSPARENT` only when a compositing manager owns `_NET_WM_CM_S<n>` (no compositor: the
  shell does not announce it and cuts the windows out with the X shape extension instead); `DH_CAP_CLICK_THROUGH` when SHAPE
  works. On Wayland the shell stays in the one-window path, because a Wayland client cannot place windows (snapping, docking and
  remembered positions need it): run with `SDL_VIDEODRIVER=x11` (XWayland) for multi-window skins, or force it with
  `DECKHAND_LINUX_WINDOWS=multi` (untested). Overrides: `DECKHAND_SINGLE_WINDOW=1` (as on macOS) or
  `DECKHAND_LINUX_WINDOWS=single|multi`, `DECKHAND_LINUX_TRANSPARENCY=on|off`. A compositor started after DeckHand is not noticed
  until the next start.
* **Windows**: one `SDL_Window` per `dh_window_info` (created when first visible, destroyed when the core drops it), each with
  its own GL context created with `SDL_GL_SHARE_WITH_CURRENT_CONTEXT`, so the textures are one namespace; `Renderer` keeps the
  texture table and one small pipeline (program, vertex array, buffers) per context. Tick order is the one in SHELL-WINDOWS.md;
  uploads are applied once, then each shown, non-minimised window is drawn (premultiplied blend, clear colour from the core) and
  swapped; only the main window waits for vsync (the others swap at interval 0; a 16 ms pause paces the loop when the main window
  is hidden). Windows are ARGB (alpha size 8, `SDL_WINDOW_TRANSPARENT`) even without a compositor, so the picture's alpha is
  always there to make shapes from. Borderless, always-on-top (`floating`, pop-ups), utility (no task-bar entry) for everything
  but the main window, min/max size and aspect lock from the core, resizable only where the core says (skin windows are resized
  by the core's own grips).
* **Shape and click-through**: after a window is drawn (and twice a second, and when its size changes) the shell reads the
  alpha of the frame back; pixels below half alpha are not part of the window. That mask becomes the X *input* shape (a click
  there reaches the window behind), and without a compositor also the *bounding* shape (the window is cut out; edges are
  1-bit). `dh_app_hit_test` is called on every press and drives what the press does (the core's hit test lays the window out on
  every call, so it is not sampled per pixel). libX11 and libXext are loaded with `SDL_LoadObject`; nothing new is linked.
* **Input**: pointer, wheel, pinch and drops go to the `dh_app_window_*` call of the window the event belongs to. A press on a
  `DRAG`/`RESIZE` hit runs `dh_app_window_drag` (BEGIN/UPDATE/END with `SDL_GetGlobalMouseState` converted to desktop points
  relative to the primary display), `CONTROL` sends the pointer event, `SOLID` is swallowed. Keys stay global; the keyboard
  focus moves between the windows. Leaving a window ends its hover.
* **Positions** are remembered by the core (it saves what `DH_WE_MOVED/RESIZED` report and hands them back as
  `DH_WIN_POS_VALID`). The shell applies `move_seq` changes with `SDL_SetWindowPosition/Size`, keeps the top-left grip of a window
  on some display (`SDL_GetDisplayUsableBounds`), re-checks 300 ms after placing a window and reports where the window system put
  it, ignores its own echoes, and re-clamps every window when a display is added or removed. One scale factor (display scale over
  pixel density of the main window) converts between core points and SDL units; it is 1 on most setups.
* **Window menu equivalents**: Close = `Ctrl+W` (the focused module is hidden, a panel is dismissed, the main window asks the
  core to quit as on macOS), Minimize = `Ctrl+M`, Reset window arrangement = `Ctrl+Alt+Shift+W`; the system tray (SDL tray, needs
  AppIndicator libraries) carries a check mark per module and "Reset window arrangement" when the desktop has one. Modules are
  also reachable from the skin's own buttons and the keymap (`Mod+B` and others). The window's close button closes a module,
  and quits (after the recording question) for the main window.
* **Wayland, not done blind**: `DECKHAND_LINUX_WINDOWS=multi` installs a hit-test callback so the compositor moves a window from
  its drag region (no global pointer there, so the core's group moves and snapping are lost) and uses `SDL_SetWindowShape`; positions
  are the compositor's.
* **Check**: `platform/linux/tests/windows-check.sh BUILD_DIR OUT_DIR` (also needs `cc`; the Dockerfile has everything).
  `DECKHAND_TEST_WINDOWS=<dir>` makes the shell print `WINDOW ...` lines and write a capture per window (checkerboard behind
  the transparency) before it exits, `DECKHAND_TEST_HOLD=<s>` keeps it open for that long and dumps again.

### Manual test list (real desktop; nothing below has run)
1. GNOME/KDE on X11 and on Wayland (XWayland via `SDL_VIDEODRIVER=x11`): `ui.skin=skull` shows a skull-shaped window with soft
   edges, no frame, no title bar; the library and other modules are separate windows, no task-bar entries but the main one.
2. Drag the skull by its drag regions: the library moves along; snapping to screen edges; resize with the grip; positions come back
   after a restart; a monitor unplugged brings windows back; a second monitor with another scale.
3. Click on a transparent part of the skull: the window behind gets it (also another application's window). Hover glow ends when
   the pointer leaves.
4. With the compositor disabled (X11 session without one): the shell starts, windows are cut out with hard edges.
5. Focus: a pop-up (a skin menu) closes when the main window is clicked; `Ctrl+W` closes the library; `Ctrl+M` minimises; alt-tab
   with a cue key held releases it; always-on-top windows (sampler) stay above.
6. GPU drivers (Mesa, NVIDIA proprietary): shared contexts across windows, ARGB visuals, no flicker.

## Design choices

* **Windowing: SDL3** (zlib licence) covers X11 and Wayland, HiDPI, text input, drag and drop and OpenGL
  context creation with one code path. GL entry points are loaded through SDL, so no libGL is linked.
* **Rendering** mirrors the Metal shell: one shader (vertex colour, alpha times the texel), scissor per
  command, straight (non-sRGB) framebuffer values. It falls back to OpenGL ES 3.0 when 3.3 core is
  unavailable.
* **Text: Pango + Cairo** (Fontconfig, HarfBuzz and FreeType underneath) rather than hand-written
  FreeType/HarfBuzz: it gives shaping, bidirectional text and per-glyph font fallback (CJK, Arabic, Hebrew,
  Indic) in about 100 lines. Verified with Japanese, Korean, Arabic, Hebrew, Devanagari, Cyrillic and Greek.
* **Audio backends: miniaudio with runtime linking left on.** On Linux `MA_NO_RUNTIME_LINKING` is not
  defined (it stays on macOS), so miniaudio `dlopen`s PulseAudio (PipeWire's pulse server included), ALSA and
  JACK when the output opens. The binary needs no audio library at build or load time and works on any
  system that has one of them.
* **Decoding: FFmpeg** (`libavformat`, `libavcodec`, `libswresample`, dynamic; `libswscale` for the video decks, which decode video files and still pictures with the same libraries): MP3, AAC/M4A, FLAC, WAV,
  AIFF, Ogg Vorbis, Opus. Output is interleaved stereo float at the file's own sample rate; mono is
  duplicated.
* **MIDI: ALSA sequencer.** Every readable port of every other client is subscribed; hot-plug follows the
  system announce port (150 ms settle time). A device is named by its ALSA client name (plus the port name
  if it has several ports), so `match =` lines in controller mappings work as on macOS. PipeWire and
  JACK expose their MIDI through the same sequencer when `pipewire-alsa`/`a2jmidid` bridges are present.

## Packaging

`scripts/build-linux.sh --install PREFIX` (or `cmake --install`) produces:

    bin/deckhand  bin/deckhand-engine  bin/deckhandctl
    share/deckhand/{controllers,lang,skins}
    share/applications/deckhand.desktop      share/icons/hicolor/scalable/apps/deckhand.svg

`deckhand-engine` must stay in the same folder as `deckhand`. The desktop entry and the icon (a plain placeholder in
`platform/linux/packaging/`) are original to this project. `scripts/linux/package.sh` (run by `--package` and by the
Docker build) writes `build-linux-artifacts/deckhand-linux-x86_64.tar.gz`: that layout plus `README-linux.txt`,
which explains portable mode (an empty file `bin/portable`; data then lives in `bin/DeckHandData/`).

The tarball is **not** a static or self-contained build and not an AppImage: it is linked against the build
machine's shared libraries (Ubuntu 24.04 in the Docker build) and needs these from the distribution: SDL3 (3.2+),
Pango, PangoCairo and Cairo, FFmpeg's `libavformat`/`libavcodec`/`libavutil`/`libswresample`/`libswscale` (same major version as
at build time), `libasound2` and the C++ runtime (OpenSSL is linked in statically); Noto fonts at run time. Audio
backends are opened with `dlopen` (PulseAudio/PipeWire, ALSA, JACK). The packaging script prints the exact `ldd` list.
A distribution-independent AppImage or Flatpak, and `.deb`/`.rpm` packages, are future work.

## Licences

DeckHand is MIT. It links, dynamically, FFmpeg (LGPL 2.1+ for a distribution build without GPL options;
check your distribution's build), SDL3 (zlib), Pango/Cairo/Fontconfig/FreeType/HarfBuzz (LGPL/MPL/FTL/MIT)
and the system C++ runtime. SQLCipher (BSD, built from the vendored source in `third_party/sqlcipher`) and OpenSSL (Apache-2.0, the pinned version
from `scripts/openssl.env`, see [OPENSSL.md](OPENSSL.md)) are linked in statically. A distribution package may link the
distribution's OpenSSL instead with `DECKHAND_SYSTEM_OPENSSL=1 scripts/build-linux.sh`.
Shipping binaries that bundle these libraries must keep them replaceable (LGPL) and carry their notices.

## Known gaps

* Verified only on Ubuntu 24.04 x86-64 in a container (X11 under Xvfb, Mesa llvmpipe, no sound card so
  the null-output fallback, a fake ALSA sequencer client). Not verified: real audio output on PulseAudio, PipeWire or JACK,
  real USB controllers, Wayland, hardware GL drivers, fractional scaling, touchscreens.
* Device changes reach the engine process through its own 2 s device check, which follows a controller's audio
  interface or reopens a device that went away; a changed default sink while a device is working is not followed by
  DeckHand itself (PulseAudio and PipeWire normally move the stream for a stream on the default device; with plain
  ALSA choose the device in the audio panel). `dh_app_audio_route` only drives the in-process engine.
* Packaging is a tarball and an install layout; no AppImage, Flatpak or distribution packages yet.
* Window decorations, clipboard and an input-method preedit are those of SDL3's defaults; only committed
  text reaches the core.
