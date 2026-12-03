// Disk-backed track storage: output equals memory mode sample for sample, the callback never reads a block that is not
// resident (injected "not resident" fault), cache files are removed on unload / exit / after a crash, and a full disk
// or a reached cap leaves the track in memory.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../src/audio/stemset.hpp"
#if !defined(_WIN32)
#include <unistd.h>
#endif
#include "check.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/track_storage.hpp"

using namespace deckhand;
namespace fs = std::filesystem;
namespace tsg = deckhand::track_storage;

namespace {

constexpr int kSr = 44100, kCh = 2;
constexpr double kSeconds = 40.0;
const double kPi = 3.14159265358979323846;

fs::path scratch_root() {
  const char* e = std::getenv("DH_TEST_SCRATCH");
  return e && *e ? fs::path(e) : fs::temp_directory_path();
}

std::size_t cache_files(const fs::path& dir) {
  std::size_t n = 0;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().filename().string().rfind("dhtrk-", 0) == 0) ++n;
  return n;
}

struct Wave {
  std::vector<float> pcm;
  std::vector<float> sl[4], sr[4];
  std::uint64_t frames = 0;
};

const Wave& wave() {
  static Wave w;
  if (!w.frames) {
    w.frames = static_cast<std::uint64_t>(kSeconds * kSr);
    w.pcm.resize(w.frames * 2);
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> nz(-0.05f, 0.05f);
    const double hz[4] = {1300, 6000, 110, 3100};
    for (int s = 0; s < 4; ++s) {
      w.sl[s].resize(w.frames);
      w.sr[s].resize(w.frames);
    }
    for (std::uint64_t i = 0; i < w.frames; ++i) {
      const double t = static_cast<double>(i) / kSr;
      float mixl = 0, mixr = 0;
      for (int s = 0; s < 4; ++s) {
        const double env = 1.0 + 0.3 * std::sin(2 * kPi * (0.7 + 0.31 * s) * t);
        w.sl[s][i] = 0.1f * static_cast<float>(env * std::sin(2 * kPi * hz[s] * t)) + nz(rng) * 0.2f;
        w.sr[s][i] = 0.1f * static_cast<float>(env * std::sin(2 * kPi * hz[s] * t + 0.4 * (s + 1))) + nz(rng) * 0.2f;
        mixl += w.sl[s][i];
        mixr += w.sr[s][i];
      }
      w.pcm[i * 2] = mixl;
      w.pcm[i * 2 + 1] = mixr;
    }
  }
  return w;
}

std::unique_ptr<LoadedTrack> track() {
  const Wave& w = wave();
  auto audio = std::make_shared<TrackAudio>();
  audio->sample_rate = kSr;
  audio->frames = w.frames;
  audio->pcm = w.pcm;
  build_waveform(*audio);
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio;
  t->track_id = 5;
  t->bpm = 120;
  t->grid.push_back({0, 120, 1});
  return t;
}

std::unique_ptr<StemSet> stems() {
  const Wave& w = wave();
  auto s = std::make_unique<StemSet>();
  const float* l[4] = {w.sl[0].data(), w.sl[1].data(), w.sl[2].data(), w.sl[3].data()};
  const float* r[4] = {w.sr[0].data(), w.sr[1].data(), w.sr[2].data(), w.sr[3].data()};
  s->assign_from_float(l, r, static_cast<std::int64_t>(w.frames), kSr);
  s->track_id = 5;
  return s;
}

Command cmd(Op op, int deck, float f = 0, int i = 0, double d = 0) {
  Command c;
  c.op = op;
  c.deck = static_cast<std::uint8_t>(deck);
  c.f = f;
  c.i = i;
  c.d = d;
  return c;
}

void render(Engine& e, std::vector<float>& out, double seconds, std::uint32_t block = 256) {
  const std::uint32_t frames = static_cast<std::uint32_t>(seconds * kSr);
  const std::size_t base = out.size();
  out.resize(base + static_cast<std::size_t>(frames) * kCh);
  for (std::uint32_t done = 0; done < frames;) {
    const std::uint32_t n = std::min<std::uint32_t>(block, frames - done);
    e.render(out.data() + base + static_cast<std::size_t>(done) * kCh, n);
    done += n;
  }
}

std::unique_ptr<Engine> engine() {
  auto e = std::make_unique<Engine>();
  e->configure_offline(kSr, kCh);
  return e;
}

// One scripted session: play, seek, reverse, loop, scratch, key lock, hot cues, stems on / off.
std::vector<float> scenario(bool with_stems) {
  auto e = engine();
  e->load(0, track());
  std::vector<float> out;
  render(*e, out, 0.05);
  if (with_stems) CHECK(e->stems_attach_set(0, stems()));
  e->send(cmd(Op::HotCueSetAt, 0, 0, 0, 30.0 * kSr));
  e->send(cmd(Op::HotCueSetAt, 0, 0, 1, 5.0 * kSr));
  e->send(cmd(Op::PlayToggle, 0));
  render(*e, out, 2.0);
  e->send(cmd(Op::Seek, 0, 0, 0, 20.0 * kSr));
  render(*e, out, 1.0);
  e->send(cmd(Op::Reverse, 0, 0, 1));
  render(*e, out, 1.0);
  e->send(cmd(Op::Reverse, 0, 0, 0));
  e->send(cmd(Op::BeatLoop, 0, 4.0f));
  render(*e, out, 3.0);
  e->send(cmd(Op::LoopToggle, 0));
  render(*e, out, 0.3);
  e->send(cmd(Op::JogTouch, 0, 0, 1));
  for (int i = 0; i < 20; ++i) {
    e->send(cmd(Op::JogTurn, 0, 0, 1, i < 10 ? 0.05 : -0.08));
    render(*e, out, 0.05);
  }
  e->send(cmd(Op::JogTouch, 0, 0, 0));
  render(*e, out, 0.5);
  if (with_stems) {
    e->stems_enable(0, 0);
    render(*e, out, 0.5);
    e->stems_enable(0, 1);
    render(*e, out, 0.5);
  }
  e->send(cmd(Op::KeyLock, 0, 0, 1));
  e->send(cmd(Op::Tempo, 0, 0.04f));
  render(*e, out, 2.0);
  e->send(cmd(Op::KeyShift, 0, 2.0f));
  render(*e, out, 1.0);
  e->send(cmd(Op::Slip, 0, 0, 1));
  e->send(cmd(Op::HotCueDown, 0, 0, 0));
  render(*e, out, 1.0);
  e->send(cmd(Op::HotCueUp, 0, 0, 0));
  e->send(cmd(Op::Seek, 0, 0, 0, 38.5 * kSr));  // runs off the end
  render(*e, out, 3.0);
  e->send(cmd(Op::Seek, 0, 0, 0, 0));
  render(*e, out, 0.5);
  e->collect_garbage();
  return out;
}

tsg::Config disk_cfg(const fs::path& dir) {
  tsg::Config c;
  c.mode = tsg::Mode::Disk;
  c.cache_dir = dir.string();
  c.min_track_bytes = 0;
  return c;
}

bool wait_for(const std::function<bool()>& f, double seconds = 10) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return f();
}

struct Veto {
  std::atomic<std::uint32_t> from{0xFFFFFFFFu};  // blocks >= from are refused
};
bool veto_fn(void* user, std::uint64_t, std::uint32_t block) { return block >= static_cast<Veto*>(user)->from.load(); }

}  // namespace

int main() {
  const fs::path root = scratch_root() / ("dh_trackstore_" + std::to_string(std::random_device{}()));
  const fs::path cache = root / "cache";
  fs::create_directories(root);

  // ---- mode names / parsing ----
  {
    tsg::Mode m;
    CHECK(tsg::parse_mode("Disk", m) && m == tsg::Mode::Disk);
    CHECK(tsg::parse_mode("memory", m) && m == tsg::Mode::Memory);
    CHECK(!tsg::parse_mode("ram", m));
    CHECK(std::string(tsg::mode_name(tsg::Mode::Disk)) == "disk");
  }

  // ---- 1. identical output, with and without stems ----
  for (int with_stems = 0; with_stems < 2; ++with_stems) {
    tsg::configure(tsg::Config{});  // memory
    tsg::TestHooks hk;
    tsg::set_test_hooks(hk);
    const std::vector<float> ref = scenario(with_stems != 0);
    CHECK(tsg::stats().stores == 0);

    tsg::configure(disk_cfg(cache));
    hk.blocking_claims = true;  // offline rendering runs faster than real time: let a claim read what it needs itself
    hk.poison = true;           // anything read from a block that is not resident would show
    tsg::set_test_hooks(hk);
    const std::uint64_t before = tsg::stats().underruns;
    const std::vector<float> got = scenario(with_stems != 0);
    const tsg::Stats st = tsg::stats();
    std::printf("equality (stems=%d): %zu samples, blocks read %llu, underruns %llu\n", with_stems, got.size(),
                static_cast<unsigned long long>(st.blocks_loaded), static_cast<unsigned long long>(st.underruns - before));
    CHECK(st.blocks_loaded > 0);
    CHECK(st.underruns == before);
    CHECK(got.size() == ref.size());
    CHECK(std::memcmp(got.data(), ref.data(), ref.size() * sizeof(float)) == 0);
    CHECK(cache_files(cache) == 0);  // everything unloaded with the engines
    CHECK(tsg::stats().stores == 0);
  }

  // ---- 2. the callback never reads an unready block ----
  for (int with_stems = 0; with_stems < 2; ++with_stems) {
    Veto veto;
    tsg::configure(disk_cfg(cache));
    tsg::TestHooks hk;
    hk.poison = true;
    hk.veto_block = veto_fn;
    hk.user = &veto;
    tsg::set_test_hooks(hk);  // not blocking: the real guard path
    auto e = engine();
    e->load(0, track());
    std::vector<float> out;
    render(*e, out, 0.05);
    if (with_stems) CHECK(e->stems_attach_set(0, stems()));
    veto.from = 10;  // from about 7.4 s on nothing may become resident (block 10 = frames 327680)
    e->send(cmd(Op::PlayToggle, 0));
    // normal play from the start (windows are warm and the prefetch keeps up well ahead of real time offline: wait per block)
    for (int i = 0; i < 40; ++i) {
      render(*e, out, 0.1);
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    float peak = 0;
    for (float v : out) peak = std::max(peak, std::fabs(v));
    CHECK(peak < 1.5f);  // poison would be astronomically loud
    // jump into the refused region: silence, counted, never poison
    const std::uint64_t u0 = tsg::stats().underruns;
    e->send(cmd(Op::Seek, 0, 0, 0, 25.0 * kSr));
    std::vector<float> gap;
    render(*e, gap, 0.5);
    float gp = 0;
    for (float v : gap) gp = std::max(gp, std::fabs(v));
    if (gp >= 1e-3f) {
      std::size_t at = 0;
      for (std::size_t k = 0; k < gap.size(); ++k) if (gap[k] != 0.0f) { at = k; break; }
      std::fprintf(stderr, "stems=%d first non-zero sample %zu = %g, peak %g, underruns %llu\n", with_stems, at / 2, static_cast<double>(gap[at]), static_cast<double>(gp), static_cast<unsigned long long>(tsg::stats().underruns - u0));
    }
    CHECK(gp < 1e-3f);  // filter tails of the faded deck are fine; poison would be huge
    CHECK(tsg::stats().underruns > u0);
    // reverse into it, a loop in it, a scratch in it: still nothing read
    e->send(cmd(Op::Reverse, 0, 0, 1));
    render(*e, gap, 0.3);
    e->send(cmd(Op::JogTouch, 0, 0, 1));
    e->send(cmd(Op::JogTurn, 0, 0, 1, 0.2));
    render(*e, gap, 0.3);
    for (float v : gap) CHECK(std::fabs(v) < 1e-3f);
    // lift the refusal: the deck recovers by itself, no restart
    veto.from = 0xFFFFFFFFu;
    e->send(cmd(Op::JogTouch, 0, 0, 0));
    e->send(cmd(Op::Reverse, 0, 0, 0));
    e->send(cmd(Op::Seek, 0, 0, 0, 25.0 * kSr));
    CHECK(wait_for([&] {
      std::vector<float> o;
      render(*e, o, 0.05);
      float p = 0;
      for (float v : o) p = std::max(p, std::fabs(v));
      return p > 0.01f && p < 1.5f;
    }));
    std::printf("guard (stems=%d): underruns counted %llu\n", with_stems, static_cast<unsigned long long>(tsg::stats().underruns - u0));
    e.reset();
    CHECK(cache_files(cache) == 0);
  }
  tsg::set_test_hooks(tsg::TestHooks{});

  // ---- 3. cleanup: unload, exit, crashed run ----
  {
    tsg::configure(disk_cfg(cache));
    tsg::TestHooks hk;
    hk.blocking_claims = true;
    tsg::set_test_hooks(hk);
    auto e = engine();
    e->load(0, track());
    CHECK(e->stems_attach_set(0, stems()));
    std::vector<float> out;
    render(*e, out, 0.1);
    CHECK(cache_files(cache) == 2);  // track + stems
    CHECK(tsg::stats().stores == 2);
    CHECK(tsg::stats().cache_bytes > 0);
    e->send(cmd(Op::Eject, 0));
    render(*e, out, 0.1);
    e->collect_garbage();
    CHECK(cache_files(cache) == 0);  // unloaded: files gone while the engine still runs
    CHECK(tsg::stats().stores == 0);
    e->load(0, track());
    render(*e, out, 0.1);
    CHECK(cache_files(cache) == 1);
    e.reset();
    CHECK(cache_files(cache) == 0);  // exit

    // files of a crashed run are removed when the folder is set; live ones and foreign files stay
    fs::create_directories(cache);
    const auto touch = [](const fs::path& p) {
      std::FILE* f = std::fopen(p.string().c_str(), "wb");
      CHECK(f);
      std::fputc('x', f);
      std::fclose(f);
    };
#if defined(_WIN32)
    const std::string other_pid = "4";  // the System process: always alive
#else
    const std::string other_pid = std::to_string(static_cast<long>(getppid()));
#endif
    const fs::path stale = cache / "dhtrk-2147483000-1.cache", alive = cache / ("dhtrk-" + other_pid + "-9.cache"), other = cache / "notes.txt";
    touch(stale);
    touch(alive);
    touch(other);
    tsg::Config c2 = disk_cfg(cache);
    c2.cache_dir = (cache / ".").string();  // a different spelling so the folder counts as new
    tsg::configure(c2);
    CHECK(!fs::exists(stale));
    CHECK(fs::exists(other));
    CHECK(fs::exists(alive));
    fs::remove(other);
    fs::remove(alive);
  }

  // ---- 4. disk full / cap: the track stays in memory and plays the same ----
  {
    tsg::configure(tsg::Config{});
    tsg::set_test_hooks(tsg::TestHooks{});
    const std::vector<float> ref = scenario(true);
    tsg::configure(disk_cfg(cache));
    tsg::TestHooks hk;
    hk.fail_write_after = 100000;  // the cache write fails after 100 kB
    hk.blocking_claims = true;
    tsg::set_test_hooks(hk);
    const std::uint64_t f0 = tsg::stats().fallbacks;
    const std::vector<float> got = scenario(true);
    CHECK(tsg::stats().fallbacks >= f0 + 2);  // track and stems
    CHECK(!tsg::stats().last_fallback.empty());
    CHECK(got.size() == ref.size() && std::memcmp(got.data(), ref.data(), ref.size() * sizeof(float)) == 0);
    CHECK(cache_files(cache) == 0);  // partial files removed
    tsg::set_test_hooks(tsg::TestHooks{});

    tsg::Config capped = disk_cfg(cache);
    capped.max_cache_bytes = 1 << 20;  // smaller than the track
    tsg::configure(capped);
    const std::uint64_t f1 = tsg::stats().fallbacks;
    auto e = engine();
    e->load(0, track());
    CHECK(tsg::stats().fallbacks == f1 + 1 && tsg::stats().stores == 0);
    e.reset();

    tsg::Config nodir = disk_cfg("");
    tsg::configure(nodir);  // no folder known: memory, never a guessed location
    auto e2 = engine();
    e2->load(0, track());
    CHECK(tsg::stats().stores == 0);
    e2.reset();

    tsg::Config small = disk_cfg(cache);
    small.min_track_bytes = 1ull << 30;  // small tracks are not worth a file
    tsg::configure(small);
    auto e3 = engine();
    e3->load(0, track());
    CHECK(tsg::stats().stores == 0);
    e3.reset();
  }

  tsg::configure(tsg::Config{});
  tsg::set_test_hooks(tsg::TestHooks{});
  std::error_code ec;
  fs::remove_all(root, ec);
  std::printf("test_track_storage ok\n");
  return 0;
}
