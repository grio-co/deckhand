#include "deckhand/app/auto_analyse.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <memory>

#include "deckhand/analysis/analysis.hpp"
#include "deckhand/library/cloud.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/log/log.hpp"

#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace deckhand {

namespace {
constexpr const char* kSetting = "library.analyse_on_add";
constexpr int kMaxDeferrals = 60;  // a track a deck is analysing right now is revisited this often (250 ms apart) before the queue does it

void lower_thread_priority() {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#elif defined(_WIN32)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
  setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);  // per-thread nice on Linux
#endif
}
}  // namespace

bool needs_analysis(Library& lib, std::int64_t track_id) {
  return lib.beatgrid(track_id).empty() || !lib.gain_db(track_id);
}

AnalysisState store_analysis(Library& lib, std::int64_t track_id, const TrackAnalysis& a, bool only_if_unanalysed, bool replace_grid) {
  AnalysisState st;
  st.grid = lib.beatgrid(track_id);
  st.grid_locked = lib.grid_locked(track_id);
  st.gain = lib.gain_db(track_id);
  const auto row = lib.track(track_id);
  if (row) st.key = row->key;
  if (only_if_unanalysed && !(st.grid.empty() || !st.gain)) return st;
  EditScope scope("analysis");  // what is stored below is DeckHand's own result, not a user edit
  st.stored = true;
  if (a.has_audible) {
    lib.set_analysis_cues(track_id, a.suggested_cue_ms, a.first_audible_ms);
    if (a.last_audible_ms > 0) lib.set_last_sound_ms(track_id, a.last_audible_ms);
  }
  if ((st.grid.empty() || replace_grid) && a.has_grid && !st.grid_locked) {  // a locked grid is never replaced by analysis
    st.grid = a.grid;
    lib.replace_beatgrid(track_id, st.grid);
    lib.set_bpm(track_id, a.bpm);
    st.grid_written = true;
    st.bpm = a.bpm;
  }
  if (st.key.empty() && a.has_key) {
    st.key = a.key;
    lib.set_key(track_id, st.key);
  }
  if (a.has_phrases) lib.set_phrases(track_id, a.phrases);
  if (a.has_gain && !(replace_grid && st.gain)) {
    st.gain = a.gain_db;
    lib.set_gain_db(track_id, a.gain_db);
  }
  DH_LOG(Info, "analysed %s: %.2f BPM, key %s, gain %+.1f dB", row ? row->title.c_str() : "?", a.bpm, a.key.c_str(), a.gain_db);
  return st;
}

void ensure_last_sound(Library& lib, std::int64_t track_id, const TrackAudio& audio) {
  if (lib.track_cues(track_id).last_sound_ms || audio.frames == 0) return;
  if (audio.pcm.empty()) return;
  const AudibleRange range = find_audible_range(audio.pcm.data(), audio.frames, audio.sample_rate);
  if (range.ok) lib.set_last_sound_ms(track_id, range.last_ms);
}

int AutoAnalyser::default_workers() { return std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 4, 1, 3); }

AutoAnalyser::AutoAnalyser(std::string db_path, HabitCache* habit, Hooks hooks, int workers)
    : db_path_(std::move(db_path)), habit_(habit), hooks_(std::move(hooks)) {
  for (int i = 0; i < std::max(1, workers); ++i) workers_.emplace_back([this, i] { run(i); });
}

AutoAnalyser::~AutoAnalyser() { stop(); }

void AutoAnalyser::stop() {
  {
    std::lock_guard<std::mutex> lock(m_);
    quit_ = true;
    queue_.clear();
    queued_.clear();
    again_.clear();
    again_later_.clear();
    fresh_ = 0;
  }
  cv_.notify_all();
  idle_cv_.notify_all();
  for (std::thread& w : workers_)
    if (w.joinable()) w.join();
  AnalysisProgress end;  // the workers may have left without telling the end of an analyse-again run
  {
    std::lock_guard<std::mutex> lock(m_);
    if (again_total_ == 0) return;
    counts(end);
    reset_counts();
    busy_ = false;
  }
  if (hooks_.progress) hooks_.progress(end);
}

void AutoAnalyser::enqueue(std::int64_t id) {
  if (id <= 0) return;
  {
    std::lock_guard<std::mutex> lock(m_);
    if (quit_ || active_.count(id) || queued_.count(id)) return;
    failed_.erase(id);  // the user added it again: try again
    queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(fresh_), id);
    ++fresh_;
    queued_.insert(id);
    seen_.insert(id);
    ++total_;
    busy_ = true;
  }
  cv_.notify_all();
}

void AutoAnalyser::reanalyse(const std::vector<std::int64_t>& ids) {
  {
    std::lock_guard<std::mutex> lock(m_);
    if (quit_) return;
    again_dropped_ = 0;
    for (const std::int64_t id : ids) {
      if (id <= 0 || again_.count(id)) continue;
      if (active_.count(id)) {  // its first analysis is in flight
        again_later_.insert(id);
        again_.emplace(id, true);
        ++again_total_;
        continue;
      }
      const bool own = queued_.count(id) == 0;
      failed_.erase(id);
      again_.emplace(id, own);
      ++again_total_;
      if (own) {
        queue_.push_back(id);
        queued_.insert(id);
        seen_.insert(id);
        ++total_;
      }
      busy_ = true;
    }
  }
  cv_.notify_all();
}

int AutoAnalyser::cancel_reanalyse() {
  int dropped = 0;
  {
    std::lock_guard<std::mutex> lock(m_);
    ++cancel_gen_;
    for (auto it = again_.begin(); it != again_.end();) {
      const std::int64_t id = it->first;
      const bool later = again_later_.count(id) != 0;  // what is queued or in flight is the first analysis: it stays
      if (!later && active_.count(id)) {  // in flight: the worker sees the generation and stores nothing
        ++it;
        continue;
      }
      if (!later && it->second) {
        const auto at = std::find(queue_.begin(), queue_.end(), id);
        if (at != queue_.end()) {
          if (static_cast<std::size_t>(at - queue_.begin()) < fresh_) --fresh_;
          queue_.erase(at);
          queued_.erase(id);
          --total_;
        }
      }
      --again_total_;
      ++again_dropped_;
      ++dropped;
      it = again_.erase(it);
    }
    again_later_.clear();
    if (queue_.empty() && active_.empty() && !scan_requested_ && !scanning_ && !reporting_) {  // no worker is left to end the run
      reset_counts();
      busy_ = false;
    }
  }
  cv_.notify_all();
  idle_cv_.notify_all();
  return dropped;
}

void AutoAnalyser::counts(AnalysisProgress& p) const {
  p.done = done_;
  p.total = total_;
  p.failed = failed_count_;
  p.analysed = ok_count_;
  p.queued = static_cast<int>(queue_.size());
  p.again_total = again_total_;
  p.again_done = again_done_;
  p.again_updated = again_updated_;
  p.again_locked = again_locked_;
  p.again_playing = again_playing_;
  p.again_failed = again_failed_;
  p.again_left = again_total_ - again_updated_ - again_locked_ - again_playing_ - again_failed_ + again_dropped_;
}

void AutoAnalyser::reset_counts() {
  total_ = done_ = failed_count_ = ok_count_ = 0;
  again_total_ = again_done_ = again_updated_ = again_locked_ = again_playing_ = again_failed_ = again_dropped_ = 0;
}

bool AutoAnalyser::playing_holds(std::int64_t id) {
  if (!hooks_.on_playing_deck) return false;
  std::lock_guard<std::mutex> hooks(hooks_m_);
  return hooks_.on_playing_deck(id);
}

void AutoAnalyser::process_again(Library& lib, std::int64_t id, bool& ok, bool& skipped) {
  ok = false;
  skipped = true;
  std::uint64_t gen;
  {
    std::lock_guard<std::mutex> lock(m_);
    gen = cancel_gen_;
  }
  const auto count = [this](int& n) {
    std::lock_guard<std::mutex> lock(m_);
    ++n;
  };
  const auto row = lib.track(id);
  if (!row) return;
  if (lib.grid_locked(id)) return count(again_locked_);
  if (playing_holds(id)) return count(again_playing_);
  std::string error;
  std::shared_ptr<TrackAudio> audio;
  if (path_missing(row->path)) error = "file not found";
  else if (cloud_only(row->path)) error = "the file is only in the cloud";  // a large selection would download it all
  else audio = decode_file(row->path, error);
  TrackAnalysis a;
  if (audio) {
    if (quit_) return;
    a = analyse_track(*audio, analysis_options(lib, id));
    ++decodes_;
    if (!a.has_grid) error = "no beat grid found";
  }
  if (!error.empty()) {
    DH_LOG(Warn, "not analysed again (%s): %s", row->path.c_str(), error.c_str());
    skipped = false;
    std::lock_guard<std::mutex> lock(m_);
    failed_.insert(id);
    ++failed_count_;
    ++again_failed_;
    return;
  }
  // The analysis took a while: the user may have stopped the run, started the track or locked its grid meanwhile.
  if (playing_holds(id)) return count(again_playing_);
  {
    std::lock_guard<std::mutex> store(store_m_);
    {
      std::lock_guard<std::mutex> lock(m_);
      if (quit_ || gen != cancel_gen_) return;
    }
    if (lib.grid_locked(id)) return count(again_locked_);
    store_analysis(lib, id, a, false, true);
  }
  ok = true;
  skipped = false;
  count(again_updated_);
  std::lock_guard<std::mutex> hooks(hooks_m_);
  if (hooks_.reanalysed) hooks_.reanalysed(id);
  if (hooks_.done) hooks_.done(id, true, 0);
}

void AutoAnalyser::enqueue_unanalysed() {
  {
    std::lock_guard<std::mutex> lock(m_);
    if (quit_) return;
    scan_requested_ = true;
    busy_ = true;
  }
  cv_.notify_all();
}

bool AutoAnalyser::deck_took(std::int64_t id) {
  std::lock_guard<std::mutex> lock(m_);
  if (queued_.count(id) || active_.count(id)) claimed_.insert(id);
  return active_.count(id) != 0;
}

AnalysisProgress AutoAnalyser::progress() const {
  std::lock_guard<std::mutex> lock(m_);
  AnalysisProgress p;
  p.active = busy_ || !queue_.empty();
  counts(p);
  p.current_id = current_;
  p.current_title = current_title_;
  return p;
}

bool AutoAnalyser::idle() const {
  std::lock_guard<std::mutex> lock(m_);
  return queue_.empty() && !busy_ && !scan_requested_;
}

bool AutoAnalyser::wait_idle(std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lock(m_);
  return idle_cv_.wait_for(lock, timeout, [&] { return quit_ || (queue_.empty() && !busy_ && !scan_requested_); });
}

void AutoAnalyser::scan(Library& lib) {
  std::vector<std::int64_t> ids;
  {
    Stmt s(lib.db(), "SELECT t.id FROM tracks t WHERE t.gain_db IS NULL AND NOT EXISTS (SELECT 1 FROM beatgrids b WHERE b.track_id = t.id)"
                     " ORDER BY t.date_added DESC, t.id DESC");
    while (s.step()) ids.push_back(s.i64(0));
  }
  std::lock_guard<std::mutex> lock(m_);
  for (const std::int64_t id : ids) {
    if (quit_) return;
    if (seen_.count(id) || queued_.count(id) || active_.count(id)) continue;  // done, failed or waiting already: never a loop
    queue_.push_back(id);
    queued_.insert(id);
    seen_.insert(id);
    ++total_;
  }
}

void AutoAnalyser::process(Library& lib, std::int64_t id, bool& ok) {
  ok = false;
  const auto row = lib.track(id);
  if (!row) return;
  bool stored = false;
  if (needs_analysis(lib, id)) {
    std::string error;
    std::shared_ptr<TrackAudio> audio;
    if (cloud_only(row->path)) return;  // not a failure: it is queued again once the file is here
    if (path_missing(row->path)) error = "file not found";
    else audio = decode_file(row->path, error);
    if (!audio) {
      DH_LOG(Warn, "not analysed (%s): %s", row->path.c_str(), error.c_str());
      std::lock_guard<std::mutex> lock(m_);
      failed_.insert(id);
      ++failed_count_;
      return;
    }
    if (quit_) return;
    const TrackAnalysis a = analyse_track(*audio, analysis_options(lib, id));
    ++decodes_;
    {
      std::lock_guard<std::mutex> store(store_m_);
      stored = store_analysis(lib, id, a, true).stored;
      ensure_last_sound(lib, id, *audio);
    }
    audio.reset();  // the decoded copy (hundreds of MB for a long track) goes before the cue rules and the next track
  }
  bool claimed;
  {
    std::lock_guard<std::mutex> lock(m_);
    claimed = claimed_.erase(id) > 0;
  }
  if (!stored && !claimed) return;  // analysed before the queue got to it, by someone else: nothing to add
  ok = true;
  int cues = 0;
  if (!quit_) {
    SuggestOptions o;
    o.memory = false;
    o.habit = true;
    ApplyResult r;
    {
      std::lock_guard<std::mutex> store(store_m_);
      EditScope scope("user");  // the same journalled, undoable edit the cue.suggest action makes
      r = apply_suggestions(lib, id, o, habit_, false);
    }
    cues = static_cast<int>(r.written.size());
  }
  std::lock_guard<std::mutex> hooks(hooks_m_);
  if (cues > 0 && hooks_.cues_written) hooks_.cues_written(id);
  if (hooks_.done) hooks_.done(id, true, cues);
}

void AutoAnalyser::run(int worker) {
  lower_thread_priority();
  std::unique_ptr<Library> lib;
  try {
    lib = std::make_unique<Library>(db_path_);
  } catch (const std::exception& e) {
    DH_LOG(Warn, "background analysis cannot open the library: %s", e.what());
    return;
  }
  for (;;) {
    bool playing = false;
    if (worker > 0 && hooks_.playing) {
      std::lock_guard<std::mutex> hooks(hooks_m_);
      playing = hooks_.playing();
    }
    std::int64_t id = 0;
    bool do_scan = false;
    {
      std::unique_lock<std::mutex> lock(m_);
      if (playing) {  // the decks come first: look again in a while
        cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return quit_.load(); });
        if (quit_) return;
        continue;
      }
      cv_.wait(lock, [&] { return quit_ || scan_requested_ || !queue_.empty(); });
      if (quit_) return;
      if (scan_requested_) {
        scan_requested_ = false;
        scanning_ = do_scan = true;
      } else {
        id = queue_.front();
        queue_.pop_front();
        if (fresh_ > 0) --fresh_;
        queued_.erase(id);
        active_.insert(id);
        current_ = id;
      }
      busy_ = true;
    }
    if (do_scan) {
      try {
        if (lib->setting(kSetting, "1") != "0") scan(*lib);
      } catch (const std::exception& e) {
        DH_LOG(Warn, "background analysis scan: %s", e.what());
      }
      {
        std::lock_guard<std::mutex> lock(m_);
        scanning_ = false;
      }
      cv_.notify_all();  // the backlog is for every worker
    }
    bool ok = false;
    bool ran = false;
    bool skipped = false;
    bool again = false;
    if (id != 0) {
      try {
        {
          std::lock_guard<std::mutex> lock(m_);
          again = again_.count(id) != 0 && again_later_.count(id) == 0;
        }
        if (!again && lib->setting(kSetting, "1") == "0") {  // switched off: forget the queue, but not what reanalyse() asked for
          std::lock_guard<std::mutex> lock(m_);
          std::deque<std::int64_t> keep;
          for (const std::int64_t q : queue_)
            if (again_.count(q)) keep.push_back(q);
            else queued_.erase(q);
          total_ -= static_cast<int>(queue_.size() - keep.size()) + 1;
          queue_ = std::move(keep);
          fresh_ = 0;
          if (again_.empty()) reset_counts();
        } else {
          bool defer = false;
          {
            std::lock_guard<std::mutex> lock(m_);
            // A deck is analysing this very track: come back to it (for its cues) instead of decoding it a second time.
            if (claimed_.count(id) && deferred_[id] < kMaxDeferrals) {
              defer = true;
              ++deferred_[id];
            }
          }
          if (defer && !again && needs_analysis(*lib, id)) {
            {
              std::unique_lock<std::mutex> lock(m_);
              queue_.push_back(id);
              queued_.insert(id);
              active_.erase(id);
              cv_.wait_for(lock, std::chrono::milliseconds(250), [&] { return quit_.load(); });
            }
            continue;
          }
          if (const auto row = lib->track(id)) {
            AnalysisProgress p;
            {
              std::lock_guard<std::mutex> lock(m_);
              current_title_ = row->title;
              p.active = true;
              counts(p);
              p.current_id = id;
              p.current_title = row->title;
            }
            std::lock_guard<std::mutex> hooks(hooks_m_);
            if (hooks_.progress) hooks_.progress(p);
          }
          ran = true;
          if (again) process_again(*lib, id, ok, skipped);
          else process(*lib, id, ok);
        }
      } catch (const std::exception& e) {
        DH_LOG(Warn, "background analysis of track %lld: %s", static_cast<long long>(id), e.what());
        std::lock_guard<std::mutex> lock(m_);
        failed_.insert(id);
        ++failed_count_;
        if (again) ++again_failed_;
      }
      if (ran && !ok && !skipped && hooks_.done) {
        std::lock_guard<std::mutex> hooks(hooks_m_);
        hooks_.done(id, false, 0);
      }
    }
    AnalysisProgress end;
    bool finished_run = false;
    {
      std::lock_guard<std::mutex> lock(m_);
      if (id != 0 && ran) {
        ++done_;
        if (ok) ++ok_count_;
      }
      if (id != 0 && again_later_.erase(id)) {  // asked for during its first analysis: now do it again
        if (!quit_) {
          queue_.push_back(id);
          queued_.insert(id);
          ++total_;
        }
      } else if (id != 0 && ran && again_.erase(id)) {
        ++again_done_;
      }
      active_.erase(id);
      if (current_ == id) {
        current_ = 0;
        current_title_.clear();
      }
      if (queue_.empty() && !scan_requested_ && !scanning_ && active_.empty() && busy_) {
        counts(end);
        finished_run = done_ > 0;
        if (finished_run) reporting_ = true;  // not idle until the end of the run has been told
        reset_counts();
        deferred_.clear();
        claimed_.clear();
      }
    }
    if (finished_run && hooks_.progress) {
      std::lock_guard<std::mutex> hooks(hooks_m_);
      hooks_.progress(end);
    }
    {
      std::lock_guard<std::mutex> lock(m_);
      if (finished_run) reporting_ = false;
      if (queue_.empty() && !scan_requested_ && !scanning_ && active_.empty() && !reporting_) busy_ = false;
    }
    idle_cv_.notify_all();
  }
}

}  // namespace deckhand
