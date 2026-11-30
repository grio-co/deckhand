#include "deckhand/video/mixer.hpp"

#include <algorithm>

namespace deckhand::video {

VideoMixer::VideoMixer() : factory_([](const std::string& p, std::string* e) { return open_clip(p, e); }) {}
VideoMixer::VideoMixer(SourceFactory f) : factory_(std::move(f)) {}

static bool deck_ok(int d) { return d >= 0 && d < kVideoDecks; }

bool VideoMixer::load_clip(int deck, const std::string& path, std::string* error, const ClipMapping& m) {
  if (!deck_ok(deck)) {
    if (error) *error = "no such deck";
    return false;
  }
  auto src = factory_(path, error);
  if (!src) {
    if (error && error->empty()) *error = "cannot open clip";
    return false;
  }
  slots_[deck].load(std::move(src), m);
  paths_[deck] = path;
  key_.valid = false;
  return true;
}

void VideoMixer::unload_clip(int deck) {
  if (!deck_ok(deck)) return;
  slots_[deck].unload();
  paths_[deck].clear();
  key_.valid = false;
}

bool VideoMixer::has_clip(int deck) const { return deck_ok(deck) && slots_[deck].loaded(); }
std::string VideoMixer::clip_path(int deck) const { return deck_ok(deck) ? paths_[deck] : std::string(); }
const ClipInfo* VideoMixer::clip_info(int deck) const { return deck_ok(deck) ? slots_[deck].info() : nullptr; }

ClipMapping VideoMixer::clip_mapping(int deck) const { return deck_ok(deck) ? slots_[deck].mapping() : ClipMapping{}; }
void VideoMixer::set_clip_mapping(int deck, const ClipMapping& m) {
  if (deck_ok(deck)) slots_[deck].set_mapping(m);
}

bool VideoMixer::on_track_loaded(int deck, std::int64_t track_id, std::string* error) {
  if (!deck_ok(deck) || !settings_.enabled) return false;
  const VideoLink* l = links_.find(track_id);
  if (!l) {
    unload_clip(deck);
    return false;
  }
  if (has_clip(deck) && paths_[deck] == l->path) {  // same clip: just take the link's mapping
    slots_[deck].set_mapping(l->mapping);
    return true;
  }
  if (!load_clip(deck, l->path, error, l->mapping)) {
    unload_clip(deck);
    return false;
  }
  return true;
}

void VideoMixer::set_settings(const VideoSettings& s) {
  settings_ = s;
  settings_.width = std::clamp(settings_.width, 2, 7680);
  settings_.height = std::clamp(settings_.height, 2, 4320);
  settings_.crossfader = std::clamp(settings_.crossfader, 0.0, 1.0);
}

VideoOutput VideoMixer::tick(const TickInput& in) {
  if (!settings_.enabled) return out_;
  const double x = std::clamp(settings_.follow_audio_crossfader ? in.audio_crossfader : settings_.crossfader, 0.0, 1.0);
  std::array<Layer, kVideoDecks> layers;
  Key k;
  k.valid = true;
  k.w = settings_.width;
  k.h = settings_.height;
  k.tr = settings_.transition;
  k.x = static_cast<int>(x * 256.0 + 0.5);
  for (int d = 0; d < kVideoDecks; ++d) {
    FramePtr f = slots_[d].update(in.decks[d], in.now);
    const double fader = std::clamp(in.decks[d].fader, 0.0, 1.0);
    layers[d] = Layer{f, fader};
    k.frames[d] = f;
    k.faders[d] = static_cast<int>(fader * 256.0 + 0.5);
  }
  const bool same = out_.frame && key_.valid && key_.frames == k.frames && key_.faders == k.faders && key_.x == k.x &&
                    key_.w == k.w && key_.h == k.h && key_.tr == k.tr;
  if (same) return out_;
  CompositeSettings cs;
  cs.width = k.w;
  cs.height = k.h;
  cs.transition = k.tr;
  cs.crossfader = x;
  out_.frame = compose(layers, cs);
  ++out_.generation;
  key_ = std::move(k);
  return out_;
}

}  // namespace deckhand::video
