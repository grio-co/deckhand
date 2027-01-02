// Skin-driven UI glue: skin discovery and switching, the SkinHost implementation (bindings -> engine,
// library and app actions) and the complex widgets (waveform, overview, jog, pads, playlist tree, track
// table, search field) that are drawn into the rectangle the skin gives them.
#include <fstream>

#include "app_impl.hpp"
#include "vocal_band.hpp"

namespace deckhand {

namespace {
constexpr float kPi = 3.14159265358979f;
const double kRanges[] = {0.06, 0.10, 0.16, 1.0};

}  // namespace

// ---- skins ----------------------------------------------------------------------------------------
void App::scan_skins() {
  skins_.clear();
  const auto scan = [&](const std::string& dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      const std::filesystem::path p = it->path();
      const bool file = p.extension() == ".dhskin" && it->is_regular_file(ec);
      const bool folder = it->is_directory(ec) && std::filesystem::exists(p / "skin.dhs", ec);
      if (!file && !folder) continue;
      SkinEntry e{p.stem().string(), p.string()};
      std::ifstream in(file ? p : p / "skin.dhs");
      for (std::string line; !e.phone && std::getline(in, line);) e.phone = line.compare(0, 12, "window phone") == 0;
      bool replaced = false;
      for (SkinEntry& old : skins_)
        if (old.name == e.name) {
          old = e;  // a user skin overrides a built-in one of the same name
          replaced = true;
        }
      if (!replaced) skins_.push_back(std::move(e));
    }
  };
  if (!resource_dir_.empty()) scan(resource_dir_ + "/skins");
  scan(data_dir_ + "/skins");
  std::sort(skins_.begin(), skins_.end(), [](const SkinEntry& a, const SkinEntry& b) {
    if ((a.name == "default") != (b.name == "default")) return a.name == "default";
    return a.name < b.name;
  });
}

bool App::use_skin(const std::string& name, bool persist) {
  const SkinEntry* entry = nullptr;
  for (const SkinEntry& e : skins_)
    if (e.name == name) entry = &e;
  if (!entry) {
    skin_error_ = "skin not found: " + name;
  } else if (skin_->load(entry->path, skin_error_)) {
    skin_error_.clear();
    legacy_ = false;
    theme_ = skin_->theme();
    skin_name_ = name;
    ++skin_gen_;
    if (!skin_->has_window(variant_)) variant_ = "main";
    if (persist) lib_->set_setting("ui.skin", name);
    return true;
  }
  DH_LOG(Warn, "skin '%s': %s", name.c_str(), skin_error_.c_str());
  const std::string first = skin_error_.substr(0, skin_error_.find('\n'));
  status_note_ = T("status.skin_error", {{"name", name}, {"message", first}});
  if (!skin_->loaded()) {  // not even the built-in skin: keep the code-drawn fallback
    legacy_ = true;
    theme_ = ui::Theme::defaults();
  }
  return false;
}

// On a phone, a skin without a phone layout would show its desktop window with no way back.
bool App::skin_fits(const SkinEntry& e) const { 
  return e.phone || !touch_ || std::min(width_px_, height_px_) / scale_ >= 600;
}

void App::cycle_skin() {
  if (skins_.size() < 2) return;
  std::size_t at = 0;
  for (std::size_t i = 0; i < skins_.size(); ++i)
    if (skins_[i].name == skin_name_) at = i;
  for (std::size_t step = 1; step <= skins_.size(); ++step) {  // skip skins that fail to load
    const SkinEntry& next = skins_[(at + step) % skins_.size()];
    if (!skin_fits(next)) continue;
    if (use_skin(next.name, true)) {
      status_note_ = T("status.skin_changed", {{"name", next.name}});
      return;
    }
  }
}

void App::cycle_language() {
  const auto langs = i18n_.available();
  if (langs.size() < 2) return;
  std::size_t at = 0;
  for (std::size_t i = 0; i < langs.size(); ++i)
    if (langs[i].tag == i18n_.language()) at = i;
  const std::string next = langs[(at + 1) % langs.size()].tag;
  if (i18n_.set_language(next)) {
    lib_->set_setting("ui.language", next);
    rows_dirty_ = true;
  }
}

void App::toggle_layout() {
  if (!skin_->has_window("four")) return;
  variant_ = variant_ == "four" ? "main" : "four";
  lib_->set_setting("ui.layout", variant_);
}

bool App::import_available() {
  if (now_ - import_checked_ > 2.0) {
    import_checked_ = now_;
    import_ok_ = import_v6_available() && std::filesystem::exists(source_db());
  }
  return import_ok_;
}

// ---- the skin host ------------------------------------------------------------------------------------
bool App::read_number(const ui::Target& t, double& v) {
  if (t.type == ui::Target::Type::Control) return read_control(*engine_, t.name, v);
  if (t.type != ui::Target::Type::Info) return false;
  const int d = t.deck;
  if (t.name == "ch_level" && d >= 0 && d < kMaxDecks) {
    v = views_[d].level;
    return true;
  }
  if (t.name == "master_level") {
    v = std::max(mixer_.peak_left, mixer_.peak_right);
    return true;
  }
  if (t.name == "mic_level") {
    v = mixer_.mic_peak;
    return true;
  }
  if (t.name == "count") {
    v = static_cast<double>(rows_.size());
    return true;
  }
  return false;
}

bool App::read_text(const ui::Target& t, std::string& out) {
  if (t.type == ui::Target::Type::None) return false;
  const int d = t.deck;
  const bool deck_ok = d >= 0 && d < kMaxDecks;
  const std::string& n = t.name;
  if (deck_ok && t.type == ui::Target::Type::Info) {
    const DeckView& v = views_[d];
    const DeckInfo& in = info_[d];
    if (n == "letter") out = deck_letter(d);
    else if (n == "title") out = v.loaded ? in.row.title : (in.loading ? T("deck.loading") : (!in.error.empty() ? in.error : T("deck.no_track")));
    else if (n == "artist") out = v.loaded ? in.row.artist : std::string();
    else if (n == "key") out = v.loaded ? in.row.key : std::string();
    else if (n == "bpm") out = v.bpm > 0 ? fmt("%.1f", v.bpm) : "--.-";
    else if (n == "time" || n == "elapsed" || n == "remaining") {
      const double sec = v.loaded ? v.position / v.sample_rate : 0, total = v.loaded ? v.length / v.sample_rate : 0;
      out = n == "elapsed" ? clock_text(sec) : n == "remaining" ? clock_text(sec - total) : clock_text(sec) + "  " + clock_text(sec - total);
    } else if (n == "loop") {
      out.clear();
      if (v.loop_active) {
        const double beats = (v.loop_out - v.loop_in) / (60.0 / std::max(1.0, v.bpm / (1.0 + v.tempo)) * v.sample_rate);
        out = beats >= 1 ? T("deck.loop", {{"beats", std::lround(beats)}}) : T("deck.loop_fraction", {{"divisor", std::lround(1.0 / std::max(beats, 0.001))}});
      }
    } else if (n == "pad_bank") {
      out = pad_bank_[d] ? "9-16" : "1-8";
    } else if (n == "key_sync_status") {  // empty unless key sync is on or has just been used
      static const char* const ids[] = {"none", "ok", "too_far", "no_own_key", "no_ref_key", "leader"};
      out.clear();
      if (v.loaded && (v.key_sync_follow || v.key_sync_result != 0) && v.key_sync_result < 6 && v.key_sync_result != 0)
        out = T(std::string("deck.keysync_") + ids[v.key_sync_result]);
    } else if (n == "key_shift") {
      const long semis = std::lround(v.key_shift);
      out = semis == 0 ? "0" : fmt("%+ld", semis);
    } else if (n == "grid_bpm") {
      const GridSection* g = nullptr;
      for (const GridSection& sec : in.grid)
        if (sec.first_beat_frame <= v.position) g = &sec;
      if (!g && !in.grid.empty()) g = &in.grid.front();
      out = g ? fmt("%.2f", g->bpm) : "--.--";
    } else if (n == "fx_name" && t.index >= 0 && t.index < kFxSlots) {
      const EffectInfo* fi = effect_info(v.fx[t.index].kind);
      out = fi && v.fx[t.index].kind != EffectKind::None ? fi->name : "FX " + std::to_string(t.index + 1);
    } else return false;
    return true;
  }
  if (t.type == ui::Target::Type::Control && d < 0 && t.special == ui::Special::FxSelect && t.index >= 0 && t.index < kFxSlots) {
    const FxSlotView& f = mixer_.fx[t.index];
    const EffectInfo* fi = effect_info(f.kind);
    out = fi && f.kind != EffectKind::None ? fi->name : "FX " + std::to_string(t.index + 1);
    return true;
  }
  if (deck_ok && t.type == ui::Target::Type::Control) {
    const DeckView& v = views_[d];
    if (n.size() > 6 && n.compare(n.size() - 6, 6, ".tempo") == 0) {
      out = fmt("%+.2f%%", v.tempo * 100.0);
      return true;
    }
    if (t.special == ui::Special::TempoRange) {
      out = fmt("\xC2\xB1%d%%", static_cast<int>(std::lround(v.tempo_range * 100)));
      return true;
    }
    if (t.special == ui::Special::FxSelect && t.index >= 0 && t.index < kFxSlots) {
      const EffectInfo* fi = effect_info(v.fx[t.index].kind);
      out = fi && v.fx[t.index].kind != EffectKind::None ? fi->name : "FX " + std::to_string(t.index + 1);
      return true;
    }
    return false;
  }
  if (t.type == ui::Target::Type::Info && (n == "preview_title" || n == "preview_time")) {
    const PreviewView pv = engine_->preview();
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (n == "preview_title") {
      out = preview_.loading ? T("deck.loading") : (pv.loaded && preview_.id == pv.track_id ? preview_.title : T("preview.idle"));
    } else {
      out = pv.loaded && pv.sample_rate > 0 ? clock_text(pv.position / pv.sample_rate) + " / " + clock_text(pv.length / pv.sample_rate) : std::string();
    }
    return true;
  }
  if (n == "controller" && t.type == ui::Target::Type::Info) {
    const auto c = hub_->connected();
    out = c.empty() ? T("app.no_controller") : c.front();
  } else if (n == "audio" && t.type == ui::Target::Type::Info) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    out = audio_label_;
  } else if (n == "status" && t.type == ui::Target::Type::Info) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    out = status_;
  } else if (n == "rec_status" && t.type == ui::Target::Type::Info) {
    out = mix_indicator_text();
  } else if (n == "search" && t.type == ui::Target::Type::Info) {
    out = search_;
  } else if (t.type == ui::Target::Type::Action) {
    if (n == "rec") {
      const RecorderStatus rec = engine_->recorder_status();
      out = rec.recording ? T("app.rec") + " " + clock_text(rec.seconds) : T("app.rec");
    } else if (n == "capture_open") {
      out = capture_indicator_text();
    } else if (n == "controller_open") {
      const auto c = hub_->connected();
      out = c.empty() ? T("app.no_controller") : c.front();
    } else if (n == "language") {
      out = i18n_.language();
    } else if (n == "skin") {
      out = skin_name_;
    } else if (n == "layout") {
      out = variant_ == "four" ? "4" : "2";
    } else {
      return false;
    }
  } else {
    return false;
  }
  return true;
}

bool App::read_flag(const ui::Target& t) {
  const int d = t.deck;
  const bool deck_ok = d >= 0 && d < kMaxDecks;
  if (t.type == ui::Target::Type::Control) {
    if (t.special == ui::Special::TempoRange || t.special == ui::Special::FxSelect || t.special == ui::Special::Step ||
        t.special == ui::Special::SetValue)
      return false;
    double v = 0;
    const bool on = read_control(*engine_, t.name, v) && v != 0;
    return t.invert ? !on : on;
  }
  const std::string& n = t.name;
  if (t.type == ui::Target::Type::Info) {
    if (n == "stems_available") return deck_ok && views_[d].stems_state == 2;
    if (n == "loaded") return deck_ok && views_[d].loaded;
    if (n == "has_import") return import_available();
    if (n == "capture_active") return capture_ && capture_indicator(capture_->status()).active;
    if (n == "rec_active") return mix_indicator(engine_->recorder_status()).active;
    if (n == "multi_language") return i18n_.available().size() > 1;
    if (n == "multi_skin") return std::count_if(skins_.begin(), skins_.end(), [&](const SkinEntry& e) { return skin_fits(e); }) > 1;
    if (n == "has_four") return skin_ && skin_->has_window("four");
    if (n == "top_row") return !host_menu_;  // the row of application buttons: the host's menu has them otherwise
    if (n == "multi_window") return multi();
    if (n.compare(0, 7, "window:") == 0) return module_visible(n.substr(7));
    if (n == "any_grid_edit") {
      for (int i = 0; i < kMaxDecks; ++i)
        if (grid_edit_[i]) return true;
      return false;
    }
    if (n == "touch") return touch_;
    if (n == "can_add_files") return add_files_ != nullptr;
    if (n == "can_remove") {
      std::lock_guard<std::mutex> lock(browse_mutex_);
      return view_is_editable_playlist() && sel_ >= 0 && sel_ < static_cast<int>(rows_.size());
    }
    return false;
  }
  if (t.type == ui::Target::Type::Action) {
    if (n == "rec") return engine_->recorder_status().recording;
    if (n == "capture_open") return capture_ && capture_indicator(capture_->status()).warn;  // lit: clipped or dropped samples
    if (n.compare(0, 7, "window.") == 0) {
      const std::size_t c = n.find(':');
      return c != std::string::npos && n.compare(0, 14, "window.toggle:") == 0 && module_visible(n.substr(c + 1));
    }
    if (n == "export") return panel_ == Panel::Export;
    if (n == "settings") return panel_ == Panel::Settings;
    if (n == "sampler") return panel_ == Panel::Sampler;
    if (n == "pads") return panel_ == Panel::Pads;
    if (n == "learn") return panel_ == Panel::Learn;
    if (n == "layout") return variant_ == "four";
    if (n.compare(0, 5, "page:") == 0) return page_ == n.substr(5);
    if (n == "shift") return touch_shift_;
    if (n == "menu_mode") return touch_menu_;
    if (n == "columns") return panel_ == Panel::Columns;
    if (n == "trash") return panel_ == Panel::Trash;
    if (n == "chain") return panel_ == Panel::Chain;
    if (n == "layouts") return panel_ == Panel::Layouts;
    if (n == "locate") return panel_ == Panel::Locate;
    if (n == "capture") return panel_ == Panel::Capture;
    if (n == "playlist_share") return panel_ == Panel::Shared;
    if (n == "metadata") return panel_ == Panel::Metadata;
    if (n == "video") return panel_ == Panel::Video;
    if (n == "split") return split_ != SplitMode::Off;
    if (n == "compatible") return compat_on_;
    if (n == "preview_play") return engine_->preview().playing != 0;
    if (n == "grid_edit") return deck_ok && grid_edit_[d];
    if (n == "grid_lock") return deck_ok && info_[d].grid_locked;
    if (n == "pad_mode_set") return deck_ok && pad_mode_[d] == t.index;
    if (n == "loop_in" || n == "loop_out" || n == "loop_beat4") return deck_ok && views_[d].loop_active;
  }
  return false;
}

void App::press(const ui::Target& t) {
  std::string error;
  if (t.type == ui::Target::Type::Action) {
    do_action(t);
    return;
  }
  if (t.type != ui::Target::Type::Control) return;
  if (t.name.size() > 10 && t.name.compare(t.name.size() - 10, 10, ".metronome") == 0 && engine_->output_channels() < 4)
    status_note_ = T("grid.no_cue_bus");  // the click goes to the headphone pair only; the switch still works
  double cur = 0;
  switch (t.special) {
    case ui::Special::TempoRange: {
      read_control(*engine_, t.name, cur);
      std::size_t next = 0;
      for (std::size_t i = 0; i < std::size(kRanges); ++i)
        if (std::fabs(kRanges[i] - cur) < 0.005) next = (i + 1) % std::size(kRanges);
      apply_control(*engine_, t.name, true, kRanges[next], error);
      return;
    }
    case ui::Special::FxSelect: {
      read_control(*engine_, t.name, cur);
      int next = static_cast<int>(cur);
      do {
        next = (next + 1) % static_cast<int>(EffectKind::Count);
      } while (next != 0 && effect_info(static_cast<EffectKind>(next)) && effect_info(static_cast<EffectKind>(next))->colour);
      apply_control(*engine_, t.name, true, next, error);
      return;
    }
    case ui::Special::Step:
      read_control(*engine_, t.name, cur);
      apply_control(*engine_, t.name, true, std::clamp(std::round(cur) + t.step, t.lo, t.hi), error);
      return;
    case ui::Special::SetValue: apply_control(*engine_, t.name, true, t.def, error); return;
    case ui::Special::None: break;
  }
  if (t.momentary) apply_control(*engine_, t.name, true, 1, error);
  else apply_control(*engine_, t.name, false, 0, error);  // toggles flip
}

void App::release(const ui::Target& t) {
  if (t.type == ui::Target::Type::Control && t.momentary) {
    std::string error;
    apply_control(*engine_, t.name, true, 0, error);
  }
}

void App::set_number(const ui::Target& t, double v) {
  if (t.type != ui::Target::Type::Control) return;
  std::string error;
  apply_control(*engine_, t.name, true, std::clamp(v, t.lo, t.hi), error);
}

double App::beat_age_ms(const ui::Target& t) {
  if (t.deck < 0 || t.deck >= kMaxDecks) return -1;
  const DeckView& v = views_[t.deck];
  const DeckInfo& in = info_[t.deck];
  if (!v.loaded || !v.playing || in.grid.empty()) return -1;
  const GridSection* g = nullptr;
  for (const GridSection& s : in.grid)
    if (s.first_beat_frame <= v.position) g = &s;
  if (!g || g->bpm <= 0) return -1;
  const double interval = 60.0 / g->bpm * v.sample_rate;
  const double beats = (v.position - g->first_beat_frame) / interval;
  const double frac = beats - std::floor(beats);
  return frac * interval / v.sample_rate / std::max(0.2, v.speed) * 1000.0;
}

void App::do_action(const ui::Target& t) {
  const std::string& n = t.name;
  if (n == "import") {
    Job j;
    j.kind = Job::Import;
    post(j);
  } else if (n == "rec") {
    const RecorderStatus rec = engine_->recorder_status();
    std::string path, error;
    if (!record(!rec.recording, path, error)) status_note_ = T("status.error", {{"message", error}});
  } else if (n == "export") {
    bool busy;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      busy = exporting_;
    }
    if (!busy) {
      if (panel_ == Panel::Export) close_panel();
      else open_panel(Panel::Export);
    }
  } else if (n == "language") {
    cycle_language();
  } else if (n == "skin") {
    cycle_skin();
  } else if (n == "layout") {
    toggle_layout();
  } else if (n == "add_files") {
    if (add_files_) add_files_(add_files_user_);
  } else if (n == "shift") {
    touch_shift_ = !touch_shift_;
  } else if (n == "menu_mode") {
    touch_menu_ = !touch_menu_;
    if (touch_menu_) set_status(T("status.menu_mode"));
  } else if (n.compare(0, 5, "page:") == 0) {
    page_ = n.substr(5);
  } else if (n.compare(0, 7, "window.") == 0) {
    do_window_action(n);
  } else if (n == "sampler" && module_known("sampler")) {  // the skin has its own sampler window: that is the sampler
    set_module_visible("sampler", 2);
  } else if (n == "controller_open") {
    if (panel_ == Panel::Controller) close_panel();
    else open_panel(Panel::Controller);
  } else if (n == "pads") {  // the pads' set-up, opened on the mode the pads are in
    if (panel_ == Panel::Pads) {
      close_panel();
    } else {
      pads_tab_ = pad_mode_[0] >= 0 && pad_mode_[0] < 4 ? pad_mode_[0] : 0;
      open_panel(Panel::Pads);
    }
  } else if (n == "pad_mode") {  // the next pad mode, on every deck
    static const char* const kNames[] = {"pads.mode.hotcue", "pads.mode.fx", "pads.mode.jump", "pads.mode.sampler"};
    pads_poll();
    const int next = pad_mode_[0] >= 0 && pad_mode_[0] < 3 ? pad_mode_[0] + 1 : 0;
    for (int d = 0; d < kMaxDecks; ++d) set_pad_mode(d, next);
    status_note_ = T("pads.mode_now", {{"mode", T(kNames[next])}});
  } else if (n == "settings" || n == "sampler" || n == "learn") {
    const Panel p = n == "settings" ? Panel::Settings : n == "sampler" ? Panel::Sampler : Panel::Learn;
    if (panel_ == p) close_panel();
    else open_panel(p);
  } else if (n == "load") {
    std::int64_t id = 0;
    {
      std::lock_guard<std::mutex> lock(browse_mutex_);
      if (sel_ >= 0 && sel_ < static_cast<int>(rows_.size())) id = rows_.id(static_cast<std::size_t>(sel_));
    }
    if (id) request_load(t.deck, id);
  } else if (n == "separate_stems") {
    std::vector<std::int64_t> ids;
    {
      std::lock_guard<std::mutex> lock(browse_mutex_);
      ids = selected_ids();
    }
    post_stems(std::move(ids));
  } else if (n == "add_to" || n == "edit_track") {
    bool have;
    {
      std::lock_guard<std::mutex> lock(browse_mutex_);
      have = sel_ >= 0 && sel_ < static_cast<int>(rows_.size());
      if (have) edit_track_ = rows_.id(static_cast<std::size_t>(sel_));
      add_ids_ = selected_ids();
    }
    if (have) open_panel(n == "add_to" ? Panel::AddTo : Panel::Tags);
  } else if (n == "columns") {
    if (panel_ == Panel::Columns) close_panel();
    else open_panel(Panel::Columns);
  } else if (n == "trash" || n == "layouts" || n == "locate") {
    const Panel p = n == "trash" ? Panel::Trash : n == "layouts" ? Panel::Layouts : Panel::Locate;
    if (panel_ == p) {
      close_panel();
    } else {
      open_panel(p);
      if (p == Panel::Locate) {
        loc_siblings_ = false;
        loc_scanned_ = false;
        loc_report_ = {};
        loc_note_.clear();
      }
      trash_dirty_ = true;
    }
  } else if (n == "capture_open") {
    ui::Target open = t;
    open.name = "capture";
    do_action(open);
  } else if (n == "metadata") {
    open_metadata_panel();
  } else if (n == "video") {
    open_video_panel();
  } else if (n == "playlist_share") {
    if (panel_ == Panel::Shared) close_panel();
    else open_shared_panel();
  } else if (n == "capture") {
    if (panel_ == Panel::Capture) {
      close_panel();
    } else {
      open_panel(Panel::Capture);
      cap_ui_.devices = engine_->input_devices();
      cap_ui_.device = lib_->setting("capture.device");
      cap_ui_.channel = std::clamp(std::atoi(lib_->setting("capture.channel", "0").c_str()), 0, 7);
      cap_ui_.stereo = lib_->setting("capture.stereo", "1") != "0";
      cap_ui_.again = false;
      cap_ui_.note.clear();
    }
  } else if (n == "chain" || n.compare(0, 6, "chain.") == 0) {
    int target = t.deck >= 0 ? t.deck : kFxMaster;
    if (n.size() > 6) {
      int parsed = 0;
      if (parse_fx_target(n.substr(6), parsed)) target = parsed;
    } else if (panel_ == Panel::Chain && t.deck < 0) {
      target = chain_target_;
    }
    if (panel_ == Panel::Chain && chain_target_ == target) close_panel();
    else open_chain(target);
  } else if (n == "split") {
    toggle_split();
  } else if (n == "focus_pane") {
    focus_other_pane();
  } else if (n == "layout_next" || n == "layout_prev") {
    step_layout(n == "layout_next" ? 1 : -1);
  } else if (n == "compatible") {
    compat_on_ = !compat_on_;
    rows_dirty_ = true;
  } else if (n == "preview_play") {
    preview_toggle();
  } else if (n == "preview_stop") {
    Command c;
    c.op = Op::PreviewStop;
    engine_->send(c);
  } else if (n == "remove" || n.compare(0, 9, "playlist_") == 0) {
    playlist_action(n);
  } else if (n == "cue_memory_prev" || n == "cue_memory_next") {
    std::string error;
    apply_control(*engine_, "deck" + std::to_string(t.deck + 1) + ".cue_call", true, n == "cue_memory_prev" ? -1 : 1, error);
  } else if (n.compare(0, 5, "grid_") == 0 || n.compare(0, 4, "cue_") == 0) {
    static const struct { const char* id; const char* action; bool value; } kMap[] = {
        {"grid_edit", "grid.edit", false},           {"grid_shift", "grid.shift", true},       {"grid_first_beat", "grid.set_first_beat", false},
        {"grid_downbeat", "grid.downbeat", false},   {"grid_rotate", "grid.rotate", true},     {"grid_bpm", "grid.bpm_delta", true},
        {"grid_scale", "grid.scale", true},          {"grid_tap", "grid.tap", false},          {"grid_reanalyse", "grid.reanalyse", false},
        {"grid_lock", "grid.lock", false},           {"grid_undo", "grid.undo", false},        {"grid_add_section", "grid.add_section", false},
        {"grid_remove_section", "grid.remove_section", false}, {"cue_memory_set", "cue.memory_set", false},
        {"cue_memory_delete", "cue.memory_delete", false}, {"cue_loop_save", "cue.loop_save", false}, {"cue_loop_recall", "cue.loop_recall", false},
        {"cue_suggest", "cue.suggest", false}};
    for (const auto& m : kMap) {
      if (n != m.id) continue;
      PrepArgs a;
      if (m.value) {
        a.has_value = true;
        a.value = t.step;
      }
      std::string error;
      if (!prep(t.deck, m.action, a, error) && !error.empty()) status_note_ = T("status.error", {{"message", error}});
      break;
    }
  } else if (n == "pad_mode_set") {
    set_pad_mode(t.deck, t.index);
  } else if (n.compare(0, 5, "loop_") == 0) {
    if (t.deck < 0 || t.deck >= kMaxDecks) return;
    const std::string dn = "deck" + std::to_string(t.deck + 1) + ".";
    std::string error;
    if (n == "loop_in" || n == "loop_out") apply_control(*engine_, dn + n, false, 0, error);
    else if (n == "loop_half" || n == "loop_double") apply_control(*engine_, dn + "loop_scale", true, n == "loop_half" ? 0.5 : 2.0, error);
    else if (views_[t.deck].loop_active) apply_control(*engine_, dn + "loop_exit", false, 0, error);  // 4 beat / exit
    else apply_control(*engine_, dn + "beatloop", true, 4, error);
  } else if (n == "pad_bank") {
    if (t.deck >= 0 && t.deck < kMaxDecks) pad_bank_[t.deck] ^= 1;
  } else if (n == "sampler_stop") {
    Command c;
    c.op = Op::SamplerStop;
    c.i = -1;
    engine_->send(c);
  }
}

void App::playlist_action(const std::string& which) {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  const TreeItem* cur = tree_sel_ >= 0 && tree_sel_ < static_cast<int>(tree_.size()) ? &tree_[static_cast<std::size_t>(tree_sel_)] : nullptr;
  const bool editable = cur && (cur->kind == TreeItem::Playlist || cur->kind == TreeItem::Folder);
  const std::int64_t parent = cur && cur->kind == TreeItem::Folder ? cur->id : 0;
  if (which == "playlist_add_list") {
    rename_id_ = lib_->create_playlist(parent, T("playlist.new_list"), false);
    rename_buf_ = T("playlist.new_list");
    rename_fresh_ = true;
    view_ = TreeItem::Playlist;
    playlist_id_ = rename_id_;
    rows_dirty_ = true;
  } else if (which == "playlist_add_folder") {
    rename_id_ = lib_->create_playlist(parent, T("playlist.new_folder"), true);
    rename_buf_ = T("playlist.new_folder");
    rename_fresh_ = true;
    rows_dirty_ = true;
  } else if (which == "playlist_add_smart") {
    open_smart_editor(0);
  } else if (which == "playlist_delete" && tree_multi_.size() > 1) {  // several selected in the tree: all of them, to the trash
    if (confirm_delete_ == -1) {
      int gone = 0;
      for (const auto& [kind, id] : tree_multi_)  // a playlist inside a folder that went first is already in the trash with it
        gone += (kind == static_cast<int>(TreeItem::Smart) ? lib_->delete_smart_playlist(id) : lib_->delete_playlist(id)) != 0;
      tree_multi_.clear();
      confirm_delete_ = 0;
      view_ = TreeItem::Collection;
      playlist_id_ = 0;
      rows_dirty_ = true;
      status_note_ = T("playlist.deleted_many", {{"count", gone}});
    } else {
      confirm_delete_ = -1;
      status_note_ = T("playlist.confirm_delete_many", {{"count", static_cast<int>(tree_multi_.size())}});
    }
  } else if (which == "playlist_delete" && cur && cur->kind == TreeItem::DiskFolder && cur->watched) {
    lib_->remove_watch_folder(cur->path);  // stop watching; its tracks stay
    sync_tagger();
    status_note_ = T("folder.unwatched", {{"name", cur->name}});
    rows_dirty_ = true;
  } else if (which == "playlist_rename" && cur && cur->kind == TreeItem::Smart) {
    open_smart_editor(cur->id);
  } else if (which == "playlist_delete" && cur && cur->kind == TreeItem::Smart) {
    open_smart_editor(cur->id);  // deleting a smart playlist asks inside its editor
  } else if (which == "playlist_rename" && editable) {
    rename_id_ = cur->id;
    rename_buf_ = cur->name;
    rename_fresh_ = true;
  } else if (which == "playlist_delete" && editable) {
    if (confirm_delete_ == cur->id) {
      lib_->delete_playlist(cur->id);
      confirm_delete_ = 0;
      view_ = TreeItem::Collection;
      playlist_id_ = 0;
      rows_dirty_ = true;
    } else {
      confirm_delete_ = cur->id;
      status_note_ = T("playlist.confirm_delete", {{"name", cur->name}});
    }
  } else if (which == "remove" && view_is_editable_playlist() && sel_ >= 0 && sel_ < static_cast<int>(rows_.size())) {
    std::set<int> rows = multi_;  // every selected row, from the bottom up so the positions above stay valid
    rows.insert(sel_);
    for (auto it = rows.rbegin(); it != rows.rend(); ++it)
      if (*it >= 0 && *it < static_cast<int>(rows_.size())) lib_->remove_from_playlist(playlist_id_, *it);
    multi_.clear();
    rows_dirty_ = true;
  }
}

// A touch screen too small or too tall for the desktop layout gets the skin's layout for its shape, when it has one:
// a phone on its side, a phone upright, a tablet upright. A tablet on its side shows the desktop windows.
std::string App::main_window_id() const {
  if (touch_) {
    const float w = width_px_ / scale_ - inset_[0] - inset_[2], h = height_px_ / scale_ - inset_[1] - inset_[3];  // points
    const char* want = w > h ? (h < 560 ? "phone" : nullptr) : (w < 600 ? "phone_tall" : "tablet_tall");
    if (want && skin_->has_window(want)) return want;
  }
  return skin_->has_window(variant_) ? variant_ : "main";
}

// ---- frame ------------------------------------------------------------------------------------------------
void App::draw_skin_ui() {
  const float w = width_px_ / scale_, h = height_px_ / scale_;
  ui::SkinView* view = cur_win_ && cur_win_->view ? cur_win_->view.get() : skin_.get();
  const std::string win = cur_win_ && cur_win_->view ? cur_win_->name : main_window_id();
  view->layout(win, w, h, inset_[0], inset_[1], inset_[2], inset_[3]);
  // Release bookkeeping for held controls started outside the skin widgets.
  extra_fingers(*view);
  view->frame(*this, in_, now_);
  skin_popups(*view);
  if (in_.released && drag_deck_ >= 0 && !any_down_ && !in_.down) drag_deck_ = -1;
  for (int d = 0; d < kMaxDecks; ++d) {  // the platter vanished mid-touch (hidden, skin switched, overlay opened): let go
    JogHold& j = jog_[d];
    if (j.settle > 0 && (now_ >= j.settle || views_[d].playing)) {
      j.settle = 0;
      Command c;
      c.op = Op::JogTouch;
      c.deck = static_cast<std::uint8_t>(d);
      c.i = 0;
      engine_->send(c);
    }
    if (j.finger < 0 || jog_input(j.finger).down || (j.finger == 0 && any_down_)) continue;
    if (j.top) {
      Command c;
      c.op = Op::JogTouch;
      c.deck = static_cast<std::uint8_t>(d);
      c.i = 0;
      engine_->send(c);
    }
    j.finger = -1;
  }
}

// What the finger holding a wheel is doing (see JogHold). Under an overlay the further fingers count as lifted.
ui::Input App::jog_input(int finger) const {
  if (finger <= 0) return in_;
  const auto& e = gesture_.extra()[static_cast<std::size_t>(finger - 1)];
  return touch_ && e.id >= 0 && !overlay_open() ? e.in : ui::Input{};
}

void App::extra_fingers(ui::SkinView& view) {
  if (!touch_ || overlay_open()) return;
  const auto& fingers = gesture_.extra();
  for (std::size_t s = 0; s < fingers.size(); ++s)
    if (fingers[s].id >= 0) view.extra_pointer(*this, static_cast<int>(s), fingers[s].in);
}

void App::draw_custom(const skin::ResolvedWidget& w, const ui::Target& t, const skin::Style& st, const Rect& r) {
  const int d = t.deck;
  const bool deck_ok = d >= 0 && d < kMaxDecks;
  const Color base = st.fg == 0xE6E6EAFF ? deck_color(std::max(d, 0)) : ui::to_gfx(st.fg, st.opacity);
  switch (w.kind) {
    case skin::Kind::Waveform: {
      if (t.name == "preview_wave") {
        draw_preview_strip(r, base);
        return;
      }
      if (!deck_ok) return;
      const auto mode = w.props.find("mode");
      const auto ph = w.props.find("phrases");  // skin switch: phrases="off" keeps the bands off this widget
      wave_phrases_ = ph == w.props.end() || (ph->second != "off" && ph->second != "0" && ph->second != "false");
      if (mode != w.props.end() && mode->second == "overview") draw_overview(d, r, views_[d], info_[d], base, theme_);
      else draw_wave(d, r, views_[d], info_[d], base, theme_, true);
      wave_phrases_ = true;
      break;
    }
    case skin::Kind::Jog:
      if (const auto m = w.props.find("mode"); deck_ok) draw_jog(d, r, views_[d], base, st, m != w.props.end() && m->second == "hardware");
      break;
    case skin::Kind::Pads: draw_pads(t, w, r, st); break;
    case skin::Kind::Tree: draw_tree(r, theme_); break;
    case skin::Kind::Browser: {
      const auto cols = w.props.find("columns");
      const auto rh = w.props.find("row_h");
      draw_browser_panes(r, theme_, cols != w.props.end() ? cols->second : "title,artist,bpm,key,time",
                  rh != w.props.end() ? std::clamp(static_cast<float>(std::atof(rh->second.c_str())), 14.0f, 48.0f) : 22.0f);
      break;
    }
    case skin::Kind::Label: draw_search(r, st, skin_->text_of(w, t, *this, false)); break;
    default: break;
  }
}

// ---- complex widgets ----------------------------------------------------------------------------------------
void App::draw_search(const Rect& r, const skin::Style& st, const std::string& hint) {
  const bool inside = r.contains(in_.x, in_.y);
  if (in_.pressed) search_focus_ = inside;
  if (search_focus_) dl_.rrect_outline(r.x, r.y, r.w, r.h, st.radius, theme_.accent, 1);
  const std::string& shown = search_.empty() ? hint : search_;
  const std::string text = skin_->fit(shown + (search_focus_ && !search_.empty() ? "|" : ""), st.font_size, 0, r.w - 12);
  const float th = dl_.text_height(text, st.font_size, 0);
  dl_.text(r.x + 6, r.y + (r.h - th) / 2, text, st.font_size, search_.empty() ? theme_.dim : ui::to_gfx(st.fg, st.opacity), Align::Left, r.w - 12, 0);
}

namespace {
Color rgb_of(int c) { return rgba((c >> 16) & 255, (c >> 8) & 255, c & 255); }

// Waveform bands, told apart by hue (the deck is shown by the bar at the left edge, not by the waveform).

// The three bands, drawn in this order so that bass is the outline, mids sit inside it and highs are the bright core.
struct WaveInk { Color edge, core; };
const WaveInk kInkLow{rgba(28, 92, 226), rgba(70, 150, 255)}, kInkMid{rgba(244, 138, 28, 240), rgba(255, 180, 64, 240)},
    kInkHigh{rgba(232, 238, 246, 245), rgba(255, 255, 255, 245)};
constexpr float kMidScale = 0.76f, kHighScale = 0.46f;

// A drawn band peak, 0..1 (linear: see TrackAudio::view).
float wave_height(std::uint8_t v) { return static_cast<float>(v) / 255.0f; }

// One band of one waveform column, `h` above and below `mid`: solid, a little lighter towards the centre line, and the
// last screen pixel (`px` points) faded by how far the peak reaches into it, so the outline stays smooth.
void wave_column(gfx::DrawList& dl, float x, float mid, float h, float px, const WaveInk& ink) {
  if (h < px * 0.5f) return;
  const float full = std::floor(h / px) * px;
  const int soft = static_cast<int>(static_cast<float>(ink.edge >> 24) * std::clamp((h - full) / px, 0.0f, 1.0f));
  if (full > 0) {
    dl.vgradient(x, mid - full, px, full, ink.edge, ink.core);
    dl.vgradient(x, mid, px, full, ink.core, ink.edge);
  }
  dl.rect(x, mid - full - px, px, px, with_alpha(ink.edge, soft));
  dl.rect(x, mid + full, px, px, with_alpha(ink.edge, soft));
}

// The band peaks between two positions counted in analysis points: blended between neighbours when zoomed in, the
// loudest of the points covered when zoomed out.
struct Bands { float low = 0, mid = 0, high = 0; };
Bands bands_between(const std::vector<WavePoint>& wave, double from, double to) {
  Bands out;
  const long n = static_cast<long>(wave.size());
  if (n == 0 || to <= 0 || from >= static_cast<double>(n)) return out;
  if (to - from <= 1.0) {
    const double c = std::clamp((from + to) / 2 - 0.5, 0.0, static_cast<double>(n - 1));
    const long i = static_cast<long>(c);
    const WavePoint &u = wave[static_cast<std::size_t>(i)], &v = wave[static_cast<std::size_t>(std::min(i + 1, n - 1))];
    const float f = static_cast<float>(c - static_cast<double>(i));
    const auto blend = [f](std::uint8_t p, std::uint8_t q) { return wave_height(p) * (1 - f) + wave_height(q) * f; };
    return {blend(u.low, v.low), blend(u.mid, v.mid), blend(u.high, v.high)};
  }
  for (long i = std::max(0L, static_cast<long>(from)); i < std::min(n, static_cast<long>(std::ceil(to))); ++i) {
    const WavePoint& q = wave[static_cast<std::size_t>(i)];
    out = {std::max(out.low, wave_height(q.low)), std::max(out.mid, wave_height(q.mid)), std::max(out.high, wave_height(q.high))};
  }
  return out;
}
}  // namespace

namespace {
Color phrase_color(const std::string& label) {
  if (label == "intro" || label == "outro") return rgba(110, 140, 190);
  if (label == "build") return rgba(240, 180, 60);
  if (label == "drop" || label == "chorus") return rgba(235, 70, 110);
  if (label == "breakdown") return rgba(70, 200, 220);
  if (label == "verse") return rgba(120, 200, 120);
  if (label == "bridge") return rgba(180, 120, 230);
  return rgba(150, 150, 160);
}
}  // namespace

void App::draw_phrase_bands(const DeckInfo& info, float x0, float y, float w, float h, double ms0, double ms1, bool labels,
                            const ui::Theme& th) {
  if (!show_phrases_ || !wave_phrases_ || info.phrases.sections.empty() || ms1 <= ms0) return;
  const float per_ms = w / static_cast<float>(ms1 - ms0);
  for (const StoredPhraseSection& s : info.phrases.sections) {
    if (s.end_ms < ms0 || s.start_ms > ms1) continue;
    const float xa = x0 + static_cast<float>(s.start_ms - ms0) * per_ms, xb = x0 + static_cast<float>(s.end_ms - ms0) * per_ms;
    const float width = xb - xa;
    if (width < 1.0f) continue;
    const bool sure = s.label_confidence >= 0.5;  // a doubtful label is drawn lighter
    const Color c = phrase_color(s.label);
    const float bh = std::max(2.0f, h * (0.35f + 0.065f * static_cast<float>(std::clamp(s.energy, 1, 10))));
    dl_.rect(xa, y + h - bh, std::max(1.0f, width - 1.0f), bh, with_alpha(c, sure ? 200 : 80));
    // Boundary tick: stronger changes are taller.
    dl_.rect(xa, y, 1.0f, h * static_cast<float>(0.5 + 0.5 * std::clamp(s.boundary_confidence, 0.0, 1.0)), with_alpha(c, sure ? 230 : 110));
    if (labels && width > 46) {
      const std::string text = skin_->fit(T(("phrase.label." + s.label).c_str()) + " " + std::to_string(s.energy), 10, 1, width - 8);
      dl_.text(xa + 4, y + h + 1, text, 10, with_alpha(sure ? th.text : th.dim, sure ? 235 : 170), Align::Left, 0, 1);
    }
  }
}

void App::draw_wave(int di, const Rect& r, const DeckView& v, const DeckInfo& info, Color base, const ui::Theme& th, bool) {
  dl_.rect(r.x, r.y, 3, r.h, base);
  if (!info.audio || !v.loaded) {
    const std::string msg = info.loading ? T("deck.loading") : (!info.error.empty() ? info.error : T("deck.empty", {{"deck", deck_letter(di)}}));
    dl_.text(r.x + r.w / 2, r.y + r.h / 2 - 8, skin_ ? skin_->fit(msg, 13, 0, r.w - 40) : msg, 13, info.error.empty() ? th.dim : th.warn, Align::Center, r.w - 40);
    return;
  }
  const TrackAudio& a = *info.audio;
  const double sr = a.sample_rate, zoom = wave_zoom_[di], window = wave_window(di, v.tempo);
  const bool locked = wave_lock_;
  const bool edit = grid_edit_[di];
  const double pos = v.position / sr, pt_per_sec = r.w / window;
  const float cx = r.x + r.w / 2, mid = r.y + r.h / 2, half = r.h / 2 - 7;
  const auto x_of = [&](double seconds) { return cx + static_cast<float>((seconds - pos) * pt_per_sec); };
  const bool inside = r.contains(in_.x, in_.y);

  // Zoom: the wheel or a pinch over the waveform, and the two small buttons in its corner (remembered per deck).
  // The padlock beside them locks the scroll speed of all decks (see wave_window); a right-click opens the same as a menu.
  const Rect zlock{r.x + r.w - 62, r.y + 2, 18, 16}, zout{r.x + r.w - 42, r.y + 2, 18, 16}, zin{r.x + r.w - 22, r.y + 2, 18, 16};
  bool on_button = false;
  if (inside && in_.scroll != 0) {
    set_wave_zoom(di, zoom * (in_.scroll > 0 ? 1.0 / 1.25 : 1.25));
    in_.scroll = 0;
  }
  if (inside && in_.magnify != 0) {
    set_wave_zoom(di, zoom / std::clamp(1.0 + static_cast<double>(in_.magnify), 0.5, 2.0));
    in_.magnify = 0;
  }
  if (clicked(zin)) { set_wave_zoom(di, zoom / 1.5); on_button = true; }
  if (clicked(zout)) { set_wave_zoom(di, zoom * 1.5); on_button = true; }
  if (clicked(zlock)) { set_wave_lock(!locked, di); on_button = true; }
  if (inside && in_.context) {  // the lock and zoom entries, then what the deck offers
    std::vector<MenuItem> items = wave_menu_items(di);
    deck_menu(di);  // fills menu_items_: taken over below
    std::vector<MenuItem> deck_items = std::move(menu_items_);
    menu_items_.clear();
    if (!deck_items.empty()) deck_items.front().separator = true;
    for (MenuItem& m : deck_items) items.push_back(std::move(m));
    in_.context = true;
    open_menu(std::move(items));
  }
  tip(zlock, T("wave.menu_lock"));

  dl_.push_clip(r.x + 3, r.y, r.w - 3, r.h);

  // Loop region behind the waveform.
  if (v.loop_in >= 0 && v.loop_out > v.loop_in) {
    const float x0 = x_of(v.loop_in / sr), x1 = x_of(v.loop_out / sr);
    dl_.rect(x0, r.y, x1 - x0, r.h, with_alpha(th.accent, v.loop_active ? 70 : 30));
  }
  // Saved loops and hot-cue loops, fainter.
  for (const MemCue& m : info.mem) {
    if (m.end <= m.frame) continue;
    const float x0 = x_of(m.frame / sr), x1 = x_of(m.end / sr);
    if (x1 < r.x || x0 > r.x + r.w) continue;
    const Color c = m.color >= 0 ? rgb_of(m.color) : th.warn;
    dl_.rect(x0, r.y + r.h - 6, x1 - x0, 6, with_alpha(c, 110));
  }
  const double t0 = pos - window / 2, t1 = pos + window / 2;
  // Waveform: one column per screen pixel, three nested bands. Columns are counted from the start of the track, so they
  // keep their shape while it scrolls.
  const float px = 1.0f / std::max(1.0f, dl_.scale());
  const double col_sec = px / pt_per_sec, per_col = col_sec * a.wave_rate;  // one column, in seconds and analysis points
  const std::vector<WavePoint>& wave = a.drawn();
  const long c0 = std::max(0L, static_cast<long>(t0 / col_sec)), c1 = static_cast<long>(std::ceil(t1 / col_sec));
  for (long c = c0; c <= c1; ++c) {
    const Bands b = bands_between(wave, static_cast<double>(c) * per_col, static_cast<double>(c + 1) * per_col);
    const float x = x_of(static_cast<double>(c) * col_sec);
    wave_column(dl_, x, mid, half * b.low, px, kInkLow);
    wave_column(dl_, x, mid, half * kMidScale * b.mid, px, kInkMid);
    wave_column(dl_, x, mid, half * kHighScale * b.high, px, kInkHigh);
  }
  // Beat grid, over the waveform. In edit mode it is the point of the view: heavier lines, bar numbers, downbeats in colour.
  {
    std::vector<gridedit::BeatMark> marks;
    gridedit::beats_in(info.grid, t0 * sr, t1 * sr, static_cast<double>(a.frames), sr, marks);
    const float beat_px = info.grid.empty() ? 0.0f : static_cast<float>(60.0 / std::max(30.0, info.grid.front().bpm) * pt_per_sec);
    const std::size_t stride = beat_px < 3.0f ? 4 : 1;  // zoomed far out: bars only
    std::size_t n = 0;
    for (const gridedit::BeatMark& m : marks) {
      const bool bar = m.bar_pos == 1;
      if (stride > 1 && !bar) continue;
      ++n;
      const float x = x_of(m.frame / sr);
      if (edit) {
        dl_.rect(x - (bar ? 1.25f : 0.75f), r.y, bar ? 2.5f : 1.5f, r.h, bar ? with_alpha(th.warn, 230) : with_alpha(th.text, 150));
        dl_.triangle(x - 4, r.y, x + 4, r.y, x, r.y + 6, bar ? th.warn : th.text);
        if (bar && beat_px * 4 > 28) dl_.text(x + 4, r.y + r.h - 14, "1", 10, th.warn, Align::Left, 0, 1);
      } else {
        // Ticks above and below, so the grid does not cut up the waveform; bar lines are red and longer.
        const Color tick = bar ? rgba(255, 70, 70) : with_alpha(th.text, 170);
        const float len = std::min(bar ? 9.0f : 5.0f, r.h * 0.2f), tw = bar ? 2.0f : 1.0f;
        dl_.rect(x, r.y, tw, len, tick);
        dl_.rect(x, r.y + r.h - len, tw, len, tick);
      }
    }
    (void)n;
  }
  if (r.h > 36) draw_phrase_bands(info, r.x, r.y + r.h - (r.h >= 70 ? 17.0f : 4.0f), r.w, 3, t0 * 1000.0, t1 * 1000.0, r.h >= 70, th);
  // Cue point, hot cues (colour and name), memory cues.
  const auto marker_frame = [&](int kind, int index, double frame) {
    return cue_drag_.deck == di && cue_drag_.kind == kind && cue_drag_.index == index ? cue_drag_.frame : frame;
  };
  const float xc = x_of(marker_frame(3, 0, v.cue) / sr);
  dl_.triangle(xc - 5, r.y, xc + 5, r.y, xc, r.y + 8, th.text);
  const float tag_h = std::min(13.0f, r.h * 0.5f);
  for (int h = 0; h < kHotCues; ++h) {
    if (v.hot_cue[h] < 0) continue;
    const Color hc = info.hot_color[h] >= 0 ? rgb_of(info.hot_color[h]) : kHot[h];
    const double frame = marker_frame(1, h, v.hot_cue[h]);
    const float x = x_of(frame / sr);
    if (v.hot_cue_end[h] > v.hot_cue[h]) {
      const float xe = x_of((frame + (v.hot_cue_end[h] - v.hot_cue[h])) / sr);
      dl_.rect(x, r.y, xe - x, r.h, with_alpha(hc, 38));
      dl_.rect(xe, r.y, 1.5f, r.h, with_alpha(hc, 190));
    }
    dl_.rect(x, r.y, 1.5f, r.h, hc);
    float tw = 14;
    dl_.rect(x, r.y, tw, tag_h, hc);
    if (tag_h > 9) dl_.text(x + 7, r.y, std::string(1, static_cast<char>('1' + h)), 10, th.bg, Align::Center, 0, 1);
    if (!info.hot_label[h].empty() && tag_h > 9) {
      const std::string lab = skin_->fit(info.hot_label[h], 10, 1, 120);
      const float lw = dl_.text_width(lab, 10, 1) + 8;
      dl_.rect(x + tw, r.y, lw, tag_h, with_alpha(hc, 215));
      dl_.text(x + tw + 4, r.y, lab, 10, th.bg, Align::Left, 0, 1);
    }
  }
  for (std::size_t m = 0; m < info.mem.size(); ++m) {
    const MemCue& c = info.mem[m];
    const double frame = marker_frame(2, static_cast<int>(m), c.frame);
    const Color mc = c.color >= 0 ? rgb_of(c.color) : th.warn;
    const float x = x_of(frame / sr);
    if (x < r.x - 100 || x > r.x + r.w + 4) continue;
    dl_.rect(x, r.y, 1, r.h, with_alpha(mc, c.end > 0 ? 90 : 110));
    dl_.triangle(x - 5, r.y + r.h, x + 5, r.y + r.h, x, r.y + r.h - 9, mc);
    if (!c.label.empty() && r.h > 30) dl_.text(x + 6, r.y + r.h - 24, skin_->fit(c.label, 10, 1, 110), 10, mc, Align::Left, 0, 1);
  }
  draw_link_marks(info, r, sr, x_of, th);  // linked mix points and the vocal band
  dl_.pop_clip();
  dl_.rect(cx - 1, r.y, 2, r.h, rgba(255, 255, 255));  // playhead

  // Zoom buttons and the visible span.
  const auto small_button = [&](const Rect& b, const char* label) {
    dl_.rrect(b.x, b.y, b.w, b.h, 3, with_alpha(th.panel2, b.contains(in_.x, in_.y) ? 255 : 200));
    dl_.text(b.x + b.w / 2, b.y + 1, label, 12, th.text, Align::Center, 0, 1);
  };
  small_button(zout, "-");
  small_button(zin, "+");
  {  // the padlock: closed and in the accent colour while the scroll speed is locked
    small_button(zlock, "");
    const Color ink = locked ? th.accent : th.dim;
    const float bx = zlock.x + 5, by = zlock.y + 8;
    dl_.rrect(bx, by, 8, 6, 1, ink);
    dl_.rect(bx + 5.5f, by - 4, 1.5f, 4, ink);
    dl_.rect(bx + 1, by - 5, 6, 1.5f, ink);
    if (locked) dl_.rect(bx + 1, by - 4, 1.5f, 4, ink);  // unlocked, the shackle's left leg is missing: it hangs open
  }
  dl_.text(zlock.x - 6, r.y + 3, fmt("%.1f s", window), 10, th.dim, Align::Right);
  if (edit) dl_.text(r.x + 10, r.y + 3, T("grid.editing", {{"bpm", v.bpm}}), 10, th.warn, Align::Left, 0, 1);

  // Pointer: drag a cue marker (double-click names it); a paused deck is scrubbed by dragging the waveform.
  const auto pos_frame_at = [&](float x) {
    double f = (pos + static_cast<double>(x - cx) / pt_per_sec) * sr;
    f = std::clamp(f, 0.0, v.length);
    return v.quantize && !info.grid.empty() ? gridedit::nearest_beat(info.grid, f, sr) : f;
  };
  if (in_.pressed && inside && !on_button) {
    const CueHit hit = cue_hit_test(di, r, v, info, window, in_.x, in_.y);
    if (hit.kind != 0) {
      if (in_.clicks >= 2 && hit.kind == 1) open_cue_editor(di, hit.index, -1);
      else if (in_.clicks >= 2 && hit.kind == 2) open_cue_editor(di, -1, hit.index);
      else {
        cue_drag_ = {di, hit.kind, hit.index, hit.kind == 1 ? v.hot_cue[hit.index] : hit.kind == 2 ? info.mem[static_cast<std::size_t>(hit.index)].frame : v.cue, false};
        scrub_x0_ = in_.x;
      }
    } else if (!v.playing && !v.touching) {
      scrub_deck_ = di;
      scrub_x0_ = in_.x;
      scrub_pos0_ = v.position;
    }
  }
  if (cue_drag_.deck == di) {
    if (in_.down) {
      if (std::fabs(in_.x - scrub_x0_) > 3) cue_drag_.moved = true;
      if (cue_drag_.moved) cue_drag_.frame = pos_frame_at(in_.x);
    } else {
      if (cue_drag_.moved) {
        Command c;
        c.deck = static_cast<std::uint8_t>(di);
        if (cue_drag_.kind == 1) {
          c.op = Op::HotCueSetAt;
          c.i = cue_drag_.index;
          c.d = cue_drag_.frame;
          engine_->send(c);
        } else if (cue_drag_.kind == 3) {
          c.op = Op::CueSetAt;
          c.d = cue_drag_.frame;
          engine_->send(c);
        } else {
          int number = 0;  // the action counts memory cues, not loops
          for (int i = 0; i <= cue_drag_.index && i < static_cast<int>(info.mem.size()); ++i)
            if (info.mem[static_cast<std::size_t>(i)].end < 0) ++number;
          PrepArgs pa;
          pa.has_value = true;
          pa.value = cue_drag_.frame / sr;
          pa.slot = number;
          std::string error;
          prep(di, "cue.memory_move", pa, error);
        }
      }
      cue_drag_ = {};
    }
  }
  if (scrub_deck_ == di) {
    if (in_.down && !v.playing && cue_drag_.deck != di) {
      Command c;
      c.op = Op::Seek;
      c.deck = static_cast<std::uint8_t>(di);
      c.d = std::clamp(scrub_pos0_ - static_cast<double>(in_.x - scrub_x0_) / pt_per_sec * sr, 0.0, v.length);
      engine_->send(c);
    } else {
      scrub_deck_ = -1;
    }
  }
}

// The entries of the host's menu: what the top row of buttons offers, in its order. Language and skin each step to the
// next one, as their buttons do, and say which is active.
std::uint32_t App::host_menu(dh_menu_entry* out, std::uint32_t cap) {
  const auto target = [](const char* name, ui::Target::Type type) {
    ui::Target t;
    t.type = type;
    t.name = name;
    return t;
  };
  const auto flag = [&](const char* name) { return read_flag(target(name, ui::Target::Type::Info)); };
  std::vector<HostMenuEntry> e;
  const auto add = [&](const char* id, std::string title, bool separator = false) {
    e.push_back({id, std::move(title), read_flag(target(id, ui::Target::Type::Action)), separator});
  };
  add("settings", T("app.settings") + "\xE2\x80\xA6");
  add("learn", T("app.learn") + "\xE2\x80\xA6");
  if (flag("has_four")) add("layout", T("app.layout_toggle"), true);
  add("pad_mode", T("app.pad_mode"), !flag("has_four"));
  add("pads", T("app.pads") + "\xE2\x80\xA6");
  add("sampler", T("app.sampler"));
  add("autodj", T("autodj.title") + "\xE2\x80\xA6");
  e.back().checked = panel_ == Panel::AutoDj;
  {
    std::string rec;
    read_text(target("rec", ui::Target::Type::Action), rec);
    add("rec", rec.empty() ? T("app.rec") : rec, true);
  }
  add("export", T("app.export_usb") + "\xE2\x80\xA6");
  if (flag("has_import")) add("import", T("app.import_library") + "\xE2\x80\xA6");
  bool first = true;
  if (flag("multi_language")) {
    add("language", T("settings.language") + ": " + i18n_.language(), first);
    first = false;
  }
  if (flag("multi_skin")) add("skin", T("settings.skin") + ": " + skin_name_, first);
  for (HostMenuEntry& m : e)
    if (m.id == "language" || m.id == "skin" || m.id == "pad_mode") m.checked = false;
  host_menu_entries_ = std::move(e);
  const std::uint32_t n = static_cast<std::uint32_t>(host_menu_entries_.size());
  for (std::uint32_t i = 0; i < n && i < cap && out; ++i) {
    const HostMenuEntry& m = host_menu_entries_[i];
    out[i] = {m.id.c_str(), m.title.c_str(), m.checked, m.separator};
  }
  return n;
}

void App::host_menu_run(const std::string& id) {
  if (id == "autodj") {
    do_ui_action("ui.autodj", false, 0);
    return;
  }
  for (const char* known : {"settings", "learn", "layout", "pad_mode", "pads", "sampler", "rec", "export", "import", "language", "skin"}) {
    if (id != known) continue;
    ui::Target t;
    t.type = ui::Target::Type::Action;
    t.name = id;
    do_action(t);
    return;
  }
}

// The scrolling waveform's right-click menu.
std::vector<App::MenuItem> App::wave_menu_items(int deck) {
  std::vector<MenuItem> m;
  m.push_back({T("wave.menu_lock"), [this, deck] { set_wave_lock(!wave_lock_, deck); }, wave_lock_.load()});
  m.push_back({T("wave.menu_same_zoom"), [this, deck] {  // this deck's zoom on every deck, without locking
                 const double z = wave_zoom_[deck];
                 for (int i = 0; i < kMaxDecks; ++i) set_wave_zoom(i, z);
               }});
  m.push_back({T("wave.menu_reset"), [this, deck] { set_wave_zoom(deck, 6.0); }});
  return m;
}

void App::draw_overview(int di, const Rect& ov, const DeckView& v, const DeckInfo& info, Color base, const ui::Theme& th) {
  dl_.rect(ov.x, ov.y, ov.w, ov.h, rgba(12, 13, 16, 160));
  if (!v.loaded || info.overview.empty() || v.length <= 0) return;
  const float played = static_cast<float>(v.position / v.length) * ov.w;
  const float px = 1.0f / std::max(1.0f, dl_.scale()), half = ov.h / 2, mid = ov.y + half;
  const long cols = static_cast<long>(ov.w / px);
  const double per_col = static_cast<double>(info.overview.size()) / std::max(1L, cols);
  const auto dimmed = [&](const WaveInk& k) { return WaveInk{mix(k.edge, th.bg, 0.65f), mix(k.core, th.bg, 0.65f)}; };
  const WaveInk low_played = dimmed(kInkLow), mid_played = dimmed(kInkMid), high_played = dimmed(kInkHigh);
  dl_.rect(ov.x, mid - 0.5f, ov.w, 1.0f, base);  // a centre line in the deck's colour, also through silence
  for (long c = 0; c < cols; ++c) {
    const Bands b = bands_between(info.overview, static_cast<double>(c) * per_col, static_cast<double>(c + 1) * per_col);
    const float x = ov.x + static_cast<float>(c) * px;
    const bool done = x - ov.x < played;
    wave_column(dl_, x, mid, (half - px) * b.low, px, done ? low_played : kInkLow);
    wave_column(dl_, x, mid, (half - px) * kMidScale * b.mid, px, done ? mid_played : kInkMid);
    wave_column(dl_, x, mid, (half - px) * kHighScale * b.high, px, done ? high_played : kInkHigh);
  }
  const auto x_at = [&](double frame) { return ov.x + static_cast<float>(frame / v.length) * ov.w; };
  draw_phrase_bands(info, ov.x, ov.y, ov.w, std::min(4.0f, ov.h * 0.3f), 0, v.length / std::max(1u, info.audio ? info.audio->sample_rate : 1u) * 1000.0, false, th);
  if (info.has_vocals && v.sample_rate > 0) {  // the vocal band of the main waveform, along the top edge of the whole track
    const float bh = std::min(3.0f, ov.h * 0.25f);
    for (const VocalSpan& g : vocal_spans(info.vocals.regions, 0, v.length / v.sample_rate * 1000.0, ov.x, ov.w))
      dl_.rect(g.x0, ov.y, std::max(1.0f, g.x1 - g.x0), bh, with_alpha(rgba(120, 210, 255), 200));
  }
  if (v.loop_in >= 0 && v.loop_out > v.loop_in)
    dl_.rect(x_at(v.loop_in), ov.y, std::max(1.0f, x_at(v.loop_out) - x_at(v.loop_in)), ov.h, with_alpha(th.accent, v.loop_active ? 80 : 40));
  for (const MemCue& m : info.mem) {  // memory cues: a tick at the foot; saved loops: a band
    const Color mc = m.color >= 0 ? rgb_of(m.color) : th.warn;
    if (m.end > m.frame) dl_.rect(x_at(m.frame), ov.y + ov.h - 3, std::max(1.0f, x_at(m.end) - x_at(m.frame)), 3, with_alpha(mc, 170));
    else dl_.rect(x_at(m.frame) - 0.5f, ov.y + ov.h * 0.55f, 1.5f, ov.h * 0.45f, mc);
  }
  for (int h = 0; h < kHotCues; ++h) {
    if (v.hot_cue[h] < 0) continue;
    const Color hc = info.hot_color[h] >= 0 ? rgb_of(info.hot_color[h]) : kHot[h];
    if (v.hot_cue_end[h] > v.hot_cue[h]) dl_.rect(x_at(v.hot_cue[h]), ov.y, std::max(1.0f, x_at(v.hot_cue_end[h]) - x_at(v.hot_cue[h])), ov.h, with_alpha(hc, 60));
    dl_.rect(x_at(v.hot_cue[h]), ov.y, 2, ov.h, hc);
  }
  dl_.rect(ov.x + played - 1, ov.y - 1, 2, ov.h + 2, rgba(255, 255, 255));
  if (clicked(ov)) drag_deck_ = di;  // click or drag to seek
  if (drag_deck_ == di && in_.down) {
    Command c;
    c.op = Op::Seek;
    c.deck = static_cast<std::uint8_t>(di);
    c.d = std::clamp((in_.x - ov.x) / ov.w, 0.0f, 1.0f) * v.length;
    engine_->send(c);
  }
  if (!in_.down && drag_deck_ == di) drag_deck_ = -1;
}

// A wheel like a DJ controller's: a dimpled rim, which bends, around a matt plate, which scratches, with a double ring in
// the middle. `turn` is the platter's angle, 0 = mark at the top. The mark is ours: the real plate has none, and on
// glass it is the only way to see the wheel move.
void App::draw_platter(float cx, float cy, float rad, float turn, float played, bool playing, Color base) {
  const Color black = rgba(0, 0, 0), white = rgba(255, 255, 255), rim = rgba(38, 39, 41), plate = rgba(84, 86, 89);
  const float top = rad * kJogTop, mid = (rad + top) / 2 + 1, bevel = (rad - top) * 0.30f;
  dl_.circle(cx + 1, cy + 3, rad, with_alpha(black, 90));  // shadow on the body
  dl_.circle(cx, cy, rad, rgba(20, 20, 21));
  dl_.circle(cx, cy, rad - 1.5f, rim);
  dl_.arc(cx, cy, rad - 1.5f, kPi, 1.5f * kPi, 1.2f, with_alpha(white, 70));
  constexpr int kDimples = 20;
  for (int i = 0; i < kDimples; ++i) {  // long finger dimples, turning with the wheel
    const float a = turn + 2 * kPi * (static_cast<float>(i) + 0.5f) / kDimples, half = kPi / kDimples * 0.52f;
    dl_.arc(cx, cy, mid, a - half, a + half, (rad - top) * 0.46f, rgba(18, 18, 19));
    dl_.arc(cx, cy, mid - (rad - top) * 0.22f, a - half * 0.9f, a + half * 0.9f, 1.0f, with_alpha(white, 38));
  }
  dl_.circle(cx, cy, top + bevel * 0.5f, rgba(24, 25, 26));
  dl_.circle(cx, cy, top, mix(plate, white, 0.14f));
  dl_.circle(cx, cy, top - 1.5f, plate);
  for (int i = 1; i <= 6; ++i) dl_.circle(cx, cy, top * (1 - 0.11f * static_cast<float>(i)), mix(plate, white, 0.012f * static_cast<float>(i)));
  const float ring = top - std::max(3.0f, rad * 0.045f), line = std::max(2.0f, rad * 0.026f);  // how much of the track has played
  if (played > 0) dl_.arc(cx, cy, ring, -0.5f * kPi, -0.5f * kPi + 2 * kPi * played, line, base);
  const float a = turn - 0.5f * kPi, c = std::cos(a), s = std::sin(a);
  const float in = rad * 0.42f, out = ring - line * 1.6f, wide = std::max(2.5f, rad * 0.035f);
  dl_.line(cx + c * in, cy + s * in, cx + c * out, cy + s * out, wide, playing ? base : white);
  dl_.circle(cx, cy, rad * 0.37f, rgba(58, 59, 61));
  dl_.arc(cx, cy, rad * 0.335f, 0, 2 * kPi, std::max(2.0f, rad * 0.030f), rgba(214, 216, 218));
  for (int i = 0; i < 60; ++i) {  // the fine toothed ring around it
    const float t = 2 * kPi * static_cast<float>(i) / 60.0f;
    dl_.line(cx + std::cos(t) * rad * 0.375f, cy + std::sin(t) * rad * 0.375f, cx + std::cos(t) * rad * 0.395f, cy + std::sin(t) * rad * 0.395f, 1.0f, rgba(190, 192, 195));
  }
  dl_.circle(cx, cy, rad * 0.28f, rgba(66, 67, 70));
}

void App::draw_jog(int di, const Rect& r, const DeckView& v, Color base, const skin::Style& st, bool hardware) {
  const float cx = r.x + r.w / 2, cy = r.y + r.h / 2, rad = std::max(4.0f, std::min(r.w, r.h) / 2 - 3);
  const Color disc = (st.bg & 0xFF) ? ui::to_gfx(st.bg, st.opacity) : theme_.panel2;
  const double sec = v.loaded ? v.position / v.sample_rate : 0;
  if (hardware) {
    const float played = v.loaded && v.length > 0 ? static_cast<float>(std::clamp(v.position / v.length, 0.0, 1.0)) : 0.0f;
    draw_platter(cx, cy, rad, static_cast<float>(std::fmod(sec * 0.5556, 1.0) * 2 * kPi), played, v.playing, base);
  } else {
    dl_.circle(cx, cy, rad, disc);
    dl_.arc(cx, cy, rad - 1, 0, 2 * kPi, 2, (st.border & 0xFF) ? ui::to_gfx(st.border, st.opacity) : theme_.line);
    if (v.loaded && v.length > 0) {  // played part of the track as a ring
      const float frac = static_cast<float>(std::clamp(v.position / v.length, 0.0, 1.0));
      dl_.arc(cx, cy, rad - 5, -0.5f * kPi, -0.5f * kPi + 2 * kPi * frac, 4, with_alpha(base, 200));
    }
    {  // the cover from the file's tags fills the platter inside the ring
      const std::shared_ptr<const gfx::Image>& art = info_[di].art;
      if (jog_art_src_[di] != art) {
        if (jog_art_id_[di]) dl_.remove_image(jog_art_id_[di]);
        jog_art_id_[di] = art ? dl_.add_image(art->width, art->height, art->rgba) : 0;
        jog_art_src_[di] = art;
      }
    }
    if (jog_art_id_[di] && v.loaded && jog_art_mode_ != 0) {
      const float ra = rad - 9;
      const float turn = jog_art_mode_ == 2 ? static_cast<float>(std::fmod(sec * 0.5556, 1.0) * 2 * kPi) : 0.0f;  // with the platter, 33 1/3 rpm
      dl_.image(jog_art_id_[di], cx - ra, cy - ra, 2 * ra, 2 * ra, 0, 0, 1, 1, 0xFFFFFFFFu, turn);
      dl_.circle(cx, cy, rad * 0.07f, mix(disc, theme_.bg, 0.35f));  // spindle
    } else {
      dl_.circle(cx, cy, rad * 0.62f, mix(disc, theme_.bg, 0.35f));
    }
    if (v.color_fx > 0 && v.color_fx < 7 && rad >= 40) {  // the effect the filter knob drives, when it is not the plain filter
      static const char* const kNames[] = {"", "colorfx.noise", "colorfx.dub_echo", "colorfx.crush", "colorfx.pitch", "colorfx.space", "colorfx.sweep"};
      const std::string name = T(kNames[v.color_fx]);
      const float fs = 9, tw = dl_.text_width(name, fs, 1) + 10;
      dl_.rrect(cx - tw / 2, cy + rad * 0.42f, tw, fs * 1.25f + 4, 4, with_alpha(theme_.bg, 210));
      dl_.text(cx, cy + rad * 0.42f + 2, name, fs, theme_.accent, Align::Center, tw, 1);
    }
    const float ang = static_cast<float>(sec * 0.5556 * 2 * kPi) - 0.5f * kPi;  // 33 1/3 rpm
    dl_.line(cx + std::cos(ang) * rad * 0.2f, cy + std::sin(ang) * rad * 0.2f, cx + std::cos(ang) * rad * 0.6f, cy + std::sin(ang) * rad * 0.6f, 3, v.playing ? base : theme_.dim);
    if (v.loaded && v.at_cue) dl_.circle(cx, cy, 3, theme_.warn);
  }

  // Drag on the platter scratches while the deck is touched; the outer ring bends the pitch. The finger that took hold
  // of a wheel keeps it until it is lifted.
  JogHold& j = jog_[di];
  Command c;
  c.deck = static_cast<std::uint8_t>(di);
  for (int f = 0; f <= TouchGesture::kExtra && j.finger < 0 && v.loaded; ++f) {
    const ui::Input in = jog_input(f);
    const float dx = in.x - cx, dy = in.y - cy, dist = std::sqrt(dx * dx + dy * dy);
    if (!in.pressed || dist > rad) continue;
    j = {};
    j.finger = f;
    j.top = dist < rad * kJogTop;
    j.angle = std::atan2(dy, dx);
    j.at = now_;
    felt(Haptic::Tap);
    if (j.top) {
      c.op = Op::JogTouch;
      c.i = 1;
      engine_->send(c);
    }
  }
  if (j.finger < 0 && j.settle <= 0) return;
  const bool settling = j.finger < 0;
  const ui::Input in = settling ? ui::Input{} : jog_input(j.finger);
  if (in.down || in.released) {  // the frame it lifts in counts too: it may have moved since the last one
    const float pa = std::atan2(in.y - cy, in.x - cx);
    float da = pa - j.angle;
    if (da > kPi) da -= 2 * kPi;
    if (da < -kPi) da += 2 * kPi;
    j.angle = pa;
    const double dt = now_ - j.at;
    j.at = now_;
    if (const Haptic h = j.felt.move(da, dt); h != Haptic::None) felt(h);
    if (touch_) da = static_cast<float>(j.weight.move(da, dt));
    if (std::fabs(da) > 1e-5f) {
      c.op = Op::JogTurn;
      c.d = da / (2 * kPi);
      c.i = j.top ? 1 : 0;
      engine_->send(c);
    }
    if (in.down) return;
  }
  if (settling || (touch_ && j.top && !v.playing)) {  // a stopped deck: the platter arrives where the finger left it
    if (!settling) j.settle = now_ + JogWeight::kSettle;
    j.finger = -1;
    if (const double da = j.weight.move(0, now_ - j.at); std::fabs(da) > 1e-5) {
      c.op = Op::JogTurn;
      c.d = da / (2 * kPi);
      c.i = 1;
      engine_->send(c);
    }
    j.at = now_;
    return;
  }
  if (const double left = j.weight.let_go(); std::fabs(left) > 1e-5) {  // a playing deck goes on at once
    c.op = Op::JogTurn;
    c.d = left / (2 * kPi);
    c.i = j.top ? 1 : 0;
    engine_->send(c);
  }
  if (j.top) {
    c.op = Op::JogTouch;
    c.i = 0;
    engine_->send(c);
  }
  j.finger = -1;
}

void App::mark_used(const std::string& control) {
  if (control.empty()) return;
  std::lock_guard<std::mutex> lock(used_mutex_);
  used_[control] = std::chrono::steady_clock::now();
}

float App::used_glow(const std::string& control) {
  constexpr float kHold = 0.15f, kFade = 0.35f;  // seconds: full, then fading out
  std::lock_guard<std::mutex> lock(used_mutex_);
  const auto it = used_.find(control);
  if (it == used_.end()) return 0.0f;
  const float age = std::chrono::duration<float>(std::chrono::steady_clock::now() - it->second).count();
  if (age >= kHold + kFade) {
    used_.erase(it);
    return 0.0f;
  }
  return age <= kHold ? 1.0f : 1.0f - (age - kHold) / kFade;
}

float App::activity(const ui::Target& t) { return used_glow(t.name); }

void App::draw_pads(const ui::Target& t, const skin::ResolvedWidget& w, const Rect& r, const skin::Style& st) {
  int cols = 4, rows = 2;
  if (w.props.count("cols")) cols = std::clamp(std::atoi(w.props.at("cols").c_str()), 1, 8);
  if (w.props.count("rows")) rows = std::clamp(std::atoi(w.props.at("rows").c_str()), 1, 8);
  if (t.name == "sampler_pads") {
    draw_sampler_grid(r, cols, rows, in_);
    return;
  }
  const int di = t.deck;
  if (di < 0 || di >= kMaxDecks) return;
  pads_poll();
  const DeckView& v = views_[di];
  const DeckInfo& pinfo = info_[di];
  const std::string dn = "deck" + std::to_string(di + 1);
  const int mode = pad_mode_[di];  // 0 hot cue, 1 pad FX, 2 beat jump, 3 sampler; the controller's other modes show the hot cues
  const float radius = std::min(st.radius, 5.0f);

  const Rect& g = r;  // the mode and the set-up are in the top bar (app.pad_mode, app.pads)
  const float gap = 3, cw = (g.w - gap * static_cast<float>(cols + 1)) / static_cast<float>(cols),
              ch = (g.h - gap * static_cast<float>(rows + 1)) / static_cast<float>(rows);
  const int id_base = (di + 1) * 100;
  const int cap = std::min(cols * rows, kUserPads);  // a grid smaller than the 16 pads shows one bank of them; the skin's "pad_bank" button switches
  const int banks = (kUserPads + cap - 1) / cap;
  int bank = std::clamp(pad_bank_[di], 0, banks - 1);
  const bool shift = raw_.shift || pad_shift_[di];
  if (mode == 1 && banks == 2 && pad_shift_[di]) bank ^= 1;      // pad FX: SHIFT on the controller shows the pads it then plays
  if (mode == 3 && banks == 2 && (di & 1)) bank ^= 1;            // sampler: the right deck's pads are slots 9-16
  std::string names[kSamplerSlots];
  if (mode == 3) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (int i = 0; i < kSamplerSlots; ++i) names[i] = sampler_names_[i];
  }
  const Color deck_c = deck_color(di);
  for (int pos = 0; pos < cap && bank * cap + pos < kUserPads; ++pos) {
    const int k = bank * cap + pos;
    const Rect pr{g.x + gap + static_cast<float>(pos % cols) * (cw + gap), g.y + gap + static_cast<float>(pos / cols) * (ch + gap), cw, ch};
    const bool hover = pr.contains(in_.x, in_.y);
    if (hover && in_.context) {  // right-click: what this pad's cue, sample or the deck offers
      if (mode == 3) {
        std::vector<MenuItem> items;
        items.push_back({T("menu.sample", {{"n", k + 1}}), nullptr});
        items.push_back({T("menu.sample_load"), [this, k] { load_sample_from_selection(k); }});
        if (samplers_[k].loaded) items.push_back({T("menu.sample_clear"), [this, k] { clear_sample(k); }});
        open_menu(std::move(items));
      } else if (mode == 0 || mode > 3) {
        hotcue_menu(di, std::clamp(pad_cfg_.hotcue[k], 0, kHotCues - 1));
      } else {
        deck_menu(di);
      }
    }
    const float fs = std::min(12.0f, std::max(8.0f, pr.h * 0.5f));
    bool set = false;       // drawn filled
    Color fill = mix(theme_.panel2, rgba(255, 255, 255), 0.07f);
    std::string pad_text, glow;
    float progress = -1;
    if (mode == 1) {
      const EffectInfo* info = effect_info(static_cast<EffectKind>(pad_cfg_.fx[k]));
      pad_text = info ? fx_name(*info) : std::to_string(k + 1);
      set = pad_fx_held_ == id_base + k;
      fill = set ? deck_c : mix(theme_.panel2, deck_c, 0.3f);
    } else if (mode == 2) {
      const float beats = pad_cfg_.jump[k] * pad_jump_scale(pad_jump_page_);
      pad_text = (beats < 0 ? "-" : "+") + beats_text(beats);
      fill = mix(theme_.panel2, deck_c, beats < 0 ? 0.2f : 0.38f);
      glow = dn + ".beatjump";
    } else if (mode == 3) {
      const SamplerView& sv = samplers_[k];
      pad_text = sv.loaded && !names[k].empty() ? names[k] : std::to_string(k + 1);
      set = sv.playing;
      fill = sv.playing ? theme_.accent : sv.loaded ? mix(theme_.panel2, theme_.accent, 0.3f) : fill;
      if (sv.loaded && sv.length > 0) progress = static_cast<float>(std::clamp(sv.position / sv.length, 0.0, 1.0));
      glow = "sampler." + std::to_string(k + 1) + ".trigger";
    } else {
      const int slot = std::clamp(pad_cfg_.hotcue[k], 0, kHotCues - 1);
      set = v.hot_cue[slot] >= 0;
      const Color slot_color = pinfo.hot_color[slot] >= 0 ? rgb_of(pinfo.hot_color[slot]) : kHot[slot];
      if (set) fill = slot_color;
      pad_text = set && !pinfo.hot_label[slot].empty() ? std::to_string(slot + 1) + " " + pinfo.hot_label[slot] : std::to_string(slot + 1);
      glow = dn + ".hotcue." + std::to_string(slot + 1);
    }
    if (hover) fill = mix(fill, rgba(255, 255, 255), 0.18f);
    const auto look = w.props.find("mode");
    const bool keys = look != w.props.end() && look->second == "hardware";
    if (keys) {  // one lamp colour, the skin's: bright when the pad has something on it, dim when not
      const Color lamp = ui::to_gfx(st.fg, 1), key = rgba(30, 31, 33);
      const bool used = set || mode == 1 || mode == 2 || (mode == 3 && samplers_[k].loaded);
      const bool down = set && mode >= 1 && mode <= 3;
      dl_.rrect(pr.x, pr.y, pr.w, pr.h, radius, rgba(18, 18, 19));
      dl_.rrect(pr.x + 2, pr.y + 2, pr.w - 4, pr.h - 4, radius, used ? lamp : mix(lamp, key, 0.55f));
      dl_.rrect(pr.x + 4, pr.y + 4, pr.w - 8, pr.h - 8, std::max(1.0f, radius - 2), down ? lamp : mix(key, lamp, used ? 0.14f : 0.0f));
    } else {
      dl_.rrect(pr.x, pr.y, pr.w, pr.h, radius, fill);
    }
    if (const float lit = glow.empty() ? 0.0f : used_glow(glow); lit > 0.01f)
      dl_.rrect_outline(pr.x - 1, pr.y - 1, pr.w + 2, pr.h + 2, radius + 1, mix(fill, rgba(255, 255, 255), lit), 2.0f);
    // A tiny key shows its number rather than the first letter of its name.
    if (keys && mode == 0 && pr.w < 50 && dl_.text_width(pad_text, fs, 1) > pr.w - 4) pad_text = pad_text.substr(0, pad_text.find(' '));
    const bool dark_text = set && (!keys || (mode != 0 && mode <= 3));
    dl_.text(pr.x + pr.w / 2, pr.y + (pr.h - fs * 1.25f) / 2, skin_->fit(pad_text, fs, 1, pr.w - 4), fs,
             dark_text ? theme_.bg : (mode == 0 || mode > 3) && !(keys && set) ? theme_.dim : theme_.text, Align::Center, pr.w - 4, 1);
    if (progress >= 0) dl_.rect(pr.x + 2, pr.bottom() - 3, (pr.w - 4) * progress, 2, theme_.text);
    for (std::size_t s = 0; touch_ && !overlay_open() && s < extra_pad_.size(); ++s) {  // further fingers
      const auto& e = gesture_.extra()[s];
      if (e.id < 0 || !e.in.pressed || !pr.contains(e.in.x, e.in.y)) continue;
      felt(Haptic::Pad);
      std::string error;
      if (mode == 2) {
        apply_control(*engine_, dn + ".beatjump", true, static_cast<double>(pad_cfg_.jump[k] * pad_jump_scale(pad_jump_page_)), error);
      } else if (mode == 3) {
        if (samplers_[k].loaded) apply_control(*engine_, "sampler." + std::to_string(k + 1) + ".trigger", false, 0, error);
      } else if (mode != 1 && set) {  // pad FX is one effect per deck: only the first finger plays it
        const int slot = std::clamp(pad_cfg_.hotcue[k], 0, kHotCues - 1);
        apply_control(*engine_, dn + ".hotcue." + std::to_string(slot + 1), true, 1, error);
        extra_pad_[s] = id_base + 10 + slot;
      }
    }
    if (!clicked(pr)) continue;
    felt(Haptic::Pad);
    std::string error;
    if (mode == 1) {
      pad_fx(di, k, true);
      pad_fx_held_ = id_base + k;
    } else if (mode == 2) {
      apply_control(*engine_, dn + ".beatjump", true, static_cast<double>(pad_cfg_.jump[k] * pad_jump_scale(pad_jump_page_)), error);
    } else if (mode == 3) {
      const SamplerView& sv = samplers_[k];
      const std::string base = "sampler." + std::to_string(k + 1) + ".";
      if (shift && !sv.loaded) load_sample_from_selection(k);              // SHIFT + an empty pad: the selected track
      else if (shift && sv.loop) apply_control(*engine_, base + "stop", false, 0, error);  // SHIFT stops a loop; a one-shot plays on
      else if (!shift && sv.loaded) apply_control(*engine_, base + "trigger", false, 0, error);
    } else {
      const int slot = std::clamp(pad_cfg_.hotcue[k], 0, kHotCues - 1);
      if (v.hot_cue[slot] >= 0 && raw_.shift) {  // shift-click on a set pad: name, colour, loop
        open_cue_editor(di, slot, -1);
      } else {
        apply_control(*engine_, dn + ".hotcue." + std::to_string(slot + 1), true, 1, error);
        held_ = id_base + 10 + slot;
      }
    }
  }
  if (in_.released && held_ / 100 == di + 1 && held_ % 100 >= 10 && held_ % 100 < 30) {
    std::string error;
    apply_control(*engine_, dn + ".hotcue." + std::to_string(held_ % 100 - 10 + 1), true, 0, error);
    held_ = 0;
  }
  for (std::size_t s = 0; s < extra_pad_.size(); ++s) {
    const int h = extra_pad_[s];
    if (h / 100 != di + 1 || (gesture_.extra()[s].id >= 0 && gesture_.extra()[s].in.down)) continue;
    std::string error;
    apply_control(*engine_, "deck" + std::to_string(di + 1) + ".hotcue." + std::to_string(h % 100 - 10 + 1), true, 0, error);
    extra_pad_[s] = 0;
  }
  if (pad_fx_held_ / 100 == di + 1 && !in_.down) {  // the held pad FX pad was let go
    pad_fx(di, pad_fx_held_ % 100, false);
    pad_fx_held_ = 0;
  }
}

void App::draw_tree(const Rect& r, const ui::Theme& th) {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  const float row_h = 22;
  const Rect tree = r;
  const float content = static_cast<float>(tree_.size()) * row_h + 12;
  if (tree.contains(in_.x, in_.y)) tree_scroll_ -= in_.scroll;
  tree_scroll_ = std::clamp(tree_scroll_, 0.0f, std::max(0.0f, content - tree.h));
  dl_.push_clip(tree.x, tree.y, tree.w, tree.h);
  float y = tree.y + 6 - tree_scroll_;
  for (int i = 0; i < static_cast<int>(tree_.size()); ++i) {
    const TreeItem& item = tree_[static_cast<std::size_t>(i)];
    const Rect row{tree.x, y, tree.w, row_h};
    y += row_h;
    if (row.y + row.h < tree.y || row.y > tree.y + tree.h) continue;
    const bool pickable = item.kind == TreeItem::Playlist || item.kind == TreeItem::Folder || item.kind == TreeItem::Smart;
    if (in_.context && row.contains(in_.x, in_.y) && tree.contains(in_.x, in_.y)) {  // right-click: its menu, on the row as the selected one
      if (pickable && static_cast<int>(i) != tree_sel_) {
        tree_sel_ = static_cast<int>(i);
        apply_tree_selection();
      }
      tree_menu(static_cast<int>(i));
    }
    if (i == tree_sel_) dl_.rect(row.x, row.y, row.w, row.h, with_alpha(th.accent, focus_tree_ ? 150 : 70));
    else if (pickable && tree_multi_.count({static_cast<int>(item.kind), item.id})) dl_.rect(row.x, row.y, row.w, row.h, with_alpha(th.accent, 50));
    const bool drop_here = rdrag_.active && item.kind == TreeItem::Playlist && row.contains(in_.x, in_.y) && tree.contains(in_.x, in_.y);
    if (drop_here) {  // tracks dragged from the browser: the playlist under the pointer takes them on release
      dl_.rect(row.x, row.y, row.w, row.h, with_alpha(th.good, 80));
      dl_.rrect_outline(row.x + 1, row.y + 1, row.w - 2, row.h - 2, 3, th.good, 1.5f);
      if (!in_.down) {
        drop_rows_on_playlist(item.id);
        rdrag_ = {};
      }
    }
    const bool container = item.kind == TreeItem::Folder || item.kind == TreeItem::HistoryHeader || item.kind == TreeItem::DiskHeader;
    const float indent = 10 + 14.0f * static_cast<float>(item.depth) + (item.kind == TreeItem::Collection ? 0 : 6);
    const float ty = row.y + (row_h - 15) / 2;
    if (rename_id_ != 0 && item.id == rename_id_ && (item.kind == TreeItem::Playlist || item.kind == TreeItem::Folder)) {
      dl_.rect(row.x + indent - 4, row.y + 2, tree.w - indent - 4, row.h - 4, rgba(10, 11, 14));
      dl_.outline(row.x + indent - 4, row.y + 2, tree.w - indent - 4, row.h - 4, th.accent);
      dl_.text(row.x + indent, ty, rename_buf_ + "|", 12, th.text, Align::Left, tree.w - indent - 12);
    } else {
      if (item.kind == TreeItem::Smart) {  // a funnel: this list is a saved filter
        dl_.triangle(row.x + 6, ty + 3, row.x + 15, ty + 3, row.x + 10.5f, ty + 9, th.accent);
        dl_.rect(row.x + 9.5f, ty + 9, 2, 4, th.accent);
      }
      dl_.text(row.x + indent, ty, skin_->fit(item.name, 12, item.kind == TreeItem::Collection || container ? 1 : 0, tree.w - indent - 44), 12,
               container ? th.dim : th.text, Align::Left, tree.w - indent - 44, item.kind == TreeItem::Collection || container ? 1 : 0);
      if (!container) dl_.text(row.x + tree.w - 10, ty + 1, std::to_string(item.count), 10, th.dim, Align::Right);
      if (item.kind == TreeItem::Playlist && remote_lists_.count(item.id)) {  // holds a file that is not on this computer
        draw_remote_mark(row.x + tree.w - 52, ty, th.accent);
        tip({row.x + tree.w - 56, row.y, 18, row.h}, T("local.tip_list"));
      }
      if (item.watched) dl_.circle(row.x + indent - 7, row.y + row_h / 2, 2.5f, th.good);  // a watched music folder
    }
    // "+" on the Folders row: watch a music folder (the dialog opens after the tree is drawn, outside the browse lock).
    const Rect plus{row.x + tree.w - 26, row.y, 22, row_h};
    const bool add_folder = item.kind == TreeItem::DiskHeader && platform_.choose_folder != nullptr;
    if (add_folder) dl_.text(plus.x + plus.w / 2, ty - 1, "+", 14, plus.contains(in_.x, in_.y) ? th.text : th.dim, Align::Center);
    if (add_folder && clicked(plus) && tree.contains(in_.x, in_.y)) {
      add_folder_pending_ = "+";
    } else if (clicked(row) && tree.contains(in_.x, in_.y)) {
      if (rename_id_ != 0 && item.id != rename_id_) commit_rename();
      // Shift-click selects the range from the last plain click, command / control-click adds or takes away one; only
      // playlists, folders and smart playlists can be selected together. The track table shows the one clicked last.
      const bool cmd = (mods_ & (DH_MOD_COMMAND | DH_MOD_CONTROL)) != 0;
      const auto key_of = [&](int k) { return std::make_pair(static_cast<int>(tree_[static_cast<std::size_t>(k)].kind), tree_[static_cast<std::size_t>(k)].id); };
      const auto pickable_at = [&](int k) {
        const TreeItem::Kind kind = tree_[static_cast<std::size_t>(k)].kind;
        return kind == TreeItem::Playlist || kind == TreeItem::Folder || kind == TreeItem::Smart;
      };
      const bool had_anchor = tree_anchor_ >= 0 && tree_anchor_ < static_cast<int>(tree_.size());
      if (pickable && in_.shift && had_anchor) {
        tree_multi_.clear();
        for (int k = std::min(tree_anchor_, i); k <= std::max(tree_anchor_, i); ++k)
          if (pickable_at(k)) tree_multi_.insert(key_of(k));
      } else if (pickable && cmd) {
        if (tree_multi_.empty() && tree_sel_ >= 0 && tree_sel_ < static_cast<int>(tree_.size()) && pickable_at(tree_sel_)) tree_multi_.insert(key_of(tree_sel_));
        if (!tree_multi_.erase(key_of(i))) tree_multi_.insert(key_of(i));
        tree_anchor_ = i;
      } else {
        tree_multi_.clear();
        tree_anchor_ = i;
      }
      const bool taken_away = pickable && cmd && tree_multi_.count(key_of(i)) == 0;  // un-selected: keep showing what was shown
      if (taken_away && i == tree_sel_) {  // the one being shown was taken away: show another of the selection
        for (int k = 0; k < static_cast<int>(tree_.size()); ++k)
          if (pickable_at(k) && tree_multi_.count(key_of(k))) {
            tree_sel_ = k;
            break;
          }
      } else if (!taken_away) {
        tree_sel_ = i;
      }
      focus_tree_ = false;
      {
        auto keep = std::move(tree_multi_);  // apply_tree_selection() drops the multi-selection (keyboard moves want that)
        if (!taken_away || tree_sel_ != i) apply_tree_selection();
        tree_multi_ = std::move(keep);
        confirm_delete_ = 0;
      }
      if (in_.shift || cmd) {
        // no rename or editor on a selecting click
      } else if (in_.clicks >= 2 && item.kind == TreeItem::Smart) {
        open_smart_editor(item.id);
      } else if (in_.clicks >= 2 && (item.kind == TreeItem::Playlist || item.kind == TreeItem::Folder)) {
        rename_id_ = item.id;
        rename_buf_ = item.name;
        rename_fresh_ = true;
      }
    }
  }
  dl_.pop_clip();
}

}  // namespace deckhand
