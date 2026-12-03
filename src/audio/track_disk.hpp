#pragma once
// Moves decoded deck audio into a disk-backed store when audio.track_storage = disk (internal to the audio module).
#include <memory>

#include "deckhand/audio/track.hpp"

namespace deckhand {

// Returns a TrackAudio with the same format whose samples live in a DiskArray (ext_pcm points into it, pcm is empty),
// or `src` itself when the mode is memory, the track is small, it already is disk-backed, or the store cannot be made
// (disk full, cap reached, no folder: logged, counted in track_storage::stats().fallbacks). Not real-time.
std::shared_ptr<const TrackAudio> track_audio_to_disk(const std::shared_ptr<const TrackAudio>& src);

}  // namespace deckhand
