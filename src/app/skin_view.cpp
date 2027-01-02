#include "skin_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "deckhand/gfx/png.hpp"
#include "deckhand/log/log.hpp"

namespace deckhand::ui {

namespace {

constexpr float kPi = 3.14159265358979f;

gfx::Color gfx_rgba(int r, int g, int b, int a = 255) { return gfx::rgba(r, g, b, a); }

struct Seg {
  std::string name;
  int idx = -1;  // 0-based; -1 = none
};

std::vector<Seg> split_binding(std::string_view n) {
  std::vector<Seg> out;
  std::size_t i = 0;
  while (i <= n.size()) {
    std::size_t dot = n.find('.', i);
    std::string_view part = n.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i);
    Seg s;
    const std::size_t br = part.find('[');
    if (br == std::string_view::npos) {
      s.name = std::string(part);
    } else {
      s.name = std::string(part.substr(0, br));
      s.idx = std::atoi(std::string(part.substr(br + 1)).c_str()) - 1;
      if (s.idx < 0) s.idx = -2;  // [0] is not a valid 1-based index
    }
    out.push_back(std::move(s));
    if (dot == std::string_view::npos) break;
    i = dot + 1;
  }
  return out;
}

Target control(const std::string& name, int deck = -1, double lo = 0, double hi = 1, double def = 0) {
  Target t;
  t.type = Target::Type::Control;
  t.name = name;
  t.deck = deck;
  t.lo = lo;
  t.hi = hi;
  t.def = def;
  return t;
}
Target action(const std::string& id, int deck = -1) {
  Target t;
  t.type = Target::Type::Action;
  t.name = id;
  t.deck = deck;
  return t;
}
Target info(const std::string& id, int deck = -1) {
  Target t;
  t.type = Target::Type::Info;
  t.name = id;
  t.deck = deck;
  return t;
}

std::string number_text(double v, const std::string& format) {
  char buf[64];
  if (format.size() == 6 && format.compare(0, 5, "fixed") == 0) {
    std::snprintf(buf, sizeof buf, "%.*f", format[5] - '0', v);
  } else if (format == "int") {
    std::snprintf(buf, sizeof buf, "%.0f", v);
  } else if (format == "time") {
    const int total = static_cast<int>(std::fabs(v));
    std::snprintf(buf, sizeof buf, "%s%d:%02d", v < 0 ? "-" : "", total / 60, total % 60);
  } else if (format == "percent") {
    std::snprintf(buf, sizeof buf, "%.0f%%", v * 100);
  } else if (format == "signed") {
    std::snprintf(buf, sizeof buf, "%+.1f", v);
  } else if (format == "db") {
    std::snprintf(buf, sizeof buf, "%.1f dB", v);
  } else {
    std::snprintf(buf, sizeof buf, "%g", v);
  }
  return buf;
}

}  // namespace

// ---- the one binding translation table ---------------------------------------------------------------
Target map_binding(std::string_view n) {
  const std::vector<Seg> s = split_binding(n);
  if (s.empty()) return {};
  const std::string& g = s[0].name;
  const auto rest = [&](std::size_t from) {
    std::string r;
    for (std::size_t i = from; i < s.size(); ++i) r += (r.empty() ? "" : ".") + s[i].name;
    return r;
  };

  if (g == "deck" && s[0].idx >= 0 && s.size() >= 2) {
    const int d = s[0].idx;
    const std::string dn = "deck" + std::to_string(d + 1);
    const std::string k = rest(1);
    for (const char* tog : {"play", "sync", "key_lock", "quantize", "slip", "reverse"})
      if (k == tog) return control(dn + "." + k, d);
    if (k.rfind("stem.", 0) == 0 || k.rfind("stems.", 0) == 0) {  // stems: deck[1].stem.vocals.mute / .active, deck[1].stems.available
      if (k == "stems.available") return info("stems_available", d);
      if (k.rfind("stems.", 0) == 0) return control(dn + "." + k, d);
      const auto dot = k.rfind('.');
      const std::string verb = dot == std::string::npos ? "" : k.substr(dot + 1);
      const std::string base = dot == std::string::npos ? k : k.substr(0, dot);
      if (verb == "active") {  // lit while the stem is audible: the button toggles mute, the lamp is the inverse
        Target t = control(dn + "." + base + ".mute", d);
        t.invert = true;
        return t;
      }
      if (verb == "level") return control(dn + "." + k, d, 0, 1.5, 1.0);
      Target t = control(dn + "." + k, d);
      t.momentary = verb == "isolate";
      return t;
    }
    if (k == "cue") {
      Target t = control(dn + ".cue", d);
      t.momentary = true;
      return t;
    }
    if (k == "tempo") {
      Target t = control(dn + ".tempo", d, -1, 1, 0);
      t.invert = true;  // like the hardware: pull down to speed up
      return t;
    }
    if (k == "tempo_range") {
      Target t = control(dn + ".tempo_range", d);
      t.special = Special::TempoRange;
      return t;
    }
    if (k == "key_shift") return info("key_shift", d);
    if (k == "key_shift.minus" || k == "key_shift.plus") {
      Target t = control(dn + ".key_shift", d, -12, 12, 0);
      t.special = Special::Step;
      t.step = k == "key_shift.plus" ? 1 : -1;
      return t;
    }
    if (k == "key_shift.reset") {
      Target t = control(dn + ".key_shift", d, -12, 12, 0);
      t.special = Special::SetValue;
      return t;
    }
    if (k == "chain") return action("chain", d);
    if (k == "pads.bank") return action("pad_bank", d);
    static const char* const kPadModes[] = {"hotcue", "padfx1", "beatjump", "sampler"};
    for (int m = 0; m < 4; ++m)
      if (k == std::string("pads.mode.") + kPadModes[m]) {
        Target t = action("pad_mode_set", d);
        t.index = m;
        return t;
      }
    for (const char* l : {"in", "out", "beat4", "half", "double"})  // `loop` alone is the label
      if (k == std::string("loop.") + l) return action(std::string("loop_") + l, d);
    if (k == "pads.bank.label") return info("pad_bank", d);
    if (k == "key_sync" || k == "key_match") return control(dn + "." + k, d);
    if (k == "key_sync.status") return info("key_sync_status", d);
    if (s[1].name == "fx" && s[1].idx >= 0 && s.size() == 3) {
      const int slot = s[1].idx;
      const std::string fx = dn + ".fx" + std::to_string(slot + 1) + ".";
      Target t;
      if (s[2].name == "select") {
        t = control(fx + "select", d, 0, 14, 0);
        t.special = Special::FxSelect;
      } else if (s[2].name == "on") {
        t = control(fx + "on", d);
      } else if (s[2].name == "wet") {
        t = control(fx + "wet", d, 0, 1, 0);
      } else if (s[2].name == "name") {
        t = info("fx_name", d);
      } else {
        return {};
      }
      t.index = slot;
      return t;
    }
    if (k == "metronome") return control(dn + ".metronome", d);
    if (s[1].name == "grid" && s.size() == 3) {  // grid editing: one action per button, `step` carries its amount
      static const struct { const char* name; const char* action; double step; } kGrid[] = {
          {"edit", "grid_edit", 0},          {"shift_m10", "grid_shift", -10},   {"shift_m1", "grid_shift", -1},
          {"shift_p1", "grid_shift", 1},     {"shift_p10", "grid_shift", 10},    {"first_beat", "grid_first_beat", 0},
          {"downbeat", "grid_downbeat", 0},  {"cycle", "grid_rotate", 1},        {"bpm_m01", "grid_bpm", -0.1},
          {"bpm_m001", "grid_bpm", -0.01},   {"bpm_p001", "grid_bpm", 0.01},     {"bpm_p01", "grid_bpm", 0.1},
          {"half", "grid_scale", 0.5},       {"double", "grid_scale", 2},        {"tap", "grid_tap", 0},
          {"reanalyse", "grid_reanalyse", 0}, {"lock", "grid_lock", 0},          {"undo", "grid_undo", 0},
          {"add_section", "grid_add_section", 0}, {"remove_section", "grid_remove_section", 0}};
      for (const auto& grid_key : kGrid)
        if (s[2].name == grid_key.name) {
          Target t = action(grid_key.action, d);
          t.step = grid_key.step;
          return t;
        }
      if (s[2].name == "bpm") return info("grid_bpm", d);
      return {};
    }
    if (s[1].name == "cue" && s.size() == 3) {  // memory cues and saved loops of the deck
      static const struct { const char* name; const char* action; } kCue[] = {
          {"memory_set", "cue_memory_set"},   {"memory_delete", "cue_memory_delete"}, {"memory_prev", "cue_memory_prev"},
          {"memory_next", "cue_memory_next"}, {"loop_save", "cue_loop_save"},         {"loop_recall", "cue_loop_recall"},
          {"suggest", "cue_suggest"}};
      for (const auto& c : kCue)
        if (s[2].name == c.name) return action(c.action, d);
      return {};
    }
    if (k == "load") return action("load", d);
    if (k == "eject") return control(dn + ".eject", d);
    for (const char* i : {"waveform", "jog", "pads", "letter", "title", "artist", "bpm", "key", "time", "loop", "loaded", "elapsed", "remaining"})
      if (k == i) return info(i, d);
    return {};
  }

  if (g == "mixer") {
    if (s.size() == 3 && s[1].name == "ch" && s[1].idx >= 0) {
      const int d = s[1].idx;
      const std::string dn = "deck" + std::to_string(d + 1) + ".";
      const std::string k = s[2].name;
      if (k == "trim") return control(dn + "trim", d, 0, 1, 0.5);
      if (k == "filter") return control(dn + "filter", d, 0, 1, 0.5);
      if (k == "fader") return control(dn + "fader", d, 0, 1, 1.0);
      if (k == "cue") return control(dn + "pfl", d);
      if (k == "level") return info("ch_level", d);
    }
    if (s.size() == 4 && s[1].name == "ch" && s[1].idx >= 0 && s[2].name == "eq") {
      const int d = s[1].idx;
      const std::string k = s[3].name;
      if (k == "high" || k == "mid" || k == "low") return control("deck" + std::to_string(d + 1) + ".eq_" + k, d, 0, 1, 0.5);
    }
    if (s.size() == 4 && s[1].name == "master" && s[2].name == "fx" && s[2].idx >= 0) {  // the master bus's effect slots
      const std::string fx = "mixer.fx" + std::to_string(s[2].idx + 1) + ".";
      Target t;
      if (s[3].name == "select") {
        t = control(fx + "select", -1, 0, 14, 0);
        t.special = Special::FxSelect;
      } else if (s[3].name == "on") {
        t = control(fx + "on");
      } else if (s[3].name == "wet") {
        t = control(fx + "wet", -1, 0, 1, 0);
      } else {
        return {};
      }
      t.index = s[2].idx;
      return t;
    }
    const std::string k = rest(1);
    if (k == "crossfader") return control("mixer.crossfader", -1, 0, 1, 0.5);
    if (k == "headphone.volume") return control("mixer.head_level", -1, 0, 1, 0.8);
    if (k == "headphone.mix") return control("mixer.head_mix", -1, 0, 1, 0.5);
    if (k == "master.level") return info("master_level");
    if (k == "master.volume") return control("mixer.master_level", -1, 0, 1, 0.8);
    if (k == "sampler.level") return control("mixer.sampler_level", -1, 0, 1, 0.8);
    if (k == "mic.on") return control("mixer.mic_on");
    if (k == "mic.talkover") return control("mixer.mic_talkover");
    if (k == "mic.monitor") return control("mixer.mic_monitor");
    if (k == "mic.level") return control("mixer.mic_level", -1, 0, 1, 0.8);
    if (k == "mic.eq.low") return control("mixer.mic_eq_low", -1, 0, 1, 0.5);
    if (k == "mic.eq.high") return control("mixer.mic_eq_high", -1, 0, 1, 0.5);
    if (k == "mic.depth") return control("mixer.mic_talkover_depth", -1, -24, 0, -12);
    if (k == "mic.meter") return info("mic_level");
    if (k == "metronome.level") return control("mixer.metronome_level", -1, 0, 1, 0.5);
    return {};
  }

  if (g == "app" && s.size() == 3 && s[1].name == "window" && s[2].idx < 0) return info("window:" + s[2].name);  // true while that module window is shown
  if (g == "app" && s.size() == 2 && s[1].name == "add_files") return action("add_files");
  if (g == "app" && s.size() == 2 && (s[1].name == "touch" || s[1].name == "can_add_files")) return info(s[1].name);
  if (g == "app" && s.size() == 2 && s[1].name == "shift") return action("shift");  // touch screens have no Shift key
  if (g == "app" && s.size() == 2 && s[1].name == "menu_mode") return action("menu_mode");  // nor a second button
  if (g == "app" && s.size() == 3 && s[1].name == "page" && s[2].idx < 0)  // phone layouts: switch page; lit on the current one
    for (const char* p : {"decks", "mixer", "fx", "library"})
      if (s[2].name == p) return action(std::string("page:") + p);
  if (g == "app" && s.size() == 3 && s[1].name == "capture" && s[2].name == "open") return action("capture_open");  // the recording indicator: its text, click opens the recording panel
  if (g == "app" && s.size() == 3 && s[1].name == "controller" && s[2].name == "open") return action("controller_open");  // the controller's name: click opens its panel
  if (g == "app" && s.size() == 2) {
    const std::string& k = s[1].name;
    for (const char* a : {"import", "rec", "export", "language", "skin", "layout", "settings", "sampler", "learn", "chain", "pads", "pad_mode"})
      if (k == a) return action(a);
    for (const char* i : {"any_grid_edit", "controller", "audio", "status", "has_import", "multi_language", "multi_skin", "has_four", "top_row", "rec_time", "tracks_loading", "multi_window", "capture_active", "rec_active", "rec_status"})
      if (k == i) return info(i);
    return {};
  }

  if (g == "browser") {
    const std::string k = rest(1);
    if (k == "tree" || k == "tracks" || k == "search" || k == "count") return info(k);
    if (k == "add_to") return action("add_to");
    if (k == "stems") return action("separate_stems");
    if (k == "remove") return action("remove");
    if (k == "can_remove") return info("can_remove");
    if (k == "playlist.add_list") return action("playlist_add_list");
    if (k == "playlist.add_folder") return action("playlist_add_folder");
    if (k == "playlist.rename") return action("playlist_rename");
    if (k == "playlist.delete") return action("playlist_delete");
    if (k == "playlist.share") return action("playlist_share");
    if (k == "edit") return action("edit_track");
    if (k == "columns") return action("columns");
    if (k == "trash") return action("trash");
    if (k == "layouts") return action("layouts");
    if (k == "locate") return action("locate");
    if (k == "capture") return action("capture");
    if (k == "split") return action("split");
    if (k == "focus_pane") return action("focus_pane");
    if (k == "layout_next") return action("layout_next");
    if (k == "layout_prev") return action("layout_prev");
    if (k == "compatible") return action("compatible");
    if (k == "playlist.add_smart") return action("playlist_add_smart");
    return {};
  }

  if (g == "preview") {  // pre-listen in the headphones: a strip under the browser
    const std::string k = rest(1);
    if (k == "play") return action("preview_play");
    if (k == "stop") return action("preview_stop");
    if (k == "wave") return info("preview_wave");
    if (k == "title") return info("preview_title");
    if (k == "time") return info("preview_time");
    if (k == "level") return control("preview.level", -1, 0, 1, 0.7);
    return {};
  }

  if (g == "sampler") {
    const std::string k = rest(1);
    if (k == "pads") return info("sampler_pads");
    if (k == "level") return control("mixer.sampler_level", -1, 0, 1, 0.8);
    if (k == "stop") return action("sampler_stop");
    return {};
  }
  return {};
}

// ---- colours -----------------------------------------------------------------------------------------
gfx::Color to_gfx(skin::Color c, float opacity) {
  const int a = static_cast<int>(std::lround(static_cast<float>(c & 0xFF) * std::clamp(opacity, 0.0f, 1.0f)));
  return gfx::rgba(static_cast<int>((c >> 24) & 0xFF), static_cast<int>((c >> 16) & 0xFF), static_cast<int>((c >> 8) & 0xFF), a);
}

gfx::Color lerp_color(gfx::Color a, gfx::Color b, float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  gfx::Color out = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    const float x = static_cast<float>((a >> shift) & 0xFF), y = static_cast<float>((b >> shift) & 0xFF);
    out |= static_cast<gfx::Color>(std::lround(x + (y - x) * t)) << shift;
  }
  return out;
}

Theme Theme::defaults() {
  Theme t;
  t.bg = gfx_rgba(16, 18, 22);
  t.panel = gfx_rgba(25, 28, 34);
  t.panel2 = gfx_rgba(35, 39, 47);
  t.line = gfx_rgba(52, 57, 66);
  t.text = gfx_rgba(232, 234, 238);
  t.dim = gfx_rgba(136, 143, 154);
  t.accent = gfx_rgba(70, 130, 255);
  t.warn = gfx_rgba(255, 96, 96);
  t.good = gfx_rgba(80, 210, 120);
  t.hover = gfx_rgba(255, 255, 255, 20);
  t.deck[0] = gfx_rgba(46, 211, 183);
  t.deck[1] = gfx_rgba(255, 176, 46);
  t.deck[2] = gfx_rgba(110, 150, 255);
  t.deck[3] = gfx_rgba(255, 110, 200);
  return t;
}

Theme Theme::from_skin(const skin::Skin& sk) {
  Theme t = defaults();
  const auto pick = [&](gfx::Color& out, std::initializer_list<const char*> names) {
    for (const char* n : names) {
      const auto it = sk.colors.find(n);
      if (it != sk.colors.end()) {
        out = to_gfx(it->second);
        return;
      }
    }
  };
  pick(t.bg, {"bg", "void"});
  pick(t.panel, {"panel", "glass"});
  t.panel2 = lerp_color(t.panel | 0xFF000000u, gfx_rgba(255, 255, 255), 0.05f);  // derived unless the skin names one
  pick(t.panel2, {"panel2"});
  pick(t.line, {"line", "rim"});
  pick(t.text, {"text", "ink"});
  pick(t.dim, {"dim"});
  pick(t.accent, {"accent", "violet", "cyan"});
  pick(t.warn, {"bad", "red", "magenta"});
  pick(t.good, {"good", "cyan"});
  pick(t.hover, {"hover"});
  pick(t.deck[0], {"deck1", "cyan"});
  pick(t.deck[1], {"deck2", "magenta"});
  pick(t.deck[2], {"deck3"});
  pick(t.deck[3], {"deck4"});
  // Overlays need opaque panels even when the skin's panel colour is translucent glass.
  t.panel = lerp_color(t.bg | 0xFF000000u, t.panel | 0xFF000000u, 0.85f);
  t.panel2 |= 0xFF000000u;
  t.bg |= 0xFF000000u;
  return t;
}

// ---- loading and layout ------------------------------------------------------------------------------
bool SkinView::load(const std::string& path, std::string& error) {
  skin::ParseResult r = skin::load_skin(path);
  if (!r.ok()) {
    error = r.describe();
    return false;
  }
  textures_ = std::make_shared<TexSet>(dl_);  // the old set's images are released once no other view shares it
  skin_ = r.skin;
  theme_ = Theme::from_skin(*skin_);
  layout_ = skin::Layout{};
  slots_.clear();
  window_.clear();
  active_ = hot_ = -1;
  extra_ = {};
  if (!skin_->root_dir.empty()) {  // a skin directory: decode its atlas images; they upload with the next frame
    for (const skin::Atlas& a : skin_->atlases) {
      gfx::Image img;
      std::string why;
      if (!gfx::load_png_file(skin_->root_dir + "/" + a.src, img, why)) {
        DH_LOG(Warn, "skin atlas '%s': %s", a.name.c_str(), why.c_str());
        continue;
      }
      gfx::bleed_transparent_colors(img);  // no dark fringes where bilinear sampling meets transparent texels
      Tex t;
      t.w = img.width;
      t.h = img.height;
      t.id = dl_.add_image(img.width, img.height, std::move(img.rgba));
      if (t.id) textures_->map[a.name] = t;
    }
  }
  return true;
}

void SkinView::share_assets(const SkinView& primary) {
  skin_ = primary.skin_;
  theme_ = primary.theme_;
  textures_ = primary.textures_;
  layout_ = skin::Layout{};
  slots_.clear();
  window_.clear();
  active_ = hot_ = -1;
  extra_ = {};
}

// Draws "atlas:region" into r: stretched, or as a nine-slice when the region declares slice insets (corners keep
// their pixel size, edges and centre stretch). Rotation (radians, about the centre) stretches the whole region.
void SkinView::draw_sprite(const std::string& sprite, const skin::Rect& r, float opacity, float radians) {
  const std::size_t colon = sprite.find(':');
  if (!skin_ || colon == std::string::npos || r.w <= 0 || r.h <= 0) return;
  if (!textures_) return;
  const auto tex = textures_->map.find(sprite.substr(0, colon));
  const skin::Atlas* atlas = skin_->find_atlas(sprite.substr(0, colon));
  if (tex == textures_->map.end() || !atlas) return;
  const skin::Region* reg = nullptr;
  for (const skin::Region& g : atlas->regions)
    if (g.name == sprite.substr(colon + 1)) reg = &g;
  if (!reg) return;
  const float tw = static_cast<float>(tex->second.w), th = static_cast<float>(tex->second.h);
  const gfx::Color tint = gfx::rgba(255, 255, 255, static_cast<int>(std::lround(255.0f * std::clamp(opacity, 0.0f, 1.0f))));
  const std::uint32_t id = tex->second.id;
  const skin::Rect& s = reg->src;
  if (!reg->nine_slice || radians != 0) {
    dl_.image(id, r.x, r.y, r.w, r.h, s.x / tw, s.y / th, s.right() / tw, s.bottom() / th, tint, radians);
    return;
  }
  const float l = reg->slice[0], t = reg->slice[1], rr = reg->slice[2], b = reg->slice[3];
  const float kx = std::min(1.0f, r.w / std::max(1.0f, l + rr)), ky = std::min(1.0f, r.h / std::max(1.0f, t + b));
  const float dx[4] = {r.x, r.x + l * kx, r.right() - rr * kx, r.right()};
  const float dy[4] = {r.y, r.y + t * ky, r.bottom() - b * ky, r.bottom()};
  const float sx[4] = {s.x, s.x + l, s.right() - rr, s.right()};
  const float sy[4] = {s.y, s.y + t, s.bottom() - b, s.bottom()};
  for (int j = 0; j < 3; ++j)
    for (int i = 0; i < 3; ++i) {
      const float w = dx[i + 1] - dx[i], h = dy[j + 1] - dy[j];
      if (w <= 0 || h <= 0 || sx[i + 1] <= sx[i] || sy[j + 1] <= sy[j]) continue;
      dl_.image(id, dx[i], dy[j], w, h, sx[i] / tw, sy[j] / th, sx[i + 1] / tw, sy[j + 1] / th, tint, 0);
    }
}

void SkinView::layout(const std::string& window, float w, float h, float il, float it, float ir, float ib) {
  if (!skin_ || skin_->windows.empty()) return;
  const float ox = ox_, oy = oy_;
  if (window == window_ && w == lw_ && h == lh_ && ox == ox_done_ && oy == oy_done_ && il == insets_[0] && it == insets_[1] && ir == insets_[2] && ib == insets_[3] &&
      !layout_.widgets.empty())
    return;
  window_index_ = 0;
  for (std::size_t i = 0; i < skin_->windows.size(); ++i)
    if (skin_->windows[i].id == window) window_index_ = i;
  window_ = window;
  ox_done_ = ox;
  oy_done_ = oy;
  lw_ = w;
  lh_ = h;
  insets_[0] = il;
  insets_[1] = it;
  insets_[2] = ir;
  insets_[3] = ib;
  const skin::Window& win = skin_->windows[window_index_];
  min_w_ = win.min_w;
  min_h_ = win.min_h;
  node_hidden_.assign(skin_->nodes.size(), 0);
  relayout(true);
}

// Solves the layout again with the current hidden set. The widget list has one entry per node in a fixed order,
// so per-widget state (slots_, active_, hot_) stays valid unless `reset_slots`.
void SkinView::relayout(bool reset_slots) {
  const float iw = std::max(64.0f, lw_ - insets_[0] - insets_[2]), ih = std::max(64.0f, lh_ - insets_[1] - insets_[3]);
  layout_ = skin::solve_layout(*skin_, window_index_, iw, ih, 1.0f, &node_hidden_);
  for (skin::ResolvedWidget& rw : layout_.widgets) {
    rw.rect.x += insets_[0] + ox_done_;
    rw.rect.y += insets_[1] + oy_done_;
  }
  if (!reset_slots) return;
  slots_.assign(layout_.widgets.size(), Slot{});
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    const skin::ResolvedWidget& rw = layout_.widgets[i];
    if (!rw.bind.empty()) slots_[i].target = map_binding(rw.bind);
    else if (const auto act = rw.props.find("action"); act != rw.props.end()) slots_[i].target = action(act->second);  // window.toggle:ROLE ...
    if (rw.kind == skin::Kind::PathFader) {
      std::string why;
      const auto d = rw.props.find("d");
      if (d != rw.props.end() && skin::parse_path(d->second, slots_[i].curve, why)) {
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (const skin::Point& p : slots_[i].curve.pts) {
          x0 = std::min(x0, p.x); y0 = std::min(y0, p.y); x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
        }
        slots_[i].vb_w = std::max(1.0f, x1);
        slots_[i].vb_h = std::max(1.0f, y1);
        const auto vb = rw.props.find("viewbox");  // "w h" of the coordinate space of d (default: the curve's extent)
        if (vb != rw.props.end()) {
          float a = 0, b = 0;
          if (std::sscanf(vb->second.c_str(), "%fx%f", &a, &b) == 2 && a > 0 && b > 0) { slots_[i].vb_w = a; slots_[i].vb_h = b; }
        }
      }
    }
    if (!rw.show.empty()) {
      slots_[i].show_negate = rw.show[0] == '!';
      slots_[i].show = map_binding(slots_[i].show_negate ? rw.show.substr(1) : rw.show);
    }
  }
  hidden_.assign(layout_.widgets.size(), 0);
  active_ = hot_ = -1;
  extra_ = {};
}

bool SkinView::bold_font(const skin::Style& st) const {
  if (!skin_ || st.font.empty()) return false;
  const auto it = skin_->fonts.find(st.font);
  return it != skin_->fonts.end() && it->second.bold;
}

std::string SkinView::fit(const std::string& s, float size, int weight, float max_w) {
  if (s.empty() || max_w <= 0) return s;
  const float full = dl_.text_width(s, size, weight);
  if (full <= max_w) return s;
  std::vector<std::size_t> starts;  // byte offset of every code point
  for (std::size_t i = 0; i < s.size(); ++i)
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) starts.push_back(i);
  const float room = std::max(0.0f, max_w - size * 0.8f);
  std::size_t keep = static_cast<std::size_t>(static_cast<float>(starts.size()) * room / full);
  keep = std::min(keep, starts.size());
  for (int attempt = 0; attempt < 4; ++attempt) {
    const std::string cand = s.substr(0, keep < starts.size() ? starts[keep] : s.size()) + "\xE2\x80\xA6";
    if (keep == 0 || dl_.text_width(cand, size, weight) <= max_w) return keep == 0 ? std::string("\xE2\x80\xA6") : cand;
    --keep;
  }
  return s.substr(0, starts[keep]) + "\xE2\x80\xA6";
}

void SkinView::draw_label(const skin::Rect& r, const std::string& s, const skin::Style& st, gfx::Align align, bool vcenter) {
  if (s.empty() || r.w < 2) return;
  const int weight = bold_font(st) ? 1 : 0;
  const std::string t = fit(s, st.font_size, weight, r.w);
  const float th = dl_.text_height(t, st.font_size, weight);
  const float y = vcenter ? r.y + (r.h - th) / 2 : r.y;
  const float x = align == gfx::Align::Left ? r.x : align == gfx::Align::Center ? r.x + r.w / 2 : r.right();
  dl_.text(x, y, t, st.font_size, to_gfx(st.fg, st.opacity), align, r.w, weight);
}

std::string SkinView::text_of(const skin::ResolvedWidget& w, const Target& t, SkinHost& host, bool on) {
  std::string spec = w.text;
  if (on) {
    const auto it = w.props.find("text_on");
    if (it != w.props.end()) spec = it->second;
  }
  if (!spec.empty()) {
    i18n::Args args;
    const auto a = w.props.find("args");
    if (a != w.props.end()) args = skin::parse_text_args(a->second);
    double v = 0;
    if (t && host.read_number(t, v)) {
      args.emplace_back("value", i18n::Value(v));
      args.emplace_back("count", i18n::Value(v));
    }
    return skin::resolve_text(*skin_, catalog_, spec, args);
  }
  if (t) {
    std::string s;
    if (host.read_text(t, s)) return s;
    double v = 0;
    if (host.read_number(t, v)) return number_text(v, w.format);
  }
  return {};
}

// ---- picking and input -------------------------------------------------------------------------------
skin::Rect SkinView::hit_rect(const skin::ResolvedWidget& w) const {
  skin::Rect r = w.rect;
  if (touch_ && (w.kind == skin::Kind::Button || w.kind == skin::Kind::Knob || w.kind == skin::Kind::Fader)) {
    const float min = 44;
    if (r.w < min) { r.x -= (min - r.w) / 2; r.w = min; }
    if (r.h < min) { r.y -= (min - r.h) / 2; r.h = min; }
  }
  return r;
}

// Is (x, y) on the widget? Honours the widget's rotation (about its centre) and, for `hit=alpha`, the sprite's own alpha
// (a round button drawn as an image is only hit where the image is visible).
bool SkinView::widget_hit(const skin::ResolvedWidget& w, const skin::Rect& r, float x, float y, bool force_alpha) const {
  if (w.rotation != 0) {
    const float cx = r.x + r.w / 2, cy = r.y + r.h / 2, a = -w.rotation * kPi / 180.0f;
    const float dx = x - cx, dy = y - cy;
    x = cx + dx * std::cos(a) - dy * std::sin(a);
    y = cy + dx * std::sin(a) + dy * std::cos(a);
  }
  if (!r.contains(x, y)) return false;
  const auto hit = w.props.find("hit");
  if (!force_alpha && (hit == w.props.end() || hit->second != "alpha")) return true;
  if (!textures_ || !skin_) return true;
  const std::string& sprite = w.style[0].sprite;
  const std::size_t colon = sprite.find(':');
  if (colon == std::string::npos) return true;
  const auto tex = textures_->map.find(sprite.substr(0, colon));
  const skin::Atlas* atlas = skin_->find_atlas(sprite.substr(0, colon));
  if (tex == textures_->map.end() || !atlas) return true;
  for (const skin::Region& g : atlas->regions) {
    if (g.name != sprite.substr(colon + 1)) continue;
    const float u = (g.src.x + (x - r.x) / std::max(1.0f, r.w) * g.src.w) / static_cast<float>(tex->second.w);
    const float v = (g.src.y + (y - r.y) / std::max(1.0f, r.h) * g.src.h) / static_cast<float>(tex->second.h);
    int thr = 16;
    const auto t = w.props.find("hit_threshold");
    if (t != w.props.end()) thr = std::clamp(std::atoi(t->second.c_str()), 1, 255);
    return dl_.image_alpha(tex->second.id, u, v) >= thr;
  }
  return true;
}

int SkinView::pick(float x, float y) const {
  const auto editable = [](const skin::ResolvedWidget& w) {
    if (w.kind != skin::Kind::Label) return false;
    const auto it = w.props.find("editable");
    return it != w.props.end() && it->second == "true";
  };
  for (int pass = 0; pass < (touch_ ? 2 : 1); ++pass) {
    for (int i = static_cast<int>(layout_.widgets.size()) - 1; i >= 0; --i) {
      const skin::ResolvedWidget& w = layout_.widgets[static_cast<std::size_t>(i)];
      if (i >= static_cast<int>(hidden_.size()) || hidden_[static_cast<std::size_t>(i)] || !(w.interactive || editable(w))) continue;
      if (widget_hit(w, pass == 0 ? w.rect : hit_rect(w), x, y)) return i;
    }
  }
  return -1;
}

const Target* SkinView::target_at(float x, float y) const {
  const int i = pick(x, y);
  return i >= 0 && static_cast<std::size_t>(i) < slots_.size() ? &slots_[static_cast<std::size_t>(i)].target : nullptr;
}

bool SkinView::pointer_over_interactive(float x, float y) const { return pick(x, y) >= 0; }

bool SkinView::painted_at(float x, float y) const {
  for (int i = static_cast<int>(layout_.widgets.size()) - 1; i >= 0; --i) {
    const skin::ResolvedWidget& w = layout_.widgets[static_cast<std::size_t>(i)];
    if (i >= static_cast<int>(hidden_.size()) || hidden_[static_cast<std::size_t>(i)] || !w.drawable) continue;
    const skin::Style& st = w.style[0];
    if (!st.sprite.empty()) {
      if (widget_hit(w, w.rect, x, y, true)) return true;
    } else if ((st.bg & 0xFF) > 8 && st.opacity > 0.03f && w.rect.contains(x, y)) {
      return true;
    }
  }
  return false;
}

bool SkinView::find_rect(const std::string& id, skin::Rect& out) const {
  for (const skin::ResolvedWidget& w : layout_.widgets)
    if (w.id == id) {
      out = w.rect;
      return true;
    }
  return false;
}

double SkinView::path_value(const Slot& slot, const skin::Rect& r, float x, float y) const {
  if (slot.vb_w <= 0 || slot.vb_h <= 0 || r.w <= 0 || r.h <= 0) return 0;
  return slot.curve.project((x - r.x) * slot.vb_w / r.w, (y - r.y) * slot.vb_h / r.h);
}

double SkinView::rest_of(const Target& t) {
  const double n = std::clamp((t.def - t.lo) / std::max(1e-9, t.hi - t.lo), 0.0, 1.0);
  return t.invert ? 1.0 - n : n;
}

void SkinView::handle_drag(SkinHost& host, const Input& in) {
  if (active_ < 0) return;
  const skin::ResolvedWidget& w = layout_.widgets[static_cast<std::size_t>(active_)];
  const Target& t = slots_[static_cast<std::size_t>(active_)].target;
  if (!t || t.type != Target::Type::Control) return;
  const double span = t.hi - t.lo;
  const auto go = [&](double by) {  // on glass the control sticks at its resting point
    drag_start_ = touch_ ? stick_.move(drag_start_, by, rest_of(t)) : std::clamp(drag_start_ + by, 0.0, 1.0);
  };
  if (w.kind == skin::Kind::PathFader) {
    drag_start_ = path_value(slots_[static_cast<std::size_t>(active_)], w.rect, in.x, in.y);
    if (touch_) drag_start_ = StickySlide::snap(drag_start_, rest_of(t));
    host.set_number(t, t.lo + (t.invert ? 1.0 - drag_start_ : drag_start_) * span);
  } else if (w.kind == skin::Kind::Knob) {
    const float dy = in.y - drag_y_;
    drag_y_ = in.y;
    go(-dy / (in.shift ? 1600.0f : 160.0f));
    host.set_number(t, t.lo + (t.invert ? 1.0 - drag_start_ : drag_start_) * span);
  } else if (w.kind == skin::Kind::Fader) {
    const bool vertical = !(w.props.count("orientation") && w.props.at("orientation") == "horizontal");
    const float len = std::max(8.0f, (vertical ? w.rect.h : w.rect.w) - 12);
    const float d = vertical ? -(in.y - drag_y_) : (in.x - drag_x_);
    drag_y_ = in.y;
    drag_x_ = in.x;
    go(d / len * (in.shift ? 0.1f : 1.0f));
    host.set_number(t, t.lo + (t.invert ? 1.0 - drag_start_ : drag_start_) * span);
  }
  if (const Haptic h = slide_.move(drag_start_, rest_of(t)); h != Haptic::None) host.felt(h);
}

// ---- drawing ---------------------------------------------------------------------------------------
namespace {
bool hardware(const skin::ResolvedWidget& w) {  // mode=hardware: drawn like the control on a real mixer
  const auto m = w.props.find("mode");
  return m != w.props.end() && m->second == "hardware";
}
}  // namespace

void SkinView::draw_meter(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double level) {
  dl_.rect(r.x, r.y, r.w, r.h, gfx_rgba(10, 11, 14, static_cast<int>(200 * st.opacity)));
  const float db = 20.0f * std::log10(std::max(static_cast<float>(level), 1e-5f));
  const float n = std::clamp((db + 48.0f) / 48.0f, 0.0f, 1.0f);
  const bool vertical = !(w.props.count("orientation") && w.props.at("orientation") == "horizontal");
  if (hardware(w) && vertical) {  // ten lamps, the top two red, dark ones visible
    const float sh = r.h / 10;
    for (int i = 0; i < 10; ++i) {
      const gfx::Color on = i >= 8 ? gfx_rgba(255, 75, 58) : to_gfx(st.fg, st.opacity);
      dl_.rrect(r.x, r.bottom() - sh * static_cast<float>(i + 1) + 1.5f, r.w, std::max(1.0f, sh - 3), 1, static_cast<float>(i) / 10 < n ? on : lerp_color(on, gfx_rgba(24, 24, 26), 0.8f));
    }
    return;
  }
  // Segmented bar: the colour follows the level, like a hardware LED ladder.
  const int segs = std::max(6, static_cast<int>((vertical ? r.h : r.w) / 4));
  for (int i = 0; i < segs; ++i) {
    const float lo = static_cast<float>(i) / static_cast<float>(segs);
    if (lo >= n) break;
    const gfx::Color c = lo > 0.9f ? theme_.warn : (lo > 0.75f ? gfx_rgba(250, 210, 70) : theme_.good);
    if (vertical) {
      const float sh = r.h / static_cast<float>(segs);
      dl_.rect(r.x, r.bottom() - sh * static_cast<float>(i + 1) + 0.5f, r.w, std::max(1.0f, sh - 1.0f), c);
    } else {
      const float sw = r.w / static_cast<float>(segs);
      dl_.rect(r.x + sw * static_cast<float>(i), r.y, std::max(1.0f, sw - 1.0f), r.h, c);
    }
  }
}

// A slot with a scale beside it and a ridged cap with a white line.
void SkinView::draw_hardware_fader(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n) {
  const bool vertical = !(w.props.count("orientation") && w.props.at("orientation") == "horizontal");
  const float along = vertical ? r.h : r.w, across = vertical ? r.w : r.h;
  const float cap = std::clamp(along * 0.15f, 12.0f, 26.0f), wide = std::min(across - 2, cap * 1.9f);
  const float len = std::max(1.0f, along - cap), mid = vertical ? r.x + r.w / 2 : r.y + r.h / 2;
  const float from = (vertical ? r.y : r.x) + cap / 2;
  const gfx::Color mark = to_gfx(st.fg, st.opacity * 0.75f), black = gfx_rgba(6, 6, 7, 255);
  const auto bar = [&](float a, float c, float la, float lc, float round, gfx::Color col) {  // centred; a along, c across
    if (vertical) dl_.rrect(c - lc / 2, a - la / 2, lc, la, round, col);
    else dl_.rrect(a - la / 2, c - lc / 2, la, lc, round, col);
  };
  if (!(w.props.count("ticks") && w.props.at("ticks") == "0"))
    for (int i = 0; i <= 10; ++i) {
      const float a = from + len * static_cast<float>(i) / 10.0f, l = i % 5 == 0 ? wide * 0.9f : wide * 0.62f;
      bar(a, mid, i % 5 == 0 ? 1.6f : 1.0f, l, 0, mark);
    }
  bar(from + len / 2, mid, len + 6, 7, 3, to_gfx(st.bg & 0xFF ? st.bg : 0x3A3B3DFFu, 1));
  bar(from + len / 2, mid, len + 4, 4, 2, black);
  const float at = from + len * static_cast<float>(vertical ? 1.0 - n : n);
  bar(at + 2, mid + 1, cap + 1, wide + 2, 3, gfx_rgba(0, 0, 0, 110));  // shadow
  bar(at, mid, cap, wide, 2.5f, gfx_rgba(20, 20, 22, 255));
  bar(at - cap * 0.36f, mid, cap * 0.16f, wide - 2, 1, gfx_rgba(88, 89, 92, 255));
  bar(at + cap * 0.30f, mid, cap * 0.28f, wide - 2, 1, gfx_rgba(44, 45, 48, 255));
  bar(at, mid, std::max(1.6f, cap * 0.12f), wide - 1, 0, gfx_rgba(245, 245, 245, 255));
}

// A black knob with a white pointer inside a printed scale.
void SkinView::draw_hardware_knob(const skin::Style& st, float cx, float cy, float rad, double n) {
  const float a0 = 0.75f * kPi, a1 = 2.25f * kPi, ang = a0 + (a1 - a0) * static_cast<float>(std::clamp(n, 0.0, 1.0));
  dl_.arc(cx, cy, rad - 1, a0, a1, 1.6f, to_gfx(st.fg, st.opacity * 0.85f));
  for (const float a : {a0, 1.5f * kPi, a1})
    dl_.line(cx + std::cos(a) * (rad - 4), cy + std::sin(a) * (rad - 4), cx + std::cos(a) * rad, cy + std::sin(a) * rad, 1.6f, to_gfx(st.fg, st.opacity));
  const float body = rad * 0.80f;
  dl_.circle(cx + 1, cy + 2, body + 1, gfx_rgba(0, 0, 0, 110));
  dl_.circle(cx, cy, body, gfx_rgba(14, 14, 15, 255));
  dl_.arc(cx, cy, body - 1, kPi, 1.6f * kPi, 1.2f, gfx_rgba(255, 255, 255, 60));
  dl_.circle(cx, cy, body * 0.72f, gfx_rgba(34, 35, 37, 255));
  dl_.circle(cx, cy, body * 0.64f, gfx_rgba(24, 24, 26, 255));
  dl_.line(cx + std::cos(ang) * body * 0.30f, cy + std::sin(ang) * body * 0.30f, cx + std::cos(ang) * body * 0.98f, cy + std::sin(ang) * body * 0.98f,
           std::max(2.0f, rad * 0.14f), gfx_rgba(250, 250, 250, 255));
}

void SkinView::draw_fader(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n, bool bipolar) {
  if (hardware(w)) {
    draw_hardware_fader(w, st, r, n);
    return;
  }
  const bool vertical = !(w.props.count("orientation") && w.props.at("orientation") == "horizontal");
  const gfx::Color fg = to_gfx(st.fg, st.opacity);
  const gfx::Color groove = gfx_rgba(10, 11, 14, 230);
  const float cap = 10;  // thumb thickness along the travel axis
  if (vertical) {
    const float cx = r.x + r.w / 2, top = r.y + cap / 2, len = std::max(1.0f, r.h - cap);
    dl_.rrect(cx - 2, r.y + 2, 4, r.h - 4, 2, groove);
    const float ty = top + len * static_cast<float>(1.0 - n);
    const float from = bipolar ? top + len * 0.5f : r.bottom() - 3;
    dl_.rect(cx - 1, std::min(from, ty), 2, std::fabs(from - ty), lerp_color(fg, groove, 0.35f));
    if (bipolar) dl_.rect(cx - 6, top + len * 0.5f - 0.5f, 12, 1, theme_.dim);
    const float tw = std::min(r.w - 2, 26.0f);
    dl_.rrect(cx - tw / 2, ty - cap / 2, tw, cap, 2, fg);
    dl_.rect(cx - tw / 2 + 3, ty - 0.5f, tw - 6, 1, groove);
  } else {
    const float cy = r.y + r.h / 2, left = r.x + cap / 2, len = std::max(1.0f, r.w - cap);
    dl_.rrect(r.x + 2, cy - 2, r.w - 4, 4, 2, groove);
    const float tx = left + len * static_cast<float>(n);
    const float from = bipolar ? left + len * 0.5f : r.x + 3;
    dl_.rect(std::min(from, tx), cy - 1, std::fabs(from - tx), 2, lerp_color(fg, groove, 0.35f));
    if (bipolar) dl_.rect(left + len * 0.5f - 0.5f, cy - 6, 1, 12, theme_.dim);
    const float th = std::min(r.h - 2, 22.0f);
    dl_.rrect(tx - cap / 2, cy - th / 2, cap, th, 2, fg);
    dl_.rect(tx - 0.5f, cy - th / 2 + 3, 1, th - 6, groove);
  }
}

void SkinView::draw_path_fader(const skin::ResolvedWidget& w, const Slot& slot, const skin::Style& st, const skin::Rect& r, double n) {
  if (slot.curve.pts.size() < 2 || slot.vb_w <= 0 || slot.vb_h <= 0) return;
  const float sx = r.w / slot.vb_w, sy = r.h / slot.vb_h;
  const auto map = [&](skin::Point p) { return skin::Point{r.x + p.x * sx, r.y + p.y * sy}; };
  float thick = 4, handle = 8;
  if (const auto it = w.props.find("thickness"); it != w.props.end()) thick = std::clamp(static_cast<float>(std::atof(it->second.c_str())), 1.0f, 64.0f);
  if (const auto it = w.props.find("handle"); it != w.props.end()) handle = std::clamp(static_cast<float>(std::atof(it->second.c_str())), 2.0f, 64.0f);
  const gfx::Color fg = to_gfx(st.fg, st.opacity), groove = gfx_rgba(10, 11, 14, static_cast<int>(200 * st.opacity));
  const bool show_track = !(w.props.count("track") && w.props.at("track") == "false");
  const skin::Point h = map(slot.curve.at(static_cast<float>(n)));
  if (show_track) {
    for (std::size_t k = 1; k < slot.curve.pts.size(); ++k) {
      const skin::Point a = map(slot.curve.pts[k - 1]), b = map(slot.curve.pts[k]);
      dl_.line(a.x, a.y, b.x, b.y, thick, groove);
      if (slot.curve.cum[k] <= static_cast<float>(n) * slot.curve.length()) dl_.line(a.x, a.y, b.x, b.y, std::max(1.0f, thick - 2), lerp_color(fg, groove, 0.4f));
    }
  }
  dl_.circle(h.x, h.y, handle, fg);
  dl_.circle(h.x, h.y, handle * 0.45f, groove);
}

void SkinView::draw_arc(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n) {
  float a0 = 135, a1 = 405, thick = 6;
  if (const auto it = w.props.find("start"); it != w.props.end()) a0 = static_cast<float>(std::atof(it->second.c_str()));
  if (const auto it = w.props.find("end"); it != w.props.end()) a1 = static_cast<float>(std::atof(it->second.c_str()));
  if (const auto it = w.props.find("thickness"); it != w.props.end()) thick = std::clamp(static_cast<float>(std::atof(it->second.c_str())), 1.0f, 128.0f);
  if (a1 < a0) std::swap(a0, a1);
  a1 = std::min(a1, a0 + 360.0f);
  const float cx = r.x + r.w / 2, cy = r.y + r.h / 2, rad = std::max(2.0f, std::min(r.w, r.h) / 2 - thick / 2);
  const float r0 = a0 * kPi / 180.0f, r1 = a1 * kPi / 180.0f, rv = r0 + (r1 - r0) * static_cast<float>(n);
  const gfx::Color fg = to_gfx(st.fg, st.opacity);
  dl_.arc(cx, cy, rad, r0, r1, thick, gfx_rgba(10, 11, 14, static_cast<int>(200 * st.opacity)));
  if (n > 0.001) dl_.arc(cx, cy, rad, r0, rv, thick, n > 0.9 ? lerp_color(fg, theme_.warn, 0.7f) : fg);
}

void SkinView::draw_knob(const skin::ResolvedWidget& w, const Target&, const skin::Style& st, const skin::Rect& r, double n, bool bipolar,
                         const std::string& label) {
  // Wide, short cells put the label beside the dial; otherwise it goes underneath.
  const bool beside = !label.empty() && r.w >= r.h * 2.2f;
  const float label_h = label.empty() || beside ? 0 : st.font_size * 1.25f + 1;
  const float d = std::max(8.0f, std::min(beside ? r.h : r.w, r.h - label_h) - 2);
  const float cx = beside ? r.x + d / 2 + 2 : r.x + r.w / 2, cy = r.y + (r.h - label_h) / 2, rad = d / 2;
  const gfx::Color fg = to_gfx(st.fg, st.opacity);
  if (hardware(w)) {
    draw_hardware_knob(st, cx, cy, rad, n);
  } else {
    const float a0 = 0.75f * kPi, a1 = 2.25f * kPi, thick = std::clamp(d / 9.0f, 2.0f, 5.0f);
    dl_.circle(cx, cy, rad - thick, gfx_rgba(10, 11, 14, 150));
    dl_.arc(cx, cy, rad - thick / 2, a0, a1, thick, gfx_rgba(10, 11, 14, 230));
    const float ang = a0 + (a1 - a0) * static_cast<float>(std::clamp(n, 0.0, 1.0));
    if (bipolar) dl_.arc(cx, cy, rad - thick / 2, std::min(ang, 1.5f * kPi), std::max(ang, 1.5f * kPi), thick, fg);
    else dl_.arc(cx, cy, rad - thick / 2, a0, ang, thick, fg);
    const float ir = rad - thick - 1;
    dl_.line(cx + std::cos(ang) * ir * 0.35f, cy + std::sin(ang) * ir * 0.35f, cx + std::cos(ang) * ir, cy + std::sin(ang) * ir, 2, theme_.text);
  }
  if (label.empty()) return;
  const int weight = bold_font(st) ? 1 : 0;
  const gfx::Color lc = lerp_color(theme_.dim, fg, 0.25f);
  if (beside) {
    const float lx = cx + rad + 6, room = r.right() - lx;
    const std::string t = fit(label, st.font_size, weight, room);
    dl_.text(lx, r.y + (r.h - dl_.text_height(t, st.font_size, weight)) / 2, t, st.font_size, lc, gfx::Align::Left, room, weight);
  } else {
    const std::string t = fit(label, st.font_size, weight, r.w);
    dl_.text(cx, r.bottom() - label_h, t, st.font_size, lc, gfx::Align::Center, r.w, weight);
  }
}

void SkinView::draw_widget(int i, SkinHost& host, const Input& in, double now_s, double dt_ms, bool hidden) {
  const skin::ResolvedWidget& w = layout_.widgets[static_cast<std::size_t>(i)];
  Slot& slot = slots_[static_cast<std::size_t>(i)];
  const Target& t = slot.target;
  if (hidden) return;

  // ---- state and style
  bool pressed = active_ == i && in.down;
  for (const Grab& g : extra_) pressed = pressed || (g.down && g.active == i);
  const bool hover = !pressed && (active_ < 0 ? hot_ == i : active_ == i);
  bool on = false;
  if ((w.kind == skin::Kind::Button || w.kind == skin::Kind::Image) && t) on = host.read_flag(t);  // an image can follow a toggle
  skin::State state = skin::State::Normal;
  if (pressed) state = skin::State::Pressed;
  else if (on) state = skin::State::On;
  else if (hover) state = skin::State::Hover;
  skin::Style st = w.style[static_cast<int>(state)];
  if (w.transition_ms > 0 && slot.shown_valid) {
    const float k = std::min(1.0f, static_cast<float>(dt_ms) / w.transition_ms);
    const auto mixc = [&](skin::Color a, skin::Color b) {  // 0xRRGGBBAA, per channel
      skin::Color out = 0;
      for (int sh = 0; sh < 32; sh += 8) {
        const float x = static_cast<float>((a >> sh) & 0xFF), y = static_cast<float>((b >> sh) & 0xFF);
        out |= static_cast<skin::Color>(std::lround(x + (y - x) * k)) << sh;
      }
      return out;
    };
    skin::Style cur = slot.shown;
    cur.fg = mixc(cur.fg, st.fg);
    cur.bg = mixc(cur.bg, st.bg);
    cur.border = mixc(cur.border, st.border);
    cur.glow = mixc(cur.glow, st.glow);
    cur.border_w += (st.border_w - cur.border_w) * k;
    cur.radius = st.radius;
    cur.opacity += (st.opacity - cur.opacity) * k;
    cur.glow_r += (st.glow_r - cur.glow_r) * k;
    cur.font = st.font;
    cur.font_size = st.font_size;
    cur.align = st.align;
    st = cur;
  }
  slot.shown = st;
  slot.shown_valid = true;

  // ---- animations
  skin::Rect r = w.rect;
  float alpha = 1, off_x = 0, off_y = 0, scale = st.scale, rotate = w.rotation, glow = 1;
  bool glow_anim = false;
  for (std::size_t k = 0; k < w.animations.size() && k < 8; ++k) {
    const skin::Animation& a = skin_->animations[static_cast<std::size_t>(w.animations[k])];
    float t_ms = 0;
    if (a.trigger == "always") {
      t_ms = static_cast<float>(now_s * 1000.0);
    } else if (a.trigger == "beat") {
      const double age = host.beat_age_ms(t);
      t_ms = age >= 0 ? static_cast<float>(age) : 1e9f;
    } else {
      const bool active = (a.trigger == "hover" && (hover || pressed)) || (a.trigger == "pressed" && pressed) || (a.trigger == "on" && on);
      if (active && slot.started[k] < 0) slot.started[k] = now_s;
      if (!active) slot.started[k] = -1;
      t_ms = slot.started[k] < 0 ? 0 : static_cast<float>((now_s - slot.started[k]) * 1000.0);
    }
    const float v = skin::animation_value(a, t_ms);
    if (a.property == "opacity") alpha *= v;
    else if (a.property == "scale") scale *= v;
    else if (a.property == "offset_x") off_x += v * 1.0f;
    else if (a.property == "offset_y") off_y += v * 1.0f;
    else if (a.property == "rotate") rotate += v;
    else if (a.property == "glow") { glow = v; glow_anim = true; }
  }
  (void)glow_anim;
  if (scale != 1) {
    const float nw = r.w * scale, nh = r.h * scale;
    r.x -= (nw - r.w) / 2;
    r.y -= (nh - r.h) / 2;
    r.w = nw;
    r.h = nh;
  }
  r.x += off_x;
  r.y += off_y;
  st.opacity *= alpha;

  // ---- background, border, glow
  const bool draws_box = w.drawable && w.kind != skin::Kind::Spacer;
  if (draws_box) {
    if ((st.glow & 0xFF) && st.glow_r > 0 && glow > 0.01f) {
      for (int k = 3; k >= 1; --k) {
        const float e = st.glow_r * static_cast<float>(k) / 3.0f;
        dl_.rrect(r.x - e, r.y - e, r.w + 2 * e, r.h + 2 * e, st.radius + e, to_gfx(st.glow, st.opacity * glow * 0.12f));
      }
    }
    if (st.bg & 0xFF) dl_.rrect(r.x, r.y, r.w, r.h, st.radius, to_gfx(st.bg, st.opacity));
    if (!st.sprite.empty()) draw_sprite(st.sprite, r, st.opacity, rotate * kPi / 180.0f);
    if ((st.border & 0xFF) && st.border_w > 0) dl_.rrect_outline(r.x, r.y, r.w, r.h, st.radius, to_gfx(st.border, st.opacity), st.border_w);
  }

  // ---- by kind
  switch (w.kind) {
    case skin::Kind::Label: {
      const auto ed = w.props.find("editable");
      if (ed != w.props.end() && ed->second == "true") {
        host.draw_custom(w, t, st, r);
      } else {
        const gfx::Align al = st.align == skin::TextAlign::Center ? gfx::Align::Center : st.align == skin::TextAlign::Right ? gfx::Align::Right : gfx::Align::Left;
        draw_label(r, text_of(w, t, host, false), st, al);
      }
      break;
    }
    case skin::Kind::Button: {
      skin::Rect tr = r;
      tr.x += 3;
      tr.w -= 6;
      const std::string text = text_of(w, t, host, on);
      if (hardware(w)) {  // small keys on a faceplate: rather smaller print than a word cut off
        const int weight = bold_font(st) ? 1 : 0;
        tr = skin::Rect{r.x + 1.5f, r.y, std::max(1.0f, r.w - 3), r.h};
        const float least = st.font_size * 0.6f;
        while (st.font_size > least && dl_.text_width(text, st.font_size, weight) > tr.w) st.font_size -= 0.25f;
      }
      draw_label(tr, text, st, gfx::Align::Center);
      break;
    }
    case skin::Kind::Knob:
    case skin::Kind::Fader: {
      double v = 0, n = 0;
      if (t && host.read_number(t, v)) n = std::clamp((v - t.lo) / std::max(1e-9, t.hi - t.lo), 0.0, 1.0);
      if (t.invert) n = 1.0 - n;
      const auto bp = w.props.find("bipolar");
      const bool bipolar = (bp != w.props.end() && bp->second == "true") || (t && t.lo < 0 && t.hi > 0);
      if (active_ == i && in.down) n = drag_start_;
      if (w.kind == skin::Kind::Knob) draw_knob(w, t, st, r, n, bipolar, text_of(w, Target{}, host, false));
      else draw_fader(w, st, r, n, bipolar);
      break;
    }
    case skin::Kind::Meter: {
      double v = 0;
      if (t) host.read_number(t, v);
      draw_meter(w, st, r, v);
      break;
    }
    case skin::Kind::PathFader: {
      double v = 0, n = 0;
      if (t && host.read_number(t, v)) n = std::clamp((v - t.lo) / std::max(1e-9, t.hi - t.lo), 0.0, 1.0);
      if (t.invert) n = 1.0 - n;
      if (active_ == i && in.down) n = drag_start_;
      draw_path_fader(w, slot, st, r, n);
      break;
    }
    case skin::Kind::Arc: {
      double v = 0, n = 0;
      if (t && host.read_number(t, v)) {
        const auto md = w.props.find("mode");
        const bool db = md != w.props.end() ? md->second == "db" : t.type == Target::Type::Info;
        n = db ? std::clamp((20.0 * std::log10(std::max(v, 1e-5)) + 48.0) / 48.0, 0.0, 1.0) : std::clamp((v - t.lo) / std::max(1e-9, t.hi - t.lo), 0.0, 1.0);
      }
      draw_arc(w, st, r, n);
      break;
    }
    case skin::Kind::Waveform:
    case skin::Kind::Jog:
    case skin::Kind::Pads:
    case skin::Kind::Browser:
    case skin::Kind::Tree: host.draw_custom(w, t, st, r); break;
    default: break;
  }

  // ---- "you just touched this": a ring round the control, on top so it shows on any skin
  if (t.type == Target::Type::Control && (w.kind == skin::Kind::Button || w.kind == skin::Kind::Knob ||
                                          w.kind == skin::Kind::Fader || w.kind == skin::Kind::PathFader)) {
    float lit = host.activity(t);
    if (active_ == i && in.down && w.kind != skin::Kind::Button) lit = 1.0f;  // a button already shows its pressed state
    if (lit > 0.01f) {
      const gfx::Color c = t.deck >= 0 && t.deck < 4 ? theme_.deck[t.deck] : theme_.accent;
      const auto with = [&](float a) { return (c & 0x00FFFFFFu) | (static_cast<gfx::Color>(std::lround(a * lit * 255.0f)) << 24); };
      const float rad = w.kind == skin::Kind::Knob ? std::min(r.w, r.h) / 2 : std::max(st.radius, 4.0f);
      dl_.rrect(r.x, r.y, r.w, r.h, rad, with(0.22f));
      dl_.rrect_outline(r.x - 1, r.y - 1, r.w + 2, r.h + 2, rad + 1, with(0.95f), 2.0f);
      lit_marks_.push_back({i, r, lit});
    }
  }
}

void SkinView::swap_grab(Grab& g) {
  std::swap(active_, g.active);
  std::swap(drag_y_, g.drag_y);
  std::swap(drag_x_, g.drag_x);
  std::swap(drag_start_, g.drag_start);
  std::swap(slide_, g.slide);
  std::swap(stick_, g.stick);
}

void SkinView::handle_pointer(SkinHost& host, const Input& in) {
  // Pointer: press picks the widget; a release ends the drag.
  if (active_ >= 0 && in.released) {
    const skin::ResolvedWidget& aw = layout_.widgets[static_cast<std::size_t>(active_)];
    if (aw.kind == skin::Kind::Button && slots_[static_cast<std::size_t>(active_)].target) {
      host.felt(Haptic::Tick);
      host.release(slots_[static_cast<std::size_t>(active_)].target);
    }
    active_ = -1;
  }
  if (in.pressed) {
    const int p = pick(in.x, in.y);
    if (p >= 0) {
      const skin::ResolvedWidget& pw = layout_.widgets[static_cast<std::size_t>(p)];
      const Target& pt = slots_[static_cast<std::size_t>(p)].target;
      if (pw.kind == skin::Kind::Button && pt) {
        active_ = p;
        press_rect_ = pw.rect;
        host.felt(Haptic::Tap);
        host.press(pt);
      } else if (pw.kind == skin::Kind::PathFader && pt.type == Target::Type::Control) {
        active_ = p;
        drag_start_ = path_value(slots_[static_cast<std::size_t>(p)], pw.rect, in.x, in.y);  // pressing anywhere on the track jumps there
        if (in.clicks >= 2) drag_start_ = std::clamp((pt.def - pt.lo) / std::max(1e-9, pt.hi - pt.lo), 0.0, 1.0);
        host.set_number(pt, pt.lo + (pt.invert ? 1.0 - drag_start_ : drag_start_) * (pt.hi - pt.lo));
      } else if ((pw.kind == skin::Kind::Knob || pw.kind == skin::Kind::Fader) && pt.type == Target::Type::Control) {
        active_ = p;
        double v = 0;
        host.read_number(pt, v);
        drag_start_ = std::clamp((v - pt.lo) / std::max(1e-9, pt.hi - pt.lo), 0.0, 1.0);
        if (pt.invert) drag_start_ = 1.0 - drag_start_;
        drag_y_ = in.y;
        drag_x_ = in.x;
        if (in.clicks >= 2) {
          host.set_number(pt, pt.def);  // double-click resets
          drag_start_ = std::clamp((pt.def - pt.lo) / std::max(1e-9, pt.hi - pt.lo), 0.0, 1.0);
          if (pt.invert) drag_start_ = 1.0 - drag_start_;
        } else if (pw.kind == skin::Kind::Fader) {
          // Pressing off the thumb jumps there, then the drag stays relative.
          const bool vertical = !(pw.props.count("orientation") && pw.props.at("orientation") == "horizontal");
          const float len = std::max(8.0f, (vertical ? pw.rect.h : pw.rect.w) - 12);
          const float pos = vertical ? 1.0f - (in.y - pw.rect.y - 6) / len : (in.x - pw.rect.x - 6) / len;
          if (std::fabs(pos - drag_start_) > 0.06) {
            drag_start_ = std::clamp(static_cast<double>(pos), 0.0, 1.0);
            host.set_number(pt, pt.lo + (pt.invert ? 1.0 - drag_start_ : drag_start_) * (pt.hi - pt.lo));
          }
        }
      }
      if (active_ == p && pw.kind != skin::Kind::Button) {  // took hold of a fader or knob; a double tap put it back to rest
        slide_.start(drag_start_);
        stick_.start(drag_start_, rest_of(pt));
        host.felt(in.clicks >= 2 ? Haptic::Detent : Haptic::Tick);
      }
    }
  }
  if (active_ >= 0 && in.down && !in.pressed) handle_drag(host, in);
}

void SkinView::extra_pointer(SkinHost& host, int slot, const Input& in) {
  if (!skin_ || layout_.widgets.empty() || slot < 0 || slot >= kExtraFingers) return;
  Grab& g = extra_[static_cast<std::size_t>(slot)];
  swap_grab(g);
  if (in.pressed) active_ = -1;
  handle_pointer(host, in);
  swap_grab(g);
  g.down = in.down;
}

int SkinView::surface_at(float x, float y, bool& wave) const {
  for (int i = static_cast<int>(layout_.widgets.size()) - 1; i >= 0; --i) {
    const skin::ResolvedWidget& w = layout_.widgets[static_cast<std::size_t>(i)];
    if (i >= static_cast<int>(hidden_.size()) || hidden_[static_cast<std::size_t>(i)] || !w.rect.contains(x, y)) continue;
    const bool list = w.kind == skin::Kind::Browser || w.kind == skin::Kind::Tree;
    const auto mode = w.props.find("mode");
    wave = w.kind == skin::Kind::Waveform && !(mode != w.props.end() && mode->second == "overview");
    if (list || wave) return i;
    if (w.interactive) return -1;  // a control on top of whatever is below
  }
  wave = false;
  return -1;
}

void SkinView::frame(SkinHost& host, const Input& in, double now_s) {
  if (!skin_ || layout_.widgets.empty()) return;
  const double dt_ms = last_now_ > 0 ? std::clamp((now_s - last_now_) * 1000.0, 0.0, 100.0) : 16.0;
  last_now_ = now_s;

  // Visibility first: a hidden container hides its children.
  for (std::size_t i = 0; i < layout_.widgets.size(); ++i) {
    const skin::ResolvedWidget& w = layout_.widgets[i];
    bool hide = w.parent >= 0 && hidden_[static_cast<std::size_t>(w.parent)];
    if (!hide && slots_[i].show) hide = host.read_flag(slots_[i].show) == slots_[i].show_negate;
    hidden_[i] = hide ? 1 : 0;
  }
  {  // a hidden widget gives its space back in rows, columns and grids: solve again when the set changed
    std::vector<char> mask(skin_->nodes.size(), 0);
    for (std::size_t i = 0; i < layout_.widgets.size(); ++i)
      if (hidden_[i]) mask[static_cast<std::size_t>(layout_.widgets[i].node)] = 1;
    if (mask != node_hidden_) {
      node_hidden_ = std::move(mask);
      relayout(false);
    }
  }

  handle_pointer(host, in);
  hot_ = in.down ? -1 : pick(in.x, in.y);

  lit_marks_.clear();
  for (std::size_t i = 0; i < layout_.widgets.size(); ++i) draw_widget(static_cast<int>(i), host, in, now_s, dt_ms, hidden_[i] != 0);
  for (const LitMark& m : lit_marks_) host.control_lit(slots_[static_cast<std::size_t>(m.widget)].target, m.rect, m.lit);
}

}  // namespace deckhand::ui
