#include "x11_support.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace deckhand::shell::x11 {
namespace {

// Opaque X types: only pointers and integers cross the boundary, so no X headers are needed.
using Display = void;
using XID = unsigned long;
using Atom = unsigned long;

struct Api {
  SDL_SharedObject* x11 = nullptr;
  SDL_SharedObject* ext = nullptr;
  Display* (*XOpenDisplay)(const char*) = nullptr;
  int (*XCloseDisplay)(Display*) = nullptr;
  int (*XDefaultScreen)(Display*) = nullptr;
  Atom (*XInternAtom)(Display*, const char*, int) = nullptr;
  XID (*XGetSelectionOwner)(Display*, Atom) = nullptr;
  XID (*XCreateBitmapFromData)(Display*, XID, const char*, unsigned, unsigned) = nullptr;
  int (*XFreePixmap)(Display*, XID) = nullptr;
  int (*XFlush)(Display*) = nullptr;
  int (*XShapeQueryExtension)(Display*, int*, int*) = nullptr;
  void (*XShapeCombineMask)(Display*, XID, int, int, int, XID, int) = nullptr;
  bool ok = false;
};

template <class F>
bool load(SDL_SharedObject* lib, const char* name, F& fn) {
  fn = reinterpret_cast<F>(SDL_LoadFunction(lib, name));
  return fn != nullptr;
}

const Api& api() {
  static const Api a = [] {
    Api r;
    r.x11 = SDL_LoadObject("libX11.so.6");
    if (!r.x11) return r;
    const bool core = load(r.x11, "XOpenDisplay", r.XOpenDisplay) && load(r.x11, "XCloseDisplay", r.XCloseDisplay) &&
                      load(r.x11, "XDefaultScreen", r.XDefaultScreen) && load(r.x11, "XInternAtom", r.XInternAtom) &&
                      load(r.x11, "XGetSelectionOwner", r.XGetSelectionOwner) &&
                      load(r.x11, "XCreateBitmapFromData", r.XCreateBitmapFromData) && load(r.x11, "XFreePixmap", r.XFreePixmap) &&
                      load(r.x11, "XFlush", r.XFlush);
    r.ext = SDL_LoadObject("libXext.so.6");
    if (core && r.ext)
      r.ok = load(r.ext, "XShapeQueryExtension", r.XShapeQueryExtension) && load(r.ext, "XShapeCombineMask", r.XShapeCombineMask);
    return r;
  }();
  return a;
}

bool window_handles(SDL_Window* w, Display*& dpy, XID& id) {
  const SDL_PropertiesID p = SDL_GetWindowProperties(w);
  dpy = SDL_GetPointerProperty(p, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
  id = static_cast<XID>(SDL_GetNumberProperty(p, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
  return dpy && id;
}

}  // namespace

bool compositor_running() {
  const Api& a = api();
  if (!a.x11 || !a.XOpenDisplay) return false;
  Display* d = a.XOpenDisplay(nullptr);
  if (!d) return false;
  char name[32];
  std::snprintf(name, sizeof name, "_NET_WM_CM_S%d", a.XDefaultScreen(d));
  const bool owned = a.XGetSelectionOwner(d, a.XInternAtom(d, name, 0)) != 0;
  a.XCloseDisplay(d);
  return owned;
}

bool shape_available(SDL_Window* window) {
  const Api& a = api();
  Display* d = nullptr;
  XID id = 0;
  if (!a.ok || !window_handles(window, d, id)) return false;
  int ev = 0, err = 0;
  return a.XShapeQueryExtension(d, &ev, &err) != 0;
}

bool set_shape(SDL_Window* window, ShapeKind kind, int w, int h, const std::uint8_t* mask) {
  const Api& a = api();
  Display* d = nullptr;
  XID id = 0;
  if (!a.ok || w <= 0 || h <= 0 || !window_handles(window, d, id)) return false;
  const int shape_kind = kind == ShapeKind::Input ? 2 : 0;  // ShapeInput, ShapeBounding
  bool all = true;
  if (mask)
    for (std::size_t i = 0, n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h); i < n && all; ++i) all = mask[i] != 0;
  if (!mask || all) {
    a.XShapeCombineMask(d, id, shape_kind, 0, 0, 0 /* None */, 0 /* ShapeSet */);
    a.XFlush(d);
    return true;
  }
  // X bitmaps are rows padded to whole bytes, least significant bit first.
  const std::size_t stride = (static_cast<std::size_t>(w) + 7) / 8;
  std::vector<char> bits(stride * static_cast<std::size_t>(h), 0);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x)
      if (mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)])
        bits[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) / 8] |= static_cast<char>(1 << (x % 8));
  const XID pm = a.XCreateBitmapFromData(d, id, bits.data(), static_cast<unsigned>(w), static_cast<unsigned>(h));
  if (!pm) return false;
  a.XShapeCombineMask(d, id, shape_kind, 0, 0, pm, 0);
  a.XFreePixmap(d, pm);
  a.XFlush(d);
  return true;
}

}  // namespace deckhand::shell::x11
