// Renders the core's draw list with one pipeline: vertex colour x A8 texture alpha, scissor per command.
// OpenGL 3.3 core, or OpenGL ES 3.0 when that is what the driver gives.
#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "deckhand/app/capi.h"

namespace deckhand::shell {

class Renderer {
 public:
  Renderer() = default;
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;
  ~Renderer();

  // A GL context must be current. `gles` selects the ES 3.0 shader dialect. Creates pipeline 0 for that context.
  bool init(bool gles);
  // One-window path: applies the frame's texture uploads and releases, then draws it with pipeline 0.
  void render(const dh_frame& frame, int width_px, int height_px);

  // Several windows (one GL context each, created with context sharing so the texture namespace is one). A pipeline is
  // what a context cannot share (program, vertex array, buffers); add_pipeline() builds one for the CURRENT context and
  // drop_pipeline() frees it while that context is still current. Textures are shared: apply them once per tick from
  // any current context, then draw every window.
  int add_pipeline();
  void drop_pipeline(int pipeline);
  void apply_textures(const dh_frame& uploads_only);
  void draw(const dh_frame& frame, int width_px, int height_px, int pipeline);
  // Reads the back buffer (RGBA, top row first). Call after render(), before swapping.
  bool read_pixels(int width_px, int height_px, std::vector<std::uint8_t>& rgba) const;

 private:
  struct Texture {
    unsigned id = 0;
    std::uint32_t w = 0, h = 0;
  };
  struct Pipeline {
    unsigned program = 0, vao = 0, vbo = 0, ebo = 0;
    int viewport_loc = -1;
  };
  void apply(const dh_tex_upload& u);
  bool build(Pipeline& p) const;
  static void destroy(Pipeline& p);

  bool gles_ = false;
  std::vector<Pipeline> pipelines_;
  std::unordered_map<std::uint32_t, Texture> textures_;
};

// Writes an RGBA image as a PNG (stored deflate blocks, no compression). Returns false on I/O failure.
bool write_png(const char* path, int width, int height, const std::uint8_t* rgba);

}  // namespace deckhand::shell
