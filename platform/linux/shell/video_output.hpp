// The video output window (docs/VIDEO.md): a second SDL window that shows the BGRA picture the core presents, fitted
// to the window with the aspect ratio kept (black bars). Mirrors platform/macos/VideoOutput. The dh_platform
// callbacks may be called from any thread; the window itself is only touched on the UI thread (the main loop calls
// service() every turn), and callers from other threads wait briefly for it.
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <functional>
#include <string>

namespace deckhand::shell {

// Call once, on the UI thread, after the main window and its GL context exist.
void video_init(SDL_Window* main_window, SDL_GLContext main_context);
// Run pending requests and draw the newest picture. UI thread, every loop turn.
void video_service();
// Offers an SDL event: true when it belonged to the video window (and was handled).
bool video_handle_event(const SDL_Event& e);
bool video_is_open_now();
void video_shutdown();
// Test hook: after the next frame is drawn, write the window contents to this PNG.
void video_set_capture(const std::string& png_path);
SDL_WindowID video_window_id();

// dh_platform callbacks (user is unused).
int video_display_count(void*);
int video_output_open(void*, int display_index);
void video_output_close(void*);
int video_output_is_open(void*);
void video_output_set_fullscreen(void*, int on);
int video_output_is_fullscreen(void*);
void video_output_present(void*, const std::uint8_t* bgra, int width, int height, int stride_bytes);

}  // namespace deckhand::shell
