// Plug-in windows: shows a hosted plug-in's own view in a floating utility panel (macOS; elsewhere every call reports
// "plug-in windows are not available on this platform yet"). See docs/PLUGINS.md, "Plug-in windows".
//
// Threads. The plug-in's view must be created, used and destroyed on the process's main thread (AppKit). Every function here
// may be called from any thread: off the main thread it is handed to the main thread and waits (at most
// kEditorMainThreadWaitMs) for the answer, so the caller needs a main thread that keeps running its run loop (the engine
// helper does: Host::run calls editor_pump; the application's own main loop does). Audio never calls anything here.
// If the main thread does not answer in time the call fails with a reason and does nothing (a late job is cancelled).
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "deckhand/plugins/plugin.hpp"

namespace deckhand::plugins {

constexpr int kEditorMainThreadWaitMs = 5000;

// True when this build can show plug-in windows at all.
bool editors_supported();
// Why not, or "" when supported.
std::string editors_unsupported_reason();
// Tests: when true (env DECKHAND_EDITOR_OFFSCREEN set and not "0", or set_editor_offscreen(true)) the panel is created and
// the plug-in's view attached and laid out, but the panel is never ordered on screen, the application never becomes
// active and never gets a Dock icon (activation policy Prohibited). Nothing appears, no focus moves.
bool editor_offscreen();
void set_editor_offscreen(bool on);

// Opens the window for `inst` titled `title` (already open: brings it to the front). False with *err when the plug-in has no
// window, refuses to attach, or the main thread did not answer.
bool editor_open(PluginInstance* inst, const std::string& title, std::string* err);
// Closes the window (no-op when none). True when no window of `inst` remains afterwards.
bool editor_close(PluginInstance* inst);
bool editor_is_open(const PluginInstance* inst);
int editor_open_count();
void editor_close_all();  // shutdown: every window, the plug-in views detached first

struct EditorWindowInfo {
  bool open = false;
  bool visible = false;    // ordered on screen (false when offscreen)
  EditorSize content;      // the view's size in points
  EditorSize min, max;     // 0 = none
  bool resizable = false;
  std::string title;
};
EditorWindowInfo editor_window_info(const PluginInstance* inst);
// Tests / hosts: asks the window to take a new content size as if the user dragged it (goes through the plug-in's size
// constraint); returns the size applied, or {0,0} when no window.
EditorSize editor_resize(PluginInstance* inst, EditorSize want);

// Tests: does what the window's close button does (the user closing it); the teardown runs on the main thread's next turn
// (editor_pump), then the sink hears ClosedByUser. False when no window.
bool editor_user_close(PluginInstance* inst);

enum class EditorEvent : std::uint8_t {
  ClosedByUser = 0,  // the user closed the window
  ClosedByHost,      // the host closed it (slot removed, chain cleared, instance destroyed, shutdown)
  Edited             // the plug-in changed one of its own parameters (any thread, may come in bursts)
};
// One process-wide sink (set once at start-up; empty = none). Called on the main thread for the Closed* events and on any
// thread for Edited; never with a lock of this module held. `inst` is only an identity: do not call into it.
void set_editor_event_sink(std::function<void(const PluginInstance* inst, EditorEvent)> sink);

// Main thread: lets the window system run for up to `seconds` (events, resizes, queued work from other threads). Without
// any window open this is a plain run-loop turn. The engine helper calls it from its main loop.
void editor_pump(double seconds);

namespace detail {
// Backends call this first thing in their destructors: closes the window of `inst` (waits for the main thread). If the main
// thread does not answer within kEditorMainThreadWaitMs the window is left to its fate and destruction goes on.
void editor_release(const PluginInstance* inst);
}  // namespace detail

}  // namespace deckhand::plugins
