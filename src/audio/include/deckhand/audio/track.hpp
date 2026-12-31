#pragma once
// Decoded audio held in memory, plus its display waveform.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace deckhand {

class DiskArray;  // src/audio/disk_store.hpp: disk-backed block store (audio.track_storage = disk)

struct WavePoint {
  std::uint8_t low = 0, mid = 0, high = 0;  // band peaks, 0..255
};

struct TrackAudio {
  std::vector<float> pcm;  // interleaved stereo
  std::uint32_t sample_rate = 44100;
  std::uint64_t frames = 0;
  std::vector<WavePoint> wave;  // wave_rate points per second
  // The same points split more sharply and scaled to the track's own level, for drawing only (tempo analysis and the
  // USB export keep using `wave`).
  std::vector<WavePoint> view;
  const std::vector<WavePoint>& drawn() const { return view.empty() ? wave : view; }
  double wave_rate = 150.0;
  // Audio that lives elsewhere (a shared-memory block mapped from another process): when set, `pcm` is empty and
  // `ext_hold` keeps the mapping alive. Read samples through data().
  const float* ext_pcm = nullptr;
  std::shared_ptr<const void> ext_hold;
  // Set when the samples live in a disk-backed store (ext_pcm points into it, ext_hold keeps it alive). Only blocks the
  // store reports resident may be read from the audio thread (DiskArray::claim).
  std::shared_ptr<DiskArray> disk;
  const float* data() const { return ext_pcm ? ext_pcm : pcm.data(); }
};

struct FileTags {
  std::string title, artist, album;
  std::int64_t duration_ms = 0;
};

// The longest file a decoder will take, in stereo frames: 4 GiB of samples, about 3 h 20 min at 44.1 kHz. Without a
// limit a very long recording, or a damaged header, takes the whole machine's memory with it.
inline constexpr std::uint64_t kDefaultMaxDecodedFrames = (4ull << 30) / (2 * sizeof(float));
inline std::atomic<std::uint64_t>& max_decoded_frames() {  // a variable so that tests can lower it
  static std::atomic<std::uint64_t> frames{kDefaultMaxDecodedFrames};
  return frames;
}
inline std::string too_long_error(const std::string& path) { return "file is too long to load: " + path; }

// Implemented per platform (platform/<os>). Returns nullptr and sets error on failure; running out of memory and a
// file over max_decoded_frames() are failures like any other.
std::shared_ptr<TrackAudio> decode_file(const std::string& path, std::string& error);
bool read_file_tags(const std::string& path, FileTags& out);

// Fills audio.wave from audio.pcm.
void build_waveform(TrackAudio& audio);

// Steady-tempo estimate from the waveform. Returns false when the track is too short or silent.
bool estimate_tempo(const TrackAudio& audio, double& bpm, double& first_beat_seconds);

}  // namespace deckhand
