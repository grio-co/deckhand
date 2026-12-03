// Shaped and multi-window skins on SDL3 + OpenGL: one OS window per core window (dh_app_windows), borderless and ARGB
// where a compositor is there, click-through from the core's hit test, dragging driven by the core. The reference is the
// macOS shell; the design is in docs/SHELL-WINDOWS.md and docs/LINUX.md.
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "deckhand/app/capi.h"
#include "renderer.hpp"

namespace deckhand::shell {

// What the shell can offer on this display server. Decided before the first window exists (SDL is initialised).
struct Capabilities {
  bool multi = false;        // one OS window per skin window
  bool transparent = false;  // windows get an alpha channel and a compositor blends it
  std::string driver;        // SDL video driver: x11, wayland ...
  std::string why;           // one line for the log: what was decided and from what
};
Capabilities probe_capabilities();

// A GL window of the shell. `share` makes its context share textures with the context that is current.
struct WindowSpec {
  std::string title = "DeckHand";
  int w = 1440, h = 900;
  bool has_pos = false;
  int x = 0, y = 0;
  bool hidden = false, borderless = false, transparent = false, utility = false, floating = false, resizable = true;
  bool share = false;
};
// Creates the window and its GL context (3.3 core, or ES 3.0 when `gles` is set; with `allow_fallback` a failed 3.3 core is
// retried as ES 3.0 and `gles` reports which one it is). The new context is current on return.
SDL_Window* create_gl_window(const WindowSpec& spec, bool& gles, bool allow_fallback, SDL_GLContext& context);

// A window's size in window units (what SDL positions) and in pixels (what the core draws).
struct Metrics {
  int w_px = 0, h_px = 0, w_u = 0, h_u = 0;
  float scale = 1, density = 1;  // density: pixels per window unit; scale: UI scale (pixel density x desktop scale)
};

class SkinWindows {
 public:
  // Called with the window's context current, after drawing and before the buffer swap.
  using DrawnHook = std::function<void(SDL_Window*, std::uint32_t core_id, bool is_main, int w_px, int h_px)>;
  struct Hooks {
    std::function<void()> sync_mods;       // the shell's idea of the held modifiers must follow SDL's
    std::function<void()> focus_lost;      // release held modifiers and keys
    std::function<void()> main_close;      // the main window's close button: ask the core, then quit
    DrawnHook drawn;
  };

  // `main_window` and `main_context` stay owned by the caller. Not copyable.
  SkinWindows(dh_app* core, Renderer& renderer, SDL_Window* main_window, SDL_GLContext main_context, bool gles, const Capabilities& caps,
              Hooks hooks);
  ~SkinWindows();
  SkinWindows(const SkinWindows&) = delete;
  SkinWindows& operator=(const SkinWindows&) = delete;

  // DH_CAP_* bits to announce with dh_app_set_capabilities.
  std::uint32_t capabilities() const { return caps_bits_; }

  // True when the event belongs to one of the skin windows.
  bool owns(SDL_WindowID id) const { return by_sdl_.count(id) != 0; }
  // Pointer, wheel, pinch, drop and window events of the skin windows. Returns true when consumed.
  bool handle_event(const SDL_Event& e);
  // One display tick: window set, per-window frames, textures once, then every window drawn.
  void tick(double dt_seconds);

  // The window-menu equivalents (keys and tray): act on the window that has the keyboard focus.
  void close_focused();
  void minimize_focused();
  void reset_arrangement();
  // Opens a file on the main window (--deck-a / --deck-b), x as a fraction of its width.
  void open_on_main(const std::string& path, float x_fraction);

  bool test_finished() const { return test_done_; }
  int test_exit_code() const { return test_exit_; }

 private:
  struct Entry;
  enum class Down { None, Control, Drag, Swallow };

  Entry* entry_of(SDL_WindowID id) const;
  Entry* focused() const;
  double unit() const;  // SDL window units per core point (display scale / pixel density of the main window)
  SDL_Point to_sdl(float x, float y) const;
  void to_core(int sx, int sy, float& x, float& y) const;
  SDL_Rect on_screen(SDL_Rect frame) const;
  bool buttons_down() const;

  void sync_windows();
  Entry* create_entry(const dh_window_info& info);
  void destroy_entry(Entry* e);
  void configure(Entry& e, const dh_window_info& info);
  void apply_frame(Entry& e, const dh_window_info& info);
  void report_geometry(Entry& e);
  void verify_geometry(Entry& e);
  void update_shape(Entry& e, const Metrics& m);
  void screens_changed();
  void build_tray();
  void self_test_tick();
  static SDL_HitTestResult SDLCALL wayland_hit(SDL_Window*, const SDL_Point*, void*);

  void pointer_down(Entry& e, const SDL_MouseButtonEvent& b);
  void pointer_up(Entry& e, const SDL_MouseButtonEvent& b);
  void pointer_motion(Entry& e, const SDL_MouseMotionEvent& m);
  void window_event(Entry& e, const SDL_Event& ev);
  void drag(Entry& e, dh_drag_phase phase);
  std::uint32_t drag_mods() const;

  dh_app* core_;
  Renderer& renderer_;
  SDL_Window* main_window_;
  SDL_GLContext main_context_;
  bool gles_;
  Capabilities caps_;
  Hooks hooks_;
  std::uint32_t caps_bits_ = 0;
  bool x11_shape_ = false;     // the X SHAPE extension is usable
  bool sdl_shape_ = false;     // else: SDL_SetWindowShape (Wayland, transparent windows only)
  bool wayland_ = false;
  bool vsync_ = false;
  bool first_tick_ = true;

  std::map<std::uint32_t, std::unique_ptr<Entry>> entries_;  // by core window id
  std::map<SDL_WindowID, Entry*> by_sdl_;
  std::vector<Entry*> order_;
  std::uint32_t main_id_ = 0;
  std::uint64_t tick_no_ = 0;
  std::uint64_t last_tick_ms_ = 0;
  bool drag_active_ = false;
  std::vector<dh_window_info> infos_;
  struct Pending {
    std::string path;
    float fx;
  };
  std::vector<Pending> pending_files_;

  // Window menu (system tray) when the desktop has one.
  SDL_Tray* tray_ = nullptr;
  bool tray_failed_ = false;
  std::string tray_signature_;
  std::vector<std::uint32_t> tray_ids_;

  // Self test (DECKHAND_TEST_WINDOWS=<dir>): prints WINDOW lines and writes one capture per window.
  std::string test_dir_;
  int test_hold_ms_ = 0;
  bool test_done_ = false;
  int test_exit_ = 0;
  bool test_dump_pending_ = false;
  std::string test_phase_;
  std::uint64_t test_start_ms_ = 0;
  bool test_first_dumped_ = false;
};

}  // namespace deckhand::shell
