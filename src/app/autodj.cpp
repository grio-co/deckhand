// AutoDJ: the set builder, the transition chooser, the action log and the director (see autodj.hpp).
#include "deckhand/app/autodj.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <set>
#include <thread>
#include <unordered_map>

#include "deckhand/log/log.hpp"

namespace deckhand::autodj {

namespace {

constexpr double kPi = 3.14159265358979323846;

// A small deterministic hash (splitmix64), for the builder's variation: no global random state, the same on every platform.
std::uint64_t mix64(std::uint64_t x) {
  x += 0x9e3779b97f4a7c15ull;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}
// 0..1 from a track id and the variation number.
double jitter(std::int64_t id, std::uint32_t variation) {
  return static_cast<double>(mix64(static_cast<std::uint64_t>(id) * 0x100000001b3ull + variation) >> 11) / static_cast<double>(1ull << 53);
}

std::string fmt_num(double v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%g", v);
  return buf;
}

std::int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::int64_t wall_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

// ---- the transition chooser ---------------------------------------------------------------------------------------------

const std::vector<std::string>& transition_types() {
  static const std::vector<std::string> kTypes = {"crossfade", "filter", "echo_out", "fade", "cut"};
  return kTypes;
}

TransitionChoice choose_transition(const PairFacts& f) {
  TransitionChoice c;
  c.beats = f.default_beats > 0 ? f.default_beats : 16;
  if (!f.grid_a || !f.grid_b || f.bpm_a <= 0 || f.bpm_b <= 0) {  // nothing to count beats with: fade one out, the other in
    c.type = "fade";
    c.reason = "no_grid";
    return c;
  }
  const double gap = std::fabs(f.bpm_a / f.bpm_b - 1.0) * 100.0;
  if (gap > f.max_sync_gap_pct) {  // too far apart to beat-match: leave on an echo when there is energy to carry it
    const bool lively = f.energy_out < 0 || f.energy_out >= 0.55;
    c.type = lively ? "echo_out" : "fade";
    c.beats = lively ? 8 : c.beats;
    c.reason = "tempo_gap";
    return c;
  }
  if (!f.key_compatible) {  // the keys clash: a short blend, with the outgoing track thinned out by its filter
    c.type = "filter";
    c.beats = 8;
    c.reason = "key_clash";
    return c;
  }
  if (f.energy_out >= 0 && f.energy_in >= 0) {
    const double rise = f.energy_in - f.energy_out;
    if (rise > 0.2) {  // the next one hits harder: sweep the old one away under it
      c.type = "filter";
      c.beats = 16;
      c.reason = "energy_up";
      return c;
    }
    if (rise < -0.2) {  // coming down: a long, gentle blend
      c.type = "crossfade";
      c.beats = 32;
      c.reason = "energy_down";
      return c;
    }
    if (f.energy_out < 0.35 && f.energy_in < 0.35) {
      c.type = "crossfade";
      c.beats = 32;
      c.reason = "calm";
      return c;
    }
    c.type = "crossfade";
    c.reason = "match";
    return c;
  }
  c.type = "crossfade";
  c.reason = "default";
  return c;
}

// ---- the set builder ----------------------------------------------------------------------------------------------------

bool valid_curve(const std::string& curve) { return curve == "flat" || curve == "rise" || curve == "peak" || curve == "wave"; }

double curve_energy(const std::string& curve, double t) {
  t = std::clamp(t, 0.0, 1.0);
  if (curve == "flat") return 0.6;
  if (curve == "rise") return 0.35 + 0.5 * t;
  if (curve == "peak") return 0.4 + 0.5 * std::sin(kPi * t);
  return 0.6 + 0.2 * std::sin(2 * kPi * 1.5 * t - kPi / 2);  // wave: starts low, three crests every two sets' worth of time
}

BuiltSet build_set(Source& src, const SetOptions& opt_in) {
  SetOptions opt = opt_in;
  if (!valid_curve(opt.curve)) opt.curve = "wave";
  opt.minutes = std::clamp(opt.minutes, 5, 24 * 60);
  opt.choices = std::clamp(opt.choices, 1, 50);
  BuiltSet out;
  std::vector<SetTrack> pool = src.pool();
  pool.erase(std::remove_if(pool.begin(), pool.end(), [](const SetTrack& t) { return t.bpm <= 0 || t.id <= 0; }), pool.end());
  // Samples and loops carry a tempo too, but they are not songs: they are never picked, first or later.
  const double min_ms = std::max(0, opt.min_track_seconds) * 1000.0;
  const auto too_short = [&](const SetTrack& t) { return t.duration_ms > 0 && t.duration_ms < min_ms; };
  std::vector<std::int64_t> avoid;  // what the source must not offer: the short ones, then every pick
  for (const SetTrack& t : pool)
    if (too_short(t)) avoid.push_back(t.id);
  pool.erase(std::remove_if(pool.begin(), pool.end(), too_short), pool.end());
  if (pool.empty()) return out;
  std::unordered_map<std::int64_t, SetTrack> known;
  const auto full = [&](std::int64_t id) -> const SetTrack* {
    const auto it = known.find(id);
    if (it != known.end()) return &it->second;
    std::optional<SetTrack> t = src.track(id);
    if (!t) return nullptr;
    return &known.emplace(id, std::move(*t)).first->second;
  };
  const double target_ms = opt.minutes * 60000.0;
  // An estimate of how many tracks the set will have, so the curve can be read before the length is known.
  double mean_ms = 0;
  for (const SetTrack& t : pool) mean_ms += t.duration_ms > 0 ? t.duration_ms : 240000.0;
  mean_ms = std::max(30000.0, mean_ms / static_cast<double>(pool.size()));
  std::size_t expect = static_cast<std::size_t>(std::max(1.0, std::round(target_ms / mean_ms)));
  if (opt.max_tracks > 0) expect = std::min(expect, static_cast<std::size_t>(opt.max_tracks));
  expect = std::min(expect, pool.size());

  // ---- the first track: the given one, else the best-rated of those closest to where the curve starts ----
  std::int64_t first = 0;
  if (opt.seed_track > 0 && full(opt.seed_track) && full(opt.seed_track)->bpm > 0 && !too_short(*full(opt.seed_track))) first = opt.seed_track;
  if (first == 0) {
    std::vector<SetTrack> head = pool;
    std::stable_sort(head.begin(), head.end(), [](const SetTrack& a, const SetTrack& b) { return a.rating != b.rating ? a.rating > b.rating : a.id < b.id; });
    if (head.size() > 40) head.resize(40);  // energy is read for these only
    const double want = curve_energy(opt.curve, 0);
    double best = 1e9;
    for (const SetTrack& h : head) {
      const SetTrack* t = full(h.id);
      if (!t) continue;
      const double e = t->energy >= 0 ? t->energy : 0.5;
      const double cost = std::fabs(e - want) + (opt.variation ? 0.3 * jitter(t->id, opt.variation) : 0.0);
      if (cost < best - 1e-12) {
        best = cost;
        first = t->id;
      }
    }
    if (first == 0) first = pool.front().id;
  }

  std::vector<std::int64_t> used;
  double total_ms = 0;
  const auto take = [&](std::int64_t id, double score, double target) {
    const SetTrack* t = full(id);
    SetPick p;
    p.track_id = id;
    p.score = score;
    p.energy = t ? t->energy : -1;
    p.target_energy = target;
    out.picks.push_back(p);
    used.push_back(id);
    avoid.push_back(id);
    total_ms += t && t->duration_ms > 0 ? t->duration_ms : mean_ms;
  };
  take(first, 0, curve_energy(opt.curve, 0));
  while (total_ms < target_ms && used.size() < pool.size() && (opt.max_tracks <= 0 || static_cast<int>(used.size()) < opt.max_tracks)) {
    const std::size_t want_n = static_cast<std::size_t>(opt.choices);
    std::vector<Candidate> cands = src.after(used.back(), avoid, want_n, false);
    if (cands.empty()) cands = src.after(used.back(), avoid, want_n, true);
    // A source may still offer a short track the pool never listed.
    cands.erase(std::remove_if(cands.begin(), cands.end(), [&](const Candidate& c) {
                  const SetTrack* ft = full(c.track.id);
                  return too_short(ft ? *ft : c.track);
                }), cands.end());
    if (cands.empty()) break;  // nothing mixes after this one: the set ends here
    if (cands.size() > want_n) cands.resize(want_n);
    const double t = expect > 1 ? std::min(1.0, static_cast<double>(used.size()) / static_cast<double>(expect - 1)) : 1.0;
    const double want = curve_energy(opt.curve, t);
    const Candidate* best = nullptr;
    double best_value = -1e18;
    for (const Candidate& c : cands) {
      const SetTrack* ft = full(c.track.id);
      const double e = ft && ft->energy >= 0 ? ft->energy : (c.track.energy >= 0 ? c.track.energy : -1);
      // The suggestion score is 0..~150; an energy miss of 0.5 costs as much as 40 points of it.
      double value = c.score - (e >= 0 ? 80.0 * std::fabs(e - want) : 0.0);
      if (opt.variation) value += 6.0 * jitter(c.track.id, opt.variation);
      if (value > best_value + 1e-12) {
        best_value = value;
        best = &c;
      }
    }
    take(best->track.id, best->score, want);
  }

  // ---- summary: playing time, tempo range, the most common genre ----
  out.minutes = total_ms / 60000.0;
  std::map<std::string, int> genres;
  for (const SetPick& p : out.picks) {
    const SetTrack* t = full(p.track_id);
    if (!t) continue;
    if (t->bpm > 0) {
      out.bpm_low = out.bpm_low == 0 ? t->bpm : std::min(out.bpm_low, t->bpm);
      out.bpm_high = std::max(out.bpm_high, t->bpm);
    }
    if (!t->genre.empty()) ++genres[t->genre];
  }
  int most = 0;
  for (const auto& [g, n] : genres)
    if (n > most) {
      most = n;
      out.genre = g;
    }
  return out;
}

std::string set_name(const BuiltSet& set, const std::string& date) {
  std::string name = "AutoDJ";
  if (!date.empty()) name += " " + date;
  if (!set.genre.empty()) name += " " + set.genre;
  if (set.bpm_low > 0) {
    const long lo = std::lround(std::floor(set.bpm_low)), hi = std::lround(std::ceil(set.bpm_high));
    name += " " + std::to_string(lo);
    if (hi > lo) name += "-" + std::to_string(hi);
  }
  return name;
}

std::int64_t store_set(Library& lib, const BuiltSet& set, const std::string& name_in) {
  if (set.picks.empty()) return 0;
  const std::string base = name_in.empty() ? std::string("AutoDJ") : name_in;
  std::int64_t folder = 0;
  std::set<std::string> taken;
  const std::vector<PlaylistNode> nodes = lib.playlists();
  for (const PlaylistNode& n : nodes)
    if (n.parent == 0 && n.is_folder && n.name == "AutoDJ") {
      folder = n.id;
      break;
    }
  if (folder == 0) folder = lib.create_playlist(0, "AutoDJ", true);
  for (const PlaylistNode& n : nodes)
    if (n.parent == folder) taken.insert(n.name);
  std::string name = base;
  for (int i = 2; taken.count(name); ++i) name = base + " (" + std::to_string(i) + ")";
  const std::int64_t id = lib.create_playlist(folder, name, false);
  std::vector<std::int64_t> ids;
  for (const SetPick& p : set.picks) ids.push_back(p.track_id);
  lib.set_playlist_tracks(id, ids);
  return id;
}

// ---- the library as a source --------------------------------------------------------------------------------------------

void LibrarySource::set_playlist(std::int64_t id) {
  std::lock_guard<std::mutex> lock(m_);
  playlist_ = id;
}

void LibrarySource::set_playable(std::function<bool(const TrackRow&)> test) {
  std::lock_guard<std::mutex> lock(m_);
  playable_ = std::move(test);
}

SetTrack LibrarySource::from_row(const TrackRow& r, bool with_energy) {
  SetTrack t;
  t.id = r.id;
  t.title = r.title;
  t.artist = r.artist;
  t.genre = r.genre;
  t.key = r.key;
  t.bpm = r.bpm;
  t.duration_ms = static_cast<double>(r.duration_ms);
  t.rating = r.rating;
  if (with_energy) {
    if (const std::optional<EnergySummary> e = lib_.energy_summary(r.id)) {
      t.energy = e->avg;
      t.intro = e->intro;
      t.outro = e->outro;
    }
  }
  return t;
}

std::vector<SetTrack> LibrarySource::pool() {
  std::lock_guard<std::mutex> lock(m_);
  std::vector<SetTrack> out;
  for (const TrackRow& r : lib_.tracks(playlist_, ""))
    if (r.bpm > 0 && (!playable_ || playable_(r))) out.push_back(from_row(r, false));
  return out;
}

std::optional<SetTrack> LibrarySource::track(std::int64_t id) {
  std::lock_guard<std::mutex> lock(m_);
  const std::optional<TrackRow> r = lib_.track(id);
  if (!r) return std::nullopt;
  return from_row(*r, true);
}

std::vector<Candidate> LibrarySource::after(std::int64_t seed, const std::vector<std::int64_t>& exclude, std::size_t limit, bool relaxed) {
  std::lock_guard<std::mutex> lock(m_);
  NextTrackOptions o;
  o.weights = lib_.suggest_weights();
  o.playlist_id = playlist_;
  o.exclude.insert(exclude.begin(), exclude.end());
  o.limit = limit;
  if (relaxed) {
    o.harmonic_only = false;
    o.max_pitch = 0.16;
  }
  std::vector<Candidate> out;
  for (const NextTrack& n : lib_.suggest(seed, o)) {
    const std::optional<TrackRow> r = lib_.track(n.track_id);
    if (!r || r->bpm <= 0 || (playable_ && !playable_(*r))) continue;
    Candidate c;
    c.track = from_row(*r, true);
    c.score = n.score;
    out.push_back(std::move(c));
  }
  return out;
}

std::vector<Candidate> LibrarySource::rank(std::int64_t prev, const std::vector<std::int64_t>& among, std::size_t limit) {
  std::lock_guard<std::mutex> lock(m_);
  std::vector<Candidate> out;
  if (among.empty() || limit == 0) return out;
  const std::set<std::int64_t> wanted(among.begin(), among.end());
  NextTrackOptions o;
  o.weights = lib_.suggest_weights();
  o.harmonic_only = false;
  o.max_pitch = 0.5;
  o.limit = 100000;
  std::set<std::int64_t> placed;
  for (const NextTrack& n : lib_.suggest(prev, o)) {
    if (out.size() >= limit) break;
    if (!wanted.count(n.track_id)) continue;
    const std::optional<TrackRow> r = lib_.track(n.track_id);
    if (!r) continue;
    Candidate c;
    c.track = from_row(*r, true);
    c.score = n.score;
    out.push_back(std::move(c));
    placed.insert(n.track_id);
  }
  for (const std::int64_t id : among) {  // what the score could not place (tempo too far off) keeps its order at the end
    if (out.size() >= limit) break;
    if (placed.count(id)) continue;
    const std::optional<TrackRow> r = lib_.track(id);
    if (!r) continue;
    Candidate c;
    c.track = from_row(*r, true);
    out.push_back(std::move(c));
    placed.insert(id);
  }
  return out;
}

PairFacts LibrarySource::pair(std::int64_t a, std::int64_t b) {
  std::lock_guard<std::mutex> lock(m_);
  PairFacts f;
  const std::optional<TrackRow> ra = lib_.track(a), rb = lib_.track(b);
  if (!ra || !rb) return f;
  f.bpm_a = ra->bpm;
  f.bpm_b = rb->bpm;
  f.grid_a = ra->bpm > 0;
  f.grid_b = rb->bpm > 0;
  if (const std::optional<EnergySummary> e = lib_.energy_summary(a)) f.energy_out = e->outro;
  if (const std::optional<EnergySummary> e = lib_.energy_summary(b)) f.energy_in = e->intro;
  // The key relation comes from the suggestion score: its key factor is 0 for keys that do not mix.
  NextTrackOptions o;
  o.weights = lib_.suggest_weights();
  o.harmonic_only = false;
  o.max_pitch = 0.5;
  o.limit = 100000;
  for (const NextTrack& n : lib_.suggest(a, o)) {
    if (n.track_id != b) continue;
    for (const NextTrackFactor& k : n.factors)
      if (k.id == "key") f.key_compatible = k.value > 0.0;
    break;
  }
  return f;
}

// ---- the action log -----------------------------------------------------------------------------------------------------

ActionLog::ActionLog(std::size_t capacity) : cap_(std::max<std::size_t>(1, capacity)) {}

void ActionLog::set_clock(std::function<std::int64_t()> wall) {
  std::lock_guard<std::mutex> lock(m_);
  clock_ = std::move(wall);
}

void ActionLog::add(LogEntry e) {
  std::lock_guard<std::mutex> lock(m_);
  e.seq = ++seq_;
  if (e.wall_ms == 0) e.wall_ms = clock_ ? clock_() : wall_ms();
  if (ring_.size() >= cap_) ring_.erase(ring_.begin());
  ring_.push_back(std::move(e));
}

std::vector<LogEntry> ActionLog::entries(std::size_t limit) const {
  std::lock_guard<std::mutex> lock(m_);
  if (limit == 0 || limit >= ring_.size()) return ring_;
  return std::vector<LogEntry>(ring_.end() - static_cast<std::ptrdiff_t>(limit), ring_.end());
}

std::uint64_t ActionLog::revision() const {
  std::lock_guard<std::mutex> lock(m_);
  return seq_;
}

void ActionLog::clear() {
  std::lock_guard<std::mutex> lock(m_);
  ring_.clear();
}

std::optional<LogEntry> entry_of(const AutomixEvent& e) {
  const auto text = [&](const char* k) {
    const auto it = e.text.find(k);
    return it == e.text.end() ? std::string() : it->second;
  };
  const auto num = [&](const char* k) {
    const auto it = e.num.find(k);
    return it == e.num.end() ? 0.0 : it->second;
  };
  LogEntry l;
  if (e.type == "automix.action") {
    l.kind = "move";
    l.deck = static_cast<int>(num("deck"));
    l.control = text("control");
    l.value = num("value");
    l.seconds = num("seconds");
    if (l.control.empty()) return std::nullopt;
    if (l.control.rfind("mixer.", 0) == 0) l.deck = 0;
    return l;
  }
  if (e.type == "automix.transition_start" || e.type == "automix.transition_end") {
    l.kind = "transition";
    l.what = e.type == "automix.transition_start" ? "start" : "end";
    l.deck = static_cast<int>(num("to_deck"));
    l.type = text("type");
    l.beats = num("beats");
    return l;
  }
  if (e.type == "automix.override") {
    l.kind = "override";
    l.what = text("control");
    return l;
  }
  if (e.type == "automix.entry_failed") {
    l.kind = "problem";
    l.what = text("reason");
    return l;
  }
  if (e.type == "automix.finished") {
    l.kind = "state";
    l.what = "finished";
    l.reason = text("reason");
    return l;
  }
  if (e.type == "automix.state") {
    const std::string s = text("state");
    if (s == "yielded" || s == "paused") {
      l.kind = "state";
      l.what = s;
      l.reason = text("note");
      return l;
    }
  }
  return std::nullopt;
}

LogSummary summarize(const std::vector<LogEntry>& oldest_first) {
  LogSummary out;
  bool settled = false;  // looked at everything between the newest pick and the one before it
  for (auto it = oldest_first.rbegin(); it != oldest_first.rend(); ++it) {
    if (!out.doing && (it->kind == "move" || it->kind == "transition")) out.doing = *it;
    if (!out.pick) {
      if (it->kind == "pick") out.pick = *it;
    } else if (!settled) {
      if (it->kind == "pick") settled = true;
      else if (it->kind == "agent" && it->deck == out.pick->deck && !out.problem) out.problem = *it;  // why the rules chose instead
    }
    if (it->kind == "state" && it->what == "started") break;  // nothing from an earlier run
    if (out.doing && out.pick && settled) break;
  }
  return out;
}

std::string plain_line(const LogEntry& e) {
  const std::string deck = e.deck > 0 ? "deck " + std::to_string(e.deck) + ": " : std::string();
  if (e.kind == "move") {
    std::string s = deck + e.control;
    if (e.value >= 0) s += " -> " + fmt_num(std::round(e.value * 100) / 100);
    if (e.seconds > 0) s += " over " + fmt_num(std::round(e.seconds * 10) / 10) + " s";
    return s;
  }
  if (e.kind == "pick") {
    std::string s = deck + "next \"" + e.what + "\", " + e.type + " " + fmt_num(e.beats) + " beats";
    s += e.who.empty() ? " (rules: " + e.reason + ")" : " (" + e.who + ": " + e.reason + ")";
    return s;
  }
  if (e.kind == "transition") return deck + "transition " + e.what + (e.type.empty() ? "" : " (" + e.type + ")");
  if (e.kind == "agent") return deck + e.who + ": " + e.what;
  std::string s = e.kind + ": " + e.what;
  if (!e.reason.empty()) s += " (" + e.reason + ")";
  return s;
}

// ---- advice -------------------------------------------------------------------------------------------------------------

bool check_advice(const AdviceRequest& rq, Advice& a, std::string& error) {
  const bool offered = std::any_of(rq.candidates.begin(), rq.candidates.end(), [&](const Candidate& c) { return c.track.id == a.track_id; });
  if (!offered) {
    error = "the answer names a track that was not offered";
    return false;
  }
  if (std::find(rq.types.begin(), rq.types.end(), a.type) == rq.types.end()) a.type = rq.rule.type;
  if (!(a.beats > 0)) a.beats = rq.rule.beats;
  double best = 16;
  for (const double b : {4.0, 8.0, 16.0, 32.0})
    if (std::fabs(b - a.beats) < std::fabs(best - a.beats)) best = b;
  a.beats = best;
  std::string clean;
  for (const char ch : a.reason) {
    const unsigned char u = static_cast<unsigned char>(ch);
    clean += (u < 0x20 || u == 0x7f) ? ' ' : ch;
  }
  if (clean.size() > 200) {
    std::size_t cut = 200;
    while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80) --cut;  // never inside a UTF-8 character
    clean.resize(cut);
  }
  a.reason = clean;
  return true;
}

// ---- the director -------------------------------------------------------------------------------------------------------

namespace {
// An agent's answer, shared between the director and the thread that waits for it: the thread may outlive both.
struct Asked {
  std::mutex m;
  bool done = false, ok = false;
  Advice advice;
  std::string error;
};
}  // namespace

struct Director::Impl {
  AutomixService& automix;
  PlayQueue& queue;
  Source& source;
  ActionLog& log;
  std::function<std::int64_t()> now;

  mutable std::mutex m;
  bool running = false;
  std::vector<std::int64_t> remaining;
  std::int64_t playlist_id = 0;
  std::int64_t last_fed = 0;       // the track queued last
  int last_deck = -1;              // the deck it plays on (0-based); -1 = not known yet
  std::string note;
  std::shared_ptr<Adviser> advisers[kMaxDecks];
  std::int64_t timeout_ms = 20000;
  bool saved_endless = false, have_saved = false;

  // a question to an agent that is under way
  std::shared_ptr<Asked> asked;
  AdviceRequest asked_rq;
  std::string asked_name;
  std::int64_t asked_at = 0;

  Impl(AutomixService& a, PlayQueue& q, Source& s, ActionLog& l, std::function<std::int64_t()> n)
      : automix(a), queue(q), source(s), log(l), now(n ? std::move(n) : std::function<std::int64_t()>(steady_ms)) {}

  void say(const std::string& kind, const std::string& what, const std::string& reason = {}) {
    LogEntry e;
    e.kind = kind;
    e.what = what;
    e.reason = reason;
    DH_LOG(Info, "autodj: %s", plain_line(e).c_str());
    log.add(std::move(e));
  }

  // The deck the next queued track will play on: the other one than the track before it.
  int next_deck(const AutomixStatus& st) const {
    if (st.next_track == last_fed && st.next_deck >= 0) return st.next_deck ^ 1;
    if (st.current_track == last_fed && st.current_deck >= 0) return st.current_deck ^ 1;
    if (last_deck >= 0) return last_deck ^ 1;
    return st.current_deck >= 0 ? st.current_deck ^ 1 : 1;
  }

  // Queues `id` to follow the last track, mixed in as `c` says.
  void feed(std::int64_t id, const TransitionChoice& c, int deck, const std::string& who, const std::string& reason) {
    remaining.erase(std::remove(remaining.begin(), remaining.end(), id), remaining.end());
    const QueueAdd added = queue.add_end({id}, true);
    if (added.entry_ids.empty()) return;
    automix.set_transition_hint(added.entry_ids.front(), c.type, c.beats);
    LogEntry e;
    e.kind = "pick";
    e.deck = deck + 1;
    const std::optional<SetTrack> t = source.track(id);
    e.what = t ? (t->artist.empty() ? t->title : t->artist + " - " + t->title) : "#" + std::to_string(id);
    e.type = c.type;
    e.beats = c.beats;
    e.who = who;
    e.reason = reason;
    DH_LOG(Info, "autodj: %s", plain_line(e).c_str());
    log.add(std::move(e));
    last_fed = id;
    last_deck = deck;
  }

  TransitionChoice rule_for(std::int64_t prev, std::int64_t next) {
    PairFacts f = source.pair(prev, next);
    const AutomixSettings s = automix.settings();
    f.max_sync_gap_pct = s.max_sync_gap_pct;
    f.default_beats = s.transition_beats;
    return choose_transition(f);
  }

  void decide(const AutomixStatus& st) {
    if (remaining.empty()) return;
    const int deck = next_deck(st);
    const std::int64_t next = remaining.front();
    const TransitionChoice rule = rule_for(last_fed, next);
    const std::shared_ptr<Adviser> adviser = deck >= 0 && deck < kMaxDecks ? advisers[deck] : nullptr;
    if (!adviser || remaining.size() < 2) {  // nothing to choose between: the agent is not asked
      feed(next, rule, deck, {}, rule.reason);
      return;
    }
    AdviceRequest rq;
    rq.deck = deck + 1;
    if (const std::optional<SetTrack> cur = source.track(last_fed)) rq.current = *cur;
    rq.candidates = source.rank(last_fed, remaining, 8);
    // The rules' choice is always offered, and first.
    const auto it = std::find_if(rq.candidates.begin(), rq.candidates.end(), [&](const Candidate& c) { return c.track.id == next; });
    if (it == rq.candidates.end()) {
      Candidate c;
      if (const std::optional<SetTrack> t = source.track(next)) c.track = *t;
      c.track.id = next;
      rq.candidates.insert(rq.candidates.begin(), std::move(c));
      if (rq.candidates.size() > 8) rq.candidates.pop_back();
    } else {
      std::rotate(rq.candidates.begin(), it, it + 1);
    }
    rq.types = transition_types();
    rq.rule = rule;
    asked = std::make_shared<Asked>();
    asked_rq = rq;
    asked_name = adviser->name();
    asked_at = now();
    std::thread([adviser, rq, slot = asked]() {
      Advice a;
      std::string err;
      bool ok = false;
      try {
        ok = adviser->advise(rq, a, err);
      } catch (const std::exception& e) {
        err = e.what();
      }
      std::lock_guard<std::mutex> lock(slot->m);
      slot->ok = ok;
      slot->advice = std::move(a);
      slot->error = std::move(err);
      slot->done = true;
    }).detach();
  }

  // The answer to the open question, or the rules when it is wrong or late.
  void settle() {
    bool done = false, ok = false;
    Advice a;
    std::string err;
    {
      std::lock_guard<std::mutex> lock(asked->m);
      done = asked->done;
      ok = asked->ok;
      a = asked->advice;
      err = asked->error;
    }
    const bool late = !done && now() - asked_at >= timeout_ms;
    if (!done && !late) return;
    const AdviceRequest rq = asked_rq;
    const std::string name = asked_name;
    asked.reset();
    const int deck = rq.deck - 1;
    if (late) err = "no answer in time";
    else if (ok && !check_advice(rq, a, err)) ok = false;
    else if (!ok && err.empty()) err = "no usable answer";
    if (done && ok && std::find(remaining.begin(), remaining.end(), a.track_id) != remaining.end()) {
      TransitionChoice c;
      c.type = a.type;
      c.beats = a.beats;
      feed(a.track_id, c, deck, name, a.reason);
      return;
    }
    LogEntry e;
    e.kind = "agent";
    e.deck = rq.deck;
    e.who = name;
    e.what = err.empty() ? std::string("the chosen track is no longer available") : err;
    DH_LOG(Warn, "autodj: %s", plain_line(e).c_str());
    log.add(std::move(e));
    if (!remaining.empty()) {
      const std::int64_t next = remaining.front();
      const TransitionChoice rule = next == rq.candidates.front().track.id ? rq.rule : rule_for(last_fed, next);
      feed(next, rule, deck, {}, rule.reason);
    }
  }

  void end_run(const std::string& why, bool stop_automix) {
    if (!running) return;
    running = false;
    asked.reset();
    remaining.clear();
    note = why;
    automix.set_transition_hint(0, {}, 0);
    if (have_saved) {
      AutomixSettings s = automix.settings();
      s.endless = saved_endless;
      automix.set_settings(s);
      have_saved = false;
    }
    if (stop_automix) automix.stop();
    say("state", "stopped", why);
  }
};

Director::Director(AutomixService& automix, PlayQueue& queue, Source& source, ActionLog& log, std::function<std::int64_t()> now_ms)
    : impl_(std::make_unique<Impl>(automix, queue, source, log, std::move(now_ms))) {}

Director::~Director() = default;

void Director::set_adviser(int deck, std::shared_ptr<Adviser> adviser) {
  if (deck < 0 || deck >= kMaxDecks) return;
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->advisers[deck] = std::move(adviser);
}

void Director::set_advice_timeout_ms(std::int64_t ms) {
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->timeout_ms = std::max<std::int64_t>(0, ms);
}

bool Director::start(const std::vector<std::int64_t>& tracks, std::int64_t playlist_id, std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> lock(s.m);
  if (s.running) s.end_run("restarted", false);
  std::vector<std::int64_t> list;
  std::set<std::int64_t> seen;
  for (const std::int64_t id : tracks)
    if (id > 0 && seen.insert(id).second) list.push_back(id);
  if (list.empty()) {
    error = "there are no tracks to play";
    return false;
  }
  // Endless mode would feed the queue behind AutoDJ's back: off for the run, put back afterwards.
  AutomixSettings as = s.automix.settings();
  s.saved_endless = as.endless;
  s.have_saved = true;
  if (as.endless) {
    as.endless = false;
    s.automix.set_settings(as);
  }
  s.queue.clear();
  s.remaining = list;
  s.playlist_id = playlist_id;
  s.note.clear();
  s.last_deck = -1;
  s.asked.reset();
  const std::int64_t first = s.remaining.front();
  s.remaining.erase(s.remaining.begin());
  const AutomixStatus before = s.automix.status();
  const QueueAdd added = s.queue.add_end({first}, true);
  if (added.entry_ids.empty()) {
    error = "the play queue refused the first track";
    s.have_saved = false;
    return false;
  }
  s.last_fed = first;
  // When something already plays, automix carries on from it and the first track comes in on the other deck.
  s.last_deck = before.running && before.current_deck >= 0 ? before.current_deck ^ 1 : 0;
  if (!before.running && !s.automix.start(error)) {
    s.queue.clear();
    s.remaining.clear();
    if (s.saved_endless) {
      as.endless = true;
      s.automix.set_settings(as);
    }
    s.have_saved = false;
    return false;
  }
  s.running = true;
  s.say("state", "started", std::to_string(list.size()));
  return true;
}

void Director::stop(bool stop_automix) {
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->end_run("stopped by the DJ", stop_automix);
}

Status Director::status() const {
  std::lock_guard<std::mutex> lock(impl_->m);
  Status st;
  st.running = impl_->running;
  st.remaining = impl_->remaining.size();
  st.playlist_id = impl_->running ? impl_->playlist_id : 0;
  st.asking_deck = impl_->asked ? impl_->asked_rq.deck : 0;
  st.note = impl_->note;
  return st;
}

void Director::tick() {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> lock(s.m);
  if (!s.running) return;
  const AutomixStatus st = s.automix.status();
  if (!st.running) {  // automix was stopped, or ran out
    s.end_run(st.note.empty() ? std::string("automix stopped") : st.note, false);
    return;
  }
  if (s.asked) {
    s.settle();
    return;
  }
  if (s.remaining.empty()) {
    if (s.queue.size() == 0 && st.next_track == 0 && st.state != "transition") {  // the last track is playing: the set is done
      s.end_run("the set is finished", false);
    }
    return;
  }
  // One track ahead: the next decision is made as soon as the queued one has been taken up for its transition.
  if (s.queue.size() == 0) s.decide(st);
}

}  // namespace deckhand::autodj
