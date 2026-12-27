#include "track_disk.hpp"

#include <cstring>

#include "deckhand/audio/track_storage.hpp"
#include "deckhand/log/log.hpp"
#include "disk_store.hpp"

namespace deckhand {

std::shared_ptr<const TrackAudio> track_audio_to_disk(const std::shared_ptr<const TrackAudio>& src) {
  if (!src || src->disk || src->frames == 0) return src;
  const track_storage::Config cfg = track_storage::config();
  if (cfg.mode != track_storage::Mode::Disk) return src;
  const std::uint64_t bytes = src->frames * 2 * sizeof(float);
  if (bytes < cfg.min_track_bytes) return src;
  const float* data = src->data();
  if (!data || (src->ext_pcm == nullptr && src->pcm.size() < src->frames * 2)) return src;
  const auto fill = [data](std::int64_t first, std::int64_t n, std::uint8_t* dst) {
    std::memcpy(dst, data + static_cast<std::size_t>(first) * 2, static_cast<std::size_t>(n) * 2 * sizeof(float));
    return true;
  };
  std::string err;
  std::shared_ptr<DiskArray> arr = DiskArray::create(2 * sizeof(float), static_cast<std::int64_t>(src->frames), fill, err);
  if (!arr) {
    DH_LOG(Warn, "track storage: track stays in memory (%s)", err.c_str());
    return src;
  }
  auto out = std::make_shared<TrackAudio>();
  out->sample_rate = src->sample_rate;
  out->frames = src->frames;
  out->wave = src->wave;
  out->view = src->view;
  out->wave_rate = src->wave_rate;
  out->ext_pcm = reinterpret_cast<const float*>(arr->data());
  out->ext_hold = arr;
  out->disk = std::move(arr);
  return out;
}

}  // namespace deckhand
