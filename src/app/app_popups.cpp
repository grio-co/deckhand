// Right-click menus and mouseover tips. One menu is open at a time, in the window it was opened in; every part of the
// screen that has something to offer opens one from its own drawing code (open_menu) or, for skin widgets, from
// skin_popups. Tips come from the skin's tooltip= text, else from the description the control table has for what a
// widget is bound to, and show once the pointer has rested (setting ui.tips, on unless "0").
#include "app_impl.hpp"

#include "deckhand/app/cue_suggest.hpp"
#include "deckhand/app/local_sync.hpp"
#include "deckhand/services/track_analysis.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace deckhand {

namespace {
constexpr float kMenuPad = 4;
float menu_row(bool touch) { return touch ? 40.0f : 24.0f; }  // a finger needs the taller row
constexpr double kTipDelay = 0.6, kTipFor = 8.0;  // seconds the pointer rests before a tip shows, and how long it stays
}  // namespace

void App::open_menu(std::vector<MenuItem> items) {
  in_.context = false;
  if (items.empty()) return;
  float w = 170;
  for (const MenuItem& m : items) w = std::max(w, dl_.text_width(m.label, 12) + 44);
  menu_items_ = std::move(items);
  menu_win_ = cur_win_ ? cur_win_->id : 0;
  menu_w_ = std::min(w, 380.0f);
  menu_x_ = in_.x;
  menu_y_ = in_.y;
}

void App::menu_input() {
  if (menu_items_.empty() || menu_win_ != (cur_win_ ? cur_win_->id : 0u)) return;
  if (!in_.pressed && !in_.context) return;
  const float row_h = menu_row(touch_);
  const int cols = (static_cast<int>(menu_items_.size()) + menu_rows_ - 1) / menu_rows_;
  const Rect m{menu_x_, menu_y_, menu_w_ * static_cast<float>(cols), row_h * static_cast<float>(menu_rows_) + 2 * kMenuPad};
  std::vector<MenuItem> items = std::move(menu_items_);
  menu_items_.clear();
  if (!m.contains(in_.x, in_.y)) {  // a right-click elsewhere may open another menu there; a click only closes this one
    in_.pressed = false;
    in_.clicks = 0;
    return;
  }
  const int line = std::clamp(static_cast<int>((in_.y - m.y - kMenuPad) / row_h), 0, menu_rows_ - 1);
  const int col = std::clamp(static_cast<int>((in_.x - m.x) / menu_w_), 0, cols - 1);
  const int row = col * menu_rows_ + line;
  const bool pick = in_.pressed && row < static_cast<int>(items.size());
  in_.pressed = in_.context = false;
  in_.clicks = 0;
  if (pick && items[static_cast<std::size_t>(row)].run) items[static_cast<std::size_t>(row)].run();
}

void App::tip(const Rect& r, const std::string& text) {
  if (!text.empty() && r.contains(in_.x, in_.y)) tip_now_ = text;
}

std::string App::widget_tip(const skin::ResolvedWidget& w, const ui::Target& t) {
  if (!w.tooltip.empty()) return w.tooltip[0] == '@' ? T(w.tooltip.substr(1)) : w.tooltip;
  if (t.type != ui::Target::Type::Control) return {};
  static const std::unordered_map<std::string, std::string> help = [] {
    std::unordered_map<std::string, std::string> m;
    for (const ControlInfo& c : list_controls()) m.emplace(c.name, c.help);
    return m;
  }();
  const auto it = help.find(t.name);
  return it == help.end() ? std::string() : it->second;
}

// The hovered skin widget: its tip, and on a right-click its menu (a knob or fader goes back to its default; a control
// of a deck offers what that deck does).
void App::skin_popups(ui::SkinView& view) {
  const skin::ResolvedWidget* w = view.hot_widget();
  const ui::Target* t = view.hot_target();
  if (!w || !t || !*t) return;
  if (tip_now_.empty()) tip_now_ = widget_tip(*w, *t);
  if (!in_.context) return;
  std::vector<MenuItem> items;
  const bool value = t->type == ui::Target::Type::Control && (w->type == "knob" || w->type == "fader" || w->type == "slider" || w->type == "path");
  if (value) {
    const ui::Target target = *t;
    items.push_back({T("menu.reset_default"), [this, target] { set_number(target, target.def); }});
  }
  if (t->deck >= 0 && t->deck < kMaxDecks && views_[t->deck].loaded) {
    const int deck = t->deck;
    const std::size_t at = items.size();
    deck_menu(deck);  // fills menu_items_
    std::vector<MenuItem> deck_items = std::move(menu_items_);
    menu_items_.clear();
    if (at > 0 && !deck_items.empty()) deck_items.front().separator = true;
    for (MenuItem& m : deck_items) items.push_back(std::move(m));
    in_.context = true;  // deck_menu used it up
  }
  open_menu(std::move(items));
}

// ---- what the menus offer --------------------------------------------------------------------------------------------

// "Tempo: ..." for one track, the one in force ticked.
void App::tempo_menu_items(std::vector<MenuItem>& items, std::int64_t track_id) {
  std::string now = lib_->setting(tempo_override_key(track_id));
  if (now.empty()) now = lib_->setting("grid.tempo_mode", "auto");
  bool first = true;
  for (const char* mode : {"auto", "steady", "dynamic"}) {
    items.push_back({T(std::string("menu.tempo_") + mode), [this, track_id, mode] { set_tempo_override(track_id, mode); }, now == mode, first});
    first = false;
  }
}

// Kept for the track whatever the setting says, and applied by analysing it again (a locked grid is left alone).
void App::set_tempo_override(std::int64_t track_id, const char* mode) {
  lib_->set_setting(tempo_override_key(track_id), mode);
  for (int d = 0; d < kMaxDecks; ++d) {
    if (!views_[d].loaded || views_[d].track_id != track_id) continue;
    PrepArgs a;
    std::string error;
    if (!prep(d, "grid.reanalyse", a, error) && !error.empty()) set_status(error);
    return;
  }
  reanalyse_tracks({track_id});
}

// A deck: its track's analysis and cues.
void App::deck_menu(int deck) {
  if (deck < 0 || deck >= kMaxDecks) return;
  const auto run = [this, deck](const char* action, bool has_value = false, double value = 0) {
    return [this, deck, action, has_value, value] {
      PrepArgs a;
      a.has_value = has_value;
      a.value = value;
      std::string error;
      if (!prep(deck, action, a, error) && !error.empty()) set_status(error);
    };
  };
  std::int64_t track = 0;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    track = decks_[deck].row.id;
  }
  std::vector<MenuItem> items;
  items.push_back({T("menu.deck", {{"deck", deck_letter(deck)}}), nullptr});
  items.push_back({T("menu.detect_cues"), run("cue.suggest")});
  items.push_back({T("menu.redo_cues"), [this, deck, track] {
                     if (track <= 0) return;
                     Job j;
                     j.kind = Job::SuggestCues;
                     j.deck = deck;
                     j.track_id = track;
                     j.slot = 1;  // redo
                     post(std::move(j));
                   }});
  items.push_back({T("menu.analyse"), run("grid.reanalyse")});
  if (track > 0) tempo_menu_items(items, track);
  items.push_back({T("menu.grid_edit"), run("grid.edit"), grid_edit_[deck].load(), true});
  open_menu(std::move(items));
}

// A hot cue pad on screen.
void App::hotcue_menu(int deck, int slot) {
  if (deck < 0 || deck >= kMaxDecks || slot < 0 || slot >= kHotCues) return;
  const bool set = views_[deck].hot_cue[slot] >= 0;
  const auto send = [this, deck, slot](Op op) {
    return [this, deck, slot, op] {
      Command c;
      c.op = op;
      c.deck = static_cast<std::uint8_t>(deck);
      c.i = slot;
      engine_->send(c);
    };
  };
  std::vector<MenuItem> items;
  items.push_back({T("menu.hotcue", {{"n", slot + 1}}), nullptr});
  if (set) {
    items.push_back({T("menu.cue_delete"), send(Op::HotCueClear)});
    items.push_back({T("menu.cue_loop"), [this, deck, slot] {
                       PrepArgs a;
                       a.slot = slot + 1;
                       std::string error;
                       if (!prep(deck, "cue.hot_loop", a, error) && !error.empty()) set_status(error);
                     }});
  } else {
    items.push_back({T("menu.cue_set"), [this, deck, slot] {  // a press and a release of the pad: sets it at the playhead
                       for (const Op op : {Op::HotCueDown, Op::HotCueUp}) {
                         Command c;
                         c.op = op;
                         c.deck = static_cast<std::uint8_t>(deck);
                         c.i = slot;
                         engine_->send(c);
                       }
                     }});
  }
  open_menu(std::move(items));
}

// A track of the list (browse_mutex_ held by the caller): it acts on the selection, which the caller made include the
// track that was clicked.
void App::track_menu(std::int64_t track_id) {
  if (track_id <= 0) return;
  const std::vector<std::int64_t> ids = selected_ids();
  const int decks = variant_ == "four" ? 4 : 2;
  const auto ui = [this](const char* name) {
    return [this, name] { do_ui_action(name, false, 0); };
  };
  const auto cues = [this, ids](bool redo) {
    return [this, ids, redo] {
      for (const std::int64_t id : ids) {
        Job j;
        j.kind = Job::SuggestCues;
        j.track_id = id;
        j.slot = redo ? 1 : 0;
        post(std::move(j));
      }
    };
  };
  std::vector<MenuItem> items;
  for (int d = 0; d < decks; ++d)
    items.push_back({T("menu.load_deck", {{"deck", deck_letter(d)}}), [this, d, track_id] { request_load(d, track_id); }});
  items.push_back({T("menu.prelisten"), ui("ui.preview_toggle"), false, true});
  items.push_back({T("menu.play_next"), ui("ui.queue_play_next")});
  items.push_back({T("menu.queue_add"), ui("ui.queue_add")});
  items.push_back({T("browser.add_to"), ui("ui.add_to"), false, true});
  items.push_back({T("browser.edit"), ui("ui.edit_track")});
  items.push_back({T("menu.detect_cues"), cues(false), false, true});
  items.push_back({T("menu.redo_cues"), cues(true)});
  items.push_back({T("menu.stems"), ui("ui.separate_stems")});
  {  // files that are not on this computer, and copies that can go back to their original
    std::vector<std::int64_t> remote, linked;
    const bool many = ids.size() > 200;  // not looked at one by one here: the worker sorts them out
    if (many) {
      items.push_back({T("menu.local_copy"), [this, ids] { local_post({LocalCmd::CopyIds, 0, ids}); }, false, true});
      items.push_back({T("menu.local_restore"), [this, ids] { local_post({LocalCmd::Restore, 0, ids}); }});
    }
    for (const std::int64_t id : many ? std::vector<std::int64_t>{} : ids) {
      const auto row = lib_->track(id);
      if (!row) continue;
      if (track_remote(*row)) remote.push_back(id);
      else if (local_sync::is_linked(*lib_, id)) linked.push_back(id);
    }
    if (!remote.empty()) items.push_back({T("menu.local_copy"), [this, remote] { request_local(remote); }, false, true});
    if (!linked.empty())
      items.push_back({T("menu.local_restore"), [this, linked] { local_post({LocalCmd::Restore, 0, linked}); }, false, remote.empty()});
    if (ids.size() == 1) {
      const std::string origin = local_sync::origin_of(*lib_, ids[0]);
      if (!origin.empty()) items.push_back({T("menu.local_from", {{"path", origin}}), nullptr});
    }
  }
  items.push_back({T("menu.analyse"), [this, ids] { reanalyse_tracks(ids); }});
  add_analyse_stop(items);
  if (ids.size() == 1) tempo_menu_items(items, track_id);
  open_menu(std::move(items));
}

// While an "Analyse again" run is in progress, the menus that start one offer to stop it.
void App::add_analyse_stop(std::vector<MenuItem>& items) {
  if (!analyser_) return;
  const AnalysisProgress p = analyser_->progress();
  if (!p.active || p.again_done >= p.again_total) return;
  items.push_back({T("menu.analyse_stop", {{"done", p.again_done}, {"total", p.again_total}}), [this] { cancel_reanalyse(); }});
}

// A row of the playlist tree (browse_mutex_ held by the caller; the row is the selected one by now).
void App::tree_menu(int index) {
  if (index < 0 || index >= static_cast<int>(tree_.size())) return;
  const TreeItem::Kind kind = tree_[static_cast<std::size_t>(index)].kind;
  const bool editable = kind == TreeItem::Playlist || kind == TreeItem::Folder || kind == TreeItem::Smart;
  const auto act = [this](const char* which) {
    return [this, which] { playlist_action(which); };
  };
  std::vector<MenuItem> items;
  items.push_back({T("menu.new_list"), act("playlist_add_list")});
  items.push_back({T("menu.new_folder"), act("playlist_add_folder")});
  items.push_back({T("menu.new_smart"), act("playlist_add_smart")});
  if (editable) {
    items.push_back({T("menu.rename"), act("playlist_rename"), false, true});
    items.push_back({T("menu.delete"), act("playlist_delete")});
  }
  if (kind == TreeItem::Playlist || kind == TreeItem::Folder) {  // its files that are not on this computer
    const std::int64_t id = tree_[static_cast<std::size_t>(index)].id;
    const bool folder = kind == TreeItem::Folder;
    const std::vector<std::int64_t> kept = local_sync::kept_playlists(*lib_);
    const bool keep = std::find(kept.begin(), kept.end(), id) != kept.end();
    items.push_back({T("menu.stems_list"), [this, id, folder] {
                       std::vector<std::int64_t> ids;
                       {
                         std::lock_guard<std::mutex> lock(browse_mutex_);
                         ids = folder ? lib_->folder_track_ids(id, "") : lib_->playlist_track_ids(id);
                       }
                       post_stems(std::move(ids));
                     }, false, true});
    items.push_back({T("menu.local_list"), [this, id, folder] {
                       std::lock_guard<std::mutex> lock(browse_mutex_);
                       request_local_list(id, folder);
                     }, false, true});
    items.push_back({T("menu.local_keep"), [this, id, folder, keep] {
                       local_sync::set_kept(*lib_, id, !keep);
                       if (!keep) {
                         std::lock_guard<std::mutex> lock(browse_mutex_);
                         request_local_list(id, folder);
                       }
                     }, keep});
  }
  if (editable || kind == TreeItem::Collection) {
    const std::int64_t id = tree_[static_cast<std::size_t>(index)].id;
    items.push_back({T("menu.analyse"), [this, kind, id] {
                       std::vector<std::int64_t> ids;
                       {
                         std::lock_guard<std::mutex> lock(browse_mutex_);
                         if (kind == TreeItem::Playlist) ids = lib_->playlist_track_ids(id);
                         else if (kind == TreeItem::Folder) ids = lib_->folder_track_ids(id, "");
                         else if (kind == TreeItem::Smart) ids = lib_->smart_track_ids(id);
                         else
                           for (const TrackRow& t : lib_->tracks(0, "")) ids.push_back(t.id);
                       }
                       reanalyse_tracks(ids);
                     }, false, true});
    add_analyse_stop(items);
  }
  open_menu(std::move(items));
}

// ---- drawing -----------------------------------------------------------------------------------------------------------

void App::draw_popups(float w, float h) {
  const std::uint32_t win = cur_win_ ? cur_win_->id : 0u;
  const ui::Theme& th = theme_;
  TipState& ts = tips_[win];
  const std::string now_tip = std::move(tip_now_);
  tip_now_.clear();
  if (!menu_items_.empty() && menu_win_ == win) {
    const float row_h = menu_row(touch_);
    const int n = static_cast<int>(menu_items_.size());
    menu_rows_ = std::clamp(static_cast<int>((h - 4 - 2 * kMenuPad) / row_h), 1, n);
    const int cols = (n + menu_rows_ - 1) / menu_rows_;
    menu_w_ = std::min(menu_w_, (w - 4) / static_cast<float>(cols));
    const float mh = row_h * static_cast<float>(menu_rows_) + 2 * kMenuPad, mw = menu_w_ * static_cast<float>(cols);
    menu_x_ = std::clamp(menu_x_, 2.0f, std::max(2.0f, w - mw - 2));
    menu_y_ = std::clamp(menu_y_, 2.0f, std::max(2.0f, h - mh - 2));
    const Rect m{menu_x_, menu_y_, mw, mh};
    dl_.rrect(m.x + 2, m.y + 3, m.w, m.h, 5, rgba(0, 0, 0, 90));
    dl_.rrect(m.x, m.y, m.w, m.h, 5, th.panel);
    dl_.rrect_outline(m.x, m.y, m.w, m.h, 5, th.line);
    for (std::size_t i = 0; i < menu_items_.size(); ++i) {
      const MenuItem& it = menu_items_[i];
      const int col = static_cast<int>(i) / menu_rows_, line = static_cast<int>(i) % menu_rows_;
      const Rect row{m.x + static_cast<float>(col) * menu_w_ + kMenuPad, m.y + kMenuPad + row_h * static_cast<float>(line),
                     menu_w_ - 2 * kMenuPad, row_h};
      const float ty = row.y + (row_h - 24) / 2;  // text keeps its place in the middle of a taller row
      if (it.separator && line > 0) dl_.rect(row.x + 4, row.y, row.w - 8, 1, th.line);
      if (!it.run) {  // a heading
        dl_.text(row.x + 8, ty + 6, skin_ ? skin_->fit(it.label, 11, 1, row.w - 16) : it.label, 11, th.dim, Align::Left, row.w - 16, 1);
        continue;
      }
      if (row.contains(raw_.x, raw_.y)) dl_.rrect(row.x, row.y + 1, row.w, row.h - 2, 3, th.hover);
      if (it.checked) dl_.circle(row.x + 11, row.y + row_h / 2, 3, th.accent);
      dl_.text(row.x + 22, ty + 5, skin_ ? skin_->fit(it.label, 12, 0, row.w - 28) : it.label, 12, it.checked ? th.accent : th.text, Align::Left,
               row.w - 28);
    }
    ts.text.clear();  // no tip under a menu
    return;
  }
  // The tip: the same thing under a pointer that has not moved for a moment.
  const bool moved = std::fabs(raw_.x - ts.x) > 1.5f || std::fabs(raw_.y - ts.y) > 1.5f;
  if (now_tip != ts.text || moved || raw_.down) {
    ts.text = now_tip;
    ts.x = raw_.x;
    ts.y = raw_.y;
    ts.since = now_;
    return;
  }
  if (touch_ && !hovering_) return;  // a lifted finger is not a resting pointer
  if (!tips_on_ || ts.text.empty() || now_ - ts.since < kTipDelay || now_ - ts.since > kTipFor) return;
  const float max_w = std::min(320.0f, w - 16);
  const std::string text = skin_ ? skin_->fit(ts.text, 11, 0, max_w - 14) : ts.text;
  const float tw = std::min(max_w, dl_.text_width(text, 11) + 14);
  const float x = std::clamp(ts.x + 12, 4.0f, std::max(4.0f, w - tw - 4));
  const float y = ts.y + 18 + 22 > h ? ts.y - 26 : ts.y + 18;
  dl_.rrect(x, y, tw, 22, 4, th.panel2);
  dl_.rrect_outline(x, y, tw, 22, 4, th.line);
  dl_.text(x + 7, y + 5, text, 11, th.text, Align::Left, tw - 12);
}

}  // namespace deckhand
