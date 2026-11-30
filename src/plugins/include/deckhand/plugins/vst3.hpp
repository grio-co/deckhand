// VST3 module discovery (the part of the VST3 backend the tests and tools use directly). Everything else goes through
// scan_installed() / open_plugin() in plugin.hpp.
#pragma once
#include <string>
#include <vector>

#include "deckhand/plugins/plugin.hpp"

namespace deckhand::plugins {

// The standard per-platform VST3 folders (left out when $DECKHAND_VST3_NO_STANDARD is set, for tests) plus every folder named
// in $DECKHAND_VST3_PATH (path-list separator).
//   macOS    /Library/Audio/Plug-Ins/VST3, ~/Library/Audio/Plug-Ins/VST3
//   Windows  %COMMONPROGRAMFILES%\VST3, %LOCALAPPDATA%\Programs\Common\VST3
//   Linux    ~/.vst3, /usr/lib/vst3, /usr/local/lib/vst3
std::vector<std::string> vst3_search_dirs();

// Lists the audio effect classes of every `*.vst3` module under `dirs` (sub-folders are searched, bundles are not
// entered). A module with Contents/Resources/moduleinfo.json is read as text. Otherwise, when `allow_load`, its factory is
// enumerated in the scan helper process (see set_scan_helper) or, with no helper, in this one; without `allow_load` such a
// module is skipped (nothing of it is ever loaded). Results are not de-duplicated or blocklisted.
std::vector<PluginInfo> vst3_scan_folders(const std::vector<std::string>& dirs, bool allow_load);

// Loads the module in this process and lists its effect classes. False with *err on failure.
bool vst3_list_module(const std::string& module_path, std::vector<PluginInfo>& out, std::string* err = nullptr);

}  // namespace deckhand::plugins
