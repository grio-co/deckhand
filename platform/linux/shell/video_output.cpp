#include "video_output.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "renderer.hpp"

namespace deckhand::shell {
namespace {

struct Task {
  std::function<void()> fn;
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
};

struct State {
  // UI thread only.
  SDL_Window* main_window = nullptr;
  SDL_GLContext main_context = nullptr;
  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  SDL_Texture* texture = nullptr;
  int tex_w = 0, tex_h = 0;
  bool dirty = false;
  std::string capture;

  // Any thread.
  std::atomic<bool> open{false}, fullscreen{false};
  std::atomic<std::uint32_t> window_id{0};
  std::mutex tasks_m;
  std::deque<std::shared_ptr<Task>> tasks;
  std::mutex frame_m;
  std::vector<std::uint8_t> frame;  // newest picture, tightly packed BGRA
  int frame_w = 0, frame_h = 0;
  bool frame_new = false;
};
State g;

// Runs fn on the UI thread and waits for it (a few seconds at most); directly when already there.
bool on_ui(std::function<void()> fn) {
  if (!g.main_window || SDL_IsMainThread()) {
    fn();
    return true;
  }
  auto t = std::make_shared<Task>();
  t->fn = std::move(fn);
  {
    std::lock_guard<std::mutex> lock(g.tasks_m);
    g.tasks.push_back(t);
  }
  std::unique_lock<std::mutex> lock(t->m);
  return t->cv.wait_for(lock, std::chrono::seconds(3), [&] { return t->done; });
}

void restore_main_context() {
  if (g.main_window && g.main_context) SDL_GL_MakeCurrent(g.main_window, g.main_context);
}

void destroy_window() {
  if (g.texture) SDL_DestroyTexture(g.texture);
  if (g.renderer) SDL_DestroyRenderer(g.renderer);
  if (g.window) SDL_DestroyWindow(g.window);
  g.texture = nullptr;
  g.renderer = nullptr;
  g.window = nullptr;
  g.tex_w = g.tex_h = 0;
  g.open = false;
  g.fullscreen = false;
  g.window_id = 0;
  restore_main_context();
}

SDL_DisplayID pick_display(int index) {
  int n = 0;
  SDL_DisplayID* ids = SDL_GetDisplays(&n);
  SDL_DisplayID id = 0;
  if (ids && n > 0) id = ids[index >= 0 && index < n ? index : 0];
  SDL_free(ids);
  return id ? id : SDL_GetPrimaryDisplay();
}

bool open_ui(int display_index) {
  const SDL_DisplayID display = pick_display(display_index);
  if (g.window) {  // already open: bring it to that display
    const bool was_full = g.fullscreen;
    if (was_full) SDL_SetWindowFullscreen(g.window, false);
    SDL_SetWindowPosition(g.window, SDL_WINDOWPOS_CENTERED_DISPLAY(display), SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    if (was_full) SDL_SetWindowFullscreen(g.window, true);
    SDL_RaiseWindow(g.window);
    return true;
  }
  const SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "DeckHand Video");
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 960);
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 540);
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
  SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
  SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
  SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
  g.window = SDL_CreateWindowWithProperties(props);
  SDL_DestroyProperties(props);
  if (!g.window) {
    std::fprintf(stderr, "DeckHand: video window: %s\n", SDL_GetError());
    return false;
  }
  g.renderer = SDL_CreateRenderer(g.window, nullptr);
  if (!g.renderer) g.renderer = SDL_CreateRenderer(g.window, "software");
  if (!g.renderer) {
    std::fprintf(stderr, "DeckHand: video renderer: %s\n", SDL_GetError());
    destroy_window();
    return false;
  }
  SDL_SetRenderVSync(g.renderer, 0);  // the main window's swap already paces the loop; a second wait would stutter
  g.window_id = SDL_GetWindowID(g.window);
  g.open = true;
  g.fullscreen = false;
  g.dirty = true;
  restore_main_context();
  return true;
}

void draw() {
  if (!g.window || !g.renderer) return;
  std::lock_guard<std::mutex> lock(g.frame_m);
  if (g.frame_new && g.frame_w > 0 && g.frame_h > 0) {
    if (!g.texture || g.tex_w != g.frame_w || g.tex_h != g.frame_h) {
      if (g.texture) SDL_DestroyTexture(g.texture);
      g.texture = SDL_CreateTexture(g.renderer, SDL_PIXELFORMAT_BGRA32, SDL_TEXTUREACCESS_STREAMING, g.frame_w, g.frame_h);
      if (!g.texture) return;
      SDL_SetTextureScaleMode(g.texture, SDL_SCALEMODE_LINEAR);
      SDL_SetTextureBlendMode(g.texture, SDL_BLENDMODE_NONE);  // the picture's alpha byte is not transparency
      g.tex_w = g.frame_w;
      g.tex_h = g.frame_h;
      SDL_SetRenderLogicalPresentation(g.renderer, g.tex_w, g.tex_h, SDL_LOGICAL_PRESENTATION_LETTERBOX);  // aspect-fit
    }
    SDL_UpdateTexture(g.texture, nullptr, g.frame.data(), g.frame_w * 4);
    g.frame_new = false;
    g.dirty = true;
  }
  if (!g.dirty) return;
  g.dirty = false;
  SDL_SetRenderDrawColor(g.renderer, 0, 0, 0, 255);
  SDL_RenderClear(g.renderer);
  if (g.texture) SDL_RenderTexture(g.renderer, g.texture, nullptr, nullptr);
  if (!g.capture.empty()) {
    SDL_SetRenderLogicalPresentation(g.renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);  // read the real pixels
    SDL_Surface* s = SDL_RenderReadPixels(g.renderer, nullptr);
    SDL_SetRenderLogicalPresentation(g.renderer, g.tex_w, g.tex_h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    if (s) {
      SDL_Surface* rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
      if (rgba) {
        write_png(g.capture.c_str(), rgba->w, rgba->h, static_cast<const std::uint8_t*>(rgba->pixels));
        SDL_DestroySurface(rgba);
      }
      SDL_DestroySurface(s);
    }
    g.capture.clear();
  }
  SDL_RenderPresent(g.renderer);
  restore_main_context();
}

void set_fullscreen_ui(bool on) {
  if (!g.window) return;
  g.fullscreen = on;
  SDL_SetWindowFullscreen(g.window, on);
  g.dirty = true;
}

}  // namespace

void video_init(SDL_Window* main_window, SDL_GLContext main_context) {
  g.main_window = main_window;
  g.main_context = main_context;
}

void video_service() {
  for (;;) {
    std::shared_ptr<Task> t;
    {
      std::lock_guard<std::mutex> lock(g.tasks_m);
      if (g.tasks.empty()) break;
      t = g.tasks.front();
      g.tasks.pop_front();
    }
    t->fn();
    {
      std::lock_guard<std::mutex> lock(t->m);
      t->done = true;
    }
    t->cv.notify_all();
  }
  draw();
}

bool video_handle_event(const SDL_Event& e) {
  const std::uint32_t id = g.window_id;
  if (!id) return false;
  switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      if (e.window.windowID != id) return false;
      destroy_window();  // closing the output window never quits the app
      return true;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
      if (e.window.windowID != id) return false;
      g.fullscreen = true;
      return true;
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
      if (e.window.windowID != id) return false;
      g.fullscreen = false;
      return true;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      if (e.window.windowID != id) return false;
      g.dirty = true;
      return true;
    case SDL_EVENT_KEY_DOWN:
      if (e.key.windowID != id) return false;
      if (e.key.key == SDLK_ESCAPE && g.fullscreen) set_fullscreen_ui(false);  // Escape leaves full screen
      return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
      if (e.button.windowID != id) return false;
      if (e.button.button == SDL_BUTTON_LEFT && e.button.clicks == 2) set_fullscreen_ui(!g.fullscreen);  // double-click toggles
      return true;
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
      return e.key.windowID == id;  // same slot in the union for key and text events
    case SDL_EVENT_MOUSE_BUTTON_UP:
      return e.button.windowID == id;
    case SDL_EVENT_MOUSE_MOTION:
      return e.motion.windowID == id;
    case SDL_EVENT_MOUSE_WHEEL:
      return e.wheel.windowID == id;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MOUSE_ENTER:
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
    case SDL_EVENT_WINDOW_SHOWN:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MOVED:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
      return e.window.windowID == id;
    default:
      return false;
  }
}

bool video_is_open_now() { return g.open; }
SDL_WindowID video_window_id() { return g.window_id; }
void video_set_capture(const std::string& png_path) {
  on_ui([&] {
    g.capture = png_path;
    g.dirty = true;
  });
}

void video_shutdown() {
  destroy_window();
  std::lock_guard<std::mutex> lock(g.tasks_m);
  g.tasks.clear();
}

int video_display_count(void*) {
  int n = 1;
  on_ui([&] {
    int count = 0;
    SDL_free(SDL_GetDisplays(&count));
    n = std::max(1, count);
  });
  return n;
}

int video_output_open(void*, int display_index) {
  bool ok = false;
  if (!on_ui([&] { ok = open_ui(display_index); })) return 0;
  return ok ? 1 : 0;
}

void video_output_close(void*) {
  on_ui([] { destroy_window(); });
}

int video_output_is_open(void*) { return g.open ? 1 : 0; }

void video_output_set_fullscreen(void*, int on) {
  on_ui([on] { set_fullscreen_ui(on != 0); });
}

int video_output_is_fullscreen(void*) { return g.fullscreen ? 1 : 0; }

void video_output_present(void*, const std::uint8_t* bgra, int width, int height, int stride_bytes) {
  if (!g.open || !bgra || width <= 0 || height <= 0 || stride_bytes < width * 4) return;
  std::lock_guard<std::mutex> lock(g.frame_m);
  g.frame.resize(static_cast<std::size_t>(width) * height * 4);
  for (int y = 0; y < height; ++y)
    std::memcpy(g.frame.data() + static_cast<std::size_t>(y) * width * 4, bgra + static_cast<std::size_t>(y) * stride_bytes,
                static_cast<std::size_t>(width) * 4);
  g.frame_w = width;
  g.frame_h = height;
  g.frame_new = true;
}

}  // namespace deckhand::shell
