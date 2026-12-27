#include "disk_store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <filesystem>
#include <thread>
#include <vector>

#include "deckhand/core/utf8_path.hpp"
#include "deckhand/audio/track_storage.hpp"
#include "deckhand/log/log.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace deckhand {
namespace fs = std::filesystem;
namespace ts = track_storage;

// ---------------------------------------------------------------------------------------------------------------------
// process-wide state
// ---------------------------------------------------------------------------------------------------------------------
namespace {

std::atomic<std::uint64_t> g_underruns{0}, g_fallbacks{0}, g_blocks_loaded{0}, g_read_errors{0}, g_live_bytes{0}, g_serial{0};
std::atomic<bool> g_blocking{false};

std::mutex g_cfg_mx;
ts::Config g_cfg;
bool g_cfg_init = false;
std::string g_swept_dir;
std::string g_last_fallback;
ts::TestHooks g_hooks;

std::uint64_t pid_now() {
#if defined(_WIN32)
  return static_cast<std::uint64_t>(GetCurrentProcessId());
#else
  return static_cast<std::uint64_t>(getpid());
#endif
}

bool process_alive(std::uint64_t pid) {
#if defined(_WIN32)
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (!h) return GetLastError() != ERROR_INVALID_PARAMETER;  // not found = dead; access denied etc. = assume alive
  const DWORD w = WaitForSingleObject(h, 0);
  CloseHandle(h);
  return w == WAIT_TIMEOUT;
#else
  if (pid == 0) return false;
  return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

const char* kPrefix = "dhtrk-";

std::string path_u8(const fs::path& p) {
  const auto s = p.u8string();  // std::string or std::u8string depending on the language level
  return std::string(s.begin(), s.end());
}

std::uint64_t env_u64(const char* name, std::uint64_t scale, std::uint64_t def) {
  const char* v = std::getenv(name);
  if (!v || !*v) return def;
  char* end = nullptr;
  const unsigned long long x = std::strtoull(v, &end, 10);
  if (end == v) return def;
  return static_cast<std::uint64_t>(x) * scale;
}

void init_cfg_locked() {
  if (g_cfg_init) return;
  g_cfg_init = true;
  if (const char* m = std::getenv("DECKHAND_TRACK_STORAGE")) {
    ts::Mode mode;
    if (ts::parse_mode(m, mode)) g_cfg.mode = mode;
  }
  if (const char* d = std::getenv("DECKHAND_TRACK_CACHE_DIR")) g_cfg.cache_dir = d;
  g_cfg.max_cache_bytes = env_u64("DECKHAND_TRACK_CACHE_MAX_MB", 1ull << 20, g_cfg.max_cache_bytes);
  g_cfg.min_track_bytes = env_u64("DECKHAND_TRACK_MIN_MB", 1ull << 20, g_cfg.min_track_bytes);
}

ts::TestHooks hooks_now() {
  std::lock_guard<std::mutex> lk(g_cfg_mx);
  return g_hooks;
}

void note_fallback(const std::string& why) {
  g_fallbacks.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_cfg_mx);
  g_last_fallback = why;
}

constexpr std::uint64_t kValid = 1ull << 41, kMustBit = 1ull << 40, kMask20 = (1ull << 20) - 1;
inline std::uint64_t pack(std::uint32_t lo, std::uint32_t hi, bool must) {
  return kValid | (must ? kMustBit : 0) | (static_cast<std::uint64_t>(hi) << 20) | lo;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// the prefetch thread and the list of live arrays
// ---------------------------------------------------------------------------------------------------------------------
struct DiskManager {
  std::mutex mx;
  std::condition_variable cv;
  std::vector<DiskArray*> stores;
  std::thread th;
  std::shared_ptr<std::atomic<bool>> stop;

  static DiskManager& get() {
    static DiskManager* m = new DiskManager;  // never destroyed: arrays may outlive static destruction order
    return *m;
  }

  void add(DiskArray* a) {
    std::lock_guard<std::mutex> lk(mx);
    stores.push_back(a);
    if (!th.joinable()) {
      stop = std::make_shared<std::atomic<bool>>(false);
      auto my_stop = stop;
      th = std::thread([this, my_stop] { run(my_stop); });
    }
  }

  void remove(DiskArray* a) {
    std::thread to_join;
    {
      std::lock_guard<std::mutex> lk(mx);
      stores.erase(std::remove(stores.begin(), stores.end(), a), stores.end());
      if (stores.empty() && th.joinable()) {
        stop->store(true);
        to_join = std::move(th);
      }
    }
    cv.notify_all();
    if (to_join.joinable()) to_join.join();
  }

  void run(std::shared_ptr<std::atomic<bool>> my_stop) {
    std::uint64_t logged = 0;
    auto last_log = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lk(mx);
    while (!my_stop->load()) {
      for (DiskArray* a : stores) a->service();
      const std::uint64_t u = g_underruns.load(std::memory_order_relaxed);
      const auto now = std::chrono::steady_clock::now();
      if (u != logged && now - last_log > std::chrono::seconds(1)) {
        DH_LOG(Warn, "track storage: %llu audio block(s) played as silence so far: the disk-backed audio was not resident yet",
               static_cast<unsigned long long>(u));
        logged = u;
        last_log = now;
      }
      cv.wait_for(lk, std::chrono::milliseconds(3));
    }
  }
};

// ---------------------------------------------------------------------------------------------------------------------
// platform file + mapping
// ---------------------------------------------------------------------------------------------------------------------
struct DiskArray::FileImpl {
#if defined(_WIN32)
  HANDLE h = INVALID_HANDLE_VALUE;
  bool write_at(std::uint64_t off, const void* p, std::size_t n) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    const std::uint8_t* s = static_cast<const std::uint8_t*>(p);
    while (n > 0) {
      DWORD w = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 24));
      if (!WriteFile(h, s, chunk, &w, nullptr) || w == 0) return false;
      s += w;
      n -= w;
    }
    return true;
  }
  bool read_at(std::uint64_t off, void* p, std::size_t n) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    std::uint8_t* d = static_cast<std::uint8_t*>(p);
    while (n > 0) {
      DWORD r = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 24));
      if (!ReadFile(h, d, chunk, &r, nullptr) || r == 0) return false;
      d += r;
      n -= r;
    }
    return true;
  }
  bool is_open() const { return h != INVALID_HANDLE_VALUE; }
  // The file was created delete-on-close: closing the only handle removes it.
  void close_and_remove(const std::string&) {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
  }
#else
  int fd = -1;
  bool write_at(std::uint64_t off, const void* p, std::size_t n) {
    const std::uint8_t* s = static_cast<const std::uint8_t*>(p);
    while (n > 0) {
      const ssize_t w = pwrite(fd, s, n, static_cast<off_t>(off));
      if (w < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (w == 0) return false;
      s += w;
      off += static_cast<std::uint64_t>(w);
      n -= static_cast<std::size_t>(w);
    }
    return true;
  }
  bool read_at(std::uint64_t off, void* p, std::size_t n) {
    std::uint8_t* d = static_cast<std::uint8_t*>(p);
    while (n > 0) {
      const ssize_t r = pread(fd, d, n, static_cast<off_t>(off));
      if (r < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (r == 0) return false;
      d += r;
      off += static_cast<std::uint64_t>(r);
      n -= static_cast<std::size_t>(r);
    }
    return true;
  }
  bool is_open() const { return fd >= 0; }
  void close_and_remove(const std::string& path) {
    if (!path.empty()) {
      std::error_code ec;
      fs::remove(deckhand::utf8_path(path), ec);  // unlink first: the open descriptor stays valid until closed
    }
    if (fd >= 0) close(fd);
    fd = -1;
  }
#endif
};

bool DiskArray::open_file(const std::string& dir, std::string& error) {
  std::error_code ec;
  fs::create_directories(deckhand::utf8_path(dir), ec);
  if (ec) {
    error = "cannot create the cache folder: " + ec.message();
    return false;
  }
  const fs::path p = deckhand::utf8_path(dir) / (std::string(kPrefix) + std::to_string(pid_now()) + "-" + std::to_string(serial_) + ".cache");
  path_ = path_u8(p);
  file_ = std::make_unique<FileImpl>();
#if defined(_WIN32)
  file_->h = CreateFileW(p.wstring().c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
#else
  file_->fd = open(p.c_str(), O_RDWR | O_CREAT | O_EXCL
#ifdef O_CLOEXEC
                                   | O_CLOEXEC
#endif
                   ,
                   0600);
#endif
  if (!file_->is_open()) {
    error = "cannot create the cache file";
    path_.clear();
    return false;
  }
  return true;
}

bool DiskArray::map_range(std::string& error) {
#if defined(_WIN32)
  void* p = VirtualAlloc(nullptr, static_cast<SIZE_T>(map_bytes_), MEM_RESERVE, PAGE_NOACCESS);
  if (!p) {
    error = "cannot reserve address space";
    return false;
  }
  base_ = static_cast<std::uint8_t*>(p);
#else
  void* p = mmap(nullptr, static_cast<std::size_t>(map_bytes_), poison_ ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) {
    error = "cannot reserve address space";
    return false;
  }
  base_ = static_cast<std::uint8_t*>(p);
  if (poison_) std::memset(base_, 0x7F, static_cast<std::size_t>(map_bytes_));
#endif
  return true;
}

void DiskArray::unmap_all() {
  if (!base_) return;
#if defined(_WIN32)
  VirtualFree(base_, 0, MEM_RELEASE);
#else
  munmap(base_, static_cast<std::size_t>(map_bytes_));
#endif
  base_ = nullptr;
}

bool DiskArray::commit_block(std::uint32_t b) {
  const std::uint64_t off = static_cast<std::uint64_t>(b) * block_bytes_;
  const std::size_t len = static_cast<std::size_t>(std::min<std::uint64_t>(block_bytes_, file_bytes_ - off));
  std::uint8_t* at = base_ + off;
#if defined(_WIN32)
  if (!VirtualAlloc(at, static_cast<SIZE_T>(block_bytes_), MEM_COMMIT, PAGE_READWRITE)) return false;
  if (!file_->read_at(off, at, len)) {
    VirtualFree(at, static_cast<SIZE_T>(block_bytes_), MEM_DECOMMIT);
    g_read_errors.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
#else
  void* p = mmap(at, static_cast<std::size_t>(block_bytes_), PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return false;
  if (!file_->read_at(off, at, len)) {
    decommit_block(b);
    g_read_errors.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (lock_pages_ && lock_ok_) {
    if (mlock(at, static_cast<std::size_t>(block_bytes_)) == 0) locked_[b] = 1;
    else lock_ok_ = false;  // limit reached or not allowed: stop trying for this array
  }
#endif
  state_[b].store(1, std::memory_order_release);
  resident_.fetch_add(1, std::memory_order_relaxed);
  g_blocks_loaded.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Gives the block's memory back. The state bit must already be 0 (or the block never became resident).
void DiskArray::decommit_block(std::uint32_t b) {
  std::uint8_t* at = base_ + static_cast<std::uint64_t>(b) * block_bytes_;
#if defined(_WIN32)
  VirtualFree(at, static_cast<SIZE_T>(block_bytes_), MEM_DECOMMIT);
#else
  // Replaces the pages atomically with an untouched anonymous mapping: reads give zeros (or the poison) from then on.
  void* p = mmap(at, static_cast<std::size_t>(block_bytes_), poison_ ? (PROT_READ | PROT_WRITE) : PROT_READ, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p != MAP_FAILED && poison_) std::memset(at, 0x7F, static_cast<std::size_t>(block_bytes_));
  locked_[b] = 0;
#endif
}

bool DiskArray::protected_block(std::uint32_t b) const {
  for (int s = 0; s < kSlots; ++s)
    for (int i = 0; i < kMustMax; ++i) {
      const std::uint64_t v = act_[s][i].load(std::memory_order_seq_cst);
      if (!(v & kValid)) continue;
      if (b >= (v & kMask20) && b <= ((v >> 20) & kMask20)) return true;
    }
  return false;
}

// ---------------------------------------------------------------------------------------------------------------------
// DiskArray
// ---------------------------------------------------------------------------------------------------------------------
std::shared_ptr<DiskArray> DiskArray::create(std::uint32_t frame_bytes, std::int64_t frames, const FillFn& fill, std::string& error) {
  const ts::Config cfg = ts::config();
  const ts::TestHooks hooks = hooks_now();
  if (frame_bytes == 0 || frames <= 0) {
    error = "empty audio";
    return nullptr;
  }
  if (cfg.cache_dir.empty()) {
    error = "no cache folder is set";
    note_fallback(error);
    return nullptr;
  }
  std::shared_ptr<DiskArray> a(new DiskArray);
  a->frame_bytes_ = frame_bytes;
  a->frames_ = frames;
  a->block_bytes_ = static_cast<std::uint64_t>(frame_bytes) * kBlockFrames;
  a->nblocks_ = static_cast<std::uint32_t>((frames + kBlockFrames - 1) / kBlockFrames);
  a->file_bytes_ = static_cast<std::uint64_t>(frames) * frame_bytes;
  a->map_bytes_ = static_cast<std::uint64_t>(a->nblocks_) * a->block_bytes_;
  a->lock_pages_ = cfg.lock_pages;
  a->poison_ = hooks.poison;
  if (a->nblocks_ >= (1u << 20)) {
    error = "track too long";
    return nullptr;
  }
  // cap on all live cache files
  const std::uint64_t before = g_live_bytes.fetch_add(a->file_bytes_);
  struct Undo {
    std::uint64_t bytes;
    bool armed = true;
    ~Undo() { if (armed) g_live_bytes.fetch_sub(bytes); }
  } undo{a->file_bytes_};
  if (before + a->file_bytes_ > cfg.max_cache_bytes) {
    error = "the cache size limit is reached";
    note_fallback(error);
    return nullptr;
  }
  std::error_code ec;
  fs::create_directories(deckhand::utf8_path(cfg.cache_dir), ec);
  const auto sp = fs::space(deckhand::utf8_path(cfg.cache_dir), ec);
  if (!ec && sp.available < a->file_bytes_ + (256ull << 20)) {
    error = "not enough free disk space for the cache file";
    note_fallback(error);
    return nullptr;
  }
  a->serial_ = g_serial.fetch_add(1);
  if (!a->open_file(cfg.cache_dir, error)) {
    note_fallback(error);
    return nullptr;
  }
  // Write the content sequentially, one block at a time.
  std::vector<std::uint8_t> buf(static_cast<std::size_t>(a->block_bytes_));
  std::uint64_t written = 0;
  for (std::int64_t first = 0; first < frames; first += kBlockFrames) {
    const std::int64_t n = std::min<std::int64_t>(kBlockFrames, frames - first);
    if (!fill(first, n, buf.data())) {
      error = "reading the source failed";
      a->file_->close_and_remove(a->path_);
      return nullptr;
    }
    const std::size_t len = static_cast<std::size_t>(n) * frame_bytes;
    const bool injected = hooks.fail_write_after >= 0 && written + len > static_cast<std::uint64_t>(hooks.fail_write_after);
    if (injected || !a->file_->write_at(written, buf.data(), len)) {
      error = injected ? "the disk is full (injected)" : "writing the cache file failed (disk full?)";
      a->file_->close_and_remove(a->path_);
      note_fallback(error);
      return nullptr;
    }
    written += len;
  }
  if (!a->map_range(error)) {
    a->file_->close_and_remove(a->path_);
    note_fallback(error);
    return nullptr;
  }
  a->state_.reset(new std::atomic<std::uint8_t>[a->nblocks_]);
  for (std::uint32_t i = 0; i < a->nblocks_; ++i) a->state_[i].store(0, std::memory_order_relaxed);
  a->locked_.reset(new std::uint8_t[a->nblocks_]());
  a->need_.reset(new std::uint8_t[a->nblocks_ + 2]());
  for (int s = 0; s < kSlots; ++s) {
    for (auto& w : a->want_[s]) w.store(0, std::memory_order_relaxed);
    for (auto& w : a->act_[s]) w.store(0, std::memory_order_relaxed);
  }
  for (auto& w : a->stat_) w.store(0, std::memory_order_relaxed);
  undo.armed = false;
  a->counted_ = true;
  a->registered_ = true;
  DiskManager::get().add(a.get());
  return a;
}

DiskArray::~DiskArray() {
  if (registered_) DiskManager::get().remove(this);  // waits for a pass in progress: the prefetcher no longer touches us
  unmap_all();
  if (file_) file_->close_and_remove(path_);
  if (counted_) g_live_bytes.fetch_sub(file_bytes_);
}

bool DiskArray::claim(int slot, const Want* w, int n) {
  if (slot < 0 || slot >= kSlots) return false;
  int wi = 0, mi = 0;
  std::uint64_t must[kMustMax];
  for (int i = 0; i < n && wi < kMaxWants; ++i) {
    if (w[i].hi <= w[i].lo || w[i].hi <= 0 || w[i].lo >= frames_) continue;
    const std::int64_t lo = std::max<std::int64_t>(0, w[i].lo), hi = std::min<std::int64_t>(frames_, w[i].hi) - 1;
    const std::uint64_t p = pack(static_cast<std::uint32_t>(lo / kBlockFrames), static_cast<std::uint32_t>(hi / kBlockFrames), w[i].must);
    want_[slot][wi++].store(p, std::memory_order_relaxed);
    if (w[i].must) {
      if (mi >= kMustMax) return false;  // cannot protect it: do not read
      must[mi++] = p;
    }
  }
  for (int i = wi; i < kMaxWants; ++i) want_[slot][i].store(0, std::memory_order_relaxed);
  if (stat_live_.load(std::memory_order_relaxed)) stat_live_.store(false, std::memory_order_relaxed);
  if (mi == 0) {
    for (int i = 0; i < kMustMax; ++i) act_[slot][i].store(0, std::memory_order_seq_cst);
    return true;
  }
  // Protect first (seq_cst), then look: the prefetcher clears a block's bit first, then looks for a protector, so one of us sees the other.
  for (int i = 0; i < kMustMax; ++i) act_[slot][i].store(i < mi ? must[i] : 0, std::memory_order_seq_cst);
  const auto ready = [&] {
    for (int i = 0; i < mi; ++i)
      if (!all_resident(static_cast<std::uint32_t>(must[i] & kMask20), static_cast<std::uint32_t>((must[i] >> 20) & kMask20))) return false;
    return true;
  };
  bool ok = ready();
  if (!ok && g_blocking.load(std::memory_order_relaxed)) {  // offline rendering only (test hook)
    service();
    ok = ready();
  }
  if (!ok) {
    for (int i = 0; i < kMustMax; ++i) act_[slot][i].store(0, std::memory_order_seq_cst);
    underruns_.fetch_add(1, std::memory_order_relaxed);
    g_underruns.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return true;
}

void DiskArray::warm(const std::int64_t* frames_at, int n) {
  int k = 0;
  for (int i = 0; i < n && k < kMaxStatic; ++i) {
    if (frames_at[i] < 0 || frames_at[i] >= frames_) continue;
    const std::int64_t lo = std::max<std::int64_t>(0, frames_at[i] - kBlockFrames / 4), hi = std::min<std::int64_t>(frames_, frames_at[i] + 2 * kBlockFrames) - 1;
    stat_[k++].store(pack(static_cast<std::uint32_t>(lo / kBlockFrames), static_cast<std::uint32_t>(hi / kBlockFrames), false), std::memory_order_relaxed);
  }
  for (; k < kMaxStatic; ++k) stat_[k].store(0, std::memory_order_relaxed);
  stat_live_.store(true, std::memory_order_relaxed);
  service();
}

void DiskArray::service() {
  std::lock_guard<std::mutex> lk(svc_mx_);
  const std::uint32_t nb = nblocks_;
  std::uint8_t* need = need_.get();  // index b + 1
  std::memset(need, 0, nb + 2);
  const auto mark = [&](std::uint64_t v) {
    if (!(v & kValid)) return;
    const std::uint32_t lo = static_cast<std::uint32_t>(v & kMask20);
    std::uint32_t hi = static_cast<std::uint32_t>((v >> 20) & kMask20);
    if (lo >= nb) return;
    hi = std::min(hi, nb - 1);
    const std::uint8_t lvl = (v & kMustBit) ? 2 : 1;
    for (std::uint32_t b = lo; b <= hi; ++b) need[b + 1] = std::max(need[b + 1], lvl);
  };
  for (int s = 0; s < kSlots; ++s)
    for (int i = 0; i < kMaxWants; ++i) mark(want_[s][i].load(std::memory_order_relaxed));
  for (int s = 0; s < kSlots; ++s)
    for (int i = 0; i < kMustMax; ++i) mark(act_[s][i].load(std::memory_order_seq_cst));
  if (stat_live_.load(std::memory_order_relaxed))
    for (int i = 0; i < kMaxStatic; ++i) mark(stat_[i].load(std::memory_order_relaxed));

  const ts::TestHooks hk = hooks_now();
  const auto vetoed = [&](std::uint32_t b) { return hk.veto_block && hk.veto_block(hk.user, serial_, b); };
  for (int lvl = 2; lvl >= 1; --lvl)
    for (std::uint32_t b = 0; b < nb; ++b) {
      if (need[b + 1] != lvl || state_[b].load(std::memory_order_relaxed)) continue;
      if (vetoed(b)) continue;
      if (!commit_block(b)) goto drop;  // out of memory or read error: try again on the next pass
    }
drop:
  for (std::uint32_t b = 0; b < nb; ++b) {
    if (!state_[b].load(std::memory_order_relaxed)) continue;
    const bool veto = hk.veto_block && vetoed(b);
    if (!veto && (need[b] | need[b + 1] | need[b + 2])) continue;  // wanted, or next to something wanted (hysteresis)
    state_[b].store(0, std::memory_order_seq_cst);
    if (!veto && protected_block(b)) {  // the audio thread claimed it in the meantime
      state_[b].store(1, std::memory_order_seq_cst);
      continue;
    }
    resident_.fetch_sub(1, std::memory_order_relaxed);
    decommit_block(b);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// public configuration
// ---------------------------------------------------------------------------------------------------------------------
namespace track_storage {

const char* mode_name(Mode m) { return m == Mode::Disk ? "disk" : "memory"; }

bool parse_mode(const std::string& text, Mode& out) {
  std::string t;
  for (char c : text) t += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  if (t == "memory") out = Mode::Memory;
  else if (t == "disk") out = Mode::Disk;
  else return false;
  return true;
}

std::size_t sweep_stale(const std::string& dir) {
  std::size_t removed = 0;
  std::error_code ec;
  if (dir.empty()) return 0;
  for (fs::directory_iterator it(deckhand::utf8_path(dir), ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = path_u8(it->path().filename());
    if (name.compare(0, std::strlen(kPrefix), kPrefix) != 0 || name.size() < 6 || name.substr(name.size() - 6) != ".cache") continue;
    const std::size_t a = std::strlen(kPrefix), b = name.find('-', a);
    if (b == std::string::npos) continue;
    char* end_ptr = nullptr;
    const std::string pid_text = name.substr(a, b - a);
    const unsigned long long pid = std::strtoull(pid_text.c_str(), &end_ptr, 10);
    if (pid_text.empty() || *end_ptr != 0 || pid == pid_now() || process_alive(pid)) continue;
    std::error_code rc;
    if (fs::remove(it->path(), rc) && !rc) ++removed;
  }
  return removed;
}

void configure(const Config& c) {
  bool sweep = false;
  {
    std::lock_guard<std::mutex> lk(g_cfg_mx);
    g_cfg_init = true;
    g_cfg = c;
    if (c.mode == Mode::Disk && !c.cache_dir.empty() && c.cache_dir != g_swept_dir) {
      g_swept_dir = c.cache_dir;
      sweep = true;
    }
  }
  if (sweep) {
    const std::size_t n = sweep_stale(c.cache_dir);
    if (n) DH_LOG(Info, "track storage: removed %zu stale cache file(s) of an earlier run", n);
  }
}

Config config() {
  Config c;
  std::string dir;
  bool sweep = false;
  {
    std::lock_guard<std::mutex> lk(g_cfg_mx);
    const bool first = !g_cfg_init;
    init_cfg_locked();
    c = g_cfg;
    if (first && c.mode == Mode::Disk && !c.cache_dir.empty() && c.cache_dir != g_swept_dir) {
      g_swept_dir = c.cache_dir;
      dir = c.cache_dir;
      sweep = true;
    }
  }
  if (sweep) sweep_stale(dir);
  return c;
}

void set_test_hooks(const TestHooks& h) {
  {
    std::lock_guard<std::mutex> lk(g_cfg_mx);
    g_hooks = h;
  }
  g_blocking.store(h.blocking_claims, std::memory_order_relaxed);
}

Stats stats() {
  Stats s;
  {
    DiskManager& m = DiskManager::get();
    std::lock_guard<std::mutex> lk(m.mx);
    for (const DiskArray* a : m.stores) {
      ++s.stores;
      s.cache_bytes += a->file_bytes();
      s.resident_bytes += a->resident_bytes();
    }
  }
  s.underruns = g_underruns.load();
  s.fallbacks = g_fallbacks.load();
  s.blocks_loaded = g_blocks_loaded.load();
  s.read_errors = g_read_errors.load();
  std::lock_guard<std::mutex> lk(g_cfg_mx);
  s.last_fallback = g_last_fallback;
  return s;
}

}  // namespace track_storage

}  // namespace deckhand
