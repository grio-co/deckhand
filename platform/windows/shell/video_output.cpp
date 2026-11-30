#include "video_output.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace deckhand::shell {

namespace {

constexpr UINT kCtlOpen = WM_APP + 1;     // lp = display index; result 1 on success
constexpr UINT kCtlClose = WM_APP + 2;
constexpr UINT kCtlFull = WM_APP + 3;     // wp = 1 on, 0 off
constexpr UINT kCtlRepaint = WM_APP + 4;
constexpr wchar_t kControlClass[] = L"DeckHandVideoControl";
constexpr wchar_t kVideoClass[] = L"DeckHandVideoWindow";
constexpr int kMaxSide = 16384;

BOOL CALLBACK enum_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM lp) {
  reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(monitor);
  return TRUE;
}

bool is_primary(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof info;
  return GetMonitorInfoW(monitor, &info) && (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
}

// Index 0 is the primary monitor (as on macOS, where it is the one with the menu bar), the others follow in system order.
std::vector<HMONITOR> monitors() {
  std::vector<HMONITOR> list;
  EnumDisplayMonitors(nullptr, nullptr, &enum_monitor, reinterpret_cast<LPARAM>(&list));
  std::stable_partition(list.begin(), list.end(), [](HMONITOR m) { return is_primary(m); });
  if (list.empty()) list.push_back(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
  return list;
}

}  // namespace

VideoOutput& VideoOutput::instance() {
  static VideoOutput v;
  return v;
}

bool VideoOutput::init(HINSTANCE instance, HICON icon) {
  if (control_) return true;
  instance_ = instance;
  icon_ = icon;
  WNDCLASSEXW cc{};
  cc.cbSize = sizeof cc;
  cc.lpfnWndProc = &VideoOutput::control_proc;
  cc.hInstance = instance;
  cc.lpszClassName = kControlClass;
  RegisterClassExW(&cc);
  WNDCLASSEXW vc{};
  vc.cbSize = sizeof vc;
  vc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
  vc.lpfnWndProc = &VideoOutput::video_proc;
  vc.hInstance = instance;
  vc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
  vc.hIcon = icon;
  vc.hIconSm = icon;
  vc.lpszClassName = kVideoClass;
  RegisterClassExW(&vc);
  control_ = CreateWindowExW(0, kControlClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
  return control_.load() != nullptr;
}

void VideoOutput::shutdown() {
  core_ = nullptr;
  if (window_.load()) close_on_ui();
  if (control_) {
    HWND c = control_;
    control_ = nullptr;
    DestroyWindow(c);
  }
}

LRESULT VideoOutput::call_ui(UINT msg, WPARAM wp, LPARAM lp) {
  HWND c = control_;
  if (!c) return 0;
  DWORD_PTR result = 0;
  // Same thread: the procedure runs at once. Other threads wait for the UI thread (unless it hangs).
  if (!SendMessageTimeoutW(c, msg, wp, lp, SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 5000, &result)) return 0;
  return static_cast<LRESULT>(result);
}

int VideoOutput::display_count() { return static_cast<int>(std::max<std::size_t>(1, monitors().size())); }

int VideoOutput::open(int display_index) { return static_cast<int>(call_ui(kCtlOpen, 0, static_cast<LPARAM>(display_index))); }
void VideoOutput::close() { call_ui(kCtlClose, 0, 0); }
void VideoOutput::set_fullscreen(int on) { call_ui(kCtlFull, on ? 1 : 0, 0); }

int VideoOutput::open_on_ui(int display_index) {
  const std::vector<HMONITOR> list = monitors();
  const std::size_t index = display_index >= 0 && static_cast<std::size_t>(display_index) < list.size() ? static_cast<std::size_t>(display_index) : 0;
  MONITORINFO info{};
  info.cbSize = sizeof info;
  if (!GetMonitorInfoW(list[index], &info)) return 0;
  const int work_w = info.rcWork.right - info.rcWork.left, work_h = info.rcWork.bottom - info.rcWork.top;
  // A 16:9 window of up to 70 % of the work area, centred on it.
  int w = work_w * 7 / 10, h = work_h * 7 / 10;
  if (static_cast<long long>(w) * 9 > static_cast<long long>(h) * 16) w = h * 16 / 9;
  else h = w * 9 / 16;
  const int x = info.rcWork.left + (work_w - w) / 2, y = info.rcWork.top + (work_h - h) / 2;
  HWND win = window_.load();
  if (!win) {
    win = CreateWindowExW(0, kVideoClass, L"DeckHand Video", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, instance_, this);
    if (!win) return 0;
    window_.store(win);
    ShowWindow(win, SW_SHOWNORMAL);
  } else {
    if (fullscreen_) set_fullscreen_on_ui(false);
    if (IsIconic(win)) ShowWindow(win, SW_RESTORE);
    SetWindowPos(win, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(win, SW_SHOW);
  }
  open_.store(true);
  SetForegroundWindow(win);
  InvalidateRect(win, nullptr, FALSE);
  return 1;
}

void VideoOutput::close_on_ui() {
  HWND win = window_.load();
  if (win) DestroyWindow(win);  // WM_DESTROY resets the state
  open_.store(false);
  full_.store(false);
}

void VideoOutput::set_fullscreen_on_ui(bool on) {
  HWND win = window_.load();
  if (!win || on == fullscreen_) return;
  if (on) {
    MONITORINFO info{};
    info.cbSize = sizeof info;
    saved_place_ = WINDOWPLACEMENT{};
    saved_place_.length = sizeof saved_place_;
    if (!GetWindowPlacement(win, &saved_place_) || !GetMonitorInfoW(MonitorFromWindow(win, MONITOR_DEFAULTTONEAREST), &info)) return;
    saved_style_ = static_cast<DWORD>(GetWindowLongPtrW(win, GWL_STYLE));
    fullscreen_ = true;  // before the size change, so the aspect lock leaves the rectangle alone
    SetWindowLongPtrW(win, GWL_STYLE, static_cast<LONG_PTR>((saved_style_ & ~static_cast<DWORD>(WS_OVERLAPPEDWINDOW)) | WS_POPUP));
    SetWindowPos(win, HWND_TOP, info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right - info.rcMonitor.left,
                 info.rcMonitor.bottom - info.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  } else {
    fullscreen_ = false;
    SetWindowLongPtrW(win, GWL_STYLE, static_cast<LONG_PTR>(saved_style_));
    SetWindowPlacement(win, &saved_place_);
    SetWindowPos(win, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
  full_.store(fullscreen_);
  SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
  InvalidateRect(win, nullptr, FALSE);
}

void VideoOutput::present(const std::uint8_t* bgra, int width, int height, int stride_bytes) {
  if (!bgra || width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide || !open_.load()) return;
  const std::size_t row = static_cast<std::size_t>(width) * 4;
  const std::size_t stride = std::max<std::size_t>(row, stride_bytes > 0 ? static_cast<std::size_t>(stride_bytes) : 0);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    pixels_.resize(row * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y)
      std::memcpy(pixels_.data() + row * static_cast<std::size_t>(y), bgra + stride * static_cast<std::size_t>(y), row);
    width_ = width;
    height_ = height;
  }
  HWND c = control_;
  if (c && !paint_pending_.exchange(true) && !PostMessageW(c, kCtlRepaint, 0, 0)) paint_pending_.store(false);
}

void VideoOutput::paint(HDC dc, HWND hwnd) {
  RECT rc{};
  GetClientRect(hwnd, &rc);
  const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
  HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  std::lock_guard<std::mutex> lock(mutex_);
  if (width_ <= 0 || height_ <= 0 || pixels_.empty() || cw < 1 || ch < 1) {
    FillRect(dc, &rc, black);
    return;
  }
  int dw = cw, dh = static_cast<int>(static_cast<long long>(cw) * height_ / width_);
  if (dh > ch) {
    dh = ch;
    dw = static_cast<int>(static_cast<long long>(ch) * width_ / height_);
  }
  if (dw < 1 || dh < 1) {
    FillRect(dc, &rc, black);
    return;
  }
  const int dx = (cw - dw) / 2, dy = (ch - dh) / 2;
  const RECT bars[4] = {{0, 0, cw, dy}, {0, dy + dh, cw, ch}, {0, dy, dx, dy + dh}, {dx + dw, dy, cw, dy + dh}};
  for (const RECT& b : bars)
    if (b.right > b.left && b.bottom > b.top) FillRect(dc, &b, black);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = width_;
  bi.bmiHeader.biHeight = -height_;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  SetStretchBltMode(dc, dw == width_ && dh == height_ ? COLORONCOLOR : HALFTONE);
  SetBrushOrgEx(dc, 0, 0, nullptr);
  StretchDIBits(dc, dx, dy, dw, dh, 0, 0, width_, height_, pixels_.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
}

LRESULT CALLBACK VideoOutput::control_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  VideoOutput* self = reinterpret_cast<VideoOutput*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
  switch (msg) {
    case kCtlOpen: return self->open_on_ui(static_cast<int>(lp));
    case kCtlClose: self->close_on_ui(); return 1;
    case kCtlFull: self->set_fullscreen_on_ui(wp != 0); return 1;
    case kCtlRepaint: {
      self->paint_pending_.store(false);
      HWND win = self->window_.load();
      if (win) InvalidateRect(win, nullptr, FALSE);
      return 0;
    }
    default: break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK VideoOutput::video_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NCCREATE) {
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  VideoOutput* self = reinterpret_cast<VideoOutput*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
  switch (msg) {
    case WM_CLOSE:  // the window only shows output: closing it never quits the app
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      self->window_.store(nullptr);
      self->open_.store(false);
      self->full_.store(false);
      self->fullscreen_ = false;
      return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      if (dc) self->paint(dc, hwnd);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_SIZING: {
      if (self->fullscreen_) break;
      // Keep the picture 16:9: derive the dragged dimension from the other one (frame sizes taken from the live window).
      RECT outer{}, client{};
      if (!GetWindowRect(hwnd, &outer) || !GetClientRect(hwnd, &client)) break;
      const int nc_w = (outer.right - outer.left) - (client.right - client.left);
      const int nc_h = (outer.bottom - outer.top) - (client.bottom - client.top);
      RECT* r = reinterpret_cast<RECT*>(lp);
      const int cw = std::max(1, static_cast<int>(r->right - r->left) - nc_w), chh = std::max(1, static_cast<int>(r->bottom - r->top) - nc_h);
      if (wp == WMSZ_LEFT || wp == WMSZ_RIGHT) {
        r->bottom = r->top + nc_h + cw * 9 / 16;
      } else if (wp == WMSZ_TOP || wp == WMSZ_BOTTOM) {
        r->right = r->left + nc_w + chh * 16 / 9;
      } else {
        const int new_h = nc_h + cw * 9 / 16;
        if (wp == WMSZ_TOPLEFT || wp == WMSZ_TOPRIGHT) r->top = r->bottom - new_h;
        else r->bottom = r->top + new_h;
      }
      return TRUE;
    }
    case 0x02E0: {  // WM_DPICHANGED: take the rectangle Windows suggests
      if (self->fullscreen_) break;
      const RECT* r = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_SETCURSOR:
      if (self->fullscreen_ && LOWORD(lp) == HTCLIENT) {
        SetCursor(nullptr);  // no pointer on the picture in full screen
        return TRUE;
      }
      break;
    case WM_LBUTTONDBLCLK:
      self->set_fullscreen_on_ui(!self->fullscreen_);
      return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (wp == VK_ESCAPE && self->fullscreen_) {
        self->set_fullscreen_on_ui(false);
        return 0;
      }
      if (msg == WM_SYSKEYDOWN && wp == VK_F4 && (lp & (1 << 29)) != 0) break;  // Alt+F4 closes this window
      if (self->core_ && self->keys_.key_down(self->core_, hwnd, wp, lp)) return 0;  // the app's shortcuts work here too
      if (msg == WM_KEYDOWN || (lp & (1 << 29)) == 0) return 0;
      break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
      if (self->core_) self->keys_.key_up(self->core_, wp, lp);
      if (msg == WM_SYSKEYUP && (wp == VK_MENU || wp == VK_F10)) return 0;  // no system-menu activation
      break;
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR: self->keys_.dead_char(); return 0;
    case WM_CHAR: self->keys_.char_seen(); return 0;
    case WM_KILLFOCUS:
      if (self->core_) self->keys_.release_all(self->core_);
      break;
    default: break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace deckhand::shell
