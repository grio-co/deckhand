#include "skin_windows.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "window_icon.hpp"
#include "x11_support.hpp"

namespace deckhand::shell {
namespace {

bool has(std::uint32_t flags, std::uint32_t bit) { return (flags & bit) != 0; }

bool debug_log() {
  static const bool on = [] {
    const char* v = std::getenv("DECKHAND_LOG");
    return v && (std::strcmp(v, "debug") == 0 || std::strcmp(v, "trace") == 0);
  }();
  return on;
}
#define DH_DEBUG(...)                         \
  do {                                        \
    if (debug_log()) {                        \
      std::fprintf(stderr, "[shell] " __VA_ARGS__); \
      std::fputc('\n', stderr);               \
    }                                         \
  } while (0)

std::string env_lower(const char* name) {
  const char* v = std::getenv(name);
  std::string s = v ? v : "";
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

Metrics metrics_of(SDL_Window* window) {
  Metrics m;
  SDL_GetWindowSizeInPixels(window, &m.w_px, &m.h_px);
  SDL_GetWindowSize(window, &m.w_u, &m.h_u);
  m.density = m.w_u > 0 ? static_cast<float>(m.w_px) / static_cast<float>(m.w_u) : 1.0f;
  const float s = SDL_GetWindowDisplayScale(window);
  m.scale = s > 0 ? s : m.density;
  return m;
}

SDL_Cursor* system_cursor(SDL_SystemCursor id) {
  static std::map<int, SDL_Cursor*> cache;
  auto it = cache.find(static_cast<int>(id));
  if (it == cache.end()) it = cache.emplace(static_cast<int>(id), SDL_CreateSystemCursor(id)).first;
  return it->second;
}

const char* hit_name(dh_hit h) {
  switch (h) {
    case DH_HIT_NONE: return "none";
    case DH_HIT_DRAG: return "drag";
    case DH_HIT_CONTROL: return "control";
    case DH_HIT_RESIZE: return "resize";
    case DH_HIT_SOLID: return "solid";
  }
  return "?";
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------------
// Capabilities and window creation
// ------------------------------------------------------------------------------------------------------------------

Capabilities probe_capabilities() {
  Capabilities c;
  const char* drv = SDL_GetCurrentVideoDriver();
  c.driver = drv ? drv : "";
  const char* single = std::getenv("DECKHAND_SINGLE_WINDOW");
  if (single && *single && std::strcmp(single, "0") != 0) {
    c.why = "DECKHAND_SINGLE_WINDOW is set";
    return c;
  }
  const std::string mode = env_lower("DECKHAND_LINUX_WINDOWS");  // auto (default) | single | multi
  if (mode == "single") {
    c.why = "DECKHAND_LINUX_WINDOWS=single";
    return c;
  }
  const std::string transp = env_lower("DECKHAND_LINUX_TRANSPARENCY");  // auto (default) | on | off
  if (c.driver == "x11") {
    c.multi = true;
    if (transp == "on") {
      c.transparent = true;
      c.why = "X11, transparency forced on";
    } else if (transp == "off") {
      c.why = "X11, transparency forced off: shaped windows are cut out with the X shape extension";
    } else {
      c.transparent = x11::compositor_running();
      c.why = c.transparent ? "X11 with a compositing manager: ARGB windows"
                            : "X11 without a compositing manager: opaque windows cut out with the X shape extension";
    }
  } else if (c.driver == "wayland") {
    // Wayland clients cannot place or read the position of their windows, so skins that position windows (snapping, docking,
    // remembered places) only work under XWayland (SDL_VIDEODRIVER=x11). The compositor always blends alpha.
    if (mode == "multi") {
      c.multi = true;
      c.transparent = transp != "off";
      c.why = "Wayland, multi-window forced: window positions are up to the compositor";
    } else {
      c.why = "Wayland: one window (run with SDL_VIDEODRIVER=x11 for multi-window skins, or DECKHAND_LINUX_WINDOWS=multi)";
    }
  } else {
    c.why = "video driver '" + c.driver + "': one window";
  }
  if (mode == "multi" && !c.multi && c.driver == "x11") c.multi = true;
  return c;
}

SDL_Window* create_gl_window(const WindowSpec& s, bool& gles, bool allow_fallback, SDL_GLContext& context) {
  const bool share = s.share && SDL_GL_GetCurrentContext() != nullptr;
  for (int attempt = 0; attempt < (allow_fallback ? 2 : 1); ++attempt) {
    if (attempt == 1) gles = true;
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_FRAMEBUFFER_SRGB_CAPABLE, 0);  // values pass straight through, as on Metal
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    if (s.transparent) SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    if (share) SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    if (gles) {
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    } else {
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
      SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    }
    const SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, s.title.c_str());
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, s.w);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, s.h);
    if (s.has_pos) {
      SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, s.x);
      SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, s.y);
    }
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, s.resizable);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, s.hidden);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, s.borderless);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, s.transparent);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, s.utility);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_ALWAYS_ON_TOP_BOOLEAN, s.floating);
    SDL_Window* window = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    if (!window) continue;
    context = SDL_GL_CreateContext(window);
    if (context) return window;
    SDL_DestroyWindow(window);
  }
  return nullptr;
}

// ------------------------------------------------------------------------------------------------------------------
// SkinWindows
// ------------------------------------------------------------------------------------------------------------------

struct SkinWindows::Entry {
  std::uint32_t id = 0;
  SDL_Window* window = nullptr;
  SDL_GLContext ctx = nullptr;
  int pipe = 0;
  bool main = false;
  dh_window_info info{};
  bool configured = false;
  bool shown = false;
  bool seq_valid = false;
  std::uint32_t seq = 0;
  SDL_Rect applied{0, 0, 0, 0};  // what the shell last asked the window system for (SDL units)
  std::uint64_t applied_ms = 0;
  bool verify = false;
  Metrics last{};  // what the core was last told (px size and scale)
  bool display_sent = false;
  Down down = Down::None;
  dh_drag_kind drag_kind = DH_DRAG_MOVE;
  int cursor = -1;
  bool bordered = true;
  bool resizable = true;
  std::string title;
  // shape
  bool shape_dirty = true;
  std::vector<std::uint8_t> shape_mask;
  int shape_w = 0, shape_h = 0;
  std::uint64_t shape_ms = 0;
  int shape_tick = 0;
  int shape_none_px = 0;
  std::string shape_desc = "none";
  int frames = 0;
};

SkinWindows::SkinWindows(dh_app* core, Renderer& renderer, SDL_Window* main_window, SDL_GLContext main_context, bool gles,
                         const Capabilities& caps, Hooks hooks)
    : core_(core), renderer_(renderer), main_window_(main_window), main_context_(main_context), gles_(gles), caps_(caps),
      hooks_(std::move(hooks)) {
  wayland_ = caps_.driver == "wayland";
  if (caps_.driver == "x11") {
    x11_shape_ = x11::shape_available(main_window_);
  } else if (wayland_ && caps_.transparent) {
    sdl_shape_ = true;  // SDL_SetWindowShape on a transparent window; unverified on real compositors
  }
  if (caps_.multi) caps_bits_ |= DH_CAP_MULTI_WINDOW;
  if (caps_.multi && caps_.transparent) caps_bits_ |= DH_CAP_TRANSPARENT;
  if (caps_.multi && (x11_shape_ || sdl_shape_)) caps_bits_ |= DH_CAP_CLICK_THROUGH;
  vsync_ = SDL_GL_SetSwapInterval(1);
  if (const char* d = std::getenv("DECKHAND_TEST_WINDOWS"); d && *d) {
    test_dir_ = d;
    std::error_code ec;
    std::filesystem::create_directories(test_dir_, ec);
    if (const char* hold = std::getenv("DECKHAND_TEST_HOLD")) test_hold_ms_ = std::max(0, std::atoi(hold)) * 1000;
  }
  last_tick_ms_ = SDL_GetTicks();
  DH_DEBUG("windows: %s (caps %u)", caps_.why.c_str(), caps_bits_);
}

SkinWindows::~SkinWindows() {
  if (tray_) SDL_DestroyTray(tray_);
  std::vector<Entry*> all;
  for (auto& [id, e] : entries_) all.push_back(e.get());
  for (Entry* e : all)
    if (!e->main) destroy_entry(e);
  SDL_GL_MakeCurrent(main_window_, main_context_);
}

SkinWindows::Entry* SkinWindows::entry_of(SDL_WindowID id) const {
  const auto it = by_sdl_.find(id);
  return it == by_sdl_.end() ? nullptr : it->second;
}

SkinWindows::Entry* SkinWindows::focused() const {
  SDL_Window* w = SDL_GetKeyboardFocus();
  return w ? entry_of(SDL_GetWindowID(w)) : nullptr;
}

// Core points to SDL window units: the main window's display scale over its pixel density (1 on Wayland and macOS-like
// HiDPI, > 1 on X11 with a desktop scale factor, where SDL reports pixel-sized windows).
double SkinWindows::unit() const {
  const Metrics m = metrics_of(main_window_);
  const double k = static_cast<double>(m.scale) / static_cast<double>(m.density > 0 ? m.density : 1.0f);
  return k > 0.25 && k < 8 ? k : 1.0;
}

SDL_Point SkinWindows::to_sdl(float x, float y) const {
  SDL_Rect b{0, 0, 0, 0};
  SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &b);
  const double k = unit();
  return SDL_Point{b.x + static_cast<int>(std::lround(x * k)), b.y + static_cast<int>(std::lround(y * k))};
}

void SkinWindows::to_core(int sx, int sy, float& x, float& y) const {
  SDL_Rect b{0, 0, 0, 0};
  SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &b);
  const double k = unit();
  x = static_cast<float>((sx - b.x) / k);
  y = static_cast<float>((sy - b.y) / k);
}

// Keeps the top-left part of a window (its grip) on a screen that exists; otherwise moves it onto the primary display.
SDL_Rect SkinWindows::on_screen(SDL_Rect f) const {
  int n = 0;
  SDL_DisplayID* ids = SDL_GetDisplays(&n);
  std::vector<SDL_Rect> areas;
  for (int i = 0; ids && i < n; ++i) {
    SDL_Rect r;
    if (SDL_GetDisplayUsableBounds(ids[i], &r) && r.w > 0 && r.h > 0) areas.push_back(r);
  }
  SDL_free(ids);
  if (areas.empty()) return f;
  const SDL_Rect grip{f.x, f.y, std::min(f.w, 120), 40};
  for (const SDL_Rect& a : areas) {
    SDL_Rect hit;
    if (SDL_GetRectIntersection(&a, &grip, &hit) && hit.w >= std::min(80, grip.w)) return f;
  }
  SDL_Rect target{0, 0, 0, 0};
  if (!SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &target) || target.w <= 0) target = areas[0];
  f.x = std::min(std::max(f.x, target.x), std::max(target.x, target.x + target.w - f.w));
  f.y = std::min(std::max(f.y, target.y), std::max(target.y, target.y + target.h - f.h));
  return f;
}

bool SkinWindows::buttons_down() const {
  float x = 0, y = 0;
  return SDL_GetGlobalMouseState(&x, &y) != 0;
}

std::uint32_t SkinWindows::drag_mods() const {
  const SDL_Keymod m = SDL_GetModState();
  std::uint32_t mods = 0;
  if (m & SDL_KMOD_SHIFT) mods |= DH_MOD_SHIFT;
  if (m & SDL_KMOD_ALT) mods |= DH_MOD_ALT;
  if (m & SDL_KMOD_CTRL) mods |= DH_MOD_COMMAND | DH_MOD_CONTROL;
  return mods;
}

// ---- window set -----------------------------------------------------------------------------------------------

SkinWindows::Entry* SkinWindows::create_entry(const dh_window_info& info) {
  auto e = std::make_unique<Entry>();
  e->id = info.id;
  e->main = has(info.flags, DH_WIN_MAIN);
  if (e->main) {
    e->window = main_window_;
    e->ctx = main_context_;
    e->pipe = 0;
  } else {
    WindowSpec s;
    s.title = info.title;
    s.w = 100;
    s.h = 100;
    s.hidden = true;
    s.borderless = has(info.flags, DH_WIN_BORDERLESS) || has(info.flags, DH_WIN_POPUP);
    s.transparent = true;  // ARGB even without a compositor: the picture's alpha is what the shape is made from
    s.utility = true;  // not in the task bar or window list: the main window stands for the application
    s.floating = has(info.flags, DH_WIN_FLOATING) || has(info.flags, DH_WIN_POPUP);
    s.resizable = true;
    s.share = true;
    SDL_GL_MakeCurrent(main_window_, main_context_);  // the context the new one shares textures with
    bool gles = gles_;
    SDL_Window* w = create_gl_window(s, gles, false, e->ctx);
    if (!w || !e->ctx) {
      std::fprintf(stderr, "DeckHand: could not open window '%s': %s\n", info.name, SDL_GetError());
      SDL_GL_MakeCurrent(main_window_, main_context_);
      return nullptr;
    }
    e->window = w;
    e->pipe = renderer_.add_pipeline();  // the new context is current
    SDL_GL_SetSwapInterval(0);           // the main window paces the loop; N windows must not run at 60/N Hz
    if (e->pipe < 0) {
      SDL_GL_DestroyContext(e->ctx);
      SDL_DestroyWindow(w);
      SDL_GL_MakeCurrent(main_window_, main_context_);
      return nullptr;
    }
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(kWindowIconSize, kWindowIconSize, SDL_PIXELFORMAT_ABGR8888,
                                                  const_cast<std::uint32_t*>(kWindowIconPixels), kWindowIconSize * 4)) {
      SDL_SetWindowIcon(w, icon);
      SDL_DestroySurface(icon);
    }
    SDL_StartTextInput(w);
    SDL_GL_MakeCurrent(main_window_, main_context_);
  }
  if (wayland_) SDL_SetWindowHitTest(e->window, &SkinWindows::wayland_hit, this);
  Entry* raw = e.get();
  by_sdl_[SDL_GetWindowID(raw->window)] = raw;
  order_.push_back(raw);
  entries_[info.id] = std::move(e);
  DH_DEBUG("window %u '%s' created", info.id, info.name);
  return raw;
}

void SkinWindows::destroy_entry(Entry* e) {
  if (!e) return;
  by_sdl_.erase(SDL_GetWindowID(e->window));
  order_.erase(std::remove(order_.begin(), order_.end(), e), order_.end());
  if (!e->main) {
    SDL_GL_MakeCurrent(e->window, e->ctx);
    renderer_.drop_pipeline(e->pipe);
    SDL_GL_MakeCurrent(main_window_, main_context_);
    SDL_GL_DestroyContext(e->ctx);
    SDL_DestroyWindow(e->window);
  }
  entries_.erase(e->id);
}

void SkinWindows::configure(Entry& e, const dh_window_info& info) {
  const dh_window_info prev = e.info;
  const bool first = !e.configured;
  e.info = info;
  e.configured = true;
  const std::uint32_t f = info.flags;
  const double k = unit();
  const std::string title = info.title;
  if (first || title != e.title) {
    e.title = title;
    SDL_SetWindowTitle(e.window, title.c_str());
  }
  const bool borderless = has(f, DH_WIN_BORDERLESS) || has(f, DH_WIN_POPUP);
  if (first || borderless == e.bordered) {
    e.bordered = !borderless;
    SDL_SetWindowBordered(e.window, !borderless);
  }
  const bool floating = has(f, DH_WIN_FLOATING) || has(f, DH_WIN_POPUP);
  if (first || floating != (has(prev.flags, DH_WIN_FLOATING) || has(prev.flags, DH_WIN_POPUP))) SDL_SetWindowAlwaysOnTop(e.window, floating);
  // A skin window with no system frame is resized by the core (its own grips); a framed one by the window manager.
  const bool resizable = borderless || has(f, DH_WIN_RESIZABLE);
  if (first || resizable != e.resizable) {
    e.resizable = resizable;
    SDL_SetWindowResizable(e.window, resizable);
  }
  if (first || prev.min_w != info.min_w || prev.min_h != info.min_h)
    SDL_SetWindowMinimumSize(e.window, info.min_w > 0 ? std::max(1, static_cast<int>(std::lround(info.min_w * k))) : 0,
                             info.min_h > 0 ? std::max(1, static_cast<int>(std::lround(info.min_h * k))) : 0);
  if (first || prev.max_w != info.max_w || prev.max_h != info.max_h)
    SDL_SetWindowMaximumSize(e.window, info.max_w > 0 && info.max_h > 0 ? static_cast<int>(std::lround(info.max_w * k)) : 0,
                             info.max_w > 0 && info.max_h > 0 ? static_cast<int>(std::lround(info.max_h * k)) : 0);
  const bool aspect = has(f, DH_WIN_ASPECT_LOCK) && info.height > 0;
  if (first || aspect != has(prev.flags, DH_WIN_ASPECT_LOCK) || prev.width != info.width || prev.height != info.height) {
    const float r = aspect ? info.width / info.height : 0.0f;
    SDL_SetWindowAspectRatio(e.window, r, r);
  }
}

void SkinWindows::apply_frame(Entry& e, const dh_window_info& info) {
  const double k = unit();
  SDL_Rect r{0, 0, std::max(1, static_cast<int>(std::lround(info.width * k))), std::max(1, static_cast<int>(std::lround(info.height * k)))};
  const bool valid = has(info.flags, DH_WIN_POS_VALID);
  if (valid) {
    const SDL_Point p = to_sdl(info.x, info.y);
    r.x = p.x;
    r.y = p.y;
  } else {
    SDL_Rect a{0, 0, 1280, 800};
    SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &a);
    r.x = a.x + (a.w - r.w) / 2;
    r.y = a.y + (a.h - r.h) / 2;
  }
  const SDL_Rect want = r;
  r = on_screen(r);
  e.applied = r;
  e.applied_ms = SDL_GetTicks();
  e.verify = true;
  e.shape_dirty = true;
  SDL_SetWindowSize(e.window, r.w, r.h);
  SDL_SetWindowPosition(e.window, r.x, r.y);
  if (!valid || r.x != want.x || r.y != want.y) report_geometry(e);  // the core must learn where the window really is
}

void SkinWindows::report_geometry(Entry& e) {
  float x = 0, y = 0;
  to_core(e.applied.x, e.applied.y, x, y);
  const double k = unit();
  dh_app_window_event(core_, e.id, DH_WE_MOVED, x, y);
  dh_app_window_event(core_, e.id, DH_WE_RESIZED, static_cast<float>(e.applied.w / k), static_cast<float>(e.applied.h / k));
}

// A moment after the shell placed a window, check where the window system really put it (a window manager may clamp or
// shift it) and tell the core.
void SkinWindows::verify_geometry(Entry& e) {
  if (!e.verify || SDL_GetTicks() - e.applied_ms < 300 || drag_active_) return;
  e.verify = false;
  int x = 0, y = 0, w = 0, h = 0;
  SDL_GetWindowPosition(e.window, &x, &y);
  SDL_GetWindowSize(e.window, &w, &h);
  if (x != e.applied.x || y != e.applied.y || w != e.applied.w || h != e.applied.h) {
    DH_DEBUG("window %u placed at %d,%d %dx%d (asked %d,%d %dx%d)", e.id, x, y, w, h, e.applied.x, e.applied.y, e.applied.w, e.applied.h);
    e.applied = SDL_Rect{x, y, w, h};
    report_geometry(e);
  }
}

void SkinWindows::sync_windows() {
  infos_.assign(64, dh_window_info{});
  const std::uint32_t n = std::min<std::uint32_t>(64, dh_app_windows(core_, infos_.data(), 64));
  infos_.resize(n);
  std::vector<std::size_t> idx(n);
  for (std::size_t i = 0; i < n; ++i) idx[i] = i;
  std::stable_sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return infos_[a].z < infos_[b].z; });  // back to front
  std::vector<std::uint32_t> seen;
  for (std::size_t i : idx) {
    const dh_window_info& info = infos_[i];
    seen.push_back(info.id);
    const bool visible = has(info.flags, DH_WIN_VISIBLE);
    auto it = entries_.find(info.id);
    Entry* e = it == entries_.end() ? nullptr : it->second.get();
    if (!e) {
      if (!visible) continue;
      e = create_entry(info);
      if (!e) continue;
    }
    configure(*e, info);
    if (has(info.flags, DH_WIN_MAIN)) main_id_ = info.id;
    if (!e->seq_valid || e->seq != info.move_seq || !e->shown) {
      e->seq_valid = true;
      e->seq = info.move_seq;
      apply_frame(*e, info);
    }
    if (visible && !e->shown) {
      e->shown = true;
      SDL_ShowWindow(e->window);
      if (e->main || has(info.flags, DH_WIN_POPUP)) SDL_RaiseWindow(e->window);
    } else if (!visible && e->shown && !buttons_down()) {
      // Hidden by a click inside the window itself (its own close button): wait for the button to come up.
      e->shown = false;
      SDL_HideWindow(e->window);
      DH_DEBUG("window %u hidden", e->id);
    }
  }
  std::vector<Entry*> gone;
  for (auto& [id, e] : entries_)
    if (std::find(seen.begin(), seen.end(), id) == seen.end() && !e->main) gone.push_back(e.get());  // the core dropped it
  for (Entry* e : gone) destroy_entry(e);
}

void SkinWindows::screens_changed() {
  for (auto& [id, e] : entries_) {
    if (!e->shown) continue;
    SDL_Rect cur{0, 0, 0, 0};
    SDL_GetWindowPosition(e->window, &cur.x, &cur.y);
    SDL_GetWindowSize(e->window, &cur.w, &cur.h);
    const SDL_Rect fit = on_screen(cur);
    if (fit.x != cur.x || fit.y != cur.y) {  // a monitor went away: bring the window back
      e->applied = fit;
      e->applied_ms = SDL_GetTicks();
      SDL_SetWindowPosition(e->window, fit.x, fit.y);
      report_geometry(*e);
    }
  }
}

// ---- shapes -------------------------------------------------------------------------------------------------------

// The input shape follows the picture: a pixel the skin drew with alpha below one half lets the click fall through to the
// window behind (the core's own hit test, used on every press, is the authority for what a click does; it is far too
// expensive to ask per pixel: it lays the window out on every call). Without a compositor the same mask is also the
// bounding shape, so the window is cut out instead of showing a rectangle. Runs with the window's context current, after
// the window was drawn, and only when the picture may have changed.
void SkinWindows::update_shape(Entry& e, const Metrics& m) {
  if (!(caps_bits_ & DH_CAP_CLICK_THROUGH) || !has(e.info.flags, DH_WIN_SHAPED) || m.w_u <= 0 || m.h_u <= 0) return;
  if (m.w_u != e.shape_w || m.h_u != e.shape_h) e.shape_dirty = true;
  const std::uint64_t now = SDL_GetTicks();
  bool need = e.shape_dirty || (++e.shape_tick % 30 == 0);  // twice a second: has the picture changed (skin or mask reloaded)?
  if (drag_active_ && now - e.shape_ms < 120) need = false;  // resizing: not on every frame
  if (!need || e.frames < 2) return;
  e.shape_dirty = false;
  e.shape_ms = now;
  std::vector<std::uint8_t> rgba;
  if (!renderer_.read_pixels(m.w_px, m.h_px, rgba)) return;
  std::vector<std::uint8_t> mask(static_cast<std::size_t>(m.w_u) * static_cast<std::size_t>(m.h_u), 1);
  long none = 0;
  for (int y = 0; y < m.h_u; ++y) {
    const int yp = std::min(m.h_px - 1, static_cast<int>((static_cast<float>(y) + 0.5f) * m.density));
    for (int x = 0; x < m.w_u; ++x) {
      const int xp = std::min(m.w_px - 1, static_cast<int>((static_cast<float>(x) + 0.5f) * m.density));
      if (rgba[(static_cast<std::size_t>(yp) * static_cast<std::size_t>(m.w_px) + static_cast<std::size_t>(xp)) * 4 + 3] < 128) {
        mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(m.w_u) + static_cast<std::size_t>(x)] = 0;
        ++none;
      }
    }
  }
  if (e.shape_w == m.w_u && e.shape_h == m.h_u && mask == e.shape_mask) return;  // nothing changed
  e.shape_w = m.w_u;
  e.shape_h = m.h_u;
  e.shape_mask = mask;
  e.shape_none_px = static_cast<int>(none);
  const bool cut = none > 0;
  std::string desc = "none";
  if (x11_shape_) {
    const bool input_ok = x11::set_shape(e.window, x11::ShapeKind::Input, m.w_u, m.h_u, cut ? mask.data() : nullptr);
    bool bounding_ok = false;
    if (!caps_.transparent) bounding_ok = x11::set_shape(e.window, x11::ShapeKind::Bounding, m.w_u, m.h_u, cut ? mask.data() : nullptr);
    desc = cut ? std::string(input_ok ? "input" : "") + (bounding_ok ? "+bounding" : "") : "none";
  } else if (sdl_shape_) {
    if (SDL_Surface* s = cut ? SDL_CreateSurface(m.w_u, m.h_u, SDL_PIXELFORMAT_RGBA32) : nullptr) {
      auto* px = static_cast<std::uint8_t*>(s->pixels);
      for (int y = 0; y < m.h_u; ++y)
        for (int x = 0; x < m.w_u; ++x) {
          std::uint8_t* p = px + static_cast<std::size_t>(y) * static_cast<std::size_t>(s->pitch) + static_cast<std::size_t>(x) * 4;
          p[0] = p[1] = p[2] = 0;
          p[3] = mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(m.w_u) + static_cast<std::size_t>(x)] ? 255 : 0;
        }
      desc = SDL_SetWindowShape(e.window, s) ? "sdl-shape" : "sdl-shape-failed";
      SDL_DestroySurface(s);
    } else {
      SDL_SetWindowShape(e.window, nullptr);
    }
  }
  e.shape_desc = desc;
  DH_DEBUG("window %u shape %s (%ld of %zu units fall through)", e.id, desc.c_str(), none, mask.size());
}

// ---- window menu --------------------------------------------------------------------------------------------------

namespace {
struct TrayAction {
  dh_app* core;
  std::uint32_t id;
  bool visible;  // what a click asks for
  int kind;      // 0 toggle a module, 1 reset arrangement
};
std::vector<std::unique_ptr<TrayAction>>& tray_actions() {
  static std::vector<std::unique_ptr<TrayAction>> v;
  return v;
}
void SDLCALL tray_cb(void* ud, SDL_TrayEntry*) {
  const auto* a = static_cast<TrayAction*>(ud);
  if (a->kind == 1) dh_app_windows_reset(a->core);
  else dh_app_window_set_visible(a->core, a->id, a->visible);
}
std::string pretty_role(const dh_window_info& i) {
  std::string s = i.role[0] ? i.role : i.name;
  if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
  for (char& c : s)
    if (c == '_') c = ' ';
  return s;
}
}  // namespace

// The Window menu of the macOS shell as a system tray menu (a check mark per module, "Reset window arrangement"). Desktops
// without a tray (GNOME without the extension, a bare X session) have the skin's own buttons and the keys instead.
void SkinWindows::build_tray() {
  if (tray_failed_) return;
  std::string sig;
  std::vector<const dh_window_info*> mods;
  for (const dh_window_info& i : infos_)
    if (!has(i.flags, DH_WIN_MAIN) && !has(i.flags, DH_WIN_PANEL)) {
      mods.push_back(&i);
      sig += std::to_string(i.id) + (has(i.flags, DH_WIN_VISIBLE) ? "+" : "-") + pretty_role(i) + ";";
    }
  if (mods.empty() && !tray_) return;
  if (sig == tray_signature_) return;
  if (!tray_) {
    SDL_Surface* icon = SDL_CreateSurfaceFrom(kWindowIconSize, kWindowIconSize, SDL_PIXELFORMAT_ABGR8888,
                                              const_cast<std::uint32_t*>(kWindowIconPixels), kWindowIconSize * 4);
    tray_ = icon ? SDL_CreateTray(icon, "DeckHand") : nullptr;
    if (icon) SDL_DestroySurface(icon);  // the tray keeps its own copy
    if (!tray_) {
      tray_failed_ = true;
      DH_DEBUG("no system tray: %s", SDL_GetError());
      return;
    }
  }
  tray_signature_ = sig;
  SDL_TrayMenu* menu = SDL_GetTrayMenu(tray_);
  if (!menu) menu = SDL_CreateTrayMenu(tray_);
  if (!menu) return;
  int count = 0;
  const SDL_TrayEntry** old = SDL_GetTrayEntries(menu, &count);
  std::vector<SDL_TrayEntry*> doomed;
  for (int i = 0; old && i < count; ++i) doomed.push_back(const_cast<SDL_TrayEntry*>(old[i]));
  for (SDL_TrayEntry* t : doomed) SDL_RemoveTrayEntry(t);
  tray_actions().clear();
  int pos = 0;
  for (const dh_window_info* i : mods) {
    auto a = std::make_unique<TrayAction>(TrayAction{core_, i->id, !has(i->flags, DH_WIN_VISIBLE), 0});
    SDL_TrayEntry* t = SDL_InsertTrayEntryAt(menu, pos++, pretty_role(*i).c_str(),
                                             SDL_TRAYENTRY_CHECKBOX | (has(i->flags, DH_WIN_VISIBLE) ? SDL_TRAYENTRY_CHECKED : 0));
    if (t) SDL_SetTrayEntryCallback(t, tray_cb, a.get());
    tray_actions().push_back(std::move(a));
  }
  if (!mods.empty()) SDL_InsertTrayEntryAt(menu, pos++, nullptr, 0);  // separator
  auto reset = std::make_unique<TrayAction>(TrayAction{core_, 0, false, 1});
  if (SDL_TrayEntry* t = SDL_InsertTrayEntryAt(menu, pos++, "Reset window arrangement", SDL_TRAYENTRY_BUTTON)) SDL_SetTrayEntryCallback(t, tray_cb, reset.get());
  tray_actions().push_back(std::move(reset));
}

void SkinWindows::close_focused() {
  Entry* e = focused();
  if (!e) return;
  if (e->main) {
    if (hooks_.main_close) hooks_.main_close();
  } else {
    dh_app_window_event(core_, e->id, DH_WE_CLOSE, 0, 0);  // the core hides the module / dismisses the panel
  }
}

void SkinWindows::minimize_focused() {
  if (Entry* e = focused()) SDL_MinimizeWindow(e->window);
}

void SkinWindows::reset_arrangement() { dh_app_windows_reset(core_); }

void SkinWindows::open_on_main(const std::string& path, float x_fraction) { pending_files_.push_back({path, x_fraction}); }

// ---- input --------------------------------------------------------------------------------------------------------

void SkinWindows::drag(Entry& e, dh_drag_phase phase) {
  float gx = 0, gy = 0;
  SDL_GetGlobalMouseState(&gx, &gy);
  float x = 0, y = 0;
  SDL_Rect b{0, 0, 0, 0};
  SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &b);
  const double k = unit();
  x = static_cast<float>((gx - static_cast<float>(b.x)) / k);
  y = static_cast<float>((gy - static_cast<float>(b.y)) / k);
  dh_app_window_drag(core_, e.id, e.drag_kind, phase, x, y, drag_mods());
}

void SkinWindows::pointer_down(Entry& e, const SDL_MouseButtonEvent& b) {
  if (b.button != SDL_BUTTON_LEFT) return;
  if (hooks_.sync_mods) hooks_.sync_mods();
  if (SDL_GetKeyboardFocus() != e.window) SDL_RaiseWindow(e.window);
  const Metrics m = metrics_of(e.window);
  const float x = b.x * m.density, y = b.y * m.density;
  const dh_hit hit = dh_app_hit_test(core_, e.id, x, y);
  if (hit == DH_HIT_DRAG || hit == DH_HIT_RESIZE) {
    e.down = Down::Drag;
    e.drag_kind = hit == DH_HIT_RESIZE ? DH_DRAG_RESIZE : DH_DRAG_MOVE;
    drag_active_ = true;
    drag(e, DH_DRAG_BEGIN);
  } else if (hit == DH_HIT_CONTROL) {
    e.down = Down::Control;
    dh_app_window_pointer(core_, e.id, DH_PTR_DOWN, 0, x, y, b.clicks);
  } else {
    e.down = Down::Swallow;  // SOLID, or NONE where the window system could not let the click through
  }
}

void SkinWindows::pointer_up(Entry& e, const SDL_MouseButtonEvent& b) {
  if (b.button != SDL_BUTTON_LEFT) return;
  if (hooks_.sync_mods) hooks_.sync_mods();
  const Metrics m = metrics_of(e.window);
  const Down was = e.down;
  e.down = Down::None;
  if (was == Down::Drag) {
    drag(e, DH_DRAG_END);
    drag_active_ = false;
    sync_windows();  // apply the final frames at once
    for (auto& [id, other] : entries_) other->shape_dirty = true;
  } else if (was == Down::Control) {
    dh_app_window_pointer(core_, e.id, DH_PTR_UP, 0, b.x * m.density, b.y * m.density, 0);
  }
}

void SkinWindows::pointer_motion(Entry& e, const SDL_MouseMotionEvent& mo) {
  if (hooks_.sync_mods) hooks_.sync_mods();
  const Metrics m = metrics_of(e.window);
  const float x = mo.x * m.density, y = mo.y * m.density;
  if (e.down == Down::Drag) {
    drag(e, DH_DRAG_UPDATE);
    sync_windows();  // follow the pointer without waiting for the next tick
    return;
  }
  dh_app_window_pointer(core_, e.id, DH_PTR_MOVE, 0, x, y, 0);
  if (e.down == Down::None) {
    const int want = dh_app_hit_test(core_, e.id, x, y) == DH_HIT_RESIZE ? 1 : 0;
    if (want != e.cursor) {
      e.cursor = want;
      SDL_SetCursor(system_cursor(want ? SDL_SYSTEM_CURSOR_NWSE_RESIZE : SDL_SYSTEM_CURSOR_DEFAULT));
    }
  }
}

void SkinWindows::window_event(Entry& e, const SDL_Event& ev) {
  switch (ev.type) {
    case SDL_EVENT_WINDOW_MOVED: {
      if (drag_active_ || !e.shown) break;
      const int x = ev.window.data1, y = ev.window.data2;
      if (x == e.applied.x && y == e.applied.y) break;
      if (SDL_GetTicks() - e.applied_ms < 300) break;  // an echo of our own move on its way
      e.applied.x = x;
      e.applied.y = y;
      report_geometry(e);
      break;
    }
    case SDL_EVENT_WINDOW_RESIZED: {
      if (drag_active_ || !e.shown) break;
      const int w = ev.window.data1, h = ev.window.data2;
      e.shape_dirty = true;
      if (w == e.applied.w && h == e.applied.h) break;
      if (SDL_GetTicks() - e.applied_ms < 300) break;
      e.applied.w = w;
      e.applied.h = h;
      report_geometry(e);
      break;
    }
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED: e.shape_dirty = true; break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: dh_app_window_event(core_, e.id, DH_WE_FOCUS, 1, 0); break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
      if (hooks_.focus_lost) hooks_.focus_lost();
      dh_app_window_event(core_, e.id, DH_WE_FOCUS, 0, 0);
      break;
    case SDL_EVENT_WINDOW_MINIMIZED: dh_app_window_event(core_, e.id, DH_WE_MINIMIZED, 1, 0); break;
    case SDL_EVENT_WINDOW_RESTORED: dh_app_window_event(core_, e.id, DH_WE_MINIMIZED, 0, 0); break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      if (e.main) {
        if (hooks_.main_close) hooks_.main_close();
      } else {
        dh_app_window_event(core_, e.id, DH_WE_CLOSE, 0, 0);
      }
      break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
      if (e.down == Down::None) dh_app_window_pointer(core_, e.id, DH_PTR_MOVE, 0, -1.0f, -1.0f, 0);  // hover ends
      break;
    default: break;
  }
}

bool SkinWindows::handle_event(const SDL_Event& ev) {
  if (ev.type >= SDL_EVENT_DISPLAY_FIRST && ev.type <= SDL_EVENT_DISPLAY_LAST) {
    if (ev.type == SDL_EVENT_DISPLAY_REMOVED || ev.type == SDL_EVENT_DISPLAY_ADDED || ev.type == SDL_EVENT_DISPLAY_MOVED ||
        ev.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED)
      screens_changed();
    return false;
  }
  Entry* e = nullptr;
  switch (ev.type) {
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      if ((e = entry_of(ev.button.windowID))) pointer_down(*e, ev.button);
      return e != nullptr;
    case SDL_EVENT_MOUSE_BUTTON_UP:
      if ((e = entry_of(ev.button.windowID))) pointer_up(*e, ev.button);
      return e != nullptr;
    case SDL_EVENT_MOUSE_MOTION:
      if ((e = entry_of(ev.motion.windowID))) pointer_motion(*e, ev.motion);
      return e != nullptr;
    case SDL_EVENT_MOUSE_WHEEL: {
      if (!(e = entry_of(ev.wheel.windowID))) return false;
      const Metrics m = metrics_of(e->window);
      const float x = ev.wheel.mouse_x * m.density, y = ev.wheel.mouse_y * m.density;
      // Many desktops report a touchpad pinch as Ctrl + a fractional scroll: send it as a pinch (smooth zoom).
      if ((SDL_GetModState() & SDL_KMOD_CTRL) && ev.wheel.y != 0.0f && ev.wheel.y != std::floor(ev.wheel.y)) {
        dh_app_window_zoom(core_, e->id, x, y, std::clamp(ev.wheel.y * 0.05f, -0.5f, 0.5f));
        return true;
      }
      const float step = 12.0f * m.scale;  // wheel notches are whole numbers, touchpads report fractions: 12 px per notch
      dh_app_window_scroll(core_, e->id, x, y, ev.wheel.x * step, ev.wheel.y * step);
      return true;
    }
#if SDL_VERSION_ATLEAST(3, 4, 0)
    case SDL_EVENT_PINCH_UPDATE: {
      SDL_Window* under = SDL_GetMouseFocus();
      if (!(e = under ? entry_of(SDL_GetWindowID(under)) : nullptr)) return false;
      float mx = 0, my = 0;
      SDL_GetMouseState(&mx, &my);
      const Metrics m = metrics_of(e->window);
      dh_app_window_zoom(core_, e->id, mx * m.density, my * m.density, std::clamp(ev.pinch.scale - 1.0f, -0.5f, 1.0f));
      return true;
    }
    case SDL_EVENT_PINCH_BEGIN:
    case SDL_EVENT_PINCH_END: return true;
#endif
    case SDL_EVENT_DROP_FILE: {
      if (!(e = entry_of(ev.drop.windowID))) return false;
      const Metrics m = metrics_of(e->window);
      if (ev.drop.data) dh_app_window_open_file(core_, e->id, ev.drop.data, ev.drop.x * m.density, ev.drop.y * m.density);
      return true;
    }
    default: break;
  }
  if (ev.type >= SDL_EVENT_WINDOW_FIRST && ev.type <= SDL_EVENT_WINDOW_LAST) {
    if (!(e = entry_of(ev.window.windowID))) return false;
    window_event(*e, ev);
    return true;
  }
  return false;
}

// ---- frames -------------------------------------------------------------------------------------------------------

void SkinWindows::tick(double dt) {
  ++tick_no_;
  const std::uint64_t t0 = SDL_GetTicks();
  dh_app_begin_frame(core_, dt);
  sync_windows();

  struct Drawn {
    Entry* e;
    const dh_frame* frame;
    Metrics m;
  };
  std::vector<Drawn> drawn;
  for (Entry* e : order_) {
    if (!e->shown) continue;
    if (SDL_GetWindowFlags(e->window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)) continue;
    const Metrics m = metrics_of(e->window);
    if (m.w_px <= 0 || m.h_px <= 0) continue;
    if (!e->display_sent || m.w_px != e->last.w_px || m.h_px != e->last.h_px || m.scale != e->last.scale) {
      e->display_sent = true;
      e->last.w_px = m.w_px;
      e->last.h_px = m.h_px;
      e->last.scale = m.scale;
      dh_app_window_display(core_, e->id, static_cast<float>(m.w_px), static_cast<float>(m.h_px), m.scale);
    }
    if (const dh_frame* f = dh_app_window_frame(core_, e->id)) drawn.push_back({e, f, m});
  }

  SDL_GL_MakeCurrent(main_window_, main_context_);
  if (const dh_frame* up = dh_app_end_frame(core_)) renderer_.apply_textures(*up);  // before any window's commands

  bool paced = false;
  for (const Drawn& d : drawn) {
    Entry& e = *d.e;
    SDL_GL_MakeCurrent(e.window, e.ctx);
    renderer_.draw(*d.frame, d.m.w_px, d.m.h_px, e.pipe);
    if (!test_dir_.empty() && test_dump_pending_) {
      // captured below, once per window, while its context is current
      std::vector<std::uint8_t> rgba;
      if (renderer_.read_pixels(d.m.w_px, d.m.h_px, rgba)) {
        std::size_t clear = 0, solid = 0;
        for (std::size_t i = 3; i < rgba.size(); i += 4) {
          if (rgba[i] == 0) ++clear;
          else if (rgba[i] == 255) ++solid;
        }
        std::vector<std::uint8_t> shown(rgba.size());
        for (int y = 0; y < d.m.h_px; ++y)  // composite over a checkerboard so transparency is visible in the capture
          for (int x = 0; x < d.m.w_px; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * d.m.w_px + x) * 4;
            const int back = (((x / 16) + (y / 16)) & 1) ? 90 : 150;
            const float a = rgba[i + 3] / 255.0f;
            for (int c = 0; c < 3; ++c)  // premultiplied output over the checker
              shown[i + c] = static_cast<std::uint8_t>(std::min(255.0f, rgba[i + c] + back * (1.0f - a)));
            shown[i + 3] = 255;
          }
        write_png((std::filesystem::path(test_dir_) / (test_phase_ + "-" + e.info.name + ".png")).string().c_str(), d.m.w_px, d.m.h_px, shown.data());
        int alpha_bits = 0;
        SDL_GL_GetAttribute(SDL_GL_ALPHA_SIZE, &alpha_bits);
        std::uint32_t xwin = static_cast<std::uint32_t>(SDL_GetNumberProperty(SDL_GetWindowProperties(e.window), SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
        const SDL_WindowFlags fl = SDL_GetWindowFlags(e.window);
        int wx = 0, wy = 0;
        SDL_GetWindowPosition(e.window, &wx, &wy);
        // One point of each hit kind (window units), for the check script's xdotool run.
        std::string points;
        for (const dh_hit want : {DH_HIT_DRAG, DH_HIT_NONE, DH_HIT_CONTROL}) {
          int fx = -1, fy = -1;
          for (int y = 8; y < d.m.h_u && fx < 0; y += 16)
            for (int x = 8; x < d.m.w_u; x += 16)
              if (dh_app_hit_test(core_, e.id, x * d.m.density, y * d.m.density) == want) {
                fx = x;
                fy = y;
                break;
              }
          points += std::string(" ") + hit_name(want) + "_at=" + std::to_string(fx) + "," + std::to_string(fy);
        }
        std::fprintf(stderr,
                     "WINDOW phase=%s id=%u name=%s role=%s xwin=0x%x flags=0x%x pos=%d,%d size=%dx%d px=%dx%d scale=%.2f density=%.2f "
                     "visible=%d borderless=%d alpha_bits=%d clear_px=%zu solid_px=%zu total_px=%zu shape=%s none_units=%d "
                     "always_on_top=%d resizable=%d%s\n",
                     test_phase_.c_str(), e.id, e.info.name, e.info.role, xwin, e.info.flags, wx, wy, d.m.w_u, d.m.h_u, d.m.w_px, d.m.h_px,
                     d.m.scale, d.m.density, e.shown ? 1 : 0, (fl & SDL_WINDOW_BORDERLESS) ? 1 : 0, alpha_bits, clear, solid, rgba.size() / 4,
                     e.shape_desc.c_str(), e.shape_none_px, (fl & SDL_WINDOW_ALWAYS_ON_TOP) ? 1 : 0, (fl & SDL_WINDOW_RESIZABLE) ? 1 : 0, points.c_str());
      }
    }
    update_shape(e, d.m);
    if (hooks_.drawn) hooks_.drawn(e.window, e.id, e.main, d.m.w_px, d.m.h_px);
    if (d.frame->wants_text_input) SDL_StartTextInput(e.window);
    SDL_GL_SwapWindow(e.window);
    ++e.frames;
    if (e.main) paced = vsync_;
  }
  SDL_GL_MakeCurrent(main_window_, main_context_);

  for (Entry* e : order_) verify_geometry(*e);
  if (first_tick_ || tick_no_ % 30 == 0) build_tray();
  if (tray_) SDL_UpdateTrays();
  first_tick_ = false;

  if (!pending_files_.empty()) {
    const auto it = entries_.find(main_id_);
    if (it != entries_.end() && it->second->frames > 1) {
      const Metrics m = metrics_of(it->second->window);
      for (const Pending& p : pending_files_)
        dh_app_window_open_file(core_, main_id_, p.path.c_str(), static_cast<float>(m.w_px) * p.fx, static_cast<float>(m.h_px) * 0.3f);
      pending_files_.clear();
    }
  }
  if (!test_dir_.empty()) self_test_tick();

  if (!paced) {  // nothing waited for the display (main window hidden or minimised, or no vsync): hold the 60 Hz pace
    const std::uint64_t spent = SDL_GetTicks() - t0;
    if (spent < 16) SDL_Delay(static_cast<std::uint32_t>(16 - spent));
  }
}

// ---- self test ----------------------------------------------------------------------------------------------------

void SkinWindows::self_test_tick() {
  if (test_dump_pending_) {  // the dump happened during this tick's drawing
    test_dump_pending_ = false;
    std::fprintf(stderr, "WINDOWS-TEST phase=%s count=%zu caps=%u driver=%s transparent=%d note=\"%s\"\n", test_phase_.c_str(), by_sdl_.size(),
                 caps_bits_, caps_.driver.c_str(), caps_.transparent ? 1 : 0, caps_.why.c_str());
    if (test_phase_ == "final" || test_hold_ms_ == 0) {
      test_done_ = true;
    } else {
      test_start_ms_ = SDL_GetTicks();
    }
    return;
  }
  if (!test_first_dumped_ && tick_no_ >= 45) {
    test_first_dumped_ = true;
    test_phase_ = "initial";
    test_dump_pending_ = true;
  } else if (test_first_dumped_ && test_start_ms_ && SDL_GetTicks() - test_start_ms_ >= static_cast<std::uint64_t>(test_hold_ms_)) {
    test_phase_ = "final";
    test_dump_pending_ = true;
    test_start_ms_ = 0;
  }
}

// Wayland has no global pointer position, so the core's own drag cannot run there: the compositor moves the window and the
// shell only says where such a move may start.
SDL_HitTestResult SDLCALL SkinWindows::wayland_hit(SDL_Window* window, const SDL_Point* area, void* data) {
  auto* self = static_cast<SkinWindows*>(data);
  Entry* e = self->entry_of(SDL_GetWindowID(window));
  if (!e) return SDL_HITTEST_NORMAL;
  const Metrics m = metrics_of(window);
  return dh_app_hit_test(self->core_, e->id, area->x * m.density, area->y * m.density) == DH_HIT_DRAG ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
}

}  // namespace deckhand::shell
