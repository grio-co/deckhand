# Plug-in hosting (src/plugins)

Hosts third-party audio effect plug-ins so they can sit in DeckHand's effect chains. Namespace `deckhand::plugins`,
option `DECKHAND_WITH_PLUGINS` (ON everywhere except iOS) and `DECKHAND_WITH_VST3` (ON). Backends: macOS Audio Units (effects:
`aufx`, `aumf`) and VST3 (macOS, Windows, Linux; see the VST3 section).

## Pieces
- `plugin.hpp`: `PluginInfo`, `ParamInfo`, `PluginInstance` (format neutral), `scan_installed()`, `open_plugin()`.
  Each backend adds a scan function and an open function behind those two calls (`plugin.cpp`).
- `catalog.hpp`: `PluginCatalog`: scan cache (text file, version stamp = cache version + OS build + installed unit count)
  and a persistent blocklist (`<cache>.blocklist`). `refresh()` loads the cache or rescans. Scanning only reads
  component metadata (name, maker, codes, version); nothing is instantiated.
- `probe.hpp`: `probe_plugin()` (open, render one block, close), `probe_out_of_process()` (runs the
  `deckhand-plugin-probe` helper with a deadline, reports crash / timeout), `probe_catalog()` (probe all, block failures).
- `effect.hpp`: `PluginEffect`, the chain-unit adapter.
- Backend: `au.cpp` (all Audio Unit code), `backend.hpp` (private).

## Instance
`open_plugin(info, sample_rate, max_block, &err)` gives stereo in / stereo out (non-interleaved float).
`process(in, out, frames)`: in and out may alias; any frame count (split internally at `max_block`); no allocation and
no locks; a render error passes the input through and bumps `render_errors()`. `set_bypass` is a hard bypass (copy; the
unit is not run). `tail_seconds()`, `latency_seconds()/latency_frames()` are reported only: the host does not delay-compensate.
`reset()` clears delay lines and tails (not while `process` runs).

## Parameters
`params()` lists id, name, unit, min/max/default, `steps` (discrete count, 0 = continuous), `value_strings`, read-only,
logarithmic flag. `set_plain/set_norm` are lock free from any thread: the value is queued and applied at the start of the
next `process()` (or `flush_params()`); `get_*` returns the queued value if pending. `value_string(id, plain)` asks the
unit for its display text. Not mirrored: parameter changes the unit makes itself (its own automation, its editor).
Skewed AU display curves other than logarithmic are treated as linear in the normalised mapping.

## State
`save_state` / `restore_state`: opaque blob = binary property list of the Audio Unit's ClassInfo. Only valid for the unit
that wrote it, so store it with `PluginInfo::id`. `presets()` / `load_preset()` use the unit's factory presets.
`PluginEffect::save_state` prepends on/wet/send mode.

## Using the adapter in a chain
`PluginEffect` matches a chain unit: interleaved stereo float, in place, <= 512 frames per call (longer calls are split),
`set_on`, `set_wet` (0..1), `set_param(index, 0..1)`, `busy()` (on, fading or ringing; skip `run` when false), `reset()`.
Insert mode crossfades dry/wet; send mode (`set_send_mode(true)`, for echo/reverb like units) adds the wet signal and
lets the tail ring out after switch-off (capped at 10 s). To integrate: add a plug-in unit kind to the chain model that
owns a `PluginEffect` (loaded off the audio thread, like any unit prepared before the chain swap), call
`run(buf, n)` where the built-in units run, and persist `{PluginInfo::id, PluginEffect::save_state()}` in chain presets.
`fx_unit_busy` maps to `busy()`. Load failure or a blocklisted id: leave the unit as a pass-through.

## What must cross the process boundary
The engine runs in a helper process, so plug-ins load there. The UI process needs: the catalogue (`PluginInfo` list),
per unit: plug-in id, on, wet, the `ParamInfo` list (once, at load), normalised parameter values (control), state blobs
(save / restore, can be large: use a side channel not the command ring), and load result / render error count.
Instances can live in any process; nothing is global. An engine crash from a plug-in takes the engine helper down, so
probe every plug-in out of process (`probe_catalog` with the `deckhand-plugin-probe` binary next to the app) when it is
first seen, block failures, and re-probe on a version change.

## Not done this round
VST3 editor windows and presets (program lists); plug-in editor windows (generic parameters only); MIDI input for `aumf`; sidechain / more than stereo; transport position jumps and loop ranges (host tempo and beat are given, see below); delay compensation; latency-hiding; a
parameter-change listener. A UI would need: a native view (`kAudioUnitProperty_CocoaUI` / AUv3 view controller) embedded
in an NSView hosted by the app window, a main-thread run loop, and view lifetime tied to the instance. Until then render a
generic list from `params()` (sliders, stepped pickers from `value_strings`).

## Verification status
Tested only against Apple's built-in units (AUDelay, AULowpass, AUPeakLimiter) offline; no third-party plug-in has been
instantiated and nothing was played through an audio device. AUv3 app-extension plug-ins appear in the scan but are untested.

## In the application (effect chains)

Plug-ins are chain units of kind `EffectKind::Plugin` (protocol 9). The unit is opened in whichever process runs the audio (the engine
helper normally, the app in in-process mode), never on the audio thread, and the audio thread only calls `PluginEffect::run`.

- **Safety.** `plugin_host_vet(id)` (src/audio/plugin_host.cpp) resolves the id in the scan cache, refuses blocklisted ids, and before
  the first load of an id and version runs `deckhand-plugin-probe` in a throw-away process (open, render one block, close). A failure puts
  the plug-in on the blocklist (`<data>/plugins/plugins.cache.blocklist`) and comes back as the edit's error; a pass is remembered in
  `<data>/plugins/plugins.probed` so the app can probe ahead (the rescan does) and the engine does not repeat it. A missing probe helper
  refuses the load. A plug-in that crashes later still takes the engine helper down; the app restarts it and restores the chains (below).
- **Wire.** `FxChainEdit::text` carries the plug-in id for Insert / Replace / Load presets; `Set` with `field >= 16` sets plug-in parameter
  `field - 16` (normalised 0..1, lock free, no command ring). The side channel `kReqPluginOp` (`IEngine::plugin_op`) carries
  `Info` (JSON: id, name, loaded, error, render_errors, latency and every parameter with its current value and display text),
  `GetState` and `SetState` (opaque blob, at most 960 KiB). `kProtocolVersion` is 9.
- **Presets.** The engine's own chain preset names the plug-in (`"plugin": "<id>"`); `fx_chain_save_full` / `fx_chain_load_full` add the
  base64 state of every plug-in unit and restore it over the side channel. A preset naming a plug-in that is gone or blocked loads with a
  pass-through unit and the reason in the result. The app keeps named presets in `<data>/fx-presets/<name>.json`.
- **Restart.** `RemoteEngine` snapshots every edited chain (full preset, states included) a moment after the last edit and loads them
  into a fresh engine process after a restart.
- **Editor.** The chain panel (`ui.chain`, `mod+alt+shift+c`, the CHAIN button of a deck) edits the chain of deck 1..4, master, mic, sampler
  or a stem; plug-in parameters show as generic sliders with the plug-in's own value text, eight to a page. No plug-in windows.
- **Host tempo and beat.** Every block the chain unit tells the plug-in the tempo (60 x rate / frames per beat of the deck or master it runs on)
  and the beat position at the start of the block (`PluginEffect::set_transport`, `PluginInstance::set_transport`). The Audio Unit backend
  installs `kAudioUnitProperty_HostCallbacks` (beat and tempo, musical time in 4/4, transport state: playing, sample position), so a
  tempo-synced unit follows the deck. The beat advances inside long blocks. Before any tempo is told, the callbacks answer
  `kAudioUnitErr_CannotDoInCurrentContext`, as a host without a tempo would. `query_host_transport` reads the values back through the unit's own
  property (used by tests; Apple's built-in units do not use the tempo themselves). The unit's `beats` field does not apply to plug-ins.
- **Not done.** mix mode is insert (dry / wet crossfade), tails are not rung out after switch-off; the main app process does not
  carry the library-validation exception, so in in-process mode only Apple's own units load (see the signing notes in scripts/build-macos.sh).
- **Tests.** `test_plugin_chain` (Apple's delay / low-pass only: in process, through the helper, and a helper kill with restore),
  `test_chain_app`. No third-party plug-in is ever instantiated by a test; a rescan probes every installed plug-in (out of process), so tests
  do not run one.

## VST3
Backend `vst3.cpp` (+ `vst3_host.*`, the host-side COM objects), written against the plain C API header in
`third_party/vst3_c_api` (BSD-3-Clause, Steinberg Media Technologies; licence text beside it). Ids are `vst3:<32 hex digits>` (the
class id); `PluginInfo::path` is the module, `type` the class sub-categories (`Fx|Delay`).

- **Discovery** (`vst3.hpp`): `~/Library/Audio/Plug-Ins/VST3` and `/Library/...` (macOS), `%COMMONPROGRAMFILES%\VST3` and
  `%LOCALAPPDATA%\Programs\Common\VST3` (Windows), `~/.vst3`, `/usr/lib/vst3`, `/usr/local/lib/vst3` (Linux), plus any folders in
  `$DECKHAND_VST3_PATH`; sub-folders are searched, bundles are not entered. A module with `Contents/Resources/moduleinfo.json` is
  listed from that text (nothing loaded). Otherwise its factory is enumerated in the `deckhand-plugin-probe` helper
  (`--list-vst3 <module>`; found beside the running executable, `$DECKHAND_PLUGIN_PROBE` or `set_scan_helper`), so a module that
  crashes while loading costs the helper; with no helper such a module is left out (the scanning process never loads a module itself). Effect classes = category "Audio Module Class",
  sub-category `Fx` (or none), not `Instrument`.
- **Layout**: macOS bundle (`Contents/MacOS`, `bundleEntry`/`bundleExit`), Windows `Contents/<arch>-win/<name>.vst3` or a single
  DLL (`InitDll`/`ExitDll`), Linux `Contents/<arch>-linux/<name>.so` (`ModuleEntry`/`ModuleExit`). One loaded copy per module,
  unloaded with the last instance.
- **Instance**: component, then controller (the component itself, or a separate class), connection points both ways, host
  `IHostApplication` (message and attribute list creation), component handler (edits and restart flags are mirrored), initial
  controller state from the component. Main stereo in / out buses active, other buses off, 32-bit float, realtime mode, the engine
  block size and sample rate. No editor view is ever created.
- **Parameters**: hidden, program-change and bypass parameters are not listed. `set_*` writes an atomic and flags it; the next
  `process()` turns flagged values into one parameter-change point at offset 0 from a pre-allocated pool (no allocation, no lock).
  Values the plug-in writes to its output queues (and controller edits) become the visible values. The controller is brought in
  step from non-real-time calls (`value_string`, `flush_params`, `save_state`). `flush_params()` sends a zero-sample process.
- **Time**: tempo, 4/4, playing flag, musical position, bar start and a running sample position; the beat advances by itself
  between `set_transport` calls.
- **State**: blob `DHV3`, version 1, component state, controller state (separate controllers only). Valid for the same class only.
- **Latency / tail / bypass**: reported (not compensated); bypass copies and does not run the plug-in.
- **Probe**: `probe_out_of_process` now also runs on Windows; pass `PluginInfo::path` so the helper opens that module only.
- **Tests**: `tests/test_vst3_host.cpp` with the modules in `tests/vst3_fixture` (built as bundles in the build directory). Set
  `DECKHAND_VST3_NO_STANDARD=1` to keep a test from scanning the machine's own plug-in folders.
- **Not done**: presets (`IUnitInfo` program lists), sample-accurate automation, MIDI / event buses, side-chain, mono or surround
  arrangements (a plug-in that refuses stereo in / out is rejected), 64-bit processing, editor windows, `IComponentHandler`
  restart requests other than parameter values. Windows and Linux paths are written but not compiled or run here.
