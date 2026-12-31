#include "deckhand/midi/pad_config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace deckhand {

namespace {
struct Fx {
  const char* name;
  EffectKind kind;
};
const Fx kFx[] = {
    {"echo", EffectKind::Echo},           {"ping_pong", EffectKind::PingPong},       {"reverb", EffectKind::Reverb},
    {"spiral", EffectKind::Spiral},       {"low_cut_echo", EffectKind::LowCutEcho},  {"filter_sweep", EffectKind::FilterSweep},
    {"flanger", EffectKind::Flanger},     {"phaser", EffectKind::Phaser},            {"roll", EffectKind::Roll},
    {"transform", EffectKind::Transform}, {"pitch", EffectKind::Pitch},              {"crusher", EffectKind::Crusher},
    {"vinyl_brake", EffectKind::VinylBrake}, {"backspin", EffectKind::Backspin},
};
constexpr int kFxCount = static_cast<int>(sizeof kFx / sizeof kFx[0]);

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::string cur;
  for (const char c : s) {
    if (c == sep) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  out.push_back(cur);
  return out;
}

std::string number(float v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
  return buf;
}

bool beats_ok(float b) { return std::isfinite(b) && b >= 0.0625f && b <= 64.0f; }
}  // namespace

const char* pad_effect_name(int kind) {
  for (const Fx& f : kFx)
    if (static_cast<int>(f.kind) == kind) return f.name;
  return "";
}

int pad_effect_kind(const std::string& name) {
  for (const Fx& f : kFx)
    if (name == f.name) return static_cast<int>(f.kind);
  return -1;
}

int pad_effect_count() { return kFxCount; }
int pad_effect_at(int i) { return static_cast<int>(kFx[std::clamp(i, 0, kFxCount - 1)].kind); }

PadConfig::PadConfig() {
  // Pad FX: 1-8 and 9-16 are the two pad FX banks of the common two-deck controllers.
  static const EffectKind fx_default[kUserPads] = {
      EffectKind::Echo, EffectKind::PingPong, EffectKind::Reverb, EffectKind::Spiral,
      EffectKind::LowCutEcho, EffectKind::FilterSweep, EffectKind::Flanger, EffectKind::Phaser,
      EffectKind::Roll, EffectKind::Transform, EffectKind::Pitch, EffectKind::Crusher,
      EffectKind::VinylBrake, EffectKind::Backspin, EffectKind::Echo, EffectKind::PingPong};
  static const float beats_default[kUserPads] = {1, 1, 1, 1, 1, 4, 4, 4, 0.5f, 0.5f, 1, 1, 1, 1, 0.25f, 0.25f};
  static const float jump_default[kUserPads] = {-1, 1, -2, 2, -4, 4, -8, 8, -16, 16, -32, 32, -0.5f, 0.5f, -0.25f, 0.25f};
  for (int i = 0; i < kUserPads; ++i) {
    hotcue[i] = i;
    fx[i] = static_cast<int>(fx_default[i]);
    fx_beats[i] = beats_default[i];
    jump[i] = jump_default[i];
  }
}

std::string PadConfig::to_text() const {
  std::string out = "hotcue=";
  for (int i = 0; i < kUserPads; ++i) out += (i ? "," : "") + std::to_string(hotcue[i] + 1);
  out += ";fx=";
  for (int i = 0; i < kUserPads; ++i) out += std::string(i ? "," : "") + pad_effect_name(fx[i]) + ":" + number(fx_beats[i]);
  out += ";jump=";
  for (int i = 0; i < kUserPads; ++i) out += (i ? "," : "") + number(jump[i]);
  return out;
}

PadConfig PadConfig::from_text(const std::string& text) {
  PadConfig c;
  for (const std::string& part : split(text, ';')) {
    const auto eq = part.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = part.substr(0, eq);
    const std::vector<std::string> vals = split(part.substr(eq + 1), ',');
    for (int i = 0; i < kUserPads && i < static_cast<int>(vals.size()); ++i) {
      const std::string& v = vals[static_cast<std::size_t>(i)];
      if (v.empty()) continue;
      if (key == "hotcue") {
        const int n = std::atoi(v.c_str());
        if (n >= 1 && n <= kHotCues) c.hotcue[i] = n - 1;
      } else if (key == "fx") {
        const auto colon = v.find(':');
        const int kind = pad_effect_kind(v.substr(0, colon));
        if (kind >= 0) c.fx[i] = kind;
        if (colon != std::string::npos) {
          const float b = static_cast<float>(std::atof(v.c_str() + colon + 1));
          if (beats_ok(b)) c.fx_beats[i] = b;
        }
      } else if (key == "jump") {
        const float b = static_cast<float>(std::atof(v.c_str()));
        if (beats_ok(std::fabs(b))) c.jump[i] = b;
      }
    }
  }
  return c;
}

}  // namespace deckhand
