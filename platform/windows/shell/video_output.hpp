// The video output window (docs/VIDEO.md): a second top-level window that shows the BGRA picture the core hands over,
// aspect-fit on black (GDI StretchDIBits), on a chosen monitor, with a borderless full-screen toggle (Escape leaves it,
// a double click toggles it). Opened only on the explicit action. The dh_platform video_* callbacks may come from any
// thread: the work is marshalled to the UI thread (a message-only control window), pictures are copied and painted there.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "deckhand/app/capi.h"
#include "keys.hpp"

namespace deckhand::shell {

class VideoOutput {
 public:
  static VideoOutput& instance();

  // UI thread, once, before the callbacks are used: registers the window classes and creates the control window.
  bool init(HINSTANCE instance, HICON icon);
  // UI thread: closes the window and the control window. Safe to call twice.
  void shutdown();
  // The core whose shortcuts keys typed in the video window go to (null before it exists and after it is destroyed).
  void set_core(dh_app* core) { core_ = core; }

  int display_count();
  int open(int display_index);
  void close();
  int is_open() const { return open_.load() ? 1 : 0; }
  void set_fullscreen(int on);
  int is_fullscreen() const { return full_.load() ? 1 : 0; }
  void present(const std::uint8_t* bgra, int width, int height, int stride_bytes);

 private:
  VideoOutput() = default;
  VideoOutput(const VideoOutput&) = delete;
  VideoOutput& operator=(const VideoOutput&) = delete;

  static LRESULT CALLBACK control_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  static LRESULT CALLBACK video_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

  LRESULT call_ui(UINT msg, WPARAM wp, LPARAM lp);
  int open_on_ui(int display_index);
  void close_on_ui();
  void set_fullscreen_on_ui(bool on);
  void paint(HDC dc, HWND hwnd);

  HINSTANCE instance_ = nullptr;
  HICON icon_ = nullptr;
  std::atomic<HWND> control_{nullptr};  // message-only, created once on the UI thread
  std::atomic<HWND> window_{nullptr};
  std::atomic<bool> open_{false}, full_{false}, paint_pending_{false};
  bool fullscreen_ = false;          // UI thread copy of full_
  DWORD saved_style_ = 0;
  WINDOWPLACEMENT saved_place_{};
  dh_app* core_ = nullptr;
  KeyRouter keys_;

  std::mutex mutex_;                 // guards the picture
  std::vector<std::uint8_t> pixels_; // tightly packed B,G,R,A rows, top row first
  int width_ = 0, height_ = 0;
};

}  // namespace deckhand::shell
