#include "deckhand/app/auto_analyse.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <memory>

#include "deckhand/analysis/analysis.hpp"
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

AnalysisState store_analysis(Library& lib, std::int64_t track_id, const TrackAnalysis& a, bool only_if_unanalysed) {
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
  if (st.grid.empty() && a.has_grid && !st.grid_locked) {  // a locked grid is never replaced by analysis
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
  if (a.has_gain) {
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
    fresh_ = 0;
  }
  cv_.notify_all();
  idle_cv_.notify_all();
  for (std::thread& w : workers_)
    if (w.joinable()) w.join();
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
  p.done = done_;
  p.total = total_;
  p.failed = failed_count_;
  p.analysed = ok_count_;
  p.queued = static_cast<int>(queue_.size());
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
    if (!std::filesystem::exists(row->path)) error = "file not found";
    else audio = decode_file(row->path, error);
    if (!audio) {
      DH_LOG(Warn, "not analysed (%s): %s", row->path.c_str(), error.c_str());
      std::lock_guard<std::mutex> lock(m_);
      failed_.insert(id);
      ++failed_count_;
      return;
    }
    if (quit_) return;
    const TrackAnalysis a = analyse_track(*audio);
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
    if (id != 0) {
      try {
        if (lib->setting(kSetting, "1") == "0") {  // switched off: forget the queue
          std::lock_guard<std::mutex> lock(m_);
          queue_.clear();
          queued_.clear();
          fresh_ = 0;
          total_ = done_ = failed_count_ = ok_count_ = 0;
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
          if (defer && needs_analysis(*lib, id)) {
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
              p.done = done_;
              p.total = total_;
              p.failed = failed_count_;
              p.analysed = ok_count_;
              p.queued = static_cast<int>(queue_.size());
              p.current_id = id;
              p.current_title = row->title;
            }
            std::lock_guard<std::mutex> hooks(hooks_m_);
            if (hooks_.progress) hooks_.progress(p);
          }
          ran = true;
          process(*lib, id, ok);
        }
      } catch (const std::exception& e) {
        DH_LOG(Warn, "background analysis of track %lld: %s", static_cast<long long>(id), e.what());
        std::lock_guard<std::mutex> lock(m_);
        failed_.insert(id);
        ++failed_count_;
      }
      if (ran && !ok && hooks_.done) {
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
      active_.erase(id);
      if (current_ == id) {
        current_ = 0;
        current_title_.clear();
      }
      if (queue_.empty() && !scan_requested_ && !scanning_ && active_.empty() && busy_) {
        end.done = done_;
        end.total = total_;
        end.failed = failed_count_;
        end.analysed = ok_count_;
        finished_run = done_ > 0;
        if (finished_run) reporting_ = true;  // not idle until the end of the run has been told
        done_ = total_ = failed_count_ = ok_count_ = 0;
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
