#include "deckhand/app/video_service.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "deckhand/library/library.hpp"

#ifndef DECKHAND_WITH_VIDEO
#define DECKHAND_WITH_VIDEO 0
#endif
#if DECKHAND_WITH_VIDEO
#include "deckhand/video/mixer.hpp"
#endif

namespace deckhand {

namespace {
const char* const kTransitions[] = {"cut", "fade", "additive", "lumakey"};
constexpr const char* kNotAvailable = "video decoding is not available on this platform yet";

std::string base_name(const std::string& p) {
  const auto at = p.find_last_of("/\\");
  return at == std::string::npos ? p : p.substr(at + 1);
}
bool deck_ok(int d) { return d >= 0 && d < VideoService::kDecks; }
}  // namespace

struct VideoService::Impl {
  mutable std::mutex m;
  std::string links_path;
  Settings settings;
  OutputHooks hooks;
  std::array<double, kDecks> faders{1, 1, 1, 1};
  std::array<std::int64_t, kDecks> seen_track{};  // the track last handed to on_track_loaded (-1 = ask again)
  std::array<std::string, kDecks> errors;
  std::string error;
  std::uint64_t presented = 0;
#if DECKHAND_WITH_VIDEO
  video::VideoMixer mixer;
  video::VideoOutput out;
  static video::VideoSettings mixer_settings(const Settings& s) {
    video::VideoSettings v;
    v.enabled = s.enabled;
    v.width = s.width;
    v.height = s.height;
    if (!video::parse_transition(s.transition.c_str(), &v.transition)) v.transition = video::Transition::Fade;
    v.follow_audio_crossfader = s.follow_audio_crossfader;
    v.crossfader = s.crossfader;
    return v;
  }
#endif
  Impl() { seen_track.fill(-1); }
  OutputHooks hooks_copy() const {  // hooks may wait for the main thread, so they are never called under the mutex
    std::lock_guard<std::mutex> lock(m);
    return hooks;
  }
};

VideoService::VideoService(const std::string& data_dir) : impl_(std::make_unique<Impl>()) {
  impl_->links_path = data_dir + "/video-links.json";
#if DECKHAND_WITH_VIDEO
  std::string e;
  if (!impl_->mixer.links().load(impl_->links_path, &e)) impl_->error = e;
#endif
}

VideoService::~VideoService() {
  const OutputHooks h = impl_->hooks_copy();
  if (h.close && h.is_open && h.is_open()) h.close();
}

bool VideoService::compiled() { return DECKHAND_WITH_VIDEO != 0; }
bool VideoService::decoding_available() {
#if DECKHAND_WITH_VIDEO
  return video::video_decoding_available();
#else
  return false;
#endif
}
std::string VideoService::unavailable_message() { return kNotAvailable; }
const char* const* VideoService::transitions(int& count) {
  count = static_cast<int>(sizeof kTransitions / sizeof kTransitions[0]);
  return kTransitions;
}

void VideoService::set_output_hooks(OutputHooks h) {
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->hooks = std::move(h);
}

bool VideoService::validate(const Settings& s, std::string& error) {
  if (s.width < 160 || s.width > 3840 || s.height < 90 || s.height > 2160) {
    error = "width is 160 to 3840 and height 90 to 2160";
    return false;
  }
  bool known = false;
  for (const char* t : kTransitions) known = known || s.transition == t;
  if (!known) {
    error = "transition is cut, fade, additive or lumakey";
    return false;
  }
  if (!(s.crossfader >= 0 && s.crossfader <= 1)) {
    error = "crossfader is 0 to 1";
    return false;
  }
  if (s.display < 0 || s.display > 15) {
    error = "display is 0 to 15";
    return false;
  }
  return true;
}

VideoService::Settings VideoService::settings() const {
  std::lock_guard<std::mutex> lock(impl_->m);
  return impl_->settings;
}

bool VideoService::apply_settings(const Settings& s, std::string& error) {
  if (!validate(s, error)) return false;
  if (s.enabled && !compiled()) {
    error = "this build has no video module";
    return false;
  }
  bool close_output = false;
  OutputHooks h;
  {
    std::lock_guard<std::mutex> lock(impl_->m);
    const bool was = impl_->settings.enabled;
    impl_->settings = s;
#if DECKHAND_WITH_VIDEO
    impl_->mixer.set_settings(Impl::mixer_settings(s));
    if (was && !s.enabled) {  // off: no decoder keeps running, no window stays
      for (int d = 0; d < kDecks; ++d) impl_->mixer.unload_clip(d);
      close_output = true;
      h = impl_->hooks;
    }
#endif
    if (!was && s.enabled) impl_->seen_track.fill(-1);
  }
  if (close_output && h.close && h.is_open && h.is_open()) h.close();
  return true;
}

VideoService::Settings VideoService::load_settings(Library& lib) {
  Settings s;
  s.enabled = lib.setting("video.enabled", "0") == "1";
  s.width = std::atoi(lib.setting("video.width", "1280").c_str());
  s.height = std::atoi(lib.setting("video.height", "720").c_str());
  s.transition = lib.setting("video.transition", "fade");
  s.follow_audio_crossfader = lib.setting("video.follow_audio_crossfader", "1") != "0";
  s.crossfader = std::atof(lib.setting("video.crossfader", "0.5").c_str());
  s.display = std::atoi(lib.setting("video.display", "0").c_str());
  s.fullscreen = lib.setting("video.fullscreen", "0") == "1";
  std::string e;
  if (!validate(s, e)) {  // a damaged value: back to the defaults, but keep the switch
    const bool on = s.enabled;
    s = Settings{};
    s.enabled = on;
  }
  return s;
}

void VideoService::store_settings(Library& lib, const Settings& s) {
  lib.set_setting("video.enabled", s.enabled ? "1" : "0");
  lib.set_setting("video.width", std::to_string(s.width));
  lib.set_setting("video.height", std::to_string(s.height));
  lib.set_setting("video.transition", s.transition);
  lib.set_setting("video.follow_audio_crossfader", s.follow_audio_crossfader ? "1" : "0");
  lib.set_setting("video.crossfader", std::to_string(s.crossfader));
  lib.set_setting("video.display", std::to_string(s.display));
  lib.set_setting("video.fullscreen", s.fullscreen ? "1" : "0");
}

VideoService::Clip VideoService::clip(int deck) const {
  Clip c;
  if (!deck_ok(deck)) return c;
  std::lock_guard<std::mutex> lock(impl_->m);
  c.fader = impl_->faders[static_cast<std::size_t>(deck)];
  c.error = impl_->errors[static_cast<std::size_t>(deck)];
#if DECKHAND_WITH_VIDEO
  if (const video::ClipInfo* ci = impl_->mixer.clip_info(deck)) {
    c.loaded = true;
    c.path = impl_->mixer.clip_path(deck);
    c.name = base_name(c.path);
    c.still = ci->still;
    c.duration = ci->duration;
    c.width = ci->width;
    c.height = ci->height;
    const video::ClipMapping m = impl_->mixer.clip_mapping(deck);
    c.offset = m.offset;
    c.loop = m.loop;
  }
#endif
  return c;
}

bool VideoService::load_clip(int deck, const std::string& path, std::string& error) {
  if (!deck_ok(deck)) {
    error = "no such deck";
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->m);
  if (!impl_->settings.enabled) {
    error = "video is off: turn it on first";
    return false;
  }
#if DECKHAND_WITH_VIDEO
  std::string e;
  if (!impl_->mixer.load_clip(deck, path, &e)) {
    error = e.empty() ? kNotAvailable : e;
    impl_->errors[static_cast<std::size_t>(deck)] = error;
    return false;
  }
  impl_->errors[static_cast<std::size_t>(deck)].clear();
  return true;
#else
  (void)path;
  error = kNotAvailable;
  return false;
#endif
}

void VideoService::unload_clip(int deck) {
  if (!deck_ok(deck)) return;
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->errors[static_cast<std::size_t>(deck)].clear();
#if DECKHAND_WITH_VIDEO
  impl_->mixer.unload_clip(deck);
#endif
}

bool VideoService::set_mapping(int deck, double offset, bool loop) {
  if (!deck_ok(deck) || !std::isfinite(offset)) return false;
  std::lock_guard<std::mutex> lock(impl_->m);
#if DECKHAND_WITH_VIDEO
  if (!impl_->mixer.has_clip(deck)) return false;
  video::ClipMapping m;
  m.offset = std::clamp(offset, -3600.0, 3600.0);
  m.loop = loop;
  impl_->mixer.set_clip_mapping(deck, m);
  return true;
#else
  (void)loop;
  return false;
#endif
}

void VideoService::set_fader(int deck, double v) {
  if (!deck_ok(deck)) return;
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->faders[static_cast<std::size_t>(deck)] = std::clamp(v, 0.0, 1.0);
}

double VideoService::fader(int deck) const {
  if (!deck_ok(deck)) return 0;
  std::lock_guard<std::mutex> lock(impl_->m);
  return impl_->faders[static_cast<std::size_t>(deck)];
}

std::vector<VideoService::Link> VideoService::links() const {
  std::vector<Link> out;
#if DECKHAND_WITH_VIDEO
  std::lock_guard<std::mutex> lock(impl_->m);
  for (const video::VideoLink& l : impl_->mixer.links().all()) out.push_back({l.track_id, l.path, l.mapping.offset, l.mapping.loop});
#endif
  return out;
}

bool VideoService::find_link(std::int64_t track_id, Link& out) const {
#if DECKHAND_WITH_VIDEO
  std::lock_guard<std::mutex> lock(impl_->m);
  if (const video::VideoLink* l = impl_->mixer.links().find(track_id)) {
    out = {l->track_id, l->path, l->mapping.offset, l->mapping.loop};
    return true;
  }
#else
  (void)track_id;
  (void)out;
#endif
  return false;
}

bool VideoService::set_link(std::int64_t track_id, const std::string& path, double offset, bool loop, std::string& error) {
  if (track_id <= 0 || path.empty() || !std::isfinite(offset)) {
    error = "a link needs a track id, a clip path and a finite offset";
    return false;
  }
#if DECKHAND_WITH_VIDEO
  std::lock_guard<std::mutex> lock(impl_->m);
  video::ClipMapping m;
  m.offset = std::clamp(offset, -3600.0, 3600.0);
  m.loop = loop;
  impl_->mixer.set_link(track_id, path, m);
  std::string e;
  if (!impl_->mixer.links().save(impl_->links_path, &e)) {
    error = e;
    return false;
  }
  impl_->seen_track.fill(-1);  // a deck holding this track picks the new clip up
  return true;
#else
  (void)offset;
  (void)loop;
  error = "this build has no video module";
  return false;
#endif
}

bool VideoService::remove_link(std::int64_t track_id) {
#if DECKHAND_WITH_VIDEO
  std::lock_guard<std::mutex> lock(impl_->m);
  if (!impl_->mixer.remove_link(track_id)) return false;
  std::string e;
  impl_->mixer.links().save(impl_->links_path, &e);
  return true;
#else
  (void)track_id;
  return false;
#endif
}

bool VideoService::link_deck_clip(int deck, std::int64_t track_id, std::string& error) {
  const Clip c = clip(deck);
  if (!c.loaded) {
    error = "no clip is loaded on that deck";
    return false;
  }
  if (track_id <= 0) {
    error = "no library track is loaded on that deck";
    return false;
  }
  return set_link(track_id, c.path, c.offset, c.loop, error);
}

VideoService::OutputState VideoService::output_state() const {
  OutputState s;
  const OutputHooks h = impl_->hooks_copy();
  s.available = static_cast<bool>(h.open);
  if (!s.available) return s;
  s.open = h.is_open && h.is_open();
  s.fullscreen = s.open && h.is_fullscreen && h.is_fullscreen();
  s.displays = h.display_count ? h.display_count() : 1;
  return s;
}

bool VideoService::output_open(std::string& error) {
  Settings st;
  OutputHooks h;
  {
    std::lock_guard<std::mutex> lock(impl_->m);
    st = impl_->settings;
    h = impl_->hooks;
  }
  if (!st.enabled) {
    error = "video is off: turn it on first";
    return false;
  }
  if (!h.open) {
    error = "the video output window is not available yet on this platform";
    return false;
  }
  if (!h.open(st.display)) {
    error = "the output window could not be opened";
    return false;
  }
  if (st.fullscreen && h.set_fullscreen) h.set_fullscreen(true);
  std::lock_guard<std::mutex> lock(impl_->m);
  impl_->presented = 0;  // show the current picture at once
  return true;
}

void VideoService::output_close() {
  const OutputHooks h = impl_->hooks_copy();
  if (h.close) h.close();
}

bool VideoService::output_set_fullscreen(bool on, std::string& error) {
  const OutputHooks h = impl_->hooks_copy();
  if (!h.set_fullscreen) {
    error = "the video output window is not available yet on this platform";
    return false;
  }
  if (!h.is_open || !h.is_open()) {
    error = "the output window is not open";
    return false;
  }
  h.set_fullscreen(on);
  return true;
}

bool VideoService::control(const std::string& action, bool has_value, double value, std::string& error) {
  if (action == "toggle") {
    Settings s = settings();
    s.enabled = has_value ? value != 0 : !s.enabled;
    return apply_settings(s, error);
  }
  if (action == "output.open") return output_open(error);
  if (action == "output.fullscreen") {
    const bool on = has_value ? value != 0 : !output_state().fullscreen;
    return output_set_fullscreen(on, error);
  }
  if (action.size() == 11 && action.compare(0, 4, "deck") == 0 && action.compare(5, 6, ".fader") == 0 && action[4] >= '1' && action[4] <= '4') {
    if (!has_value || !std::isfinite(value)) {
      error = "a fader needs a value 0 to 1";
      return false;
    }
    set_fader(action[4] - '1', value);
    return true;
  }
  if (action == "crossfader") {
    if (!has_value || !std::isfinite(value)) {
      error = "the crossfader needs a value 0 to 1";
      return false;
    }
    Settings s = settings();
    s.crossfader = std::clamp(value, 0.0, 1.0);
    s.follow_audio_crossfader = false;
    return apply_settings(s, error);
  }
  if (action == "transition.next") {
    Settings s = settings();
    int n = 0;
    const char* const* t = transitions(n);
    int at = 0;
    for (int i = 0; i < n; ++i)
      if (s.transition == t[i]) at = i;
    s.transition = t[(at + 1) % n];
    return apply_settings(s, error);
  }
  error = "unknown video control: " + action;
  return false;
}

void VideoService::tick(const std::array<DeckState, kDecks>& decks, double audio_crossfader, double now) {
#if DECKHAND_WITH_VIDEO
  std::lock_guard<std::mutex> lock(impl_->m);
  if (!impl_->settings.enabled) return;  // inert: nothing is read, loaded or drawn
  video::TickInput in;
  in.audio_crossfader = audio_crossfader;
  in.now = now;
  for (int d = 0; d < kDecks; ++d) {
    const std::size_t i = static_cast<std::size_t>(d);
    const DeckState& s = decks[i];
    const std::int64_t id = s.has_track ? s.track_id : 0;
    if (id != impl_->seen_track[i]) {
      const bool first_look = impl_->seen_track[i] == -1;  // video just turned on or a link changed: a clip loaded by hand stays
      impl_->seen_track[i] = id;
      std::string e;
      if (s.has_track && id > 0) {
        if (impl_->mixer.links().find(id) || !first_look) impl_->mixer.on_track_loaded(d, id, &e);
        impl_->errors[i] = e;
      } else if (!first_look) {
        impl_->mixer.unload_clip(d);
        impl_->errors[i].clear();
      }
    }
    video::DeckVideoState& v = in.decks[i];
    v.has_track = s.has_track;
    v.track_id = s.track_id;
    v.track_time = s.track_time;
    v.rate = std::max(0.0, s.rate);
    v.reverse = s.reverse;
    v.paused = s.paused;
    v.fader = impl_->faders[i];
  }
  impl_->out = impl_->mixer.tick(in);
  if (impl_->out.frame && impl_->out.generation != impl_->presented && impl_->hooks.present && impl_->hooks.is_open && impl_->hooks.is_open()) {
    const video::Frame& f = *impl_->out.frame;
    impl_->hooks.present(f.bgra.data(), f.width, f.height, f.width * 4);
    impl_->presented = impl_->out.generation;
  }
#else
  (void)decks;
  (void)audio_crossfader;
  (void)now;
#endif
}

bool VideoService::preview(int max_w, Preview& out) const {
#if DECKHAND_WITH_VIDEO
  video::FramePtr f;
  std::uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lock(impl_->m);
    if (!impl_->settings.enabled || !impl_->out.frame) return false;
    f = impl_->out.frame;
    gen = impl_->out.generation;
  }
  if (gen == out.generation || !f || !f->valid()) return false;
  const int w = std::clamp(max_w, 16, f->width);
  const int h = std::max(1, static_cast<int>(static_cast<long long>(f->height) * w / f->width));
  out.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
  for (int y = 0; y < h; ++y) {
    const int sy = static_cast<int>(static_cast<long long>(y) * f->height / h);
    for (int x = 0; x < w; ++x) {
      const std::uint8_t* s = f->px(static_cast<int>(static_cast<long long>(x) * f->width / w), sy);
      std::uint8_t* d = out.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4;
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
      d[3] = 255;
    }
  }
  out.width = w;
  out.height = h;
  out.generation = gen;
  return true;
#else
  (void)max_w;
  (void)out;
  return false;
#endif
}

std::string VideoService::last_error() const {
  std::lock_guard<std::mutex> lock(impl_->m);
  return impl_->error;
}

}  // namespace deckhand
