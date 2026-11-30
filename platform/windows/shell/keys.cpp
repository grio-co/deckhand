#include "keys.hpp"

#include <cstddef>

namespace deckhand::shell {

namespace {

bool is_down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }

// Does the active keyboard layout have an AltGr key? True when some character needs Ctrl+Alt (shift state 6) to be typed.
bool layout_has_altgr() {
  static HKL cached_layout = nullptr;
  static bool cached = false;
  HKL layout = GetKeyboardLayout(0);
  if (layout == cached_layout) return cached;
  bool found = false;
  for (wchar_t c = 0x20; c < 0x180 && !found; ++c) {
    const SHORT r = VkKeyScanExW(c, layout);
    if (r == -1) continue;
    if ((HIBYTE(static_cast<WORD>(r)) & 6) == 6) found = true;
  }
  cached_layout = layout;
  cached = found;
  return found;
}

bool is_modifier_vk(WPARAM vk) {
  switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: case VK_CAPITAL: case VK_NUMLOCK: case VK_SCROLL:
      return true;
    default:
      return false;
  }
}

struct ScanHid {
  unsigned char scan, hid;
};

// Set-1 scan codes of the main block and keypad (no 0xE0 prefix) -> USB HID usages.
const ScanHid kPlain[] = {
    {0x01, 41}, {0x02, 30}, {0x03, 31}, {0x04, 32}, {0x05, 33}, {0x06, 34}, {0x07, 35}, {0x08, 36}, {0x09, 37}, {0x0A, 38},
    {0x0B, 39}, {0x0C, 45}, {0x0D, 46}, {0x0E, 42}, {0x0F, 43},
    {0x10, 20}, {0x11, 26}, {0x12, 8},  {0x13, 21}, {0x14, 23}, {0x15, 28}, {0x16, 24}, {0x17, 12}, {0x18, 18}, {0x19, 19},
    {0x1A, 47}, {0x1B, 48}, {0x1C, 40},
    {0x1E, 4},  {0x1F, 22}, {0x20, 7},  {0x21, 9},  {0x22, 10}, {0x23, 11}, {0x24, 13}, {0x25, 14}, {0x26, 15}, {0x27, 51},
    {0x28, 52}, {0x29, 53}, {0x2B, 49},
    {0x2C, 29}, {0x2D, 27}, {0x2E, 6},  {0x2F, 25}, {0x30, 5},  {0x31, 17}, {0x32, 16}, {0x33, 54}, {0x34, 55}, {0x35, 56},
    {0x37, 85}, {0x39, 44}, {0x3A, 57},
    {0x3B, 58}, {0x3C, 59}, {0x3D, 60}, {0x3E, 61}, {0x3F, 62}, {0x40, 63}, {0x41, 64}, {0x42, 65}, {0x43, 66}, {0x44, 67},
    {0x45, 83}, {0x46, 71},
    {0x47, 95}, {0x48, 96}, {0x49, 97}, {0x4A, 86}, {0x4B, 92}, {0x4C, 93}, {0x4D, 94}, {0x4E, 87}, {0x4F, 89}, {0x50, 90},
    {0x51, 91}, {0x52, 98}, {0x53, 99}, {0x56, 100},
    {0x57, 68}, {0x58, 69}, {0x64, 104}, {0x65, 105}, {0x66, 106}};

// Scan codes after the 0xE0 prefix.
const ScanHid kExtended[] = {
    {0x1C, 88}, {0x35, 84}, {0x37, 70}, {0x45, 72}, {0x47, 74}, {0x48, 82}, {0x49, 75}, {0x4B, 80}, {0x4D, 79},
    {0x4F, 77}, {0x50, 81}, {0x51, 78}, {0x52, 73}, {0x53, 76}};

// The character the key types with no modifiers on the current layout: printable ASCII only, lower case; 0 for dead keys
// and for everything else (the physical key identifies those).
std::uint32_t character_of(WPARAM vk) {
  const UINT c = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_CHAR);
  if ((c & 0x80000000u) != 0) return 0;  // dead key
  if (c < 0x20 || c >= 0x7F) return 0;
  if (c >= 'A' && c <= 'Z') return c + 32;
  return c;
}

}  // namespace

ModState current_modifiers() {
  ModState m;
  const bool lctrl = is_down(VK_LCONTROL), rctrl = is_down(VK_RCONTROL);
  const bool lalt = is_down(VK_LMENU), ralt = is_down(VK_RMENU);
  // AltGr: Windows sends a Ctrl press (the left one) together with the right Alt on layouts that have the key.
  m.altgr = ralt && lctrl && !rctrl && layout_has_altgr();
  const bool ctrl = !m.altgr && (lctrl || rctrl);
  const bool alt = !m.altgr && (lalt || ralt);
  if (is_down(VK_SHIFT)) m.mods |= DH_MOD_SHIFT;
  if (alt) m.mods |= DH_MOD_ALT;
  if (ctrl) m.mods |= DH_MOD_COMMAND | DH_MOD_CONTROL;  // Ctrl takes the role Command has on macOS
  return m;
}

std::uint32_t hid_usage_from_scancode(unsigned scan, bool extended) {
  const ScanHid* table = extended ? kExtended : kPlain;
  const std::size_t n = extended ? sizeof kExtended / sizeof kExtended[0] : sizeof kPlain / sizeof kPlain[0];
  for (std::size_t i = 0; i < n; ++i)
    if (table[i].scan == scan) return table[i].hid;
  return 0;
}

void KeyRouter::sync_modifiers(dh_app* core) { dh_app_modifiers(core, current_modifiers().mods); }

bool KeyRouter::key_down(dh_app* core, HWND hwnd, WPARAM vk, LPARAM lp) {
  const ModState ms = current_modifiers();
  dh_app_modifiers(core, ms.mods);
  if (is_modifier_vk(vk)) return false;
  const bool after_dead = dead_pending_;
  dead_pending_ = false;
  if (after_dead || ms.altgr) return false;  // composing or typing through AltGr: that is text, never a shortcut
  const unsigned scan = static_cast<unsigned>((lp >> 16) & 0xFF);
  const bool extended = ((lp >> 24) & 1) != 0;
  const bool repeat = ((lp >> 30) & 1) != 0;
  const std::uint32_t physical = hid_usage_from_scancode(scan, extended);
  const std::uint32_t character = character_of(vk);
  if (physical == 0 && character == 0) return false;
  down_.set(static_cast<std::size_t>(scan) | (extended ? 0x100u : 0u));
  const bool taken = dh_app_key_event(core, physical, character, ms.mods, true, repeat);
  if (taken) {
    // TranslateMessage queued the key's character messages before this one was dispatched: drop them.
    MSG m;
    // (two ranges: WM_SYSKEYDOWN / WM_SYSKEYUP sit between WM_DEADCHAR and WM_SYSCHAR and must stay queued)
    while (PeekMessageW(&m, hwnd, WM_CHAR, WM_DEADCHAR, PM_REMOVE)) {
    }
    while (PeekMessageW(&m, hwnd, WM_SYSCHAR, WM_SYSDEADCHAR, PM_REMOVE)) {
    }
  }
  return taken;
}

void KeyRouter::key_up(dh_app* core, WPARAM vk, LPARAM lp) {
  dh_app_modifiers(core, current_modifiers().mods);
  if (is_modifier_vk(vk)) return;
  const unsigned scan = static_cast<unsigned>((lp >> 16) & 0xFF);
  const bool extended = ((lp >> 24) & 1) != 0;
  const std::size_t idx = static_cast<std::size_t>(scan) | (extended ? 0x100u : 0u);
  if (!down_.test(idx)) return;  // its press never reached the core (composition, AltGr): nothing to release
  down_.reset(idx);
  dh_app_key_event(core, hid_usage_from_scancode(scan, extended), character_of(vk), current_modifiers().mods, false, false);
}

void KeyRouter::release_all(dh_app* core) {
  dead_pending_ = false;
  down_.reset();
  dh_app_modifiers(core, 0);
  dh_app_key_release_all(core);
}

}  // namespace deckhand::shell
