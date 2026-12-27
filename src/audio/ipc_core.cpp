// Platform-neutral parts of the engine IPC: shared-segment layout checks, track blocks (build and validate),
// command validation and socket framing. Everything that crosses the process boundary is validated here.
#include <algorithm>
#include <atomic>
#include <new>

#include "deckhand/audio/ipc.hpp"
#include "deckhand/audio/mixer_laws.hpp"

namespace deckhand::ipc {

namespace {
constexpr std::size_t align_up(std::size_t v, std::size_t a) { return (v + a - 1) / a * a; }

bool fail(std::string& error, const char* msg) {
  error = msg;
  return false;
}

bool finite_in(double v, double lo, double hi) { return std::isfinite(v) && v >= lo && v <= hi; }

void fingerprint(std::uint32_t (&fp)[12]) {
  fp[0] = sizeof(DeckView);
  fp[1] = sizeof(MixerView);
  fp[2] = static_cast<std::uint32_t>(sizeof(SamplerView) * 10000 + sizeof(StepSeqView));
  fp[3] = sizeof(RecInfo);
  fp[4] = sizeof(DeviceInfo);
  fp[5] = sizeof(HubInfo);
  fp[6] = sizeof(DeckMeta);
  fp[7] = sizeof(WireCommand) * 100 + sizeof(WireEvent);
  fp[8] = static_cast<std::uint32_t>(sizeof(Shared));
  fp[9] = static_cast<std::uint32_t>(Op::Count) * 1000 + kMaxDecks * 100 + kSamplerSlots;
  fp[10] = static_cast<std::uint32_t>(sizeof(InputInfo) * 1000 + sizeof(HealthInfo));
  fp[11] = sizeof(PreviewView);
}
}  // namespace

// ---- main segment ---------------------------------------------------------------------------------
void init_shared(Shared& s) {
  Shared* p = new (&s) Shared();
  p->hdr.magic = kMainMagic;
  p->hdr.version = kProtocolVersion;
  p->hdr.header_size = sizeof(Header);
  p->hdr.total_size = sizeof(Shared);
  fingerprint(p->hdr.fingerprint);
  p->cmd.reset();
}

bool check_shared(const void* base, std::size_t size, std::string& error) {
  if (!base || size < sizeof(Shared)) return fail(error, "engine segment too small");
  const auto* s = static_cast<const Shared*>(base);
  if (s->hdr.magic != kMainMagic) return fail(error, "not an engine segment");
  if (s->hdr.version != kProtocolVersion) return fail(error, "engine protocol version differs");
  if (s->hdr.header_size != sizeof(Header) || s->hdr.total_size != sizeof(Shared)) return fail(error, "engine layout differs");
  std::uint32_t fp[12];
  fingerprint(fp);
  for (int i = 0; i < 12; ++i)
    if (s->hdr.fingerprint[i] != fp[i]) return fail(error, "engine was built from different sources");
  return true;
}

// ---- track blocks ---------------------------------------------------------------------------------
bool parse_block(const void* base, std::size_t size, BlockKind kind, ParsedBlock& out, std::string& error, bool scan_pcm) {
  if (!base || size < sizeof(BlockHeader)) return fail(error, "block too small");
  BlockHeader h;  // one copy; the checks below use only this copy
  std::memcpy(&h, base, sizeof h);
  if (h.magic != kBlockMagic || h.version != kBlockVersion) return fail(error, "bad block header");
  if (h.sealed != kBlockSealed) return fail(error, "block not sealed");
  if (h.kind != static_cast<std::uint32_t>(kind)) return fail(error, "wrong block kind");
  if (h.total_size < sizeof(BlockHeader) || h.total_size > size || h.total_size > kMaxBlockBytes)
    return fail(error, "bad block size");
  const std::uint64_t total = h.total_size;
  if (h.sample_rate < 8000 || h.sample_rate > 384000) return fail(error, "bad sample rate");
  if (h.frames == 0 || h.frames > kMaxBlockFrames) return fail(error, "bad frame count");
  const std::uint64_t pcm_bytes = h.frames * 2 * sizeof(float);
  if (h.pcm_offset % 8 != 0 || h.pcm_offset < sizeof(BlockHeader) || h.pcm_offset > total || pcm_bytes > total - h.pcm_offset)
    return fail(error, "bad audio range");
  if (h.grid_count > kMaxGridSections || h.memcue_count > kMaxMemoryCues) return fail(error, "too many grid or cue entries");
  const std::uint64_t grid_bytes = static_cast<std::uint64_t>(h.grid_count) * sizeof(WireGrid);
  const std::uint64_t cue_bytes = static_cast<std::uint64_t>(h.memcue_count) * sizeof(double);
  if (h.grid_count && (h.grid_offset % 8 != 0 || h.grid_offset < sizeof(BlockHeader) || h.grid_offset > total || grid_bytes > total - h.grid_offset))
    return fail(error, "bad grid range");
  if (h.memcue_count && (h.memcue_offset % 8 != 0 || h.memcue_offset < sizeof(BlockHeader) || h.memcue_offset > total || cue_bytes > total - h.memcue_offset))
    return fail(error, "bad cue range");
  if (h.path_len > kMaxPath) return fail(error, "bad path length");
  if (!finite_in(h.bpm, 0, 10000) || !finite_in(h.cue_point, -1e12, 1e12)) return fail(error, "bad tempo or cue");
  if (!std::isfinite(h.gain) || h.gain < 0 || h.gain > 16) return fail(error, "bad gain");
  for (int i = 0; i < kHotCues; ++i)
    if (!finite_in(h.hot_cue[i], -1e12, 1e12) || !finite_in(h.hot_loop_end[i], -1e12, 1e12)) return fail(error, "bad hot cue");

  const auto* bytes = static_cast<const std::uint8_t*>(base);
  std::vector<GridSection> grid;
  grid.reserve(h.grid_count);
  for (std::uint32_t i = 0; i < h.grid_count; ++i) {
    WireGrid g;
    std::memcpy(&g, bytes + h.grid_offset + static_cast<std::uint64_t>(i) * sizeof g, sizeof g);
    if (!finite_in(g.first_beat_frame, -1e12, 1e12) || !(std::isfinite(g.bpm) && g.bpm > 0 && g.bpm <= 10000) ||
        g.bar_beat < 1 || g.bar_beat > 32)
      return fail(error, "bad grid section");
    grid.push_back({g.first_beat_frame, g.bpm, g.bar_beat});
  }
  std::stable_sort(grid.begin(), grid.end(),
                   [](const GridSection& a, const GridSection& b) { return a.first_beat_frame < b.first_beat_frame; });
  std::vector<double> cues(h.memcue_count);
  if (h.memcue_count) std::memcpy(cues.data(), bytes + h.memcue_offset, static_cast<std::size_t>(cue_bytes));
  for (const double c : cues)
    if (!finite_in(c, -1e12, 1e12)) return fail(error, "bad memory cue");
  std::sort(cues.begin(), cues.end());

  const auto* pcm = reinterpret_cast<const float*>(bytes + h.pcm_offset);
  if (scan_pcm) {
    const auto* words = reinterpret_cast<const std::uint32_t*>(pcm);
    const std::uint64_t n = h.frames * 2;
    for (std::uint64_t i = 0; i < n; ++i)
      if ((words[i] & 0x7F800000u) == 0x7F800000u) return fail(error, "audio contains NaN or infinity");
  }
  out.h = h;
  out.pcm = pcm;
  out.grid = std::move(grid);
  out.memory_cues = std::move(cues);
  out.path.assign(h.path, h.path_len);
  return true;
}

namespace {
struct Layout {
  std::size_t pcm = 0, grid = 0, cues = 0, total = 0;
};
Layout layout_for(std::uint64_t frames, std::size_t grid, std::size_t cues) {
  Layout l;
  std::size_t at = align_up(sizeof(BlockHeader), 64);
  l.pcm = at;
  at = align_up(at + static_cast<std::size_t>(frames) * 2 * sizeof(float), 64);
  l.grid = at;
  at = align_up(at + grid * sizeof(WireGrid), 64);
  l.cues = at;
  at = align_up(at + cues * sizeof(double), 64);
  l.total = at;
  return l;
}

bool build_block(const std::string& name, BlockKind kind, int slot, std::uint64_t generation, const TrackAudio& audio,
                 const std::vector<GridSection>& grid, const std::vector<double>& cues, const BlockHeader& proto,
                 const std::string& path, std::string& error) {
  if (!audio.data() || audio.frames == 0 || audio.frames > kMaxBlockFrames) return fail(error, "nothing to share");
  if (!audio.ext_pcm && audio.pcm.size() < audio.frames * 2) return fail(error, "audio shorter than its frame count");
  const Layout l = layout_for(audio.frames, grid.size(), cues.size());
  Shm shm;
#if defined(_WIN32)
  // A segment name lives as long as its creator's handle, and the engine's Shm::remove() cannot drop ours (POSIX lets either
  // side unlink). This slot's previous block was mapped by the engine many loads ago: let go of its name before reusing it.
  Shm::remove(name);
#endif
  if (!Shm::create(name, l.total, shm, error, /*replace=*/false)) return false;
  auto* base = static_cast<std::uint8_t*>(shm.data());
  BlockHeader h = proto;
  h.magic = kBlockMagic;
  h.version = kBlockVersion;
  h.kind = static_cast<std::uint32_t>(kind);
  h.total_size = l.total;
  h.generation = generation;
  h.slot = static_cast<std::uint32_t>(slot);
  h.sample_rate = audio.sample_rate;
  h.frames = audio.frames;
  h.pcm_offset = l.pcm;
  h.grid_offset = l.grid;
  h.memcue_offset = l.cues;
  h.grid_count = static_cast<std::uint32_t>(grid.size());
  h.memcue_count = static_cast<std::uint32_t>(cues.size());
  h.path_len = static_cast<std::uint32_t>(std::min<std::size_t>(path.size(), kMaxPath));
  std::memset(h.path, 0, sizeof h.path);
  std::memcpy(h.path, path.data(), h.path_len);
  h.sealed = 0;
  std::memcpy(base, &h, sizeof h);
  std::memcpy(base + l.pcm, audio.data(), static_cast<std::size_t>(audio.frames) * 2 * sizeof(float));
  for (std::size_t i = 0; i < grid.size(); ++i) {
    WireGrid g;
    g.first_beat_frame = grid[i].first_beat_frame;
    g.bpm = grid[i].bpm;
    g.bar_beat = grid[i].bar_beat;
    std::memcpy(base + l.grid + i * sizeof g, &g, sizeof g);
  }
  if (!cues.empty()) std::memcpy(base + l.cues, cues.data(), cues.size() * sizeof(double));
  std::atomic_ref(reinterpret_cast<BlockHeader*>(base)->sealed).store(kBlockSealed, std::memory_order_release);
  return true;  // ~Shm unmaps; the named object stays for the engine
}
}  // namespace

bool create_track_block(const std::string& name, int slot, std::uint64_t generation, const LoadedTrack& t, std::string& error) {
  if (!t.audio) return fail(error, "track has no audio");
  BlockHeader p;
  p.track_id = t.track_id;
  p.bpm = t.bpm;
  p.cue_point = t.cue_point;
  p.key_index = t.key_index;
  for (int i = 0; i < kHotCues; ++i) {
    p.hot_cue[i] = t.hot_cue[i];
    p.hot_loop_end[i] = t.hot_loop_end[i];
  }
  return build_block(name, BlockKind::Track, slot, generation, *t.audio, t.grid, t.memory_cues, p, t.path, error);
}

bool create_sample_block(const std::string& name, int slot, std::uint64_t generation, const LoadedSample& s, std::string& error) {
  if (!s.audio) return fail(error, "sample has no audio");
  BlockHeader p;
  p.bpm = s.bpm;
  p.gain = s.gain;
  p.flags = (s.loop ? 1u : 0u) | (s.sync ? 2u : 0u);
  return build_block(name, BlockKind::Sample, slot, generation, *s.audio, {}, {}, p, "", error);
}

namespace {
bool map_block(const std::string& name, BlockKind kind, int slot, std::uint64_t generation, std::shared_ptr<Shm>& keep,
               ParsedBlock& pb, std::string& error) {
  Shm shm;
  if (!Shm::open(name, /*writable=*/false, shm, error)) return false;
  if (!parse_block(shm.data(), shm.size(), kind, pb, error)) return false;
  if (pb.h.slot != static_cast<std::uint32_t>(slot) || pb.h.generation != generation) return fail(error, "stale block");
  keep = std::make_shared<Shm>(std::move(shm));
  return true;
}

std::shared_ptr<TrackAudio> audio_of(const ParsedBlock& pb, const std::shared_ptr<Shm>& keep) {
  auto a = std::make_shared<TrackAudio>();
  a->ext_pcm = pb.pcm;
  a->ext_hold = keep;
  a->sample_rate = pb.h.sample_rate;
  a->frames = pb.h.frames;
  return a;
}
}  // namespace

std::unique_ptr<LoadedTrack> map_track_block(const std::string& name, int slot, std::uint64_t generation, std::string& error) {
  std::shared_ptr<Shm> keep;
  ParsedBlock pb;
  if (!map_block(name, BlockKind::Track, slot, generation, keep, pb, error)) return nullptr;
  auto t = std::make_unique<LoadedTrack>();
  t->audio = audio_of(pb, keep);
  t->track_id = pb.h.track_id;
  t->path = pb.path;
  t->bpm = pb.h.bpm;
  t->grid = std::move(pb.grid);
  t->memory_cues = std::move(pb.memory_cues);
  t->cue_point = std::max(0.0, pb.h.cue_point);
  t->key_index = pb.h.key_index >= 0 && pb.h.key_index <= 23 ? pb.h.key_index : -1;
  for (int i = 0; i < kHotCues; ++i) {
    t->hot_cue[i] = pb.h.hot_cue[i] >= 0 ? pb.h.hot_cue[i] : -1;
    t->hot_loop_end[i] = pb.h.hot_loop_end[i] >= 0 ? pb.h.hot_loop_end[i] : -1;
  }
  return t;
}

std::unique_ptr<LoadedSample> map_sample_block(const std::string& name, int slot, std::uint64_t generation, std::string& error) {
  std::shared_ptr<Shm> keep;
  ParsedBlock pb;
  if (!map_block(name, BlockKind::Sample, slot, generation, keep, pb, error)) return nullptr;
  auto s = std::make_unique<LoadedSample>();
  s->audio = audio_of(pb, keep);
  s->bpm = pb.h.bpm;
  s->loop = (pb.h.flags & 1u) != 0;
  s->sync = (pb.h.flags & 2u) != 0;
  s->gain = pb.h.gain;
  return s;
}

// ---- commands -------------------------------------------------------------------------------------
namespace {
enum class Scope { Reject, Global, Deck, Fx, Slot };
Scope scope_of(Op op) {
  switch (op) {
    case Op::Crossfader: case Op::HeadMix: case Op::HeadLevel: case Op::MasterLevel: case Op::MasterBpm:
    case Op::SamplerLevel: case Op::RecStart: case Op::RecStop: case Op::StreamEnable: case Op::SamplerStop:
    case Op::MicOn: case Op::MicLevel: case Op::MicEqLow: case Op::MicEqHigh: case Op::MicTalkover:
    case Op::MicTalkoverDepth: case Op::MicMonitor: case Op::MicGate: case Op::MetronomeLevel:
    case Op::PreviewPlay: case Op::PreviewStop: case Op::PreviewSeek: case Op::PreviewLevel: case Op::PreviewMaster:
    case Op::MixerSetting: case Op::SeqRun: case Op::SeqBpm: case Op::SeqSwing: case Op::SeqSelect: case Op::SeqRecord: case Op::SeqClear:
      return Scope::Global;
    case Op::FxSelect: case Op::FxEnable: case Op::FxWet: case Op::FxTime: case Op::FxParam:
      return Scope::Fx;
    case Op::SamplerTrigger: case Op::SamplerSync: case Op::SamplerLoop: case Op::SamplerGain:
    case Op::SamplerSlice: case Op::SamplerSliceTrigger: case Op::SamplerScratch: case Op::SeqStep:
      return Scope::Slot;
    case Op::Load: case Op::SamplerLoad: case Op::ReplaceMeta: case Op::PreviewLoad: case Op::SchedInsert: case Op::SchedCancel: case Op::SchedCancelAll:
    case Op::FxChainSwap: case Op::FxUnitSet: case Op::FxChainSet: case Op::StemAttach: case Op::SeqPatternSwap: case Op::Count:
      return Scope::Reject;
    default:
      return Scope::Deck;
  }
}
}  // namespace

bool validate_command(const WireCommand& w, Command& out) {
  if (w.op >= static_cast<std::uint8_t>(Op::Count)) return false;
  const Op op = static_cast<Op>(w.op);
  const Scope sc = scope_of(op);
  if (sc == Scope::Reject) return false;
  if (!finite_in(w.f, -1e15, 1e15) || !finite_in(w.d, -1e15, 1e15)) return false;
  int deck = w.deck;
  switch (sc) {
    case Scope::Global: deck = 0; break;
    case Scope::Deck: if (deck >= kMaxDecks) return false; break;
    case Scope::Fx: if (deck > kFxMaster) return false; break;
    case Scope::Slot: if (deck >= kSamplerSlots) return false; break;
    case Scope::Reject: return false;
  }
  switch (op) {
    case Op::HotCueDown: case Op::HotCueUp: case Op::HotCueClear: case Op::HotCueSetAt: case Op::HotCueEndAt:
      if (w.i < 0 || w.i >= kHotCues) return false;
      break;
    case Op::FxSelect: case Op::FxEnable: case Op::FxWet: case Op::FxTime: case Op::FxParam:
      if (w.i < 0 || w.i >= kFxSlots) return false;
      if (op == Op::FxSelect && !(w.d >= 0 && w.d < static_cast<double>(EffectKind::Count))) return false;
      break;
    case Op::ColorFx:
      if (w.i < 0 || w.i >= static_cast<int>(ColorFx::Count)) return false;
      break;
    case Op::SamplerStop:
      if (w.i < -1 || w.i >= kSamplerSlots) return false;
      break;
    case Op::SamplerSlice:
      if (w.i != 0 && w.i != 8 && w.i != 16) return false;
      break;
    case Op::SamplerSliceTrigger:
      if (w.i < 0 || w.i >= 16) return false;
      if (!finite_in(w.f, -0.001, 1.001)) return false;
      break;
    case Op::SamplerScratch:
      if (w.i < 0 || w.i > 2) return false;
      if (!finite_in(w.d, -3600, 3600)) return false;
      break;
    case Op::SeqRun: case Op::SeqRecord:
      if (w.i < -1 || w.i > 1) return false;
      break;
    case Op::SeqBpm:
      if (!finite_in(w.f, -0.001, 400.001)) return false;
      break;
    case Op::SeqSwing:
      if (!finite_in(w.f, -0.001, 0.751)) return false;
      break;
    case Op::SeqStep:
      if (w.i < 0 || (w.i & 0xFF) >= kSeqPatterns * kSeqSteps || (w.i >> 8) > 17 || !finite_in(w.f, -1.001, 1.001)) return false;
      break;
    case Op::SeqSelect:
      if (w.i < 0 || w.i >= kSeqPatterns) return false;
      break;
    case Op::SeqClear:
      if (w.i < -1 || w.i >= kSeqPatterns || !finite_in(w.d, -1.001, 15.001)) return false;
      break;
    case Op::RecStart:
      if (w.i < 0 || w.i > 1) return false;  // bit 0: leave the microphone out
      break;
    case Op::StreamEnable:
      if (w.i < 0 || w.i > 3) return false;  // bit 0: on, bit 1: leave the microphone out
      break;
    case Op::PreviewPlay:
      if (w.i < -1 || w.i > 1) return false;
      break;
    case Op::PreviewMaster:
      if (w.i < 0 || w.i > 1) return false;
      break;
    case Op::PreviewLevel:
      if (!finite_in(w.f, -0.001, 1.001)) return false;
      break;
    case Op::PreviewSeek:
      if (!finite_in(w.d, 0, 1e13)) return false;
      break;
    case Op::Metronome:
      if (w.i < -1 || w.i > 1) return false;
      break;
    case Op::StemParam:
      if (w.i < 0 || (w.i >> 8) >= kStemCount || (w.i & 0xFF) >= static_cast<int>(StemField::Count) || (w.i >> 16) != 0) return false;
      if (!finite_in(w.f, -1.001, 1.501)) return false;
      break;
    case Op::StemEnable: case Op::KeyFollow: case Op::CueOnly:
      if (w.i < -1 || w.i > 1) return false;
      break;
    case Op::TrackKey:
      if (w.i < -1 || w.i > 23) return false;
      break;
    case Op::KeySyncConfig:
      if (w.i < 0 || w.i > 0x101 || (w.i & 0xFE) != 0) return false;
      if (!finite_in(w.f, -0.001, 12.001)) return false;
      break;
    case Op::StemPreset:
      if (w.i < 0 || w.i >= static_cast<int>(StemPresetId::Count)) return false;
      break;
    case Op::MetronomeLevel:
      if (!finite_in(w.f, -0.001, 1.001)) return false;
      break;
    case Op::MicOn: case Op::MicMonitor:
      if (w.i < -1 || w.i > 1) return false;
      break;
    case Op::MicTalkover:
      if (w.i < -1 || w.i > 2) return false;
      break;
    case Op::MicLevel: case Op::MicEqLow: case Op::MicEqHigh:
      if (!finite_in(w.f, -0.001, 1.001)) return false;  // the engine clamps
      break;
    case Op::MixerSetting:
      if (w.i < 0 || w.i >= static_cast<int>(mixer::MixerField::Count) || !finite_in(w.f, -1000.0, 1000.0)) return false;
      break;
    case Op::MixRamp:
      if (w.i < 0 || (w.i & 0xFF) >= static_cast<int>(mixer::RampField::Count) || ((w.i >> 8) & 0xFF) > 1 || (w.i >> 16) != 0) return false;
      if (!finite_in(w.f, -0.001, 1.001) || !finite_in(w.d, -1e15, 1e12)) return false;
      break;
    case Op::MicTalkoverDepth:
      if (!finite_in(w.f, -24.001, 0.001)) return false;
      break;
    case Op::MicGate:
      if (!finite_in(w.f, -80.001, -19.999)) return false;
      break;
    default: break;
  }
  out = Command{};
  out.op = op;
  out.deck = static_cast<std::uint8_t>(deck);
  out.i = w.i;
  out.f = w.f;
  out.d = w.d;
  return true;
}

WireCommand to_wire(const Command& c) {
  WireCommand w;
  w.op = static_cast<std::uint8_t>(c.op);
  w.deck = c.deck;
  w.i = c.i;
  w.f = c.f;
  w.d = c.d;
  return w;
}

// ---- effect chains ----------------------------------------------------------------------------------
void put_chain_info(Wr& w, const FxChainInfo& c) {
  w.u8(c.exists);
  w.u8(c.bypass);
  w.i32(c.count);
  w.f64(c.wet);
  w.u32(c.rev);
  for (int i = 0; i < c.count && i < kFxChainMax; ++i) {
    const FxUnitInfo& u = c.unit[i];
    w.i32(u.id);
    w.u8(static_cast<std::uint8_t>(u.kind));
    w.u8(u.on);
    w.i32(u.legacy_slot);
    w.f64(u.wet);
    w.f64(u.param);
    w.f64(u.param2);
    w.f64(u.param3);
    w.f64(u.beats);
    w.f64(u.seconds);
  }
}

bool get_chain_info(Rd& r, FxChainInfo& c) {
  c = FxChainInfo{};
  c.exists = r.u8() ? 1 : 0;
  c.bypass = r.u8() ? 1 : 0;
  const std::int32_t n = r.i32();
  c.wet = static_cast<float>(r.f64());
  c.rev = r.u32();
  if (!r.ok() || n < 0 || n > kFxChainMax) return false;
  c.count = n;
  for (int i = 0; i < n; ++i) {
    FxUnitInfo& u = c.unit[i];
    u.id = r.i32();
    const std::uint8_t k = r.u8();
    u.kind = k < static_cast<std::uint8_t>(EffectKind::Count) ? static_cast<EffectKind>(k) : EffectKind::None;
    u.on = r.u8() ? 1 : 0;
    u.legacy_slot = static_cast<std::int8_t>(std::clamp<std::int32_t>(r.i32(), -1, kFxSlots - 1));
    u.wet = static_cast<float>(r.f64());
    u.param = static_cast<float>(r.f64());
    u.param2 = static_cast<float>(r.f64());
    u.param3 = static_cast<float>(r.f64());
    u.beats = static_cast<float>(r.f64());
    u.seconds = r.f64();
  }
  return r.ok();
}

// ---- framing --------------------------------------------------------------------------------------
bool send_frame(Conn& c, std::uint8_t type, const std::vector<std::uint8_t>& payload) {
  if (payload.size() + 1 > kMaxFrame) return false;
  std::vector<std::uint8_t> buf(5 + payload.size());
  const std::uint32_t len = static_cast<std::uint32_t>(payload.size() + 1);
  std::memcpy(buf.data(), &len, 4);
  buf[4] = type;
  if (!payload.empty()) std::memcpy(buf.data() + 5, payload.data(), payload.size());
  return c.send_all(buf.data(), buf.size());
}

bool recv_frame(Conn& c, std::uint8_t& type, std::vector<std::uint8_t>& payload, int timeout_ms, bool* timed_out) {
  std::uint32_t len = 0;
  if (!c.recv_all(&len, 4, timeout_ms, timed_out)) return false;
  if (len < 1 || len > kMaxFrame) return false;
  std::vector<std::uint8_t> body(len);
  if (!c.recv_all(body.data(), len, std::max(timeout_ms, 2000), timed_out)) return false;
  type = body[0];
  payload.assign(body.begin() + 1, body.end());
  return true;
}

}  // namespace deckhand::ipc
