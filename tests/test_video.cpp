// Video decks: clip time mapping, slot following, compositor maths, link table, stills and the mixer facade.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

#include "check.hpp"
#include "deckhand/video/compositor.hpp"
#include "deckhand/video/link_table.hpp"
#include "deckhand/video/mapping.hpp"
#include "deckhand/video/mixer.hpp"
#include "deckhand/video/source.hpp"

using namespace deckhand::video;
namespace fs = std::filesystem;

namespace {

bool near(double a, double b, double e = 1e-9) { return std::fabs(a - b) <= e; }

std::uint32_t idx(const FramePtr& f) { return f ? SyntheticSource::synthetic_frame_index(*f) : 0xFFFFFFFFu; }

DeckVideoState st(double track_time, double rate = 1, bool reverse = false, bool paused = false) {
  DeckVideoState s;
  s.has_track = true;
  s.track_time = track_time;
  s.rate = rate;
  s.reverse = reverse;
  s.paused = paused;
  return s;
}

fs::path temp_dir(const char* tag) {
  const auto n = std::chrono::steady_clock::now().time_since_epoch().count();
  fs::path d = fs::temp_directory_path() / (std::string("dh_video_") + tag + "_" + std::to_string(n));
  std::error_code ec;
  fs::create_directories(d, ec);
  return d;
}

void test_mapping() {
  ClipMapping m;
  MappedTime r = map_clip_time(1.5, m, 5);
  CHECK(near(r.time, 1.5) && !r.before_start && !r.past_end);
  m.offset = 2;
  r = map_clip_time(1.0, m, 5);
  CHECK(r.before_start && r.time == 0);
  r = map_clip_time(3.0, m, 5);
  CHECK(near(r.time, 1.0));
  r = map_clip_time(10.0, m, 5);  // t = 8, loop
  CHECK(r.past_end && near(r.time, 3.0));
  m.loop = false;
  r = map_clip_time(10.0, m, 5);
  CHECK(r.past_end && r.time > 4.99 && r.time < 5.0);
  m.offset = -1;  // clip starts one second before the track
  r = map_clip_time(0.0, m, 5);
  CHECK(near(r.time, 1.0));
  CHECK(map_clip_time(100, m, 0).time == 0);  // still
}

void test_slot() {
  VideoSlot slot;
  CHECK(!slot.loaded() && slot.update(st(0), 0) == nullptr);
  auto* raw = new SyntheticSource(4.0, 10.0);
  slot.load(std::unique_ptr<FrameSource>(raw), ClipMapping{});
  FramePtr f = slot.update(st(1.0), 0.0);
  CHECK(idx(f) == 10 && slot.jumped() && near(slot.clip_time(), 1.0) && near(slot.velocity(), 1.0));
  CHECK(raw->last_velocity == 1.0 && raw->jump_calls == 1);
  f = slot.update(st(1.1), 0.1);  // exactly as expected: no jump
  CHECK(idx(f) == 11 && !slot.jumped());
  f = slot.update(st(2.0), 0.2);  // 0.8 s further than the clock explains: a seek
  CHECK(slot.jumped() && raw->jump_calls == 2);
  f = slot.update(st(2.1), 0.3);
  CHECK(!slot.jumped());
  f = slot.update(st(5.0), 0.4);  // seek
  CHECK(slot.jumped() && idx(f) == 10);  // 5.0 s into the track, 4 s clip looping: clip time 1.0
  CHECK(near(slot.clip_time(), 1.0));  // 5.0 mod 4.0 (loop)
  // rate, reverse, pause set the velocity handed to the source
  slot.update(st(2.0, 0.5, true, false), 1.0);
  CHECK(near(slot.velocity(), -0.5) && near(raw->last_velocity, -0.5));
  slot.update(st(1.95, 0.5, true, false), 1.1);  // half speed backwards: 0.05 s per 0.1 s, no jump
  CHECK(!slot.jumped());
  slot.update(st(1.9, 1.0, false, true), 1.2);
  slot.update(st(2.0, 1.0, false, true), 2.0);
  CHECK(slot.velocity() == 0 && !slot.jumped());  // paused and still: no jump however much time passes
  slot.update(st(3.0, 1.0, false, true), 2.1);   // scrubbed while paused
  CHECK(slot.jumped());
  // reverse playback follows the audio position backwards without jumping
  slot.update(st(3.0, 1.0, true, false), 3.0);
  slot.update(st(2.9, 1.0, true, false), 3.1);
  CHECK(!slot.jumped() && near(slot.velocity(), -1.0));
  // hold at the end
  slot.set_mapping(ClipMapping{0, false});
  f = slot.update(st(9.0), 4.0);
  CHECK(idx(f) == 39);
  // offset delays the clip: before it starts, the first frame is held
  slot.set_mapping(ClipMapping{2.0, true});
  f = slot.update(st(1.0), 5.0);
  CHECK(idx(f) == 0);
  f = slot.update(st(2.5), 5.1);
  CHECK(idx(f) == 5);
  slot.unload();
  CHECK(!slot.loaded());
}

struct OnceSource final : FrameSource {
  ClipInfo i;
  FramePtr first = make_solid_frame(4, 4, 9, 9, 9);
  OnceSource() { i.duration = 10; i.fps = 10; }
  const ClipInfo& info() const override { return i; }
  FramePtr frame_at(double, double, bool) override { return std::exchange(first, nullptr); }
};

void test_slot_hold_last() {
  VideoSlot slot;
  slot.load(std::make_unique<OnceSource>(), {});
  FramePtr a = slot.update(st(0), 0);
  FramePtr b = slot.update(st(0.1), 0.1);  // source has nothing new: previous picture stays
  CHECK(a && a == b);
}

constexpr int W = 8, H = 8;

std::array<Layer, 4> two_decks(std::uint8_t lb, std::uint8_t lg, std::uint8_t lr, std::uint8_t rb, std::uint8_t rg,
                               std::uint8_t rr) {
  std::array<Layer, 4> l;
  l[0].frame = make_solid_frame(W, H, lb, lg, lr);
  l[1].frame = make_solid_frame(W, H, rb, rg, rr);
  return l;
}

CompositeSettings cs(Transition t, double x) {
  CompositeSettings s;
  s.width = W;
  s.height = H;
  s.transition = t;
  s.crossfader = x;
  return s;
}

void expect_px(const FramePtr& f, int x, int y, int b, int g, int r) {
  CHECK(f && f->valid());
  const std::uint8_t* p = f->px(x, y);
  CHECK(p[0] == b && p[1] == g && p[2] == r && p[3] == 255);
}

void test_compositor() {
  auto L = two_decks(200, 100, 50, 40, 80, 160);
  // Fade
  expect_px(compose(L, cs(Transition::Fade, 0)), 3, 3, 200, 100, 50);
  expect_px(compose(L, cs(Transition::Fade, 1)), 3, 3, 40, 80, 160);
  expect_px(compose(L, cs(Transition::Fade, 0.5)), 3, 3, 120, 90, 105);
  // Cut
  expect_px(compose(L, cs(Transition::Cut, 0.49)), 0, 0, 200, 100, 50);
  expect_px(compose(L, cs(Transition::Cut, 0.5)), 0, 0, 40, 80, 160);
  // Additive: both at full strength in the middle, clamped
  expect_px(compose(L, cs(Transition::Additive, 0.5)), 1, 1, 240, 180, 210);
  expect_px(compose(L, cs(Transition::Additive, 0)), 1, 1, 200, 100, 50);
  expect_px(compose(L, cs(Transition::Additive, 1)), 1, 1, 40, 80, 160);
  expect_px(compose(L, cs(Transition::Additive, 0.25)), 1, 1, 220, 140, 130);  // right at half strength
  auto bright = two_decks(200, 200, 200, 200, 200, 200);
  expect_px(compose(bright, cs(Transition::Additive, 0.5)), 1, 1, 255, 255, 255);
  // Luma key: right keyed over left by brightness
  auto K = two_decks(10, 20, 30, 0, 0, 0);
  auto half = std::make_shared<Frame>();
  half->width = W;
  half->height = H;
  half->bgra.assign(W * H * 4, 0);
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) {
      std::uint8_t* p = half->px(x, y);
      p[0] = p[1] = p[2] = x < W / 2 ? 255 : 0;
      p[3] = 255;
    }
  K[1].frame = half;
  expect_px(compose(K, cs(Transition::LumaKey, 0)), 0, 0, 10, 20, 30);
  expect_px(compose(K, cs(Transition::LumaKey, 0)), 7, 0, 10, 20, 30);
  expect_px(compose(K, cs(Transition::LumaKey, 0.5)), 0, 0, 255, 255, 255);  // bright part appears first
  expect_px(compose(K, cs(Transition::LumaKey, 0.5)), 7, 0, 10, 20, 30);     // dark part still shows the left deck
  expect_px(compose(K, cs(Transition::LumaKey, 1)), 0, 0, 255, 255, 255);
  expect_px(compose(K, cs(Transition::LumaKey, 1)), 7, 0, 0, 0, 0);          // fully right
  // Per-deck faders and four layers
  auto F = two_decks(200, 200, 200, 40, 40, 40);
  F[0].fader = 0.5;
  expect_px(compose(F, cs(Transition::Fade, 0)), 0, 0, 100, 100, 100);
  F[0].fader = 0;
  expect_px(compose(F, cs(Transition::Fade, 0)), 0, 0, 0, 0, 0);  // faded out: black
  std::array<Layer, 4> four;
  four[0].frame = make_solid_frame(W, H, 100, 100, 100);
  four[2].frame = make_solid_frame(W, H, 100, 100, 100);
  four[1].frame = make_solid_frame(W, H, 20, 20, 20);
  four[3].frame = make_solid_frame(W, H, 30, 30, 30);
  expect_px(compose(four, cs(Transition::Fade, 0)), 2, 2, 200, 200, 200);  // decks 0 and 2 add up
  expect_px(compose(four, cs(Transition::Fade, 1)), 2, 2, 50, 50, 50);     // decks 1 and 3 add up
  four[0].frame = make_solid_frame(W, H, 200, 200, 200);
  expect_px(compose(four, cs(Transition::Fade, 0)), 2, 2, 255, 255, 255);  // clamped
  // Nothing loaded: black of the requested size; one side empty fades with black
  std::array<Layer, 4> none;
  FramePtr b = compose(none, cs(Transition::Fade, 0.5));
  CHECK(b->width == W && b->height == H);
  expect_px(b, 4, 4, 0, 0, 0);
  std::array<Layer, 4> one;
  one[0].frame = make_solid_frame(W, H, 200, 200, 200);
  expect_px(compose(one, cs(Transition::Fade, 0.5)), 0, 0, 100, 100, 100);
  expect_px(compose(one, cs(Transition::Cut, 0.9)), 0, 0, 0, 0, 0);
  // Deterministic
  FramePtr x1 = compose(L, cs(Transition::Fade, 0.37)), x2 = compose(L, cs(Transition::Fade, 0.37));
  CHECK(x1->bgra == x2->bgra);
  // Names
  Transition t;
  CHECK(parse_transition("lumakey", &t) && t == Transition::LumaKey);
  CHECK(!parse_transition("wipe", &t));
  CHECK(std::string(transition_name(Transition::Additive)) == "additive");
}

void test_fit() {
  FramePtr wide = make_solid_frame(20, 10, 200, 100, 50);
  FramePtr same = fit_frame(wide, 20, 10);
  CHECK(same == wide);
  FramePtr f = fit_frame(wide, 10, 10);  // picture 10 x 5 centred: rows 2..6
  CHECK(f->width == 10 && f->height == 10);
  expect_px(f, 5, 0, 0, 0, 0);
  expect_px(f, 5, 1, 0, 0, 0);
  expect_px(f, 0, 2, 200, 100, 50);
  expect_px(f, 9, 6, 200, 100, 50);
  expect_px(f, 5, 7, 0, 0, 0);
  expect_px(f, 5, 9, 0, 0, 0);
  FramePtr tall = make_solid_frame(10, 20, 1, 2, 3);
  f = fit_frame(tall, 10, 10);  // 5 x 10 centred: columns 2..6 (dx = 2)
  expect_px(f, 0, 5, 0, 0, 0);
  expect_px(f, 2, 5, 1, 2, 3);
  expect_px(f, 6, 5, 1, 2, 3);
  expect_px(f, 9, 5, 0, 0, 0);
  // upscale of a solid stays solid
  f = fit_frame(make_solid_frame(2, 2, 77, 88, 99), 8, 8);
  expect_px(f, 0, 0, 77, 88, 99);
  expect_px(f, 7, 7, 77, 88, 99);
  // a gradient scales smoothly and keeps its order
  auto g = std::make_shared<Frame>();
  g->width = 2;
  g->height = 1;
  g->bgra = {0, 0, 0, 255, 200, 200, 200, 255};
  f = fit_frame(g, 8, 4);  // 8 x 4, same aspect ratio as 2 x 1? 2:1 yes, so no bars
  for (int x = 1; x < 8; ++x) CHECK(f->px(x, 0)[0] >= f->px(x - 1, 0)[0]);
  CHECK(f->px(0, 0)[0] == 0 && f->px(7, 0)[0] == 200);
  CHECK(!fit_frame(nullptr, 4, 4));
  // a different size from the output is scaled inside compose
  std::array<Layer, 4> l;
  l[0].frame = make_solid_frame(16, 9, 60, 60, 60);
  CompositeSettings s;
  s.width = 32;
  s.height = 18;
  s.transition = Transition::Cut;
  s.crossfader = 0;
  FramePtr o = compose(l, s);
  CHECK(o->width == 32 && o->height == 18);
  expect_px(o, 16, 9, 60, 60, 60);
}

void test_links() {
  fs::path dir = temp_dir("links");
  const std::string file = (dir / "video-links.json").string();
  LinkTable t;
  t.set(1, "/music/clips/a.mp4", ClipMapping{0, true});
  t.set(42, "/Users/\xe3\x83\x93\xe3\x83\x87\xe3\x82\xaa/\xd0\xba\xd0\xbb\xd0\xb8\xd0\xbf \xc3\xa9 \"q\".mp4", ClipMapping{-1.5, false});
  t.set(9007199254740000LL, "C:\\clips\\x.mov", ClipMapping{12.25, true});
  CHECK(t.size() == 3);
  std::string err;
  CHECK(t.save(file, &err));
  LinkTable u;
  u.set(5, "stale");
  CHECK(u.load(file, &err));
  CHECK(u.size() == 3 && !u.find(5));
  const VideoLink* l = u.find(42);
  CHECK(l && l->path == t.find(42)->path && near(l->mapping.offset, -1.5) && !l->mapping.loop);
  l = u.find(9007199254740000LL);
  CHECK(l && l->path == "C:\\clips\\x.mov" && near(l->mapping.offset, 12.25));
  CHECK(u.find(1)->mapping.loop);
  // non-ASCII file name for the table itself
  const std::string file2 = (dir / "\xe3\x83\xaa\xe3\x83\xb3\xe3\x82\xaf.json").string();
  CHECK(t.save(file2, &err));
  LinkTable v;
  CHECK(v.load(file2, &err) && v.size() == 3);
  // replace and remove
  t.set(1, "/other.mp4");
  CHECK(t.size() == 3 && t.find(1)->path == "/other.mp4");
  CHECK(t.remove(1) && !t.remove(1) && t.size() == 2);
  CHECK(t.save(file, &err));
  LinkTable w;
  CHECK(w.load(file, &err) && w.size() == 2);
  // missing file is an empty table; garbage keeps the table
  CHECK(w.load((dir / "none.json").string(), &err) && w.size() == 0);
  w.set(3, "keep");
  {
    std::ofstream bad(fs::path(dir / "bad.json"), std::ios::binary);
    bad << "{ not json";
  }
  CHECK(!w.load((dir / "bad.json").string(), &err) && !err.empty() && w.size() == 1);
  CHECK(!w.from_json("{\"version\":1}"));
  CHECK(w.from_json("{\"links\":[{\"track\":1,\"path\":\"a\"},{\"nope\":1},{\"track\":2,\"path\":\"b\",\"offset\":3}]}"));
  CHECK(w.size() == 2 && near(w.find(2)->mapping.offset, 3) && w.find(1)->mapping.loop);
  CHECK(!t.save((dir / "no" / "such" / "dir.json").string(), &err));
  std::error_code ec;
  fs::remove_all(dir, ec);
}

void test_stills() {
  CHECK(is_still_path("a.PNG") && is_still_path("/x.y/b.jpeg") && is_still_path("c.ppm"));
  CHECK(!is_still_path("a.mp4") && !is_still_path("/x.png/clip") && !is_still_path("noext"));
  fs::path dir = temp_dir("still");
  const fs::path ppm = dir / "p.ppm";
  {
    std::ofstream o(ppm, std::ios::binary);
    o << "P6\n# comment\n2 2\n255\n";
    const unsigned char px[12] = {255, 0, 0, 0, 255, 0, 0, 0, 255, 10, 20, 30};
    o.write(reinterpret_cast<const char*>(px), 12);
  }
  std::string err;
  auto s = open_still(ppm.string(), &err);
  CHECK(s && s->info().still && s->info().width == 2 && s->info().duration == 0);
  FramePtr a = s->frame_at(0, 0, true), b = s->frame_at(99, 1, false);
  CHECK(a && a == b);
  const std::uint8_t* p = a->px(0, 0);
  CHECK(p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255);  // red in, BGRA out
  p = a->px(1, 1);
  CHECK(p[0] == 30 && p[1] == 20 && p[2] == 10);
  // a still on a slot shows for any track time
  VideoSlot slot;
  slot.load(std::move(s), {});
  CHECK(slot.update(st(123.4), 0) == a);
  // bad files
  {
    std::ofstream o(dir / "trunc.ppm", std::ios::binary);
    o << "P6\n4 4\n255\nabc";
  }
  err.clear();
  CHECK(!open_still((dir / "trunc.ppm").string(), &err) && !err.empty());
  err.clear();
  CHECK(!open_still((dir / "missing.ppm").string(), &err) && !err.empty());
  err.clear();
  auto none = open_clip((dir / "missing.mp4").string(), &err);
  CHECK(!none && !err.empty());
  if (!video_decoding_available()) {  // a build without a decoder (FFmpeg missing): the stub's message
    err.clear();
    CHECK(!open_video_file("x.mp4", &err) && err == "video decoding is not available on this platform yet");
  } else {
    err.clear();
    CHECK(!open_video_file((dir / "missing.mp4").string(), &err) && !err.empty());
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
}

VideoMixer make_mixer() {
  return VideoMixer([](const std::string& path, std::string* err) -> std::unique_ptr<FrameSource> {
    if (path.find("bad") != std::string::npos) {
      if (err) *err = "bad clip";
      return nullptr;
    }
    return std::make_unique<SyntheticSource>(4.0, 10.0);
  });
}

TickInput tick_at(double t0, double t1, double x, double now) {
  TickInput in;
  in.decks[0] = st(t0);
  in.decks[1] = st(t1);
  in.audio_crossfader = x;
  in.now = now;
  return in;
}

void test_mixer() {
  VideoMixer m = make_mixer();
  CHECK(!m.settings().enabled);
  VideoOutput o = m.tick(tick_at(1, 2, 0, 0));
  CHECK(!o.frame && o.generation == 0);  // disabled: nothing happens
  VideoSettings s;
  s.enabled = true;
  s.width = 16;
  s.height = 9;
  s.transition = Transition::Cut;
  m.set_settings(s);
  o = m.tick(tick_at(1, 2, 0, 0));  // nothing loaded: black
  CHECK(o.frame && o.generation == 1 && o.frame->bgra[0] == 0 && o.frame->width == 16);
  std::string err;
  CHECK(!m.load_clip(0, "bad.mp4", &err) && err == "bad clip");
  CHECK(!m.load_clip(7, "ok.mp4", &err));
  CHECK(m.load_clip(0, "a.mp4") && m.load_clip(1, "b.mp4") && m.has_clip(0) && m.clip_path(1) == "b.mp4");
  // Cut with the audio crossfader: left then right
  o = m.tick(tick_at(1.0, 2.0, 0.0, 1.0));
  CHECK(idx(o.frame) == 10);
  const auto g = o.generation;
  CHECK(m.tick(tick_at(1.0, 2.0, 0.0, 1.01)).generation == g);  // same inputs: same picture, same generation
  o = m.tick(tick_at(1.0, 2.0, 1.0, 1.02));
  CHECK(idx(o.frame) == 20 && o.generation > g);
  o = m.tick(tick_at(1.0, 2.1, 1.0, 1.03));
  CHECK(idx(o.frame) == 21);
  // own crossfader instead of the audio one
  s.follow_audio_crossfader = false;
  s.crossfader = 0;
  m.set_settings(s);
  o = m.tick(tick_at(1.0, 2.1, 1.0, 1.04));
  CHECK(idx(o.frame) == 10);
  // per-deck fader
  s.transition = Transition::Fade;
  s.crossfader = 0;
  m.set_settings(s);
  TickInput in = tick_at(1.0, 2.1, 0, 1.05);
  in.decks[0].fader = 0.5;
  o = m.tick(in);
  CHECK(o.frame->bgra[0] == 5);
  // settings change forces a new picture of the new size
  s.width = 32;
  s.height = 18;
  m.set_settings(s);
  o = m.tick(in);
  CHECK(o.frame->width == 32 && o.frame->height == 18);
  m.unload_clip(0);
  CHECK(!m.has_clip(0));
  o = m.tick(in);
  CHECK(o.frame->bgra[0] == 0);
  CHECK(m.latest().generation == o.generation);
}

void test_mixer_links() {
  VideoMixer m = make_mixer();
  m.set_link(7, "linked.mp4", ClipMapping{3.0, false});
  m.set_link(8, "bad.mp4");
  CHECK(!m.on_track_loaded(0, 7));  // disabled
  VideoSettings s;
  s.enabled = true;
  s.width = 16;
  s.height = 9;
  m.set_settings(s);
  CHECK(m.on_track_loaded(0, 7) && m.clip_path(0) == "linked.mp4");
  CHECK(m.on_track_loaded(0, 7));  // already there
  CHECK(!m.on_track_loaded(0, 99) && !m.has_clip(0));  // a track without a link clears the deck
  std::string err;
  CHECK(!m.on_track_loaded(1, 8, &err) && !m.has_clip(1) && err == "bad clip");
  // the link's offset reaches the slot: track time 4 is clip time 1
  CHECK(m.on_track_loaded(2, 7));
  TickInput in;
  in.decks[2] = st(4.0);
  m.tick(in);
  CHECK(near(m.clip_info(2)->duration, 4.0));
  CHECK(m.remove_link(7) && !m.links().find(7));
}

}  // namespace

int main() {
  test_mapping();
  test_slot();
  test_slot_hold_last();
  test_compositor();
  test_fit();
  test_links();
  test_stills();
  test_mixer();
  test_mixer_links();
  std::puts("test_video: ok");
  return 0;
}
