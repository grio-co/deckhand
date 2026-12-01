#pragma once
// Display orientation of a stored picture: the transform that turns the frame a decoder delivers into the upright one
// (phone videos carry a rotation in the container, still pictures an EXIF orientation). Pure C++, no platform code: every
// decoder calls this one helper.
//
// An Orientation is one of the eight rotations/mirrorings of a rectangle, stored as the 2x2 matrix {a, b, c, d} with entries
// in -1, 0, 1 that maps a stored pixel (x, y) (x to the right, y down) to its upright position
//   x' = a*x + c*y,  y' = b*x + d*y   (plus the offset that keeps the result inside the picture).
// This is the convention of QuickTime/MP4 matrices, CGAffineTransform (AVAssetTrack.preferredTransform) and FFmpeg's display
// matrix, so those pass straight in. {0,1,-1,0} turns the picture 90 degrees clockwise.
#include <cstddef>
#include <cstdint>

#include "deckhand/video/frame.hpp"

namespace deckhand::video {

struct Orientation {
  int a = 1, b = 0, c = 0, d = 1;
  bool identity() const { return a == 1 && b == 0 && c == 0 && d == 1; }
  bool swaps_axes() const { return a == 0; }  // a quarter turn: width and height trade places
  bool operator==(const Orientation& o) const { return a == o.a && b == o.b && c == o.c && d == o.d; }
};

// Mirror left-right first (when `mirror`), then turn `clockwise_degrees` clockwise. Any multiple of 90 (negative allowed);
// other angles round to the nearest quarter turn.
Orientation make_orientation(double clockwise_degrees, bool mirror = false);
// A container matrix (a, b, c, d as above, any scale); anything that is not a quarter turn or mirror of one (shear, odd
// angles, zero) gives the identity.
Orientation orientation_from_matrix(double a, double b, double c, double d);
// EXIF orientation tag 1..8 (anything else: identity).
Orientation orientation_from_exif(int tag);
// First `first`, then `second`.
Orientation compose(const Orientation& first, const Orientation& second);

// Size of the upright picture for a stored w x h.
inline void oriented_size(const Orientation& o, int w, int h, int* ow, int* oh) {
  *ow = o.swaps_axes() ? h : w;
  *oh = o.swaps_axes() ? w : h;
}

// Upright copy of a stored BGRA picture (`stride` bytes per row, at least w*4). Sets out->width/height/bgra (time untouched).
// Needs w, h > 0 and out != src memory.
void orient_pixels(const std::uint8_t* src, int w, int h, std::size_t stride, const Orientation& o, Frame* out);
// Upright copy of a frame (keeps its time).
Frame orient_frame(const Frame& f, const Orientation& o);

}  // namespace deckhand::video
