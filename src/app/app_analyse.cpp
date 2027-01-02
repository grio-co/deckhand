// The application side of the background analysis queue (auto_analyse.hpp): its hooks, the status line, the API status
// and showing newly added tracks in the table.
#include "app_impl.hpp"
#include "deckhand/broadcast/json.hpp"

namespace deckhand {

using broadcast::Json;

void App::start_analyser() {
  AutoAnalyser::Hooks h;
  h.playing = [this] {
    for (int i = 0; i < kMaxDecks; ++i)
      if (engine_->deck(i).playing) return true;
    return false;
  };
  h.progress = [this](const AnalysisProgress& p) {
    if (p.active) set_status(T("status.analysing", {{"done", p.done + 1}, {"total", p.total}, {"title", p.current_title}}));
    else if (p.again_total > 0)
      set_status(T("status.reanalysed_many", {{"done", p.again_updated}, {"locked", p.again_locked}, {"playing", p.again_playing}, {"failed", p.again_failed}, {"left", p.again_left}}));
    else if (p.analysed > 0) set_status(T("status.analysed", {{"count", p.analysed}}));
  };
  h.done = [this](std::int64_t id, bool ok, int cues) {
    rows_dirty_ = true;  // the table shows the tempo, key and cues as each track finishes
    if (api_) api_->track_analysed(id, ok, cues);
  };
  h.cues_written = [this](std::int64_t id) {
    Job j;  // decks that hold the track pick up its new cues (loader thread)
    j.kind = Job::SyncCues;
    j.track_id = id;
    post(j);
  };
  h.on_playing_deck = [this](std::int64_t id) {
    for (int i = 0; i < kMaxDecks; ++i) {
      const DeckView v = engine_->deck(i);
      if (v.playing && v.track_id == id) return true;
    }
    return false;
  };
  h.reanalysed = [this](std::int64_t id) {
    Job j;  // stopped decks that hold the track take the new grid (loader thread)
    j.kind = Job::SyncGrid;
    j.track_id = id;
    post(j);
  };
  analyser_ = std::make_unique<AutoAnalyser>(data_dir_ + "/library.db", &habit_cache_, std::move(h), AutoAnalyser::default_workers());
  analyser_->enqueue_unanalysed();  // tracks added earlier that never got analysed, newest first
}

void App::reanalyse_tracks(const std::vector<std::int64_t>& ids) {
  if (!analyser_) return;
  if (ids.empty()) set_status(T("status.reanalyse_none"));
  else analyser_->reanalyse(ids);
}

void App::cancel_reanalyse() {
  if (!analyser_) return;
  const int left = analyser_->cancel_reanalyse();
  set_status(T("status.reanalyse_stopped", {{"left", left}}));
}

std::string App::api_analysis_json() {
  if (!analyser_) return {};
  const AnalysisProgress p = analyser_->progress();
  Json j = Json::object();
  j.set("active", p.active);
  j.set("done", p.done);
  j.set("total", p.total);
  j.set("queued", p.queued);
  j.set("failed", p.failed);
  if (p.current_id != 0) {
    Json c = Json::object();
    c.set("id", static_cast<long long>(p.current_id));
    c.set("title", p.current_title);
    j.set("current", std::move(c));
  }
  return j.dump();
}

// After files were added: select the newest one and bring it into view, when the table is the whole collection with no
// search. The sort order is the user's own and stays; the row is found where it put it.
void App::apply_reveal() {
  const std::int64_t id = reveal_id_.exchange(0);
  if (id == 0) return;
  const auto row = reveal_row(view_ == TreeItem::Collection, search_, rows_, id);
  if (!row) return;
  sel_ = *row;
  anchor_ = sel_;
  multi_.clear();
  multi_.insert(sel_);
  follow_sel_ = true;
}

}  // namespace deckhand
