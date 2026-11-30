// The video decks on the application side (docs/VIDEO.md): the VideoService is created at start (inert while video.enabled is off),
// ticked once per UI frame from the decks' state, its settings are kept in the library settings (video.*), and the panel (ui.video)
// shows the switch, the output window, the clip on each deck and a small preview of the output picture.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "app_impl.hpp"

namespace deckhand {

using namespace deckhand::detail;

namespace {
bool same_settings(const VideoService::Settings& a, const VideoService::Settings& b) {
  return a.enabled == b.enabled && a.width == b.width && a.height == b.height && a.transition == b.transition &&
         a.follow_audio_crossfader == b.follow_audio_crossfader && std::fabs(a.crossfader - b.crossfader) < 1e-9 && a.display == b.display &&
         a.fullscreen == b.fullscreen;
}

struct SizePreset {
  int w, h;
};
constexpr SizePreset kSizes[] = {{640, 360}, {1280, 720}, {1920, 1080}};

std::string trim(const std::string& s) {
  const auto a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return {};
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string num1(double v) {
  char b[32];
  std::snprintf(b, sizeof b, "%.1f", v);
  return b;
}
}  // namespace

void App::video_init() {
  video_ = std::make_unique<VideoService>(data_dir_);
  VideoService::OutputHooks h;
  const dh_platform p = platform_;
  if (p.video_output_open) {  // a shell with an output window; everything below is called from any thread
    void* u = p.user;
    h.display_count = [p, u] { return p.video_display_count ? p.video_display_count(u) : 1; };
    h.open = [p, u](int display) { return p.video_output_open(u, display) != 0; };
    h.close = [p, u] {
      if (p.video_output_close) p.video_output_close(u);
    };
    h.is_open = [p, u] { return p.video_output_is_open && p.video_output_is_open(u) != 0; };
    h.set_fullscreen = [p, u](bool on) {
      if (p.video_output_set_fullscreen) p.video_output_set_fullscreen(u, on ? 1 : 0);
    };
    h.is_fullscreen = [p, u] { return p.video_output_is_fullscreen && p.video_output_is_fullscreen(u) != 0; };
    h.present = [p, u](const std::uint8_t* px, int w, int hh, int stride) {
      if (p.video_output_present) p.video_output_present(u, px, w, hh, stride);
    };
  }
  video_->set_output_hooks(std::move(h));
  std::string error;
  const VideoService::Settings s = VideoService::load_settings(*lib_);
  if (!video_->apply_settings(s, error)) {
    DH_LOG(Warn, "video settings: %s", error.c_str());
    video_->apply_settings(VideoService::Settings{}, error);
  }
  video_stored_ = video_->settings();
  video_stored_valid_ = true;
}

void App::video_tick(double now) {
  if (!video_) return;
  const VideoService::Settings cur = video_->settings();
  if (video_stored_valid_ && !same_settings(cur, video_stored_)) {  // changed from the panel, a shortcut or the API
    VideoService::store_settings(*lib_, cur);
    video_stored_ = cur;
  }
  if (video_tex_ && (!cur.enabled || panel_ != Panel::Video)) {
    dl_.remove_image(video_tex_);
    video_tex_ = 0;
    video_preview_.generation = 0;
  }
  if (!cur.enabled) return;
  std::array<VideoService::DeckState, VideoService::kDecks> st;
  for (int i = 0; i < VideoService::kDecks && i < kMaxDecks; ++i) {
    const DeckView& v = views_[i];
    VideoService::DeckState& d = st[static_cast<std::size_t>(i)];
    d.has_track = v.loaded && v.track_id > 0;
    d.track_id = v.track_id;
    d.track_time = v.sample_rate > 0 ? v.position / v.sample_rate : 0;
    d.rate = std::fabs(v.speed);
    d.reverse = v.reverse;
    d.paused = !v.playing;
  }
  video_->tick(st, mixer_.crossfader, now);
}

void App::open_video_panel() {
  if (panel_ == Panel::Video) {
    close_panel();
    return;
  }
  open_panel(Panel::Video);
  video_note_.clear();
}

void App::draw_video_section(float x, float& y, float rw) {
  ui_heading(x, y, T("settings.video"));
  y += 18;
  if (ui_button({x, y, 220, 26}, T("settings.video_open"), false)) open_video_panel();
  if (video_) dl_.text(x + 232, y + 7, skin_->fit(video_->settings().enabled ? T("video.state_on") : T("video.state_off"), 11, 0, rw - 232), 11, theme_.dim, Align::Left, rw - 232);
  y += 38;
}

void App::draw_video_panel(const Rect& m) {
  const ui::Theme& th = theme_;
  const float x = m.x + 18, rw = m.w - 36;
  float y = m.y + 44;
  if (!video_ || !VideoService::compiled()) {
    dl_.text(x, y, T("video.unavailable"), 12, th.dim);
    return;
  }
  VideoService::Settings s = video_->settings();
  bool changed = false;
  std::string error;
  if (ui_toggle({x, y, rw, 24}, T("video.enable"), s.enabled)) {
    s.enabled = !s.enabled;
    changed = true;
  }
  y += 28;
  if (!VideoService::decoding_available()) {
    dl_.text(x, y, skin_->fit(T("video.no_decoder"), 11, 0, rw), 11, th.warn, Align::Left, rw);
    y += 18;
  }
  if (!s.enabled) {
    dl_.text(x, y + 4, skin_->fit(T("video.off_hint"), 12, 0, rw), 12, th.dim, Align::Left, rw);
    if (changed && !video_->apply_settings(s, error)) video_note_ = error;
    return;
  }

  // output window
  const VideoService::OutputState os = video_->output_state();
  if (!os.available) {
    dl_.text(x, y + 6, skin_->fit(T("video.output_unavailable"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  } else {
    float bx = x;
    if (ui_button({bx, y, 150, 26}, os.open ? T("video.output_close") : T("video.output_open"), os.open)) {
      if (os.open) video_->output_close();
      else if (!video_->output_open(error)) video_note_ = error;
    }
    bx += 156;
    if (os.open && ui_button({bx, y, 130, 26}, T("video.fullscreen"), os.fullscreen)) {
      if (!video_->output_set_fullscreen(!os.fullscreen, error)) video_note_ = error;
    }
    bx += 136;
    if (os.displays > 1 && ui_button({bx, y, 130, 26}, T("video.display", {{"n", static_cast<double>(s.display + 1)}}), false)) {
      s.display = (s.display + 1) % os.displays;
      changed = true;
    }
  }
  y += 34;

  // picture size, transition, crossfader
  {
    int at = 1;
    for (int i = 0; i < 3; ++i)
      if (kSizes[i].w == s.width && kSizes[i].h == s.height) at = i;
    char sz[48];
    std::snprintf(sz, sizeof sz, "%d x %d", s.width, s.height);
    dl_.text(x, y + 6, T("video.size"), 12, th.dim);
    if (ui_button({x + 90, y, 120, 26}, sz, false)) {
      const SizePreset& n = kSizes[(at + 1) % 3];
      s.width = n.w;
      s.height = n.h;
      changed = true;
    }
    dl_.text(x + 232, y + 6, T("video.transition"), 12, th.dim);
    if (ui_button({x + 232 + 90, y, 130, 26}, T("video.transition." + s.transition), false)) {
      int n = 0;
      const char* const* t = VideoService::transitions(n);
      int cur = 0;
      for (int i = 0; i < n; ++i)
        if (s.transition == t[i]) cur = i;
      s.transition = t[(cur + 1) % n];
      changed = true;
    }
  }
  y += 34;
  if (ui_toggle({x, y, 300, 24}, T("video.follow"), s.follow_audio_crossfader)) {
    s.follow_audio_crossfader = !s.follow_audio_crossfader;
    changed = true;
  }
  if (!s.follow_audio_crossfader) {
    dl_.text(x + 320, y + 5, T("video.crossfader"), 12, th.dim);
    if (ui_button({x + 440, y, 26, 24}, "-", false)) s.crossfader = std::max(0.0, std::round(s.crossfader * 10 - 1) / 10), changed = true;
    dl_.text(x + 498, y + 5, num1(s.crossfader), 12, th.text, Align::Center);
    if (ui_button({x + 528, y, 26, 24}, "+", false)) s.crossfader = std::min(1.0, std::round(s.crossfader * 10 + 1) / 10), changed = true;
  }
  y += 34;
  if (changed && !video_->apply_settings(s, error)) video_note_ = error;

  // the clip on each deck
  const bool can_choose = platform_.choose_file != nullptr;
  dl_.text(x, y + 5, T("video.path"), 12, th.dim);
  const float cw = can_choose ? 110.0f : 0.0f;
  ui_field({x + 90, y, rw - 90 - (can_choose ? cw + 6 : 0), 26}, f_video_path_, "/Users/.../clip.mp4");
  if (can_choose && ui_button({x + rw - cw, y, cw, 26}, T("settings.choose"), false)) {
    std::vector<char> buf(4096, 0);
    const bool ok = platform_.choose_file(platform_.user, T("video.choose_title").c_str(), buf.data(), static_cast<std::uint32_t>(buf.size()));
    raw_.down = ov_.down = false;  // a modal dialog swallows the pointer release
    raw_.pressed = ov_.pressed = false;
    if (ok && buf[0]) f_video_path_.text = buf.data();
  }
  y += 36;
  for (int d = 0; d < VideoService::kDecks; ++d) {
    const VideoService::Clip c = video_->clip(d);
    const std::string label = T("video.deck", {{"n", static_cast<double>(d + 1)}}) + ": " + (c.loaded ? c.name : T("video.none"));
    dl_.text(x, y + 6, skin_->fit(label, 12, 0, 170), 12, c.loaded ? th.text : th.dim, Align::Left, 170);
    if (ui_button({x + 176, y, 56, 26}, T("video.load"), false)) {
      std::string path = trim(f_video_path_.text);
      if (path.empty()) video_note_ = T("video.need_path");
      else if (!video_->load_clip(d, path, error)) video_note_ = error;
      else video_note_.clear();
    }
    if (ui_button({x + 238, y, 56, 26}, T("video.link"), false)) {
      const std::int64_t id = views_[d].loaded ? views_[d].track_id : 0;
      if (!c.loaded) video_note_ = T("video.no_clip");
      else if (id <= 0) video_note_ = T("video.no_track");
      else if (!video_->link_deck_clip(d, id, error)) video_note_ = error;
      else video_note_ = T("video.linked", {{"n", static_cast<double>(d + 1)}});
    }
    if (ui_button({x + 300, y, 56, 26}, T("video.clear"), false)) {
      std::int64_t id = views_[d].loaded ? views_[d].track_id : 0;
      video_->unload_clip(d);
      VideoService::Link l;
      if (id > 0 && video_->find_link(id, l)) video_->remove_link(id);  // clearing the deck also drops its track's link
    }
    if (c.loaded) {
      const float step = ov_.shift ? 5.0f : 0.5f;
      if (ui_button({x + 366, y, 24, 26}, "<", false)) video_->set_mapping(d, c.offset - step, c.loop);
      dl_.text(x + 428, y + 7, num1(c.offset) + " s", 12, th.text, Align::Center, 60);
      if (ui_button({x + 466, y, 24, 26}, ">", false)) video_->set_mapping(d, c.offset + step, c.loop);
      if (!c.still && ui_button({x + 496, y, 70, 26}, c.loop ? T("video.loop") : T("video.hold"), false)) video_->set_mapping(d, c.offset, !c.loop);
    }
    if (ui_button({x + 574, y, 24, 26}, "-", false)) video_->set_fader(d, std::round(c.fader * 10 - 1) / 10);
    dl_.text(x + 620, y + 7, num1(c.fader), 12, th.text, Align::Center, 36);
    if (ui_button({x + 642, y, 24, 26}, "+", false)) video_->set_fader(d, std::round(c.fader * 10 + 1) / 10);
    y += 32;
    if (!c.error.empty()) {
      dl_.text(x + 12, y - 4, skin_->fit(c.error, 10, 0, rw - 12), 10, th.warn, Align::Left, rw - 12);
      y += 12;
    }
  }
  if (!video_note_.empty()) dl_.text(x, y + 2, skin_->fit(video_note_, 11, 0, rw), 11, th.text, Align::Left, rw);
  y += 22;

  // preview of the output picture: small, redrawn about eight times a second at most
  const float ph = std::min(m.bottom() - y - 12, 135.0f);
  if (ph > 40) {
    const float pw = ph * 16.0f / 9.0f;
    if (now_ - video_tex_at_ >= 0.125) {
      VideoService::Preview p = video_preview_;
      if (video_->preview(240, p)) {
        if (video_tex_) dl_.remove_image(video_tex_);
        video_tex_ = dl_.add_image(p.width, p.height, p.rgba);
        video_tex_w_ = p.width;
        video_tex_h_ = p.height;
        video_preview_.generation = p.generation;
        video_tex_at_ = now_;
      }
    }
    dl_.rrect(x, y, pw, ph, 3, rgba(0, 0, 0));
    if (video_tex_ && video_tex_w_ > 0 && video_tex_h_ > 0) {
      const float k = std::min(pw / video_tex_w_, ph / video_tex_h_);
      const float w = video_tex_w_ * k, h = video_tex_h_ * k;
      dl_.image(video_tex_, x + (pw - w) / 2, y + (ph - h) / 2, w, h, 0, 0, 1, 1);
    }
    dl_.rrect_outline(x, y, pw, ph, 3, th.line, 1);
  }
}

}  // namespace deckhand
