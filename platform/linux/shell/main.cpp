// DeckHand Linux shell: window, input and lifecycle on SDL3 (X11 and Wayland), OpenGL 3.3 core (or ES 3.0)
// rendering. All behaviour lives in the C++ core; see src/app/include/deckhand/app/capi.h.
//
//   deckhand [--deck-a FILE] [--deck-b FILE] [FILE...] [--screenshot FILE.png [--frames N]]
//
// DECKHAND_LOG=error|warn|info|debug|trace sets the log level. A file named "portable" beside the
// binary keeps all data in DeckHandData/ next to it; otherwise data is in $XDG_DATA_HOME/DeckHand.
#include <SDL3/SDL.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "deckhand/app/capi.h"
#include "deckhand/audio/engine.hpp"
#include "dialogs.hpp"
#include "renderer.hpp"
#include "skin_windows.hpp"
#include "video_output.hpp"
#include "window_icon.hpp"
#include "text.hpp"

namespace fs = std::filesystem;
using deckhand::shell::Renderer;
using deckhand::shell::SkinWindows;

namespace {
std::atomic<bool> g_quit_now{false};  // dh_platform.request_quit: the user answered "Quit anyway"
void request_quit(void*) { g_quit_now = true; }

struct Options {
  std::string deck_a, deck_b, screenshot;
  std::vector<std::string> files;
  int frames = 30;
  bool help = false;
};

bool parse_args(int argc, char** argv, Options& o) {
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&](std::string& dst) {
      if (i + 1 >= argc) return false;
      dst = argv[++i];
      return true;
    };
    if (a == "--deck-a") {
      if (!value(o.deck_a)) return false;
    } else if (a == "--deck-b") {
      if (!value(o.deck_b)) return false;
    } else if (a == "--screenshot") {
      if (!value(o.screenshot)) return false;
    } else if (a == "--frames") {
      std::string n;
      if (!value(n)) return false;
      o.frames = std::max(1, std::atoi(n.c_str()));
    } else if (a == "--help" || a == "-h") {
      o.help = true;
    } else if (!a.empty() && a[0] == '-') {
      return false;
    } else {
      o.files.push_back(a);
    }
  }
  return true;
}

fs::path executable_dir() {
  std::error_code ec;
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  return ec ? fs::path(".") : exe.parent_path();
}

std::string data_dir(const fs::path& exe_dir) {
  std::error_code ec;
  if (fs::exists(exe_dir / "portable", ec)) return (exe_dir / "DeckHandData").string();
  if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) return (fs::path(xdg) / "DeckHand").string();
  if (const char* home = std::getenv("HOME"); home && *home) return (fs::path(home) / ".local/share/DeckHand").string();
  return (exe_dir / "DeckHandData").string();
}

// Resources (controllers/, lang/, skins/) live in share/deckhand: beside the binary (a build tree or an
// unpacked archive) or in the installed prefix.
std::string resource_dir(const fs::path& exe_dir) {
  std::vector<fs::path> candidates;
  if (const char* env = std::getenv("DECKHAND_RESOURCE_DIR"); env && *env) candidates.emplace_back(env);
  candidates.push_back(exe_dir / "share/deckhand");
  candidates.push_back(exe_dir / "../share/deckhand");
  candidates.emplace_back("/usr/local/share/deckhand");
  candidates.emplace_back("/usr/share/deckhand");
  std::error_code ec;
  for (const auto& c : candidates)
    if (fs::is_directory(c / "lang", ec)) return fs::weakly_canonical(c, ec).string();
  return (exe_dir / "../share/deckhand").string();
}

int log_level() {
  const char* env = std::getenv("DECKHAND_LOG");
  const std::string s = env ? env : "info";
  static const char* names[] = {"error", "warn", "info", "debug", "trace"};
  for (int i = 0; i < 5; ++i)
    if (s == names[i]) return i;
  return 2;
}

std::uint32_t modifiers(SDL_Keymod m) {
  std::uint32_t mods = 0;
  if (m & SDL_KMOD_SHIFT) mods |= DH_MOD_SHIFT;
  if (m & SDL_KMOD_ALT) mods |= DH_MOD_ALT;
  // Ctrl and the Super key play the role Command has on macOS.
  if (m & SDL_KMOD_CTRL) mods |= DH_MOD_COMMAND | DH_MOD_CONTROL;
  if (m & SDL_KMOD_GUI) mods |= DH_MOD_COMMAND;
  return mods;
}

// The character a key types without modifiers (SDL keycodes of printable keys are their Unicode code points, so layouts
// with accented letters report them too), else 0 for keys that type nothing (arrows, F-keys, modifiers).
uint32_t key_char(SDL_Keycode k) { return k >= 0x20 && k != 0x7F && k < SDLK_SCANCODE_MASK ? static_cast<uint32_t>(k) : 0; }

int map_key(SDL_Keycode k) {
  switch (k) {
    case SDLK_UP: return DH_KEY_UP;
    case SDLK_DOWN: return DH_KEY_DOWN;
    case SDLK_LEFT: return DH_KEY_LEFT;
    case SDLK_RIGHT: return DH_KEY_RIGHT;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: return DH_KEY_ENTER;
    case SDLK_ESCAPE: return DH_KEY_ESCAPE;
    case SDLK_BACKSPACE: return DH_KEY_BACKSPACE;
    case SDLK_TAB: return DH_KEY_TAB;
    default: return 0;
  }
}

// Watches for audio devices coming and going (a controller's interface plugged in, the default sink changed) and
// raises a flag the main loop turns into dh_app_audio_route. The signature is the ALSA card list plus the output
// device names the audio backends report; it is compared every two seconds, off the UI thread.
class AudioWatch {
 public:
  AudioWatch() : thread_([this] { run(); }) {}
  ~AudioWatch() {
    {
      std::lock_guard<std::mutex> lock(m_);
      stop_ = true;
    }
    cv_.notify_all();
    thread_.join();
  }
  bool changed() { return changed_.exchange(false); }

 private:
  static std::string signature() {
    std::ostringstream out;
    std::ifstream cards("/proc/asound/cards");
    out << cards.rdbuf() << '|';
    for (const std::string& n : deckhand::Engine::output_devices()) out << n << '\n';
    return out.str();
  }
  void run() {
    std::string last = signature();
    std::unique_lock<std::mutex> lock(m_);
    while (!stop_) {
      cv_.wait_for(lock, std::chrono::seconds(2), [this] { return stop_; });
      if (stop_) break;
      lock.unlock();
      std::string now = signature();
      lock.lock();
      if (now != last) {
        last = std::move(now);
        changed_ = true;
      }
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::atomic<bool> changed_{false};
  std::thread thread_;
};

// The window an event was meant for, or 0 for events that belong to no window (quit, audio devices ...).
SDL_WindowID event_window(const SDL_Event& e) {
  if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST) return e.window.windowID;
  switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: return e.key.windowID;
    case SDL_EVENT_TEXT_INPUT: return e.text.windowID;
    case SDL_EVENT_MOUSE_MOTION: return e.motion.windowID;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: return e.button.windowID;
    case SDL_EVENT_MOUSE_WHEEL: return e.wheel.windowID;
    case SDL_EVENT_DROP_FILE: return e.drop.windowID;
    default: return 0;
  }
}

// Optional self-test of the video output window, for headless runs (never on a real desktop by accident: it needs
// DECKHAND_TEST_VIDEO). The value is a PNG path that receives a capture of the window. Driven from the frame loop:
// open, present a 16:9 test picture, full screen on, Escape leaves it, close; prints one VIDEO-TEST line.
struct VideoSelfTest {
  bool active = false;
  std::string png;
  int step_frame = 0;
  bool open_ok = false, present_ok = false, full_on = false, esc_ok = false, closed_ok = false;
  bool dialog_returned = false;
  int exit_code = 0;
  bool finished = false;

  void init() {
    const char* v = std::getenv("DECKHAND_TEST_VIDEO");
    if (!v || !*v) return;
    active = true;
    png = v;
  }
  void tick(const dh_platform& p, SDL_WindowID /*main_id*/) {
    ++step_frame;
    using namespace deckhand::shell;
    if (step_frame == 5) {
      open_ok = p.video_output_open(nullptr, 0) == 1 && p.video_output_is_open(nullptr) == 1;
      const int w = 480, h = 360;  // 4:3 into a 16:9 window: pillar-boxed, black bars 120 px each side; left half red, right blue
      std::vector<std::uint8_t> bgra(static_cast<std::size_t>(w) * h * 4);
      for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
          std::uint8_t* px = &bgra[(static_cast<std::size_t>(y) * w + x) * 4];
          const bool left = x < w / 2;
          px[0] = left ? 0 : 255;  // B
          px[1] = static_cast<std::uint8_t>(y * 255 / h);  // G
          px[2] = left ? 255 : 0;  // R
          px[3] = 255;
        }
      if (!png.empty()) video_set_capture(png);
      p.video_output_present(nullptr, bgra.data(), w, h, w * 4);
      present_ok = true;
    } else if (step_frame == 15) {
      p.video_output_set_fullscreen(nullptr, 1);
      full_on = p.video_output_is_fullscreen(nullptr) == 1;
    } else if (step_frame == 25) {
      SDL_Event k{};
      k.type = SDL_EVENT_KEY_DOWN;
      k.key.windowID = video_window_id();
      k.key.key = SDLK_ESCAPE;
      k.key.scancode = SDL_SCANCODE_ESCAPE;
      k.key.down = true;
      SDL_PushEvent(&k);
    } else if (step_frame == 35) {
      esc_ok = full_on && p.video_output_is_fullscreen(nullptr) == 0;
      p.video_output_close(nullptr);
      closed_ok = p.video_output_is_open(nullptr) == 0;
      if (p.choose_file) {  // no portal and no zenity in a container: must come back false, not hang
        char buf[512];
        dialog_returned = !p.choose_file(nullptr, "Choose", buf, sizeof buf);
      }
      std::fprintf(stderr, "VIDEO-TEST open=%d present=%d fullscreen_on=%d escape_leaves=%d closed=%d dialog_cancelled=%d\n", open_ok,
                   present_ok, full_on, esc_ok, closed_ok, dialog_returned);
      exit_code = (open_ok && present_ok && closed_ok) ? 0 : 1;
      finished = true;
    }
  }
};

struct Display {
  int w_px = 0, h_px = 0;
  float scale = 1, density = 1;  // density: pixels per window coordinate; scale: UI scale
};

Display query_display(SDL_Window* window) {
  Display d;
  SDL_GetWindowSizeInPixels(window, &d.w_px, &d.h_px);
  int w = 0, h = 0;
  SDL_GetWindowSize(window, &w, &h);
  d.density = w > 0 ? static_cast<float>(d.w_px) / static_cast<float>(w) : 1.0f;
  const float s = SDL_GetWindowDisplayScale(window);  // pixel density x desktop scale (X11 Xft.dpi etc.)
  d.scale = s > 0 ? s : d.density;
  return d;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse_args(argc, argv, opt) || opt.help) {
    std::fprintf(stderr,
                 "usage: deckhand [--deck-a FILE] [--deck-b FILE] [FILE...] [--screenshot FILE.png [--frames N]]\n");
    return opt.help ? 0 : 2;
  }

  SDL_SetAppMetadata("DeckHand", "0.1.0", "org.deckhand.DeckHand");
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "DeckHand: could not initialise video: %s\n", SDL_GetError());
    return 1;
  }
  const deckhand::shell::Capabilities shell_caps = deckhand::shell::probe_capabilities();
  const bool multi = shell_caps.multi;  // one OS window per skin window (X11; see docs/LINUX.md), else the one-window path
  bool gles = false;
  SDL_GLContext gl = nullptr;
  deckhand::shell::WindowSpec main_spec;  // the one-window path: resizable, shown at once; multi-window: placed by the core
  main_spec.hidden = multi;
  main_spec.transparent = multi;  // ARGB even without a compositor: the shape comes from the picture's alpha
  main_spec.w = multi ? 1100 : 1440;
  main_spec.h = multi ? 700 : 900;
  SDL_Window* window = deckhand::shell::create_gl_window(main_spec, gles, true, gl);
  if (!window) {
    std::fprintf(stderr, "DeckHand needs OpenGL 3.3 or OpenGL ES 3.0: %s\n", SDL_GetError());
    SDL_Quit();
    return 1;
  }
  if (SDL_Surface* icon = SDL_CreateSurfaceFrom(kWindowIconSize, kWindowIconSize, SDL_PIXELFORMAT_ABGR8888,
                                                const_cast<std::uint32_t*>(kWindowIconPixels), kWindowIconSize * 4)) {
    SDL_SetWindowIcon(window, icon);  // task bar and window list on X11; Wayland uses the .desktop icon
    SDL_DestroySurface(icon);
  }
  if (!multi) SDL_SetWindowMinimumSize(window, 1100, 700);
  const bool vsync = SDL_GL_SetSwapInterval(1);
  SDL_StartTextInput(window);

  Renderer renderer;
  if (!renderer.init(gles)) {
    std::fprintf(stderr, "DeckHand: the renderer could not start\n");
    SDL_GL_DestroyContext(gl);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
  }

  const fs::path exe_dir = executable_dir();
  const std::string data = data_dir(exe_dir);
  const std::string resources = resource_dir(exe_dir);
  dh_platform platform{};
  platform.rasterise_text = &deckhand::shell::rasterise_text;
  platform.request_quit = &request_quit;
  platform.choose_file = &deckhand::shell::choose_file;
  platform.choose_folder = &deckhand::shell::choose_folder;
  platform.video_display_count = &deckhand::shell::video_display_count;
  platform.video_output_open = &deckhand::shell::video_output_open;
  platform.video_output_close = &deckhand::shell::video_output_close;
  platform.video_output_is_open = &deckhand::shell::video_output_is_open;
  platform.video_output_set_fullscreen = &deckhand::shell::video_output_set_fullscreen;
  platform.video_output_is_fullscreen = &deckhand::shell::video_output_is_fullscreen;
  platform.video_output_present = &deckhand::shell::video_output_present;
  deckhand::shell::video_init(window, gl);
  deckhand::shell::dialogs_init(window, [] { deckhand::shell::video_service(); });
  const SDL_WindowID main_id = SDL_GetWindowID(window);
  VideoSelfTest self_test;
  self_test.init();
  dh_config config{};
  config.data_dir = data.c_str();
  config.resource_dir = resources.c_str();
  config.log_level = log_level();
  config.touch = false;
  config.manage_audio = true;
  dh_app* core = dh_app_create(&platform, &config);
  if (!core) {
    const char* why = dh_app_last_error();  // a second copy on the same data folder says so
    if (why && *why) std::fprintf(stderr, "%s\n", why);
    else std::fprintf(stderr, "DeckHand could not start. See deckhand.log in %s\n", data.c_str());
    SDL_GL_DestroyContext(gl);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
  }

  Display disp = query_display(window);
  auto set_display = [&] {
    disp = query_display(window);
    dh_app_set_display(core, static_cast<float>(disp.w_px), static_cast<float>(disp.h_px), disp.scale, 0, 0, 0, 0);
  };
  if (!multi) set_display();

  // Keep the core's idea of the held modifiers current: before every pointer or key event and when focus goes.
  std::uint32_t held_mods = 0;
  auto sync_mods = [&](std::uint32_t mods) {
    if (mods == held_mods) return;
    held_mods = mods;
    dh_app_modifiers(core, mods);
  };
  AudioWatch audio_watch;
  Uint64 last = SDL_GetPerformanceCounter();
  const double freq = static_cast<double>(SDL_GetPerformanceFrequency());
  int frames = 0;
  bool running = true;
  bool quit_asked = false;
  int exit_code = 0;

  // Several windows: the shell announces what it can do and the core hands out one window per skin window (SHELL-WINDOWS.md).
  std::unique_ptr<SkinWindows> skin;
  std::vector<std::uint8_t> shot_rgba;
  if (multi) {
    SkinWindows::Hooks hooks;
    hooks.sync_mods = [&] { sync_mods(modifiers(SDL_GetModState())); };
    hooks.focus_lost = [&] {
      sync_mods(0);
      dh_app_key_release_all(core);
    };
    hooks.main_close = [&] {  // ask the core first: while a recording is running it shows a question instead
      if (dh_app_may_quit(core)) running = false;
      else quit_asked = true;
    };
    hooks.drawn = [&](SDL_Window*, std::uint32_t, bool is_main, int w_px, int h_px) {
      if (!is_main || opt.screenshot.empty() || frames + 1 < opt.frames) return;
      if (!renderer.read_pixels(w_px, h_px, shot_rgba) || !deckhand::shell::write_png(opt.screenshot.c_str(), w_px, h_px, shot_rgba.data())) {
        std::fprintf(stderr, "DeckHand: could not write %s\n", opt.screenshot.c_str());
        exit_code = 1;
      }
      running = false;
    };
    skin = std::make_unique<SkinWindows>(core, renderer, window, gl, gles, shell_caps, std::move(hooks));
    dh_app_set_capabilities(core, skin->capabilities());
    std::fprintf(stderr, "DeckHand windows: %s\n", shell_caps.why.c_str());
  }

  // --deck-a / --deck-b load a track at launch by dropping it on that half; bare files open without a target.
  int win_w = 0, win_h = 0;
  SDL_GetWindowSize(window, &win_w, &win_h);
  if (skin) {
    if (!opt.deck_a.empty()) skin->open_on_main(opt.deck_a, 0.22f);
    if (!opt.deck_b.empty()) skin->open_on_main(opt.deck_b, 0.78f);
  } else {
    if (!opt.deck_a.empty()) dh_app_open_file(core, opt.deck_a.c_str(), 10.0f * disp.density, 100.0f * disp.density);
    if (!opt.deck_b.empty())
      dh_app_open_file(core, opt.deck_b.c_str(), static_cast<float>(win_w - 10) * disp.density, 100.0f * disp.density);
  }
  for (const auto& f : opt.files) dh_app_open_file(core, f.c_str(), -1.0f, -1.0f);

  auto px = [&](float v) { return v * disp.density; };
  while (running) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (deckhand::shell::video_handle_event(e)) continue;
      if (skin && skin->handle_event(e)) continue;  // pointer, wheel, drops and window events of the skin windows
      if (const SDL_WindowID target = event_window(e); target && target != main_id && !(skin && skin->owns(target))) continue;  // another window's leftovers
      switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:  // ask the core first: while a recording is running it shows a question instead
          if (dh_app_may_quit(core)) running = false;
          else quit_asked = true;
          break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
          sync_mods(0);
          dh_app_key_release_all(core);
          break;
        case SDL_EVENT_KEY_UP:
          sync_mods(modifiers(e.key.mod));
          // SDL3 scancodes are USB HID usages, which is what the core's keyboard shortcuts are bound to.
          dh_app_key_event(core, static_cast<uint32_t>(e.key.scancode), key_char(e.key.key), modifiers(e.key.mod), false, false);
          break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
          sync_mods(modifiers(SDL_GetModState()));
          if (e.button.button == SDL_BUTTON_LEFT)
            dh_app_pointer(core, DH_PTR_DOWN, 0, px(e.button.x), px(e.button.y), e.button.clicks);
          break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
          sync_mods(modifiers(SDL_GetModState()));
          if (e.button.button == SDL_BUTTON_LEFT) dh_app_pointer(core, DH_PTR_UP, 0, px(e.button.x), px(e.button.y), 0);
          break;
        case SDL_EVENT_MOUSE_MOTION:
          sync_mods(modifiers(SDL_GetModState()));
          dh_app_pointer(core, DH_PTR_MOVE, 0, px(e.motion.x), px(e.motion.y), 0); break;
        case SDL_EVENT_MOUSE_WHEEL: {
          // Wheel notches are whole numbers; touchpads report fractions of one. Match the macOS 12 px per notch.
          const float unit = 12.0f * disp.scale;
          // Many desktops report a touchpad pinch as Ctrl + a fractional scroll: send it as a pinch (smooth zoom).
          if ((SDL_GetModState() & SDL_KMOD_CTRL) && e.wheel.y != 0.0f && e.wheel.y != std::floor(e.wheel.y)) {
            dh_app_zoom(core, px(e.wheel.mouse_x), px(e.wheel.mouse_y), std::clamp(e.wheel.y * 0.05f, -0.5f, 0.5f));
            break;
          }
          dh_app_scroll(core, px(e.wheel.mouse_x), px(e.wheel.mouse_y), e.wheel.x * unit, e.wheel.y * unit);
          break;
        }
        case SDL_EVENT_KEY_DOWN: {
          sync_mods(modifiers(e.key.mod));
          if (dh_app_key_event(core, static_cast<uint32_t>(e.key.scancode), key_char(e.key.key), modifiers(e.key.mod), true, e.key.repeat))
            break;  // a shortcut took the key (its text event is dropped by the core)
          if (skin && !e.key.repeat) {  // the macOS Window menu: Close, Minimize, Reset Window Arrangement
            const std::uint32_t m = modifiers(e.key.mod);
            if (m == (DH_MOD_COMMAND | DH_MOD_CONTROL) && e.key.key == SDLK_W) { skin->close_focused(); break; }
            if (m == (DH_MOD_COMMAND | DH_MOD_CONTROL) && e.key.key == SDLK_M) { skin->minimize_focused(); break; }
            if (m == (DH_MOD_COMMAND | DH_MOD_CONTROL | DH_MOD_ALT | DH_MOD_SHIFT) && e.key.key == SDLK_W) { skin->reset_arrangement(); break; }
          }
          const int key = map_key(e.key.key);
          if (key) dh_app_key(core, static_cast<dh_key>(key), modifiers(e.key.mod));
          break;
        }
#if SDL_VERSION_ATLEAST(3, 4, 0)
        case SDL_EVENT_PINCH_BEGIN: break;
        case SDL_EVENT_PINCH_UPDATE: {
          // SDL reports the scale change since the last update (1 = none, above 1 spreads); the core wants the change as
          // a signed fraction, as the macOS magnify event gives it. Zooms the waveform under the pointer.
          float mx = 0, my = 0;
          SDL_GetMouseState(&mx, &my);
          dh_app_zoom(core, px(mx), px(my), std::clamp(e.pinch.scale - 1.0f, -0.5f, 1.0f));
          break;
        }
        case SDL_EVENT_PINCH_END: break;
#endif
        case SDL_EVENT_TEXT_INPUT:
          if (e.text.text && *e.text.text) dh_app_text(core, e.text.text);
          break;
        case SDL_EVENT_DROP_FILE:
          if (e.drop.data) dh_app_open_file(core, e.drop.data, px(e.drop.x), px(e.drop.y));
          break;
        default: break;
      }
    }
    if (g_quit_now || (quit_asked && dh_app_quit_confirmed(core))) running = false;
    if (!running) break;
    deckhand::shell::video_service();
    if (!skin && (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)) {
      SDL_Delay(deckhand::shell::video_is_open_now() ? 8 : 50);
      continue;
    }

    if (audio_watch.changed()) dh_app_audio_route(core);
    if (skin) {
      const Uint64 t = SDL_GetPerformanceCounter();
      const double step = static_cast<double>(t - last) / freq;
      last = t;
      skin->tick(step);
      ++frames;
      if (self_test.active) {
        self_test.tick(platform, main_id);
        if (self_test.finished) {
          exit_code = self_test.exit_code;
          running = false;
        }
      }
      if (skin->test_finished()) {
        exit_code = skin->test_exit_code();
        running = false;
      }
      continue;
    }
    set_display();
    const Uint64 now = SDL_GetPerformanceCounter();
    const double dt = static_cast<double>(now - last) / freq;
    last = now;
    const dh_frame* frame = dh_app_frame(core, dt);
    if (!frame) continue;
    renderer.render(*frame, disp.w_px, disp.h_px);
    if (frame->wants_text_input) SDL_StartTextInput(window);

    ++frames;
    if (self_test.active) {
      self_test.tick(platform, main_id);
      if (self_test.finished) {
        exit_code = self_test.exit_code;
        running = false;
      }
    }
    if (!opt.screenshot.empty() && frames >= opt.frames) {
      std::vector<std::uint8_t> rgba;
      if (!renderer.read_pixels(disp.w_px, disp.h_px, rgba) ||
          !deckhand::shell::write_png(opt.screenshot.c_str(), disp.w_px, disp.h_px, rgba.data())) {
        std::fprintf(stderr, "DeckHand: could not write %s\n", opt.screenshot.c_str());
        exit_code = 1;
      }
      running = false;
    }
    SDL_GL_SwapWindow(window);
    if (!vsync) SDL_Delay(16);
  }

  deckhand::shell::video_shutdown();
  skin.reset();  // its windows and contexts go before the core and the renderer
  dh_app_destroy(core);
  SDL_GL_DestroyContext(gl);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return exit_code;
}
