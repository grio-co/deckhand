// Keyboard input for the Windows shell: turns key messages into dh_app_key_event() calls (the core's customisable
// shortcuts, docs/SHORTCUTS.md). Mod is Ctrl on Windows. AltGr (reported by Windows as Ctrl+Alt) is not a modifier, and
// a key typed through AltGr or after a dead key never triggers a shortcut. UI thread only.
#pragma once
#include <windows.h>

#include <bitset>
#include <cstdint>

#include "deckhand/app/capi.h"

namespace deckhand::shell {

struct ModState {
  std::uint32_t mods = 0;  // DH_MOD_* (Ctrl sets DH_MOD_COMMAND | DH_MOD_CONTROL, as on Linux)
  bool altgr = false;      // the right Alt key of a layout that has AltGr is down: its Ctrl is not a Ctrl
};
ModState current_modifiers();

// USB HID usage (page 0x07) of a key from its hardware scan code (set 1) and the "extended" flag; 0 if unknown.
std::uint32_t hid_usage_from_scancode(unsigned scan, bool extended);

class KeyRouter {
 public:
  // WM_KEYDOWN / WM_SYSKEYDOWN. True when a shortcut took the key (the character messages it queued were removed from
  // the queue, so no text is typed). False: the caller continues with dh_app_key / text.
  bool key_down(dh_app* core, HWND hwnd, WPARAM vk, LPARAM lp);
  // WM_KEYUP / WM_SYSKEYUP (also keeps the modifier state of the core current).
  void key_up(dh_app* core, WPARAM vk, LPARAM lp);
  void dead_char() { dead_pending_ = true; }   // WM_DEADCHAR / WM_SYSDEADCHAR: the next key is a composition, not a shortcut
  void char_seen() { dead_pending_ = false; }  // WM_CHAR
  void release_all(dh_app* core);              // focus lost
  void sync_modifiers(dh_app* core);

 private:
  std::bitset<512> down_;  // keys whose key-down went to the core (scan code | extended << 8): their release is sent too
  bool dead_pending_ = false;
};

}  // namespace deckhand::shell
