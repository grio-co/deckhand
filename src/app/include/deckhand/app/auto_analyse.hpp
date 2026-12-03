#pragma once
// Analysis of tracks that enter the library, off the decks: one worker thread of its own decodes and analyses them one at
// a time (lowered priority), stores exactly what a deck load stores for an unanalysed track, then fills free hot-cue slots
// with the cue suggestions. `store_analysis` is the one piece of code both this worker and the deck-load path use, so they
// cannot drift apart. Setting `library.analyse_on_add` (default on) turns the queue off.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "deckhand/app/cue_suggest.hpp"
#include "deckhand/audio/track.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/services/track_analysis.hpp"

namespace deckhand {

// What the library holds for a track after its analysis was stored (read back, so a grid or key the user set meanwhile wins).
struct AnalysisState {
  std::vector<BeatSection> grid;
  bool grid_locked = false;
  std::string key;
  std::optional<double> gain;
  bool grid_written = false;  // the analysis grid and tempo were stored by this call
  double bpm = 0;             // the tempo stored with it (grid_written only)
  bool stored = false;        // anything was written
};

// True when the deck-load path (and the queue) would analyse this track: no grid or no loudness stored.
bool needs_analysis(Library& lib, std::int64_t track_id);

// Stores an analysis result the way a deck load always has: load cue and first/last sound, grid and tempo (a locked grid or
// an existing one is never replaced), key (only when empty), phrases, gain. The state is re-read from the library first.
// only_if_unanalysed: write nothing when the track is no longer unanalysed (another thread stored first).
AnalysisState store_analysis(Library& lib, std::int64_t track_id, const TrackAnalysis& a, bool only_if_unanalysed);

// Automix's default mix-out needs the end of the last sound: tracks analysed before it existed get a cheap level scan.
void ensure_last_sound(Library& lib, std::int64_t track_id, const TrackAudio& audio);

struct AnalysisProgress {
  bool active = false;      // a run is in progress (something queued or in flight)
  int done = 0;             // finished in this run (analysed, skipped or failed)
  int total = 0;            // queued in this run, finished ones included
  int failed = 0;           // of `done`: files that could not be read
  int analysed = 0;         // of `done`: tracks whose analysis was stored by the queue
  int queued = 0;           // waiting (not counting the one in flight)
  std::int64_t current_id = 0;
  std::string current_title;
};

class AutoAnalyser {
 public:
  struct Hooks {
    // Any of them may be empty. All are called on the worker thread.
    std::function<void(const AnalysisProgress&)> progress;                  // a track starts, and the run ends (active false)
    std::function<void(std::int64_t id, bool ok, int cues_written)> done;   // a track is finished (ok false: it was skipped)
    std::function<void(std::int64_t id)> cues_written;                       // cues were added: decks that hold the track must learn
  };
  // `habit` is shared with the cue.suggest action (may be null). The worker opens its own connection to `db_path`.
  AutoAnalyser(std::string db_path, HabitCache* habit, Hooks hooks);
  ~AutoAnalyser();
  AutoAnalyser(const AutoAnalyser&) = delete;
  AutoAnalyser& operator=(const AutoAnalyser&) = delete;

  // A track entered the library. Served before the catch-up backlog, in the order given. Any thread.
  void enqueue(std::int64_t track_id);
  // Asks the worker to find every track that was never analysed (no grid, no gain), newest first, and queue them. Any thread.
  void enqueue_unanalysed();
  // The deck-load path is analysing this track itself: the queue will not decode it, it only adds the cue suggestions
  // afterwards. Never waits. Returns true when the worker has the track in flight right now.
  bool deck_took(std::int64_t track_id);

  AnalysisProgress progress() const;
  int queue_decodes() const { return decodes_; }  // tracks this queue decoded and analysed itself so far (a deck's own analysis is not counted)
  bool idle() const;  // nothing queued, nothing in flight, no scan pending
  // Waits (steady clock) until idle; false on timeout. For tests and shutdown.
  bool wait_idle(std::chrono::milliseconds timeout) const;
  void stop();  // idempotent; the destructor calls it. Waits for the track in flight (it cannot be interrupted).

 private:
  void run();
  void process(Library& lib, std::int64_t id, bool& ok);
  void scan(Library& lib);

  std::string db_path_;
  HabitCache* habit_;
  Hooks hooks_;
  mutable std::mutex m_;
  mutable std::condition_variable cv_, idle_cv_;
  std::deque<std::int64_t> queue_;
  std::size_t fresh_ = 0;  // the first `fresh_` entries are explicit adds, the rest is the backlog
  std::set<std::int64_t> queued_, seen_, failed_, claimed_;
  std::int64_t current_ = 0;
  std::string current_title_;
  bool scan_requested_ = false, busy_ = false;
  std::atomic<bool> quit_{false};
  std::atomic<int> decodes_{0};
  std::map<std::int64_t, int> deferred_;
  int done_ = 0, total_ = 0, failed_count_ = 0, ok_count_ = 0;
  std::thread worker_;
};

}  // namespace deckhand
