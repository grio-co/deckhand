#pragma once
// Analysis of tracks that enter the library, off the decks: worker threads of their own (lowered priority) decode and
// analyse them, several at once on a machine with the cores for it (one while a deck is playing), and each stores exactly what a deck load stores for an unanalysed track, then fills free hot-cue slots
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
// replace_grid ("Analyse again"): an existing unlocked grid is replaced, and a stored loudness is kept like a key is.
AnalysisState store_analysis(Library& lib, std::int64_t track_id, const TrackAnalysis& a, bool only_if_unanalysed, bool replace_grid = false);

// Automix's default mix-out needs the end of the last sound: tracks analysed before it existed get a cheap level scan.
void ensure_last_sound(Library& lib, std::int64_t track_id, const TrackAudio& audio);

struct AnalysisProgress {
  bool active = false;      // a run is in progress (something queued or in flight)
  int done = 0;             // finished in this run (analysed, skipped or failed)
  int total = 0;            // queued in this run, finished ones included
  int failed = 0;           // of `done`: files that could not be read
  int analysed = 0;         // of `done`: tracks whose analysis was stored by the queue
  int queued = 0;           // waiting (not counting the one in flight)
  std::int64_t current_id = 0;  // the one started last
  std::string current_title;
  // The part of the run asked for with reanalyse().
  int again_total = 0, again_done = 0;
  int again_updated = 0, again_locked = 0, again_playing = 0, again_failed = 0;  // of again_done
  int again_left = 0;  // at the end of a run: asked for, and not analysed (quit, stopped, or gone from the library)
};

class AutoAnalyser {
 public:
  struct Hooks {
    // Any of them may be empty. All are called on a worker thread, one call at a time.
    std::function<bool()> playing;                                           // true: only one worker takes new tracks
    std::function<void(const AnalysisProgress&)> progress;                  // a track starts, and the run ends (active false)
    std::function<void(std::int64_t id, bool ok, int cues_written)> done;   // a track is finished (ok false: it was skipped)
    std::function<void(std::int64_t id)> cues_written;                       // cues were added: decks that hold the track must learn
    std::function<bool(std::int64_t id)> on_playing_deck;                    // true: reanalyse() leaves this track alone
    std::function<void(std::int64_t id)> reanalysed;                         // reanalyse() stored a new result for this track
  };
  // `habit` is shared with the cue.suggest action (may be null). Each worker opens its own connection to `db_path`.
  AutoAnalyser(std::string db_path, HabitCache* habit, Hooks hooks, int workers = 1);
  // How many tracks to analyse at once here: a quarter of the cores, 1 to 3 (each holds a whole decoded track).
  static int default_workers();
  ~AutoAnalyser();
  AutoAnalyser(const AutoAnalyser&) = delete;
  AutoAnalyser& operator=(const AutoAnalyser&) = delete;

  // A track entered the library. Served before the catch-up backlog, in the order given. Any thread.
  void enqueue(std::int64_t track_id);
  // Asks the worker to find every track that was never analysed (no grid, no gain), newest first, and queue them. Any thread.
  void enqueue_unanalysed();
  // Analyse these tracks again, whatever they hold, behind the explicit adds already waiting; the setting that switches
  // the queue off does not apply. A locked grid and a track on a playing deck are skipped; cues, a key and a loudness
  // that are stored stay. A track that is being analysed for the first time right now is done again afterwards. Any thread.
  void reanalyse(const std::vector<std::int64_t>& track_ids);
  // Drops what reanalyse() queued; a track in flight is not stored. What is finished stays. Returns how many waiting
  // tracks were dropped. Any thread.
  int cancel_reanalyse();
  // The deck-load path is analysing this track itself: the queue will not decode it, it only adds the cue suggestions
  // afterwards. Never waits. Returns true when the worker has the track in flight right now.
  bool deck_took(std::int64_t track_id);

  AnalysisProgress progress() const;
  int queue_decodes() const { return decodes_; }  // tracks this queue decoded and analysed itself so far (a deck's own analysis is not counted)
  bool idle() const;  // nothing queued, nothing in flight, no scan pending
  // Waits (steady clock) until idle; false on timeout. For tests and shutdown.
  bool wait_idle(std::chrono::milliseconds timeout) const;
  // Idempotent; the destructor calls it. Waits for the track in flight (it cannot be interrupted), and reports the end
  // of an analyse-again run that it cuts short.
  void stop();

 private:
  void run(int worker);
  void process(Library& lib, std::int64_t id, bool& ok);
  void process_again(Library& lib, std::int64_t id, bool& ok, bool& skipped);
  bool playing_holds(std::int64_t id);
  void counts(AnalysisProgress& p) const;  // m_ held
  void reset_counts();                     // m_ held
  void scan(Library& lib);

  std::string db_path_;
  HabitCache* habit_;
  Hooks hooks_;
  mutable std::mutex m_;
  mutable std::condition_variable cv_, idle_cv_;
  std::deque<std::int64_t> queue_;
  std::size_t fresh_ = 0;  // the first `fresh_` entries are explicit adds, the rest is the backlog
  std::set<std::int64_t> queued_, seen_, failed_, claimed_;
  std::set<std::int64_t> active_;  // in flight
  std::int64_t current_ = 0;
  std::string current_title_;
  std::mutex store_m_, hooks_m_;  // one worker writes the library, or calls a hook, at a time
  bool scan_requested_ = false, scanning_ = false, busy_ = false;
  bool reporting_ = false;  // m_: a worker is telling the end of a run
  std::atomic<bool> quit_{false};
  std::atomic<int> decodes_{0};
  std::map<std::int64_t, int> deferred_;
  std::map<std::int64_t, bool> again_;  // asked for with reanalyse(); true: the queue entry exists only for that
  std::set<std::int64_t> again_later_;  // asked for while its first analysis was in flight: queued again after it
  int again_dropped_ = 0;               // dropped by cancel_reanalyse() in this run
  std::uint64_t cancel_gen_ = 0;
  int again_total_ = 0, again_done_ = 0, again_updated_ = 0, again_locked_ = 0, again_playing_ = 0, again_failed_ = 0;
  int done_ = 0, total_ = 0, failed_count_ = 0, ok_count_ = 0;
  std::vector<std::thread> workers_;
};

}  // namespace deckhand
