#pragma once
// Where the audio process finds, vets and records third-party plug-ins. The engine (in whichever process runs the audio)
// and the app share one folder: the scan cache, the blocklist and the list of plug-ins that passed an out-of-process
// probe. Nothing here instantiates a plug-in in this process.
#include <functional>
#include <string>
#include <vector>

#include "deckhand/plugins/plugin.hpp"

namespace deckhand {

// Folder for plugins.cache, plugins.cache.blocklist and plugins.probed (created on demand). Normally <data dir>/plugins;
// the engine helper sets it from --data-dir, the app from its data dir. Unset: plug-ins cannot be loaded.
void plugin_host_set_dir(const std::string& dir);
std::string plugin_host_dir();
// The probe helper executable. Default: deckhand-plugin-probe next to the running executable (the DECKHAND_PLUGIN_PROBE
// environment variable overrides it, for tests).
void plugin_host_set_probe_exe(const std::string& exe);
std::string plugin_host_probe_exe();

// Resolves `id` to a scanned plug-in and makes sure it is safe to load: refuses blocklisted ids, and before the first
// load of an id/version probes it in a throw-away process (open, render one block, close). A failing plug-in goes on the
// blocklist and the reason comes back in `error`. A pass is remembered in plugins.probed (so the app can probe ahead of time
// and the engine does not repeat it). May take seconds the first time; never call it from the audio thread.
bool plugin_host_vet(const std::string& id, plugins::PluginInfo& out, std::string& error);
// Same checks without loading: true when the id is known, not blocked, and already probed OK.
bool plugin_host_is_vetted(const std::string& id);

// ---- plug-in windows: crash containment ----
// A plug-in's own window runs the plug-in's UI code inside the audio process, so a crash there takes the process down. While a
// window is open its plug-in id is listed in <folder>/plugins.editor.open; when a process starts and finds that file it knows
// the previous one died with those windows open, and plugin_host_editor_recover() moves the ids to
// <folder>/plugins.editor.blocklist (windows disabled for them; the plug-in itself still loads and the generic parameter list
// still works). Call it once at start-up of the audio process (the engine helper does; so should an in-process host).
// With no folder set (tests) everything is allowed and nothing is recorded.
bool plugin_host_editor_allowed(const std::string& id, std::string& error);
void plugin_host_editor_mark(const std::string& id, bool open);
std::vector<std::string> plugin_host_editor_recover();
void plugin_host_editor_unblock(const std::string& id);  // clears one id (or all with an empty id)

// What happened to a unit's plug-in window (see fx_plugin_editor_set_notify): 0 closed by the user, 1 closed by the host,
// 2 the plug-in changed a parameter itself. One notifier per process (the engine helper installs it and turns the calls into
// kEvPluginEditor wire events).
using PluginEditorNotify = std::function<void(int target, int unit_id, int what)>;
void plugin_host_editor_set_notify(PluginEditorNotify fn);
void plugin_host_editor_close_all();  // every plug-in window of this process (waits for the main thread, at most 5 s)

}  // namespace deckhand
