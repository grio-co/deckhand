#pragma once
// The picture stored in a music file's tags (the cover), as a round image for the platter.
// Read from ID3v2.2 / 2.3 / 2.4 tags (MP3, and whatever else starts with one). No third-party code; never throws and never
// reads out of bounds.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "deckhand/gfx/png.hpp"

namespace deckhand {

struct EmbeddedPicture {
  std::string format;               // "png", "jpeg" or "" (something else: the platform decoder may still know it)
  std::vector<std::uint8_t> data;   // the picture file as it is stored in the tag
};

// The front cover of an ID3v2 tag held in `data` (the first picture when none is marked as the front cover).
bool id3_picture(const std::uint8_t* data, std::size_t size, EmbeddedPicture& out);
// Same for a file: reads only the tag at its start (at most 32 MB of it).
bool embedded_picture(const std::string& path, EmbeddedPicture& out);

// `src` cut to its centre square, scaled to size x size and masked to a disc (anti-aliased edge, transparent outside).
gfx::Image cover_disc(const gfx::Image& src, int size);

// The cover of the file as a disc, or null when it has none or it cannot be decoded. PNG everywhere; JPEG and the rest
// through the platform's picture decoder where the video module is built (macOS).
std::shared_ptr<const gfx::Image> load_cover_disc(const std::string& path, int size = 256);
// The same from a picture file (a cover kept in <data>/covers for a file that has none in its tags).
std::shared_ptr<const gfx::Image> load_picture_disc(const std::string& picture_file, int size = 256);

}  // namespace deckhand
