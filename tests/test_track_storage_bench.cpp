// Resident memory of a long synthetic track on a deck, with and without stems, memory against disk storage.
// Length: DH_BENCH_SECONDS (default 120; 600 = the ten-minute figure in docs/TRACK-STORAGE.md). Cache and stem files
// go under DH_TEST_SCRATCH (default: the temp folder).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../src/audio/stemset.hpp"
#include "check.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/track_storage.hpp"

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#else
#include <unistd.h>
#endif
#if !defined(_WIN32)
#include <sys/mman.h>
#endif

using namespace deckhand;
namespace fs = std::filesystem;
namespace tsg = deckhand::track_storage;

namespace {
constexpr int kSr = 44100, kCh = 2;
const double kPi = 3.14159265358979323846;

double rss_mb() {
#if defined(__APPLE__)
  // Footprint (what the process really holds): resident_size also counts memory the allocator has freed but not returned.
  malloc_zone_pressure_relief(nullptr, 0);
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return -1;
  return static_cast<double>(info.phys_footprint) / (1024.0 * 1024.0);
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS pmc;
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return -1;
  return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
#else
  std::FILE* f = std::fopen("/proc/self/statm", "r");
  if (!f) return -1;
  long pages = 0, res = 0;
  const int n = std::fscanf(f, "%ld %ld", &pages, &res);
  std::fclose(f);
  return n == 2 ? static_cast<double>(res) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0) : -1;
#endif
}

// The decoded source lives in its own mapping that is unmapped when the last reference goes. (A big std::vector freed
// by the allocator stays in the process footprint as compressed "empty" pages for a long time, which would hide the
// effect being measured.)
std::shared_ptr<const void> map_block(std::size_t bytes, float*& out) {
#if defined(_WIN32)
  void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  CHECK(p);
  out = static_cast<float*>(p);
  return std::shared_ptr<const void>(p, [](const void* q) { VirtualFree(const_cast<void*>(q), 0, MEM_RELEASE); });
#else
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  CHECK(p != MAP_FAILED);
  out = static_cast<float*>(p);
  return std::shared_ptr<const void>(p, [bytes](const void* q) { munmap(const_cast<void*>(q), bytes); });
#endif
}

std::unique_ptr<LoadedTrack> make_track(double seconds) {
  auto audio = std::make_shared<TrackAudio>();
  audio->sample_rate = kSr;
  audio->frames = static_cast<std::uint64_t>(seconds * kSr);
  float* pcm = nullptr;
  audio->ext_hold = map_block(static_cast<std::size_t>(audio->frames) * 8, pcm);
  audio->ext_pcm = pcm;
  for (std::uint64_t i = 0; i < audio->frames; ++i) {
    const float v = 0.2f * static_cast<float>(std::sin(2 * kPi * 220.0 * static_cast<double>(i) / kSr) * (0.6 + 0.4 * std::sin(2 * kPi * 0.5 * static_cast<double>(i) / kSr)));
    pcm[i * 2] = v;
    pcm[i * 2 + 1] = -v;
  }
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio;
  t->track_id = 9;
  t->bpm = 120;
  t->grid.push_back({0, 120, 1});
  return t;
}

void put32(std::uint8_t* p, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

// A valid stem cache file (see stemset_load_file), written a chunk at a time.
std::string write_stem_file(const fs::path& dir, double seconds) {
  const std::uint64_t frames = static_cast<std::uint64_t>(seconds * kSr);
  const std::string path = (dir / "bench.dhstems").string();
  std::FILE* f = std::fopen(path.c_str(), "wb");
  CHECK(f);
  std::uint8_t h[128] = {};
  std::memcpy(h, "DHSTEM01", 8);
  put32(h + 8, 1);
  put32(h + 12, 16);
  put32(h + 16, kSr);
  put32(h + 20, 4);
  put32(h + 24, 2);
  const float scale = 1.0f;
  std::uint32_t sb;
  std::memcpy(&sb, &scale, 4);
  put32(h + 28, sb);
  put32(h + 32, static_cast<std::uint32_t>(frames));
  put32(h + 36, static_cast<std::uint32_t>(frames >> 32));
  CHECK(std::fwrite(h, 1, 128, f) == 128);
  std::vector<std::uint8_t> raw(65536 * 2);
  for (int lane = 0; lane < 8; ++lane)
    for (std::uint64_t at = 0; at < frames; at += 65536) {
      const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(65536, frames - at));
      for (std::size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(at + i) / kSr;
        const std::int16_t v = static_cast<std::int16_t>(std::lround(3000.0 * std::sin(2 * kPi * (100.0 + 400.0 * (lane / 2)) * t + lane)));
        raw[i * 2] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(v) & 0xFF);
        raw[i * 2 + 1] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(v) >> 8);
      }
      CHECK(std::fwrite(raw.data(), 1, n * 2, f) == n * 2);
    }
  const std::uint8_t tr[16] = {'D', 'H', 'E', 'N', 'D', 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};
  CHECK(std::fwrite(tr, 1, 16, f) == 16);
  std::fclose(f);
  return path;
}

struct Result {
  double loaded = 0, playing = 0;
  std::uint64_t underruns = 0;
  double store_mb = 0;  // peak bytes held by the disk store itself (deterministic, unlike the process figures)
};

Result run(bool disk, bool with_stems, double seconds, const fs::path& dir, const std::string& stem_path) {
  tsg::Config c;
  c.mode = disk ? tsg::Mode::Disk : tsg::Mode::Memory;
  c.cache_dir = (dir / "cache").string();
  c.min_track_bytes = 0;
  tsg::configure(c);
  Result r;
  const double base = rss_mb();
  {
    auto e = std::make_unique<Engine>();
    e->configure_offline(kSr, kCh);
    e->load(0, make_track(seconds));
    std::vector<float> out(256 * kCh);
    e->render(out.data(), 256);
    if (with_stems) {
      std::string err;
      CHECK(e->stems_attach(0, 9, stem_path, err));
      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(120);
      while (e->deck(0).stems_state != 2 && std::chrono::steady_clock::now() < end) {
        e->render(out.data(), 64);
        if (e->deck(0).stems_state == 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      CHECK(e->deck(0).stems_state == 2);
    }
    // let the system settle (freed buffers and written cache pages are accounted with a delay)
    {
      double last = rss_mb();
      int steady = 0;
      for (int i = 0; i < 80 && steady < 3; ++i) {  // until it stops changing (at most 40 s)
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const double now = rss_mb();
        steady = std::fabs(now - last) < 1.0 ? steady + 1 : 0;
        last = now;
      }
    }
    r.loaded = rss_mb() - base;
    const std::uint64_t u0 = tsg::stats().underruns;
    // play 10 s from the middle at about ten times real time (the prefetch thread keeps ahead of it)
    Command seek;
    seek.op = Op::Seek;
    seek.deck = 0;
    seek.d = seconds * 0.5 * kSr;
    e->send(seek);
    Command play;
    play.op = Op::PlayToggle;
    play.deck = 0;
    e->send(play);
    double peak = 0, store_peak = 0;
    for (int i = 0; i < 100; ++i) {
      for (int k = 0; k < 17; ++k) e->render(out.data(), 256);  // ~100 ms of audio
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      store_peak = std::max(store_peak, static_cast<double>(tsg::stats().resident_bytes) / 1048576.0);
      if (i >= 40) peak = std::max(peak, rss_mb() - base);  // the first seconds after the jump may still carry settling lag
    }
    r.playing = peak;
    r.store_mb = store_peak;
    r.underruns = tsg::stats().underruns - u0;
    e.reset();
  }
  return r;
}
}  // namespace

int main(int argc, char** argv) {
  const char* s = std::getenv("DH_BENCH_SECONDS");
  const double seconds = s && *s ? std::atof(s) : 120.0;
  // Child: one configuration in a fresh process (the allocator keeps freed memory resident, which would blur later runs).
  if (argc == 5 && std::string(argv[1]) == "--one") {
    const bool disk = std::string(argv[2]) == "disk", with_stems = std::string(argv[3]) == "stems";
    const fs::path dir = argv[4];
    const Result r = run(disk, with_stems, seconds, dir, (dir / "bench.dhstems").string());
    std::FILE* f = std::fopen((dir / (std::string(argv[2]) + "-" + argv[3] + ".txt")).string().c_str(), "w");
    CHECK(f);
    std::fprintf(f, "%f %f %llu %f\n", r.loaded, r.playing, static_cast<unsigned long long>(r.underruns), r.store_mb);
    std::fclose(f);
    return 0;
  }
  const char* e = std::getenv("DH_TEST_SCRATCH");
  const fs::path dir = (e && *e ? fs::path(e) : fs::temp_directory_path()) / ("dh_trackbench_" + std::to_string(std::random_device{}()));
  fs::create_directories(dir);
  write_stem_file(dir, seconds);
  const auto child = [&](const char* mode, const char* st) {
    std::string cmd = "\"" + std::string(argv[0]) + "\" --one " + mode + " " + st + " \"" + dir.string() + "\"";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips the outermost pair when the line starts with a quote
#endif
    CHECK(std::system(cmd.c_str()) == 0);
    Result r;
    unsigned long long u = 0;
    std::FILE* f = std::fopen((dir / (std::string(mode) + "-" + st + ".txt")).string().c_str(), "r");
    CHECK(f);
    CHECK(std::fscanf(f, "%lf %lf %llu %lf", &r.loaded, &r.playing, &u, &r.store_mb) == 4);
    std::fclose(f);
    r.underruns = u;
    return r;
  };
  const Result d0 = child("disk", "nostems");
  const Result d1 = child("disk", "stems");
  const Result m0 = child("memory", "nostems");
  const Result m1 = child("memory", "stems");
  std::printf("synthetic %.0f s stereo track, 44.1 kHz (float PCM %.0f MB, 16-bit stems %.0f MB):\n", seconds, seconds * kSr * 8 / 1048576.0,
              seconds * kSr * 16 / 1048576.0);
  std::printf("  mode    stems  resident after load (MB)  peak while playing (MB)  underruns\n");
  std::printf("  memory  no     %8.1f                  %8.1f               %llu\n", m0.loaded, m0.playing, static_cast<unsigned long long>(m0.underruns));
  std::printf("  disk    no     %8.1f                  %8.1f               %llu\n", d0.loaded, d0.playing, static_cast<unsigned long long>(d0.underruns));
  std::printf("  memory  yes    %8.1f                  %8.1f               %llu\n", m1.loaded, m1.playing, static_cast<unsigned long long>(m1.underruns));
  std::printf("  disk    yes    %8.1f                  %8.1f               %llu\n", d1.loaded, d1.playing, static_cast<unsigned long long>(d1.underruns));
  tsg::configure(tsg::Config{});
  std::error_code ec;
  fs::remove_all(dir, ec);
  std::printf("  disk store itself, peak while playing: %.1f MB without stems, %.1f MB with stems\n", d0.store_mb, d1.store_mb);
  if (seconds >= 100) {
    // the process figures above move with allocator and OS accounting lag under load; the store's own count does not
    CHECK(d0.store_mb < 0.4 * seconds * kSr * 8 / 1048576.0);
    CHECK(d1.store_mb < 0.2 * seconds * kSr * 24 / 1048576.0 + 5);
  }
  return 0;
}
