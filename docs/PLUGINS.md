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
MIDI input for `aumf`; sidechain / more than stereo; transport position jumps and loop ranges (host tempo and beat are given, see below); delay compensation; latency-hiding; a
parameter-change listener outside the plug-in's own window (see "Plug-in windows"). Plug-in windows exist on macOS; elsewhere the chain panel's generic parameter list is the only editor.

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
  or a stem; plug-in parameters show as generic sliders with the plug-in's own value text, eight to a page; a plug-in with its own window gets an Open window button (see "Plug-in windows").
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
- **Not done**: sample-accurate automation, MIDI / event buses, side-chain, mono or surround
  arrangements (a plug-in that refuses stereo in / out is rejected), 64-bit processing, editor windows on Windows and Linux, `IComponentHandler`
  restart requests other than parameter values. Windows and Linux paths are written but not compiled or run here.

## Plug-in windows (macOS)

In the app: the chain panel shows an Open window / Close window button on a plug-in unit that reports `"editor": "yes"` or `"maybe"` (Info JSON; `editor_open` is its state, `editor_reason` why not); REST `GET` / `POST /v1/fx/chains/{target}/units/{id}/plugin/window`. In process mode the app's own main loop (the shell's) is the window system's loop, and the app calls `plugin_host_editor_recover()` once at start.

A hosted plug-in can show its own window: Audio Units (a Cocoa view factory, `kAudioUnitProperty_CocoaUI`, or an AUv3 view
controller, `kAudioUnitProperty_RequestViewController`) and VST3 (`IEditController::createView("editor")`, platform type `NSView`).
A plug-in with neither stays editable through the chain panel's generic parameter list; opening its window answers "this plug-in
has no window". Windows and Linux build a stub: every call reports "plug-in windows are not available on this platform yet".

**Pieces.** `plugin.hpp`: `PluginEditor` (the plug-in's view: `attach(parent NSView*)`, `size`, `resizable`, `constrain`,
`host_resized`, `close`, `on_plugin_resize`) made by `PluginInstance::create_editor`, plus `editor_support()` (No / Maybe / Yes) and
`set_edit_listener()`. `editor.hpp` (+ `editor_mac.mm`, `au_editor.mm`, `editor_stub.cpp`): the window service. `fx_plugin.*`:
`fx_plugin_editor_open/close/json`, the unit to window mapping, events. `plugin_host.*`: crash containment and the notifier. Engine:
`PluginOpKind::EditorOpen / EditorClose / EditorQuery` over `kReqPluginOp`, events `kEvPluginEditor`; protocol 13.

**Where the view lives, and the faceless helper.** A plug-in's view must be created in the process that hosts the instance, which is the
engine helper (`deckhand-engine`) normally and the application in in-process mode. The helper is faceless: it is not an application and
its main thread only runs a CoreFoundation run loop (CoreMIDI). Decision: it stays that way until the first window is asked for. Then, on its
main thread, it creates the `NSApplication` and sets the activation policy to *accessory* (no Dock icon, no menu bar, never frontmost by itself;
no Info.plist key is needed, the policy is set in code). From then on `Host::run` calls `plugins::editor_pump`, which runs the
AppKit event loop in 20 ms turns instead of the plain run loop (CoreMIDI notifications arrive through the same loop). Each window is an
`NSPanel` (utility style, floating, non-activating, titled with the plug-in name, resizable when the plug-in says it can be). A non-activating panel
means a click in a plug-in window does not pull the helper to the front or take the keyboard from the DeckHand window; if a plug-in needs
text entry the panel becomes key only when a text field asks for it (`becomesKeyOnlyIfNeeded`).
Handler threads (the control socket) never touch AppKit: `editor_open` and friends hand a job to the main thread (`dispatch_async` on the main
queue) and wait with a deadline (5 s); a main thread that does not answer yields the error "the process's main thread did not answer in time",
the late job is cancelled, nothing is half done. Audio never calls any of it: the audio thread only runs `PluginEffect::run`; the window
code takes no lock the audio thread takes (the VST3 `process()` try-locks one mutex that only a parameter flush from another thread holds, and passes the block through if it is busy, never waits).

**Lifetime.** A window closes when: the user closes it (event `ClosedByUser`, the panel is torn down on the next turn, not inside its own
close), the unit is removed or the chain is cleared or replaced (the instance destructor closes its window first: the plug-in view is
removed and released before the plug-in is terminated), the sample rate changes (the plug-in is reopened), the UI detaches or another UI
attaches (the engine closes every window), the engine is told to quit, or the helper dies. VST3 order: `removed()`, `setFrame(nullptr)`,
release the view, then the controller terminates. Resizes: the host's constraint (`checkSizeConstraint`) and `onSize` for user drags;
`IPlugFrame::resizeView` (an AU view changing its own frame) resizes the panel and the plug-in is told the size it got.

**Parameter edits.** VST3: `performEdit` through the host's `IComponentHandler` updates the parameter mirror (what `get_norm` and the Info
op return) and queues the value for the processor; `save_state` now flushes queued values to the processor first (a zero-sample process
call, serialised against `process()` with the try-lock above), so a unit that is switched off still saves the edit. AU: values are read live from the unit; a parameter event
listener (coalesced to 10 Hz) only says "something changed". Either way the engine tells the UI process with `kEvPluginEditor` (what = 2), which
marks that chain for a fresh snapshot, so the restart path and "save chain" capture the edit. Changes the plug-in keeps entirely inside
itself (a sample it loaded, a preset browser) are not seen by the host until the next chain snapshot reads the plug-in's state (any chain edit,
or closing the window).

**Crash containment.** The plug-in's UI code runs inside the engine helper, so a view that crashes takes the helper down. The existing path
recovers: `RemoteEngine` restarts the helper and restores the chains from its snapshot, so the plug-in unit, its parameters and its state as of the last
snapshot come back and the audio resumes; what the user loses is the gap while the helper restarts (the decks stop and "load your tracks
again" applies, as for any engine restart), every open plug-in window (the UI gets `UiRequest::PluginEditorsReset`), and state the plug-in held only inside its
window since the last snapshot. To stop the same crash repeating, while a window is open the plug-in id is listed in
`<data>/plugins/plugins.editor.open`; a process that finds that file at start-up (`plugin_host_editor_recover`, called by the helper) knows the last one died
with that window open and moves the id to `plugins.editor.blocklist`: its window is refused ("this plug-in's window crashed the audio engine earlier ...")
while its audio and the generic parameter list keep working. `plugin_host_editor_unblock(id)` lifts it (Settings, "Plug-in windows", Re-enable plug-in windows; the app also clears the engine's list through the same folder). No probe opens a window, so a plug-in is
trusted with its window only by user action.

**Testing.** `DECKHAND_EDITOR_OFFSCREEN=1` (or `set_editor_offscreen(true)`): the panel is created, the view attached and laid out, but it is never
ordered on screen, the process gets the *prohibited* activation policy (no Dock tile, never active). `tests/test_plugin_editor.cpp`
(VST3 fixture with a view, Apple's own units) and `tests/test_plugin_editor_engine.cpp` (in-process engine and helper, crash recovery) use it. The fixture
(`tests/vst3_fixture`) has a view whose `attached`, `onSize`, `removed`, `setFrame` are counted, and test hooks that act like the user (`dh_fixture_edit`:
begin / perform / end edit, `dh_fixture_request_resize`: `resizeView`). Never run these against an installed plug-in.

**Not verified here.** Real third-party plug-in windows (none is opened by any test); a visible, on-screen panel and its focus behaviour (keyboard entry
into a plug-in's text field in a non-activating panel, click-through, window level over a full-screen DeckHand window); the AUv3 view controller path and
`kAudioUnitProperty_RequestViewController` with a real extension; VST3 `IPlugViewContentScaleSupport` (Retina scale is handled by the NSView itself); IRunLoop
on Linux; the user-closing path in the helper process (tested in process only); the 5 s main-thread timeout path.

## Presets (programs and preset files)

Two kinds, both for VST3 (all platforms) and Audio Units (macOS), both only through the plug-in operations of the engine process
(`PluginOpKind`, protocol 14, no new request), so a plug-in that crashes while a preset loads costs the helper and is restored like any
other plug-in crash (the chain snapshot is marked dirty after a program or preset load, so the restart path carries it).

**Programs (factory presets).** `PluginInstance::presets()` lists them, `load_preset(number)` selects one, `current_preset()` says which
(-1 unknown). VST3: the controller's parameter flagged `kIsProgramChange` (it is not in `params()`), its unit's program list read through
`IUnitInfo` (`getUnitInfo` -> `programListId` -> `getProgramListInfo` / `getProgramName`; the interface is asked of the controller, then of
the component). Selecting sets that parameter on the controller and sends one parameter-change point to the processor (a zero-sample flush),
then re-reads the controller's values. A plug-in with program lists but no program-change parameter lists nothing (it could not be selected).
Audio Unit: `kAudioUnitProperty_FactoryPresets` and `kAudioUnitProperty_PresentPreset`. After either, `save_state` returns the state an
edit of the same values would (tested byte for byte), so the chain's saved state, the chain presets and the restart snapshot need no new field.

**Preset files** (`preset.hpp`, `preset.cpp`). `PluginInstance::save_preset_file(path, name, &err)` / `load_preset_file(path, &err)`.
- `.vstpreset`: header (`VST3`, int32 version 1, 32 ASCII hex digits of the class id, int64 offset of the chunk list), chunks, then the list
  (`List`, int32 count, per chunk a 4 character id, int64 offset and size); little endian. Written: `Comp` (component state), `Cont`
  (controller state, only for a separate controller), `Info` (XML meta data: plug-in name and preset name). Read: `Comp` (required), `Cont`,
  `Info`; other chunks (`Prog`) are ignored. The class id must match the plug-in (case-insensitive). A load goes through the same
  `restore_state` a chain restore uses, so the result is the state the chain stores. `vst3_preset_decode` checks every offset and size against
  the buffer, caps the file at 16 MiB and 64 chunks, and refuses truncated, damaged and foreign files with a reason; it never reads out of range.
  The format description was taken from the format's public documentation (it is not part of the C API header); the codec is original code.
- `.aupreset`: the unit's `ClassInfo` dictionary as an XML property list, `name` set to the preset name. A load checks that `type`,
  `subtype` and `manufacturer` are the unit's own, then sets `kAudioUnitProperty_ClassInfo`.
- Writes go through a temporary file and a rename; folders are created on demand.

**Where preset files are.** `preset_folders(info)`: `$DECKHAND_PRESET_PATH` first (scope `override`: the test hook, and writes go to its first
folder), then unless `$DECKHAND_VST3_NO_STANDARD` is set: macOS `~/Library/Audio/Presets/<maker>/<plug-in>` (user) and `/Library/Audio/Presets/...`
(system); Windows `Documents\VST3 Presets\<maker>\<plug-in>` and `%PROGRAMDATA%\VST3 Presets\...`; Linux `~/.vst3/presets/...`,
`/usr/local/share/vst3/presets/...`, `/usr/share/vst3/presets/...`. `list_preset_files` scans them read-only (three levels, 2000 files, the
format's extension), `preset_save_path` turns a bare name (sanitised: no separators, no leading dots) into `<first override or user folder>/<name><ext>`
or accepts a path with separators (extension added when missing).

**Engine operations** (`IEngine::plugin_op`, `target` / `id` name the plug-in unit; `data` is the request argument):
| kind | request `data` | reply `data` |
|---|---|---|
| `ProgramList` | | `{"supported":bool,"current":n,"programs":[{"number":0,"name":"Flat"},...]}` |
| `ProgramSelect` | program number, decimal | |
| `PresetList` | | `{"extension":".vstpreset","folders":[{"path","scope"}],"presets":[{"name","path","scope"}]}` |
| `PresetLoad` | file path | |
| `PresetSave` | bare name or file path | path written |
Failures come back as `ok = false` with a reason (`bad program number`, `this preset was made for a different plug-in`, `the preset file is
truncated ...`). In `RemoteEngine`, a successful `ProgramSelect` / `PresetLoad` marks the chain for a fresh snapshot.

**Tests.** `test_plugin_presets`: the codec (round trip, a file built byte by byte, every truncation, field damage, 4000 random mutations,
noise), folders and names, the fixture module's programs (list, select, sound, state equal to the same edit, single-component class), preset
files (save, load, state equal, hand-built and lower-case-id files, refusals leave the state untouched), the same through the in-process engine
and the engine helper process (including a preset whose state crashes the fixture while loading: the helper restarts, the chain and the
program selected before come back), and Apple's delay / low-pass for `.aupreset` (macOS). The fixture (`tests/vst3_fixture`) has `IUnitInfo`
with a "Programs" unit holding three programs (Flat, Boost, Cut) and a program-change parameter; a component state with gain 0.4242 crashes
it on `setState` (test hook). No machine folder or plug-in is read: `DECKHAND_VST3_NO_STANDARD=1`, `DECKHAND_PRESET_PATH` points into the
test's temporary folder.

**Not done / not verified.** Programs of a plug-in with several program lists (only the list of the program-change parameter's unit is used);
`IProgramListData` (program data as files), `Prog` chunks; user presets that live inside a plug-in (its own browser); `.fxp` / `.fxb`; no
third-party plug-in's presets were read or written (none is ever loaded by a test); Windows and Linux paths are written but not compiled here;
macOS system folders were never scanned by a test.
