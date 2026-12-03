// Plug-in windows where the platform layer is not written yet (Windows, Linux, iOS): every call says so.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if !(defined(__APPLE__) && TARGET_OS_OSX && !defined(DECKHAND_PLUGINS_DISABLED))
#include "deckhand/plugins/editor.hpp"
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace deckhand::plugins {
namespace {
constexpr const char* kWhy = "plug-in windows are not available on this platform yet";
}
bool editors_supported() { return false; }
std::string editors_unsupported_reason() { return kWhy; }
bool editor_offscreen() { return false; }
void set_editor_offscreen(bool) {}
bool editor_open(PluginInstance*, const std::string&, std::string* err) {
  if (err) *err = kWhy;
  return false;
}
bool editor_close(PluginInstance*) { return true; }
bool editor_user_close(PluginInstance*) { return false; }
bool editor_is_open(const PluginInstance*) { return false; }
int editor_open_count() { return 0; }
void editor_close_all() {}
EditorWindowInfo editor_window_info(const PluginInstance*) { return {}; }
EditorSize editor_resize(PluginInstance*, EditorSize) { return {}; }
void set_editor_event_sink(std::function<void(const PluginInstance*, EditorEvent)>) {}
void editor_pump(double seconds) {
#if defined(__APPLE__)
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);  // iOS / plug-ins off: still a plain run-loop turn
#else
  (void)seconds;
#endif
}
namespace detail {
void editor_release(const PluginInstance*) {}
}  // namespace detail
}  // namespace deckhand::plugins
#endif
