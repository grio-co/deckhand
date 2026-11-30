// The application side of the video decks: settings validation and storage, the video.* controls, inert while off, clips and
// links, the output hooks (a fake shell) and the per-frame tick presenting a picture only when it changed. Pictures only (a PPM
// works on every platform); no window, no device.
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "check.hpp"
#include "deckhand/app/controls.hpp"
#include "deckhand/app/video_service.hpp"
#include "deckhand/library/library.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

int main() {
  const fs::path dir = fs::temp_directory_path() / "deckhand_test_app_video";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const std::string ppm = (dir / "a.ppm").string();
  {
    std::ofstream f(ppm, std::ios::binary);
    f << "P6\n2 2\n255\n";
    for (int i = 0; i < 12; ++i) f << static_cast<char>(30 + i * 10);
  }
  CHECK(VideoService::compiled());

  {  // the control names exist and are the application's
    std::string action;
    CHECK(parse_video_control("video.toggle", action) && action == "toggle");
    CHECK(parse_video_control("video.deck3.fader", action) && action == "deck3.fader");
    CHECK(!parse_video_control("video.deck5.fader", action) && !parse_video_control("lighting.master", action));
    int n = 0;
    for (const ControlInfo& c : list_controls()) n += c.name.rfind("video.", 0) == 0 ? 1 : 0;
    CHECK(n == 9);
  }
  {  // settings: defaults, validation, storage
    VideoService::Settings s;
    CHECK(!s.enabled && s.width == 1280 && s.height == 720 && s.follow_audio_crossfader);
    std::string e;
    CHECK(VideoService::validate(s, e));
    s.width = 10;
    CHECK(!VideoService::validate(s, e));
    s = {};
    s.transition = "wipe";
    CHECK(!VideoService::validate(s, e));
    Library lib((dir / "library.db").string());
    CHECK(!VideoService::load_settings(lib).enabled);  // nothing stored: the defaults, off
    s = {};
    s.enabled = true;
    s.width = 1920;
    s.height = 1080;
    s.transition = "lumakey";
    s.follow_audio_crossfader = false;
    s.crossfader = 0.75;
    s.display = 2;
    s.fullscreen = true;
    VideoService::store_settings(lib, s);
    const VideoService::Settings r = VideoService::load_settings(lib);
    CHECK(r.enabled && r.width == 1920 && r.height == 1080 && r.transition == "lumakey" && !r.follow_audio_crossfader && r.crossfader == 0.75 && r.display == 2 && r.fullscreen);
    lib.set_setting("video.width", "abc");  // a damaged value falls back to the defaults but keeps the switch
    const VideoService::Settings d = VideoService::load_settings(lib);
    CHECK(d.enabled && d.width == 1280);
  }

  int opened = 0, closed = 0, presented = 0, display_seen = -1;
  bool is_open = false, full = false;
  VideoService::OutputHooks hooks;
  hooks.display_count = [] { return 2; };
  hooks.open = [&](int d) { display_seen = d; ++opened; is_open = true; return true; };
  hooks.close = [&] { ++closed; is_open = false; };
  hooks.is_open = [&] { return is_open; };
  hooks.set_fullscreen = [&](bool on) { full = on; };
  hooks.is_fullscreen = [&] { return full; };
  hooks.present = [&](const std::uint8_t* px, int w, int h, int stride) { CHECK(px && w > 0 && h > 0 && stride == w * 4); ++presented; };

  VideoService v(dir.string());
  v.set_output_hooks(hooks);
  std::array<VideoService::DeckState, VideoService::kDecks> decks;
  std::string e;
  // off: inert
  v.tick(decks, 0.5, 1.0);
  VideoService::Preview pv;
  CHECK(!v.preview(160, pv) && presented == 0);
  CHECK(!v.load_clip(0, ppm, e) && e.find("off") != std::string::npos);
  CHECK(!v.output_open(e) && opened == 0);
  CHECK(!v.output_state().open && v.output_state().available && v.output_state().displays == 2);

  // on
  CHECK(v.control("toggle", false, 0, e) && v.settings().enabled);
  CHECK(v.control("transition.next", false, 0, e) && v.settings().transition == "additive");
  CHECK(v.control("crossfader", true, 0.2, e) && v.settings().crossfader == 0.2 && !v.settings().follow_audio_crossfader);
  CHECK(!v.control("crossfader", false, 0, e) && !v.control("deck1.fader", false, 0, e) && !v.control("bogus", false, 0, e));
  CHECK(v.control("deck2.fader", true, 0.4, e) && v.fader(1) == 0.4 && v.clip(1).fader == 0.4);
  CHECK(v.control("deck4.fader", true, 7, e) && v.fader(3) == 1.0);  // clamped
  CHECK(!v.control("output.fullscreen", true, 1, e) && e.find("not open") != std::string::npos);
  VideoService::Settings st = v.settings();
  st.width = 640;
  st.height = 360;
  st.display = 1;
  CHECK(v.apply_settings(st, e));
  CHECK(v.load_clip(0, ppm, e) && v.clip(0).loaded && v.clip(0).still && v.clip(0).width == 2 && v.clip(0).name == "a.ppm");
  CHECK(!v.load_clip(0, (dir / "missing.ppm").string(), e) && !e.empty());
  CHECK(v.clip(0).loaded);  // a failed load leaves the deck as it was
  CHECK(v.set_mapping(0, 1.5, false) && v.clip(0).offset == 1.5 && !v.clip(0).loop);
  CHECK(!v.set_mapping(1, 1.5, false));  // no clip there

  CHECK(v.output_open(e) && opened == 1 && display_seen == 1 && is_open);
  CHECK(v.control("output.fullscreen", true, 1, e) && full);
  CHECK(v.control("output.fullscreen", false, 0, e) && !full);  // toggles
  decks[0].has_track = true;
  decks[0].track_id = 7;
  decks[0].paused = false;
  v.tick(decks, 0.5, 2.0);
  CHECK(presented == 1);
  v.tick(decks, 0.5, 2.1);
  CHECK(presented == 1);  // the picture did not change: not sent again
  CHECK(v.preview(160, pv) && pv.width == 160 && pv.height == 90 && pv.rgba.size() == 160u * 90 * 4 && pv.generation > 0);
  CHECK(!v.preview(160, pv));  // unchanged since pv.generation
  CHECK(v.control("deck1.fader", true, 0.5, e));
  v.tick(decks, 0.5, 2.2);
  CHECK(presented == 2);

  // links: saved at once, loaded by the next service, the track's clip follows a deck load
  CHECK(!v.link_deck_clip(1, 7, e));                 // no clip on deck 2
  CHECK(!v.link_deck_clip(0, 0, e));                 // no track
  CHECK(v.link_deck_clip(0, 7, e));
  VideoService::Link l;
  CHECK(v.find_link(7, l) && l.path == ppm && l.offset == 1.5 && !l.loop);
  CHECK(fs::exists(dir / "video-links.json"));
  {
    VideoService again(dir.string());
    CHECK(again.links().size() == 1 && again.links()[0].track_id == 7);
  }
  decks[1].has_track = true;
  decks[1].track_id = 7;  // the same track on deck 2: its clip loads by itself
  v.tick(decks, 0.5, 3.0);
  CHECK(v.clip(1).loaded && v.clip(1).path == ppm && v.clip(1).offset == 1.5);
  decks[1].track_id = 8;  // a track without a link: the deck's clip is dropped
  v.tick(decks, 0.5, 3.1);
  CHECK(!v.clip(1).loaded);
  CHECK(v.remove_link(7) && !v.remove_link(7) && v.links().empty());

  // off again: clips unloaded, window closed, nothing runs
  CHECK(v.control("toggle", true, 0, e));
  CHECK(!v.settings().enabled && !v.clip(0).loaded && closed == 1 && !is_open);
  const int before = presented;
  v.tick(decks, 0.5, 4.0);
  CHECK(presented == before);

  fs::remove_all(dir, ec);
  std::printf("app video ok\n");
  return 0;
}
