#pragma once
// AutoDJ: builds its own playlists from the stored analysis and plays them unattended through automix.
//
// Four parts, each usable (and tested) on its own:
//   - the set builder: chains the library's "what goes well after this?" score along an energy curve into an ordered set,
//     and stores it as an ordinary playlist in the "AutoDJ" folder;
//   - the transition chooser: picks type and length of one transition from what is known about the two tracks;
//   - the action log: what AutoDJ and automix did, newest last, kept for the session;
//   - the director: feeds the play queue one track ahead while automix plays, deciding each next track and transition by
//     the built-in rules or, when a deck has an adviser (an AI agent), by asking it and checking its answer.
//
// Nothing here needs a network: the rules always decide when no adviser is set, when it fails, answers nonsense or is slow.
// An adviser never touches a control; it only chooses among the candidates and transition types it is offered.
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "deckhand/app/automix.hpp"
#include "deckhand/app/play_queue.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/library/suggest.hpp"

namespace deckhand::autodj {

// ---- what AutoDJ knows about a track ------------------------------------------------------------------------------------
struct SetTrack {
  std::int64_t id = 0;
  std::string title, artist, genre, key;
  double bpm = 0;
  double duration_ms = 0;
  double energy = -1;  // 0..1 mean energy from the phrase analysis; -1 = not analysed
  double intro = -1, outro = -1;  // energy of the first and last 16 bars; -1 = unknown
  int rating = 0;
};

struct Candidate {
  SetTrack track;
  double score = 0;  // the suggestion score against the track before it
};

// What the chooser needs to know about two tracks that follow each other.
struct PairFacts {
  bool grid_a = true, grid_b = true;   // both have a beat grid
  double bpm_a = 0, bpm_b = 0;
  double energy_out = -1, energy_in = -1;  // outro of the first, intro of the second; -1 = unknown
  bool key_compatible = true;          // unknown keys count as compatible
  double max_sync_gap_pct = 8;         // AutomixSettings::max_sync_gap_pct
  double default_beats = 16;           // AutomixSettings::transition_beats
};

struct TransitionChoice {
  std::string type;    // crossfade | cut | fade | echo_out | filter
  double beats = 16;
  std::string reason;  // no_grid | tempo_gap | key_clash | energy_up | energy_down | calm | match | default
};
TransitionChoice choose_transition(const PairFacts& f);
// The transition types an adviser may choose from.
const std::vector<std::string>& transition_types();

// Where AutoDJ reads the library. The application's implementation is LibrarySource; tests use a table.
class Source {
 public:
  virtual ~Source() = default;
  // Every track a set may use (those with a tempo), without energy: energy() fills it in for the few that are looked at.
  virtual std::vector<SetTrack> pool() = 0;
  virtual std::optional<SetTrack> track(std::int64_t id) = 0;  // with energy
  // The best tracks to play after `seed`, best first, without those in `exclude`. `relaxed` drops the key filter and
  // allows a wider tempo change, for when the strict search finds nothing.
  virtual std::vector<Candidate> after(std::int64_t seed, const std::vector<std::int64_t>& exclude, std::size_t limit, bool relaxed) = 0;
  // `among` scored against `prev`, best first (tracks the score cannot place keep their order at the end).
  virtual std::vector<Candidate> rank(std::int64_t prev, const std::vector<std::int64_t>& among, std::size_t limit) = 0;
  virtual PairFacts pair(std::int64_t a, std::int64_t b) = 0;
};

// ---- the set builder ------------------------------------------------------------------------------------------------------
struct SetOptions {
  int minutes = 60;                 // target playing time
  int max_tracks = 0;               // 0 = as many as the time needs
  std::int64_t seed_track = 0;      // 0 = chosen by the builder
  std::string curve = "wave";       // flat | rise | peak | wave: how the energy should move over the set
  int choices = 8;                  // how many of the best candidates are weighed against the energy curve at each step
  std::uint32_t variation = 0;      // another number gives another set from the same library
  int min_track_seconds = 60;       // shorter tracks (samples, loops, jingles) are left out; unknown lengths stay; 0 = no limit
};
struct SetPick {
  std::int64_t track_id = 0;
  double score = 0;           // suggestion score against the track before (0 for the first)
  double energy = -1;         // of the track
  double target_energy = 0;   // of the curve at this point
};
struct BuiltSet {
  std::vector<SetPick> picks;
  double minutes = 0;
  double bpm_low = 0, bpm_high = 0;
  std::string genre;  // the most common genre of the set ("" when the tracks have none)
};
bool valid_curve(const std::string& curve);
double curve_energy(const std::string& curve, double t);  // target energy 0..1 at t = 0..1 of the set
BuiltSet build_set(Source& src, const SetOptions& opt);
// "AutoDJ 2026-12-31 House 122-128" (the genre and the tempo range are left out when unknown).
std::string set_name(const BuiltSet& set, const std::string& date);
// Stores the set as an ordinary playlist in the top-level folder "AutoDJ" (created when missing). A name that is taken
// gets " (2)", " (3)"...: an existing playlist is never overwritten. Returns the playlist id (0 for an empty set).
std::int64_t store_set(Library& lib, const BuiltSet& set, const std::string& name);

// The Source over a library connection of its own (give it one that nothing else uses). `playlist_id` 0 = whole library.
class LibrarySource final : public Source {
 public:
  explicit LibrarySource(Library& lib, std::int64_t playlist_id = 0) : lib_(lib), playlist_(playlist_id) {}
  void set_playlist(std::int64_t id);
  // Tracks the test turns down are never offered (the app uses it to leave out tracks whose file is gone). Empty = all.
  void set_playable(std::function<bool(const TrackRow&)> test);
  std::vector<SetTrack> pool() override;
  std::optional<SetTrack> track(std::int64_t id) override;
  std::vector<Candidate> after(std::int64_t seed, const std::vector<std::int64_t>& exclude, std::size_t limit, bool relaxed) override;
  std::vector<Candidate> rank(std::int64_t prev, const std::vector<std::int64_t>& among, std::size_t limit) override;
  PairFacts pair(std::int64_t a, std::int64_t b) override;

 private:
  SetTrack from_row(const TrackRow& r, bool with_energy);
  std::mutex m_;
  Library& lib_;
  std::int64_t playlist_;
  std::function<bool(const TrackRow&)> playable_;
};

// ---- the action log -------------------------------------------------------------------------------------------------------
struct LogEntry {
  std::uint64_t seq = 0;        // rising; set by the log
  std::int64_t wall_ms = 0;     // unix milliseconds; set by the log when 0
  std::string kind;             // move | pick | transition | state | override | problem | agent
  int deck = 0;                 // 1-based; 0 = none
  std::string control;          // move: the control's name in the control table
  double value = 0;             // move: where the control goes (-1 = a toggle)
  double seconds = 0;           // move: how long the move takes (0 = at once)
  std::string what;             // pick: the track's title; transition: start | end; state / override / problem: the text
  std::string type;             // pick, transition: the transition type
  double beats = 0;             // pick, transition: its length
  std::string reason;           // pick: a chooser reason code, or the agent's own words
  std::string who;              // pick, agent: "" = the built-in rules, else the agent's name
};

class ActionLog {
 public:
  explicit ActionLog(std::size_t capacity = 500);
  void add(LogEntry e);
  std::vector<LogEntry> entries(std::size_t limit = 0) const;  // oldest first; limit 0 = all, else the newest `limit`
  std::uint64_t revision() const;                              // seq of the newest entry (0 = empty)
  void clear();
  void set_clock(std::function<std::int64_t()> wall_ms);       // tests

 private:
  mutable std::mutex m_;
  std::size_t cap_;
  std::vector<LogEntry> ring_;
  std::uint64_t seq_ = 0;
  std::function<std::int64_t()> clock_;
};
// The log entry of an automix event (action, transition start / end, override, failed entry, problems); nullopt for events
// that are not worth a line (queue changes, routine state changes).
std::optional<LogEntry> entry_of(const AutomixEvent& e);
// What a glance at the log should show (the status box): the newest move or transition, the newest track pick, and
// the failure of that deck's agent just before it, if any (the pick was then made by the rules instead).
struct LogSummary {
  std::optional<LogEntry> doing, pick, problem;
};
LogSummary summarize(const std::vector<LogEntry>& oldest_first);
// One plain English line for the application log file (the window translates entries itself).
std::string plain_line(const LogEntry& e);

// ---- advisers (AI agents) -----------------------------------------------------------------------------------------------------
struct AdviceRequest {
  int deck = 0;                        // 1-based: the deck the chosen track will play on
  SetTrack current;                    // the track it follows
  std::vector<Candidate> candidates;   // what may be chosen; the first is the rules' own choice
  std::vector<std::string> types;      // transition types that may be chosen
  TransitionChoice rule;               // what the rules would do for candidates[0]
};
struct Advice {
  std::int64_t track_id = 0;
  std::string type;
  double beats = 0;
  std::string reason;
};
class Adviser {
 public:
  virtual ~Adviser() = default;
  virtual std::string name() const = 0;
  // May block (network): called on a thread of its own. False with `error` when no usable answer came.
  virtual bool advise(const AdviceRequest& rq, Advice& out, std::string& error) = 0;
};
// Checks an adviser's answer against what it was offered and tidies it: the track must be a candidate; an unknown type
// becomes the rules' type; the length is brought to 4, 8, 16 or 32 beats; the reason loses control characters and is cut
// to 200 bytes. False (with `error`) when the track is not one of the candidates.
bool check_advice(const AdviceRequest& rq, Advice& a, std::string& error);

// ---- the director --------------------------------------------------------------------------------------------------------------
struct Status {
  bool running = false;
  std::size_t remaining = 0;     // tracks of the set not yet queued
  std::int64_t playlist_id = 0;  // the playlist being played (0 = none)
  int asking_deck = 0;           // 1-based deck whose agent is being asked right now; 0 = nobody
  std::string note;              // why it stopped, or the last problem
};

class Director {
 public:
  // The objects must outlive the director. `now_ms` is a monotonic clock (tests pass their own).
  Director(AutomixService& automix, PlayQueue& queue, Source& source, ActionLog& log, std::function<std::int64_t()> now_ms = {});
  ~Director();

  // Who decides what plays on a deck (0-based): null = the built-in rules.
  void set_adviser(int deck, std::shared_ptr<Adviser> adviser);
  void set_advice_timeout_ms(std::int64_t ms);  // how long an agent may take before the rules decide (default 20 s)

  // Plays `tracks` in this order (an adviser may reorder what is left). The upcoming queue entries are replaced and
  // automix is started. False with `error` when there is nothing to play or automix will not start.
  bool start(const std::vector<std::int64_t>& tracks, std::int64_t playlist_id, std::string& error);
  void stop(bool stop_automix = true);
  Status status() const;
  void tick();  // call regularly from the thread that ticks automix

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace deckhand::autodj
