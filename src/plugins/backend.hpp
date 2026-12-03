// Private: what a format backend provides. plugin.cpp dispatches on PluginInfo::format.
#pragma once
#if defined(__APPLE__)
#include <TargetConditionals.h>
#else
#define TARGET_OS_OSX 0
#endif
#include "deckhand/plugins/plugin.hpp"

#if defined(__APPLE__) && TARGET_OS_OSX && !defined(DECKHAND_PLUGINS_DISABLED)
#define DH_PLUGINS_AU 1
#else
#define DH_PLUGINS_AU 0
#endif

// VST3: one portable C-API backend (macOS bundles, Windows DLLs, Linux shared objects). DECKHAND_VST3_DISABLED = off.
#if !defined(DECKHAND_VST3_DISABLED) && (defined(_WIN32) || defined(__linux__) || (defined(__APPLE__) && TARGET_OS_OSX))
#define DH_PLUGINS_VST3 1
#else
#define DH_PLUGINS_VST3 0
#endif

namespace deckhand::plugins {
std::vector<PluginInfo> vst3_scan();
std::string vst3_fingerprint();
std::unique_ptr<PluginInstance> vst3_open(const PluginInfo& info, double sr, int max_block, std::string* err);
// Fills `out` for the class `id` ("vst3:<hex>") of the module at `path` (loads that module in this process only).
bool vst3_describe(const std::string& path, const std::string& id, PluginInfo& out, std::string* err);
// The helper's `--list-vst3 <module>` mode: prints one "C\t..." line per effect class; returns the exit code.
int vst3_list_main(const std::string& module);
// Runs `exe args...` with stdout captured, killed after timeout_ms. Returns "" when the child exited normally (exit code in
// *code, output in *out), else a reason ("crashed (signal 11)", "timed out", "cannot start probe helper").
std::string run_helper(const std::string& exe, const std::vector<std::string>& args, int timeout_ms, std::string* out, int* code);
std::vector<PluginInfo> au_scan();
std::string au_fingerprint();
std::unique_ptr<PluginInstance> au_open(const PluginInfo& info, double sr, int max_block, std::string* err);
std::string fourcc_text(std::uint32_t code);
#if DH_PLUGINS_AU
// au_editor.mm: the Audio Unit's own view (v2 Cocoa view factory or v3 view controller). `unit` is an AudioUnit.
EditorSupport au_editor_support(void* unit, std::string* reason);
std::unique_ptr<PluginEditor> au_make_editor(void* unit, std::string* err);
#endif
}  // namespace deckhand::plugins
