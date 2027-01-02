// Performance pads on screen. Every deck's pads follow its pad mode (hot cue, pad FX, beat jump, sampler), the one the
// controller's mode buttons choose and the small mode button on the pads cycles. What the 16 pads of the first three
// modes do is the user's (PadConfig, kept in the setting "pads.config" and pushed to the controller hub, so the pads on
// the controller and on screen always do the same); the sampler pads play the 16 sampler slots. The pads panel sets all
// of it up: one row for every pad, and for the sampler what each slot holds, with load and clear.
#include <algorithm>
#include <cmath>
#include <filesystem>

#include "app_impl.hpp"
#include "hub_api.hpp"

namespace deckhand {

using namespace deckhand::detail;

namespace {
constexpr float kJumpSizes[] = {0.125f, 0.25f, 0.5f, 1, 2, 4, 8, 16, 32, 64, 128};
constexpr float kFxBeats[] = {0.125f, 0.25f, 0.5f, 0.75f, 1, 2, 4, 8, 16};
template <std::size_t N>
float step_in(const float (&list)[N], float value, int dir) {
  int at = 0;
  for (int i = 0; i < static_cast<int>(N); ++i)
    if (std::fabs(list[i] - value) < std::fabs(list[at] - value)) at = i;
  return list[std::clamp(at + dir, 0, static_cast<int>(N) - 1)];
}
}  // namespace

// "1/4", "1/2", "3/4", "4": a number of beats.
std::string App::beats_text(float beats) {
  const float b = std::fabs(beats);
  if (b >= 1 || b <= 0) return fmt("%g", b);
  if (std::fabs(b - 0.75f) < 0.01f) return "3/4";
  return "1/" + std::to_string(std::lround(1.0f / b));
}

void App::pads_load_config(Library& lib) {
  const std::string text = lib.setting("pads.config");
  pad_cfg_ = text.empty() ? PadConfig() : PadConfig::from_text(text);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pad_cfg_text_ = pad_cfg_.to_text();
  }
  pad_cfg_push_ = true;
}

// After a change in the panel: remembered, and the controller's pads follow at once.
void App::pads_store_config() {
  const std::string text = pad_cfg_.to_text();
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pad_cfg_text_ = text;
  }
  lib_->set_setting("pads.config", text);
  if (hub_) hub_->set_pad_config(pad_cfg_);
}

// Once a frame: the pad mode, SHIFT and beat jump page as the controller has them.
void App::pads_poll() {
  if (!hub_) return;
  const double now = now_seconds();
  if (now - pads_polled_ < 0.03) return;
  pads_polled_ = now;
  const unsigned state = hub_->pad_state();
  for (int d = 0; d < kMaxDecks; ++d) {
    if (now - pad_mode_local_[d] > 0.5) pad_mode_[d] = pad_state_mode(state, d);  // a mode just set on screen wins for a moment
    pad_shift_[d] = pad_state_shift(state, d);
  }
  pad_jump_page_ = pad_state_jump_page(state);
}

void App::set_pad_mode(int di, int mode) {
  if (di < 0 || di >= kMaxDecks) return;
  pad_mode_[di] = mode;
  pad_mode_local_[di] = now_seconds();
  if (hub_) hub_->set_pad_mode(di, mode);
}

// A pad FX pad went down or up: the deck's first effect unit plays the pad's effect while it is held.
void App::pad_fx(int di, int pad, bool on) {
  if (di < 0 || di >= kMaxDecks || pad < 0 || pad >= kUserPads) return;
  Command c;
  c.deck = static_cast<std::uint8_t>(di);
  c.i = 0;
  if (on) {
    const EffectKind kind = static_cast<EffectKind>(pad_cfg_.fx[pad]);
    if (views_[di].fx[0].kind != kind) {
      c.op = Op::FxSelect;
      c.d = static_cast<double>(kind);
      engine_->send(c);
    }
    c.op = Op::FxTime;
    c.f = pad_cfg_.fx_beats[pad];
    engine_->send(c);
  }
  c.op = Op::FxEnable;
  c.f = on ? 1.0f : 0.0f;
  engine_->send(c);
}

// The track selected in the browser goes into a sampler slot (SHIFT + an empty sampler pad, "Load" in the pads panel).
void App::load_sample_from_selection(int slot) {
  const std::int64_t id = selected_track_id();
  if (slot < 0 || slot >= kSamplerSlots) return;
  if (id <= 0) {
    set_status(T("pads.no_selection"));
    return;
  }
  Job j;
  j.kind = Job::LoadSample;
  j.slot = slot;
  j.track_id = id;
  post(j);
}

void App::clear_sample(int slot) {
  if (slot < 0 || slot >= kSamplerSlots) return;
  Job j;
  j.kind = Job::LoadSample;  // no path and no track: the slot is emptied
  j.slot = slot;
  post(j);
}

void App::draw_pads_panel(const Rect& m) {
  const ui::Theme& th = theme_;
  pads_poll();
  static const char* const kTabs[] = {"pads.mode.hotcue", "pads.mode.fx", "pads.mode.jump", "pads.mode.sampler"};
  pads_tab_ = std::clamp(pads_tab_, 0, 3);
  {  // the modes sit in the panel's top bar, between the title and the close button
    const float left = m.x + 24 + dl_.text_width(T("pads.title"), 14, 1), right = m.right() - 42;
    const float tw = std::min(120.0f, (right - left - 3 * 6) / 4);
    float x = right - 4 * tw - 3 * 6;
    for (int i = 0; i < 4; ++i) {
      if (ui_button({x, m.y + 8, tw, 24}, T(kTabs[i]), pads_tab_ == i)) pads_tab_ = i;
      x += tw + 6;
    }
  }
  static const char* const kHints[] = {"pads.hint.hotcue", "pads.hint.fx", "pads.hint.jump", "pads.hint.sampler"};
  dl_.text(m.x + 16, m.bottom() - 32, skin_->fit(T(kHints[pads_tab_]), 11, 0, m.w - 32 - 160), 11, th.dim, Align::Left, m.w - 32 - 160);

  const float top = m.y + 42, bottom = m.bottom() - 46;
  const float row_h = std::clamp((bottom - top) / 16.0f, 18.0f, 30.0f), bh = row_h - 4;
  const float fs = row_h >= 22 ? 12.0f : 11.0f;
  std::string names[kSamplerSlots];
  if (pads_tab_ == 3) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (int i = 0; i < kSamplerSlots; ++i) names[i] = sampler_names_[i];
  }
  bool changed = false;
  const bool narrow = m.w < 560;  // a phone: the pad's number only, and tighter columns
  const auto small = [&](float bx, float by, float bw, const std::string& label, bool lit = false) { return ui_button({bx, by, bw, bh}, label, lit); };
  for (int k = 0; k < kUserPads; ++k) {
    const float y = top + static_cast<float>(k) * row_h;
    const Rect row{m.x + 12, y, m.w - 24, row_h - 2};
    pads_row_rect_[k] = pads_tab_ == 3 ? row : Rect{};
    if (k % 2 == 1) dl_.rrect(row.x, row.y, row.w, row.h, 3, mix(th.panel, th.panel2, 0.5f));
    if (k == 8) dl_.rect(row.x, y - 2, row.w, 1, th.line);  // 9-16: the same pads with SHIFT
    const float ty = y + (row_h - 2 - fs * 1.25f) / 2;
    dl_.text(m.x + 20, ty, narrow ? std::to_string(k + 1) : T(k < 8 ? "pads.pad" : "pads.pad_shift", {{"n", k + 1}, {"pad", k - 7}}), fs, th.dim);
    const float cx = m.x + (narrow ? 48.0f : 150.0f), by = y + 1;
    if (pads_tab_ == 0) {  // which hot cue
      int& slot = pad_cfg_.hotcue[k];
      if (small(cx, by, 26, "-") && slot > 0) --slot, changed = true;
      dl_.text(cx + 85, ty, T("pads.hotcue_n", {{"n", slot + 1}}), fs, th.text, Align::Center, 110);
      if (small(cx + 144, by, 26, "+") && slot < kHotCues - 1) ++slot, changed = true;
      dl_.rrect(cx + 184, by + 3, bh - 6, bh - 6, 3, kHot[slot]);
    } else if (pads_tab_ == 1) {  // effect and its time
      int at = 0;
      for (int i = 0; i < pad_effect_count(); ++i)
        if (pad_effect_at(i) == pad_cfg_.fx[k]) at = i;
      const int n = pad_effect_count();
      if (small(cx, by, 26, "<")) pad_cfg_.fx[k] = pad_effect_at((at + n - 1) % n), changed = true;
      const EffectInfo* info = effect_info(static_cast<EffectKind>(pad_cfg_.fx[k]));
      const float name_w = narrow ? 96.0f : 150.0f, next = 34 + name_w;
      dl_.text(cx + 30 + name_w / 2, ty, skin_->fit(info ? fx_name(*info) : std::string("-"), fs, 0, name_w), fs, th.text, Align::Center, name_w);
      if (small(cx + next, by, 26, ">")) pad_cfg_.fx[k] = pad_effect_at((at + 1) % n), changed = true;
      const float tx = cx + next + (narrow ? 34.0f : 52.0f), beats_w = narrow ? 56.0f : 90.0f;
      if (small(tx, by, 26, "-")) pad_cfg_.fx_beats[k] = step_in(kFxBeats, pad_cfg_.fx_beats[k], -1), changed = true;
      dl_.text(tx + 30 + beats_w / 2, ty, narrow ? beats_text(pad_cfg_.fx_beats[k]) : T("pads.beats", {{"beats", beats_text(pad_cfg_.fx_beats[k])}}), fs, th.text,
               Align::Center, beats_w);
      if (small(tx + 34 + beats_w, by, 26, "+")) pad_cfg_.fx_beats[k] = step_in(kFxBeats, pad_cfg_.fx_beats[k], 1), changed = true;
    } else if (pads_tab_ == 2) {  // jump size and direction
      float& j = pad_cfg_.jump[k];
      const float sign = j < 0 ? -1.0f : 1.0f;
      if (small(cx, by, 26, "-")) j = sign * step_in(kJumpSizes, std::fabs(j), -1), changed = true;
      dl_.text(cx + 85, ty, T("pads.beats", {{"beats", beats_text(j)}}), fs, th.text, Align::Center, 110);
      if (small(cx + 144, by, 26, "+")) j = sign * step_in(kJumpSizes, std::fabs(j), 1), changed = true;
      if (small(cx + (narrow ? 178.0f : 196.0f), by, narrow ? 84.0f : 110.0f, T(j < 0 ? "pads.back" : "pads.forward"), j >= 0)) j = -j, changed = true;
    } else {  // the sampler slot behind the pad
      const SamplerView& sv = samplers_[k];
      const std::string base = "sampler." + std::to_string(k + 1) + ".";
      const float bw = narrow ? 58.0f : 80.0f, step = bw + (narrow ? 4.0f : 6.0f);
      const float right = m.right() - 16, name_w = right - cx - 3 * step - 12;
      const std::string label = sv.loaded ? (names[k].empty() ? T("sampler.loaded") : names[k]) : T("pads.empty");
      if (sv.playing) dl_.circle(cx - 8, y + (row_h - 2) / 2, 3, th.accent);
      dl_.text(cx, ty, skin_->fit(label, fs, 0, name_w), fs, sv.loaded ? th.text : th.dim, Align::Left, name_w);
      if (sv.loaded && sv.length > 0)
        dl_.rect(cx, row.bottom() - 2, name_w * static_cast<float>(std::clamp(sv.position / sv.length, 0.0, 1.0)), 2, th.accent);
      float bx = right - 3 * step + step - bw;
      std::string error;
      if (sv.loaded && small(bx, by, bw, T(sv.loop ? "pads.loop" : "pads.one_shot"), sv.loop))
        apply_control(*engine_, base + "loop", true, sv.loop ? 0 : 1, error);
      bx += step;
      if (small(bx, by, bw, T("pads.load"))) load_sample_from_selection(k);
      bx += step;
      if (sv.loaded && small(bx, by, bw, T("pads.clear"))) clear_sample(k);
      if (sv.loaded && ov_.pressed && Rect{cx - 14, y, name_w + 14, row_h - 2}.contains(ov_.x, ov_.y))  // the name plays it, shift stops it
        apply_control(*engine_, base + (sv.playing && ov_.shift ? "stop" : "trigger"), false, 0, error);
    }
  }
  if (pads_tab_ != 3 && ui_button({m.right() - 166, m.bottom() - 38, 150, 26}, T("pads.reset"), false)) {
    const PadConfig def;
    for (int k = 0; k < kUserPads; ++k) {
      if (pads_tab_ == 0) pad_cfg_.hotcue[k] = def.hotcue[k];
      if (pads_tab_ == 1) pad_cfg_.fx[k] = def.fx[k], pad_cfg_.fx_beats[k] = def.fx_beats[k];
      if (pads_tab_ == 2) pad_cfg_.jump[k] = def.jump[k];
    }
    changed = true;
  }
  if (pads_tab_ == 3 && ui_button({m.right() - 166, m.bottom() - 38, 150, 26}, T("sampler.stop_all"), false)) {
    Command c;
    c.op = Op::SamplerStop;
    c.i = -1;
    engine_->send(c);
  }
  if (changed) pads_store_config();
}

}  // namespace deckhand
