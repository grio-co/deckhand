// The few X11 calls the shell needs that SDL3 has no API for: is a compositing manager running (without one an ARGB window
// is not blended), and window shapes (the input shape lets a click fall through to the window behind; the bounding shape
// cuts a non-rectangular window out when there is no compositor). libX11 and libXext are loaded at run time through
// SDL_LoadObject, so nothing is linked and a system without them (Wayland only) simply reports "unavailable".
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>

namespace deckhand::shell::x11 {

// True when a compositing manager owns _NET_WM_CM_S<screen> on the display named by $DISPLAY. Opens its own connection.
bool compositor_running();
// True when the SHAPE extension can be used (libXext loads and the server has it) on this window's display.
bool shape_available(SDL_Window* window);

enum class ShapeKind { Input, Bounding };
// Restricts the window to the pixels whose mask byte is non-zero (mask is w x h, one byte per window unit, row-major). A null
// mask, or one with every pixel set, removes the shape. Returns false when the call is unavailable.
bool set_shape(SDL_Window* window, ShapeKind kind, int w, int h, const std::uint8_t* mask);

}  // namespace deckhand::shell::x11
