#pragma once
// Where decoded deck audio (and stem sets) live: in memory (the default) or in a disk-backed store that keeps only a
// window around every play head, loop, cue and slip position resident. See docs/TRACK-STORAGE.md.
//
// Setting: `audio.track_storage` = `memory` | `disk`. Process-wide, applies to tracks and stem sets loaded afterwards.
// The engine reads this configuration when a deck load or a stem attach reaches it, in the process that owns the engine
// (the engine helper process reads the same values from its environment at its first use, see config()).
#include <cstdint>
#include <string>

namespace deckhand::track_storage {

enum class Mode { Memory, Disk };

struct Config {
  Mode mode = Mode::Memory;
  // Folder for the cache files. The app passes its data folder's cache area (portable mode: beside the app). Empty
  // means no safe place is known: disk mode then falls back to memory (and logs it) rather than guessing a folder.
  std::string cache_dir;
  std::uint64_t max_cache_bytes = 8ull << 30;   // cap on all live cache files together; beyond it a track stays in memory
  std::uint64_t min_track_bytes = 16ull << 20;  // decoded tracks smaller than this (PCM bytes) stay in memory
  bool lock_pages = true;                       // best-effort mlock of resident windows (not used on Windows)
};

// Replaces the configuration. Any thread; not real-time. Removes stale files of crashed runs from cache_dir the first
// time a disk folder is set. Tracks already loaded keep the storage they were loaded with.
void configure(const Config& c);
// Current configuration. At the first call (when configure() has not run) it is read from the environment:
// DECKHAND_TRACK_STORAGE (memory|disk), DECKHAND_TRACK_CACHE_DIR, DECKHAND_TRACK_CACHE_MAX_MB, DECKHAND_TRACK_MIN_MB.
Config config();

const char* mode_name(Mode m);
bool parse_mode(const std::string& text, Mode& out);  // "memory" / "disk" (case-insensitive); false for anything else

struct Stats {
  std::uint64_t stores = 0;           // live disk-backed arrays (tracks plus stem sets)
  std::uint64_t cache_bytes = 0;      // size of the live cache files
  std::uint64_t resident_bytes = 0;   // bytes of those currently held in memory
  std::uint64_t underruns = 0;        // audio blocks of a deck skipped (silence) because its data was not resident yet
  std::uint64_t fallbacks = 0;        // tracks that stayed in memory although disk was asked for (disk full, cap, no folder)
  std::uint64_t blocks_loaded = 0;    // blocks the prefetch thread read from the cache files
  std::uint64_t read_errors = 0;      // reads that failed (the block stays unready; the deck skips until it can be read)
  std::string last_fallback;          // reason of the latest fallback, empty if none
};
Stats stats();

// Removes cache files left behind by processes that are no longer running (and only those). Returns the count removed.
std::size_t sweep_stale(const std::string& dir);

// Test hooks (single process, set before loading; never set in the app).
struct TestHooks {
  // Prefetch thread asks before it makes a block resident; true = refuse (and drop it if it is resident).
  // `store` identifies the array (0-based creation serial), `block` its block number.
  bool (*veto_block)(void* user, std::uint64_t store, std::uint32_t block) = nullptr;
  void* user = nullptr;
  bool poison = false;                    // unready memory holds loud garbage instead of zeros, so a stray read shows up in the output
  bool blocking_claims = false;           // offline rendering: a claim that finds blocks unready reads them itself (never in the app)
  std::int64_t fail_write_after = -1;     // >= 0: the cache-file write fails (disk full) once this many bytes were written
};
void set_test_hooks(const TestHooks& h);

}  // namespace deckhand::track_storage
