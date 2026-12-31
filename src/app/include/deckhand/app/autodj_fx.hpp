// The arithmetic behind AutoDJ's on-screen effects: where a sparkle sits on the edge of a window, and where the
// sparkles that drip from a control are at a given moment. Pure functions of time (no particle state), so a frame can
// be drawn at any time, in any window, and tested without a screen.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace deckhand::autodj::fx {

struct Pt {
  float x = 0, y = 0;
};

// 0..1 from a number: the same in gives the same out.
inline float hash01(std::uint32_t v) {
  v ^= v >> 16;
  v *= 0x7feb352dU;
  v ^= v >> 15;
  v *= 0x846ca68bU;
  v ^= v >> 16;
  return static_cast<float>(v & 0xFFFFFFu) / static_cast<float>(0x1000000);
}

inline std::uint32_t seed_of(std::string_view name) {
  std::uint32_t h = 2166136261u;
  for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
  return h;
}

inline float fract(double v) { return static_cast<float>(v - std::floor(v)); }

// The point at u (0..1, wrapping) of the way round a w x h rectangle, clockwise from the top left corner.
inline Pt perimeter_point(float w, float h, float u) {
  w = std::max(0.0f, w);
  h = std::max(0.0f, h);
  const float total = 2 * (w + h);
  if (total <= 0) return {};
  float d = (u - std::floor(u)) * total;
  if (d < w) return {d, 0};
  d -= w;
  if (d < h) return {w, d};
  d -= h;
  if (d < w) return {w - d, h};
  d -= w;
  return {0, h - d};
}

// How bright sparkle k of the edge is at time t (seconds): mostly dark, with short flashes.
inline float twinkle(int k, double t) {
  const float phase = hash01(static_cast<std::uint32_t>(k) * 2654435761u) * 6.2831853f;
  const float speed = 1.6f + 2.2f * hash01(static_cast<std::uint32_t>(k) + 977u);
  const float s = std::sin(static_cast<float>(t) * speed + phase);
  return s <= 0 ? 0.0f : s * s * s;
}

struct Drip {
  float x = 0, y = 0;   // centre
  float alpha = 0;      // 0..lit
  float size = 0;       // radius in points
  bool star = false;    // still young: drawn as a star, later as a dot
};

// Sparkle k of n dripping from the bottom edge of the control at (x, y, w, h), at time t. Each falls `drop` points,
// speeding up, shrinking and fading, then starts again somewhere else along the edge.
inline Drip drip(float x, float y, float w, float h, int k, int n, double t, std::uint32_t seed, float lit, float drop = 34.0f) {
  n = std::max(1, n);
  const double pos = t * 0.85 + static_cast<double>(k) / n + hash01(seed + static_cast<std::uint32_t>(k) * 31u);
  const float phase = fract(pos);
  const auto cycle = static_cast<std::uint32_t>(static_cast<std::int64_t>(std::floor(pos)) & 0xFFFF);
  const std::uint32_t id = seed ^ (static_cast<std::uint32_t>(k) * 7919u) ^ (cycle * 104729u);
  Drip d;
  d.x = x + w * hash01(id) + std::sin(phase * 6.2831853f + hash01(id + 3u) * 6.2831853f) * 1.5f;
  d.y = y + h + phase * phase * drop * (0.7f + 0.6f * hash01(id + 1u));
  const float life = 1.0f - phase;
  d.alpha = std::clamp(lit, 0.0f, 1.0f) * life * std::sqrt(life);
  d.size = 0.8f + 2.4f * life;
  d.star = phase < 0.45f;
  return d;
}

}  // namespace deckhand::autodj::fx
