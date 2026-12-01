// Plug-in preset files: the VST3 preset file format (.vstpreset) and where preset files live, for every format. The
// per-plug-in work (reading a plug-in's state, handing a state back) is in the backends, see PluginInstance::save_preset_file
// / load_preset_file. See docs/PLUGINS.md, "Presets".
//
// .vstpreset layout (little endian; written from the format's public description):
//   header   "VST3", int32 version (1), 32 ASCII hex digits (the plug-in class id), int64 offset of the chunk list
//   chunks   raw bytes, back to back after the 48 byte header
//   list     "List", int32 count, then per chunk: 4 character id, int64 offset, int64 size
//   ids      "Comp" the component state, "Cont" the controller state, "Info" XML meta data, "Prog" program data (read, kept
//            out of the result, never written)
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "deckhand/plugins/plugin.hpp"

namespace deckhand::plugins {

struct Vst3PresetFile {
  std::string class_id;                  // 32 hex digits, upper case on write, as read on decode (normalised to upper case)
  std::vector<std::uint8_t> component;   // "Comp" (required)
  std::vector<std::uint8_t> controller;  // "Cont" (empty = none)
  std::string info_xml;                  // "Info" (empty = none)
};
constexpr std::size_t kVst3PresetMax = 16u << 20;  // files over 16 MiB are refused

std::vector<std::uint8_t> vst3_preset_encode(const Vst3PresetFile& f);
// False with *err for anything that is not a well formed preset (truncated, bad offsets, no component state, ...).
// Never reads outside [data, data + size).
bool vst3_preset_decode(const std::uint8_t* data, std::size_t size, Vst3PresetFile& out, std::string* err);
// "Info" chunk text for a preset called `name` of plug-in `plugin_name` (XML, escaped).
std::string vst3_preset_info_xml(const std::string& plugin_name, const std::string& name);

struct PresetFile {
  std::string name;   // file name without extension
  std::string path;
  std::string scope;  // "override" ($DECKHAND_PRESET_PATH, used by tests), "user", "system"
};
// ".vstpreset" or ".aupreset".
std::string preset_extension(Format f);
// Folders searched for this plug-in's preset files, in order, with their scope. $DECKHAND_PRESET_PATH (path-list separated)
// comes first; the standard folders follow unless $DECKHAND_VST3_NO_STANDARD is set:
//   macOS    ~/Library/Audio/Presets/<maker>/<plug-in>, /Library/Audio/Presets/<maker>/<plug-in>
//   Windows  Documents\VST3 Presets\<maker>\<plug-in>, %PROGRAMDATA%\VST3 Presets\<maker>\<plug-in>
//   Linux    ~/.vst3/presets/<maker>/<plug-in>, /usr/local/share/vst3/presets/..., /usr/share/vst3/presets/...
std::vector<std::pair<std::string, std::string>> preset_folders(const PluginInfo& info);
// Read-only scan of those folders (sub-folders up to three levels, at most 2000 files); never creates anything.
std::vector<PresetFile> list_preset_files(const PluginInfo& info);
// Where a save goes: a bare name becomes <first writable folder>/<name><ext> (the override folder when set, else the user
// folder); a string with a path separator is taken as the file path (the extension is added when missing). Empty with *err
// for an unusable name.
std::string preset_save_path(const PluginInfo& info, const std::string& name_or_path, std::string* err);
// File helpers (UTF-8 paths, error_code based).
bool preset_read_file(const std::string& path, std::vector<std::uint8_t>& out, std::string* err);
bool preset_write_file(const std::string& path, const std::uint8_t* data, std::size_t n, std::string* err);  // creates folders, writes via a temp file

}  // namespace deckhand::plugins
