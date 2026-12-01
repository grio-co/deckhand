# Track storage (`audio.track_storage`)

Decoded deck audio is float stereo PCM (21 MB per minute); a stem set adds 42 MB per minute at 16 bit (85 MB at 24 bit).
Four decks with long tracks and stems used gigabytes. `audio.track_storage = disk` keeps only the parts of a track that
can be played soon in memory. `memory` (the default) is the old behaviour and is untouched (same code path, same samples,
same speed; the only addition is one pointer test per deck per audio block).

## Design

* **Cache file + address range + resident blocks.** When a track (or a stem set) is loaded in disk mode, the engine
  writes its samples once to a cache file and reserves a contiguous address range of the full size (`DiskArray`,
  `src/audio/disk_store.*`). The range is split into blocks of 32768 frames (256 KiB PCM, 512 KiB stems). Only blocks
  the prefetch thread made resident have memory behind them (an anonymous mapping filled from the file, best-effort
  `mlock`ed on macOS and Linux); the rest read as zeros. Because the range is contiguous, everything that reads audio
  (varispeed, scratch, reverse, loops, slip, key-lock stretcher, hot cues, stem mixing) is the same code as before.
  `TrackAudio::ext_pcm` already pointed at externally held samples (the engine-process shared block); the store reuses
  that, `TrackAudio::disk` names the store. `StemSet::m16` / `m32` do the same for stems.
* **Real-time guard.** The audio thread never reads a block it has not *claimed*. Each audio block, `render_deck` calls
  `DiskArray::claim`: it publishes the windows to keep resident, then lists the windows this block can read (play head
  +- the block's maximum travel +- the stretcher look-ahead of 0.3 s, both loop landing spots, the crossfade source of a
  jump) and checks the residency bit of every block in them. All resident: the windows are protected until
  `release`, the block renders exactly as before. Not all resident: the deck outputs silence for this block (its play
  head holds, gain restarts from zero so there is no click), a counter is incremented, and the prefetch thread logs it
  (at most once a second). The audio thread takes no lock, makes no system call, allocates nothing, and never touches a
  page that is not resident, so it cannot page-fault on disk. (Test: output equals memory mode; a "not resident" fault
  hook keeps blocks out and the output stays silent with unready memory poisoned to loud garbage.)
* **Dropping vs claiming race.** The prefetcher clears a block's bit (seq_cst), then looks for a claim covering it; the
  audio thread publishes its claim (seq_cst), then reads the bits. One of them always sees the other: either the deck
  sees "not resident" (silence) or the prefetcher puts the block back.
* **Prefetch thread** (one per process, started with the first store, stopped with the last, 3 ms cycle): keeps wanted
  windows resident, drops blocks that are no longer wanted (with one block of hysteresis). Wanted per deck: 2 blocks
  behind and 8 ahead of the play head (swapped for reverse, 5 each way while scratching), the cue point and all 16 hot
  cues (a quarter block before, two after), both ends of the loop, the slip position. At load (`warm`) the windows
  around the load position, cue and hot cues are made resident synchronously, and stems are warmed at the deck's current
  position when attached. Per deck that is about 17 MB of PCM and 34 MB of 16-bit stems resident, independent of the
  track length.
* **Memory release.** Decommit replaces the pages with a fresh untouched mapping (POSIX `mmap(MAP_FIXED)`; Windows
  `VirtualFree(MEM_DECOMMIT)`), which frees them at once.
* **Where the user can hear it:** a seek (waveform click, memory cue, beat jump) into a region that is not warm plays
  silence for the few milliseconds the prefetcher needs (counted as an underrun). Hot cues, the main cue, loop ends and
  everything near the play head are always warm, so they never gap.
* **Cache files** (`dhtrk-<pid>-<serial>.cache` in the cache folder): created exclusively, mode 0600; removed when the
  track or stem set is unloaded (store destroyed with the retired track, off the audio thread) and at exit; Windows
  creates them delete-on-close, so a crash removes them too. At start (`configure` / first `config`) files of dead
  processes in the folder are swept. Total size cap `max_cache_bytes` (default 8 GiB) and a free-space check
  (file size + 256 MB).
* **Fallbacks, all logged and counted (`Stats::fallbacks`, `last_fallback`):** cache cap reached, not enough free
  space, write fails (disk full), no cache folder configured, file cannot be created. The track or stem set then stays
  in memory, loaded exactly as in memory mode. Tracks below `min_track_bytes` (16 MB of PCM, about 47 s) are not worth a
  file and stay in memory.
* **Not covered:** the pre-listen player and sampler slots keep their audio in memory (short samples; previews load their
  own decode). A track shared by two decks gets one store per load.

Alternatives considered: plain `mmap` of the cache file (cold pages fault from the callback, `mlock` limits, RSS drops
poorly on macOS); a ring of blocks with indirection (every reader would need a block table, slower in the hot path and
changes bit-exact reads). The reserve-and-commit range keeps the readers unchanged.

## Setting and API

`audio.track_storage` = `memory` | `disk`, default `memory`. In the code: `deckhand::track_storage::configure(Config)`
(`include/deckhand/audio/track_storage.hpp`), process-wide, applied to tracks loaded afterwards. `cache_dir` must be
set by the app (the data folder's cache area, so portable mode keeps it beside the app; nothing is written to a default
location). The engine helper process reads `DECKHAND_TRACK_STORAGE`, `DECKHAND_TRACK_CACHE_DIR`,
`DECKHAND_TRACK_CACHE_MAX_MB`, `DECKHAND_TRACK_MIN_MB` from its environment at first use, so an app that starts it with
that environment needs no protocol change. `stats()` reports stores, cache and resident bytes, underruns, fallbacks.

## Measured

macOS, Apple silicon, synthetic 10-minute 44.1 kHz stereo track (float PCM 202 MB, 16-bit stems 404 MB), one deck, process
footprint after load and peak while playing 10 s from the middle (`DH_BENCH_SECONDS=600 test_track_storage_bench`, each
configuration in a fresh process):

| mode | stems | after load | peak while playing |
|---|---|---|---|
| memory | no | 210 MB | 210 MB |
| disk | no | 11 MB | 13 MB |
| memory | yes | 615 MB | 615 MB |
| disk | yes | 15 MB | 21 MB |

The store's own resident bytes peaked at 3.8 MB (PCM) and 11.2 MB (PCM + stems) in that run (no hot cues set; with all 16 hot
cues and a loop, about 17 MB + 34 MB). The audio-thread skips counted (17 / 34 blocks) are the first blocks after the seek
to the middle of the track, which was not warm.
