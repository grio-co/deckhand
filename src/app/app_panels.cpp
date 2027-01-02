// Overlay panels drawn by the application, styled from the active skin's tokens (ui::Theme): settings,
// sampler, MIDI learn, track details, relink, USB export destinations and the add-to-playlist menu.
// They take the raw pointer (ov_) because the main UI is blocked while one is open.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "app_impl.hpp"
#include "deckhand/app/sync_settings.hpp"
#include "deckhand/services/track_analysis.hpp"
#include "deckhand/audio/plugin_host.hpp"

#include <cctype>
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <cstdlib>
#include <cstring>

namespace deckhand {

namespace {
constexpr std::uint32_t kPeriods[] = {64, 128, 256, 512, 1024, 2048};

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  std::size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  return s.substr(a);
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}
}  // namespace

// ---- small widgets ----------------------------------------------------------------------------------------
bool App::ui_button(const Rect& r, const std::string& label, bool lit, Color lit_color) {
  const ui::Theme& th = theme_;
  const bool hover = r.contains(ov_.x, ov_.y);
  const Color fill = lit ? (lit_color ? lit_color : th.accent) : (hover ? mix(th.panel2, rgba(255, 255, 255), 0.12f) : th.panel2);
  dl_.rrect(r.x, r.y, r.w, r.h, 4, fill);
  dl_.rrect_outline(r.x, r.y, r.w, r.h, 4, lit ? fill : th.line, 1);
  const std::string t = skin_->fit(label, 12, 1, r.w - 10);
  dl_.text(r.x + r.w / 2, r.y + (r.h - dl_.text_height(t, 12, 1)) / 2, t, 12, lit ? th.bg : th.text, Align::Center, r.w - 6, 1);
  if (ov_.pressed && hover) felt(Haptic::Tap);
  return ov_.pressed && hover;
}

bool App::ui_toggle(const Rect& r, const std::string& label, bool on) {
  const ui::Theme& th = theme_;
  const Rect pill{r.x, r.y + (r.h - 16) / 2, 30, 16};
  dl_.rrect(pill.x, pill.y, pill.w, pill.h, 8, on ? th.accent : th.panel2);
  dl_.rrect_outline(pill.x, pill.y, pill.w, pill.h, 8, th.line, 1);
  dl_.circle(pill.x + (on ? 22.0f : 8.0f), pill.y + 8, 6, on ? th.bg : th.dim);
  const std::string t = skin_->fit(label, 12, 0, r.w - 40);
  dl_.text(r.x + 40, r.y + (r.h - dl_.text_height(t, 12, 0)) / 2, t, 12, th.text, Align::Left, r.w - 40);
  const bool hit = ov_.pressed && r.contains(ov_.x, ov_.y);
  if (hit) felt(Haptic::Tap);
  return hit;
}

void App::ui_field(const Rect& r, Field& f, const std::string& hint) {
  const ui::Theme& th = theme_;
  if (ov_.pressed) {
    if (r.contains(ov_.x, ov_.y)) focus_ = &f;
    else if (focus_ == &f) focus_ = nullptr;
  }
  const bool focus = focus_ == &f;
  dl_.rrect(r.x, r.y, r.w, r.h, 4, rgba(10, 11, 14));
  dl_.rrect_outline(r.x, r.y, r.w, r.h, 4, focus ? th.accent : th.line, 1);
  std::string value = f.text;
  if (f.secret) {  // one dot per character (UTF-8 continuation bytes do not count)
    value.clear();
    for (const char c : f.text)
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) value += "\xE2\x80\xA2";
  }
  const std::string shown = f.text.empty() && !focus ? hint : value + (focus ? "|" : "");
  const std::string t = skin_->fit(shown, 12, 0, r.w - 14);
  if (!t.empty()) dl_.text(r.x + 7, r.y + (r.h - dl_.text_height(t, 12, 0)) / 2, t, 12, f.text.empty() && !focus ? th.dim : th.text, Align::Left, r.w - 14);
}

void App::ui_heading(float x, float y, const std::string& s) { dl_.text(x, y, s, 11, theme_.accent, Align::Left, 0, 1); }

bool App::field_key(dh_key key) {
  if (!focus_) return false;
  if (key == DH_KEY_BACKSPACE) utf8_pop(focus_->text);
  else if (key == DH_KEY_ENTER || key == DH_KEY_ESCAPE || key == DH_KEY_TAB) focus_ = nullptr;
  return true;
}

// ---- panel management ----------------------------------------------------------------------------------------
void App::close_panel() {
  if (panel_ == Panel::Confirm) {  // dismissed: the same as declining, without going back to what was open
    confirm_return_ = Panel::None;
    panel_ = Panel::None;
    focus_ = nullptr;
    confirm_.cancel();
    return;
  }
  if (panel_ == Panel::Settings) commit_settings();
  if (panel_ == Panel::Learn) hub_->learn_cancel();
  if (panel_ == Panel::Shortcuts) {
    keys_ui_.capture_control.clear();
    keys_ui_.have_pending = false;
    keys_ui_.confirm_reset = false;
  }
  panel_ = Panel::None;
  focus_ = nullptr;
}

bool App::choose_folder(const std::string& title, std::string& out) {
  if (!platform_.choose_folder) return false;
  std::vector<char> buf(4096, 0);
  const bool ok = platform_.choose_folder(platform_.user, title.c_str(), buf.data(), static_cast<std::uint32_t>(buf.size()));
  raw_.down = ov_.down = false;  // a modal dialog swallows the pointer release
  raw_.pressed = ov_.pressed = false;
  if (!ok || buf[0] == 0) return false;
  buf.back() = 0;
  out = buf.data();
  return true;
}

void App::begin_export_menu() {
  sv_["export.stems"] = lib_->setting("export.stems", "0");
  sv_["export.stems_inline"] = lib_->setting("export.stems_inline", "0");
  export_targets_.clear();
  export_other_ = platform_.choose_folder != nullptr;
  bool listed = false;
  if (platform_.list_export_targets) {  // the shell knows its platform's removable drives
    std::vector<char> buf(16384, 0);
    if (platform_.list_export_targets(platform_.user, buf.data(), static_cast<std::uint32_t>(buf.size()))) {
      listed = true;
      buf.back() = 0;
      std::string all = buf.data();
      std::size_t at = 0;
      while (at <= all.size()) {
        std::size_t nl = all.find('\n', at);
        if (nl == std::string::npos) nl = all.size();
        const std::string line = trim(all.substr(at, nl - at));
        if (!line.empty()) export_targets_.push_back(line);
        at = nl + 1;
      }
    }
  }
  if (!listed) {
    std::error_code ec;
#if defined(__APPLE__)
    const char* mounts[] = {"/Volumes"};
#else
    const char* mounts[] = {"/media", "/run/media", "/mnt"};
#endif
    for (const char* m : mounts) {
      for (std::filesystem::directory_iterator it(m, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_symlink(ec) || !it->is_directory(ec)) continue;  // the boot volume appears as a link
#if !defined(_WIN32)
        if (::access(it->path().c_str(), W_OK) != 0) continue;  // read-only volumes (recovery, disk images) cannot take an export
#endif
        export_targets_.push_back(it->path().string());
      }
    }
  }
#if defined(_WIN32)
  if (const char* home = std::getenv("USERPROFILE")) export_targets_.push_back(std::string(home) + "\\Music\\DeckHand USB Export");
#elif defined(__APPLE__) && TARGET_OS_IPHONE  // only Documents shows in the Files app
  if (const char* home = std::getenv("HOME")) export_targets_.push_back(std::string(home) + "/Documents/DeckHand USB Export");
#else
  if (const char* home = std::getenv("HOME")) export_targets_.push_back(std::string(home) + "/Music/DeckHand USB Export");
#endif
}

void App::open_panel(Panel p) {
  if (panel_ == Panel::Settings && p != Panel::Settings) commit_settings();
  panel_anchor_valid_ = false;
  if (cur_win_ && cur_win_->view && cur_win_->st.have_pos) {  // a pop-up hangs from the control that opened it
    const skin::Rect r = cur_win_->view->last_press_rect();
    const float k = win_eff_scale(*cur_win_) / std::max(0.1f, cur_win_->backing);
    panel_anchor_x_ = cur_win_->st.x + r.x * k;
    panel_anchor_y_ = cur_win_->st.y + r.bottom() * k + 2;
    panel_anchor_valid_ = true;
  }
  panel_ = p;
  panel_fresh_ = true;
  panel_scroll_ = 0;
  focus_ = nullptr;
  last_focus_ = nullptr;
  confirm_remove_ = false;
  switch (p) {
    case Panel::AutoDj: autodj_refresh_advisers(); break;
    case Panel::Settings: {
      ai_ui_.loaded = false;
      output_devices_ = engine_->devices();
      input_devices_ = engine_->input_devices();
      for (const auto& kv : std::vector<std::pair<const char*, const char*>>{{"api.enabled", "1"}, {"api.port", "7373"}, {"stream.files", "0"},
                                                                          {"stream.overlay", "0"}, {"obs.enabled", "0"}, {"preview.master", "0"}, {"stems.auto_attach", "1"}, {"stems.auto_separate", "0"}, {"library.analyse_on_add", "1"}, {"grid.tempo_mode", "auto"}, {"grid.dynamic_percent", "15"}, {"cue.suggest_order", "position"}, {"audio.track_storage", "memory"}, {"keysync.mode", "0"}, {"keysync.fine", "0"}, {"browser.key_musical", "0"}, {"ui.show_phrases", "1"}, {"obs.host", "127.0.0.1"},
                                                                          {"obs.port", "4455"}, {"obs.text_source", ""}, {"sync.folder", ""}, {"sync.mix_links", "1"}, {"sync.analysis", "0"},
                                                                          {"sync.audio_playlists", ""}, {"sync.music_folder", ""}, {"sync.audio_budget_mb", "0"}, {"sync.audio_import_budget_mb", "0"}, {"sync.audio_cleanup_days", "30"},
                                                                          {"sync.allow_unencrypted_audio", "0"}, {"local.mode", "copy"}, {"local.auto", "0"}, {"local.folder", ""}, {"load_cue_mode", "first_downbeat"}})
        sv_[kv.first] = lib_->setting(kv.first, kv.second);
      sv_["sync.device_name"] = lib_->setting("sync.device_name", host_name());
      f_sync_folder_.text = sv_["sync.folder"];
      f_sync_name_.text = sv_["sync.device_name"];
      sv_["sync.password"] = lib_->setting("sync.password");
      f_sync_pass_.text = sv_["sync.password"];
      f_sync_pass_.secret = true;
      f_sync_music_.text = sv_["sync.music_folder"];
      f_sync_budget_.text = sv_["sync.audio_budget_mb"];
      f_sync_import_.text = sv_["sync.audio_import_budget_mb"];
      f_sync_cleanup_.text = std::to_string(audio_cleanup_days(sv_["sync.audio_cleanup_days"]));
      post_kind(Job::SyncInfo);  // devices and last sync, read on the loader thread
      f_port_.text = sv_["api.port"];
      f_obs_host_.text = sv_["obs.host"];
      f_obs_port_.text = sv_["obs.port"];
      f_obs_source_.text = sv_["obs.text_source"];
      break;
    }
    case Panel::Export: begin_export_menu(); break;
    case Panel::Tools: tools_reload(); break;
    case Panel::Controller: controller_reload(); break;
    case Panel::Suggest:
      next_set_ = next_settings(*lib_);
      next_dirty_ = true;
      next_sel_ = 0;
      panel_scroll_ = 0;
      break;
    case Panel::PrepMode: prep_note_.clear(); break;
    case Panel::Shortcuts:
      keys_ui_ = KeysUi();
      key_release_all();
      break;
    case Panel::Learn: {
      learn_list_.clear();
      learn_action_.clear();
      learn_line_.clear();
      learn_note_.clear();
      learn_saved_ = false;
      f_search_learn_.text.clear();
      hub_->learn_cancel();
      learn_label_.clear();
      const auto group_name = [&](const std::string& g) {
        const auto number = [&](const char* prefix) { return std::atoi(g.c_str() + std::strlen(prefix)); };
        if (g.compare(0, 5, "Deck ") == 0) return T("learn.group_deck", {{"n", number("Deck ")}});
        if (g.compare(0, 12, "Effect unit ") == 0) return T("learn.group_fx", {{"n", number("Effect unit ")}});
        if (g == "Mixer") return T("learn.group_mixer");
        if (g == "Master effect") return T("learn.group_master_fx");
        if (g == "Sampler") return T("learn.group_sampler");
        if (g == "Key") return T("learn.group_key");
        if (g == "Stems") return T("learn.group_stems");
        return g;
      };
      for (const LearnChoice& c : learn_choices(kUiDecks)) {
        const std::string group = group_name(c.group);
        learn_list_.push_back({group + " \xE2\x80\xBA " + c.label, c.action, group});
      }
      break;
    }
    case Panel::Tags:
    case Panel::Relink: {
      tags_links_stale_ = true;
      const auto row = lib_->track(edit_track_);
      if (!row) {
        panel_ = Panel::None;
        break;
      }
      f_title_.text = row->title;
      f_artist_.text = row->artist;
      f_key_.text = row->key;
      f_album_.text = row->album;
      f_genre_.text = row->genre;
      f_comment_.text = row->comment;
      tag_color_ = row->color;
      tag_rating_ = row->rating;
      tag_path_ = row->path;
      if (p == Panel::Relink) {
        relink_old_ = std::filesystem::path(row->path).parent_path().string();
        f_relink_.text.clear();
        f_relink_old_.text = relink_old_;
      }
      break;
    }
    default: break;
  }
}

void App::commit_settings() {
  const auto numeric = [&](const char* key, Field& f) {
    const int n = std::atoi(trim(f.text).c_str());
    if (n < 1 || n > 65535) {
      f.text = sv_[key];
      return;
    }
    const std::string v = std::to_string(n);
    f.text = v;
    if (v != sv_[key]) {
      save_setting(key, v);
      sv_[key] = v;
    }
  };
  const auto text = [&](const char* key, Field& f, bool allow_empty) {
    const std::string v = trim(f.text);
    if (v.empty() && !allow_empty) {
      f.text = sv_[key];
      return;
    }
    if (v != sv_[key]) {
      save_setting(key, v);
      sv_[key] = v;
    }
  };
  commit_ai_fields();
  numeric("api.port", f_port_);
  numeric("obs.port", f_obs_port_);
  text("obs.host", f_obs_host_, false);
  text("obs.text_source", f_obs_source_, true);
  const auto mib = [&](const char* key, Field& f) {  // a whole number of MiB, 0 = no limit
    std::string digits;
    for (const char c : trim(f.text))
      if (c >= '0' && c <= '9' && digits.size() < 9) digits += c;
    if (digits.empty()) digits = "0";
    digits = std::to_string(std::atoll(digits.c_str()));
    f.text = digits;
    if (digits != sv_[key]) {
      save_setting(key, digits);
      sv_[key] = digits;
    }
  };
  text("sync.music_folder", f_sync_music_, true);
  mib("sync.audio_budget_mb", f_sync_budget_);
  mib("sync.audio_import_budget_mb", f_sync_import_);
  {  // days before unused stored audio is removed: a whole number, 0 = at once, negative = never
    std::string digits;
    const std::string t = trim(f_sync_cleanup_.text);
    for (std::size_t i = 0; i < t.size() && digits.size() < 6; ++i)
      if ((t[i] >= '0' && t[i] <= '9') || (i == 0 && t[i] == '-')) digits += t[i];
    const std::string days = std::to_string(audio_cleanup_days(digits.empty() || digits == "-" ? "30" : digits));
    f_sync_cleanup_.text = days;
    if (days != sv_["sync.audio_cleanup_days"]) {
      save_setting("sync.audio_cleanup_days", days);
      sv_["sync.audio_cleanup_days"] = days;
    }
  }
  const std::string old_folder = sv_["sync.folder"];
  text("sync.folder", f_sync_folder_, true);
  text("sync.device_name", f_sync_name_, false);
  text("sync.password", f_sync_pass_, true);
  if (sv_["sync.folder"] != old_folder) post_kind(Job::SyncInfo);
}

// Natural size and title of the open panel inside a w x h window (the panels shrink to fit small windows).
Rect App::panel_size(float w, float h, std::string& title) {
  Rect m;
  switch (panel_) {
    case Panel::Settings: m = {0, 0, std::min(640.0f, w - 24), std::min(600.0f, h - 24)}; title = T("settings.title"); break;
    case Panel::Sampler: m = {0, 0, std::min(640.0f, w - 24), std::min(640.0f, h - 24)}; title = T("sampler.title"); break;
    case Panel::Learn: m = {0, 0, std::min(680.0f, w - 24), std::min(540.0f, h - 24)}; title = T("learn.title"); break;
    case Panel::Tags: m = {0, 0, std::min(520.0f, w - 24), std::min(700.0f, h - 24)}; title = T("tags.title"); break;
    case Panel::Relink: m = {0, 0, std::min(560.0f, w - 24), std::min(340.0f, h - 24)}; title = T("relink.title"); break;
    case Panel::Columns: m = {0, 0, std::min(400.0f, w - 24), std::min(496.0f, h - 24)}; title = T("browser.columns_title"); break;
    case Panel::Chain: m = {0, 0, std::min(780.0f, w - 24), std::min(600.0f, h - 24)}; title = T("chain.title"); break;
    case Panel::Trash: m = {0, 0, std::min(700.0f, w - 24), std::min(520.0f, h - 24)}; title = T("trash.title"); break;
    case Panel::Pads: m = {0, 0, std::min(660.0f, w - 24), std::min(580.0f, h - 24)}; title = T("pads.title"); break;
    case Panel::Layouts: m = {0, 0, std::min(420.0f, w - 24), std::min(440.0f, h - 24)}; title = T("layouts.title"); break;
    case Panel::Locate: m = {0, 0, std::min(700.0f, w - 24), std::min(500.0f, h - 24)}; title = T("locate.title"); break;
    case Panel::Capture: m = {0, 0, std::min(720.0f, w - 24), std::min(640.0f, h - 24)}; title = T("capture.title"); break;
    case Panel::Confirm: m = {0, 0, std::min(480.0f, w - 24), std::min(230.0f, h - 24)}; title = confirm_.open() ? confirm_.request().title : std::string(); break;
    case Panel::ExportReport: m = {0, 0, std::min(760.0f, w - 24), std::min(600.0f, h - 24)}; title = T("export.report_title"); break;
    case Panel::Shared: m = {0, 0, std::min(640.0f, w - 24), std::min(560.0f, h - 24)}; title = T("shared.title"); break;
    case Panel::Metadata: m = {0, 0, std::min(720.0f, w - 24), std::min(600.0f, h - 24)}; title = T("metadata.title"); break;
    case Panel::Video: m = {0, 0, std::min(720.0f, w - 24), std::min(640.0f, h - 24)}; title = T("video.title"); break;
    case Panel::AutoDj: m = {0, 0, std::min(760.0f, w - 24), std::min(640.0f, h - 24)}; title = T("autodj.title"); break;
    case Panel::Smart: m = {0, 0, std::min(720.0f, w - 24), std::min(470.0f, h - 24)}; title = T("smart.title"); break;
    case Panel::Tools: m = {0, 0, std::min(640.0f, w - 24), std::min(480.0f, h - 24)}; title = T("tools.title"); break;
    case Panel::Suggest: m = {0, 0, std::min(760.0f, w - 24), std::min(540.0f, h - 24)}; title = T("suggest.title"); break;
    case Panel::PrepMode: m = {0, 0, std::min(780.0f, w - 24), std::min(560.0f, h - 24)}; title = T("prep.title"); break;
    case Panel::Controller: m = {0, 0, std::min(680.0f, w - 24), std::min(580.0f, h - 24)}; title = T("controller.title"); break;
    case Panel::Shortcuts: m = {0, 0, std::min(880.0f, w - 24), std::min(580.0f, h - 24)}; title = T("keys.title"); break;
    case Panel::CueEdit:
      m = {0, 0, std::min(430.0f, w - 24), std::min(250.0f, h - 24)};
      title = cue_edit_slot_ >= 0 ? T("cue.edit_hot", {{"slot", cue_edit_slot_ + 1}}) : T("cue.edit_memory");
      break;
    case Panel::Export: m = {0, 0, std::min(440.0f, w - 16), 38 + 26 * static_cast<float>(export_targets_.size() + (export_other_ ? 1 : 0)) + 62}; title = T("export.title", {{"what", export_what_()}}); break;
    default: break;
  }
  if (panel_ == Panel::AddTo) {
    int count = 0;
    {
      std::lock_guard<std::mutex> lock(browse_mutex_);
      for (const TreeItem& item : tree_) count += item.kind == TreeItem::Playlist;
    }
    m = {0, 0, std::min(300.0f, w - 16), std::min(h - 24, 44 + 26 * static_cast<float>(std::max(1, count)))};
    title = T("browser.add_to");
  }
  m.h = std::min(m.h, h - 12);
  return m;
}

// Frame, title, close button and content of the open panel inside `m`.
void App::draw_panel_body(const Rect& m, const std::string& title) {
  const ui::Theme& th = theme_;
  dl_.rrect(m.x - 1, m.y - 1, m.w + 2, m.h + 2, 8, with_alpha(th.accent, 160));
  dl_.rrect(m.x, m.y, m.w, m.h, 8, th.panel);
  const std::string head = skin_->fit(title, 14, 1, m.w - 70);
  dl_.text(m.x + 16, m.y + 12, head, 14, th.text, Align::Left, m.w - 70, 1);
  if (ui_button({m.x + m.w - 34, m.y + 8, 24, 24}, "x", false)) {
    close_panel();
    return;
  }
  if (panel_ == Panel::Export) draw_export_menu(m);
  else if (panel_ == Panel::AddTo) draw_add_menu(m);
  else if (panel_ == Panel::Settings) draw_settings(m);
  else if (panel_ == Panel::Sampler) draw_sampler(m);
  else if (panel_ == Panel::Learn) draw_learn(m);
  else if (panel_ == Panel::Tags) draw_tags(m);
  else if (panel_ == Panel::CueEdit) draw_cue_edit(m);
  else if (panel_ == Panel::Columns) draw_columns_panel(m);
  else if (panel_ == Panel::Trash) draw_trash_panel(m);
  else if (panel_ == Panel::Chain) draw_chain_panel(m);
  else if (panel_ == Panel::Layouts) draw_layouts_panel(m);
  else if (panel_ == Panel::Pads) draw_pads_panel(m);
  else if (panel_ == Panel::Locate) draw_locate_panel(m);
  else if (panel_ == Panel::Capture) draw_capture_panel(m);
  else if (panel_ == Panel::Smart) draw_smart_editor(m);
  else if (panel_ == Panel::Relink) draw_relink(m);
  else if (panel_ == Panel::Shortcuts) draw_shortcuts(m);
  else if (panel_ == Panel::Tools) draw_tools(m);
  else if (panel_ == Panel::Suggest) draw_suggest(m);
  else if (panel_ == Panel::PrepMode) draw_prep_mode(m);
  else if (panel_ == Panel::Controller) draw_controller(m);
  else if (panel_ == Panel::Confirm) draw_confirm_panel(m);
  else if (panel_ == Panel::ExportReport) draw_export_report(m);
  else if (panel_ == Panel::Shared) draw_shared_panel(m);
  else if (panel_ == Panel::Metadata) draw_metadata_panel(m);
  else if (panel_ == Panel::Video) draw_video_panel(m);
  else if (panel_ == Panel::AutoDj) draw_autodj(m);
}

void App::draw_overlays() {
  ov_ = raw_;
  if (panel_fresh_) {  // the click that opened the panel must not reach it
    ov_.pressed = false;
    ov_.clicks = 0;
    panel_fresh_ = false;
  }
  draw_prep_badge();
  draw_autodj_presence();
  if (panel_ == Panel::None) return;
  const float w = width_px_ / scale_, h = height_px_ / scale_;
  const bool popup = panel_ == Panel::Export || panel_ == Panel::AddTo;
  if (!popup) dl_.rect(0, 0, w, h, rgba(0, 0, 0, 120));
  std::string title;
  Rect m = panel_size(w, h, title);
  if (panel_ == Panel::Export) {
    m.x = std::max(8.0f, w - m.w - 8 - inset_[2]);
    m.y = 34 + inset_[1];
  } else {
    m.x = (w - m.w) / 2;
    m.y = (h - m.h) / 2;
  }
  panel_rect_ = m;
  if (ov_.pressed && !m.contains(ov_.x, ov_.y)) {
    close_panel();
    return;
  }
  draw_panel_body(m, title);
}

std::string App::export_what_() {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  if ((view_ == TreeItem::Playlist || view_ == TreeItem::Smart) && tree_sel_ >= 0 && tree_sel_ < static_cast<int>(tree_.size())) return "\"" + tree_[static_cast<std::size_t>(tree_sel_)].name + "\"";
  return T("export.all_playlists");
}

// ---- export destinations and add-to menu ---------------------------------------------------------------------
void App::draw_export_menu(const Rect& m) {
  std::int64_t list = 0;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    if (view_ == TreeItem::Playlist) list = playlist_id_;
    if (view_ == TreeItem::Smart) list = -playlist_id_;  // a smart playlist goes out as an ordinary one
  }
  for (std::size_t i = 0; i < export_targets_.size(); ++i) {
    const Rect row{m.x + 6, m.y + 38 + 26 * static_cast<float>(i), m.w - 12, 24};
    if (row.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 4, with_alpha(theme_.accent, 90));
    dl_.text(row.x + 8, row.y + 5, skin_->fit(export_targets_[i], 12, 0, row.w - 80), 12, theme_.text, Align::Left, row.w - 80);
    const Rect check{row.x + row.w - 64, row.y + 1, 60, 22};  // "Check": the pre-gig check of the stick that is already there
    if (ui_button(check, T("export.check"), false)) {
      Job j;
      j.kind = Job::VerifyStick;
      j.path = export_targets_[i];
      post(j);
      set_status(T("status.stick_checking"));
      close_panel();
      return;
    }
    if (ov_.pressed && row.contains(ov_.x, ov_.y) && !check.contains(ov_.x, ov_.y)) {
      request_export(export_targets_[i], list);  // checks the files first; a report with proceed / cancel when there is something to say
      close_panel();
      return;
    }
  }
  {  // stems on the stick: off / acapella + instrumental / all four; inline or in a Stems folder
    const float oy = m.y + 38 + 26 * static_cast<float>(export_targets_.size() + (export_other_ ? 1 : 0)) + 4;
    const std::string mode = sv_["export.stems"] == "1" || sv_["export.stems"] == "2" ? sv_["export.stems"] : "0";
    if (ui_button({m.x + 6, oy, m.w - 12, 24}, T("export.stems_" + mode), mode != "0")) {
      sv_["export.stems"] = mode == "0" ? "1" : mode == "1" ? "2" : "0";
      save_setting("export.stems", sv_["export.stems"]);
    }
    if (mode != "0") {
      const bool inl = sv_["export.stems_inline"] == "1";
      if (ui_toggle({m.x + 6, oy + 28, m.w - 12, 24}, T("export.stems_inline"), inl)) {
        sv_["export.stems_inline"] = inl ? "0" : "1";
        save_setting("export.stems_inline", sv_["export.stems_inline"]);
      }
    }
  }
  if (export_other_) {  // pick any folder
    const Rect row{m.x + 6, m.y + 38 + 26 * static_cast<float>(export_targets_.size()), m.w - 12, 24};
    if (row.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 4, with_alpha(theme_.accent, 90));
    dl_.text(row.x + 8, row.y + 5, T("export.other"), 12, theme_.accent, Align::Left, row.w - 16, 1);
    if (ov_.pressed && row.contains(ov_.x, ov_.y)) {
      std::string dest;
      if (choose_folder(T("export.choose_title"), dest)) request_export(dest, list);
      close_panel();
    }
  }
}

void App::draw_add_menu(const Rect& m) {
  std::vector<std::pair<std::int64_t, std::string>> lists;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    for (const TreeItem& item : tree_)
      if (item.kind == TreeItem::Playlist) lists.emplace_back(item.id, item.name);
  }
  if (lists.empty()) dl_.text(m.x + 16, m.y + 46, T("playlist.none"), 12, theme_.dim);
  dl_.push_clip(m.x, m.y + 38, m.w, m.h - 40);
  for (std::size_t i = 0; i < lists.size(); ++i) {
    const Rect row{m.x + 6, m.y + 42 + 26 * static_cast<float>(i), m.w - 12, 24};
    if (row.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 4, with_alpha(theme_.accent, 90));
    dl_.text(row.x + 8, row.y + 5, skin_->fit(lists[i].second, 12, 0, row.w - 16), 12, theme_.text, Align::Left, row.w - 16);
    if (ov_.pressed && row.contains(ov_.x, ov_.y)) {
      if (add_ids_.empty()) add_ids_.push_back(edit_track_);
      for (const std::int64_t id : add_ids_) lib_->add_to_playlist(lists[i].first, id);
      rows_dirty_ = true;
      status_note_ = T("status.added_to", {{"name", lists[i].second}});
      dl_.pop_clip();
      close_panel();
      return;
    }
  }
  dl_.pop_clip();
}

// ---- settings ----------------------------------------------------------------------------------------------------------
void App::draw_settings(const Rect& m) {
  const ui::Theme& th = theme_;
  if (last_focus_ && last_focus_ != focus_) commit_settings();  // a field lost focus: save it
  last_focus_ = focus_;
  // The tabs, above the scrolling part: every section belongs to one of them.
  static const char* const kTabs[] = {"settings.tab_general", "settings.tab_audio", "settings.tab_library", "settings.tab_controllers", "settings.tab_video", "settings.tab_ai"};
  constexpr int kTabCount = 6;
  {
    const float tw = (m.w - 40 - 4 * static_cast<float>(kTabCount - 1)) / static_cast<float>(kTabCount);
    for (int i = 0; i < kTabCount; ++i) {
      if (ui_button({m.x + 20 + (tw + 4) * static_cast<float>(i), m.y + 40, tw, 24}, T(kTabs[i]), settings_tab_ == i) && settings_tab_ != i) {
        commit_settings();  // a field being edited on the tab that is left
        settings_tab_ = i;
        panel_scroll_ = 0;
      }
    }
  }
  const Rect body{m.x, m.y + 72, m.w, m.h - 80};
  if (body.contains(ov_.x, ov_.y)) panel_scroll_ -= ov_.scroll;
  panel_scroll_ = std::clamp(panel_scroll_, 0.0f, std::max(0.0f, panel_content_h_ - body.h));
  dl_.push_clip(body.x, body.y, body.w, body.h);
  const float x = m.x + 20, rw = m.w - 40;
  float y = body.y + 4 - panel_scroll_;
  const float line = 28;

  if (settings_tab_ == 0) {
  if (ui_toggle({x, y, rw, 24}, T(touch_ ? "settings.tips_touch" : "settings.tips"), tips_on_)) {  // mouseover tips
    tips_on_ = !tips_on_;
    lib_->set_setting("ui.tips", tips_on_ ? "1" : "0");
  }
  y += line;
  if (ui_toggle({x, y, rw, 24}, T("settings.restore_decks"), restore_decks_)) {  // the decks of the last run, paused where they stood
    restore_decks_ = !restore_decks_;
    lib_->set_setting("session.restore_decks", restore_decks_ ? "1" : "0");
  }
  y += line + 6;
  {  // the cover on the jog wheel: hidden, still, or turning with the platter
    ui_heading(x, y, T("settings.jog_art"));
    y += 18;
    const char* const names[] = {"settings.jog_art_off", "settings.jog_art_static", "settings.jog_art_rotate"};
    const char* const values[] = {"off", "static", "rotate"};
    const float bw = std::min(160.0f, (rw - 8) / 3);
    for (int i = 0; i < 3; ++i)
      if (ui_button({x + (bw + 4) * static_cast<float>(i), y, bw, 24}, T(names[i]), jog_art_mode_ == i) && jog_art_mode_ != i) {
        jog_art_mode_ = i;
        lib_->set_setting("jog.art", values[i]);
      }
    y += line + 6;
  }
  ui_heading(x, y, T("settings.keys"));
  y += 18;
  if (ui_button({x, y, 260, 24}, T("keys.open"))) {
    open_panel(Panel::Shortcuts);
    dl_.pop_clip();
    return;
  }
  y += line;
  if (ui_button({x, y, 260, 24}, T("tools.open"))) {
    open_panel(Panel::Tools);
    dl_.pop_clip();
    return;
  }
  y += line;
  ui_heading(x, y, T("settings.language"));
  y += 18;
  {
    float bx = x;
    for (const i18n::LangInfo& l : i18n_.available()) {
      const float bw = std::min(150.0f, std::max(70.0f, dl_.text_width(l.name, 12, 1) + 24));
      if (bx + bw > x + rw) {
        bx = x;
        y += line;
      }
      if (ui_button({bx, y, bw, 24}, l.name, l.tag == i18n_.language()) && l.tag != i18n_.language()) {
        if (i18n_.set_language(l.tag)) {
          lib_->set_setting("ui.language", l.tag);
          rows_dirty_ = true;
        }
      }
      bx += bw + 6;
    }
    y += line + 6;
  }

  ui_heading(x, y, T("settings.skin"));
  y += 18;
  {
    float bx = x;
    for (const SkinEntry& s : skins_) {
      const float bw = std::min(150.0f, std::max(70.0f, dl_.text_width(s.name, 12, 1) + 24));
      if (bx + bw > x + rw) {
        bx = x;
        y += line;
      }
      if (ui_button({bx, y, bw, 24}, s.name, s.name == skin_name_) && s.name != skin_name_) use_skin(s.name, true);
      bx += bw + 6;
    }
    y += line + 6;
  }

  }
  if (settings_tab_ == 1) {
  ui_heading(x, y, T("settings.audio"));
  y += 18;
  {
    std::string pref;
    std::uint32_t period;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      pref = audio_pref_;
      period = audio_period_;
    }
    const auto pick_device = [&](const std::string& name) {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        audio_pref_ = name;
      }
      save_setting("audio.device", name);
      restart_audio();
    };
    const float row_h = 24;
    const std::size_t shown = std::min<std::size_t>(output_devices_.size() + 1, 6);
    const Rect list{x, y, rw, row_h * static_cast<float>(shown) + 4};
    dl_.rrect(list.x, list.y, list.w, list.h, 4, rgba(10, 11, 14));
    dl_.push_clip(list.x, list.y, list.w, list.h);
    for (std::size_t i = 0; i <= output_devices_.size(); ++i) {
      const std::string name = i == 0 ? std::string() : output_devices_[i - 1];
      const Rect row{list.x + 2, list.y + 2 + row_h * static_cast<float>(i) - dev_scroll_, list.w - 4, row_h};
      if (row.y + row.h < list.y || row.y > list.bottom()) continue;
      const bool sel = name == pref;
      if (sel) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.accent, 110));
      else if (row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.text, 20));
      const std::string label = i == 0 ? T("settings.audio_follow") : name;
      dl_.text(row.x + 8, row.y + 5, skin_->fit(label, 12, 0, row.w - 16), 12, th.text, Align::Left, row.w - 16);
      if (ov_.pressed && row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y) && !sel) pick_device(name);
    }
    dl_.pop_clip();
    const float total = row_h * static_cast<float>(output_devices_.size() + 1);
    if (list.contains(ov_.x, ov_.y) && total > list.h) {
      dev_scroll_ = std::clamp(dev_scroll_ - ov_.scroll, 0.0f, total - list.h + 4);
      panel_scroll_ += ov_.scroll;  // the list takes the wheel, not the panel
    }
    y += list.h + 10;

    dl_.text(x, y + 4, T("settings.buffer"), 12, th.dim);
    float bx = x + 130;
    for (const std::uint32_t p : kPeriods) {
      if (ui_button({bx, y, 54, 24}, std::to_string(p), p == period) && p != period) {
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          audio_period_ = p;
        }
        save_setting("audio.period", std::to_string(p));
        restart_audio();
      }
      bx += 58;
    }
    y += line;
    dl_.text(x + 130, y, T("settings.latency", {{"ms", static_cast<double>(period) / std::max(1.0, engine_->sample_rate() / 1000.0)}}), 11, th.dim);
    y += 24;
  }

  {
    const bool on_disk = sv_["audio.track_storage"] == "disk";
    if (ui_toggle({x, y, rw, 24}, T("settings.track_storage"), on_disk)) {
      sv_["audio.track_storage"] = on_disk ? "memory" : "disk";
      save_setting("audio.track_storage", sv_["audio.track_storage"]);
      apply_track_storage();  // tracks loaded from now on; the audio engine process picks it up when it next starts
    }
    y += line;
    dl_.text(x, y, skin_->fit(T("settings.track_storage_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 22;
  }
  }
  if (settings_tab_ == 1) draw_microphone_section(x, y, rw);
  if (settings_tab_ == 3) draw_controller_section(x, y, rw);
  if (settings_tab_ == 1) draw_mixer_section(x, y, rw);
  if (settings_tab_ == 2) draw_metadata_section(x, y, rw);
  if (settings_tab_ == 4) draw_video_section(x, y, rw);
  if (settings_tab_ == 2) draw_cloud_section(x, y, rw);
  if (settings_tab_ == 2) draw_sync_section(x, y, rw);
  if (settings_tab_ == 2) draw_backup_section(x, y, rw);
  if (settings_tab_ == 2) draw_foreign_section(x, y, rw);
  if (settings_tab_ == 2) draw_local_settings(x, y, rw);
  if (settings_tab_ == 5) draw_ai_section(x, y, rw);

  if (settings_tab_ == 2) {
  ui_heading(x, y, T("settings.library"));
  y += 18;
  {
    const bool on = sv_["preview.master"] == "1";
    if (ui_toggle({x, y, rw, 24}, T("settings.preview_master"), on)) {  // pre-listen on the master output too: the room hears it
      sv_["preview.master"] = on ? "0" : "1";
      save_setting("preview.master", sv_["preview.master"]);
      preview_master_ = !on;
      Command c;
      c.op = Op::PreviewMaster;
      c.i = on ? 0 : 1;
      engine_->send(c);
    }
    y += line;
    dl_.text(x, y, skin_->fit(T("settings.preview_master_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 22;
    const bool analyse_add = sv_["library.analyse_on_add"] != "0";
    if (ui_toggle({x, y, rw, 24}, T("settings.analyse_on_add"), analyse_add)) {
      sv_["library.analyse_on_add"] = analyse_add ? "0" : "1";
      save_setting("library.analyse_on_add", sv_["library.analyse_on_add"]);
      if (!analyse_add && analyser_) analyser_->enqueue_unanalysed();  // switched on: catch up with what was added meanwhile
    }
    y += line;
    dl_.text(x, y, T("settings.load_cue"), 12, th.text);  // where the playhead is after a load
    y += 18;
    {
      static const char* const kModes[] = {"first_downbeat", "file_start", "first_sound", "first_hot_cue"};
      static const char* const kNames[] = {"settings.load_cue_downbeat", "settings.load_cue_start", "settings.load_cue_sound", "settings.load_cue_hot"};
      const float bw = (rw - 12) / 4;
      std::string cur = sv_["load_cue_mode"];
      if (cur != "file_start" && cur != "first_sound" && cur != "first_hot_cue") cur = "first_downbeat";
      for (int i = 0; i < 4; ++i) {
        if (ui_button({x + (bw + 4) * static_cast<float>(i), y, bw, 24}, T(kNames[i]), cur == kModes[i]) && cur != kModes[i]) {
          sv_["load_cue_mode"] = kModes[i];
          save_setting("load_cue_mode", sv_["load_cue_mode"]);
        }
      }
    }
    y += line;
    dl_.text(x, y, skin_->fit(T("settings.load_cue_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 22;
    {  // beat grid: one tempo, several, or decided from the track; under Automatic, how much change it takes
      dl_.text(x, y + 5, T("settings.tempo_mode"), 12, th.text);
      y += 22;
      const std::string mode = sv_["grid.tempo_mode"];
      const float bw = (rw - 12) / 3;
      float bx = x;
      for (const char* m : {"steady", "auto", "dynamic"}) {
        if (ui_button({bx, y, bw, 24}, T(std::string("settings.tempo_") + m), mode == m)) {
          sv_["grid.tempo_mode"] = m;
          save_setting("grid.tempo_mode", m);
        }
        bx += bw + 6;
      }
      y += line;
      if (mode != "steady" && mode != "dynamic") {
        int percent = std::clamp(std::atoi(sv_["grid.dynamic_percent"].c_str()), kDynamicPercentMin, kDynamicPercentMax);
        dl_.text(x, y + 5, T("settings.tempo_percent", {{"percent", percent}}), 11, th.dim);
        const Rect tr{x, y + 26, rw - 16, 6};
        const float v = static_cast<float>(percent - kDynamicPercentMin) / (kDynamicPercentMax - kDynamicPercentMin);
        dl_.rrect(tr.x, tr.y, tr.w, tr.h, 3, rgba(10, 11, 14));
        dl_.rrect(tr.x, tr.y, tr.w * v, tr.h, 3, th.accent);
        dl_.circle(tr.x + tr.w * v, tr.y + 3, 7, th.text);
        const Rect hit{tr.x - 8, tr.y - 8, tr.w + 16, tr.h + 16};
        if (ov_.pressed && hit.contains(ov_.x, ov_.y)) held_ = 991;
        if (held_ == 991) {
          if (ov_.down) {
            percent = kDynamicPercentMin + static_cast<int>(std::lround(std::clamp((ov_.x - tr.x) / tr.w, 0.0f, 1.0f) * (kDynamicPercentMax - kDynamicPercentMin)));
            sv_["grid.dynamic_percent"] = std::to_string(percent);
          } else {
            held_ = 0;
            save_setting("grid.dynamic_percent", sv_["grid.dynamic_percent"]);
          }
        }
        y += 40;
      }
      dl_.text(x, y, skin_->fit(T("settings.tempo_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
      y += 22;
    }
    const bool cue_in_order = sv_["cue.suggest_order"] != "rank";  // off: by usefulness (load, mix in, first drop, ...)
    if (ui_toggle({x, y, rw, 24}, T("settings.cue_order"), cue_in_order)) {
      sv_["cue.suggest_order"] = cue_in_order ? "rank" : "position";
      save_setting("cue.suggest_order", sv_["cue.suggest_order"]);
    }
    y += line;
    const bool stem_separate = sv_["stems.auto_separate"] == "1";
    if (ui_toggle({x, y, rw, 24}, T("settings.stems_auto_separate"), stem_separate)) {
      sv_["stems.auto_separate"] = stem_separate ? "0" : "1";
      save_setting("stems.auto_separate", sv_["stems.auto_separate"]);
      if (stem_separate) {
        if (stems_) stems_->cancel_auto();  // switched off: take back what nobody asked for
      } else {  // switched on: the tracks already on the decks too
        std::vector<std::int64_t> ids;
        for (int d = 0; d < kMaxDecks; ++d)
          if (views_[d].loaded && views_[d].track_id > 0) ids.push_back(views_[d].track_id);
        request_stems(*lib_, ids, false);
      }
    }
    y += line;
    const bool stem_auto = sv_["stems.auto_attach"] != "0";
    if (ui_toggle({x, y, rw, 24}, T("settings.stems_auto_attach"), stem_auto)) {
      sv_["stems.auto_attach"] = stem_auto ? "0" : "1";
      save_setting("stems.auto_attach", sv_["stems.auto_attach"]);
    }
    y += line;
    for (const char* k : {"keysync.mode", "keysync.fine"}) {
      const bool option_on = sv_[k] == "1";
      if (ui_toggle({x, y, rw, 24}, T(std::string("settings.") + (k[8] == 'm' ? "keysync_compatible" : "keysync_fine")), option_on)) {
        sv_[k] = option_on ? "0" : "1";
        save_setting(k, sv_[k]);
        apply_key_sync_settings(*engine_, parse_key_sync_settings(sv_["keysync.mode"], sv_["keysync.fine"], lib_->setting("keysync.limit")));
      }
      y += line;
    }
    const bool musical = sv_["browser.key_musical"] == "1";
    if (ui_toggle({x, y, rw, 24}, T("settings.key_musical"), musical)) {
      sv_["browser.key_musical"] = musical ? "0" : "1";
      save_setting("browser.key_musical", sv_["browser.key_musical"]);
      key_musical_ = !musical;
    }
    y += line;
    const bool phr = sv_["ui.show_phrases"] != "0";
    if (ui_toggle({x, y, rw, 24}, T("settings.show_phrases"), phr)) {
      sv_["ui.show_phrases"] = phr ? "0" : "1";
      save_setting("ui.show_phrases", sv_["ui.show_phrases"]);
      show_phrases_ = !phr;
    }
    y += line;
  }

  }
  if (settings_tab_ == 4) {
  ui_heading(x, y, T("settings.api"));
  y += 18;
  {
    const bool on = sv_["api.enabled"] != "0";
    if (ui_toggle({x, y, 200, 24}, T("settings.api_enabled"), on)) {
      sv_["api.enabled"] = on ? "0" : "1";
      save_setting("api.enabled", sv_["api.enabled"]);
    }
    dl_.text(x + 230, y + 5, T("settings.port"), 12, th.dim);
    ui_field({x + 290, y, 90, 24}, f_port_, "7373");
    y += line;
    dl_.text(x, y, T("settings.next_start"), 11, th.dim);
    y += 24;
  }

  }
  if (settings_tab_ == 0) {
  ui_heading(x, y, T("settings.plugin_windows"));
  y += 18;
  if (ui_button({x, y, 260, 24}, T("settings.plugin_windows_reset"), false)) {
    plugin_host_editor_unblock("");  // the engine process reads the same list: no restart needed
    set_status(T("settings.plugin_windows_done"));
  }
  y += line;
  dl_.text(x, y, skin_->fit(T("settings.plugin_windows_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 24;

  }
  if (settings_tab_ == 4) {
  ui_heading(x, y, T("settings.streaming"));
  y += 18;
  {
    const struct {
      const char* key;
      const char* label;
    } toggles[] = {{"stream.files", "settings.stream_files"}, {"stream.overlay", "settings.stream_overlay"}, {"obs.enabled", "settings.obs"}};
    for (const auto& t : toggles) {
      const bool on = sv_[t.key] == "1";
      if (ui_toggle({x, y, rw, 24}, T(t.label), on)) {
        sv_[t.key] = on ? "0" : "1";
        save_setting(t.key, sv_[t.key]);
      }
      y += line;
    }
    dl_.text(x, y + 5, T("settings.obs_host"), 12, th.dim);
    ui_field({x + 90, y, 180, 24}, f_obs_host_, "127.0.0.1");
    dl_.text(x + 290, y + 5, T("settings.port"), 12, th.dim);
    ui_field({x + 340, y, 80, 24}, f_obs_port_, "4455");
    y += line;
    dl_.text(x, y + 5, T("settings.obs_source"), 12, th.dim);
    ui_field({x + 90, y, 330, 24}, f_obs_source_, "");
    y += line;
    dl_.text(x, y, T("settings.next_start"), 11, th.dim);
    y += 24;
  }
  }
  dl_.pop_clip();
  panel_content_h_ = y + panel_scroll_ - body.y + 8;
}

void App::draw_microphone_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  const float line = 28;
  std::string pref, error;
  int channel;
  bool stereo;
  float depth;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pref = input_pref_;
    error = input_error_;
    channel = input_channel_;
    stereo = input_stereo_;
    depth = talk_depth_;
  }
  ui_heading(x, y, T("settings.mic"));
  y += 18;
  const auto change = [&](const std::string& device, int ch, bool st, float db) {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      input_pref_ = device;
      input_channel_ = ch;
      input_stereo_ = st;
      talk_depth_ = db;
    }
    save_setting("audio.input_device", device);
    save_setting("audio.input_channel", std::to_string(ch + 1));
    save_setting("audio.input_stereo", st ? "1" : "0");
    save_setting("audio.mic_depth", std::to_string(static_cast<int>(std::lround(db))));
    apply_input(true);
  };
  const float row_h = 24;
  const std::size_t shown = std::min<std::size_t>(input_devices_.size() + 1, 4);
  const Rect list{x, y, rw, row_h * static_cast<float>(shown) + 4};
  dl_.rrect(list.x, list.y, list.w, list.h, 4, rgba(10, 11, 14));
  dl_.push_clip(list.x, list.y, list.w, list.h);
  for (std::size_t i = 0; i <= input_devices_.size(); ++i) {
    const std::string name = i == 0 ? std::string() : input_devices_[i - 1];
    const Rect row{list.x + 2, list.y + 2 + row_h * static_cast<float>(i) - in_scroll_, list.w - 4, row_h};
    if (row.y + row.h < list.y || row.y > list.bottom()) continue;
    const bool sel = name == pref;
    if (sel) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.accent, 110));
    else if (row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.text, 20));
    const std::string label = i == 0 ? T("settings.mic_none") : name;
    dl_.text(row.x + 8, row.y + 5, skin_->fit(label, 12, 0, row.w - 16), 12, th.text, Align::Left, row.w - 16);
    if (ov_.pressed && row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y) && !sel) change(name, channel, stereo, depth);
  }
  dl_.pop_clip();
  const float total = row_h * static_cast<float>(input_devices_.size() + 1);
  if (list.contains(ov_.x, ov_.y) && total > list.h) {
    in_scroll_ = std::clamp(in_scroll_ - ov_.scroll, 0.0f, total - list.h + 4);
    panel_scroll_ += ov_.scroll;  // the list takes the wheel, not the panel
  }
  y += list.h + 10;

  dl_.text(x, y + 5, T("settings.mic_channel"), 12, th.dim);
  float bx = x + 130;
  for (int c = 0; c < 8; ++c) {
    if (ui_button({bx, y, 30, 24}, std::to_string(c + 1), c == channel) && c != channel) change(pref, c, stereo, depth);
    bx += 34;
  }
  if (ui_toggle({bx + 8, y, std::max(120.0f, x + rw - bx - 8), 24}, T("settings.mic_stereo"), stereo)) change(pref, channel, !stereo, depth);
  y += line;
  dl_.text(x, y + 5, T("settings.mic_depth"), 12, th.dim);
  if (ui_button({x + 130, y, 30, 24}, "-", false)) change(pref, channel, stereo, std::max(-24.0f, depth - 3.0f));
  dl_.text(x + 166, y + 5, T("settings.mic_depth_value", {{"db", static_cast<double>(depth)}}), 12, th.text, Align::Center, 60);
  if (ui_button({x + 232, y, 30, 24}, "+", false)) change(pref, channel, stereo, std::min(0.0f, depth + 3.0f));
  y += line;
  const InputStatus st = engine_->input_status();
  std::string note;
  if (pref.empty()) note = T("settings.mic_off_hint");
  else if (!error.empty()) note = T("settings.mic_error", {{"message", error}});
  else if (st.lost) note = T("settings.mic_lost");
  else if (st.open) note = T("settings.mic_open", {{"device", st.name}});
  dl_.text(x, y, skin_->fit(note, 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 24;
}

void App::draw_controller_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  ui_heading(x, y, T("settings.controllers"));
  y += 18;
  std::string names;
  for (const std::string& c : hub_->connected()) names += (names.empty() ? "" : ", ") + c;
  const bool bt = platform_.show_bluetooth_midi != nullptr;  // NULL = this platform has no pairing UI: no button
  const float bw = 170, room = rw - (bt ? bw + 10 : 0);
  dl_.text(x, y + 5, skin_->fit(names.empty() ? T("app.no_controller") : names, 12, 0, room), 12, names.empty() ? th.dim : th.text, Align::Left, room);
  if (bt && ui_button({x + rw - bw, y, bw, 24}, T("settings.bluetooth_midi"), false)) platform_.show_bluetooth_midi(platform_.user);
  y += 28;
  if (bt) {
    dl_.text(x, y - 2, skin_->fit(T("settings.bluetooth_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 22;
  }
}

void App::draw_sync_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  const float line = 28, lw = 100;
  ui_heading(x, y, T("settings.sync"));
  y += 18;
  const bool can_choose = platform_.choose_folder != nullptr;
  const float bw = 110;
  dl_.text(x, y + 5, T("settings.sync_folder"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, rw - lw - (can_choose ? bw + 6 : 0), 24}, f_sync_folder_, T("settings.sync_folder_hint"));
  if (can_choose && ui_button({x + rw - bw, y, bw, 24}, T("settings.choose"), false)) {
    std::string path;
    if (choose_folder(T("settings.sync_choose_title"), path)) {
      f_sync_folder_.text = path;
      commit_settings();
    }
  }
  y += line;
  dl_.text(x, y + 5, T("settings.sync_device"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, std::min(rw - lw, 300.0f), 24}, f_sync_name_, host_name());
  y += line;
  if (deckhand::sync::SyncEngine::encryption_available()) {
    dl_.text(x, y + 5, T("settings.sync_passphrase"), 12, th.dim, Align::Left, lw - 6);
    ui_field({x + lw, y, std::min(rw - lw, 300.0f), 24}, f_sync_pass_, T("settings.sync_passphrase_hint"));
    y += line;
  }

  SyncSummary s;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    s = sync_;
  }
  const bool have_folder = !sv_["sync.folder"].empty();
  if (ui_button({x, y, 120, 26}, T("settings.sync_now"), s.running, th.accent) && have_folder && !s.running) {
    commit_settings();
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      sync_.running = true;
    }
    post_kind(Job::Sync);
  }
  std::string text;
  Color color = th.dim;
  if (!have_folder) text = T("settings.sync_no_folder");
  else if (s.running) text = T("settings.sync_running"), color = th.text;
  else if (!s.error.empty() && !s.last_ok) text = T("settings.sync_error", {{"message", s.error}}), color = th.warn;
  else if (s.skipped > 0) text = T("settings.sync_locked", {{"count", s.skipped}}), color = th.warn;
  else if (s.last_ms > 0 && s.sent >= 0) text = T("settings.sync_last", {{"time", date_text(s.last_ms)}, {"sent", s.sent}, {"received", s.received}}), color = th.text;
  else if (s.last_ms > 0) text = T("settings.sync_last_time", {{"time", date_text(s.last_ms)}}), color = th.text;
  else text = T("settings.sync_never");
  const float tx = x + 130;
  dl_.text(tx, y + 7, skin_->fit(text, 12, 0, rw - 130), 12, color, Align::Left, rw - 130);
  y += line;
  if (have_folder) {
    dl_.text(x, y, skin_->fit(T("settings.sync_devices", {{"count", s.other_devices}}), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 22;
  }
  if (s.last_ms > 0 && s.sent >= 0) {
    dl_.text(x, y, skin_->fit(T("settings.sync_numbers", {{"links", s.links_pending}, {"analysis", s.analysis_applied}}), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 20;
  }
  const auto flag = [&](const char* key, const char* label, bool def) {
    const bool on = sv_[key].empty() ? def : sv_[key] != "0";
    if (ui_toggle({x, y, rw, 24}, T(label), on)) {
      const std::string v = on ? "0" : "1";
      save_setting(key, v);
      sv_[key] = v;
    }
    y += 26;
  };
  flag("sync.mix_links", "settings.sync_mix_links", true);
  flag("sync.analysis", "settings.sync_analysis", false);
  dl_.text(x + 40, y - 2, skin_->fit(T("settings.sync_analysis_hint"), 11, 0, rw - 40), 11, th.dim, Align::Left, rw - 40);
  y += 22;

  // ---- audio files: which playlists this device publishes, where other devices' audio lands
  ui_heading(x, y, T("settings.sync_audio"));
  y += 18;
  dl_.text(x, y, skin_->fit(T("settings.sync_audio_help"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 20;
  {
    std::vector<std::int64_t> chosen = parse_id_list(sv_["sync.audio_playlists"]);
    const std::vector<PlaylistNode> nodes = lib_->playlists();
    int shown = 0;
    for (const PlaylistNode& n : nodes) {
      if (++shown > 24) {
        dl_.text(x + 8, y, T("settings.sync_audio_more", {{"count", static_cast<int>(nodes.size()) - 24}}), 11, th.dim);
        y += 18;
        break;
      }
      const bool on = std::find(chosen.begin(), chosen.end(), n.id) != chosen.end();
      const std::string label = n.name + (n.is_folder ? "  (" + T("settings.sync_audio_folder") + ")" : "  (" + std::to_string(n.track_count) + ")");
      if (ui_toggle({x + 8, y, rw - 8, 22}, label, on)) {
        if (on) chosen.erase(std::remove(chosen.begin(), chosen.end(), n.id), chosen.end());
        else chosen.push_back(n.id);
        sv_["sync.audio_playlists"] = format_id_list(chosen);
        save_setting("sync.audio_playlists", sv_["sync.audio_playlists"]);
      }
      y += 24;
    }
    if (nodes.empty()) {
      dl_.text(x + 8, y, T("settings.sync_audio_none"), 11, th.dim);
      y += 20;
    }
  }
  dl_.text(x, y + 5, T("settings.sync_music_folder"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, rw - lw - (can_choose ? bw + 6 : 0), 24}, f_sync_music_, T("settings.sync_music_hint"));
  if (can_choose && ui_button({x + rw - bw, y, bw, 24}, T("settings.choose"), false)) {
    std::string path;
    if (choose_folder(T("settings.sync_music_choose"), path)) f_sync_music_.text = path;
  }
  y += line;
  dl_.text(x, y + 5, T("settings.sync_budget"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, 90, 24}, f_sync_budget_, "0");
  dl_.text(x + lw + 96, y + 5, T("settings.sync_budget_unit"), 11, th.dim);
  y += line;
  dl_.text(x, y + 5, T("settings.sync_import_budget"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, 90, 24}, f_sync_import_, "0");
  dl_.text(x + lw + 96, y + 5, T("settings.sync_budget_unit"), 11, th.dim);
  y += line;
  dl_.text(x, y + 5, T("settings.sync_cleanup"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, 90, 24}, f_sync_cleanup_, "30");
  dl_.text(x + lw + 96, y + 5, T("settings.sync_cleanup_unit"), 11, th.dim);
  y += line;
  flag("sync.allow_unencrypted_audio", "settings.sync_unencrypted", false);
  if (sv_["sync.allow_unencrypted_audio"] == "1") {
    dl_.text(x + 40, y - 2, skin_->fit(T("settings.sync_unencrypted_warning"), 11, 0, rw - 40), 11, th.warn, Align::Left, rw - 40);
    y += 22;
  }
  if (!deckhand::sync::SyncEngine::encryption_available()) {
    dl_.text(x, y, skin_->fit(T("settings.sync_no_crypto"), 11, 0, rw), 11, th.dim, Align::Left, rw);
    y += 20;
  }
  if (s.audio_ran) {
    if (!s.audio_ok) {
      dl_.text(x, y, skin_->fit(T("settings.sync_audio_error", {{"message", s.audio_error}}), 11, 0, rw), 11, th.warn, Align::Left, rw);
    } else {
      dl_.text(x, y, skin_->fit(T("settings.sync_audio_last", {{"exported", s.audio_exported}, {"imported", s.audio_imported}, {"relinked", s.audio_relinked},
                                                              {"waiting", s.audio_waiting_budget + s.audio_waiting_files}, {"failed", s.audio_failed},
                                                              {"store", static_cast<int>(s.audio_store_bytes >> 20)}}), 11, 0, rw), 11, th.text, Align::Left, rw);
    }
    y += 20;
    if (s.audio_ok && (s.audio_removed > 0 || s.audio_cleanup_pending > 0)) {
      dl_.text(x, y, skin_->fit(T("settings.sync_audio_cleanup", {{"removed", s.audio_removed}, {"freed", static_cast<int>(s.audio_freed_bytes >> 20)},
                                                                    {"pending", s.audio_cleanup_pending}}), 11, 0, rw), 11, th.text, Align::Left, rw);
      y += 20;
    }
  }
  y += 8;
}

// ---- sampler -----------------------------------------------------------------------------------------------------------
void App::draw_sampler_grid(const Rect& r, int cols, int rows, const ui::Input& in) {
  const ui::Theme& th = theme_;
  const float gap = 5, cw = (r.w - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols),
              ch = (r.h - gap * static_cast<float>(rows - 1)) / static_cast<float>(rows);
  std::string names[kSamplerSlots];
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (int i = 0; i < kSamplerSlots; ++i) names[i] = sampler_names_[i];
  }
  for (int k = 0; k < cols * rows && k < kSamplerSlots; ++k) {
    const Rect c{r.x + static_cast<float>(k % cols) * (cw + gap), r.y + static_cast<float>(k / cols) * (ch + gap), cw, ch};
    sampler_slot_rect_[k] = c;
    const SamplerView& sv = samplers_[k];
    const bool hover = c.contains(in.x, in.y);
    Color fill = sv.playing ? mix(th.panel2, th.accent, 0.55f) : sv.loaded ? th.panel2 : mix(th.panel, th.bg, 0.5f);
    if (hover) fill = mix(fill, rgba(255, 255, 255), 0.12f);
    dl_.rrect(c.x, c.y, c.w, c.h, 5, fill);
    dl_.rrect_outline(c.x, c.y, c.w, c.h, 5, sv.playing ? th.accent : th.line, 1);
    dl_.text(c.x + 6, c.y + 4, std::to_string(k + 1), 10, th.dim, Align::Left, 0, 1);
    const std::string label = sv.loaded ? (names[k].empty() ? T("sampler.loaded") : names[k]) : T("sampler.empty_slot");
    const std::string t = skin_->fit(label, 11, 0, c.w - 12);
    dl_.text(c.x + c.w / 2, c.y + (c.h - dl_.text_height(t, 11, 0)) / 2 + 2, t, 11, sv.loaded ? th.text : th.dim, Align::Center, c.w - 8);
    const Rect stop{c.right() - 18, c.y + 4, 14, 14};
    if (sv.loaded) {
      if (sv.length > 0) dl_.rect(c.x + 4, c.bottom() - 6, (c.w - 8) * static_cast<float>(std::clamp(sv.position / sv.length, 0.0, 1.0)), 3, th.accent);
      dl_.rect(stop.x + 3, stop.y + 3, 8, 8, sv.playing ? th.text : th.dim);  // stop zone
    }
    if (in.pressed && c.contains(in.x, in.y) && sv.loaded) {
      std::string error;
      const std::string base = "sampler." + std::to_string(k + 1) + ".";
      if (stop.contains(in.x, in.y) || in.shift) apply_control(*engine_, base + "stop", false, 0, error);
      else apply_control(*engine_, base + "trigger", false, 0, error);
    }
  }
}

void App::draw_sampler(const Rect& m) {
  const ui::Theme& th = theme_;
  const bool tall = m.h >= 560;  // room for the sequencer under the pads
  const Rect grid{m.x + 16, m.y + 44, m.w - 32, tall ? 150.0f : m.h - 44 - 84};
  draw_sampler_grid(grid, 4, 4, ov_);
  float y = grid.bottom() + 12;
  dl_.text(m.x + 16, y + 5, T("sampler.level"), 12, th.dim);
  {  // level slider
    const ui::Target t = ui::map_binding("sampler.level");
    double v = 0;
    read_control(*engine_, t.name, v);
    const Rect tr{m.x + 90, y + 10, m.w - 90 - 150, 6};
    dl_.rrect(tr.x, tr.y, tr.w, tr.h, 3, rgba(10, 11, 14));
    dl_.rrect(tr.x, tr.y, tr.w * static_cast<float>(v), tr.h, 3, th.accent);
    dl_.circle(tr.x + tr.w * static_cast<float>(v), tr.y + 3, 7, th.text);
    const Rect hit{tr.x - 8, tr.y - 8, tr.w + 16, tr.h + 16};
    if (ov_.pressed && hit.contains(ov_.x, ov_.y)) held_ = 990;
    if (held_ == 990 && ov_.down) set_number(t, std::clamp((ov_.x - tr.x) / tr.w, 0.0f, 1.0f));
    if (held_ == 990 && !ov_.down) held_ = 0;
    if (ov_.pressed && hit.contains(ov_.x, ov_.y) && ov_.clicks >= 2) set_number(t, t.def);
  }
  if (ui_button({m.x + m.w - 130, y, 114, 26}, T("sampler.stop_all"), false)) {
    Command c;
    c.op = Op::SamplerStop;
    c.i = -1;
    engine_->send(c);
  }
  y += 38;
  if (tall) {
    draw_sequencer({m.x + 16, y, m.w - 32, m.bottom() - y - 52});
    y = m.bottom() - 48;
  }
  {  // the hint wraps onto a second line at a word boundary when it does not fit
    const std::string hint = T("sampler.hint");
    const float full = dl_.text_width(hint, 11, 0), room = m.w - 32;
    std::size_t cut = std::string::npos;
    if (full > room) cut = hint.rfind(' ', static_cast<std::size_t>(static_cast<float>(hint.size()) * room / full));
    const float hy = tall ? y : y;
    if (cut == std::string::npos) {
      dl_.text(m.x + 16, hy, skin_->fit(hint, 11, 0, room), 11, th.dim, Align::Left, room);
    } else {
      dl_.text(m.x + 16, hy, skin_->fit(hint.substr(0, cut), 11, 0, room), 11, th.dim, Align::Left, room);
      dl_.text(m.x + 16, hy + 15, skin_->fit(hint.substr(cut + 1), 11, 0, room), 11, th.dim, Align::Left, room);
    }
  }
}

// The step sequencer: transport, tempo and swing, eight patterns and a grid of 16 steps for every loaded slot.
// Clicking a cell toggles it in the pattern being played; shift-click on a pattern queues it for the next bar.
void App::draw_sequencer(const Rect& r) {
  const ui::Theme& th = theme_;
  const StepSeqView sq = engine_->step_seq();
  const auto ctl = [&](const std::string& name, bool has, double value) {
    std::string error;
    apply_control(*engine_, name, has, value, error);
  };
  float x = r.x;
  float y = r.y;
  dl_.text(x, y + 5, T("sampler.seq_title"), 12, th.text);
  x += 100;
  if (ui_button({x, y, 56, 26}, T(sq.running ? "sampler.seq_stop" : "sampler.seq_run"), sq.running != 0)) ctl("seq.run", false, 0);
  x += 62;
  if (ui_button({x, y, 56, 26}, T("sampler.seq_rec"), sq.recording != 0, sq.recording ? th.warn : 0)) ctl("seq.record", false, 0);
  x += 62;
  if (ui_button({x, y, 56, 26}, T("sampler.seq_clear"), false)) ctl("seq.clear", false, 0);
  x += 70;
  {  // tempo and swing: a step button each way; the tempo follows a deck when one leads
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f", static_cast<double>(sq.bpm));
    dl_.text(x, y + 5, T(sq.locked ? "sampler.seq_tempo_deck" : "sampler.seq_tempo", {{"bpm", std::string(buf)}}), 12, th.dim);
  }
  x = r.x + 100;
  y += 32;
  if (ui_button({x, y, 26, 24}, "-", false)) ctl("seq.bpm", true, std::max(40.0, std::round(static_cast<double>(sq.bpm)) - 1));
  if (ui_button({x + 30, y, 26, 24}, "+", false)) ctl("seq.bpm", true, std::min(300.0, std::round(static_cast<double>(sq.bpm)) + 1));
  {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%d", static_cast<int>(std::lround(sq.swing / 0.75 * 100)));
    dl_.text(x + 70, y + 5, T("sampler.seq_swing", {{"percent", std::string(buf)}}), 12, th.dim);
  }
  if (ui_button({x + 190, y, 26, 24}, "-", false)) ctl("seq.swing", true, std::max(0.0, static_cast<double>(sq.swing) - 0.05));
  if (ui_button({x + 220, y, 26, 24}, "+", false)) ctl("seq.swing", true, std::min(0.75, static_cast<double>(sq.swing) + 0.05));
  dl_.text(r.x, y + 5, T("sampler.seq_pattern"), 12, th.dim);
  y += 32;
  {  // patterns 1..8: lit = playing, outlined = waiting for the next bar
    const float bw = (r.w - 7 * 4) / 8;
    for (int i = 0; i < kSeqPatterns; ++i) {
      const Rect b{r.x + static_cast<float>(i) * (bw + 4), y, bw, 24};
      const bool queued = sq.queued == i;
      if (ui_button(b, std::to_string(i + 1), sq.current == i)) ctl("seq.pattern." + std::to_string(i + 1) + (ov_.shift || sq.running ? ".queue" : ".select"), false, 0);
      if (queued) dl_.rrect_outline(b.x, b.y, b.w, b.h, 4, th.accent, 2);
    }
  }
  y += 32;
  // the grid: loaded slots (and slots that already hold steps) as rows
  std::vector<int> rows;
  for (int k = 0; k < kSamplerSlots; ++k) {
    bool used = samplers_[k].loaded;
    for (int st = 0; st < kSeqSteps && !used; ++st) used = (sq.pattern[sq.current].cell[st][k] & 0x80) != 0;
    if (used) rows.push_back(k);
  }
  if (rows.empty()) {
    dl_.text(r.x, y + 4, T("sampler.seq_empty"), 11, th.dim);
    return;
  }
  int most_slices = 0;  // the brush: which slice a step set in the grid plays (only offered when a slot is sliced)
  for (const int k : rows) most_slices = std::max<int>(most_slices, samplers_[k].slices);
  if (most_slices > 0) {
    seq_brush_ = std::clamp(seq_brush_, 0, most_slices);
    dl_.text(r.x, y + 4, T("sampler.seq_slice"), 11, th.dim);
    const float bx = r.x + 56, bw = (r.right() - bx - 4.0f * static_cast<float>(most_slices)) / static_cast<float>(most_slices + 1);
    for (int n = 0; n <= most_slices; ++n)
      if (ui_button({bx + static_cast<float>(n) * (bw + 4), y, bw, 20}, n == 0 ? T("sampler.seq_whole") : std::to_string(n), seq_brush_ == n)) seq_brush_ = n;
    y += 26;
  } else {
    seq_brush_ = 0;
  }
  const float label_w = 26, gap = 2;
  const float cw = (r.w - label_w - gap * (kSeqSteps - 1)) / kSeqSteps;
  const float ch = std::clamp((r.bottom() - y - gap * static_cast<float>(rows.size())) / static_cast<float>(rows.size()), 10.0f, 20.0f);
  for (std::size_t ri = 0; ri < rows.size(); ++ri) {
    const int k = rows[ri];
    const float ry = y + static_cast<float>(ri) * (ch + gap);
    if (ry + ch > r.bottom() + 1) break;
    dl_.text(r.x, ry + 2, std::to_string(k + 1), 10, th.dim);
    for (int st = 0; st < kSeqSteps; ++st) {
      const Rect c{r.x + label_w + static_cast<float>(st) * (cw + gap), ry, cw, ch};
      const std::uint8_t cell = sq.pattern[sq.current].cell[st][k];
      const bool on = (cell & 0x80) != 0;
      const bool here = sq.step == st;
      Color fill = mix(th.panel, th.bg, st % 4 == 0 ? 0.2f : 0.5f);
      if (on) fill = mix(th.panel2, th.accent, 0.35f + 0.6f * static_cast<float>(cell & 0x7F) / static_cast<float>(kSeqVelMax));
      if (here) fill = mix(fill, rgba(255, 255, 255), on ? 0.35f : 0.15f);
      dl_.rrect(c.x, c.y, c.w, c.h, 2, fill);
      const int cell_slice = sq.pattern[sq.current].slice[st][k];
      if (on && cell_slice > 0 && ch >= 12) dl_.text(c.x + 1, c.y + 1, std::to_string(cell_slice), 8, th.text, Align::Left, c.w);
      if (ov_.pressed && c.contains(ov_.x, ov_.y)) {
        const int want = std::min<int>(seq_brush_, samplers_[k].slices);  // a slot that is not sliced plays the whole sample
        if (on && cell_slice == want) ctl("seq.step." + std::to_string(st + 1) + ".slot" + std::to_string(k + 1), false, 0);  // lit with this slice: off
        else engine_->seq_step(sq.current, st, k, true, -1, want > 0 ? want - 1 : -2);  // off, or lit with another slice: on with this one
      }
    }
  }
}

// ---- MIDI learn ------------------------------------------------------------------------------------------------------------
void App::learn_pick(const std::string& action) {
  learn_action_ = action;
  learn_label_.clear();
  for (const LearnEntry& e : learn_list_)
    if (e.action == action) learn_label_ = e.label;
  learn_line_.clear();
  learn_saved_ = false;
  learn_note_.clear();
  if (!hub_->learn_begin(action)) learn_note_ = hub_->learn_error();
}

void App::draw_learn(const Rect& m) {
  const ui::Theme& th = theme_;
  const float x = m.x + 16, rw = m.w - 32;
  const LearnState st = hub_->learn_state();
  const bool busy = st != LearnState::Idle && st != LearnState::Failed;

  ui_field({x, m.y + 44, rw, 26}, f_search_learn_, T("learn.search"));
  const std::string q = lower(trim(f_search_learn_.text));
  const Rect list{x, m.y + 78, rw, m.h - 78 - 128};
  dl_.rrect(list.x, list.y, list.w, list.h, 4, rgba(10, 11, 14));
  // Rows: a header whenever the group changes, then the actions of the group that match the filter.
  struct Row {
    const LearnEntry* entry;  // null = group header
    const std::string* group;
  };
  std::vector<Row> rows;
  const std::string* last_group = nullptr;
  for (const LearnEntry& e : learn_list_) {
    if (!q.empty() && lower(e.label).find(q) == std::string::npos && lower(e.action).find(q) == std::string::npos) continue;
    if (!last_group || *last_group != e.group) {
      rows.push_back({nullptr, &e.group});
      last_group = &e.group;
    }
    rows.push_back({&e, &e.group});
  }
  const float row_h = 22, content = static_cast<float>(rows.size()) * row_h;
  if (list.contains(ov_.x, ov_.y)) panel_scroll_ -= ov_.scroll;
  panel_scroll_ = std::clamp(panel_scroll_, 0.0f, std::max(0.0f, content - list.h + 4));
  dl_.push_clip(list.x, list.y, list.w, list.h);
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const Rect row{list.x + 2, list.y + 2 + static_cast<float>(i) * row_h - panel_scroll_, list.w - 4, row_h};
    if (row.bottom() < list.y || row.y > list.bottom()) continue;
    if (!rows[i].entry) {
      dl_.rect(row.x, row.y, row.w, row.h, with_alpha(th.accent, 38));
      dl_.text(row.x + 8, row.y + 5, skin_->fit(*rows[i].group, 11, 1, row.w - 16), 11, th.accent, Align::Left, row.w - 16, 1);
      continue;
    }
    const LearnEntry& e = *rows[i].entry;
    const bool sel = e.action == learn_action_;
    if (sel) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.accent, 120));
    else if (row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y)) dl_.rrect(row.x, row.y, row.w, row.h, 3, with_alpha(th.text, 20));
    dl_.text(row.x + 18, row.y + 4, skin_->fit(e.label, 12, 0, row.w - 28), 12, th.text, Align::Left, row.w - 28);
    if (ov_.pressed && row.contains(ov_.x, ov_.y) && list.contains(ov_.x, ov_.y)) learn_pick(e.action);
  }
  dl_.pop_clip();

  // ---- capture status
  float y = list.bottom() + 10;
  std::string line = hub_->learn_result(false);
  if (st == LearnState::Observing && line.empty()) line = hub_->learn_result(false);
  std::string status;
  Color status_color = th.dim;
  if (learn_action_.empty()) {
    status = T("learn.pick");
  } else if (st == LearnState::Waiting) {
    status = T("learn.waiting", {{"action", learn_label_.empty() ? learn_action_ : learn_label_}});
    status_color = th.text;
  } else if (st == LearnState::Observing) {
    status = T("learn.observing");
    status_color = th.text;
  } else if (st == LearnState::Done) {
    learn_line_ = line;
    status = T("learn.captured", {{"device", hub_->learn_device()}});
    status_color = th.good;
  } else if (st == LearnState::Failed) {
    status = hub_->learn_error().empty() ? learn_note_ : hub_->learn_error();
    status_color = th.warn;
  }
  if (learn_saved_) {
    status = learn_note_;
    status_color = th.good;
  }
  dl_.text(x, y, skin_->fit(status, 12, 1, rw), 12, status_color, Align::Left, rw, 1);
  y += 20;
  dl_.rrect(x, y, rw, 24, 4, rgba(10, 11, 14));
  const std::string shown_line = !learn_line_.empty() ? learn_line_ : line;
  if (!shown_line.empty()) dl_.text(x + 8, y + 5, skin_->fit(shown_line, 12, 0, rw - 16), 12, th.text, Align::Left, rw - 16);
  y += 34;
  const bool can_save = st == LearnState::Done && !learn_line_.empty() && !learn_saved_;
  if (ui_button({x, y, 150, 26}, T("learn.save"), can_save, th.good) && can_save) {
    const std::string device = hub_->learn_device();
    std::string error;
    const std::string header = hub_->learn_header();  // read before the commit, which resets the learn state
    if (learn_line_.rfind("in hid ", 0) == 0 && header.empty()) {  // a file without the hid line would not load again
      hub_->learn_cancel();
      set_status(T("learn.hid_unsaved"));
      learn_line_.clear();
      learn_action_.clear();
    } else if (hub_->learn_commit() && save_user_mapping(device, {learn_line_}, data_dir_ + "/controllers", &error, header)) {
      learn_saved_ = true;
      learn_note_ = T("learn.saved", {{"path", data_dir_ + "/controllers"}});
      learn_line_.clear();
      learn_action_.clear();
    } else {
      learn_note_ = error.empty() ? hub_->learn_error() : error;
    }
  }
  if (ui_button({x + 158, y, 120, 26}, T("learn.cancel"), false) && busy) {
    hub_->learn_cancel();
    learn_action_.clear();
    learn_line_.clear();
  }
  if (st == LearnState::Observing && ui_button({x + 286, y, 150, 26}, T("learn.done"), false)) hub_->learn_result(true);
}

// ---- track details -------------------------------------------------------------------------------------------------------------
void App::draw_tags(const Rect& m) {
  const ui::Theme& th = theme_;
  const float x = m.x + 20, lw = 70, fx = x + lw, fw = m.w - 40 - lw;
  float y = m.y + 48;
  const struct {
    const char* label;
    Field* f;
  } rows[] = {{"tags.title_field", &f_title_}, {"tags.artist", &f_artist_}, {"tags.album", &f_album_}, {"tags.genre", &f_genre_}, {"tags.key", &f_key_}, {"tags.comment", &f_comment_}};
  for (const auto& r : rows) {
    dl_.text(x, y + 5, T(r.label), 12, th.dim, Align::Left, lw - 6);
    ui_field({fx, y, fw, 26}, *r.f, "");
    y += 30;
  }
  dl_.text(x, y + 5, T("tags.rating"), 12, th.dim, Align::Left, lw - 6);
  for (int s = 1; s <= 5; ++s) {
    if (ui_button({fx + static_cast<float>(s - 1) * 34, y, 30, 26}, std::to_string(s), s <= tag_rating_, th.warn) ) tag_rating_ = tag_rating_ == s ? s - 1 : s;
  }
  y += 32;
  dl_.text(x, y + 5, T("tags.colour"), 12, th.dim, Align::Left, lw - 6);
  const float step = std::min(30.0f, fw / static_cast<float>(kPaletteSize + 1));
  for (int c = 0; c <= kPaletteSize; ++c) {  // the first swatch is "no colour"
    const int value = c == 0 ? 0 : static_cast<int>(kPalette[c - 1]);
    const Rect sw{fx + static_cast<float>(c) * step, y + 3, step - 6, 20};
    if (value) dl_.rrect(sw.x, sw.y, sw.w, sw.h, 3, rgba((value >> 16) & 255, (value >> 8) & 255, value & 255));
    else dl_.rrect_outline(sw.x, sw.y, sw.w, sw.h, 3, with_alpha(th.dim, 140), 1);
    if (tag_color_ == value) dl_.rrect_outline(sw.x - 2, sw.y - 2, sw.w + 4, sw.h + 4, 4, th.text, 2);
    if (ov_.pressed && sw.contains(ov_.x, ov_.y)) tag_color_ = value;
  }
  y += 34;
  const bool exists = std::filesystem::exists(tag_path_);
  dl_.text(x, y + 2, T("tags.file"), 12, th.dim, Align::Left, lw - 6);
  dl_.text(fx, y + 2, skin_->fit(tag_path_, 11, 0, fw), 11, exists ? th.text : th.warn, Align::Left, fw);
  if (!exists) dl_.text(fx, y + 18, T("tags.missing"), 11, th.warn);
  y += 40;
  if (ui_button({x, y, 130, 28}, T("tags.save"), true, th.good)) {
    TrackEdit e;
    e.title = trim(f_title_.text);
    e.artist = trim(f_artist_.text);
    e.key = trim(f_key_.text);
    e.album = trim(f_album_.text);
    e.genre = trim(f_genre_.text);
    e.comment = trim(f_comment_.text);
    e.rating = tag_rating_;
    if (e.title->empty()) e.title = std::filesystem::path(tag_path_).stem().string();
    lib_->edit_track(edit_track_, e);
    if (const auto before = lib_->track(edit_track_); before && before->color != tag_color_) lib_->set_track_color(edit_track_, tag_color_);
    rows_dirty_ = true;
    status_note_ = T("tags.saved", {{"title", *e.title}});
    close_panel();
    return;
  }
  if (ui_button({x + 138, y, 150, 28}, T("tags.relink"), false)) {
    open_panel(Panel::Relink);
    return;
  }
  const bool sure = confirm_remove_;
  if (ui_button({x + 296, y, m.w - 40 - 296, 28}, sure ? T("tags.remove_confirm") : T("tags.remove"), sure, th.warn)) {
    if (sure) {
      const std::string title = f_title_.text;
      lib_->remove_track(edit_track_);
      rows_dirty_ = true;
      status_note_ = T("tags.removed", {{"title", title}});
      close_panel();
      return;
    }
    confirm_remove_ = true;
  }
  y += 40;
  if (m.bottom() - y > 70) draw_tag_links({x, y, m.w - 40, m.bottom() - y - 12});
}

void App::draw_relink(const Rect& m) {
  const ui::Theme& th = theme_;
  const float x = m.x + 20, lw = 100, fx = x + lw, fw = m.w - 40 - lw;
  float y = m.y + 48;
  dl_.text(x, y + 5, T("relink.old"), 12, th.dim, Align::Left, lw - 6);
  ui_field({fx, y, fw, 26}, f_relink_old_, "");
  y += 34;
  dl_.text(x, y + 5, T("relink.new"), 12, th.dim, Align::Left, lw - 6);
  const bool can_choose = platform_.choose_folder != nullptr;
  const float cw = 110;
  ui_field({fx, y, fw - (can_choose ? cw + 6 : 0), 26}, f_relink_, "/Volumes/...");
  if (can_choose && ui_button({fx + fw - cw, y, cw, 26}, T("settings.choose"), false)) {
    std::string path;
    if (choose_folder(T("relink.choose_title"), path)) f_relink_.text = path;
  }
  y += 38;
  dl_.text(x, y, skin_->fit(T("relink.help"), 11, 0, m.w - 40), 11, th.dim, Align::Left, m.w - 40);
  y += 26;
  const bool can = !trim(f_relink_old_.text).empty() && !trim(f_relink_.text).empty();
  if (ui_button({x, y, 130, 28}, T("relink.apply"), can, th.good) && can) {
    const int n = lib_->relink_prefix(trim(f_relink_old_.text), trim(f_relink_.text));
    rows_dirty_ = true;
    status_note_ = n > 0 ? T("relink.done", {{"count", n}}) : T("relink.none");
    close_panel();
    return;
  }
  if (ui_button({x + 138, y, 110, 28}, T("learn.cancel"), false)) open_panel(Panel::Tags);
  // This one track moved: the file's new place (a file, or the folder it is in now); then offer the old folder's other tracks.
  y += 44;
  dl_.text(x, y + 5, T("relink.file"), 12, th.dim, Align::Left, lw - 6);
  ui_field({fx, y, fw, 26}, f_relink_file_, "/Volumes/.../song.mp3");
  y += 34;
  const std::string target = trim(f_relink_file_.text);
  if (ui_button({x, y, 220, 28}, T("relink.this_track"), !target.empty(), th.good) && !target.empty()) {
    std::error_code ec;
    std::string file = target;
    if (std::filesystem::is_directory(std::filesystem::path(target), ec))
      file = (std::filesystem::path(target) / std::filesystem::path(tag_path_).filename()).string();
    if (!std::filesystem::is_regular_file(std::filesystem::path(file), ec)) {
      status_note_ = T("relink.nofile");
      return;
    }
    const RelocateReport sibs = lib_->relink_siblings(edit_track_, file);  // before the path changes
    const RelocateResult res = lib_->relink_track(edit_track_, file);
    rows_dirty_ = true;
    status_note_ = res.applied ? T("relink.moved_one") : T("relink.not_moved");
    if (res.applied && !sibs.found.empty()) {
      open_panel(Panel::Locate);
      loc_report_ = sibs;
      loc_siblings_ = true;
      loc_scanned_ = true;
      loc_note_.clear();
      return;
    }
    close_panel();
  }
}

}  // namespace deckhand
