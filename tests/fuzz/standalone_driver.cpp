// Portable driver for the libFuzzer-style targets in tests/fuzz (LLVMFuzzerTestOneInput), for compilers without
// libFuzzer (Apple clang, MSVC). It replays every file of the given corpus folders, then runs deterministic
// mutations of them: truncation at every offset, integer boundary values at every even offset and every bit flip
// (thinned out evenly when that exceeds half of -runs), then seeded random stacked mutations (bit flips, byte
// inserts/deletes, truncations, boundary values, block copies, splices). No coverage feedback.
//
//   fuzz_<target> [-runs=N] [-seed=N] [-max_len=N] [-max_total_time=S] [-timeout=S] [-rss_limit_mb=N]
//                 [-artifact_prefix=DIR/] [-systematic=0|1] PATH...
//
// A crash (with sanitizers), a hang longer than -timeout or a peak RSS above -rss_limit_mb writes the input to
// <artifact_prefix>{crash,timeout,oom}-<hash> and exits non-zero; replay that file to reproduce. See docs/EXPORT.md.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#endif
#if defined(DH_FUZZ_SANITIZER)
#include <sanitizer/common_interface_defs.h>

// ASan keeps freed blocks in a quarantine (256 MB by default, and the pages come back late), so after thousands
// of small inputs the peak RSS says nothing about any one of them and -rss_limit_mb can trip at random. 16 MB
// still outlasts a typical input. ASAN_OPTIONS overrides this.
extern "C" const char* __asan_default_options();
extern "C" __attribute__((used, no_sanitize("address", "undefined"))) const char* __asan_default_options() {
  return "quarantine_size_mb=16";
}
#endif

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

// ---- current input, for the crash / hang reports --------------------------------------------------------------

const std::uint8_t* g_data = nullptr;
std::size_t g_size = 0;
std::string g_prefix = "./";
std::atomic<bool> g_reported{false};
std::atomic<std::int64_t> g_exec_start{0};  // steady clock ns; 0 = idle

std::uint64_t fnv1a(const std::uint8_t* d, std::size_t n) {
  std::uint64_t h = 1469598103934665603ull;
  for (std::size_t i = 0; i < n; ++i) h = (h ^ d[i]) * 1099511628211ull;
  return h;
}

void dump_input(const char* kind) {
  if (g_reported.exchange(true)) return;
  char name[64];
  std::snprintf(name, sizeof name, "%s-%016llx", kind, static_cast<unsigned long long>(fnv1a(g_data, g_size)));
  const std::string path = g_prefix + name;
  if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
    if (g_size) std::fwrite(g_data, 1, g_size, f);
    std::fclose(f);
    std::fprintf(stderr, "\n==fuzz== %s: input (%zu bytes) written to %s\n", kind, g_size, path.c_str());
  } else {
    std::fprintf(stderr, "\n==fuzz== %s: cannot write %s\n", kind, path.c_str());
  }
  std::fflush(stderr);
}

void on_death() { dump_input("crash"); }
extern "C" void on_signal(int sig) {
  dump_input("crash");
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

std::size_t peak_rss_mb() {
#if defined(_WIN32)
  return 0;
#else
  rusage u{};
  getrusage(RUSAGE_SELF, &u);
#if defined(__APPLE__)
  return static_cast<std::size_t>(u.ru_maxrss) / (1024 * 1024);
#else
  return static_cast<std::size_t>(u.ru_maxrss) / 1024;
#endif
#endif
}

void run_one(const Bytes& in) {
  g_data = in.data();
  g_size = in.size();
  g_exec_start.store(now_ns());
  LLVMFuzzerTestOneInput(in.data(), in.size());
  g_exec_start.store(0);
}

// ---- options --------------------------------------------------------------------------------------------------

struct Options {
  std::uint64_t runs = 1000, seed = 1;
  std::size_t max_len = 1 << 20;
  double max_total_time = 0, timeout = 25;
  std::size_t rss_limit_mb = 2048;
  bool systematic = true;
  std::vector<std::string> paths;
};

bool flag(const std::string& a, const char* name, std::string& value) {
  const std::string p = std::string("-") + name + "=";
  if (a.rfind(p, 0) != 0) return false;
  value = a.substr(p.size());
  return true;
}

// ---- deterministic PRNG (splitmix64) --------------------------------------------------------------------------

struct Rng {
  std::uint64_t s;
  std::uint64_t next() {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::size_t below(std::size_t n) { return n ? static_cast<std::size_t>(next() % n) : 0; }
};

void put(Bytes& b, std::size_t at, std::uint64_t v, int width, bool big) {
  for (int k = 0; k < width && at + k < b.size(); ++k) {
    const int shift = big ? 8 * (width - 1 - k) : 8 * k;
    b[at + k] = static_cast<std::uint8_t>(v >> shift);
  }
}
std::uint64_t get(const Bytes& b, std::size_t at, int width, bool big) {
  std::uint64_t v = 0;
  for (int k = 0; k < width && at + k < b.size(); ++k) {
    const int shift = big ? 8 * (width - 1 - k) : 8 * k;
    v |= static_cast<std::uint64_t>(b[at + k]) << shift;
  }
  return v;
}

std::uint64_t boundary_value(Rng& r, const Bytes& b, std::size_t at, int width, bool big) {
  static const std::uint64_t kFixed[] = {0, 1, 2, 3, 4, 8, 12, 16, 0x1C, 0x20, 0x28, 0x7F, 0x80, 0xFF, 0x100, 0x200,
                                         0x1000, 0x1FFF, 0x2000, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF,
                                         0x80000000ull, 0xFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull, ~0ull};
  const std::size_t nf = sizeof kFixed / sizeof kFixed[0];
  switch (r.below(4)) {
    case 0: return b.size() + r.below(3) - 1;  // the input size and its neighbours
    case 1: return get(b, at, width, big) + r.below(3) - 1;  // the current value +- 1
    case 2: return r.below(65);
    default: return kFixed[r.below(nf)];
  }
}

void mutate_once(Rng& r, Bytes& b, const std::vector<Bytes>& seeds, std::size_t max_len) {
  const std::size_t n = b.size();
  switch (r.below(12)) {
    case 0:  // bit flip
      if (n) b[r.below(n)] ^= static_cast<std::uint8_t>(1u << r.below(8));
      break;
    case 1:  // random byte
      if (n) b[r.below(n)] = static_cast<std::uint8_t>(r.next());
      break;
    case 2: {  // insert bytes
      const std::size_t k = 1 + r.below(8), at = r.below(n + 1);
      Bytes ins(k);
      for (auto& x : ins) x = static_cast<std::uint8_t>(r.below(4) == 0 ? 0 : r.next());
      b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), ins.begin(), ins.end());
      break;
    }
    case 3: {  // delete bytes
      if (!n) break;
      const std::size_t at = r.below(n), k = std::min(n - at, 1 + r.below(16));
      b.erase(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + k));
      break;
    }
    case 4:  // truncate
      b.resize(r.below(n + 1));
      break;
    case 5:
    case 6:
    case 7: {  // integer boundary value
      if (!n) break;
      const int widths[] = {1, 2, 4, 4, 8};
      const int w = widths[r.below(5)];
      std::size_t at = r.below(n);
      if (r.below(2)) at &= ~static_cast<std::size_t>(w - 1);
      const bool big = r.below(2) != 0;
      put(b, at, boundary_value(r, b, at, w, big), w, big);
      break;
    }
    case 8: {  // copy a block over another place
      if (n < 2) break;
      const std::size_t from = r.below(n), to = r.below(n), k = 1 + r.below(std::min<std::size_t>(n - std::max(from, to), 256));
      std::memmove(&b[to], &b[from], std::min(k, n - std::max(from, to)));
      break;
    }
    case 9: {  // duplicate a block (insert)
      if (!n) break;
      const std::size_t from = r.below(n), k = 1 + r.below(std::min<std::size_t>(n - from, 512)), to = r.below(n + 1);
      const Bytes blk(b.begin() + static_cast<std::ptrdiff_t>(from), b.begin() + static_cast<std::ptrdiff_t>(from + k));
      b.insert(b.begin() + static_cast<std::ptrdiff_t>(to), blk.begin(), blk.end());
      break;
    }
    case 10: {  // splice with another seed
      const Bytes& o = seeds[r.below(seeds.size())];
      if (o.empty()) break;
      const std::size_t cut = r.below(n + 1), from = r.below(o.size());
      b.resize(cut);
      b.insert(b.end(), o.begin() + static_cast<std::ptrdiff_t>(from), o.end());
      break;
    }
    default: {  // fill a run with 00 / FF
      if (!n) break;
      const std::size_t at = r.below(n), k = std::min(n - at, 1 + r.below(64));
      std::fill(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + k),
                static_cast<std::uint8_t>(r.below(2) ? 0xFF : 0x00));
      break;
    }
  }
  if (b.size() > max_len) b.resize(max_len);
}

// Systematic mutation number `i` of a seed of length L: [0, L) truncations, [L, 9L) boundary values at even
// offsets (eight variants), [9L, 17L) bit flips.
std::size_t systematic_count(std::size_t len) { return 17 * len; }
void systematic(Bytes& b, std::size_t i) {
  const std::size_t len = b.size();
  if (i < len) {
    b.resize(i);
    return;
  }
  i -= len;
  if (i < 8 * len) {
    const std::size_t at = (i / 8) * 2 % std::max<std::size_t>(len, 1);
    switch (i % 8) {
      case 0: put(b, at, 0xFFFFFFFFull, 4, false); break;
      case 1: put(b, at, 0xFFFFFFFFull, 4, true); break;
      case 2: put(b, at, 0x80000000ull, 4, false); break;
      case 3: put(b, at, 0x80000000ull, 4, true); break;
      case 4: put(b, at, 0xFFFF, 2, false); break;
      case 5: put(b, at, 0xFFFF, 2, true); break;
      case 6: put(b, at, 0, 4, false); break;
      default: put(b, at, 0x7FFFFFFF, 4, true); break;
    }
    return;
  }
  i -= 8 * len;
  if (len) b[(i / 8) % len] ^= static_cast<std::uint8_t>(1u << (i % 8));
}

void load_inputs(const std::string& path, std::vector<std::pair<std::string, Bytes>>& out) {
  std::error_code ec;
  std::vector<fs::path> files;
  if (fs::is_directory(path, ec)) {
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
      if (it->is_regular_file(ec)) files.push_back(it->path());
    std::sort(files.begin(), files.end());
  } else if (fs::is_regular_file(path, ec)) {
    files.push_back(path);
  } else {
    std::fprintf(stderr, "==fuzz== warning: %s is neither a file nor a folder\n", path.c_str());
  }
  for (const fs::path& p : files) {
    if (p.filename().string().rfind('.', 0) == 0) continue;  // .gitkeep and friends
    std::ifstream f(p, std::ios::binary);
    out.emplace_back(p.string(), Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()));
  }
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    std::string v;
    if (flag(a, "runs", v)) o.runs = std::strtoull(v.c_str(), nullptr, 10);
    else if (flag(a, "seed", v)) o.seed = std::strtoull(v.c_str(), nullptr, 10);
    else if (flag(a, "max_len", v)) o.max_len = static_cast<std::size_t>(std::strtoull(v.c_str(), nullptr, 10));
    else if (flag(a, "max_total_time", v)) o.max_total_time = std::atof(v.c_str());
    else if (flag(a, "timeout", v)) o.timeout = std::atof(v.c_str());
    else if (flag(a, "rss_limit_mb", v)) o.rss_limit_mb = static_cast<std::size_t>(std::strtoull(v.c_str(), nullptr, 10));
    else if (flag(a, "artifact_prefix", v)) g_prefix = v;
    else if (flag(a, "systematic", v)) o.systematic = v != "0";
    else if (!a.empty() && a[0] == '-') std::fprintf(stderr, "==fuzz== ignoring unknown flag %s\n", a.c_str());
    else o.paths.push_back(a);
  }
#if defined(DH_FUZZ_SANITIZER)
  __sanitizer_set_death_callback(on_death);
#else
  (void)&on_death;
#endif
  for (int sig : {SIGSEGV, SIGABRT, SIGFPE, SIGILL}) std::signal(sig, on_signal);

  std::atomic<bool> done{false};
  std::thread watchdog([&] {
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      const std::int64_t start = g_exec_start.load();
      if (start && o.timeout > 0 && (now_ns() - start) / 1e9 > o.timeout) {
        std::fprintf(stderr, "\n==fuzz== timeout: one input ran longer than %.1f s\n", o.timeout);
        dump_input("timeout");
        std::_Exit(70);
      }
      if (o.rss_limit_mb && peak_rss_mb() > o.rss_limit_mb) {
        std::fprintf(stderr, "\n==fuzz== out of memory: peak RSS %zu MB > %zu MB\n", peak_rss_mb(), o.rss_limit_mb);
        dump_input("oom");
        std::_Exit(71);
      }
    }
  });

  std::vector<std::pair<std::string, Bytes>> inputs;
  for (const std::string& p : o.paths) load_inputs(p, inputs);
  const auto t0 = Clock::now();
  auto elapsed = [&] { return std::chrono::duration<double>(Clock::now() - t0).count(); };
  for (const auto& in : inputs) run_one(in.second);
  std::fprintf(stderr, "==fuzz== replayed %zu inputs in %.2f s\n", inputs.size(), elapsed());

  std::vector<Bytes> seeds;
  for (auto& in : inputs) seeds.push_back(in.second.size() > o.max_len ? Bytes(in.second.begin(), in.second.begin() + static_cast<std::ptrdiff_t>(o.max_len)) : in.second);
  if (seeds.empty()) seeds.emplace_back();
  Rng rng{o.seed};
  std::uint64_t ran = 0;
  auto out_of_time = [&] { return o.max_total_time > 0 && elapsed() > o.max_total_time; };

  // Systematic pass, at most half of the budget, thinned out evenly.
  std::uint64_t sys_ran = 0;
  if (o.systematic && o.runs > 1) {
    std::uint64_t total = 0;
    for (const Bytes& s : seeds) total += systematic_count(s.size());
    const std::uint64_t budget = o.runs / 2;
    const std::uint64_t stride = total > budget ? (total + budget - 1) / budget : 1;
    for (const Bytes& s : seeds) {
      const std::uint64_t cnt = systematic_count(s.size());
      for (std::uint64_t i = stride > 1 ? rng.below(static_cast<std::size_t>(stride)) : 0; i < cnt && !out_of_time(); i += stride) {
        Bytes b = s;
        systematic(b, static_cast<std::size_t>(i));
        run_one(b);
        ++sys_ran;
      }
    }
    ran += sys_ran;
  }
  // Random stacked mutations for the rest of the budget.
  while (ran < o.runs && !out_of_time()) {
    Bytes b = seeds[static_cast<std::size_t>(ran % seeds.size())];
    const std::size_t depth = 1 + rng.below(rng.below(4) == 0 ? 16 : 4);
    for (std::size_t k = 0; k < depth; ++k) mutate_once(rng, b, seeds, o.max_len);
    run_one(b);
    ++ran;
  }
  const double secs = elapsed();
  std::fprintf(stderr, "==fuzz== %llu mutations (%llu systematic) in %.1f s, %.0f exec/s, peak RSS %zu MB, seed %llu\n",
               static_cast<unsigned long long>(ran), static_cast<unsigned long long>(sys_ran), secs,
               secs > 0 ? ran / secs : 0.0, peak_rss_mb(), static_cast<unsigned long long>(o.seed));
  done.store(true);
  watchdog.join();
  return 0;
}
