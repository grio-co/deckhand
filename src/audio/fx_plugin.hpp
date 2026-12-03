#pragma once
// Plug-in chain unit (internal): what an FxUnit of kind EffectKind::Plugin owns. The plug-in is opened off the audio
// thread (Engine::chain_edit, in whichever process runs the audio), then the unit travels through the chain swap like any
// other; the audio thread only calls PluginEffect::run, which allocates nothing and takes no lock.
#include <functional>
#include <string>

#include "deckhand/audio/engine.hpp"
#include "deckhand/plugins/effect.hpp"

namespace deckhand {

struct FxUnit;
struct FxCtx;

struct PluginSlot {
  plugins::PluginInfo info;
  plugins::PluginEffect eff;
  bool loaded = false;
  std::string error;  // why it did not load (the unit then passes audio through)
  double sr = 0;
};

// Opens `info` for the unit at sample rate `sr` (non-real-time). On failure the slot stays attached, unloaded, with the
// reason in slot->error; the unit then passes audio through. Returns loaded.
bool fx_plugin_attach(FxUnit& u, const plugins::PluginInfo& info, double sr, std::string& error);
// Device rate changed: reopens the plug-in at the new rate keeping its state (non-real-time, device stopped).
void fx_plugin_rate(FxUnit& u, double sr);
// Real-time: runs the unit's plug-in in place.
// The tempo (from cx.bf) and cx.beat_pos are handed to the plug-in as its host tempo and beat position.
void fx_plugin_run(FxUnit& u, const FxCtx& cx, float* buf, int n);
bool fx_plugin_busy(const FxUnit& u);
// JSON for PluginOpKind::Info.
std::string fx_plugin_info_json(const FxUnit& u);
bool fx_plugin_get_state(FxUnit& u, std::string& out, std::string& error);
bool fx_plugin_set_state(FxUnit& u, const std::string& blob, std::string& error);
bool fx_plugin_set_param(FxUnit& u, int index, double norm);

// ---- programs and preset files (docs/PLUGINS.md "Presets"); non-real-time, any thread ----
// ProgramList JSON {"supported":bool,"current":n,"programs":[{"number":0,"name":"..."}]}; supported = the plug-in lists programs
// it can select. All of these fail with a reason when the plug-in is not loaded.
bool fx_plugin_programs_json(FxUnit& u, std::string& out, std::string& error);
bool fx_plugin_program_select(FxUnit& u, const std::string& number_text, std::string& error);
// PresetList JSON {"extension":".vstpreset","folders":[{"path","scope"}],"presets":[{"name","path","scope"}]}: read-only scan.
bool fx_plugin_presets_json(FxUnit& u, std::string& out, std::string& error);
bool fx_plugin_preset_load(FxUnit& u, const std::string& path, std::string& error);
// `name_or_path` is a bare name (saved in the first writable preset folder) or a file path; `written` gets the path.
bool fx_plugin_preset_save(FxUnit& u, const std::string& name_or_path, std::string& written, std::string& error);

// ---- plug-in windows (docs/PLUGINS.md "Plug-in windows"); all non-real-time, any thread ----
// Opens the unit's plug-in window in this process (hands the work to the main thread and waits, see plugins/editor.hpp).
// `target` / `unit_id` are remembered so window events can name the unit. Refused for plug-ins whose window crashed the
// process before (plugin_host_editor_*). Fails with a reason ("this plug-in has no window", ...) otherwise.
bool fx_plugin_editor_open(FxUnit& u, int target, int unit_id, std::string& error);
bool fx_plugin_editor_close(FxUnit& u);  // true when no window of the unit remains
// JSON for PluginOpKind::EditorQuery: {"supported":bool,"support":"yes|maybe|no","reason":"","open":bool,"visible":bool,"width":n,"height":n,"resizable":bool}
std::string fx_plugin_editor_json(const FxUnit& u);
// What happened to a unit's window: 0 closed by the user, 1 closed by the host (unit removed, chain cleared, rate change,
// shutdown), 2 edited (the plug-in changed a parameter itself; may be frequent). Called on the main thread for 0 / 1 and any
// thread for 2, never with an engine lock held. One notifier per process; set it before the first editor opens.
using FxEditorNotify = std::function<void(int target, int unit_id, int what)>;
void fx_plugin_editor_set_notify(FxEditorNotify fn);
void fx_plugin_editor_close_all();  // shutdown

}  // namespace deckhand
