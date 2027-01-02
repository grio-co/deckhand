// AutoDJ and the AI settings inside the application: the director and its library source, the automix monitor that
// lights the on-screen controls automix operates and fills the action log, the AutoDJ panel (generate a playlist, start
// and stop, the log) and the AI section of the settings (services, keys in the system secret store, an agent per deck).
#include <ctime>

#include "app_impl.hpp"
#include "deckhand/app/ai_adviser.hpp"
#include "deckhand/app/autodj_fx.hpp"

namespace deckhand {

namespace {

constexpr const char* kCurves[] = {"wave", "rise", "peak", "flat"};
constexpr int kLengths[] = {30, 60, 90, 120, 180};

std::string clock_of(std::int64_t ms) {
  const std::time_t t = static_cast<std::time_t>(ms / 1000);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[16];
  std::strftime(buf, sizeof buf, "%H:%M:%S", &tm);
  return buf;
}

std::string today() {
  const std::time_t t = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[16];
  std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
  return buf;
}

std::vector<std::string> wrap_lines(gfx::DrawList& dl, const std::string& text, float size, float width) {
  std::vector<std::string> lines;
  std::string line, word;
  const auto flush_word = [&]() {
    if (word.empty()) return;
    const std::string trial = line.empty() ? word : line + " " + word;
    if (!line.empty() && dl.text_width(trial, size) > width) {
      lines.push_back(line);
      line = word;
    } else {
      line = trial;
    }
    word.clear();
  };
  for (const char c : text) {
    if (c == ' ' || c == '\n') flush_word();
    else word += c;
  }
  flush_word();
  if (!line.empty()) lines.push_back(line);
  return lines;
}

}  // namespace

void App::setup_autodj() {
  if (!automix_ || !queue_) return;
  secrets_ = make_system_secret_store("org.deckhand.DeckHand");
  adj_lib_ = std::make_unique<Library>(data_dir_ + "/library.db");
  adj_source_ = std::make_unique<autodj::LibrarySource>(*adj_lib_);
  adj_source_->set_playable([](const TrackRow& r) {  // a track whose file is gone (an unplugged drive) cannot be played
    std::error_code ec;
    return std::filesystem::exists(utf8_path(r.path), ec);
  });
  adj_log_ = std::make_unique<autodj::ActionLog>(500);
  adj_ = std::make_unique<autodj::Director>(*automix_, *queue_, *adj_source_, *adj_log_);
  adj_ui_.curve = lib_->setting("autodj.curve", "wave");
  if (!autodj::valid_curve(adj_ui_.curve)) adj_ui_.curve = "wave";
  adj_ui_.minutes = std::clamp(std::atoi(lib_->setting("autodj.minutes", "60").c_str()), 5, 24 * 60);
  // Every automix event: the control it names lights up on screen (for as long as a ramp runs), and the log gets a line.
  automix_->set_monitor([this](const AutomixEvent& e) {
    if (e.type == "automix.action") {
      const auto c = e.text.find("control");
      const auto s = e.num.find("seconds");
      if (c != e.text.end()) {
        mark_used(c->second);
        const double seconds = s != e.num.end() ? std::max(0.0, s->second) : 0.0;
        std::lock_guard<std::mutex> lock(glow_mutex_);  // lit for the length of the move, and a moment more so a press shows
        glow_until_[c->second] = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(seconds * 1000) + 600);
      }
    }
    if (std::optional<autodj::LogEntry> le = autodj::entry_of(e)) {
      DH_LOG(Info, "automix: %s", autodj::plain_line(*le).c_str());
      adj_log_->add(std::move(*le));
    }
  });
}

// Keeps the controls automix is moving lit: mark_used() fades after half a second, a ramp can take half a minute.
// An entry stays a little longer than its light, so the sparkles on it fade out with the glow.
void App::autodj_glow_tick() {
  std::vector<std::string> lit;
  {
    std::lock_guard<std::mutex> lock(glow_mutex_);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = glow_until_.begin(); it != glow_until_.end();) {
      if (it->second + std::chrono::milliseconds(700) <= now) {
        it = glow_until_.erase(it);
        continue;
      }
      if (it->second > now) lit.push_back(it->first);
      ++it;
    }
  }
  for (const std::string& c : lit) mark_used(c);
}

// Who decides for each deck, from the settings: an agent only when AI is on, the service is set up and has its key.
void App::autodj_refresh_advisers() {
  if (!adj_) return;
  std::lock_guard<std::recursive_mutex> lock(adj_mutex_);
  const bool on = ai::enabled(*lib_);
  std::string who;
  for (int d = 0; d < kMaxDecks; ++d) {
    std::shared_ptr<autodj::Adviser> adviser;
    const std::string id = on ? ai::deck_agent(*lib_, d) : std::string();
    const ai::ProviderInfo* p = ai::provider(id);
    if (p && secrets_ && (!p->key_required || secrets_->has(ai::secret_name(id))))
      adviser = std::make_shared<AiAdviser>(std::make_shared<ai::Client>(ai::load_config(*lib_, id), secrets_, metadata::make_https_transport()));
    if (d < 2) {  // automix plays on decks 1 and 2
      if (!who.empty()) who += "   ";
      who += T("autodj.deck", {{"deck", d + 1}}) + ": " + (adviser ? std::string(p->name) : T("autodj.rules"));
      adj_ui_.who_deck[d] = adviser ? adviser->name() : T("autodj.rules");
    }
    adj_->set_adviser(d, std::move(adviser));
  }
  adj_ui_.who = who;
}

// Builds a set from the analysis and stores it as a playlist in the "AutoDJ" folder. Returns its id (0 = nothing to build from).
std::int64_t App::autodj_generate() {
  if (!adj_source_) return 0;
  std::lock_guard<std::recursive_mutex> lock(adj_mutex_);
  autodj::SetOptions o;
  o.minutes = adj_ui_.minutes;
  o.curve = adj_ui_.curve;
  o.variation = adj_ui_.variation++;
  adj_source_->set_playlist(0);
  const autodj::BuiltSet set = autodj::build_set(*adj_source_, o);
  if (set.picks.empty()) {
    status_note_ = T("autodj.nothing");
    return 0;
  }
  const std::string name = autodj::set_name(set, today());
  const std::int64_t id = autodj::store_set(*lib_, set, name);
  if (id == 0) return 0;
  adj_ui_.playlist = id;
  adj_ui_.playlist_name.clear();
  for (const PlaylistNode& n : lib_->playlists())
    if (n.id == id) adj_ui_.playlist_name = n.name;
  rows_dirty_ = true;  // the playlist tree has a new entry
  status_note_ = T("autodj.created", {{"name", adj_ui_.playlist_name}, {"count", static_cast<int>(set.picks.size())}, {"minutes", static_cast<int>(std::lround(set.minutes))}});
  autodj::LogEntry e;
  e.kind = "state";
  e.what = "playlist";
  e.reason = adj_ui_.playlist_name;
  adj_log_->add(std::move(e));
  return id;
}

bool App::autodj_control(const std::string& action, bool has_value, double value, std::string& error) {
  if (!adj_) {
    error = "AutoDJ is not available";
    return false;
  }
  std::lock_guard<std::recursive_mutex> lock(adj_mutex_);
  const bool running = adj_->status().running;
  if (action == "autodj") return autodj_control(has_value ? (value > 0.5 ? "autodj_start" : "autodj_stop") : (running ? "autodj_stop" : "autodj_start"), false, 0, error);
  if (action == "autodj_generate") {
    if (autodj_generate() == 0) {
      error = T("autodj.nothing");
      return false;
    }
    return true;
  }
  if (action == "autodj_stop") {
    adj_->stop();
    status_note_ = T("autodj.off");
    return true;
  }
  if (action == "autodj_start") {
    if (prep_ && prep_->active()) {
      error = T("prep.refused_prep_on");
      return false;
    }
    // What to play: the chosen set; when it is gone or empty, a new one.
    std::vector<std::int64_t> tracks;
    if (adj_ui_.playlist != 0) tracks = lib_->playlist_track_ids(adj_ui_.playlist);
    if (tracks.empty()) {
      const std::int64_t id = autodj_generate();
      if (id == 0) {
        error = T("autodj.nothing");
        return false;
      }
      tracks = lib_->playlist_track_ids(id);
    }
    autodj_refresh_advisers();
    adj_source_->set_playlist(0);
    if (!adj_->start(tracks, adj_ui_.playlist, error)) return false;
    status_note_ = T("autodj.on");
    return true;
  }
  error = "unknown AutoDJ control";
  return false;
}

// ---- the log, in the user's language -----------------------------------------------------------------------------------------

std::string App::autodj_line(const autodj::LogEntry& e) const {
  const auto pct = [](double v) { return static_cast<int>(std::lround(v * 100)); };
  if (e.kind == "move") {
    // "deck2.eq_low" -> the control's own short name
    std::string leaf = e.control.substr(e.control.find('.') == std::string::npos ? 0 : e.control.find('.') + 1);
    std::string label;
    if (leaf.compare(0, 2, "fx") == 0 && leaf.size() > 5) label = T("autodj.ctl.fx", {{"n", leaf.substr(2, 1)}});
    else label = T("autodj.ctl." + leaf);
    const std::string where = e.deck > 0 ? T("autodj.deck", {{"deck", e.deck}}) + ": " : std::string();
    if (leaf == "play") return where + T("autodj.log.press", {{"control", label}});
    if (leaf == "tempo") return where + (e.seconds > 0 ? T("autodj.log.tempo_back", {{"seconds", fmt("%.0f", e.seconds)}}) : T("autodj.log.tempo_match"));
    if (leaf.compare(0, 2, "fx") == 0) return where + T(e.value > 0.5 ? "autodj.log.on" : "autodj.log.off", {{"control", label}});
    if (e.seconds > 0) return where + T("autodj.log.ramp", {{"control", label}, {"percent", pct(e.value)}, {"seconds", fmt("%.0f", e.seconds)}});
    return where + T("autodj.log.set", {{"control", label}, {"percent", pct(e.value)}});
  }
  if (e.kind == "pick") {
    const bool rules = e.who.empty();
    std::string why = e.reason;
    if (rules) why = T("autodj.why." + e.reason);
    return T("autodj.deck", {{"deck", e.deck}}) + ": " +
           T("autodj.log.pick", {{"track", e.what}, {"type", e.type}, {"beats", fmt("%g", e.beats)}, {"who", rules ? T("autodj.rules") : e.who}, {"reason", why}});
  }
  if (e.kind == "transition") {
    if (e.what == "start") return T("autodj.log.transition_start", {{"deck", e.deck}, {"type", e.type}, {"beats", fmt("%g", e.beats)}});
    return T("autodj.log.transition_end", {{"deck", e.deck}});
  }
  if (e.kind == "agent") return T("autodj.deck", {{"deck", e.deck}}) + ": " + T("autodj.log.agent", {{"who", e.who}, {"message", e.what}});
  if (e.kind == "override") return T("autodj.log.override", {{"control", e.what}});
  if (e.kind == "state") {
    if (e.what == "started") return T("autodj.log.started", {{"count", e.reason}});
    if (e.what == "playlist") return T("autodj.log.playlist", {{"name", e.reason}});
    if (e.what == "stopped") {
      if (e.reason == "the set is finished") return T("autodj.log.finished");
      if (e.reason == "stopped by the DJ") return T("autodj.log.stopped");
      return T("autodj.log.stopped_why", {{"reason", e.reason}});
    }
    return T("autodj.log.note", {{"what", e.what}, {"reason", e.reason}});
  }
  return T("autodj.log.note", {{"what", e.what}, {"reason", e.reason}});
}

// ---- AutoDJ on screen: sparkles on the controls it operates, a sparkling edge, a status box -----------------------------------

namespace {
Color faded(Color c, float a) {
  return (c & 0x00FFFFFFu) | (static_cast<Color>(std::lround(std::clamp(a, 0.0f, 1.0f) * 255.0f)) << 24);
}
}  // namespace

// A four-pointed star with a bright heart.
void App::draw_star(float cx, float cy, float size, Color c) {
  if (size <= 0.2f || (c >> 24) == 0) return;
  const float t = std::max(0.8f, size * 0.22f);
  dl_.line(cx - size, cy, cx + size, cy, t, c);
  dl_.line(cx, cy - size, cx, cy + size, t, c);
  const float d = size * 0.42f;
  const Color soft = faded(c, static_cast<float>(c >> 24) / 255.0f * 0.6f);
  dl_.line(cx - d, cy - d, cx + d, cy + d, t * 0.8f, soft);
  dl_.line(cx - d, cy + d, cx + d, cy - d, t * 0.8f, soft);
  dl_.circle(cx, cy, std::max(0.8f, size * 0.26f), faded(rgba(255, 255, 255), static_cast<float>(c >> 24) / 255.0f));
}

// A control drawn lit: when AutoDJ is the one operating it, it sparkles, and sparkles drip off it.
void App::control_lit(const ui::Target& t, const skin::Rect& r, float lit) {
  if (!adj_on_ || lit <= 0.01f) return;
  {
    std::lock_guard<std::mutex> lock(glow_mutex_);
    if (glow_until_.find(t.name) == glow_until_.end()) return;  // lit by the DJ's own hand or a controller
  }
  const Color base = t.deck >= 0 && t.deck < 4 ? theme_.deck[t.deck] : theme_.accent;
  const Color bright = mix(base, rgba(255, 255, 255), 0.55f);
  const std::uint32_t seed = autodj::fx::seed_of(t.name);
  // on the control: stars that flash around its edge
  constexpr int kStars = 5;
  for (int k = 0; k < kStars; ++k) {
    const float tw = autodj::fx::twinkle(static_cast<int>(seed % 97u) + k * 13, now_ * 2.2);
    if (tw <= 0.02f) continue;
    const autodj::fx::Pt p = autodj::fx::perimeter_point(r.w, r.h, autodj::fx::hash01(seed + static_cast<std::uint32_t>(k) * 53u) + static_cast<float>(now_) * 0.05f);
    draw_star(r.x + p.x, r.y + p.y, 2.5f + 4.5f * tw, faded(bright, lit * (0.35f + 0.65f * tw)));
  }
  // off the control: sparkles that drip from its lower edge
  const int drips = std::clamp(static_cast<int>(r.w / 7.0f), 5, 12);
  for (int k = 0; k < drips; ++k) {
    const autodj::fx::Drip d = autodj::fx::drip(r.x, r.y, r.w, r.h, k, drips, now_, seed, lit);
    if (d.alpha <= 0.02f) continue;
    if (d.star) draw_star(d.x, d.y, d.size * 1.5f, faded(bright, d.alpha));
    else dl_.circle(d.x, d.y, d.size * 0.6f, faded(bright, d.alpha * 0.9f));
  }
}

// With several windows the box sits on the main one; a skin without a main window gets it on its first window.
bool App::autodj_box_window(const Win& w) const {
  if (w.panel) return false;
  if (w.role == "main") return true;
  for (const auto& o : wins_)
    if (o && !o->panel && o->role == "main") return false;
  for (const auto& o : wins_)
    if (o && !o->panel) return o.get() == &w;
  return false;
}

void App::draw_autodj_presence(bool with_box) {
  // fade in when AutoDJ starts, out when it stops
  const double dt = adj_presence_at_ > 0 ? std::clamp(now_ - adj_presence_at_, 0.0, 0.1) : 0.016;
  adj_presence_at_ = now_;
  const float target = adj_on_ ? 1.0f : 0.0f;
  const float step = static_cast<float>(dt) * 2.5f;
  adj_presence_ = target > adj_presence_ ? std::min(target, adj_presence_ + step) : std::max(target, adj_presence_ - step);
  const float a = adj_presence_;
  if (a <= 0.01f || !adj_) return;
  const ui::Theme& th = theme_;
  const float w = width_px_ / scale_, h = height_px_ / scale_;
  const auto tnow = static_cast<float>(now_);

  // ---- the edge of the window: a breathing glow, and sparkles all the way round
  const float breath = 0.72f + 0.28f * std::sin(tnow * 1.7f);
  const Color glow = mix(th.accent, th.deck[adj_->status().asking_deck == 2 ? 1 : 0], 0.5f + 0.5f * std::sin(tnow * 0.6f));
  constexpr int kRings = 7;
  for (int i = 0; i < kRings; ++i) {
    const float f = 1.0f - static_cast<float>(i) / kRings;
    const float inset = static_cast<float>(i) * 1.6f;
    dl_.outline(inset, inset, w - 2 * inset, h - 2 * inset, faded(glow, a * breath * 0.62f * f * f), 1.6f);
  }
  const Color spark = mix(glow, rgba(255, 255, 255), 0.6f);
  const int count = std::clamp(static_cast<int>((w + h) / 26.0f), 24, 120);
  for (int k = 0; k < count; ++k) {
    const float tw = autodj::fx::twinkle(k, now_);
    if (tw <= 0.03f) continue;
    const float drift = (k % 2 ? 1.0f : -1.0f) * tnow * (0.004f + 0.006f * autodj::fx::hash01(static_cast<std::uint32_t>(k) + 5u));
    const autodj::fx::Pt p = autodj::fx::perimeter_point(w - 8, h - 8, (static_cast<float>(k) + autodj::fx::hash01(static_cast<std::uint32_t>(k) * 17u)) / static_cast<float>(count) + drift);
    draw_star(4 + p.x, 4 + p.y, 2.0f + 5.5f * tw, faded(spark, a * (0.25f + 0.75f * tw)));
  }

  if (!with_box) return;
  // ---- the box in the bottom right corner: on, who decides, what is happening, and why
  std::lock_guard<std::recursive_mutex> lock(adj_mutex_);
  const autodj::Status st = adj_->status();
  AutoDjBox& b = adj_box_;
  if (b.revision != adj_log_->revision() || b.language != i18n_.language()) {
    b.revision = adj_log_->revision();
    b.language = i18n_.language();
    const autodj::LogSummary sum = autodj::summarize(adj_log_->entries(200));
    b.doing = sum.doing ? autodj_line(*sum.doing) : std::string();
    b.next.clear();
    b.how.clear();
    b.why_title.clear();
    b.why.clear();
    b.problem = false;
    if (sum.pick) {
      const autodj::LogEntry& p = *sum.pick;
      const bool rules = p.who.empty();
      b.next = T("autodj.deck", {{"deck", p.deck}}) + ": " + p.what;
      b.how = T("autodj.box.how", {{"type", p.type}, {"beats", fmt("%g", p.beats)}});
      b.why_title = T("autodj.box.why", {{"who", rules ? T("autodj.rules") : p.who}});
      b.why = rules ? T("autodj.why." + p.reason) : p.reason;
      if (sum.problem) {
        b.problem = true;
        b.why = T("autodj.log.agent", {{"who", sum.problem->who}, {"message", sum.problem->what}}) + " " + b.why;
      }
    }
  }
  const float bw = std::min(340.0f, w - 24), pad = 10, tw = bw - 2 * pad;
  if (bw < 200) return;
  std::vector<std::string> doing = wrap_lines(dl_, b.doing.empty() ? T("autodj.box.idle") : b.doing, 11, tw);
  if (doing.size() > 2) doing.resize(2);
  std::vector<std::string> why = wrap_lines(dl_, b.why, 11, tw - 12);
  if (why.size() > 5) {
    why.resize(5);
    why.back() += " ...";
  }
  float bh = pad + 20 + 2 * 15 + 6 + 13 + static_cast<float>(doing.size()) * 14 + pad;
  if (!b.next.empty()) bh += 6 + 13 + 15 + 14 + 6 + 13 + static_cast<float>(why.size()) * 14 + 10;
  const float x = w - bw - 12 - inset_[2], y0 = h - bh - 12 - inset_[3];
  dl_.rrect(x, y0, bw, bh, 8, faded(th.bg, a));  // opaque once faded in: the list behind must not read through the text
  dl_.rrect(x, y0, bw, bh, 8, faded(th.panel, a * static_cast<float>(th.panel >> 24) / 255.0f));
  dl_.rrect_outline(x, y0, bw, bh, 8, faded(glow, a * (0.6f + 0.4f * breath)), 1.5f);
  const Color text = faded(th.text, a), dim = faded(th.dim, a), accent = faded(th.accent, a), warn = faded(th.warn, a);
  float y = y0 + pad;
  draw_star(x + pad + 6, y + 8, 5.0f + 1.5f * std::sin(tnow * 3.0f), faded(spark, a));
  dl_.text(x + pad + 18, y, T("autodj.box.on"), 14, accent, Align::Left, tw - 18, 1);
  if (st.running) dl_.text(x + bw - pad, y + 2, T("autodj.remaining", {{"count", static_cast<int>(st.remaining)}}), 11, dim, Align::Right);
  y += 20;
  for (int d = 0; d < 2; ++d) {
    std::string line = T("autodj.deck", {{"deck", d + 1}}) + ": " + adj_ui_.who_deck[d];
    const bool asking = st.asking_deck == d + 1;
    if (asking) line += "  -  " + T("autodj.box.asking");
    dl_.circle(x + pad + 4, y + 7, 3.5f, faded(th.deck[d], a));
    dl_.text(x + pad + 14, y, skin_->fit(line, 11, 0, tw - 14), 11, asking ? warn : text, Align::Left, tw - 14);
    y += 15;
  }
  y += 6;
  dl_.text(x + pad, y, T("autodj.box.now"), 10, dim, Align::Left, tw, 1);
  y += 13;
  for (const std::string& l : doing) {
    dl_.text(x + pad, y, l, 11, text, Align::Left, tw);
    y += 14;
  }
  if (b.next.empty()) return;
  y += 6;
  dl_.text(x + pad, y, T("autodj.box.next"), 10, dim, Align::Left, tw, 1);
  y += 13;
  dl_.text(x + pad, y, skin_->fit(b.next, 12, 1, tw), 12, text, Align::Left, tw, 1);
  y += 15;
  dl_.text(x + pad, y, skin_->fit(b.how, 11, 0, tw), 11, text, Align::Left, tw);
  y += 14 + 6;
  // the decision, in its maker's words
  const float rh = 13 + static_cast<float>(why.size()) * 14 + 8;
  dl_.rrect(x + pad - 4, y - 3, tw + 8, rh, 5, faded(th.panel2, a));
  dl_.text(x + pad + 2, y, skin_->fit(b.why_title, 10, 1, tw - 12), 10, b.problem ? warn : accent, Align::Left, tw - 12, 1);
  y += 13;
  for (const std::string& l : why) {
    dl_.text(x + pad + 2, y, l, 11, text, Align::Left, tw - 12);
    y += 14;
  }
}

// ---- the panel ---------------------------------------------------------------------------------------------------------------

void App::draw_autodj(const Rect& m) {
  const ui::Theme& th = theme_;
  const float x = m.x + 18, rw = m.w - 36;
  float y = m.y + 44;
  if (!adj_) {
    dl_.text(x, y, T("autodj.unavailable"), 12, th.dim);
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(adj_mutex_);
  const autodj::Status st = adj_->status();
  std::string err;
  float bx = x;
  const auto button = [&](const std::string& label, float w, bool on) {
    const bool hit = ui_button({bx, y, w, 26}, label, on);
    bx += w + 6;
    return hit;
  };
  // row 1: what a generated playlist is like
  if (button(T("autodj.curve", {{"curve", T("autodj.curve." + adj_ui_.curve)}}), 210, false)) {
    std::size_t i = 0;
    while (i < 4 && adj_ui_.curve != kCurves[i]) ++i;
    adj_ui_.curve = kCurves[(i + 1) % 4];
    lib_->set_setting("autodj.curve", adj_ui_.curve);
  }
  if (button(T("autodj.length", {{"minutes", adj_ui_.minutes}}), 150, false)) {
    std::size_t i = 0;
    while (i < 5 && adj_ui_.minutes != kLengths[i]) ++i;
    adj_ui_.minutes = kLengths[(i + 1) % 5];
    lib_->set_setting("autodj.minutes", std::to_string(adj_ui_.minutes));
  }
  if (button(T("autodj.generate"), 170, false)) autodj_control("autodj_generate", false, 0, err);
  y += 32;
  // row 2: the set, start and stop
  bx = x;
  if (button(T(st.running ? "autodj.stop" : "autodj.start"), 150, st.running)) autodj_control("autodj", false, 0, err);
  std::int64_t open_list = 0;
  {
    std::lock_guard<std::mutex> browse_lock(browse_mutex_);
    if (view_ == TreeItem::Playlist) open_list = playlist_id_;
  }
  if (!st.running && open_list != 0 && open_list != adj_ui_.playlist && button(T("autodj.use_open"), 190, false)) {
    adj_ui_.playlist = open_list;
    adj_ui_.playlist_name.clear();
    for (const PlaylistNode& n : lib_->playlists())
      if (n.id == open_list) adj_ui_.playlist_name = n.name;
  }
  if (button(T("autodj.clear_log"), 110, false)) adj_log_->clear();
  if (!err.empty()) status_note_ = err;
  y += 32;
  std::string line = adj_ui_.playlist != 0 ? T("autodj.set", {{"name", adj_ui_.playlist_name}}) : T("autodj.set_none");
  if (st.running) line += "   " + T("autodj.remaining", {{"count", static_cast<int>(st.remaining)}});
  if (st.asking_deck > 0) line += "   " + T("autodj.asking", {{"deck", st.asking_deck}});
  dl_.text(x, y, skin_->fit(line, 12, 0, rw), 12, th.text, Align::Left, rw);
  y += 18;
  // who decides on each deck
  dl_.text(x, y, skin_->fit(adj_ui_.who + "   " + T("autodj.agents_hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 22;

  // the log: newest at the bottom, following it unless the user scrolled up
  ui_heading(x, y, T("autodj.log"));
  y += 18;
  const Rect list{x, y, rw, m.y + m.h - y - 12};
  const float row_h = 17;
  const std::vector<autodj::LogEntry> entries = adj_log_->entries();
  const float content = static_cast<float>(entries.size()) * row_h;
  const float max_scroll = std::max(0.0f, content - list.h);
  if (list.contains(ov_.x, ov_.y) && ov_.scroll != 0) {
    adj_ui_.log_scroll = std::clamp((adj_ui_.follow ? max_scroll : adj_ui_.log_scroll) - ov_.scroll, 0.0f, max_scroll);
    adj_ui_.follow = adj_ui_.log_scroll >= max_scroll - 1;
  }
  const float scroll = adj_ui_.follow ? max_scroll : std::min(adj_ui_.log_scroll, max_scroll);
  dl_.push_clip(list.x, list.y, list.w, list.h);
  if (entries.empty()) dl_.text(x, list.y + 4, T("autodj.log_empty"), 12, th.dim, Align::Left, rw);
  float cy = list.y - scroll;
  const float tw = 62;
  for (const autodj::LogEntry& e : entries) {
    if (cy + row_h >= list.y && cy <= list.y + list.h) {
      const Color c = e.kind == "agent" || e.kind == "problem" || e.kind == "override" ? th.warn
                      : e.kind == "pick" || e.kind == "transition" || e.kind == "state" ? th.text
                      : th.dim;
      dl_.text(x, cy + 2, clock_of(e.wall_ms), 11, th.dim, Align::Left, tw);
      dl_.text(x + tw, cy + 2, skin_->fit(autodj_line(e), 11, 0, rw - tw), 11, c, Align::Left, rw - tw);
    }
    cy += row_h;
  }
  dl_.pop_clip();
}

// ---- settings: AI ------------------------------------------------------------------------------------------------------------

void App::ai_fields_load() {
  const std::vector<ai::ProviderInfo>& list = ai::providers();
  AiUi& u = ai_ui_;
  u.tab = std::clamp(u.tab, 0, static_cast<int>(list.size()) - 1);
  const std::string id = list[static_cast<std::size_t>(u.tab)].id;
  const ai::Config c = ai::load_config(*lib_, id);
  f_ai_model_.text = c.model;
  f_ai_url_.text = c.base_url;
  f_ai_key_.text.clear();
  f_ai_key_.secret = true;
  u.on = ai::enabled(*lib_);
  u.store_ok = secrets_ && secrets_->available();
  u.has_key = u.store_ok && secrets_->has(ai::secret_name(id));
  for (int d = 0; d < kMaxDecks; ++d) u.deck[d] = ai::deck_agent(*lib_, d);
  u.loaded = true;
}

void App::commit_ai_fields() {
  const std::vector<ai::ProviderInfo>& list = ai::providers();
  if (!ai_ui_.loaded || ai_ui_.tab < 0 || ai_ui_.tab >= static_cast<int>(list.size())) return;
  ai::Config c;
  c.provider = list[static_cast<std::size_t>(ai_ui_.tab)].id;
  c.model = f_ai_model_.text;
  c.base_url = f_ai_url_.text;
  const ai::Config old = ai::load_config(*lib_, c.provider);
  ai::save_config(*lib_, c);
  const ai::Config now = ai::load_config(*lib_, c.provider);  // as stored: trimmed
  f_ai_model_.text = now.model;
  f_ai_url_.text = now.base_url;
  if (old.model != now.model || old.base_url != now.base_url) autodj_refresh_advisers();
}

void App::draw_ai_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  const float line = 28, lw = 150;
  AiUi& u = ai_ui_;
  if (!u.loaded) ai_fields_load();
  ui_heading(x, y, T("settings.ai"));
  y += 18;
  if (ui_toggle({x, y, rw, 24}, T("settings.ai_enable"), u.on)) {
    u.on = !u.on;
    ai::set_enabled(*lib_, u.on);
    autodj_refresh_advisers();
  }
  y += line;
  for (const char* k : {"settings.ai_sent", "settings.ai_keys"}) {
    for (const std::string& l : wrap_lines(dl_, T(k), 11, rw)) {
      dl_.text(x, y, l, 11, th.dim, Align::Left, rw);
      y += 15;
    }
  }
  y += 6;
  if (!u.store_ok) {
    dl_.text(x, y, skin_->fit(T("settings.ai_no_store"), 11, 0, rw), 11, th.warn, Align::Left, rw);
    y += 20;
  }
  // the services
  const std::vector<ai::ProviderInfo>& list = ai::providers();
  float bx = x;
  for (std::size_t i = 0; i < list.size(); ++i) {
    const float bw = std::max(90.0f, dl_.text_width(list[i].name, 12, 1) + 26);
    if (ui_button({bx, y, bw, 24}, list[i].name, static_cast<int>(i) == u.tab) && static_cast<int>(i) != u.tab) {
      commit_ai_fields();
      u.tab = static_cast<int>(i);
      ai_fields_load();
      u.note.clear();
      focus_ = nullptr;
    }
    bx += bw + 6;
  }
  y += line + 2;
  const ai::ProviderInfo& p = list[static_cast<std::size_t>(u.tab)];
  const std::string secret = ai::secret_name(p.id);
  dl_.text(x, y + 5, T("settings.ai_model"), 12, th.dim, Align::Left, lw - 6);
  ui_field({x + lw, y, std::min(rw - lw, 320.0f), 24}, f_ai_model_, p.model[0] ? std::string(p.model) : T("settings.ai_model_hint"));
  y += line;
  if (p.base_url[0] == 0) {  // only the service with an address of the user's own shows it
    dl_.text(x, y + 5, T("settings.ai_address"), 12, th.dim, Align::Left, lw - 6);
    ui_field({x + lw, y, std::min(rw - lw, 420.0f), 24}, f_ai_url_, T("settings.ai_address_hint"));
    y += line;
  }
  dl_.text(x, y + 5, T("settings.ai_key"), 12, th.dim, Align::Left, lw - 6);
  const float kw = std::clamp(rw - lw - 232, 120.0f, 320.0f);
  ui_field({x + lw, y, kw, 24}, f_ai_key_, u.has_key ? T("settings.ai_key_stored") : T("settings.ai_key_hint"));
  if (ui_button({x + lw + kw + 6, y, 110, 24}, T("settings.ai_key_save"), false) && u.store_ok && !f_ai_key_.text.empty()) {
    std::string key = f_ai_key_.text, serr;
    while (!key.empty() && (key.back() == ' ' || key.back() == '\n' || key.back() == '\r')) key.pop_back();
    while (!key.empty() && key.front() == ' ') key.erase(key.begin());
    const bool saved = !key.empty() && secrets_->set(secret, key, &serr);
    u.note = saved ? T("settings.ai_key_saved") : T("settings.ai_key_failed", {{"message", serr}});
    f_ai_key_.text.clear();  // the key is in the secret store now and nowhere else
    u.has_key = secrets_->has(secret);
    autodj_refresh_advisers();
  }
  if (ui_button({x + lw + kw + 122, y, 110, 24}, T("settings.ai_key_remove"), false) && u.has_key) {
    secrets_->erase(secret);
    u.has_key = secrets_->has(secret);
    u.note = T("settings.ai_key_removed");
    autodj_refresh_advisers();
  }
  y += line;
  // try it: one tiny question, answered on a thread of its own
  if (u.test) {
    std::lock_guard<std::mutex> lock(u.test->m);
    if (u.test->done) {
      u.note = u.test->ok ? T("settings.ai_test_ok", {{"name", u.test->text}}) : T("settings.ai_test_failed", {{"message", u.test->text}});
      u.test.reset();
    }
  }
  const bool testing = u.test != nullptr;
  if (ui_button({x, y, 150, 24}, T(testing ? "settings.ai_testing" : "settings.ai_test"), testing) && !testing) {
    commit_ai_fields();
    u.note.clear();
    auto state = std::make_shared<AiTestState>();
    u.test = state;
    auto client = std::make_shared<ai::Client>(ai::load_config(*lib_, p.id), secrets_, metadata::make_https_transport());
    std::thread([state, client]() {
      std::string text, error;
      const bool ok = client->ask({"Answer with the single word: ready", "Are you there?"}, text, error);
      std::lock_guard<std::mutex> lock(state->m);
      state->ok = ok;
      state->text = ok ? client->display_name() : error;
      state->done = true;
    }).detach();
  }
  if (!u.note.empty()) dl_.text(x + 160, y + 5, skin_->fit(u.note, 12, 0, rw - 160), 12, th.text, Align::Left, rw - 160);
  y += line + 4;
  // an agent per deck
  dl_.text(x, y, skin_->fit(T("settings.ai_decks"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 18;
  bx = x;
  const float dw = std::min(220.0f, (rw - 18) / 4);
  for (int d = 0; d < kMaxDecks; ++d) {
    const std::string id = u.deck[d];
    const ai::ProviderInfo* cur = ai::provider(id);
    const std::string label = T("autodj.deck", {{"deck", d + 1}}) + ": " + (cur ? std::string(cur->name) : T("autodj.rules"));
    if (ui_button({bx, y, dw, 24}, skin_->fit(label, 12, 0, dw - 12), cur != nullptr)) {
      // the next choice: the rules, then each service in turn
      std::size_t at = list.size();
      for (std::size_t i = 0; i < list.size(); ++i)
        if (id == list[i].id) at = i;
      const std::string next = at == list.size() ? std::string(list[0].id) : (at + 1 < list.size() ? std::string(list[at + 1].id) : std::string());
      ai::set_deck_agent(*lib_, d, next);
      u.deck[d] = ai::deck_agent(*lib_, d);
      autodj_refresh_advisers();
    }
    bx += dw + 6;
  }
  y += line + 8;
}

}  // namespace deckhand
