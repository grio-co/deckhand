// Engine-process IPC tests: lock-free structures (threads and fork), validation of everything the engine maps or
// receives (fuzzed), and the real deckhand-engine binary driven through RemoteEngine, including a UI killed with
// SIGKILL, an engine killed with SIGKILL, recording across both and stale-segment cleanup.
// On Windows the fork / kill / SIGTERM parts do not exist; platform/windows/tests/ipc_test.cpp covers the Windows IPC layer and
// the engine process (TerminateProcess instead of SIGKILL).
// Build with -fsanitize=address,undefined to check the engine-side parsers for out-of-bounds reads.
#if !defined(_WIN32)
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

#include "check.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/ipc.hpp"
#include "deckhand/audio/remote_engine.hpp"

using namespace deckhand;
using namespace deckhand::ipc;
namespace fs = std::filesystem;

namespace {

std::string g_helper;  // path of deckhand-engine

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wformat-security"
#endif
void note(const char* fmt, auto... a) {
  char buf[512];
  std::snprintf(buf, sizeof buf, fmt, a...);
  std::printf("%s\n", buf);
  std::fflush(stdout);
}

[[maybe_unused]] double now_s() { return static_cast<double>(now_ns()) / 1e9; }

std::unique_ptr<LoadedTrack> sine_track(double seconds, std::uint32_t sr = 44100, std::int64_t id = 77, const char* path = "/music/test tone.wav") {
  auto audio = std::make_shared<TrackAudio>();
  audio->sample_rate = sr;
  audio->frames = static_cast<std::uint64_t>(seconds * sr);
  audio->pcm.resize(audio->frames * 2);
  for (std::uint64_t i = 0; i < audio->frames; ++i)
    audio->pcm[i * 2] = audio->pcm[i * 2 + 1] = 0.25f * static_cast<float>(std::sin(2 * 3.14159265358979323846 * 220.0 * static_cast<double>(i) / sr));
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio;
  t->track_id = id;
  t->path = path;
  t->bpm = 120;
  t->grid.push_back({0, 120, 1});
  t->memory_cues = {1000, 5000};
  t->hot_cue[2] = 44100;
  t->cue_point = 0;
  return t;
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

#if defined(_WIN32)
void* shared_anon(std::size_t n) {  // one process only here (the fork test is POSIX-only)
  void* p = std::calloc(1, n);
  CHECK(p != nullptr);
  return p;
}
void shared_free(void* p, std::size_t) { std::free(p); }
#else
void* shared_anon(std::size_t n) {
  void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
  CHECK(p != MAP_FAILED);
  return p;
}
void shared_free(void* p, std::size_t n) { munmap(p, n); }
#endif

// ================================================================== lock-free structures
struct Blob {
  std::uint64_t w[24];
};

void test_seqlock_threads() {
  auto* slot = new SeqSlot<Blob>();
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (std::uint64_t n = 1; !stop; ++n) {
      Blob b;
      for (auto& x : b.w) x = n;
      slot->write(b);
    }
  });
  std::atomic<std::uint64_t> torn{0}, reads{0};
  std::vector<std::thread> readers;
  for (int r = 0; r < 3; ++r)
    readers.emplace_back([&] {
      for (int i = 0; i < 300000; ++i) {
        Blob b = slot->read();
        for (const auto x : b.w)
          if (x != b.w[0]) ++torn;
        ++reads;
      }
    });
  for (auto& t : readers) t.join();
  stop = true;
  writer.join();
  note("seqlock: %llu reads, %llu torn", static_cast<unsigned long long>(reads.load()), static_cast<unsigned long long>(torn.load()));
  CHECK(torn == 0);
  delete slot;
}

void test_ring_threads() {
  auto* ring = new CmdRing<1024>();
  ring->reset();
  constexpr int kProducers = 4, kEach = 60000;
  std::vector<std::thread> producers;
  for (int p = 0; p < kProducers; ++p)
    producers.emplace_back([&, p] {
      for (int n = 0; n < kEach; ++n) {
        WireCommand w;
        w.op = static_cast<std::uint8_t>(p);
        w.d = n;
        while (!ring->push(w)) std::this_thread::yield();
      }
    });
  std::vector<int> next(kProducers, 0);
  int got = 0;
  bool ordered = true;
  while (got < kProducers * kEach) {
    WireCommand w;
    if (!ring->pop(w)) {
      std::this_thread::yield();
      continue;
    }
    if (static_cast<int>(w.d) != next[w.op]++) ordered = false;
    ++got;
  }
  for (auto& t : producers) t.join();
  CHECK(ordered);
  WireCommand w;
  CHECK(!ring->pop(w));
  note("mpsc ring: %d commands from %d producers, per-producer order kept", got, kProducers);
  delete ring;
}

void test_spsc_threads() {
  auto* ev = new SpscShared<WireEvent, 256>();
  auto* st = new StreamShared<1024>();
  std::thread prod([&] {
    for (int n = 0; n < 200000; ++n) {
      WireEvent e;
      e.sched_id = static_cast<std::uint64_t>(n);
      while (!ev->push(e)) std::this_thread::yield();
    }
  });
  std::uint64_t expect = 0;
  while (expect < 200000) {
    WireEvent e;
    if (!ev->pop(e)) continue;
    CHECK(e.sched_id == expect);
    ++expect;
  }
  prod.join();
  // stream ring: frame k holds (k, -k)
  std::thread sp([&] {
    std::uint64_t k = 0;
    float buf[2 * 64];
    while (k < 300000) {
      const std::size_t room = std::min<std::size_t>(st->free_frames(), 64);
      for (std::size_t i = 0; i < room; ++i) {
        buf[2 * i] = static_cast<float>(k + i);
        buf[2 * i + 1] = -static_cast<float>(k + i);
      }
      k += st->push(buf, room);
    }
  });
  std::uint64_t seen = 0;
  float out[2 * 100];
  while (seen < 300000) {
    const std::size_t n = st->pop(out, 100);
    for (std::size_t i = 0; i < n; ++i) {
      CHECK(out[2 * i] == static_cast<float>(seen + i) && out[2 * i + 1] == -static_cast<float>(seen + i));
    }
    seen += n;
  }
  sp.join();
  note("event and stream rings: in order, nothing lost");
  delete ev;
  delete st;
}

#if !defined(_WIN32)
// Same structures, two processes: a child hammers commands and snapshots, the parent checks them.
void test_fork_shared() {
  auto* sh = static_cast<Shared*>(shared_anon(sizeof(Shared)));
  init_shared(*sh);
  const pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    for (std::uint64_t n = 1; n <= 200000; ++n) {
      DeckView v;
      v.track_id = static_cast<std::int64_t>(n);
      v.position = static_cast<double>(n);
      v.length = static_cast<double>(n) * 2;
      sh->deck[0].write(v);
      WireCommand w;
      w.d = static_cast<double>(n);
      while (!sh->cmd.push(w)) {}
    }
    _exit(0);
  }
  std::uint64_t popped = 0, last_seen = 0, inconsistent = 0;
  while (popped < 200000) {
    WireCommand w;
    if (sh->cmd.pop(w)) {
      CHECK(static_cast<std::uint64_t>(w.d) == popped + 1);
      ++popped;
    }
    const DeckView v = sh->deck[0].read();
    if (v.position != static_cast<double>(v.track_id) || v.length != 2.0 * v.position) ++inconsistent;
    if (v.track_id == 0) continue;  // the writer was busy for longer than a reader waits: an empty snapshot, never a torn one
    CHECK(static_cast<std::uint64_t>(v.track_id) >= last_seen);
    last_seen = static_cast<std::uint64_t>(v.track_id);
  }
  int st = 0;
  waitpid(child, &st, 0);
  CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  CHECK(inconsistent == 0);
  note("fork: 200000 commands + snapshots across processes, %llu inconsistent reads", static_cast<unsigned long long>(inconsistent));

  // A producer killed mid-stream may leave a hole; a reset (what Attach does) makes the ring usable again.
  const pid_t killed = fork();
  CHECK(killed >= 0);
  if (killed == 0) {
    for (;;) {
      WireCommand w;
      sh->cmd.push(w);
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  kill(killed, SIGKILL);
  waitpid(killed, &st, 0);
  sh->cmd.reset();
  WireCommand w;
  CHECK(!sh->cmd.pop(w));
  w.d = 42;
  CHECK(sh->cmd.push(w));
  WireCommand r;
  CHECK(sh->cmd.pop(r) && r.d == 42);
  note("fork: ring usable again after a producer was killed mid-stream");
  shared_free(sh, sizeof(Shared));
}

#endif  // !_WIN32

// ================================================================== validation
std::vector<std::uint8_t> block_bytes(const LoadedTrack& t, BlockKind kind = BlockKind::Track) {
  const std::string name = "/dhtest." + std::to_string(current_pid());
  std::string error;
  Shm::remove(name);
  if (kind == BlockKind::Track) CHECK(create_track_block(name, 3, 99, t, error));
  else {
    LoadedSample s;
    s.audio = t.audio;
    s.bpm = 128;
    s.loop = true;
    CHECK(create_sample_block(name, 3, 99, s, error));
  }
  Shm shm;
  CHECK(Shm::open(name, false, shm, error));
  Shm::remove(name);
  const auto* p = static_cast<const std::uint8_t*>(shm.data());
  return std::vector<std::uint8_t>(p, p + static_cast<const BlockHeader*>(shm.data())->total_size);
}

void test_blocks() {
  const auto src = sine_track(2.0);
  // round trip through real shared memory
  const std::string name = "/dhtest.rt." + std::to_string(current_pid());
  std::string error;
  CHECK(create_track_block(name, 5, 1234, *src, error));
  CHECK(map_track_block(name, 6, 1234, error) == nullptr && error == "stale block");  // wrong slot
  CHECK(map_track_block(name, 5, 1235, error) == nullptr && error == "stale block");  // wrong generation
  auto t = map_track_block(name, 5, 1234, error);
  Shm::remove(name);
  CHECK(t);
  CHECK(t->audio->ext_pcm && t->audio->pcm.empty() && t->audio->frames == src->audio->frames);
  CHECK(std::memcmp(t->audio->data(), src->audio->pcm.data(), src->audio->frames * 8) == 0);
  CHECK(t->track_id == 77 && t->path == "/music/test tone.wav" && t->bpm == 120);
  CHECK(t->grid.size() == 1 && t->memory_cues.size() == 2 && t->hot_cue[2] == 44100 && t->hot_cue[0] == -1);
  // the engine plays straight from the mapping
  Engine e;
  e.configure_offline(44100, 2);
  e.load(0, std::move(t));
  e.send(cmd(Op::PlayToggle, 0));
  std::vector<float> out(2 * 4410);
  e.render(out.data(), 4410);
  e.render(out.data(), 4410);
  CHECK(e.deck(0).loaded && e.deck(0).playing && e.deck(0).position > 4000);
  note("block: shared-memory round trip plays (position %.0f)", e.deck(0).position);

  // malformed blocks are rejected, never crash
  const std::vector<std::uint8_t> good = block_bytes(*src);
  ParsedBlock pb;
  CHECK(parse_block(good.data(), good.size(), BlockKind::Track, pb, error));
  CHECK(!parse_block(good.data(), good.size(), BlockKind::Sample, pb, error));
  CHECK(!parse_block(good.data(), good.size() - 1, BlockKind::Track, pb, error));  // shorter than total_size
  CHECK(!parse_block(good.data(), 10, BlockKind::Track, pb, error));
  CHECK(!parse_block(nullptr, 0, BlockKind::Track, pb, error));
  const auto mutate = [&](auto fn) {
    std::vector<std::uint8_t> b = good;
    fn(*reinterpret_cast<BlockHeader*>(b.data()));
    // exact-size heap copy so address-sanitizer sees any read past the end
    std::vector<std::uint8_t> exact(b.begin(), b.end());
    return parse_block(exact.data(), exact.size(), BlockKind::Track, pb, error);
  };
  CHECK(mutate([](BlockHeader&) {}));
  CHECK(!mutate([](BlockHeader& h) { h.magic ^= 1; }));
  CHECK(!mutate([](BlockHeader& h) { h.sealed = 0; }));
  CHECK(!mutate([](BlockHeader& h) { h.frames = ~0ull; }));
  CHECK(!mutate([](BlockHeader& h) { h.frames = h.frames * 2; }));
  CHECK(!mutate([](BlockHeader& h) { h.frames = 0; }));
  CHECK(!mutate([](BlockHeader& h) { h.pcm_offset = h.total_size; }));
  CHECK(!mutate([](BlockHeader& h) { h.pcm_offset = ~0ull - 3; }));
  CHECK(!mutate([](BlockHeader& h) { h.pcm_offset += 4; }));  // misaligned
  CHECK(!mutate([](BlockHeader& h) { h.total_size = ~0ull; }));
  CHECK(!mutate([](BlockHeader& h) { h.sample_rate = 0; }));
  CHECK(!mutate([](BlockHeader& h) { h.sample_rate = 4000000; }));
  CHECK(!mutate([](BlockHeader& h) { h.grid_count = 0xFFFFFFFFu; }));
  CHECK(!mutate([](BlockHeader& h) { h.grid_count = 1000; }));
  CHECK(!mutate([](BlockHeader& h) { h.grid_offset = ~0ull - 7; }));
  CHECK(!mutate([](BlockHeader& h) { h.memcue_count = 5000; }));
  CHECK(!mutate([](BlockHeader& h) { h.path_len = 100000; }));
  CHECK(!mutate([](BlockHeader& h) { h.bpm = std::nan(""); }));
  CHECK(!mutate([](BlockHeader& h) { h.cue_point = INFINITY; }));
  CHECK(!mutate([](BlockHeader& h) { h.hot_cue[3] = std::nan(""); }));
  CHECK(!mutate([](BlockHeader& h) { h.kind = 9; }));
  {  // bad grid content and audio content
    std::vector<std::uint8_t> b = good;
    const auto* h = reinterpret_cast<const BlockHeader*>(b.data());
    auto* g = reinterpret_cast<WireGrid*>(b.data() + h->grid_offset);
    g->bpm = 0;
    CHECK(!parse_block(b.data(), b.size(), BlockKind::Track, pb, error));
    g->bpm = 120;
    g->bar_beat = 0;
    CHECK(!parse_block(b.data(), b.size(), BlockKind::Track, pb, error));
    g->bar_beat = 1;
    CHECK(parse_block(b.data(), b.size(), BlockKind::Track, pb, error));
    const float nan = std::nanf("");
    std::memcpy(b.data() + h->pcm_offset + 4000, &nan, 4);
    CHECK(!parse_block(b.data(), b.size(), BlockKind::Track, pb, error));
    CHECK(parse_block(b.data(), b.size(), BlockKind::Track, pb, error, /*scan_pcm=*/false));
  }

  // fuzz: random flips anywhere (biased to the header), random sizes, pure noise
  std::mt19937_64 rng(12345);
  int accepted = 0;
  const std::vector<std::uint8_t> small = block_bytes(*sine_track(0.05));
  for (int iter = 0; iter < 60000; ++iter) {
    std::vector<std::uint8_t> b = small;
    const int flips = 1 + static_cast<int>(rng() % 8);
    for (int k = 0; k < flips; ++k) {
      const std::size_t at = rng() % 3 == 0 ? rng() % b.size() : rng() % std::min<std::size_t>(b.size(), sizeof(BlockHeader) + 128);
      b[at] = static_cast<std::uint8_t>(rng());
    }
    if (rng() % 4 == 0) b.resize(rng() % (b.size() + 1));
    std::vector<std::uint8_t> exact(b.begin(), b.end());
    ParsedBlock parsed;
    if (parse_block(exact.data(), exact.size(), BlockKind::Track, parsed, error, rng() % 2)) {
      ++accepted;
      // whatever got through must lie inside the buffer
      const auto* base = exact.data();
      CHECK(reinterpret_cast<const std::uint8_t*>(parsed.pcm) >= base);
      CHECK(reinterpret_cast<const std::uint8_t*>(parsed.pcm) + parsed.h.frames * 8 <= base + exact.size());
      CHECK(parsed.grid.size() == parsed.h.grid_count);
      for (const GridSection& g : parsed.grid) CHECK(g.bpm > 0 && std::isfinite(g.first_beat_frame));
    }
  }
  for (int iter = 0; iter < 20000; ++iter) {
    std::vector<std::uint8_t> b(rng() % 4096);
    for (auto& x : b) x = static_cast<std::uint8_t>(rng());
    ParsedBlock parsed;
    CHECK(!parse_block(b.data(), b.size(), BlockKind::Track, parsed, error));
  }
  note("block fuzz: 80000 malformed blocks, %d survived mutation (all in bounds)", accepted);
}

void test_commands_and_wire() {
  Command c;
  WireCommand w;
  // track preparation ops (protocol 3): pointer command refused, slots and ranges checked
  w.op = static_cast<std::uint8_t>(Op::ReplaceMeta);
  CHECK(!validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::HotCueSetAt);
  w.i = kHotCues;
  w.d = 1000;
  CHECK(!validate_command(w, c));
  w.i = kHotCues - 1;
  CHECK(validate_command(w, c) && c.op == Op::HotCueSetAt);
  w.d = -1;
  CHECK(validate_command(w, c));
  w.d = std::nan("");
  CHECK(!validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::PreviewLoad);
  CHECK(!validate_command(w, c));
  w.op = static_cast<std::uint8_t>(Op::PreviewMaster);
  w.i = 2;
  CHECK(!validate_command(w, c));
  w.i = 1;
  CHECK(validate_command(w, c));
  w.op = static_cast<std::uint8_t>(Op::PreviewSeek);
  w.d = -5;
  CHECK(!validate_command(w, c));
  w.d = 1000;
  CHECK(validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::Metronome);
  w.i = 2;
  CHECK(!validate_command(w, c));
  w.i = -1;
  CHECK(validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::MetronomeLevel);
  w.f = 2.0f;
  CHECK(!validate_command(w, c));
  w.f = 0.5f;
  w.deck = 200;  // global scope ignores the deck
  CHECK(validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::PlayToggle);
  CHECK(validate_command(w, c) && c.op == Op::PlayToggle);
  w.op = static_cast<std::uint8_t>(Op::Load);
  CHECK(!validate_command(w, c));
  w.op = static_cast<std::uint8_t>(Op::SchedInsert);
  CHECK(!validate_command(w, c));
  w.op = static_cast<std::uint8_t>(Op::Count);
  CHECK(!validate_command(w, c));
  w.op = 255;
  CHECK(!validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::Seek);
  w.d = std::nan("");
  CHECK(!validate_command(w, c));
  w.d = 1e300;
  CHECK(!validate_command(w, c));
  w.d = 100;
  w.deck = 9;
  CHECK(!validate_command(w, c));
  w.deck = 3;
  CHECK(validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::HotCueDown);
  w.i = kHotCues;
  CHECK(!validate_command(w, c));
  w.i = kHotCues - 1;
  CHECK(validate_command(w, c));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::FxEnable);
  w.deck = kFxMaster;
  w.i = 2;
  CHECK(validate_command(w, c));
  w.i = 3;
  CHECK(!validate_command(w, c));

  // Fuzz: whatever validate_command lets through must be safe to run in a real engine.
  Engine e;
  e.configure_offline(44100, 4);
  e.load(0, sine_track(20.0));
  e.load(1, sine_track(20.0, 48000, 78));
  LoadedSample* unused = nullptr;
  (void)unused;
  std::mt19937_64 rng(777);
  std::vector<float> out(4 * 512);
  int accepted = 0, total = 40000;
  const double specials[] = {0, 1, -1, 0.5, 1e9, -1e9, 1e-30, 3.0e38, 44100, 12345.678};
  for (int n = 0; n < total; ++n) {
    WireCommand f;
    f.op = static_cast<std::uint8_t>(rng() % 3 == 0 ? rng() : rng() % (static_cast<int>(Op::Count) + 4));
    f.deck = static_cast<std::uint8_t>(rng() % 3 == 0 ? rng() : rng() % 6);
    f.i = rng() % 4 == 0 ? static_cast<std::int32_t>(rng()) : static_cast<std::int32_t>(rng() % 20) - 2;
    const auto pick = [&]() -> double {
      if (rng() % 5 == 0) {
        std::uint64_t bits = rng();
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
      }
      return specials[rng() % 10] * (rng() % 2 ? 1 : -1);
    };
    f.f = static_cast<float>(pick());
    f.d = pick();
    if (validate_command(f, c)) {
      ++accepted;
      e.send(c);
    }
    if (n % 200 == 199) {
      e.send(cmd(Op::PlayToggle, 0));
      e.send(cmd(Op::PlayToggle, 1));
      e.render(out.data(), 512);
      for (const float x : out) CHECK(std::isfinite(x));
      e.collect_garbage();
      EngineEvent ev;
      while (e.poll(ev)) {}
    }
  }
  note("command fuzz: %d of %d random commands accepted and rendered, output always finite", accepted, total);

  // Reader and writer round trips, plus garbage
  Wr wr;
  wr.u8(7), wr.u32(0xDEADBEEF), wr.str("hello"), wr.f64(2.5), wr.i64(-5);
  Rd rd(wr.bytes().data(), wr.bytes().size());
  CHECK(rd.u8() == 7 && rd.u32() == 0xDEADBEEF && rd.str() == "hello" && rd.f64() == 2.5 && rd.i64() == -5 && rd.ok());
  CHECK(rd.u8() == 0 && !rd.ok());
  for (int iter = 0; iter < 20000; ++iter) {
    std::vector<std::uint8_t> b(rng() % 64);
    for (auto& x : b) x = static_cast<std::uint8_t>(rng());
    Rd r(b.data(), b.size());
    for (int k = 0; k < 8; ++k) {
      r.str();
      r.u64();
      r.u8();
    }
  }

  // The shared segment itself filled with garbage: pops and reads stay inside it.
  auto* sh = static_cast<Shared*>(shared_anon(sizeof(Shared)));
  for (int round = 0; round < 50; ++round) {
    auto* bytes = reinterpret_cast<std::uint8_t*>(sh);
    for (std::size_t i = 0; i < sizeof(Shared); ++i) bytes[i] = static_cast<std::uint8_t>(rng());
    WireCommand wc;
    WireEvent we;
    float buf[2 * 64];
    for (int k = 0; k < 5000; ++k) {
      sh->cmd.pop(wc);
      sh->events.pop(we);
      sh->stream.pop(buf, 64);
    }
    sh->deck[0].read();
    sh->hub.read();
    std::string err;
    CHECK(!check_shared(sh, sizeof(Shared), err));
  }
  shared_free(sh, sizeof(Shared));
  note("garbage segment: rings and snapshots stay in bounds");
}


// The microphone commands cross the boundary with the same discipline as every other field.
void test_mic_wire() {
  Command c;
  WireCommand w;
  const auto ok = [&](Op op, int i, float f) {
    w = WireCommand{};
    w.op = static_cast<std::uint8_t>(op);
    w.i = i;
    w.f = f;
    return validate_command(w, c) && c.op == op && c.i == i && c.f == f;
  };
  CHECK(ok(Op::MicOn, 1, 0) && ok(Op::MicOn, 0, 0) && ok(Op::MicOn, -1, 0) && !ok(Op::MicOn, 2, 0) && !ok(Op::MicOn, -2, 0));
  CHECK(ok(Op::MicMonitor, 1, 0) && !ok(Op::MicMonitor, 5, 0));
  CHECK(ok(Op::MicTalkover, 2, 0) && ok(Op::MicTalkover, -1, 0) && !ok(Op::MicTalkover, 3, 0));
  CHECK(ok(Op::MicLevel, 0, 0.5f) && ok(Op::MicLevel, 0, 1.0f) && !ok(Op::MicLevel, 0, 1.5f) && !ok(Op::MicLevel, 0, -0.5f));
  CHECK(ok(Op::MicEqLow, 0, 0.5f) && !ok(Op::MicEqLow, 0, 7.0f) && ok(Op::MicEqHigh, 0, 0.0f) && !ok(Op::MicEqHigh, 0, std::nanf("")));
  CHECK(ok(Op::MicTalkoverDepth, 0, -12.0f) && ok(Op::MicTalkoverDepth, 0, 0.0f) && ok(Op::MicTalkoverDepth, 0, -24.0f));
  CHECK(!ok(Op::MicTalkoverDepth, 0, -40.0f) && !ok(Op::MicTalkoverDepth, 0, 6.0f));
  CHECK(ok(Op::MicGate, 0, -50.0f) && ok(Op::MicGate, 0, -80.0f) && !ok(Op::MicGate, 0, 0.0f) && !ok(Op::MicGate, 0, -120.0f));
  w = WireCommand{};
  w.op = static_cast<std::uint8_t>(Op::MicOn);
  w.deck = 200;  // the deck field is ignored for global ops, not trusted
  w.i = 1;
  CHECK(validate_command(w, c) && c.deck == 0);
  CHECK(ok(Op::RecStart, 1, 0) && !ok(Op::RecStart, 2, 0) && ok(Op::StreamEnable, 3, 0) && !ok(Op::StreamEnable, 4, 0));
  CHECK(kProtocolVersion >= 2);
  note("microphone commands: validated on the wire");
}

// Output health crosses the segment unchanged; numbers the other process could have spoiled read as 0.
void test_health_wire() {
  EngineHealth h;
  h.callbacks = 1234567;
  h.xruns = 3;
  h.late_callbacks = 5;
  h.callback_max_us = 6100.5;
  h.callback_mean_us = 412.25;
  h.callback_busy_s = 509.75;
  h.period_us = 5333.3;
  h.sample_rate = 48000;
  h.buffer_frames = 256;
  h.rss_bytes = 91226112;
  h.uptime_s = 7200.5;
  auto* slot = new SeqSlot<HealthInfo>();
  slot->write(health_to_wire(h));
  const EngineHealth r = health_from_wire(slot->read());
  CHECK(r.callbacks == h.callbacks && r.xruns == h.xruns && r.late_callbacks == h.late_callbacks);
  CHECK(r.callback_max_us == h.callback_max_us && r.callback_mean_us == h.callback_mean_us && r.callback_busy_s == h.callback_busy_s);
  CHECK(r.period_us == h.period_us && r.sample_rate == h.sample_rate && r.buffer_frames == h.buffer_frames);
  CHECK(r.rss_bytes == h.rss_bytes && r.uptime_s == h.uptime_s);
  HealthInfo bad = health_to_wire(h);
  bad.callback_max_us = std::nan("");
  bad.callback_mean_us = -1;
  bad.period_us = HUGE_VAL;
  const EngineHealth b = health_from_wire(bad);
  CHECK(b.callback_max_us == 0 && b.callback_mean_us == 0 && b.period_us == 0 && b.xruns == 3);
  delete slot;
  CHECK(kProtocolVersion >= 15);
  note("engine health: round trip through the segment");
}

#if !defined(_WIN32)
// ================================================================== two processes, real engine binary
struct Wav {
  bool valid = false;
  std::uint64_t frames = 0;
};
Wav read_wav(const std::string& path) {
  Wav w;
  std::ifstream f(path, std::ios::binary);
  std::vector<char> head(80);
  if (!f.read(head.data(), 80)) return w;
  const std::uint64_t size = fs::file_size(path);
  if (std::memcmp(head.data(), "RIFF", 4) || std::memcmp(head.data() + 8, "WAVE", 4) || std::memcmp(head.data() + 72, "data", 4)) return w;
  std::uint32_t riff = 0, data = 0;
  std::memcpy(&riff, head.data() + 4, 4);
  std::memcpy(&data, head.data() + 76, 4);
  w.valid = riff == size - 8 && data == size - 80;
  w.frames = data / 6;
  return w;
}

RemoteEngine::Options options_for(const std::string& dir) {
  RemoteEngine::Options o;
  o.data_dir = dir;
  o.helper_path = g_helper;
  o.null_audio = true;
  o.log_level = 2;
  o.backoff_ms = 100;
  return o;
}

bool wait_for(auto pred, double seconds) {
  const double end = now_s() + seconds;
  while (now_s() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return pred();
}

void stop_engine_if_any(const std::string& dir) {
  std::string error;
  RemoteEngine::Options o = options_for(dir);
  o.auto_restart = false;
  RemoteEngine probe(o);
  // attach only if one runs: connect() would start one, which we then immediately stop
  if (probe.connect(error)) probe.shutdown_remote(0);
}

void test_two_process(const std::string& base) {
  const std::string dir = base + "/data1";
  fs::create_directories(dir);
  SessionNames names;
  std::string error;
  CHECK(session_names(dir, names, error));
  CHECK(names.shm_main.size() <= 31 && names.block(63).size() <= 31 && names.socket.size() < 100);

  // stale leftovers from a dead engine and a dead UI must not matter
  {
    Shm junk;
    CHECK(Shm::create(names.shm_main, 4096, junk, error));
    Shm blk;
    CHECK(Shm::create(names.block(5), 4096, blk, error));
    std::ofstream(names.socket) << "stale";
  }

  int to_parent[2];
  CHECK(pipe(to_parent) == 0);
  const pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {  // ---- client A: starts the engine, loads, plays, records, then waits to be killed
    close(to_parent[0]);
    RemoteEngine eng(options_for(dir));
    std::string err;
    if (!eng.connect(err)) {
      dprintf(to_parent[1], "fail connect %s\n", err.c_str());
      _exit(1);
    }
    OutputConfig oc;
    if (!eng.start(oc, err)) {
      dprintf(to_parent[1], "fail start %s\n", err.c_str());
      _exit(1);
    }
    eng.load(0, sine_track(300.0));
    if (!wait_for([&] { return eng.deck(0).loaded; }, 10)) {
      dprintf(to_parent[1], "fail load\n");
      _exit(1);
    }
    eng.send(cmd(Op::MasterLevel, 0, 0.0f));
    eng.send(cmd(Op::PlayToggle, 0));
    if (!eng.record_open(base + "/rec1.wav", false, err)) {
      dprintf(to_parent[1], "fail rec %s\n", err.c_str());
      _exit(1);
    }
    const unsigned long long rec_clock = eng.clock_frames();
    wait_for([&] { return eng.deck(0).position > 22050; }, 5);
    const DeckView v = eng.deck(0);
    dprintf(to_parent[1], "ready %.3f %llu %llu %u %llu\n", v.position, static_cast<unsigned long long>(eng.clock_frames()),
            static_cast<unsigned long long>(now_ns()), eng.engine_pid(), rec_clock);
    for (;;) pause();
  }
  close(to_parent[1]);
  char line[256] = {};
  CHECK(read(to_parent[0], line, sizeof line - 1) > 0);
  CHECK(std::strncmp(line, "ready", 5) == 0);
  double pos0 = 0;
  unsigned long long clock0 = 0, ns0 = 0, rec_clock = 0;
  unsigned epid = 0;
  CHECK(std::sscanf(line, "ready %lf %llu %llu %u %llu", &pos0, &clock0, &ns0, &epid, &rec_clock) == 5);
  note("client A: engine pid %u, deck A position %.0f frames, clock %llu", epid, pos0, clock0);
  CHECK(process_alive(epid));
  // stale objects were collected by the engine at start-up
  {
    Shm probe;
    std::string e2;
    CHECK(!Shm::open(names.block(5), false, probe, e2));
  }

  kill(child, SIGKILL);  // the UI dies without any goodbye
  int st = 0;
  waitpid(child, &st, 0);
  CHECK(WIFSIGNALED(st));
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  CHECK(process_alive(epid));  // the engine does not care

  // ---- client B: a brand new process attaches to the running engine
  RemoteEngine eng(options_for(dir));
  std::vector<RemoteEngine::Status> statuses;
  std::mutex mu;
  eng.set_status_callback([&](RemoteEngine::Status s, const std::string&) {
    std::lock_guard<std::mutex> lock(mu);
    statuses.push_back(s);
  });
  CHECK(eng.connect(error));
  CHECK(eng.attached_existing() && eng.engine_pid() == epid);
  const DeckView v = eng.deck(0);
  const unsigned long long ns1 = now_ns(), clock1 = eng.clock_frames();
  const double gap = static_cast<double>(ns1 - ns0) / 1e9;
  const double advanced = (v.position - pos0) / v.sample_rate, clocked = static_cast<double>(clock1 - clock0) / eng.sample_rate();
  note("client B after kill -9 of A: gap %.3f s, deck advanced %.3f s (%.0f frames), engine clock advanced %.3f s", gap, advanced,
       v.position - pos0, clocked);
  CHECK(v.loaded && v.playing && v.track_id == 77);
  CHECK(std::fabs(advanced - gap) < 0.12);   // sample-count continuity: it played on through the gap
  CHECK(std::fabs(clocked - gap) < 0.12);
  std::int64_t id = 0;
  std::string path;
  CHECK(eng.deck_info(0, id, path) && id == 77 && path == "/music/test tone.wav");
  CHECK(eng.running() && eng.sample_rate() > 0 && eng.output_channels() == 2);
  note("state recovered: deck A track %lld, %s", static_cast<long long>(id), path.c_str());

  // recording survived the UI's death
  RecorderStatus rs = eng.recorder_status();
  CHECK(rs.recording && eng.recorder_path() == base + "/rec1.wav");
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const unsigned long long clock_stop = eng.clock_frames();
  eng.record_stop();
  eng.record_close();
  const Wav w = read_wav(base + "/rec1.wav");
  const double expect_frames = static_cast<double>(clock_stop - rec_clock);
  note("recording across the UI kill: valid WAV=%d, %llu frames (engine clock span since the recording started %.0f)", w.valid ? 1 : 0,
       static_cast<unsigned long long>(w.frames), expect_frames);
  CHECK(w.valid);
  CHECK(std::fabs(static_cast<double>(w.frames) - expect_frames) < 0.15 * eng.sample_rate());

  // the new UI can drive the old engine's decks
  eng.send(cmd(Op::Seek, 0, 0, 0, 1000));
  CHECK(wait_for([&] { return std::fabs(eng.deck(0).position - 1000) < 20000 && eng.deck(0).position < 30000; }, 2));
  CHECK(eng.devices().size() == 1);
  // commands the engine must refuse
  Command bad;
  bad.op = Op::HotCueDown;
  bad.i = 99;
  eng.send(bad);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  // ---- the engine dies: the client notices, restarts it, decks are empty, audio can be opened again
  const std::uint32_t old_pid = eng.engine_pid();
  kill(static_cast<pid_t>(old_pid), SIGKILL);
  CHECK(wait_for([&] {
    std::lock_guard<std::mutex> lock(mu);
    return std::find(statuses.begin(), statuses.end(), RemoteEngine::Status::Restarted) != statuses.end();
  }, 8));
  CHECK(eng.engine_pid() != old_pid && process_alive(eng.engine_pid()));
  {
    std::lock_guard<std::mutex> lock(mu);
    CHECK(std::find(statuses.begin(), statuses.end(), RemoteEngine::Status::Died) != statuses.end());
  }
  CHECK(!eng.deck(0).loaded && !eng.running());
  OutputConfig oc;
  CHECK(eng.start(oc, error));
  eng.load(1, sine_track(10.0, 48000, 5, "/x.wav"));
  CHECK(wait_for([&] { return eng.deck(1).loaded; }, 5));
  eng.send(cmd(Op::MasterLevel, 0, 0.0f));
  eng.send(cmd(Op::PlayToggle, 1));
  CHECK(wait_for([&] { return eng.deck(1).position > 4800; }, 5));
  note("engine killed: detected, restarted as pid %u, decks empty, new load plays", eng.engine_pid());

  // a second recording, finalised by a clean shutdown
  CHECK(eng.record_open(base + "/rec2.wav", false, error));
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  eng.shutdown_remote(50);
  CHECK(wait_for([&] {
    Shm probe;
    std::string e2;
    return !Shm::open(names.shm_main, false, probe, e2);
  }, 3));
  const Wav w2 = read_wav(base + "/rec2.wav");
  CHECK(w2.valid && w2.frames > 8000);
  CHECK(!fs::exists(names.socket));
  for (int i = 0; i < kBlockSlots; ++i) {
    Shm probe;
    std::string e2;
    CHECK(!Shm::open(names.block(i), false, probe, e2));
  }
  InstanceLock again;
  CHECK(again.acquire(names.lock, error));  // the lock was released
  again.release_and_remove();
  note("clean shutdown: recording finalised (%llu frames), shm, socket and lock released", static_cast<unsigned long long>(w2.frames));
}

void test_sigterm_and_backoff(const std::string& base) {
  const std::string dir = base + "/data2";
  fs::create_directories(dir);
  SessionNames names;
  std::string error;
  CHECK(session_names(dir, names, error));
  {
    RemoteEngine eng(options_for(dir));
    CHECK(eng.connect(error));
    OutputConfig oc;
    CHECK(eng.start(oc, error));
    eng.send(cmd(Op::MasterLevel, 0, 0.0f));
    eng.load(0, sine_track(5.0));
    CHECK(wait_for([&] { return eng.deck(0).loaded; }, 5));
    eng.send(cmd(Op::PlayToggle, 0));
    CHECK(eng.record_open(base + "/rec3.wav", false, error));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const std::uint32_t pid = eng.engine_pid();
    eng.detach();
    kill(static_cast<pid_t>(pid), SIGTERM);
    CHECK(wait_for([&] { return reap_child(pid) || !process_alive(pid); }, 5));
  }
  const Wav w = read_wav(base + "/rec3.wav");
  note("SIGTERM during recording: WAV valid=%d, %llu frames", w.valid ? 1 : 0, static_cast<unsigned long long>(w.frames));
  CHECK(w.valid && w.frames > 10000);
  Shm probe;
  CHECK(!Shm::open(names.shm_main, false, probe, error));

  // no crash loop: repeatedly killed, the supervisor backs off and finally gives up
  RemoteEngine::Options o = options_for(dir);
  RemoteEngine eng(o);
  std::atomic<int> died{0}, restarted{0}, gave_up{0};
  eng.set_status_callback([&](RemoteEngine::Status s, const std::string&) {
    if (s == RemoteEngine::Status::Died) ++died;
    if (s == RemoteEngine::Status::Restarted) ++restarted;
    if (s == RemoteEngine::Status::GaveUp) ++gave_up;
  });
  CHECK(eng.connect(error));
  const double t0 = now_s();
  for (int round = 0; round < 10 && gave_up == 0; ++round) {
    const std::uint32_t pid = eng.engine_pid();
    if (pid && process_alive(pid)) kill(static_cast<pid_t>(pid), SIGKILL);
    wait_for([&] { return gave_up > 0 || (eng.connected() && eng.engine_pid() != pid); }, 8);
  }
  note("crash loop: %d deaths, %d restarts, then gave up (%d) after %.1f s", died.load(), restarted.load(), gave_up.load(), now_s() - t0);
  CHECK(gave_up == 1 && died >= 5 && restarted >= 3 && restarted < died);
  CHECK(!eng.connected());
  stop_engine_if_any(dir);
}

void test_second_instance(const std::string& base) {
  const std::string dir = base + "/data3";
  fs::create_directories(dir);
  std::string error;
  int ready[2];
  CHECK(pipe(ready) == 0);
  const pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {  // the first UI, in a process of its own
    RemoteEngine a(options_for(dir));
    std::string err;
    if (!a.connect(err)) _exit(1);
    a.heartbeat();
    dprintf(ready[1], "ready\n");
    for (;;) {
      a.heartbeat();
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  char line[16] = {};
  CHECK(read(ready[0], line, sizeof line - 1) > 0);
  // a second helper for the same folder exits at once on the instance lock
  std::uint32_t pid = 0;
  CHECK(spawn_detached(g_helper, {"--data-dir", dir, "--null-audio", "--no-midi"}, "", pid, error));
  CHECK(wait_for([&] { return reap_child(pid); }, 5));
  // another UI cannot steal an engine whose UI is alive...
  RemoteEngine b(options_for(dir));
  CHECK(!b.connect(error));
  note("second UI refused while the first is alive: %s", error.c_str());
  // ...but attaches once the first one is gone
  kill(child, SIGKILL);
  int st = 0;
  waitpid(child, &st, 0);
  CHECK(b.connect(error) && b.attached_existing());
  // and a third attach supersedes the second: its commands are ignored from then on
  b.send(cmd(Op::MasterLevel, 0, 0.0f));
  OutputConfig oc;
  CHECK(b.start(oc, error));
  b.load(0, sine_track(5.0));
  CHECK(wait_for([&] { return b.deck(0).loaded; }, 5));
  RemoteEngine c(options_for(dir));
  CHECK(c.connect(error));
  b.send(cmd(Op::PlayToggle, 0));
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  CHECK(!c.deck(0).playing);
  c.send(cmd(Op::PlayToggle, 0));
  CHECK(wait_for([&] { return c.deck(0).playing; }, 2));
  note("a superseded UI's commands are ignored; the new one drives the same engine");
  b.detach();
  c.shutdown_remote(0);
}


// ---- grid and cue editing through the real helper ----------------------------------------------------------------
void test_prep_ipc(const std::string& base) {
  const std::string dir = base + "/data-prep";
  fs::create_directories(dir);
  std::string error;
  RemoteEngine eng(options_for(dir));
  CHECK(eng.connect(error));
  OutputConfig oc;
  CHECK(eng.start(oc, error));
  eng.send(cmd(Op::MasterLevel, 0, 0.0f));
  eng.send(cmd(Op::HeadLevel, 0, 0.0f));
  eng.load(0, sine_track(30.0));
  CHECK(wait_for([&] { return eng.deck(0).loaded; }, 10));
  const std::uint32_t rev = eng.deck(0).meta_rev;
  eng.send(cmd(Op::Seek, 0, 0, 0, 33333));
  TrackMeta m;
  m.bpm = 90;
  m.grid.push_back({4410, 90, 3});
  m.memory_cues = {1000, 2000, 3000};
  eng.set_track_meta(0, 0, m);
  CHECK(wait_for([&] { return eng.deck(0).meta_rev == rev + 1; }, 5));
  CHECK(wait_for([&] { return std::fabs(eng.deck(0).position - 33333) < 1 && eng.deck(0).loaded; }, 5));  // the seek travels the command ring, the meta an RPC
  CHECK(std::fabs(eng.deck(0).bpm - 90) < 1e-6);
  // hostile requests are refused and change nothing
  TrackMeta bad;
  bad.bpm = 90;
  bad.grid.push_back({100, std::nan(""), 1});
  eng.set_track_meta(0, 0, bad);
  bad.grid = {{200, 90, 1}, {100, 90, 1}};  // not ascending
  eng.set_track_meta(0, 0, bad);
  bad.grid = {{100, 90, 9}};  // bar beat out of range
  eng.set_track_meta(0, 0, bad);
  bad.grid.clear();
  bad.memory_cues = {5, 4};
  eng.set_track_meta(0, 0, bad);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(eng.deck(0).meta_rev == rev + 1);
  eng.send(cmd(Op::HotCueSetAt, 0, 0, 5, 20000));
  eng.send(cmd(Op::HotCueEndAt, 0, 0, 5, 30000));
  eng.send(cmd(Op::Metronome, 0, 0, 1));
  eng.send(cmd(Op::MetronomeLevel, 0, 0.25f));
  CHECK(wait_for([&] {
    const DeckView v = eng.deck(0);
    return v.hot_cue[5] == 20000 && v.hot_cue_end[5] == 30000 && v.metronome == 1 && eng.mixer().metro_level == 0.25f;
  }, 5));
  // the pre-listen player: a track block, then plain commands; its view comes back through the shared segment
  CHECK(!eng.preview().loaded);
  eng.preview_load(sine_track(30.0));
  CHECK(wait_for([&] { return eng.preview().loaded; }, 10));
  CHECK(eng.preview().length > 0 && !eng.preview().playing && !eng.preview().on_master);
  eng.send(cmd(Op::PreviewPlay, 0, 0, 1));
  CHECK(wait_for([&] { return eng.preview().playing && eng.preview().position > 4410; }, 5));
  CHECK(!eng.deck(0).playing);  // not the deck's
  eng.send(cmd(Op::PreviewSeek, 0, 0, 0, 500000));
  eng.send(cmd(Op::PreviewLevel, 0, 0.25f));
  CHECK(wait_for([&] { return eng.preview().position > 500000 && eng.preview().level == 0.25f; }, 5));
  eng.send(cmd(Op::PreviewStop, 0));
  CHECK(wait_for([&] { return !eng.preview().loaded; }, 5));
  note("grid and cue editing and the pre-listen player cross the helper boundary; hostile grids are refused");
  eng.shutdown_remote(0);
}

// ---- microphone channel through the real helper (null audio: no capture hardware is ever touched) ----------------
void test_mic_ipc(const std::string& base) {
  const std::string dir = base + "/data-mic";
  fs::create_directories(dir);
  std::string error;
  RemoteEngine eng(options_for(dir));
  CHECK(eng.connect(error));
  OutputConfig oc;
  CHECK(eng.start(oc, error));

  CHECK(!eng.input_status().open && !eng.mixer().mic_present);  // nothing is opened until asked
  const std::vector<std::string> devs = eng.input_devices();
  CHECK(devs.size() == 1 && devs[0] == "Null Input");

  // commands go through the ring and come back in the mixer view
  eng.send(cmd(Op::MicOn, 0, 0, 1));
  eng.send(cmd(Op::MicLevel, 0, 0.5f));
  eng.send(cmd(Op::MicEqLow, 0, 0.25f));
  eng.send(cmd(Op::MicEqHigh, 0, 0.75f));
  eng.send(cmd(Op::MicTalkover, 0, 0, 2));
  eng.send(cmd(Op::MicTalkoverDepth, 0, -9.0f));
  eng.send(cmd(Op::MicMonitor, 0, 0, 1));
  eng.send(cmd(Op::MicGate, 0, -50.0f));
  CHECK(wait_for([&] {
    const MixerView m = eng.mixer();
    return m.mic_on && m.mic_monitor && m.mic_talkover == 2 && m.mic_level == 0.5f && m.mic_eq_low == 0.25f && m.mic_eq_high == 0.75f &&
           m.mic_depth_db == -9.0f && m.mic_gate_db == -50.0f;
  }, 3));
  eng.send(cmd(Op::MicTalkover, 0, 0, -1));  // toggle from "always" turns it off
  CHECK(wait_for([&] { return eng.mixer().mic_talkover == 0; }, 3));
  eng.send(cmd(Op::MicTalkover, 0, 0, 1));
  CHECK(wait_for([&] { return eng.mixer().mic_talkover == 1; }, 3));

  // values the engine must refuse leave the state alone
  eng.send(cmd(Op::MicLevel, 0, 7.0f));
  eng.send(cmd(Op::MicTalkoverDepth, 0, -99.0f));
  eng.send(cmd(Op::MicOn, 0, 0, 9));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(eng.mixer().mic_level == 0.5f && eng.mixer().mic_depth_db == -9.0f && eng.mixer().mic_on);

  // open / close through the control socket
  InputConfig ic;
  ic.device_hint = "whatever";  // the null engine takes any name
  ic.channel = 0;
  ic.stereo = true;
  CHECK(eng.open_input(ic, error));
  CHECK(wait_for([&] { return eng.input_status().open && eng.mixer().mic_present; }, 3));
  const InputStatus st = eng.input_status();
  CHECK(!st.name.empty() && st.sample_rate > 0 && !st.lost);
  note("input open through the helper: %s, %u Hz", st.name.c_str(), st.sample_rate);
  InputConfig far = ic;
  far.channel = 99;  // beyond what the request accepts
  CHECK(!eng.open_input(far, error) && !error.empty());
  far.channel = 40;  // accepted by the request, more than the device has
  CHECK(!eng.open_input(far, error) && error.find("channel") != std::string::npos);
  CHECK(wait_for([&] { return !eng.input_status().open; }, 3));
  CHECK(eng.open_input(ic, error));
  CHECK(wait_for([&] { return eng.input_status().open; }, 3));
  eng.close_input();
  CHECK(wait_for([&] { return !eng.input_status().open && !eng.mixer().mic_present; }, 3));

  // recording and stream tap flags are carried
  CHECK(eng.record_open(base + "/rec-mic1.wav", false, error, false));
  eng.record_stop();
  eng.record_close();
  CHECK(eng.record_open(base + "/rec-mic2.wav", false, error));
  eng.record_stop();
  eng.record_close();
  eng.stream_enable(true, false, false);
  CHECK(wait_for([&] { return eng.mixer().stream_enabled; }, 3));
  eng.stream_enable(false);
  CHECK(wait_for([&] { return !eng.mixer().stream_enabled; }, 3));
  note("microphone through the engine process: commands, views, open / close, recording and stream flags");

  eng.shutdown_remote(50);
  SessionNames names;
  CHECK(session_names(dir, names, error));
  CHECK(wait_for([&] {
    Shm probe;
    std::string e2;
    return !Shm::open(names.shm_main, false, probe, e2);
  }, 3));
}

// The engine process measures its own output callback and publishes it with its memory and uptime.
void test_health_ipc(const std::string& base) {
  const std::string dir = base + "/data-health";
  fs::create_directories(dir);
  std::string error;
  RemoteEngine eng(options_for(dir));
  CHECK(eng.connect(error));
  OutputConfig oc;
  oc.period_frames = 256;
  CHECK(eng.start(oc, error));
  CHECK(wait_for([&] { return eng.health().callbacks >= 20; }, 5));
  const EngineHealth a = eng.health();
  CHECK(a.sample_rate > 0 && a.buffer_frames > 0 && a.period_us > 0 && a.rss_bytes > (1u << 20) && a.uptime_s > 0);
  CHECK(a.callback_max_us > 0);
  CHECK(wait_for([&] { return eng.health().uptime_s > a.uptime_s && eng.health().callbacks > a.callbacks; }, 3));
  note("engine health through the engine process: %llu callbacks, %u frames at %u Hz, rss %.1f MB, xruns %llu",
       static_cast<unsigned long long>(a.callbacks), a.buffer_frames, a.sample_rate, static_cast<double>(a.rss_bytes) / 1048576.0,
       static_cast<unsigned long long>(a.xruns));
  eng.shutdown_remote(50);
}

// An engine of another protocol version is asked to leave and a fresh one starts: no attach, no crash.
void test_version_mismatch(const std::string& base) {
  const std::string dir = base + "/data-ver";
  fs::create_directories(dir);
  SessionNames names;
  std::string error;
  CHECK(session_names(dir, names, error));
  Listener old_engine;
  CHECK(old_engine.listen(names.socket, error));
  std::atomic<bool> got_hello{false}, got_quit{false}, done{false};
  std::thread fake([&] {
    const double end = now_s() + 15;
    while (!done && now_s() < end) {
      Conn c;
      if (!old_engine.accept(c, 100)) continue;
      for (;;) {
        std::uint8_t type = 0;
        std::vector<std::uint8_t> payload;
        if (!recv_frame(c, type, payload, 500)) break;
        Wr out;
        if (type == kReqHello) {
          out.u32(kProtocolVersion - 1);  // an engine built before the microphone channel
          out.u64(1);
          out.u32(999999);                // no such process
          got_hello = true;
        } else if (type == kReqQuit) {
          old_engine.close();
          got_quit = true;
        }
        send_frame(c, type, out.bytes());
        if (type == kReqQuit) {
          done = true;
          break;
        }
      }
    }
  });
  RemoteEngine eng(options_for(dir));
  const bool connected = eng.connect(error);
  done = true;
  fake.join();
  CHECK(got_hello && got_quit);
  CHECK(connected);
  CHECK(!eng.attached_existing() && eng.engine_pid() != 999999 && process_alive(eng.engine_pid()));
  OutputConfig oc;
  CHECK(eng.start(oc, error));
  CHECK(eng.input_devices().size() == 1);  // the new protocol answers the new requests
  note("old protocol version: engine asked to quit, a fresh one attached (pid %u)", eng.engine_pid());
  eng.shutdown_remote(50);
  CHECK(wait_for([&] {
    Shm probe;
    std::string e2;
    return !Shm::open(names.shm_main, false, probe, e2);
  }, 3));
}

#endif  // !_WIN32

}  // namespace

int main(int, char** argv) {
  fs::path exe = fs::absolute(argv[0]).parent_path();
  g_helper = (exe / "deckhand-engine").string();
  if (const char* h = std::getenv("DECKHAND_ENGINE_BIN")) g_helper = h;

  test_seqlock_threads();
  test_ring_threads();
  test_spsc_threads();
#if !defined(_WIN32)
  test_fork_shared();
#endif
  test_blocks();
  test_commands_and_wire();
  test_mic_wire();
  test_health_wire();
#if defined(_WIN32)
  std::printf("engine ipc ok (portable parts; the fork and kill tests are POSIX-only, see platform/windows/tests/ipc_test.cpp)\n");
  return 0;
#else

  if (!fs::exists(g_helper)) {
    std::printf("deckhand-engine not built (%s): skipping the two-process tests\n", g_helper.c_str());
    std::printf("engine ipc ok (without the engine process)\n");
    return 0;
  }
  const std::string base = (fs::temp_directory_path() / ("dh-ipc-test-" + std::to_string(current_pid()))).string();
  fs::remove_all(base);
  fs::create_directories(base);
  test_two_process(base);
  test_sigterm_and_backoff(base);
  test_second_instance(base);
  test_mic_ipc(base);
  test_health_ipc(base);
  test_prep_ipc(base);
  test_version_mismatch(base);
  fs::remove_all(base);
  std::printf("engine ipc ok\n");
  return 0;
#endif
}
