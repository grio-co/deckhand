#pragma once
// Disk-backed array of fixed-size frames (internal to the audio module). Backs decoded deck PCM and interleaved stem
// sets when audio.track_storage = disk. Design: docs/TRACK-STORAGE.md.
//
// The array has a contiguous virtual address range of `frames * frame_bytes` bytes (so readers index it like a plain
// array), a cache file with the full content, and a residency bit per block of kBlockFrames frames. Only blocks the
// prefetch thread made resident hold memory; every other block reads as zeros (loud garbage in the test poison mode).
// The audio thread never reads a block it has not claimed through claim(): claim() publishes the wanted windows,
// then checks that the blocks it must read are resident. If they are not it returns false and the caller plays
// silence for that block (counted); it never waits and never faults a page in from disk.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace deckhand {

class DiskArray {
 public:
  static constexpr int kBlockFrames = 32768;
  static constexpr int kSlots = 8;          // one claim slot per deck (slot = deck index)
  static constexpr int kMaxWants = 32;      // wanted windows one slot can publish at a time
  static constexpr int kMaxStatic = 32;     // windows from warm()

  struct Want {
    std::int64_t lo = 0, hi = 0;  // frames [lo, hi); clamped to the array
    bool must = false;            // the audio thread reads this window in the block it claims
  };

  // Fills dst with `n` frames starting at frame `first`; false = failure (nothing is created).
  using FillFn = std::function<bool(std::int64_t first, std::int64_t n, std::uint8_t* dst)>;

  // Creates the cache file (sequentially from `fill`) and the address range; nothing is resident yet. Null and
  // `error` when the cap is reached, no folder is configured, the disk is full or anything else fails: the caller then
  // keeps the audio in memory. Not real-time.
  static std::shared_ptr<DiskArray> create(std::uint32_t frame_bytes, std::int64_t frames, const FillFn& fill, std::string& error);
  ~DiskArray();
  DiskArray(const DiskArray&) = delete;
  DiskArray& operator=(const DiskArray&) = delete;

  // Base of the address range. Valid while the object lives; only claimed blocks may be read from the audio thread.
  const std::uint8_t* data() const { return base_; }
  std::int64_t frames() const { return frames_; }
  std::uint32_t frame_bytes() const { return frame_bytes_; }
  const std::string& path() const { return path_; }
  std::uint64_t serial() const { return serial_; }

  // ---- audio thread: no allocation, no lock, no system call ----
  // Publishes `n` windows (the prefetcher keeps them resident) and, when any is `must`, claims those: returns true when
  // every block of every must window is resident, and until release(slot) the prefetcher will not drop them.
  // False: nothing is claimed; the caller must not read the array this block.
  bool claim(int slot, const Want* w, int n);
  void release(int slot) { for (int i = 0; i < kMustMax; ++i) act_[slot][i].store(0, std::memory_order_seq_cst); }

  // ---- other threads ----
  // Makes the blocks around these frames resident now (before the first claim), and keeps them wanted until a deck claims.
  void warm(const std::int64_t* frames_at, int n);
  // Prefetch: make wanted blocks resident, drop unwanted ones. Called by the prefetch thread (and by warm()).
  void service();
  std::uint64_t resident_bytes() const { return resident_.load(std::memory_order_relaxed) * block_bytes_; }
  std::uint64_t file_bytes() const { return file_bytes_; }
  std::uint64_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
  bool block_resident(std::uint32_t b) const { return b < nblocks_ && state_[b].load(std::memory_order_acquire) != 0; }
  std::uint32_t block_count() const { return nblocks_; }

 private:
  DiskArray() = default;
  static constexpr int kMustMax = 8;

  bool all_resident(std::uint32_t lo, std::uint32_t hi) const {
    for (std::uint32_t b = lo; b <= hi; ++b)
      if (!state_[b].load(std::memory_order_seq_cst)) return false;
    return true;
  }
  bool commit_block(std::uint32_t b);
  void decommit_block(std::uint32_t b);
  bool protected_block(std::uint32_t b) const;
  bool open_file(const std::string& dir, std::string& error);
  bool map_range(std::string& error);
  void unmap_all();
  void close_file();

  std::uint32_t frame_bytes_ = 0, nblocks_ = 0;
  std::uint64_t block_bytes_ = 0, file_bytes_ = 0, serial_ = 0, map_bytes_ = 0;
  std::int64_t frames_ = 0;
  std::string path_;
  std::uint8_t* base_ = nullptr;
  std::unique_ptr<std::atomic<std::uint8_t>[]> state_;  // 1 = resident
  std::unique_ptr<std::uint8_t[]> locked_;               // mlock succeeded (service thread only)
  bool lock_ok_ = true, lock_pages_ = true, poison_ = false;
  std::atomic<std::uint64_t> resident_{0}, underruns_{0};
  std::atomic<std::uint64_t> want_[kSlots][kMaxWants];   // packed windows: see pack()
  std::atomic<std::uint64_t> act_[kSlots][kMustMax];     // claimed windows (protected from dropping)
  std::atomic<std::uint64_t> stat_[kMaxStatic];          // warm() windows, cleared by the first claim
  std::atomic<bool> stat_live_{false};
  std::mutex svc_mx_;                                    // serialises service(): commit / decommit
  std::unique_ptr<std::uint8_t[]> need_;                 // service scratch, nblocks_ + 2
  struct FileImpl;
  std::unique_ptr<FileImpl> file_;
  bool registered_ = false;
  bool counted_ = false;  // file bytes are in the process-wide live total

  friend struct DiskManager;
};

}  // namespace deckhand
