#include "deckhand/audio/engine.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <unordered_set>

#include <chrono>
#include <thread>

#include "deckhand/audio/callback_monitor.hpp"
#include "deckhand/core/key_math.hpp"
#include "deckhand/core/spsc.hpp"
#include "deckhand/log/log.hpp"
#include "dsp.hpp"
#include "fx.hpp"
#include "fx_plugin.hpp"
#include "deckhand/audio/plugin_host.hpp"
#include "miniaudio.h"
#include "mic.hpp"
#include "recorder.hpp"
#include "stemset.hpp"
#include "disk_store.hpp"
#include "track_disk.hpp"
#include "deckhand/audio/track_storage.hpp"
#include "stretch.hpp"
#include "deckhand/audio/mixer_laws.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace deckhand {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kChunk = 512;
constexpr double kSecondsPerRev = 1.8;     // one platter revolution at 33 1/3 rpm
constexpr double kScratchTau = 0.012;      // seconds for the platter position to catch the hand
constexpr double kBendPerRev = 2.5;        // pitch-bend amount per revolution of accumulated motion
constexpr double kBendDecay = 0.08;        // seconds
constexpr std::int64_t kStalledAfterNs = 3000000000;  // an output silent for this long is not coming back by itself

struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
  float z1[2] = {0, 0}, z2[2] = {0, 0};

  inline float run(int ch, float x) {
    const float y = b0 * x + z1[ch];
    z1[ch] = b1 * x - a1 * y + z2[ch];
    z2[ch] = b2 * x - a2 * y;
    return y;
  }
  void set(double B0, double B1, double B2, double A0, double A1, double A2) {
    b0 = static_cast<float>(B0 / A0);
    b1 = static_cast<float>(B1 / A0);
    b2 = static_cast<float>(B2 / A0);
    a1 = static_cast<float>(A1 / A0);
    a2 = static_cast<float>(A2 / A0);
  }
  void identity() { b0 = 1, b1 = b2 = a1 = a2 = 0; }
};

// Standard audio-EQ biquad forms.
void low_shelf(Biquad& q, double fs, double f0, double db) {
  const double A = std::pow(10.0, db / 40.0), w = 2 * kPi * f0 / fs, c = std::cos(w);
  const double al = std::sin(w) / 2 * std::sqrt(2.0), s = 2 * std::sqrt(A) * al;
  q.set(A * ((A + 1) - (A - 1) * c + s), 2 * A * ((A - 1) - (A + 1) * c), A * ((A + 1) - (A - 1) * c - s),
        (A + 1) + (A - 1) * c + s, -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - s);
}
void high_shelf(Biquad& q, double fs, double f0, double db) {
  const double A = std::pow(10.0, db / 40.0), w = 2 * kPi * f0 / fs, c = std::cos(w);
  const double al = std::sin(w) / 2 * std::sqrt(2.0), s = 2 * std::sqrt(A) * al;
  q.set(A * ((A + 1) + (A - 1) * c + s), -2 * A * ((A - 1) + (A + 1) * c), A * ((A + 1) + (A - 1) * c - s),
        (A + 1) - (A - 1) * c + s, 2 * ((A - 1) - (A + 1) * c), (A + 1) - (A - 1) * c - s);
}
void peaking(Biquad& q, double fs, double f0, double Q, double db) {
  const double A = std::pow(10.0, db / 40.0), w = 2 * kPi * f0 / fs, c = std::cos(w), al = std::sin(w) / (2 * Q);
  q.set(1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
}
void low_pass(Biquad& q, double fs, double f0, double Q) {
  const double w = 2 * kPi * f0 / fs, c = std::cos(w), al = std::sin(w) / (2 * Q);
  q.set((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
}
void high_pass(Biquad& q, double fs, double f0, double Q) {
  const double w = 2 * kPi * f0 / fs, c = std::cos(w), al = std::sin(w) / (2 * Q);
  q.set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
}

float level_gain(float k) { return k * k * 1.5625f; }  // unity at 0.8

inline float soft_clip(float x) {
  const float a = std::fabs(x);
  if (a <= 0.7f) return x;
  const float y = 0.7f + 0.3f * std::tanh((a - 0.7f) / 0.3f);
  return x < 0 ? -y : y;
}

// 4-point Hermite interpolation of a stereo frame; silence outside the track.
inline void read_frame(const float* pcm, std::int64_t frames, double pos, float& l, float& r) {
  const std::int64_t i = static_cast<std::int64_t>(std::floor(pos));
  if (i < -1 || i >= frames) {
    l = r = 0;
    return;
  }
  const float t = static_cast<float>(pos - static_cast<double>(i));
  float out[2];
  for (int c = 0; c < 2; ++c) {
    const auto at = [&](std::int64_t k) { return (k < 0 || k >= frames) ? 0.0f : pcm[k * 2 + c]; };
    const float xm1 = at(i - 1), x0 = at(i), x1 = at(i + 1), x2 = at(i + 2);
    const float c1 = 0.5f * (x1 - xm1);
    const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
    const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
    out[c] = ((c3 * t + c2) * t + c1) * t + x0;
  }
  l = out[0];
  r = out[1];
}

// On iOS the shell owns the audio session (category, activation, routing); the engine must
// leave it alone, or the system's default play-and-record session is forced on the app.
ma_result init_context(ma_context* ctx, bool null_backend = false) {
  ma_context_config config = ma_context_config_init();
  if (null_backend) {
    const ma_backend only_null[] = {ma_backend_null};
    return ma_context_init(only_null, 1, &config, ctx);
  }
#if defined(__APPLE__) && TARGET_OS_IPHONE
  config.coreaudio.sessionCategory = ma_ios_session_category_none;
  config.coreaudio.noAudioSessionActivate = MA_TRUE;
  config.coreaudio.noAudioSessionDeactivate = MA_TRUE;
#endif
  return ma_context_init(nullptr, 0, &config, ctx);
}

void probe_callback(ma_device*, void*, const void*, ma_uint32) {}

// True if the output the engine would pick for `hint` can be opened right now (opened and closed, never started).
bool real_output_opens(const std::string& hint_in) {
  ma_context ctx;
  if (init_context(&ctx) != MA_SUCCESS) return false;
  ma_device_info* infos = nullptr;
  ma_uint32 count = 0;
  ma_context_get_devices(&ctx, &infos, &count, nullptr, nullptr);
  const ma_device_id* id = nullptr;
  std::string hint = hint_in;
  std::transform(hint.begin(), hint.end(), hint.begin(), [](unsigned char c) { return std::tolower(c); });
  if (!hint.empty()) {
    for (ma_uint32 i = 0; i < count && !id; ++i) {
      std::string n = infos[i].name;
      std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return std::tolower(c); });
      if (n.find(hint) != std::string::npos) id = &infos[i].id;
    }
  }
  ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
  cfg.playback.pDeviceID = id;
  cfg.playback.format = ma_format_f32;
  cfg.playback.channels = 2;
  cfg.dataCallback = &probe_callback;
  ma_device dev;
  const bool ok = ma_device_init(&ctx, &cfg, &dev) == MA_SUCCESS;
  if (ok) ma_device_uninit(&dev);
  ma_context_uninit(&ctx);
  return ok;
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
  return s;
}

// Single-writer snapshot the UI can read without blocking the audio thread.
template <class T>
class Snapshot {
 public:
  void write(const T& v) {
    seq_.fetch_add(1, std::memory_order_acq_rel);
    std::memcpy(&value_, &v, sizeof(T));
    seq_.fetch_add(1, std::memory_order_release);
  }
  T read() const {
    T out;
    for (;;) {
      const std::uint32_t a = seq_.load(std::memory_order_acquire);
      std::memcpy(&out, &value_, sizeof(T));
      const std::uint32_t b = seq_.load(std::memory_order_acquire);
      if (a == b && (a & 1u) == 0) return out;
    }
  }

 private:
  std::atomic<std::uint32_t> seq_{0};
  T value_{};
};

struct Deck {
  LoadedTrack* trk = nullptr;
  double pos = 0;
  bool playing = false;
  bool preview = false;       // playing only while a cue / hot cue button is held
  double preview_return = 0;
  int preview_slot = -1;      // -1 = main cue
  float tempo_fader = 0;      // -1..1
  float tempo_range = 0.06f;
  bool sync = false;
  mutable double sync_hold = 0;  // the tempo last followed; kept while there is no deck to follow (0 = none)
  std::uint64_t air = 0;      // order in which the decks went on air (0 = not playing); leads between synced decks
  bool touching = false;
  double scratch_target = 0;
  double speed = 0;
  double bend = 0;            // accumulated side-wheel motion, in revolutions
  double cue = 0;
  double hot[kHotCues];
  double hot_end[kHotCues];
  bool loop_active = false;
  double loop_in = -1, loop_out = -1;
  float amp = 0;
  double tempo_mult = 1;      // last effective tempo multiplier
  double bpm_now = 0;

  struct KnobRamp {  // Op::MixRamp: a knob moving to a target; advanced once per chunk
    bool on = false;
    mixer::RampShape shape = mixer::RampShape::Linear;
    float from = 0, to = 0;
    double done = 0, total = 1;  // frames
  };
  KnobRamp ramps[static_cast<int>(mixer::RampField::Count)];
  float trim = 0.5f, eq_high = 0.5f, eq_mid = 0.5f, eq_low = 0.5f, filter = 0.5f, fader = 1.0f;
  bool pfl = false;
  float s_trim = 0.5f, s_high = 0.5f, s_mid = 0.5f, s_low = 0.5f, s_filter = 0.5f;
  float c_filter = -1;  // value the filter coefficients were built for
  Biquad q_filter;
  // The three-band EQ. Normally one set (eq[0]). When a mixer setting that shapes it changes (kill / boost depth, crossovers),
  // a second set with the new coefficients (and the old one's filter memory) fades in over kEqFade seconds while the old
  // ones fade out, so the output never steps. Up to three sets can overlap while a slider is dragged; a further change waits
  // for the fade in progress to finish, then the latest values are taken.
  struct EqSet {
    Biquad low, mid, high;
    float c_low = -1, c_mid = -1, c_high = -1;  // knob values the coefficients were built for
    mixer::Settings st;                         // the settings they were built with
  };
  static constexpr int kEqSets = 3;
  EqSet eq[kEqSets];
  int eq_n = 1;                        // sets in use (eq[eq_n - 1] is the newest, fading in)
  float eq_base[kEqSets] = {1, 0, 0};  // weight of each older set when the newest started to fade (sum 1)
  int eq_ramp = 0;                     // frames of fade done
  float g_trim_prev = 1, g_master_prev = 0, g_cue_prev = 0, g_tail_prev = -1;
  // After a mixer setting that changes a gain (fader / crossfader / trim law or range) changes, the trim and the channel's
  // master gain follow their targets through a two-stage smoother for kGainTrans seconds instead of the plain per-block ramp.
  struct GainSm { float y1 = 0, y2 = 0; bool run = false; };
  GainSm sm_trim, sm_master, sm_tail;
  int gs_left = 0;      // frames of smoothing still to do
  bool gs_on = false;   // smoothing applies to the chunk being processed
  float peak = 0;

  // key lock, quantise, slip, reverse, auto-gain, colour effect
  bool keylock = false, quantize = false, slip = false, slip_on = false, reverse = false;
  float key_shift = 0;
  // key sync
  int key_index = -1;         // analysed key of the loaded track
  bool ks_follow = false, ks_fine = false, ks_forced_kl = false;
  bool cue_only = false;  // Op::CueOnly: nothing of this deck reaches the master
  int ks_mode = 0, ks_cand = -1, ks_target = -1, ks_result = 0;
  float ks_limit = 2.0f;
  double slip_pos = 0;
  int hold_slot = -1;         // hot cue held while playing (slip excursion)
  // metronome: a click on each grid beat while the deck plays forward
  bool metro = false, m_valid = false;
  double m_next = 0, m_beat = 0, m_last = 0;  // frame / number of the next beat to click, playhead at the last step
  int click_n = -1;           // samples of the running click, -1 = none
  bool click_acc = false;     // the running click is a bar's first beat
  std::uint32_t meta_rev = 0;
  float autogain_db = 0, s_auto = 1.0f;
  int color = 0;
  double pos_prev = 0;        // play position at the end of the previous block (jump detection)
  double xf_pos = 0;          // old read position while crossfading across a jump
  int xf_left = 0;
  float kl_w = 0;             // 0..1 blend between varispeed and the time-stretcher
  bool st_live = false;
  bool kl_hot = false;        // key lock engaged (hysteresis)
  Stretcher st;

  // stems: the four-stem audio of the loaded track and the per-stem mixer state
  StemSet* stems = nullptr;   // owned by the audio thread; retired through Impl::stem_garbage
  bool stems_on = true;       // play the stems (blend target)
  bool stems_drop = false;    // detach once the blend is back at the original mix
  bool st_mute[kStems] = {}, st_solo[kStems] = {}, st_iso[kStems] = {};
  float st_level[kStems] = {1, 1, 1, 1};
  float st_g[kStems] = {};    // gain actually applied (ramped)
  float st_sep[kStems] = {};  // 0..1: share of the stem that runs through its own stretcher and effect chain
  float st_wmix = 0;          // 0 = original mix .. 1 = stems
  float st_meter[kStems] = {};
  bool stk_live[kStems] = {};
  Stretcher stk[kStems];      // one per stem for the stems that have an effect chain running

  Deck() {
    for (int i = 0; i < kHotCues; ++i) hot[i] = hot_end[i] = -1;
  }
};

constexpr int kSchedCap = 1024;    // live scheduled entries owned by the audio thread
constexpr int kSchedPool = 2048;   // payloads in flight between schedule() and the audio thread
constexpr std::uint64_t kLiveMask = 4095;

// Handed from schedule() to the audio thread through a preallocated pool slot.
struct SchedPayload {
  Command cmd;
  Schedule when;
  std::uint64_t id = 0;
};

struct SchedEntry {
  Command cmd;
  std::uint64_t id = 0;
  std::uint64_t at = 0;      // clock frame (clock entries)
  double frame = 0;          // track frame (deck entries)
  std::uint8_t deck = 0;     // trigger deck (deck entries)
  bool is_deck = false, armed = false, fire_if_passed = false, flagged = false, alive = false;
};

struct ClockSnap {
  double offset = 0;         // steady-clock seconds at which frame 0 would have been rendered
  std::uint32_t valid = 0;
};

}  // namespace

struct Engine::Impl {
  ma_context ctx{};
  bool ctx_ok = false;
  ma_device dev{};
  bool dev_ok = false;
  std::string dev_name;
  bool fallback = false;  // running on miniaudio's null device because no real output could be opened
  std::atomic<std::int64_t> last_callback{0};  // mono_ns() of the last time the output asked for sound
  std::atomic<bool> test_stalled{false};
  std::atomic<bool> out_stopped{false};  // the device stopped by itself (unplugged): running() is false until reopened

  std::uint32_t sr = 44100;
  int channels = 2;
  int master_ch = 0;
  int phones_ch = -1;

  SpscRing<Command, 1024> commands;
  std::mutex send_mutex;
  SpscRing<EngineEvent, 2048> events;
  SpscRing<LoadedTrack*, 64> garbage;
  SpscRing<StemSet*, 32> stem_garbage;
  std::atomic<int> stem_state[kMaxDecks] = {};  // 0 none, 1 loading, 3 failed (2 = attached is read from the deck)
  float sbuf[kStems][kChunk * 2];               // stems that run through their own chain, this chunk
  bool sbuf_on[kStems] = {};
  struct StemJob {
    int deck = 0;
    std::int64_t track_id = 0;
    std::string path;
  };
  std::mutex stem_mx;
  std::condition_variable stem_cv;
  std::deque<StemJob> stem_jobs;
  std::thread stem_thread;
  bool stem_quit = false;

  Deck decks[kMaxDecks];
  std::uint64_t air_last = 0;
  mixer::Settings mix;
  float crossfader = 0.5f, head_mix = 0.5f, head_level = 0.8f, master_level = 0.8f;
  float g_master_prev = 1, g_head_prev = 1, s_head_mix = 0.5f;
  float metro_level = 0.5f;
  float click_bus[kChunk * 2];  // metronome clicks of this chunk (headphone bus only)
  // pre-listen player
  struct Preview {
    LoadedTrack* trk = nullptr;
    double pos = 0;
    bool playing = false, master = false, drop = false;
    float level = 0.7f, amp = 0;
    LoadedTrack* old = nullptr;  // the preview just replaced, fading out under the new one
    double old_pos = 0;
    float old_amp = 0;
  } pv;
  float prev_bus[kChunk * 2];  // the preview of this chunk, level applied
  Snapshot<PreviewView> preview_view;
  float peak_l = 0, peak_r = 0;

  Snapshot<DeckView> deck_views[kMaxDecks];
  Snapshot<MixerView> mixer_view;

  // effects, sampler, taps
  FxBus fxb[kMaxDecks];              // colour unit + beat clock of each channel
  FxChainRT chains[kFxTargetCount];  // effect chains (audio thread); channels 0..3, master, mic, sampler, stem buses
  FxGarbageRing fx_garbage;          // units and chain states retired by the audio thread
  Snapshot<FxChainInfo> chain_views[kFxTargetCount];
  // Control-side description of every chain (never touched by the audio thread). Edits are made here, turned into a
  // prepared FxChainState and handed over with Op::FxChainSwap. The FxUnit pointers are identities only.
  struct ModelUnit {
    FxUnitInfo info;
    FxUnit* ptr = nullptr;
  };
  struct ChainModel {
    int count = 0;
    ModelUnit unit[kFxChainMax];
    int next_id = 1;
    std::uint32_t rev = 0;
    bool exists = false, bypass = false;
    float wet = 1.0f;
  };
  std::mutex chain_mx;
  ChainModel models[kFxTargetCount];
  double master_bpm_manual = 0, master_bpm = 0;
  double master_clock = 0;

  struct SamplerSlot {
    LoadedSample* s = nullptr;
    bool playing = false, loop = false, sync = false;
    double pos = 0;
    float env = 0, tgt = 0, vel = 1, gain = 0.8f;
    double tail_pos = 0;
    int tail_left = 0;
    float tail_gain = 0;
    // slicing and scratch (protocol 8)
    int slices = 0;                  // 0, 8, 16
    std::uint8_t slice = 0xFF;       // last slice triggered
    double seg_to = 0;               // end frame of the slice being played (0 = the whole sample)
    bool scratch = false;
    double scr_pending = 0;          // sample frames to travel during the next block
    float scr_gain = 0;
  };
  SamplerSlot sampler_slots[kSamplerSlots];
  // step sequencer (audio thread)
  struct StepSeq {
    SeqPatternData pat[kSeqPatterns];
    int cur = 0, queued = -1;
    bool run = false, rec = false, need_sync = false, prev_locked = false, locked = false;
    double bpm_set = 0, phase = 0;   // phase: sequencer position in steps at the end of the last block
    float swing = 0;
    std::int64_t last_idx = -1;
    int step = -1;
    std::uint32_t rev = 1;
    bool dirty = true;
  } seq;
  struct SeqEvent { int frame; int slot; float vel; int slice; };
  SeqEvent seq_ev[160];
  int seq_nev = 0;
  SpscRing<SeqPatternData*, 64> seq_garbage;
  Snapshot<StepSeqView> seq_view;
  float sampler_level = 0.8f;
  SpscRing<LoadedSample*, 64> sample_garbage;
  Snapshot<SamplerView> sampler_views[kSamplerSlots];

  Recorder rec;
  bool rec_pre = false, rec_mic = true;
  FrameRing stream;
  std::atomic<bool> stream_on{false};
  bool stream_pre = false, stream_mic = true;

  // ---- microphone ----------------------------------------------------------------------
  MicChannel mic;
  MicClock mic_in;
  std::atomic<bool> mic_open{false};      // input feeding the channel (device or offline feed)
  std::atomic<bool> mic_in_use{false};    // the output thread is inside mic_in.pull (a closer waits for it)
  std::atomic<bool> in_lost_pub{false};
  std::atomic<std::uint32_t> in_rate_pub{0};
  std::mutex name_mutex;
  std::string in_name_pub;
  const float* inject_in = nullptr;       // offline: this chunk's microphone frames (render_with_input)
  bool inject_seen = false;
  float mic_mon_prev = 0;
  mutable std::mutex input_mutex;         // non-real-time: open / close / status
  ma_context cap_ctx{};
  ma_device cap_dev{};
  bool cap_ctx_ok = false, cap_dev_ok = false, cap_offline = false;
  InputConfig in_cfg;
  bool in_wanted = false, in_lost = false;
  std::string in_name;
  int cap_channels = 1, cap_first = 0;
  bool cap_stereo = false;
  std::atomic<std::uint64_t> cap_pushes{0};
  std::atomic<bool> cap_stopped{false};
  std::uint64_t seen_pushes = 0;
  std::chrono::steady_clock::time_point seen_at{}, retry_at{};
  std::atomic<std::uint64_t> stream_dropped{0};
  FrameRing input_tap;                    // raw capture frames for Engine::input_tap_read (allocated by the first enable)
  std::atomic<bool> input_tap_on{false};
  std::atomic<std::uint64_t> input_tap_lost{0};

  // ---- engine clock and scheduled commands ---------------------------------------
  std::uint64_t clock = 0;                       // audio thread: frames rendered before the current chunk
  std::atomic<std::uint64_t> clock_pub{0};
  bool timing_on = false;                        // device mode: record callback timing
  CallbackMonitor monitor;                       // device callback health (EngineHealth)
  const std::chrono::steady_clock::time_point born = std::chrono::steady_clock::now();
  std::atomic<std::uint32_t> test_slow_us{0}, test_slow_every{0};  // tests: provoke slow callbacks
  std::uint32_t test_slow_n = 0;                 // audio thread
  double off_est = 0;
  bool off_init = false;
  Snapshot<ClockSnap> clock_snap;

  std::vector<SchedPayload> sched_pool = std::vector<SchedPayload>(kSchedPool);
  std::vector<std::uint32_t> sched_free_slots;   // non-real-time side (guarded by send_mutex)
  SpscRing<std::uint32_t, 4096> sched_free;      // audio -> non-real-time: slots to reuse
  std::uint64_t sched_next_id = 0;
  std::atomic<std::uint64_t> sched_live[kLiveMask + 1];
  std::atomic<std::int64_t> sched_pending{0};

  SchedEntry slab[kSchedCap];
  std::uint16_t slab_free[kSchedCap];
  int slab_free_n = 0;
  std::uint16_t clock_order[kSchedCap];          // slab indices sorted by (at, id)
  int n_clock = 0;
  std::uint16_t deck_list[kSchedCap];
  int n_deck = 0;
  int deck_cnt[kMaxDecks] = {};
  int n_flagged = 0;

  Impl() {
    sched_free_slots.reserve(kSchedPool);
    for (int i = kSchedPool - 1; i >= 0; --i) sched_free_slots.push_back(static_cast<std::uint32_t>(i));
    for (int i = 0; i < kSchedCap; ++i) slab_free[slab_free_n++] = static_cast<std::uint16_t>(kSchedCap - 1 - i);
    for (auto& l : sched_live) l.store(0, std::memory_order_relaxed);
  }

  void prepare_audio() {
    for (Deck& d : decks) {
      d.st.prepare(sr);
      for (Stretcher& k : d.stk) k.prepare(sr);
    }
    for (FxBus& b : fxb) b.prepare(sr);
    for (int t = 0; t < kFxTargetCount; ++t) {
      std::vector<FxUnit*> units;
      std::vector<FxChainState*> states;
      chains[t].collect(units, states);
      for (FxUnit* u : units) fx_unit_prepare(*u, sr);
    }
    mic.prepare(sr);
    if (mic_in.ready()) mic_in.set_out_rate(sr);
    std::size_t cap = 1;
    while (cap < static_cast<std::size_t>(sr) * 3) cap <<= 1;
    if (stream.capacity() != cap) stream.init(cap);
    for (Deck& d : decks) {
      d.c_filter = -1;
      for (Deck::EqSet& q : d.eq) q.c_low = q.c_mid = q.c_high = -1;
    }
  }

  // ---- helpers (audio thread) ----------------------------------------------------
  const GridSection* section_at(const Deck& d) const {
    if (!d.trk || d.trk->grid.empty()) return nullptr;
    const auto& g = d.trk->grid;
    auto it = std::upper_bound(g.begin(), g.end(), d.pos,
                               [](double p, const GridSection& s) { return p < s.first_beat_frame; });
    return it == g.begin() ? &g.front() : &*(it - 1);
  }
  double bpm_at(const Deck& d) const {
    if (const GridSection* s = section_at(d)) return s->bpm;
    return d.trk ? d.trk->bpm : 0;
  }
  // Frames per beat in the track's own sample rate (120 BPM when unknown).
  double beat_frames(const Deck& d) const {
    const double bpm = bpm_at(d);
    return 60.0 / (bpm > 0 ? bpm : 120.0) * (d.trk ? d.trk->audio->sample_rate : 44100.0);
  }
  double beat_phase(const Deck& d) const {
    const GridSection* s = section_at(d);
    if (!s || s->bpm <= 0) return -1;
    const double beats = (d.pos - s->first_beat_frame) / beat_frames(d);
    return beats - std::floor(beats);
  }
  const GridSection* section_for(const Deck& d, double p) const {
    if (!d.trk || d.trk->grid.empty()) return nullptr;
    const auto& g = d.trk->grid;
    auto it = std::upper_bound(g.begin(), g.end(), p, [](double x, const GridSection& s) { return x < s.first_beat_frame; });
    return it == g.begin() ? &g.front() : &*(it - 1);
  }
  // Nearest beat of the loaded grid (the position itself without a grid).
  double snap_beat(const Deck& d, double p) const {
    const GridSection* s = section_for(d, p);
    if (!s || s->bpm <= 0) return p;
    const double bf = 60.0 / s->bpm * d.trk->audio->sample_rate;
    double q = s->first_beat_frame + std::round((p - s->first_beat_frame) / bf) * bf;
    const auto& g = d.trk->grid;
    for (const GridSection& n : g)
      if (n.first_beat_frame > s->first_beat_frame && q > n.first_beat_frame) { q = n.first_beat_frame; break; }
    return std::clamp(q, 0.0, static_cast<double>(d.trk->audio->frames));
  }

  // ---- metronome (audio thread) ----
  // Frame of grid beat number `beat` (beat 0 = first grid beat) and whether it opens a bar.
  bool metro_beat_frame(const Deck& d, double beat, double& frame, bool& accent) const {
    Grid g;
    if (!d.trk || !make_grid(*d.trk, g)) return false;
    frame = grid_beat_to_frame(g, beat);
    accent = grid_bar_beat(g, beat) == 1;
    return true;
  }
  void metro_sync(Deck& d) {  // next beat at or after the playhead
    Grid g;
    d.m_valid = false;
    if (!d.trk || !make_grid(*d.trk, g)) return;
    d.m_beat = std::ceil(grid_frame_to_beat(g, d.pos) - 1e-9);
    bool acc;
    d.m_valid = metro_beat_frame(d, d.m_beat, d.m_next, acc);
    d.m_last = d.pos;
  }
  // Called before each output sample of a deck; starts the click on the first sample whose playhead is on or past a beat.
  void metro_step(Deck& d, int i) {
    if (!d.metro) return;
    if (!(d.playing && !d.touching && d.speed > 0.01)) { d.m_valid = false; return; }
    if (!d.m_valid || d.pos < d.m_last - 0.5) metro_sync(d);
    d.m_last = d.pos;
    if (d.m_valid && d.pos >= d.m_next) {
      const bool fresh = d.pos - d.m_next < beat_frames(d) * 0.5;  // a jump past several beats is not a beat
      bool acc = false;
      double dummy;
      metro_beat_frame(d, d.m_beat, dummy, acc);
      if (fresh) {
        d.click_n = 0;
        d.click_acc = acc;
      }
      d.m_beat += 1;
      if (!metro_beat_frame(d, d.m_beat, d.m_next, acc)) d.m_valid = false;
      else if (d.pos >= d.m_next) metro_sync(d);
    }
    if (d.click_n >= 0) {
      const double t = static_cast<double>(d.click_n) / sr;
      const double f = d.click_acc ? 1600.0 : 1000.0;
      const float v = static_cast<float>(std::sin(6.283185307179586 * f * t) * std::exp(-t * 180.0) * (d.click_acc ? 0.9 : 0.6));
      click_bus[i * 2] += v;
      click_bus[i * 2 + 1] += v;
      if (++d.click_n > static_cast<int>(sr * 0.05)) d.click_n = -1;
    }
  }

  double own_tempo(const Deck& d) const { return 1.0 + static_cast<double>(d.tempo_fader) * d.tempo_range; }

  // Between two synced decks the one that has been on air longer leads (a tie, or both stopped: the lower index), so
  // starting a freshly loaded deck never moves the tempo of the one already playing.
  bool leads(int a, int b) const {
    const std::uint64_t ra = decks[a].air ? decks[a].air : UINT64_MAX, rb = decks[b].air ? decks[b].air : UINT64_MAX;
    return ra < rb || (ra == rb && a < b);
  }
  // The deck a synced deck follows, or -1.
  int sync_master(int di) const {
    int best = -1;
    for (int pass = 0; pass < 2 && best < 0; ++pass) {
      for (int k = 0; k < kMaxDecks; ++k) {
        const int o = k == 0 ? (di ^ 1) : (k - 1 >= (di ^ 1) ? k : k - 1);
        if (o == di || o < 0 || o >= kMaxDecks) continue;
        const Deck& od = decks[o];
        if (!od.trk || bpm_at(od) <= 0) continue;
        if (od.sync && !leads(o, di)) continue;   // two synced decks: see leads()
        if (pass == 0 && !od.playing) continue;   // prefer a playing deck
        // a deck that is on air never takes its tempo from a stopped one: loading a track there would change it
        if (pass == 1 && decks[di].playing) continue;
        best = o;
        break;
      }
    }
    return best;
  }
  // ---- key sync (audio thread) ----
  // Semitones a deck sounds above its analysed key: the shift while key-locked, else what its tempo does to the pitch.
  double deck_pitch(const Deck& d, int di) const {
    return d.keylock ? static_cast<double>(d.key_shift) : keymath::tempo_to_semitones(effective_tempo(d, di));
  }
  int key_ref_deck(int di) const {
    const int o = sync_master(di);
    if (o >= 0) return o;
    int best = -1;
    for (int k = 0; k < kMaxDecks; ++k)
      if (k != di && decks[k].trk && (best < 0 || (decks[k].playing && !decks[best].playing))) best = k;
    return best;
  }
  void key_sync_eval(Deck& d, int di, bool one_shot) {
    using namespace keymath;
    SyncParams p;
    p.own_key = d.trk ? d.key_index : -1;
    p.mode = d.ks_mode ? SyncMode::Compatible : SyncMode::Match;
    p.fine = d.ks_fine;
    p.limit = d.ks_limit;
    p.prefer = one_shot ? -1 : d.ks_cand;
    const int o = d.trk ? key_ref_deck(di) : -1;
    if (o >= 0) {
      const Deck& od = decks[o];
      if (!one_shot && od.ks_follow && di < o) {  // two decks following each other: the lower one leads, the other follows it
        d.ks_result = static_cast<int>(SyncResult::Leader);
        return;
      }
      p.ref_key = od.key_index;
      p.ref_pitch = deck_pitch(od, o);
    }
    p.own_pitch = 0;  // key sync always runs key-locked, so the own tempo does not move the pitch
    const SyncSolution s = solve_sync(p);
    d.ks_result = static_cast<int>(s.result);
    if (s.result != SyncResult::Ok) return;
    if (!one_shot && d.keylock && d.ks_cand >= 0 && hold_current(d.key_shift, s, d.ks_fine)) {
      d.ks_target = s.target_key;
      return;
    }
    if (!d.keylock) {
      d.keylock = true;
      d.ks_forced_kl = true;
    }
    d.key_shift = static_cast<float>(s.shift);
    d.ks_cand = s.candidate;
    d.ks_target = s.target_key;
  }
  double effective_tempo(const Deck& d, int di) const {
    const double mine = bpm_at(d);
    if (d.sync && mine > 0) {
      const int o = sync_master(di);
      // A synced leader sounds at what it follows or holds, not at its own fader. leads() is a strict order: no cycles.
      if (o >= 0) return d.sync_hold = bpm_at(decks[o]) * (decks[o].sync ? effective_tempo(decks[o], o) : own_tempo(decks[o])) / mine;
      if (d.playing && d.sync_hold > 0) return d.sync_hold;  // the other deck stopped: hold the tempo
    }
    return own_tempo(d);
  }
  void phase_align(Deck& d, int di) {
    const int o = sync_master(di);
    if (o < 0 || !d.playing || !decks[o].playing) return;
    const double mine = beat_phase(d), theirs = beat_phase(decks[o]);
    if (mine < 0 || theirs < 0) return;
    double delta = theirs - mine;
    if (delta > 0.5) delta -= 1.0;
    if (delta < -0.5) delta += 1.0;
    d.pos = std::max(0.0, d.pos + delta * beat_frames(d));
  }
  void emit(EventType t, int di, int slot, double frame) {
    EngineEvent e;
    e.type = t;
    e.deck = static_cast<std::uint8_t>(di);
    e.slot = slot;
    e.frame = frame;
    e.track_id = decks[di].trk ? decks[di].trk->track_id : 0;
    events.push(e);
  }
  double clamp_pos(const Deck& d, double p) const {
    return std::clamp(p, 0.0, d.trk ? static_cast<double>(d.trk->audio->frames) : 0.0);
  }
  void end_preview(Deck& d) {
    if (!d.preview) return;
    d.playing = false;
    d.pos = d.preview_return;
    d.speed = 0;  // stop dead on the cue point instead of gliding past it
    d.preview = false;
    d.preview_slot = -1;
  }

  // ---- stems (audio thread) ----
  void stems_reset(Deck& d, int di) {
    if (d.stems) stem_garbage.push(d.stems);
    d.stems = nullptr;
    d.stems_on = true;
    d.stems_drop = false;
    d.st_wmix = 0;
    for (int s = 0; s < kStems; ++s) {
      d.st_mute[s] = d.st_solo[s] = d.st_iso[s] = false;
      d.st_level[s] = 1;
      d.st_g[s] = 1;
      d.st_sep[s] = 0;
      d.st_meter[s] = 0;
      d.stk_live[s] = false;
    }
    stem_state[di].store(0, std::memory_order_relaxed);
  }
  static void stem_targets(const Deck& d, float* tg) {
    bool any = false;
    for (int s = 0; s < kStems; ++s) any = any || d.st_solo[s] || d.st_iso[s];
    for (int s = 0; s < kStems; ++s) tg[s] = (any ? (d.st_solo[s] || d.st_iso[s]) : !d.st_mute[s]) ? d.st_level[s] : 0.0f;
  }
  static bool stem_flag(bool cur, float f) { return f < 0 ? !cur : f > 0.5f; }
  void apply_stem(const Command& c) {
    if (c.deck >= kMaxDecks) {
      if (c.op == Op::StemAttach && c.stems) stem_garbage.push(c.stems);
      return;
    }
    Deck& d = decks[c.deck];
    switch (c.op) {
      case Op::StemParam: {
        const int s = (c.i >> 8) & 0xFF, field = c.i & 0xFF;
        if (s >= kStems) return;
        switch (static_cast<StemField>(field)) {
          case StemField::Mute: d.st_mute[s] = stem_flag(d.st_mute[s], c.f); break;
          case StemField::Solo: d.st_solo[s] = stem_flag(d.st_solo[s], c.f); break;
          case StemField::Isolate: d.st_iso[s] = stem_flag(d.st_iso[s], c.f); break;
          case StemField::Level: d.st_level[s] = std::clamp(c.f, 0.0f, kStemMaxLevel); break;
          default: break;
        }
        return;
      }
      case Op::StemEnable:
        if (!d.stems) return;
        d.stems_on = c.i < 0 ? !d.stems_on : c.i != 0;
        d.stems_drop = false;
        return;
      case Op::StemPreset: {
        for (int s = 0; s < kStems; ++s) d.st_solo[s] = d.st_iso[s] = d.st_mute[s] = false;
        switch (static_cast<StemPresetId>(c.i)) {
          case StemPresetId::Reset: for (float& l : d.st_level) l = 1; break;
          case StemPresetId::Acapella: d.st_solo[0] = true; break;
          case StemPresetId::Instrumental: d.st_mute[0] = true; break;
          case StemPresetId::DrumsOnly: d.st_solo[1] = true; break;
          case StemPresetId::NoDrums: d.st_mute[1] = true; break;
          default: break;
        }
        return;
      }
      case Op::StemDetach:
        if (d.stems) {
          d.stems_on = false;
          d.stems_drop = true;
        }
        stem_state[c.deck].store(0, std::memory_order_relaxed);
        return;
      case Op::StemAttach: {
        StemSet* ns = c.stems;
        if (!ns) return;
        const bool ok = d.trk && (ns->track_id == 0 || d.trk->track_id == ns->track_id) &&
                        static_cast<std::uint32_t>(ns->rate) == d.trk->audio->sample_rate &&
                        std::llabs(ns->frames - static_cast<std::int64_t>(d.trk->audio->frames)) <= 2048;
        if (!ok) {
          stem_garbage.push(ns);
          return;
        }
        if (d.stems) stem_garbage.push(d.stems);
        d.stems = ns;
        d.stems_on = true;
        d.stems_drop = false;
        d.st_wmix = 0;
        float tg[kStems];
        stem_targets(d, tg);
        for (int s = 0; s < kStems; ++s) {
          d.st_g[s] = tg[s];
          d.st_sep[s] = 0;
          d.stk_live[s] = false;
        }
        return;
      }
      default: return;
    }
  }

  static float* knob_of(Deck& d, mixer::RampField f) {
    switch (f) {
      case mixer::RampField::EqLow: return &d.eq_low;
      case mixer::RampField::EqMid: return &d.eq_mid;
      case mixer::RampField::EqHigh: return &d.eq_high;
      case mixer::RampField::Trim: return &d.trim;
      case mixer::RampField::Filter: return &d.filter;
      default: return &d.fader;
    }
  }
  // Moves the knobs that are ramping to where the ramp is at the END of this chunk (n frames); the per-chunk smoothing
  // and gain interpolation downstream carry the value on from where the previous chunk left it.
  void advance_ramps(int n) {
    for (Deck& d : decks)
      for (int f = 0; f < static_cast<int>(mixer::RampField::Count); ++f) {
        Deck::KnobRamp& r = d.ramps[f];
        if (!r.on) continue;
        r.done += n;
        *knob_of(d, static_cast<mixer::RampField>(f)) = mixer::ramp_value(mix, static_cast<mixer::RampField>(f), r.shape, r.from, r.to, r.done / r.total);
        if (r.done >= r.total) r.on = false;
      }
  }

  void apply_core(const Command& c) {
    if (c.op == Op::MixerSetting) {
      if (c.i < 0 || c.i >= static_cast<int>(mixer::MixerField::Count)) return;
      const mixer::Settings before = mix;
      mixer::set_field(mix, static_cast<mixer::MixerField>(c.i), c.f);
      if (before.fader_law != mix.fader_law || before.fader_range_db != mix.fader_range_db || before.crossfader_law != mix.crossfader_law ||
          before.crossfader_cut_in != mix.crossfader_cut_in || before.trim_max_db != mix.trim_max_db || before.trim_cut_db != mix.trim_cut_db)
        for (Deck& dk : decks) dk.gs_left = std::max(1, static_cast<int>(kGainTrans * sr));
      // the EQ follows through a crossfade of filter sets (Deck::eq), started in process_channel
      return;
    }
    if (c.op == Op::Crossfader) { crossfader = std::clamp(c.f, 0.0f, 1.0f); return; }
    if (c.op == Op::HeadMix) { head_mix = std::clamp(c.f, 0.0f, 1.0f); return; }
    if (c.op == Op::HeadLevel) { head_level = std::clamp(c.f, 0.0f, 1.0f); return; }
    if (c.op == Op::MasterLevel) { master_level = std::clamp(c.f, 0.0f, 1.0f); return; }
    if (c.deck >= kMaxDecks) {
      if (c.op == Op::Load && c.track) garbage.push(c.track);
      return;
    }
    const int di = c.deck;
    Deck& d = decks[di];
    const float k = std::clamp(c.f, 0.0f, 1.0f);

    switch (c.op) {
      case Op::Load: {
        if (d.trk) garbage.push(d.trk);  // freed later, off the audio thread
        stems_reset(d, di);
        d.trk = c.track;
        d.sync_hold = 0;
        d.air = 0;
        d.key_index = c.track ? c.track->key_index : -1;
        d.ks_cand = d.ks_target = -1;
        d.ks_result = 0;
        d.playing = d.preview = d.touching = d.loop_active = false;
        d.loop_in = d.loop_out = -1;
        d.speed = 0;
        d.bend = 0;
        d.amp = 0;
        d.slip_on = d.reverse = false;
        d.hold_slot = -1;
        d.xf_left = 0;
        d.kl_w = 0;
        d.st_live = false;
        if (d.trk) {
          d.cue = d.pos = clamp_pos(d, d.trk->cue_point);
          d.pos_prev = d.pos;
          for (int i = 0; i < kHotCues; ++i) {
            d.hot[i] = d.trk->hot_cue[i];
            d.hot_end[i] = d.trk->hot_loop_end[i];
          }
        }
        return;
      }
      case Op::Trim: d.trim = k; d.ramps[static_cast<int>(mixer::RampField::Trim)].on = false; return;
      case Op::EqHigh: d.eq_high = k; d.ramps[static_cast<int>(mixer::RampField::EqHigh)].on = false; return;
      case Op::EqMid: d.eq_mid = k; d.ramps[static_cast<int>(mixer::RampField::EqMid)].on = false; return;
      case Op::EqLow: d.eq_low = k; d.ramps[static_cast<int>(mixer::RampField::EqLow)].on = false; return;
      case Op::Filter: d.filter = k; d.ramps[static_cast<int>(mixer::RampField::Filter)].on = false; return;
      case Op::Fader: d.fader = k; d.ramps[static_cast<int>(mixer::RampField::Fader)].on = false; return;
      case Op::MixRamp: {
        const int f = c.i & 0xFF, sh = (c.i >> 8) & 0xFF;
        if (f < 0 || f >= static_cast<int>(mixer::RampField::Count)) return;
        float* knob = knob_of(d, static_cast<mixer::RampField>(f));
        const float target = std::clamp(c.f, 0.0f, 1.0f);
        Deck::KnobRamp& r = d.ramps[f];
        if (!(c.d > 0)) {
          *knob = target;
          r.on = false;
          return;
        }
        r.on = true;
        r.shape = sh == 1 ? mixer::RampShape::EqualPower : mixer::RampShape::Linear;
        r.from = *knob;
        r.to = target;
        r.done = 0;
        r.total = c.d;
        return;
      }
      case Op::Pfl: d.pfl = c.i < 0 ? !d.pfl : c.i != 0; return;
      case Op::Tempo: d.tempo_fader = std::clamp(c.f, -1.0f, 1.0f); return;
      case Op::TempoRange: d.tempo_range = std::clamp(c.f, 0.0f, 1.0f); return;
      case Op::SyncToggle:
        d.sync = !d.sync;
        d.sync_hold = 0;
        if (d.sync && d.trk) phase_align(d, di);
        return;
      default: break;
    }
    if (!d.trk) return;  // everything below needs a track

    const double tol = d.trk->audio->sample_rate * 0.01;
    switch (c.op) {
      case Op::Eject:
        garbage.push(d.trk);
        stems_reset(d, di);
        d.trk = nullptr;
        d.key_index = -1;
        d.ks_cand = d.ks_target = -1;
        d.ks_result = 0;
        d.playing = d.preview = d.loop_active = false;
        break;
      case Op::PlayToggle:
        if (d.preview) {
          d.preview = false;  // keep playing after the held button is released
          d.preview_slot = -1;
        } else if (d.playing) {
          d.playing = false;
        } else if (d.pos < static_cast<double>(d.trk->audio->frames) - 1) {
          d.playing = true;
          if (d.sync) phase_align(d, di);
        }
        break;
      case Op::CueDown:
        if (d.playing && !d.preview) {
          d.pos = d.cue;
          d.speed = 0;
          d.playing = false;
        } else if (!d.playing) {
          if (std::fabs(d.pos - d.cue) <= tol) {
            d.preview = true;
            d.preview_slot = -1;
            d.preview_return = d.cue;
            d.playing = true;
          } else {
            d.cue = d.pos;
            emit(EventType::CueSet, di, -1, d.cue);
          }
        }
        break;
      case Op::CueUp:
        if (d.preview && d.preview_slot == -1) end_preview(d);
        break;
      case Op::HotCueDown: {
        if (c.i < 0 || c.i >= kHotCues) break;
        if (d.hot[c.i] < 0) {
          const double at = d.quantize ? snap_beat(d, d.pos) : d.pos;
          d.hot[c.i] = at;
          d.hot_end[c.i] = -1;
          emit(EventType::HotCueSet, di, c.i, at);
          break;
        }
        const bool was_playing = d.playing;
        if (!d.playing) {
          d.preview = true;
          d.preview_slot = c.i;
          d.preview_return = d.hot[c.i];
          d.playing = true;
        }
        d.pos = d.quantize ? snap_beat(d, d.hot[c.i]) : d.hot[c.i];
        if (d.slip && was_playing) d.hold_slot = c.i;
        if (d.hot_end[c.i] > d.hot[c.i]) {
          d.loop_in = d.hot[c.i];
          d.loop_out = d.hot_end[c.i];
          d.loop_active = true;
        }
        break;
      }
      case Op::HotCueUp:
        if (d.preview && d.preview_slot == c.i) end_preview(d);
        if (d.hold_slot == c.i) d.hold_slot = -1;
        break;
      case Op::HotCueClear:
        if (c.i >= 0 && c.i < kHotCues && d.hot[c.i] >= 0) {
          d.hot[c.i] = d.hot_end[c.i] = -1;
          emit(EventType::HotCueCleared, di, c.i, 0);
        }
        break;
      case Op::Seek:
        d.pos = clamp_pos(d, c.d);
        if (d.touching) d.scratch_target = d.pos;
        break;
      case Op::JogTouch:
        d.touching = c.i != 0;
        if (d.touching) d.scratch_target = d.pos;
        break;
      case Op::JogTurn:
        if (c.i == 1 && d.touching) {
          d.scratch_target += c.d * kSecondsPerRev * d.trk->audio->sample_rate;
        } else {
          d.bend += c.d;
        }
        break;
      case Op::LoopIn:
        d.loop_in = d.quantize ? snap_beat(d, d.pos) : d.pos;
        d.loop_out = -1;
        d.loop_active = false;
        break;
      case Op::LoopOut: {
        const double at = d.quantize ? snap_beat(d, d.pos) : d.pos;
        if (d.loop_in >= 0 && at > d.loop_in + tol) {
          d.loop_out = at;
          d.loop_active = true;
          d.pos = d.loop_in;
        }
        break;
      }
      case Op::LoopToggle:
      case Op::BeatLoop: {
        const double len = std::clamp(c.f, 1.0f / 32, 32.0f) * beat_frames(d);
        const bool same = d.loop_active && std::fabs((d.loop_out - d.loop_in) - len) < 2.0;
        if (d.loop_active && (c.op == Op::LoopToggle || same)) {
          d.loop_active = false;
          break;
        }
        if (!d.loop_active) d.loop_in = d.quantize ? snap_beat(d, d.pos) : d.pos;
        d.loop_out = d.loop_in + len;
        d.loop_active = true;
        if (d.pos >= d.loop_out) d.pos = d.loop_in;
        break;
      }
      case Op::Reloop:
        if (d.loop_active) {
          d.loop_active = false;
        } else if (d.loop_in >= 0 && d.loop_out > d.loop_in) {
          d.loop_active = true;
          d.pos = d.loop_in;
        }
        break;
      case Op::LoopScale:
        if (d.loop_active && c.f > 0) {
          const double len = std::max((d.loop_out - d.loop_in) * c.f, beat_frames(d) / 32);
          d.loop_out = d.loop_in + len;
          if (d.pos >= d.loop_out) d.pos = d.loop_in + std::fmod(d.pos - d.loop_in, len);
        }
        break;
      case Op::BeatJump:
        d.pos = clamp_pos(d, (d.quantize ? snap_beat(d, d.pos) : d.pos) + c.f * beat_frames(d));
        if (d.touching) d.scratch_target = d.pos;
        break;
      case Op::CueCall: {
        if (d.loop_active) {
          Command s;
          s.op = Op::LoopScale;
          s.deck = c.deck;
          s.f = c.i < 0 ? 0.5f : 2.0f;
          apply_core(s);
          break;
        }
        const auto& m = d.trk->memory_cues;
        if (m.empty()) break;
        double target = -1;
        if (c.i > 0) {
          for (double v : m)
            if (v > d.pos + tol) { target = v; break; }
        } else {
          for (auto it = m.rbegin(); it != m.rend(); ++it)
            if (*it < d.pos - tol) { target = *it; break; }
        }
        if (target < 0) break;
        d.playing = d.preview = false;
        d.speed = 0;
        d.cue = d.pos = target;
        break;
      }
      default: break;
    }
  }

  // ---- appended commands: key lock, quantise, slip, reverse, effects, sampler, recording ----------
  static bool flag(bool cur, int i) { return i < 0 ? !cur : i != 0; }
  bool exc_active(const Deck& d) const { return d.touching || d.loop_active || d.reverse || d.hold_slot >= 0; }
  FxUnit* fx_unit(int target, int slot) {
    if (slot < 0 || slot >= kFxSlots) return nullptr;
    if (target == kFxMaster || (target >= 0 && target < kMaxDecks)) return chains[target].find_legacy(slot);
    return nullptr;
  }
  static EffectKind color_kind(int c) {
    switch (c) {
      case 1: return EffectKind::ColorNoise;
      case 2: return EffectKind::ColorDubEcho;
      case 3: return EffectKind::ColorCrush;
      case 4: return EffectKind::ColorPitch;
      case 5: return EffectKind::ColorSpace;
      case 6: return EffectKind::ColorSweep;
      default: return EffectKind::None;
    }
  }

  bool apply_ext(const Command& c) {
    if (c.op < Op::KeyLock) return false;
    const int di = c.deck;
    Deck* dp = di < kMaxDecks ? &decks[di] : nullptr;
    switch (c.op) {
      case Op::KeyLock:
        if (dp) {
          dp->keylock = flag(dp->keylock, c.i);
          dp->ks_forced_kl = false;
          if (!dp->keylock) dp->ks_follow = false;  // a shift only sounds with key lock
        }
        return true;
      case Op::KeyShift:
        if (dp) {
          dp->key_shift = std::clamp(c.f, -12.0f, 12.0f);
          dp->ks_follow = false;  // a hand on the shift ends following
        }
        return true;
      case Op::TrackKey: if (dp) dp->key_index = keymath::valid(c.i) ? c.i : -1; return true;
      case Op::KeyMatch: if (dp) key_sync_eval(*dp, di, true); return true;
      case Op::KeyFollow:
        if (dp) {
          dp->ks_follow = flag(dp->ks_follow, c.i);
          dp->ks_cand = -1;
          if (dp->ks_follow) key_sync_eval(*dp, di, true);
        }
        return true;
      case Op::KeyReset:
        if (dp) {
          dp->ks_follow = false;
          dp->key_shift = 0;
          if (dp->ks_forced_kl) dp->keylock = false;
          dp->ks_forced_kl = false;
          dp->ks_cand = dp->ks_target = -1;
          dp->ks_result = 0;
        }
        return true;
      case Op::CueOnly:
        if (dp) dp->cue_only = flag(dp->cue_only, c.i);
        return true;
      case Op::KeySyncConfig:
        if (dp) {
          dp->ks_mode = (c.i & 0xFF) ? 1 : 0;
          dp->ks_fine = ((c.i >> 8) & 1) != 0;
          dp->ks_limit = std::clamp(c.f, 0.0f, 12.0f);
          dp->ks_cand = -1;
          if (dp->ks_follow) key_sync_eval(*dp, di, true);
        }
        return true;
      case Op::Quantize: if (dp) dp->quantize = flag(dp->quantize, c.i); return true;
      case Op::Slip:
        if (dp) {
          dp->slip = flag(dp->slip, c.i);
          if (!dp->slip) dp->slip_on = false;
        }
        return true;
      case Op::Reverse: if (dp) dp->reverse = flag(dp->reverse, c.i); return true;
      case Op::LoopExit: if (dp) dp->loop_active = false; return true;
      case Op::LoopMove:
        if (dp && dp->trk && dp->loop_in >= 0 && dp->loop_out > dp->loop_in) {
          Deck& d = *dp;
          const double len = d.loop_out - d.loop_in;
          const double bf = 60.0 / std::max(1.0, bpm_at(d) > 0 ? bpm_at(d) : 120.0) * d.trk->audio->sample_rate;
          const double ni = std::clamp(d.loop_in + c.f * bf, 0.0, std::max(0.0, static_cast<double>(d.trk->audio->frames) - len));
          const double delta = ni - d.loop_in;
          d.loop_in = ni;
          d.loop_out = ni + len;
          if (d.loop_active) d.pos = clamp_pos(d, d.pos + delta);
        }
        return true;
      case Op::AutoGain: if (dp) dp->autogain_db = std::clamp(c.f, -24.0f, 12.0f); return true;
      case Op::ColorFx:
        if (dp) {
          dp->color = std::clamp(c.i, 0, static_cast<int>(ColorFx::Count) - 1);
          dp->c_filter = -1;
          fxb[di].select(kFxSlots, color_kind(dp->color));
        }
        return true;
      case Op::FxSelect: return true;  // structural: Engine::send turns it into a chain edit before the queue
      case Op::FxChainSwap:
        if (c.chain) {
          if (c.deck < kFxTargetCount) chains[c.deck].install(c.chain, fx_garbage);
          else fx_garbage.push(FxGarbage{nullptr, c.chain});
        }
        return true;
      case Op::FxUnitSet:
        if (c.deck < kFxTargetCount) {
          const int field = (c.i >> 16) & 0xFF;
          if (FxUnit* u = chains[c.deck].find_id(c.i & 0xFFFF)) {
            if (field < static_cast<int>(FxField::Count)) fx_unit_set(*u, static_cast<FxField>(field), field == static_cast<int>(FxField::Seconds) ? c.d : static_cast<double>(c.f));
          }
        }
        return true;
      case Op::FxChainSet:
        if (c.deck < kFxTargetCount) {
          if (c.i == 0) chains[c.deck].bypass = c.f > 0.5f;
          else chains[c.deck].wet = std::clamp(c.f, 0.0f, 1.0f);
        }
        return true;
      case Op::FxEnable: if (FxUnit* u = fx_unit(c.deck, c.i)) u->on = c.f > 0.5f; return true;
      case Op::FxWet: if (FxUnit* u = fx_unit(c.deck, c.i)) u->wet = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::FxParam: if (FxUnit* u = fx_unit(c.deck, c.i)) u->param = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::FxTime:
        if (FxUnit* u = fx_unit(c.deck, c.i)) {
          u->beats = std::clamp(c.f, 1.0f / 16, 16.0f);
          u->seconds = c.d > 0 ? c.d : 0;
        }
        return true;
      case Op::MasterBpm: master_bpm_manual = std::max(0.0f, c.f); return true;
      case Op::SamplerLoad:
        if (c.deck < kSamplerSlots) {
          SamplerSlot& s = sampler_slots[c.deck];
          if (s.s) sample_garbage.push(s.s);
          s = SamplerSlot{};
          s.s = c.sample;
          if (c.sample) {
            s.loop = c.sample->loop;
            s.sync = c.sample->sync;
          }
        } else if (c.sample) {
          sample_garbage.push(c.sample);
        }
        return true;
      case Op::SamplerTrigger:
        if (c.deck < kSamplerSlots) {
          const float vel = c.f > 0 ? std::min(c.f, 1.0f) : 1.0f;
          seq_record_hit(c.deck, vel, 0);
          if (sampler_slots[c.deck].s && sampler_slots[c.deck].s->audio) sampler_fire(sampler_slots[c.deck], vel, 0, 0);
        }
        return true;
      case Op::SamplerSlice:
        if (c.deck < kSamplerSlots) {
          sampler_slots[c.deck].slices = (c.i == 8 || c.i == 16) ? c.i : 0;
          sampler_slots[c.deck].slice = 0xFF;
        }
        return true;
      case Op::SamplerSliceTrigger:
        if (c.deck < kSamplerSlots) {
          SamplerSlot& s = sampler_slots[c.deck];
          if (s.s && s.s->audio && s.slices > 0 && c.i >= 0 && c.i < s.slices) {
            const double total = static_cast<double>(s.s->audio->frames);
            s.slice = static_cast<std::uint8_t>(c.i);
            seq_record_hit(c.deck, c.f > 0 ? std::min(c.f, 1.0f) : 1.0f, c.i + 1);
            sampler_fire(s, c.f > 0 ? std::min(c.f, 1.0f) : 1.0f, std::floor(total * c.i / s.slices),
                         std::floor(total * (c.i + 1) / s.slices));
          }
        }
        return true;
      case Op::SamplerScratch:
        if (c.deck < kSamplerSlots) {
          SamplerSlot& s = sampler_slots[c.deck];
          if (!s.s || !s.s->audio) return true;
          if (c.i == 1) {
            if (!s.playing) {
              s.env = 0;
              s.scr_gain = 0;
            }
            if (!s.scratch) s.scr_gain = 0;
            s.scratch = true;
            s.playing = true;
            s.vel = 1.0f;
            s.tgt = 1.0f;
            s.tail_left = 0;
            s.scr_pending = 0;
          } else if (c.i == 0) {
            if (s.scratch) {
              s.scratch = false;
              s.scr_pending = 0;
              if (s.seg_to > 0 && s.pos >= s.seg_to) s.tgt = 0;
            }
          } else if (c.i == 2 && s.scratch) {
            s.scr_pending += c.d * static_cast<double>(s.s->audio->sample_rate);
          }
        }
        return true;
      case Op::SeqRun: {
        const bool on = c.i < 0 ? !seq.run : c.i != 0;
        if (on && !seq.run) {
          seq.need_sync = true;
          seq.phase = 0;
          seq.last_idx = -1;
        }
        if (!on) seq.step = -1;
        seq.run = on;
        seq.dirty = true;
        return true;
      }
      case Op::SeqBpm: seq.bpm_set = c.f > 0 ? std::clamp<double>(c.f, 20.0, 400.0) : 0.0; seq.dirty = true; return true;
      case Op::SeqSwing: seq.swing = std::clamp(c.f, 0.0f, 0.75f); seq.dirty = true; return true;
      case Op::SeqStep: {
        const int idx = c.i & 0xFF, code = c.i >> 8;
        const int pat = idx / kSeqSteps, st = idx % kSeqSteps;
        if (c.i < 0 || pat >= kSeqPatterns || c.deck >= kSamplerSlots || code > 17) return true;
        std::uint8_t& cell = seq.pat[pat].cell[st][c.deck];
        if (code == 1) seq.pat[pat].slice[st][c.deck] = 0;
        else if (code >= 2) seq.pat[pat].slice[st][c.deck] = static_cast<std::uint8_t>(code - 1);
        int vel = cell & 0x7F;
        if (c.f >= 0) vel = std::clamp(static_cast<int>(std::lround(c.f * kSeqVelMax)), 1, kSeqVelMax);
        if (vel == 0) vel = kSeqVelMax;
        cell = static_cast<std::uint8_t>((c.d > 0.5 ? 0x80 : 0) | vel);
        ++seq.rev;
        seq.dirty = true;
        return true;
      }
      case Op::SeqSelect:
        if (c.i >= 0 && c.i < kSeqPatterns) {
          if (c.d > 0.5 && seq.run) seq.queued = c.i;
          else seq.cur = c.i, seq.queued = -1;
          seq.dirty = true;
        }
        return true;
      case Op::SeqRecord: seq.rec = c.i < 0 ? !seq.rec : c.i != 0; seq.dirty = true; return true;
      case Op::SeqClear:
        for (int p = 0; p < kSeqPatterns; ++p) {
          if (c.i >= 0 && c.i != p) continue;
          for (int st = 0; st < kSeqSteps; ++st)
            for (int k = 0; k < kSamplerSlots; ++k)
              if (c.d < 0 || static_cast<int>(c.d) == k) seq.pat[p].cell[st][k] = 0, seq.pat[p].slice[st][k] = 0;
        }
        ++seq.rev;
        seq.dirty = true;
        return true;
      case Op::SeqPatternSwap:
        if (c.seq) {
          if (c.i >= 0 && c.i < kSeqPatterns) {
            seq.pat[c.i] = *c.seq;
            ++seq.rev;
            seq.dirty = true;
          }
          seq_garbage.push(c.seq);
        }
        return true;
      case Op::SamplerStop:
        for (int k = 0; k < kSamplerSlots; ++k)
          if (c.i < 0 || c.i == k) sampler_slots[k].tgt = 0;
        return true;
      case Op::SamplerLevel: sampler_level = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::SamplerSync: if (c.deck < kSamplerSlots) sampler_slots[c.deck].sync = c.i != 0; return true;
      case Op::SamplerLoop: if (c.deck < kSamplerSlots) sampler_slots[c.deck].loop = c.i != 0; return true;
      case Op::SamplerGain: if (c.deck < kSamplerSlots) sampler_slots[c.deck].gain = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::RecStart: rec_pre = c.f > 0.5f; rec_mic = (c.i & 1) == 0; rec.start(); return true;
      case Op::RecStop: rec.stop(); return true;
      case Op::StreamEnable:
        stream_pre = c.f > 0.5f;
        stream_mic = (c.i & 2) == 0;
        stream_on.store((c.i & 1) != 0);
        return true;
      case Op::MicOn: mic.on = flag(mic.on, c.i); return true;
      case Op::MicLevel: mic.level = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::MicEqLow: mic.eq_low = std::clamp(c.f, 0.0f, 1.0f); mic.eq_update(); return true;
      case Op::MicEqHigh: mic.eq_high = std::clamp(c.f, 0.0f, 1.0f); mic.eq_update(); return true;
      case Op::MicTalkover: mic.talkover = c.i == 2 ? 2 : c.i < 0 ? (mic.talkover ? 0 : 1) : (c.i != 0 ? 1 : 0); return true;
      case Op::MicTalkoverDepth: mic.depth_db = std::clamp(c.f, -24.0f, 0.0f); return true;
      case Op::MicMonitor: mic.monitor = flag(mic.monitor, c.i); return true;
      case Op::MicGate: mic.gate_db = std::clamp(c.f, -80.0f, -20.0f); return true;
      case Op::PreviewPlay:
        if (pv.trk) {
          const bool want = flag(pv.playing, c.i);
          if (want && pv.pos >= static_cast<double>(pv.trk->audio->frames) - 1) pv.pos = 0;
          pv.playing = want;
        }
        return true;
      case Op::PreviewStop:
        pv.playing = false;
        pv.drop = pv.trk != nullptr;  // released once the short fade-out has finished
        return true;
      case Op::PreviewSeek:
        if (pv.trk) pv.pos = std::clamp(c.d, 0.0, static_cast<double>(pv.trk->audio->frames));
        return true;
      case Op::PreviewLevel: pv.level = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::PreviewMaster: pv.master = c.i != 0; return true;
      case Op::PreviewLoad: {
        LoadedTrack* nt = c.track;
        if (!nt) return true;
        if (pv.trk && pv.amp > 1e-3f) {  // audible: let it fade instead of stopping dead
          if (pv.old) garbage.push(pv.old);
          pv.old = pv.trk;
          pv.old_pos = pv.pos;
          pv.old_amp = pv.amp;
        } else if (pv.trk) {
          garbage.push(pv.trk);
        }
        pv.drop = false;
        pv.trk = nt;  // a new preview starts paused: the caller decides when it is heard
        pv.pos = 0;
        pv.playing = false;
        pv.amp = 0;
        return true;
      }
      case Op::HotCueSetAt:
        if (dp && dp->trk && c.i >= 0 && c.i < kHotCues) {
          Deck& d = *dp;
          if (c.d < 0) {
            if (d.hot[c.i] >= 0) {
              d.hot[c.i] = d.hot_end[c.i] = -1;
              emit(EventType::HotCueCleared, di, c.i, 0);
            }
          } else {
            const double at = clamp_pos(d, c.d);
            const double len = d.hot_end[c.i] > d.hot[c.i] && d.hot[c.i] >= 0 ? d.hot_end[c.i] - d.hot[c.i] : -1;
            d.hot[c.i] = at;
            d.hot_end[c.i] = len > 0 ? std::min(at + len, static_cast<double>(d.trk->audio->frames)) : -1;
            emit(EventType::HotCueSet, di, c.i, at);
          }
        }
        return true;
      case Op::HotCueEndAt:
        if (dp && dp->trk && c.i >= 0 && c.i < kHotCues && dp->hot[c.i] >= 0)
          dp->hot_end[c.i] = c.d > dp->hot[c.i] ? clamp_pos(*dp, c.d) : -1;
        return true;
      case Op::CueSetAt:
        if (dp && dp->trk) {
          dp->cue = clamp_pos(*dp, c.d);
          emit(EventType::CueSet, di, -1, dp->cue);
        }
        return true;
      case Op::LoopSetIn:
        if (dp && dp->trk) {
          dp->loop_in = clamp_pos(*dp, c.d);
          if (dp->loop_out <= dp->loop_in) dp->loop_out = -1;
          dp->loop_active = false;
        }
        return true;
      case Op::LoopSetOut:
        if (dp && dp->trk && dp->loop_in >= 0 && c.d > dp->loop_in + 1) {
          dp->loop_out = clamp_pos(*dp, c.d);
          dp->loop_active = dp->loop_out > dp->loop_in;
        }
        return true;
      case Op::Metronome:
        if (dp) {
          dp->metro = flag(dp->metro, c.i);
          dp->m_valid = false;
          dp->click_n = -1;
        }
        return true;
      case Op::MetronomeLevel: metro_level = std::clamp(c.f, 0.0f, 1.0f); return true;
      case Op::ReplaceMeta: {
        LoadedTrack* nt = c.track;
        if (!nt) return true;
        if (!dp || !dp->trk || (nt->track_id != 0 && nt->track_id != dp->trk->track_id)) {
          garbage.push(nt);
          return true;
        }
        Deck& d = *dp;
        nt->audio = d.trk->audio;  // shares the samples: one atomic increment, no allocation
        nt->track_id = d.trk->track_id;
        nt->path.swap(d.trk->path);  // no allocation; the old track is garbage now
        nt->cue_point = d.trk->cue_point;
        nt->key_index = d.trk->key_index;
        for (int i = 0; i < kHotCues; ++i) {
          nt->hot_cue[i] = d.trk->hot_cue[i];
          nt->hot_loop_end[i] = d.trk->hot_loop_end[i];
        }
        garbage.push(d.trk);
        d.trk = nt;
        d.m_valid = false;
        ++d.meta_rev;
        return true;
      }
      case Op::StemParam: case Op::StemEnable: case Op::StemPreset: case Op::StemDetach: case Op::StemAttach:
        apply_stem(c);
        return true;
      case Op::MixerSetting: case Op::MixRamp: return false;  // handled by apply_core
      case Op::SchedInsert: sched_accept(c.i); return true;
      case Op::SchedCancel: sched_cancel(static_cast<std::uint64_t>(c.d)); return true;
      case Op::SchedCancelAll: sched_cancel_all(); return true;
      default: return true;
    }
  }

  void apply(const Command& c) {
    Deck* d = c.deck < kMaxDecks ? &decks[c.deck] : nullptr;
    const bool track = d && d->trk && d->slip;
    const bool was = track && exc_active(*d);
    const double before = track ? d->pos : 0;
    const bool was_play = track && d->playing && !d->preview;
    if (!apply_ext(c)) apply_core(c);
    if ((c.op == Op::Load || c.op == Op::Eject) && d && n_deck > 0) sched_deck_unloaded(c.deck);
    if (d && d->trk && d->slip) {
      const bool now = exc_active(*d);
      if (!was && now && was_play) {
        d->slip_on = true;
        d->slip_pos = before;
      } else if (was && !now && d->slip_on) {
        d->pos = clamp_pos(*d, d->slip_pos);
        d->slip_on = false;
      }
      if (!d->playing) d->slip_on = false;
    }
  }

  // ---- scheduling core (audio thread) ----------------------------------------------
  void emit_sched(EventType t, std::uint64_t id, const Command& c, int slot, double frame) {
    EngineEvent e;
    e.type = t;
    e.deck = c.deck;
    e.slot = slot;
    e.frame = frame;
    e.sched_id = id;
    e.clock_frame = clock;
    events.push(e);
  }
  void sched_release(SchedEntry& e, int idx) {
    e.alive = false;
    std::uint64_t expect = e.id;
    sched_live[e.id & kLiveMask].compare_exchange_strong(expect, 0);
    sched_pending.fetch_sub(1);
    slab_free[slab_free_n++] = static_cast<std::uint16_t>(idx);
  }
  void list_erase(std::uint16_t* a, int& n, int idx) {
    for (int k = 0; k < n; ++k)
      if (a[k] == idx) {
        std::memmove(a + k, a + k + 1, sizeof(std::uint16_t) * static_cast<std::size_t>(n - k - 1));
        --n;
        return;
      }
  }
  // Removes an entry from its list and frees it.
  void sched_remove(int idx) {
    SchedEntry& e = slab[idx];
    if (e.is_deck) {
      list_erase(deck_list, n_deck, idx);
      --deck_cnt[e.deck];
      if (e.flagged) --n_flagged;
    } else {
      list_erase(clock_order, n_clock, idx);
    }
    sched_release(e, idx);
  }
  void sched_fire(int idx) {
    SchedEntry& e = slab[idx];
    if (!e.alive) return;
    const Command c = e.cmd;
    const std::uint64_t id = e.id;
    const double at = e.is_deck ? decks[e.deck].pos : 0.0;
    sched_remove(idx);
    apply(c);
    emit_sched(EventType::ScheduledFired, id, c, static_cast<int>(c.op), at);
  }
  void sched_drop(int idx, DropReason r) {
    SchedEntry& e = slab[idx];
    if (!e.alive) return;
    const Command c = e.cmd;
    const std::uint64_t id = e.id;
    sched_remove(idx);
    emit_sched(EventType::ScheduledDropped, id, c, static_cast<int>(r), 0);
  }
  void sched_deck_unloaded(int di) {
    for (int k = n_deck - 1; k >= 0; --k)
      if (k < n_deck && slab[deck_list[k]].deck == di) sched_drop(deck_list[k], DropReason::DeckUnloaded);
  }
  void sched_cancel(std::uint64_t id) {
    for (int i = 0; i < kSchedCap; ++i)
      if (slab[i].alive && slab[i].id == id) { sched_remove(i); return; }
  }
  void sched_cancel_all() {
    for (int i = 0; i < kSchedCap; ++i)
      if (slab[i].alive) sched_remove(i);
  }

  // Beat grid arithmetic. Beat 0 is the first grid beat; section i + 1 continues the count after the whole beats of
  // section i (so beat numbers are monotonic across tempo changes).
  struct Grid {
    const GridSection* s = nullptr;
    int n = 0;
    GridSection virt;
    double sr = 44100;
    double base[64];  // beat number at the start of each section (first 64 sections)
    double bf(int i) const { return 60.0 / s[i].bpm * sr; }
  };
  static bool make_grid(const LoadedTrack& t, Grid& g) {
    g.sr = t.audio->sample_rate;
    if (t.grid.empty()) {
      if (t.bpm <= 0) return false;
      g.virt = GridSection{0, t.bpm, 1};
      g.s = &g.virt;
      g.n = 1;
    } else {
      g.s = t.grid.data();
      g.n = static_cast<int>(std::min<std::size_t>(t.grid.size(), 64));
    }
    g.base[0] = 0;
    for (int i = 0; i < g.n; ++i) {
      if (g.s[i].bpm <= 0) return false;
      if (i > 0) g.base[i] = g.base[i - 1] + std::ceil((g.s[i].first_beat_frame - g.s[i - 1].first_beat_frame) / g.bf(i - 1) - 1e-6);
    }
    return true;
  }
  static double grid_beat_to_frame(const Grid& g, double b) {
    int i = 0;
    while (i + 1 < g.n && g.base[i + 1] <= b) ++i;
    return g.s[i].first_beat_frame + (b - g.base[i]) * g.bf(i);
  }
  static double grid_frame_to_beat(const Grid& g, double p) {
    int i = 0;
    while (i + 1 < g.n && g.s[i + 1].first_beat_frame <= p) ++i;
    return g.base[i] + (p - g.s[i].first_beat_frame) / g.bf(i);
  }
  static int grid_bar_beat(const Grid& g, double b) {  // 1..4
    int i = 0;
    while (i + 1 < g.n && g.base[i + 1] <= b) ++i;
    const long k = static_cast<long>(g.s[i].bar_beat - 1) + static_cast<long>(std::llround(b - g.base[i]));
    return static_cast<int>(((k % 4) + 4) % 4) + 1;
  }
  bool resolve_beat(const Deck& d, const Schedule& w, double& frame) const {
    Grid g;
    if (!d.trk || !make_grid(*d.trk, g)) return false;
    double b;
    if (w.relative) b = std::floor(grid_frame_to_beat(g, d.pos) + 1e-9) + w.beat;
    else b = w.beat;
    if (w.bar_aligned) {
      b = std::ceil(b - 1e-9);
      for (int k = 0; k < 4 && grid_bar_beat(g, b) != 1; ++k) b += 1;
    }
    frame = grid_beat_to_frame(g, b);
    return true;
  }

  void sched_accept(int slot) {
    const SchedPayload p = sched_pool[static_cast<std::size_t>(slot)];
    sched_free.push(static_cast<std::uint32_t>(slot));
    auto reject = [&](DropReason r) {
      std::uint64_t expect = p.id;
      sched_live[p.id & kLiveMask].compare_exchange_strong(expect, 0);
      sched_pending.fetch_sub(1);
      emit_sched(EventType::ScheduledDropped, p.id, p.cmd, static_cast<int>(r), 0);
    };
    if (slab_free_n == 0) return reject(DropReason::TableFull);
    double frame = p.when.frame;
    const bool is_deck = p.when.kind != ScheduleKind::ClockFrame;
    if (is_deck) {
      if (p.when.deck >= kMaxDecks || !decks[p.when.deck].trk) return reject(DropReason::Unresolvable);
      if (p.when.kind == ScheduleKind::DeckBeat && !resolve_beat(decks[p.when.deck], p.when, frame))
        return reject(DropReason::Unresolvable);
    }
    const int idx = slab_free[--slab_free_n];
    SchedEntry& e = slab[idx];
    e = SchedEntry{};
    e.cmd = p.cmd;
    e.id = p.id;
    e.alive = true;
    e.is_deck = is_deck;
    if (!is_deck) {
      e.at = p.when.clock_frame;
      int lo = 0, hi = n_clock;  // upper_bound on `at`: equal frames keep insertion order
      while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (slab[clock_order[mid]].at <= e.at) lo = mid + 1; else hi = mid;
      }
      std::memmove(clock_order + lo + 1, clock_order + lo, sizeof(std::uint16_t) * static_cast<std::size_t>(n_clock - lo));
      clock_order[lo] = static_cast<std::uint16_t>(idx);
      ++n_clock;
    } else {
      e.deck = p.when.deck;
      e.frame = frame;
      e.fire_if_passed = p.when.fire_if_passed;
      e.armed = decks[e.deck].pos < frame;
      if (!e.armed && e.fire_if_passed) { e.flagged = true; ++n_flagged; }
      deck_list[n_deck++] = static_cast<std::uint16_t>(idx);
      ++deck_cnt[e.deck];
    }
  }

  // Mirrors render_deck's position recurrence for a steadily playing deck; returns the first step (0-based) in
  // which the playhead moves from below `fmin` to at / beyond it, or -1.
  int sim_cross(const Deck& d, int di, int n, double fmin, double& lo, double& hi) const {
    const TrackAudio& a = *d.trk->audio;
    const double ratio = static_cast<double>(a.sample_rate) / sr;
    const double total = static_cast<double>(static_cast<std::int64_t>(a.frames));
    const double bend = std::clamp(d.bend * kBendPerRev, -0.6, 0.6);
    double target = effective_tempo(d, di) * (1.0 + bend);
    const double slew = 1.0 - std::exp(-1.0 / (0.003 * sr));
    double speed = d.speed, pos = d.pos;
    for (int i = 0; i < n; ++i) {
      speed += (target - speed) * slew;
      const double before = pos;
      pos += speed * ratio;
      if (speed > 0 && before < fmin && pos >= fmin) {
        lo = before;
        hi = pos;
        return i;
      }
      if (d.loop_active && speed > 0 && pos >= d.loop_out) {
        const double len = d.loop_out - d.loop_in;
        pos = len > 1 ? d.loop_in + std::fmod(pos - d.loop_out, len) : d.loop_in;
      } else if (d.loop_active && speed < 0 && pos < d.loop_in) {
        const double len = d.loop_out - d.loop_in;
        pos = len > 1 ? d.loop_out - std::fmod(d.loop_in - pos, len) : d.loop_out;
      }
      if (pos >= total) {
        pos = total;
        target = 0;
      } else if (pos < 0) {
        pos = 0;
      }
    }
    return -1;
  }

  // Called before each chunk while anything is scheduled: fires what is due now and shortens the chunk so the
  // next due trigger lands exactly on a chunk start.
  void sched_begin_chunk(int& n) {
    while (n_clock > 0 && slab[clock_order[0]].at <= clock) sched_fire(clock_order[0]);
    if (n_deck > 0) {
      std::uint16_t buf[kSchedCap];
      int nb = 0;
      bool active[kMaxDecks];
      for (int di = 0; di < kMaxDecks; ++di) {
        const Deck& d = decks[di];
        active[di] = d.trk && deck_cnt[di] > 0 && (d.playing || d.touching || d.speed != 0 || d.pos != d.pos_prev);
      }
      for (int k = 0; k < n_deck; ++k) {
        SchedEntry& e = slab[deck_list[k]];
        if (e.flagged) { buf[nb++] = deck_list[k]; continue; }
        if (!active[e.deck]) continue;
        const double pos = decks[e.deck].pos;
        if (e.armed) {
          if (pos >= e.frame) {  // passed without being seen crossing: a jump
            if (e.fire_if_passed) buf[nb++] = deck_list[k];
            else e.armed = false;
          }
        } else if (pos < e.frame) {
          e.armed = true;
        }
      }
      std::sort(buf, buf + nb, [&](std::uint16_t x, std::uint16_t y) { return slab[x].id < slab[y].id; });
      for (int k = 0; k < nb; ++k) sched_fire(buf[k]);
    }
    if (n_clock > 0) {
      const std::uint64_t until = slab[clock_order[0]].at - clock;
      if (until < static_cast<std::uint64_t>(n)) n = static_cast<int>(until);
    }
    if (n_deck == 0) return;
    int step[kMaxDecks];
    double lo[kMaxDecks], hi[kMaxDecks];
    for (int di = 0; di < kMaxDecks; ++di) {
      step[di] = -1;
      const Deck& d = decks[di];
      if (deck_cnt[di] == 0 || !d.trk || !d.playing || d.touching || d.reverse) continue;
      double fmin = 1e300;
      for (int k = 0; k < n_deck; ++k) {
        const SchedEntry& e = slab[deck_list[k]];
        if (e.deck == di && e.armed && !e.flagged && e.frame > d.pos) fmin = std::min(fmin, e.frame);
      }
      if (fmin >= 1e300) continue;
      const int k = sim_cross(d, di, n, fmin, lo[di], hi[di]);
      if (k >= 0) {
        step[di] = k;
        n = k + 1;
      }
    }
    for (int di = 0; di < kMaxDecks; ++di) {
      if (step[di] < 0 || step[di] + 1 != n) continue;
      for (int k = 0; k < n_deck; ++k) {
        SchedEntry& e = slab[deck_list[k]];
        if (e.deck == di && e.armed && !e.flagged && e.frame > lo[di] && e.frame <= hi[di]) {
          e.flagged = true;
          ++n_flagged;
        }
      }
    }
  }

  void note_callback_time() {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const double raw = t - static_cast<double>(clock) / sr;
    if (!off_init) {
      off_est = raw;
      off_init = true;
    } else if (raw < off_est) {
      off_est = raw;  // an early callback is the best look at the true timeline
    } else {
      off_est += (raw - off_est) * 0.002;  // slow leak absorbs clock skew
    }
    ClockSnap cs;
    cs.offset = off_est;
    cs.valid = 1;
    clock_snap.write(cs);
  }

  // A stem set handed over in memory (tests, tools) moves to the store when disk mode is on and it is big enough.
  static void stems_to_disk_if_wanted(StemSet& s) {
    const track_storage::Config cfg = track_storage::config();
    if (cfg.mode != track_storage::Mode::Disk || s.disk || s.bytes() < cfg.min_track_bytes) return;
    std::string err;
    if (!stemset_to_disk(s, err)) DH_LOG(Warn, "track storage: stems stay in memory (%s)", err.c_str());
  }

  // ---- disk-backed audio (audio.track_storage = disk): the audio thread reads only blocks it has claimed ----
  struct DiskClaim {
    DiskArray* a = nullptr;
    DiskArray* b = nullptr;
    int slot = 0;
    ~DiskClaim() {
      if (a) a->release(slot);
      if (b) b->release(slot);
    }
  };
  // Publishes what the prefetch thread should keep resident around this deck's play head, loop, cues and slip position
  // and, when `reading`, claims the windows this block can read (play head +- the block's travel and the stretcher's
  // look-ahead, loop landing spots, the crossfade source). False: some of it is not resident; the caller plays silence.
  bool disk_guard(Deck& d, int di, int n, bool reading, DiskClaim& cl) {
    const TrackAudio& a = *d.trk->audio;
    DiskArray* pa = a.disk.get();
    DiskArray* pb = d.stems ? d.stems->disk.get() : nullptr;
    if (!pa && !pb) return true;
    constexpr double kB = DiskArray::kBlockFrames;
    const double ratio = static_cast<double>(a.sample_rate) / sr;
    const double look = std::max(16384.0, 0.3 * static_cast<double>(a.sample_rate));  // key lock reads up to ~0.25 s of source ahead
    const double reach = look + std::max(16.0, 2.0 * std::fabs(d.speed)) * n * ratio;
    DiskArray::Want w[32];
    int nw = 0;
    const auto add = [&](double lo, double hi, bool must) {
      if (nw < 32) w[nw++] = DiskArray::Want{static_cast<std::int64_t>(std::floor(lo)), static_cast<std::int64_t>(std::ceil(hi)), must};
    };
    if (reading) {
      add(d.pos - reach, d.pos + reach, true);
      if (d.loop_active) {
        add(d.loop_in - look, d.loop_in + reach, true);
        add(d.loop_out - reach, d.loop_out + look, true);
      }
      if (d.xf_left > 0) add(d.xf_pos - reach, d.xf_pos + reach, true);
      else if (d.pos != d.pos_prev && d.playing && !d.touching && d.amp > 0.01f) add(d.pos_prev - reach, d.pos_prev + reach, true);
    }
    double behind = 2 * kB, ahead = 8 * kB;
    if (d.touching) behind = ahead = 5 * kB;
    else if (d.reverse || d.speed < -0.01) std::swap(behind, ahead);
    add(d.pos - behind, d.pos + ahead, false);
    if (d.cue >= 0) add(d.cue - kB / 4, d.cue + 2 * kB, false);
    for (int i = 0; i < kHotCues; ++i)
      if (d.hot[i] >= 0) add(d.hot[i] - kB / 4, d.hot[i] + 2 * kB, false);
    if (d.loop_in >= 0 && d.loop_out > d.loop_in) {
      add(d.loop_in - kB / 4, d.loop_in + 2 * kB, false);
      add(d.loop_out - 2 * kB, d.loop_out + kB / 4, false);
    }
    if (d.slip_on) add(d.slip_pos - kB / 4, d.slip_pos + 4 * kB, false);
    bool ok = true;
    if (pa) {
      if (pa->claim(di, w, nw)) cl.a = pa;
      else ok = false;
    }
    if (pb) {
      const bool stems_read = d.st_wmix > 0 || (d.stems_on && !d.stems_drop);
      if (!stems_read)
        for (int i = 0; i < nw; ++i) w[i].must = false;
      if (pb->claim(di, w, nw)) cl.b = pb;
      else ok = false;
    }
    cl.slot = di;
    return ok;
  }

  // Raw deck audio (after the play/scratch transport, before the mixer) into buf.
  void render_deck(Deck& d, int di, float* buf, int n) {
    const TrackAudio& a = *d.trk->audio;
    const double ratio = static_cast<double>(a.sample_rate) / sr;
    const std::int64_t total = static_cast<std::int64_t>(a.frames);
    const double block_dt = static_cast<double>(n) / sr;

    d.bpm_now = bpm_at(d);
    d.tempo_mult = effective_tempo(d, di);
    if (d.ks_follow) key_sync_eval(d, di, false);
    const double bend = std::clamp(d.bend * kBendPerRev, -0.6, 0.6);
    d.bend *= std::exp(-block_dt / kBendDecay);
    if (std::fabs(d.bend) < 1e-5) d.bend = 0;

    double target;
    if (d.touching) {
      target = std::clamp((d.scratch_target - d.pos) / (kScratchTau * a.sample_rate), -12.0, 12.0);
    } else if (d.playing) {
      target = d.tempo_mult * (1.0 + bend);
      if (d.reverse) target = -target;
    } else {
      target = bend * 6.0;  // nudging a stopped deck searches slowly
    }
    const bool steady = d.playing && !d.touching;
    if (!steady && target == 0 && std::fabs(d.speed) < 1e-4 && d.amp < 1e-4f) {
      d.speed = 0;
      d.amp = 0;
      d.pos_prev = d.pos;
      d.kl_w = 0;
      d.st_live = false;
      d.xf_left = 0;
      std::memset(buf, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
      if (d.stems) stems_idle(d, di, n);
      if (a.disk || (d.stems && d.stems->disk)) {
        DiskClaim idle;
        disk_guard(d, di, n, false, idle);  // keeps the windows around the paused play head and cues resident
      }
      return;
    }
    DiskClaim dclaim;
    if ((a.disk || (d.stems && d.stems->disk)) && !disk_guard(d, di, n, true, dclaim)) {
      // Some of the audio this block would read is not in memory yet: play silence (counted) rather than wait for the disk.
      d.amp = 0;
      d.pos_prev = d.pos;
      d.xf_left = 0;
      d.st_live = false;
      for (int k = 0; k < kStems; ++k) d.stk_live[k] = false;
      std::memset(buf, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
      if (d.stems) stems_idle(d, di, n);
      return;
    }

    // A jump of the play position (command, loop, slip return): crossfade from where we would have been.
    const auto flush_all = [&] {
      if (d.st_live) d.st.flush();
      for (int k = 0; k < kStems; ++k)
        if (d.stk_live[k]) d.stk[k].flush();
    };
    if (d.pos != d.pos_prev && steady && d.amp > 0.01f) {
      d.xf_pos = d.pos_prev;
      d.xf_left = 128;
      flush_all();
    }
    if (d.slip_on) d.slip_pos = std::min(d.slip_pos + d.tempo_mult * ratio * n, static_cast<double>(total));

    // Key lock engages for steady forward play away from 1.0 (or with a key shift).
    const double pitch = std::exp2(static_cast<double>(d.key_shift) / 12.0);
    const double drift = std::fabs(d.tempo_mult - 1.0);
    const bool away = drift > (d.kl_hot ? 0.0005 : 0.001) || d.key_shift != 0.0f;
    const bool want = d.keylock && steady && target > 0 && away;
    d.kl_hot = want;
    const float w_target = want ? 1.0f : 0.0f;
    const float w_step = 1.0f / 256.0f;

    // Stems: this block's gain ramps. Everything below reads through `src` (the plain PCM, or the stem sum blended in).
    Source src;
    src.pcm = a.data();
    src.frames = total;
    float sg0[kStems] = {}, sg1[kStems] = {}, sp0[kStems] = {}, sp1[kStems] = {};
    float sw0 = 0, sw1 = 0;
    bool stem_blk = false, any_sep = false;
    bool sep_k[kStems] = {};
    const double pos_b0 = d.pos;
    if (d.stems) {
      stem_blk = d.st_wmix > 0 || (d.stems_on && !d.stems_drop);
      float tg[kStems];
      stem_targets(d, tg);
      const float stepg = static_cast<float>(n / (kStemRampSeconds * sr));
      for (int k = 0; k < kStems; ++k) {
        sg0[k] = d.st_g[k];
        sg1[k] = sg0[k] + std::clamp(tg[k] - sg0[k], -stepg, stepg);
        d.st_g[k] = sg1[k];
        const float stem_want = chains[fx_target_stem(di, k)].wants_audio() ? 1.0f : 0.0f;
        sp0[k] = d.st_sep[k];
        sp1[k] = sp0[k] + std::clamp(stem_want - sp0[k], -static_cast<float>(n) / 256.0f, static_cast<float>(n) / 256.0f);
        d.st_sep[k] = sp1[k];
        sep_k[k] = (sp0[k] > 0 || sp1[k] > 0) && stem_blk;
        any_sep = any_sep || sep_k[k];
      }
      const float wt = (d.stems_on && !d.stems_drop) ? 1.0f : 0.0f;
      sw0 = d.st_wmix;
      sw1 = sw0 + std::clamp(wt - sw0, -static_cast<float>(n / (0.020 * sr)), static_cast<float>(n / (0.020 * sr)));
      d.st_wmix = sw1;
      src.st = d.stems;
      for (int k = 0; k < kStems; ++k) sbuf_on[k] = sep_k[k];
    } else {
      for (int k = 0; k < kStems; ++k) sbuf_on[k] = false;
    }
    const float lsb = d.stems ? d.stems->lsb : 0.0f;

    const double slew = 1.0 - std::exp(-1.0 / (0.003 * sr));
    const float amp_slew = static_cast<float>(1.0 - std::exp(-1.0 / (0.004 * sr)));
    for (int i = 0; i < n; ++i) {
      // Follow the hand sample by sample: once a chunk overshoots, and at low rates (long chunks) never settles.
      if (d.touching) target = std::clamp((d.scratch_target - d.pos) / (kScratchTau * a.sample_rate), -12.0, 12.0);
      d.speed += (target - d.speed) * slew;
      const float amp_target = steady ? 1.0f : static_cast<float>(std::min(1.0, std::fabs(d.speed) * 25.0));
      d.amp += (amp_target - d.amp) * amp_slew;
      if (d.kl_w < w_target) d.kl_w = std::min(w_target, d.kl_w + w_step);
      else if (d.kl_w > w_target) d.kl_w = std::max(w_target, d.kl_w - w_step);
      if (d.kl_w > 0 && !d.st_live) {
        d.st.reset();
        d.st_live = true;
      } else if (d.kl_w == 0) {
        d.st_live = false;
      }
      metro_step(d, i);
      if (stem_blk) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(n);
        src.w = sw0 + (sw1 - sw0) * t;
        for (int k = 0; k < kStems; ++k) src.g[k] = lsb * (sg0[k] + (sg1[k] - sg0[k]) * t) * (1.0f - (sp0[k] + (sp1[k] - sp0[k]) * t));
      }
      const auto fetch = [&](const Source& sc, Stretcher& stt, float& l, float& r) {
        l = r = 0;
        if (d.kl_w < 1.0f) sc.hermite(d.pos, l, r);
        if (d.xf_left > 0 && d.kl_w < 1.0f) {
          float ol, orr;
          sc.hermite(d.xf_pos, ol, orr);
          const float t = static_cast<float>(d.xf_left) / 128.0f;
          l = l * (1.0f - t) + ol * t;
          r = r * (1.0f - t) + orr * t;
        }
        if (d.kl_w > 0.0f) {
          float sl, sr_;
          stt.next(sc, ratio, d.pos, std::fabs(d.speed) * ratio, pitch, sl, sr_);
          if (d.kl_w < 1.0f) {
            l = l * (1.0f - d.kl_w) + sl * d.kl_w;
            r = r * (1.0f - d.kl_w) + sr_ * d.kl_w;
          } else {
            l = sl;
            r = sr_;
          }
        }
      };
      float l, r;
      fetch(src, d.st, l, r);
      if (any_sep) {
        const float t = static_cast<float>(i + 1) / static_cast<float>(n);
        for (int k = 0; k < kStems; ++k) {
          if (!sep_k[k]) continue;
          if (d.kl_w > 0 && !d.stk_live[k]) {
            d.stk[k].reset();
            d.stk_live[k] = true;
          } else if (d.kl_w == 0) {
            d.stk_live[k] = false;
          }
          Source ks;
          ks.pcm = src.pcm;
          ks.frames = total;
          ks.st = d.stems;
          ks.w = 1.0f;
          ks.g[k] = lsb * (sg0[k] + (sg1[k] - sg0[k]) * t) * (sp0[k] + (sp1[k] - sp0[k]) * t);
          float kl_, kr_;
          fetch(ks, d.stk[k], kl_, kr_);
          sbuf[k][i * 2] = kl_ * d.amp * src.w;
          sbuf[k][i * 2 + 1] = kr_ * d.amp * src.w;
        }
      }
      if (d.xf_left > 0) {
        d.xf_pos += d.speed * ratio;
        --d.xf_left;
      }
      buf[i * 2] = l * d.amp;
      buf[i * 2 + 1] = r * d.amp;
      d.pos += d.speed * ratio;
      if (d.loop_active && d.speed > 0 && d.pos >= d.loop_out) {
        const double len = d.loop_out - d.loop_in;
        d.xf_pos = d.pos;
        d.xf_left = 128;
        flush_all();
        d.pos = len > 1 ? d.loop_in + std::fmod(d.pos - d.loop_out, len) : d.loop_in;
        if (d.touching) d.scratch_target -= len;
      } else if (d.loop_active && d.speed < 0 && d.pos < d.loop_in) {
        const double len = d.loop_out - d.loop_in;
        d.xf_pos = d.pos;
        d.xf_left = 128;
        d.pos = len > 1 ? d.loop_out - std::fmod(d.loop_in - d.pos, len) : d.loop_out;
        if (d.touching) d.scratch_target += len;  // else the platter chases a target outside the loop for ever
      }
      if (d.pos >= static_cast<double>(total)) {
        d.pos = static_cast<double>(total);
        if (d.playing && !d.touching) {
          d.playing = d.preview = false;
          emit(EventType::TrackEnded, di, 0, d.pos);
          target = 0;
        }
      } else if (d.pos < 0) {
        d.pos = 0;
        if (d.playing && !d.touching && d.reverse) {
          d.playing = d.preview = false;
          target = 0;
        }
      }
    }
    d.pos_prev = d.pos;
    if (d.stems) {
      if (stem_blk && sw1 > 0) stems_meter(d, pos_b0, n);
      else stems_idle(d, di, n);
      if (d.stems_drop && d.st_wmix <= 0) {
        stem_garbage.push(d.stems);
        d.stems = nullptr;
        d.stems_drop = false;
        d.stems_on = true;
        for (int k = 0; k < kStems; ++k) d.stk_live[k] = false;
      }
    }
  }

  // Meters: peak of the stem gains applied to a few frames sampled across the block's source range.
  void stems_meter(Deck& d, double p0, int n) {
    const StemSet& ss = *d.stems;
    const double span = d.pos - p0;
    float pk[kStems] = {};
    for (int j = 0; j < 16; ++j) {
      const std::int64_t k = static_cast<std::int64_t>(p0 + span * (j / 15.0));
      if (k < 0 || k >= ss.frames) continue;
      for (int s = 0; s < kStems; ++s) {
        float a, b;
        if (ss.is16()) {
          a = ss.d16()[static_cast<std::size_t>(k) * 8 + static_cast<std::size_t>(s) * 2];
          b = ss.d16()[static_cast<std::size_t>(k) * 8 + static_cast<std::size_t>(s) * 2 + 1];
        } else {
          a = static_cast<float>(ss.d32()[static_cast<std::size_t>(k) * 8 + static_cast<std::size_t>(s) * 2]);
          b = static_cast<float>(ss.d32()[static_cast<std::size_t>(k) * 8 + static_cast<std::size_t>(s) * 2 + 1]);
        }
        pk[s] = std::max(pk[s], std::max(std::fabs(a), std::fabs(b)) * ss.lsb * d.st_g[s]);
      }
    }
    const float decay = static_cast<float>(std::exp(-static_cast<double>(n) / (0.3 * sr)));
    for (int s = 0; s < kStems; ++s) d.st_meter[s] = std::max(pk[s], d.st_meter[s] * decay);
  }
  // Nothing is playing (or the stems are blended out): ramps jump to their targets, meters fall.
  void stems_idle(Deck& d, int di, int n) {
    (void)di;
    float tg[kStems];
    stem_targets(d, tg);
    const bool silent = d.amp < 1e-4f;
    const float decay = static_cast<float>(std::exp(-static_cast<double>(n) / (0.3 * sr)));
    for (int s = 0; s < kStems; ++s) {
      if (silent) d.st_g[s] = tg[s];
      d.st_meter[s] *= decay;
      sbuf_on[s] = false;
    }
    if (silent) {
      d.st_wmix = (d.stems_on && !d.stems_drop) ? 1.0f : 0.0f;
      if (d.stems_drop && d.st_wmix <= 0) {
        stem_garbage.push(d.stems);
        d.stems = nullptr;
        d.stems_drop = false;
        d.stems_on = true;
      }
    }
  }

  static constexpr double kGainTrans = 0.1;   // seconds: how long gains follow the smoother after a law / range / trim setting changes
  static constexpr double kGainTau = 0.004;   // seconds: time constant of each of the smoother's two stages
  // One sample of the smoother (two cascaded one-pole stages: no corners, no overshoot).
  static inline float gain_smooth(Deck::GainSm& s, float target, float k) {
    s.y1 += k * (target - s.y1);
    s.y2 += k * (s.y1 - s.y2);
    return s.y2;
  }
  float gain_smooth_k() const { return static_cast<float>(1.0 - std::exp(-1.0 / (kGainTau * sr))); }
  static constexpr double kEqFade = 0.016;  // seconds: crossfade between EQ filter sets after a kill-depth / crossover change
  // Smoothstep: the weights still sum to 1, and the fade has no corners that would add a click's worth of high frequencies.
  static float fade_curve(float t) {
    t = std::min(1.0f, t);
    return t * t * (3.0f - 2.0f * t);
  }
  static bool same_eq_settings(const mixer::Settings& a, const mixer::Settings& b) {
    return a.eq_kill_db == b.eq_kill_db && a.eq_boost_db == b.eq_boost_db && a.eq_low_hz == b.eq_low_hz && a.eq_high_hz == b.eq_high_hz;
  }
  // If the mixer settings that shape the EQ differ from the newest set's, start a new set (when there is room; otherwise
  // the change waits for the fade in progress, and the latest values are used then).
  void eq_follow_settings(Deck& d) {
    if (same_eq_settings(d.eq[d.eq_n - 1].st, mix) || d.eq_n >= Deck::kEqSets) return;
    const int last = d.eq_n - 1;
    const int L = std::max(1, static_cast<int>(kEqFade * sr));
    if (d.eq_n > 1) {  // freeze the weights reached so far as the new base
      const float a = fade_curve(static_cast<float>(d.eq_ramp) / static_cast<float>(L));
      for (int k = 0; k < last; ++k) d.eq_base[k] *= 1.0f - a;
      d.eq_base[last] = a;
    } else {
      d.eq_base[0] = 1;
    }
    Deck::EqSet& nw = d.eq[d.eq_n];
    nw = d.eq[last];  // coefficients and filter memory carry on
    nw.st = mix;
    nw.c_low = nw.c_mid = nw.c_high = -1;
    ++d.eq_n;
    d.eq_ramp = 0;
  }

  // Trim, three-band EQ and the filter knob, in place. Also tracks the pre-fader level.
  void process_channel(Deck& d, int di, float* buf, int n, const FxCtx& cx) {
    const float sm = 0.4f;
    d.s_trim += (d.trim - d.s_trim) * sm;
    d.s_high += (d.eq_high - d.s_high) * sm;
    d.s_mid += (d.eq_mid - d.s_mid) * sm;
    d.s_low += (d.eq_low - d.s_low) * sm;
    d.s_filter += (d.filter - d.s_filter) * sm;
    const double fs = sr;
    eq_follow_settings(d);
    for (int k = 0; k < d.eq_n; ++k) {
      Deck::EqSet& q = d.eq[k];
      if (std::fabs(d.s_low - q.c_low) > 1e-4f) low_shelf(q.low, fs, static_cast<double>(q.st.eq_low_hz), mixer::eq_db(q.st, q.c_low = d.s_low));
      if (std::fabs(d.s_mid - q.c_mid) > 1e-4f) peaking(q.mid, fs, 1000.0, 0.8, mixer::eq_db(q.st, q.c_mid = d.s_mid));
      if (std::fabs(d.s_high - q.c_high) > 1e-4f) high_shelf(q.high, fs, static_cast<double>(q.st.eq_high_hz), mixer::eq_db(q.st, q.c_high = d.s_high));
    }
    const float fk = d.color == 0 ? d.s_filter : 0.5f;  // other colour effects take the knob instead
    if (std::fabs(fk - d.c_filter) > 1e-4f) {
      const float f = d.c_filter = fk;
      const double top = std::min(20000.0, fs * 0.45);
      if (f < 0.47f) {
        low_pass(d.q_filter, fs, top * std::pow(80.0 / top, (0.47 - f) / 0.47), 1.0);
      } else if (f > 0.53f) {
        high_pass(d.q_filter, fs, std::min(top, 20.0 * std::pow(8000.0 / 20.0, (f - 0.53) / 0.47)), 1.0);
      } else {
        d.q_filter.identity();
      }
    }
    d.s_auto += (std::pow(10.0f, d.autogain_db / 20.0f) - d.s_auto) * sm;
    const float g0 = d.g_trim_prev, g1 = mixer::trim_gain(mix, d.s_trim) * d.s_auto;
    d.g_trim_prev = g1;
    float peak = 0;
    const bool gsm = d.gs_on;
    const float gk = gsm ? gain_smooth_k() : 0.0f;
    if (gsm && !d.sm_trim.run) d.sm_trim = Deck::GainSm{g0, g0, true};
    if (!gsm) d.sm_trim.run = false;
    if (d.eq_n == 1) {
      Deck::EqSet& q = d.eq[0];
      for (int i = 0; i < n; ++i) {
        const float g = gsm ? gain_smooth(d.sm_trim, g1, gk) : g0 + (g1 - g0) * (static_cast<float>(i) / static_cast<float>(n));
        for (int ch = 0; ch < 2; ++ch) {
          float x = buf[i * 2 + ch] * g;
          x = q.low.run(ch, x);
          x = q.mid.run(ch, x);
          x = q.high.run(ch, x);
          x = d.q_filter.run(ch, x);
          buf[i * 2 + ch] = x;
          peak = std::max(peak, std::fabs(x));
        }
      }
    } else {
      // EQ sets crossfading: every set filters the same input; the outputs are mixed with weights that sum to 1
      // (the sets are coherent, so a plain linear fade keeps the level steady; an equal-power one would bump by up to 3 dB)
      const int L = std::max(1, static_cast<int>(kEqFade * sr));
      const int last = d.eq_n - 1;
      for (int i = 0; i < n; ++i) {
        const float g = gsm ? gain_smooth(d.sm_trim, g1, gk) : g0 + (g1 - g0) * (static_cast<float>(i) / static_cast<float>(n));
        const float a = fade_curve(static_cast<float>(d.eq_ramp + i + 1) / static_cast<float>(L));
        for (int ch = 0; ch < 2; ++ch) {
          const float in = buf[i * 2 + ch] * g;
          float x = 0;
          for (int k = 0; k <= last; ++k) {
            Deck::EqSet& q = d.eq[k];
            const float y = q.high.run(ch, q.mid.run(ch, q.low.run(ch, in)));
            x += y * (k == last ? a : d.eq_base[k] * (1.0f - a));
          }
          x = d.q_filter.run(ch, x);
          buf[i * 2 + ch] = x;
          peak = std::max(peak, std::fabs(x));
        }
      }
      d.eq_ramp += n;
      if (d.eq_ramp >= L) {  // the newest set has taken over: drop the others
        if (last != 0) d.eq[0] = d.eq[last];
        d.eq_n = 1;
        d.eq_base[0] = 1;
        d.eq_ramp = 0;
      }
    }
    if (gsm) d.g_trim_prev = d.sm_trim.y2;
    d.peak = std::max(peak, d.peak * static_cast<float>(std::exp(-static_cast<double>(n) / (0.3 * sr))));
    if (d.color != 0) fxb[di].run_colour(buf, n, cx, d.s_filter);
  }

  // `p0` is the deck's playhead at the START of this chunk (render_deck has already moved d.pos to its end), so the beat
  // position handed to the chain is continuous from chunk to chunk whatever the sizes of the chunks.
  FxCtx make_ctx(const Deck& d, FxBus& b, int n, double p0) {
    FxCtx cx;
    cx.sr = sr;
    double bpm = d.bpm_now * d.tempo_mult;
    if (bpm <= 0) bpm = master_bpm > 0 ? master_bpm : 120.0;
    cx.bf = 60.0 / bpm * sr;
    const GridSection* s = d.trk && d.playing && !d.touching ? section_at(d) : nullptr;
    cx.beat_pos = s && s->bpm > 0 ? (p0 - s->first_beat_frame) / beat_frames(d) : b.clock;
    b.clock += n / cx.bf;
    return cx;
  }

  // Starts a slot from `from` (frames; `to` > 0 ends it there: a slice, always one-shot).
  void sampler_fire(SamplerSlot& s, float vel, double from, double to) {
    if (s.playing && !s.scratch) {
      s.tail_pos = s.pos;
      s.tail_left = 96;
      s.tail_gain = s.env;
    }
    s.scratch = false;
    s.scr_pending = 0;
    s.pos = from;
    s.seg_to = to;
    s.env = 0;
    s.vel = vel;
    s.tgt = s.vel;
    s.playing = true;
  }

  // ---- step sequencer (audio thread) ----
  static std::int64_t seq_index(double p, double swing) {
    const double pair = std::floor(p / 2.0);
    const double q = p - 2.0 * pair;
    return static_cast<std::int64_t>(pair) * 2 + (q >= 1.0 + swing ? 1 : 0);
  }
  // A pad hit while recording lands on the nearest step of the current pattern.
  void seq_record_hit(int slot, float vel, int slice) {
    if (!seq.rec || !seq.run) return;
    const std::int64_t n = static_cast<std::int64_t>(std::floor(seq.phase + 0.5));
    const int step = static_cast<int>(((n % kSeqSteps) + kSeqSteps) % kSeqSteps);
    const int v = std::clamp(static_cast<int>(std::lround(vel * kSeqVelMax)), 1, kSeqVelMax);
    seq.pat[seq.cur].cell[step][slot] = static_cast<std::uint8_t>(0x80 | v);
    seq.pat[seq.cur].slice[step][slot] = static_cast<std::uint8_t>(slice);
    ++seq.rev;
    seq.dirty = true;
  }
  // Works out which steps start inside this block and at which frame; `lead` is the deck the sampler follows.
  void seq_prepare(int n, const Deck* lead) {
    seq_nev = 0;
    StepSeq& q = seq;
    if (!q.run) {
      q.prev_locked = false;
      q.locked = false;
      return;
    }
    const GridSection* gs = lead && lead->playing && !lead->touching ? section_at(*lead) : nullptr;
    const bool locked = gs && gs->bpm > 0;
    double bpm = q.bpm_set > 0 ? q.bpm_set : (master_bpm_manual > 0 ? master_bpm_manual : 120.0);
    double p0, p1;
    if (locked) {
      const double beat = (lead->pos - gs->first_beat_frame) / beat_frames(*lead);
      p1 = (beat + (gs->bar_beat - 1)) * 4.0;
      const double est = n * (master_bpm > 0 ? master_bpm : gs->bpm) / (60.0 * sr) * 4.0;
      const double delta = p1 - q.phase;
      p0 = (q.prev_locked && !q.need_sync && delta >= 0 && delta < 1.5) ? q.phase : p1 - est;
      bpm = master_bpm > 0 ? master_bpm : gs->bpm;
    } else {
      p0 = q.phase;
      p1 = p0 + n * bpm / (60.0 * sr) * 4.0;
    }
    if (locked != q.locked) q.dirty = true;
    if (locked != q.prev_locked) q.need_sync = true;
    q.locked = locked;
    seq_bpm_now = bpm;
    const double dp = (p1 - p0) / n;
    if (q.need_sync) {
      q.last_idx = locked ? seq_index(p0, q.swing) : -1;
      if (!locked && p0 != 0) q.last_idx = seq_index(p0, q.swing);
      q.need_sync = false;
    }
    if (dp > 0 && seq_index(p0 + (n - 1) * dp, q.swing) != q.last_idx) {
      for (int i = 0; i < n; ++i) {
        const std::int64_t idx = seq_index(p0 + i * dp, q.swing);
        if (idx == q.last_idx) continue;
        const bool fwd = idx > q.last_idx && idx - q.last_idx <= 2;
        q.last_idx = idx;
        if (!fwd) continue;
        const int step = static_cast<int>(((idx % kSeqSteps) + kSeqSteps) % kSeqSteps);
        if (step == 0 && q.queued >= 0) {
          q.cur = q.queued;
          q.queued = -1;
        }
        q.step = step;
        q.dirty = true;
        for (int k = 0; k < kSamplerSlots; ++k) {
          const std::uint8_t cell = q.pat[q.cur].cell[step][k];
          if ((cell & 0x80) == 0 || seq_nev >= 160) continue;
          seq_ev[seq_nev++] = {i, k, static_cast<float>(cell & 0x7F) / kSeqVelMax, q.pat[q.cur].slice[step][k]};
        }
      }
    }
    q.phase = p1;
    q.prev_locked = locked;
  }
  double seq_bpm_now = 120;

  void render_sampler(float* master, int n) {
    const float lg = level_gain(sampler_level);
    for (int k = 0; k < kSamplerSlots; ++k) {
      SamplerSlot& s = sampler_slots[k];
      if (!s.s || !s.s->audio) continue;
      int e = 0;
      while (e < seq_nev && seq_ev[e].slot != k) ++e;
      if (!s.playing && e >= seq_nev) continue;
      const TrackAudio& a = *s.s->audio;
      const std::int64_t total = static_cast<std::int64_t>(a.frames);
      const double rate = (s.sync && s.s->bpm > 0 && master_bpm > 0) ? std::clamp(master_bpm / s.s->bpm, 0.5, 2.0) : 1.0;
      const double step = static_cast<double>(a.sample_rate) / sr * rate;
      const float g = level_gain(s.gain) * s.s->gain * lg;
      const double scr_step = s.scratch ? s.scr_pending / n : 0.0;
      s.scr_pending = 0;
      for (int i = 0; i < n; ++i) {
        while (e < seq_nev && seq_ev[e].frame <= i) {
          const int sl = seq_ev[e].slice - 1;
          if (sl >= 0 && sl < s.slices) {  // a step on a slice (a slot sliced differently since falls back to the whole sample)
            s.slice = static_cast<std::uint8_t>(sl);
            sampler_fire(s, std::max(seq_ev[e].vel, 0.01f), std::floor(static_cast<double>(total) * sl / s.slices),
                         std::floor(static_cast<double>(total) * (sl + 1) / s.slices));
          } else {
            sampler_fire(s, std::max(seq_ev[e].vel, 0.01f), 0, 0);
          }
          ++e;
          while (e < seq_nev && seq_ev[e].slot != k) ++e;
        }
        if (!s.playing) continue;
        if (s.env < s.tgt) s.env = std::min(s.tgt, s.env + 1.0f / 96.0f);
        else if (s.env > s.tgt) s.env = std::max(s.tgt, s.env - 1.0f / 256.0f);
        if (s.tgt == 0 && s.env == 0) {
          s.playing = false;
          s.scratch = false;
          continue;
        }
        if (s.scratch) {  // driven by position deltas: a still platter is silent
          const float want = std::fabs(scr_step) > 1e-9 ? 1.0f : 0.0f;
          s.scr_gain += std::clamp(want - s.scr_gain, -1.0f / 64.0f, 1.0f / 64.0f);
          s.pos = std::clamp(s.pos + scr_step, 0.0, static_cast<double>(std::max<std::int64_t>(total - 1, 0)));
          float l, r;
          read_frame(a.data(), total, s.pos, l, r);
          master[i * 2] += l * s.env * s.scr_gain * g;
          master[i * 2 + 1] += r * s.env * s.scr_gain * g;
          continue;
        }
        const double end = s.seg_to > 0 ? s.seg_to : static_cast<double>(total);
        float fade = 1.0f;
        if (s.seg_to > 0) fade = static_cast<float>(std::clamp((end - s.pos) / (64.0 * std::max(step, 1e-6)), 0.0, 1.0));
        float l, r;
        read_frame(a.data(), total, s.pos, l, r);
        master[i * 2] += l * s.env * g * fade;
        master[i * 2 + 1] += r * s.env * g * fade;
        if (s.tail_left > 0) {
          float tl, tr;
          read_frame(a.data(), total, s.tail_pos, tl, tr);
          const float tg = s.tail_gain * static_cast<float>(s.tail_left) / 96.0f * g;
          master[i * 2] += tl * tg;
          master[i * 2 + 1] += tr * tg;
          s.tail_pos += step;
          --s.tail_left;
        }
        s.pos += step;
        if (s.pos >= end) {
          if (s.seg_to > 0) {
            s.playing = false;
            s.env = 0;
            s.tgt = 0;
          } else if (s.loop) {
            s.pos = std::fmod(s.pos, static_cast<double>(std::max<std::int64_t>(total, 1)));
          } else {
            s.tgt = 0;
          }
        }
      }
    }
  }

  // A damaged float file can hold NaN / Inf; one such sample would stay in the filter and effect memory for good.
  static void scrub(float* b, int n) {
    for (int i = 0; i < n * 2; ++i)
      if (!std::isfinite(b[i])) b[i] = 0;
  }

  void render_chunk(float* out, int n) {
    float master[kChunk * 2];
    float cue[kChunk * 2];
    float buf[kChunk * 2];
    advance_ramps(n);
    std::memset(master, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
    std::memset(cue, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
    std::memset(click_bus, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
    const float inv_n = 1.0f / static_cast<float>(n);
    double pos0[kMaxDecks];
    for (int di = 0; di < kMaxDecks; ++di) pos0[di] = decks[di].pos;
    for (Deck& d : decks) {
      if (!d.trk || !d.playing) d.air = 0;
      else if (!d.air) d.air = ++air_last;
    }

    for (int di = 0; di < kMaxDecks; ++di) {
      Deck& d = decks[di];
      d.gs_on = d.gs_left > 0;
      if (d.gs_on) d.gs_left -= n;
      else d.sm_master.run = d.sm_tail.run = false;
      const float gsk = d.gs_on ? gain_smooth_k() : 0.0f;
      if (!d.trk) {
        d.peak = 0;
        d.g_master_prev = 0;
        if (!fxb[di].busy() && !chains[di].busy()) continue;
        std::memset(buf, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));  // let effect tails ring out
        const FxCtx cx = make_ctx(d, fxb[di], n, pos0[di]);
        chains[di].run(buf, n, cx, fx_garbage);
        if (!d.cue_only)
        {
          const float tg1 = mixer::fader_gain(mix, d.fader), tg0 = d.g_tail_prev < 0 ? tg1 : d.g_tail_prev;
          if (d.gs_on && !d.sm_tail.run) d.sm_tail = Deck::GainSm{tg0, tg0, true};
          for (int i = 0; i < n; ++i) {
            const float tg = d.gs_on ? gain_smooth(d.sm_tail, tg1, gsk) : tg0 + (tg1 - tg0) * (static_cast<float>(i) * inv_n);
            master[i * 2] += buf[i * 2] * tg;
            master[i * 2 + 1] += buf[i * 2 + 1] * tg;
          }
          d.g_tail_prev = d.gs_on ? d.sm_tail.y2 : tg1;
        }
        continue;
      }
      d.g_tail_prev = -1;
      render_deck(d, di, buf, n);
      scrub(buf, n);
      const FxCtx cx = make_ctx(d, fxb[di], n, pos0[di]);
      if (d.stems) {
        for (int k = 0; k < kStems; ++k) {
          if (!sbuf_on[k]) continue;
          scrub(sbuf[k], n);
          chains[fx_target_stem(di, k)].run(sbuf[k], n, cx, fx_garbage);
          for (int i = 0; i < n * 2; ++i) buf[i] += sbuf[k][i];
          float pk = 0;
          for (int i = 0; i < n * 2; ++i) pk = std::max(pk, std::fabs(sbuf[k][i]));
          d.st_meter[k] = std::max(d.st_meter[k], pk);
        }
      }
      process_channel(d, di, buf, n, cx);
      chains[di].run(buf, n, cx, fx_garbage);
      const float xf = (di % 2 == 0) ? mixer::crossfader_gain(mix, 1.0f - crossfader) : mixer::crossfader_gain(mix, crossfader);
      const float gm1 = d.cue_only ? 0.0f : mixer::fader_gain(mix, d.fader) * xf, gm0 = d.cue_only ? 0.0f : d.g_master_prev;  // cue-only: silent from the first sample
      const float gc1 = d.pfl ? 1.0f : 0.0f, gc0 = d.g_cue_prev;
      if (d.gs_on && !d.sm_master.run) d.sm_master = Deck::GainSm{gm0, gm0, true};
      d.g_cue_prev = gc1;
      for (int i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) * inv_n;
        const float gm = d.gs_on ? gain_smooth(d.sm_master, gm1, gsk) : gm0 + (gm1 - gm0) * t, gc = gc0 + (gc1 - gc0) * t;
        master[i * 2] += buf[i * 2] * gm;
        master[i * 2 + 1] += buf[i * 2 + 1] * gm;
        cue[i * 2] += buf[i * 2] * gc;
        cue[i * 2 + 1] += buf[i * 2 + 1] * gc;
      }
      d.g_master_prev = d.gs_on ? d.sm_master.y2 : gm1;
    }

    // pre-listen: headphones only (the master only when asked), linear interpolation like a deck, short fades at start / stop
    {
      std::memset(prev_bus, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
      bool heard = false;
      if (pv.old) {  // about 80 ms from full level to silence
        const TrackAudio& a = *pv.old->audio;
        const double ratio = static_cast<double>(a.sample_rate) / sr;
        const std::int64_t total = static_cast<std::int64_t>(a.frames);
        const float decay = static_cast<float>(std::exp(-1.0 / (0.012 * sr)));
        for (int i = 0; i < n; ++i) {
          float l = 0, r = 0;
          if (pv.old_pos < static_cast<double>(total)) read_frame(a.data(), total, pv.old_pos, l, r);
          prev_bus[i * 2] = l * pv.old_amp * pv.level;
          prev_bus[i * 2 + 1] = r * pv.old_amp * pv.level;
          pv.old_amp *= decay;
          pv.old_pos += ratio;
        }
        heard = true;
        if (pv.old_amp <= 1e-3f) {
          garbage.push(pv.old);
          pv.old = nullptr;
        }
      }
      if (pv.trk && (pv.playing || pv.amp > 1e-4f)) {
        const TrackAudio& a = *pv.trk->audio;
        const double ratio = static_cast<double>(a.sample_rate) / sr;
        const std::int64_t total = static_cast<std::int64_t>(a.frames);
        const float slew = static_cast<float>(1.0 - std::exp(-1.0 / (0.005 * sr)));
        for (int i = 0; i < n; ++i) {
          pv.amp += ((pv.playing ? 1.0f : 0.0f) - pv.amp) * slew;
          float l = 0, r = 0;
          if (pv.pos < static_cast<double>(total)) read_frame(a.data(), total, pv.pos, l, r);
          prev_bus[i * 2] += l * pv.amp * pv.level;
          prev_bus[i * 2 + 1] += r * pv.amp * pv.level;
          if (pv.playing) {
            pv.pos += ratio;
            if (pv.pos >= static_cast<double>(total)) {
              pv.pos = static_cast<double>(total);
              pv.playing = false;
            }
          }
        }
        heard = true;
        if (pv.drop && pv.amp <= 1e-3f) {
          garbage.push(pv.trk);
          pv.trk = nullptr;
          pv.pos = 0;
          pv.amp = 0;
          pv.drop = false;
        }
      } else if (pv.trk && pv.drop) {
        garbage.push(pv.trk);
        pv.trk = nullptr;
        pv.pos = 0;
        pv.drop = false;
      }
      if (heard && pv.master)
        for (int i = 0; i < n * 2; ++i) master[i] += prev_bus[i];
    }

    // master tempo: the manual value, else the first playing deck
    master_bpm = master_bpm_manual;
    const Deck* lead = nullptr;
    for (const Deck& d : decks)
      if (d.trk && d.playing && d.bpm_now > 0) { lead = &d; break; }
    if (master_bpm <= 0 && lead) master_bpm = lead->bpm_now * lead->tempo_mult;
    seq_prepare(n, lead);
    FxCtx mcx;  // master tempo context: master bus, sampler and microphone chains
    {
      mcx.sr = sr;
      const double bpm = master_bpm > 0 ? master_bpm : 120.0;
      mcx.bf = 60.0 / bpm * sr;
      const GridSection* s = lead ? section_at(*lead) : nullptr;
      mcx.beat_pos = s && s->bpm > 0 ? (pos0[lead - decks] - s->first_beat_frame) / beat_frames(*lead) : master_clock;
      master_clock += n / mcx.bf;
    }
    if (chains[kFxTargetSampler].active()) {  // the sampler bus has its own chain: render it apart, then mix it in
      float sb[kChunk * 2];
      std::memset(sb, 0, sizeof(float) * 2 * static_cast<std::size_t>(n));
      render_sampler(sb, n);
      scrub(sb, n);
      chains[kFxTargetSampler].run(sb, n, mcx, fx_garbage);
      for (int i = 0; i < n * 2; ++i) master[i] += sb[i];
    } else {
      render_sampler(master, n);
    }
    scrub(master, n);
    chains[kFxMaster].run(master, n, mcx, fx_garbage);

    // microphone channel: its own clock-joined input (or the offline feed), processed, mixed into the master bus
    float micb[kChunk * 2], duck[kChunk];
    {
      float raw[kChunk * 2];
      const float* src = nullptr;
      if (inject_in) {
        src = inject_in;
      } else if (mic_open.load(std::memory_order_acquire)) {
        mic_in_use.store(true, std::memory_order_seq_cst);
        if (mic_open.load(std::memory_order_seq_cst)) {
          mic_in.pull(raw, n);
          src = raw;
        }
        mic_in_use.store(false, std::memory_order_release);
      }
      mic.process(src, micb, duck, n);
      chains[kFxTargetMic].run(micb, n, mcx, fx_garbage);
    }
    const float mon1 = mic.monitor ? 1.0f : 0.0f, mon0 = mic_mon_prev;
    mic_mon_prev = mon1;

    const float mg1 = level_gain(master_level), mg0 = g_master_prev;
    const float hg1 = level_gain(head_level), hg0 = g_head_prev;
    g_master_prev = mg1;
    g_head_prev = hg1;
    s_head_mix += (head_mix - s_head_mix) * 0.4f;
    const float hp_mix = s_head_mix;
    float pl = 0, pr = 0;
    float tap_pre[kChunk * 2], tap_post[kChunk * 2];
    for (int i = 0; i < n; ++i) {
      const float t = static_cast<float>(i) * inv_n;
      const float mg = mg0 + (mg1 - mg0) * t, hg = hg0 + (hg1 - hg0) * t;
      const float dk = duck[i];
      const float mixl = master[i * 2] * dk + micb[i * 2], mixr = master[i * 2 + 1] * dk + micb[i * 2 + 1];
      const float ml = soft_clip(mixl * mg), mr = soft_clip(mixr * mg);
      const float mn = mon0 + (mon1 - mon0) * t;
      float* frame = out + static_cast<std::size_t>(i) * static_cast<std::size_t>(channels);
      tap_pre[i * 2] = mixl * mg;
      tap_pre[i * 2 + 1] = mixr * mg;
      tap_post[i * 2] = ml;
      tap_post[i * 2 + 1] = mr;
      frame[master_ch] = ml;
      frame[master_ch + 1] = mr;
      if (phones_ch >= 0) {
        frame[phones_ch] = soft_clip((cue[i * 2] * (1 - hp_mix) + master[i * 2] * hp_mix + micb[i * 2] * mn + click_bus[i * 2] * metro_level + (pv.master ? 0.0f : prev_bus[i * 2])) * hg);
        frame[phones_ch + 1] = soft_clip((cue[i * 2 + 1] * (1 - hp_mix) + master[i * 2 + 1] * hp_mix + micb[i * 2 + 1] * mn + click_bus[i * 2 + 1] * metro_level + (pv.master ? 0.0f : prev_bus[i * 2 + 1])) * hg);
      }
      pl = std::max(pl, std::fabs(ml));
      pr = std::max(pr, std::fabs(mr));
    }
    const bool rec_on = rec.recording(), stream_now = stream_on.load(std::memory_order_relaxed);
    float alt_pre[kChunk * 2], alt_post[kChunk * 2];  // taps without the microphone (and without its ducking)
    if ((rec_on && !rec_mic) || (stream_now && !stream_mic)) {
      for (int i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) * inv_n;
        const float mg = mg0 + (mg1 - mg0) * t;
        for (int c = 0; c < 2; ++c) {
          alt_pre[i * 2 + c] = master[i * 2 + c] * mg;
          alt_post[i * 2 + c] = soft_clip(alt_pre[i * 2 + c]);
        }
      }
    }
    if (rec_on) rec.push(rec_mic ? (rec_pre ? tap_pre : tap_post) : (rec_pre ? alt_pre : alt_post), static_cast<std::size_t>(n));
    if (stream_now) {
      const float* tap = stream_mic ? (stream_pre ? tap_pre : tap_post) : (stream_pre ? alt_pre : alt_post);
      const std::size_t wr = stream.push(tap, static_cast<std::size_t>(n));
      if (wr < static_cast<std::size_t>(n)) stream_dropped.fetch_add(static_cast<std::size_t>(n) - wr, std::memory_order_relaxed);
    }
    const float decay = static_cast<float>(std::exp(-static_cast<double>(n) / (0.3 * sr)));
    peak_l = std::max(pl, peak_l * decay);
    peak_r = std::max(pr, peak_r * decay);
  }

  void publish() {
    for (int di = 0; di < kMaxDecks; ++di) {
      const Deck& d = decks[di];
      DeckView v;
      v.loaded = d.trk != nullptr;
      v.playing = d.playing;
      v.sync = d.sync;
      v.pfl = d.pfl;
      v.loop_active = d.loop_active;
      v.touching = d.touching;
      v.trim = d.trim;
      v.eq_high = d.eq_high;
      v.eq_mid = d.eq_mid;
      v.eq_low = d.eq_low;
      v.filter = d.filter;
      v.fader = d.fader;
      v.tempo_range = d.tempo_range;
      v.level = d.peak;
      v.key_lock = d.keylock;
      v.key_lock_active = d.kl_w > 0;
      v.quantize = d.quantize;
      v.slip = d.slip;
      v.slip_active = d.slip_on;
      v.slip_position = d.slip_on ? d.slip_pos : -1;
      v.reverse = d.reverse;
      v.key_shift = d.key_shift;
      v.key_index = d.trk ? d.key_index : -1;
      v.key_sync_target = d.ks_target;
      v.key_sync_result = static_cast<std::uint32_t>(d.ks_result);
      v.key_sync_follow = d.ks_follow ? 1 : 0;
      v.key_sync_mode = d.ks_mode;
      v.key_sync_fine = d.ks_fine ? 1 : 0;
      v.key_sync_limit = d.ks_limit;
      v.key_pitch = static_cast<float>(deck_pitch(d, di));
      v.cue_only = d.cue_only ? 1 : 0;
      v.auto_gain_db = d.autogain_db;
      v.color_fx = d.color;
      chains[di].view_slots(v.fx);
      if (d.trk) {
        v.track_id = d.trk->track_id;
        v.position = d.pos;
        v.length = static_cast<double>(d.trk->audio->frames);
        v.sample_rate = d.trk->audio->sample_rate;
        v.speed = d.speed;
        v.tempo = d.tempo_mult - 1.0;
        v.bpm = d.bpm_now * d.tempo_mult;
        v.cue = d.cue;
        v.loop_in = d.loop_in;
        v.loop_out = d.loop_out;
        v.at_cue = !d.playing && std::fabs(d.pos - d.cue) <= v.sample_rate * 0.01;
        for (int i = 0; i < kHotCues; ++i) {
          v.hot_cue[i] = d.hot[i];
          v.hot_cue_end[i] = d.hot_end[i] > d.hot[i] ? d.hot_end[i] : -1;
        }
        v.meta_rev = d.meta_rev;
      }
      v.metronome = d.metro ? 1 : 0;
      if (d.stems) {
        v.stems_state = 2;
        v.stems_on = d.stems_on && !d.stems_drop ? 1 : 0;
        v.stems_track_id = d.stems->track_id ? d.stems->track_id : v.track_id;
        v.stems_mix = d.st_wmix;
        for (int s = 0; s < kStems; ++s) {
          if (d.st_mute[s]) v.stem_mute |= 1u << s;
          if (d.st_solo[s]) v.stem_solo |= 1u << s;
          if (d.st_iso[s]) v.stem_isolate |= 1u << s;
          if (d.st_sep[s] > 0 || chains[fx_target_stem(di, s)].wants_audio()) v.stem_fx |= 1u << s;
          v.stem_meter[s] = std::min(1.0f, d.st_meter[s]);
        }
      } else {
        v.stems_state = static_cast<std::uint32_t>(stem_state[di].load(std::memory_order_relaxed));
        for (int s = 0; s < kStems; ++s) {
          if (d.st_mute[s]) v.stem_mute |= 1u << s;
          if (d.st_solo[s]) v.stem_solo |= 1u << s;
          if (d.st_iso[s]) v.stem_isolate |= 1u << s;
        }
      }
      for (int s = 0; s < kStems; ++s) v.stem_level[s] = d.st_level[s];
      deck_views[di].write(v);
    }
    PreviewView pw;
    pw.loaded = pv.trk ? 1u : 0u;
    pw.playing = pv.playing ? 1u : 0u;
    pw.on_master = pv.master ? 1u : 0u;
    pw.level = pv.level;
    if (pv.trk) {
      pw.track_id = pv.trk->track_id;
      pw.position = pv.pos;
      pw.length = static_cast<double>(pv.trk->audio->frames);
      pw.sample_rate = pv.trk->audio->sample_rate;
    }
    preview_view.write(pw);
    MixerView m;
    m.crossfader = crossfader;
    m.head_mix = head_mix;
    m.head_level = head_level;
    m.master_level = master_level;
    m.peak_left = peak_l;
    m.peak_right = peak_r;
    chains[kFxMaster].view_slots(m.fx);
    for (int t = 0; t < kFxTargetCount; ++t) {
      if (!chains[t].used()) continue;
      FxChainInfo ci;
      chains[t].view(ci);
      chain_views[t].write(ci);
    }
    m.sampler_level = sampler_level;
    m.metro_level = metro_level;
    m.master_bpm = master_bpm;
    m.stream_enabled = stream_on.load();
    m.mic_on = mic.on;
    m.mic_monitor = mic.monitor;
    m.mic_present = mic_open.load(std::memory_order_relaxed) || inject_seen;
    m.mic_ducking = mic.ducking();
    m.mic_talkover = static_cast<std::uint8_t>(mic.talkover);
    m.mic_level = mic.level;
    m.mic_eq_low = mic.eq_low;
    m.mic_eq_high = mic.eq_high;
    m.mic_depth_db = mic.depth_db;
    m.mic_gate_db = mic.gate_db;
    m.mic_peak = mic.peak();
    m.mic_duck_db = mic.duck_db();
    for (int k = 0; k < kSamplerSlots; ++k) {
      const SamplerSlot& s = sampler_slots[k];
      SamplerView sv;
      sv.loaded = s.s != nullptr;
      sv.playing = s.playing;
      sv.loop = s.loop;
      sv.sync = s.sync;
      sv.position = s.pos;
      sv.scratching = s.scratch;
      sv.slices = static_cast<std::uint8_t>(s.slices);
      sv.slice = s.slice;
      sv.length = s.s && s.s->audio ? static_cast<double>(s.s->audio->frames) : 0;
      sampler_views[k].write(sv);
    }
    mixer_view.write(m);
    if (seq.dirty) {
      seq.dirty = false;
      StepSeqView v;
      v.rev = seq.rev;
      v.running = seq.run;
      v.recording = seq.rec;
      v.current = static_cast<std::uint8_t>(seq.cur);
      v.queued = seq.queued >= 0 ? static_cast<std::uint8_t>(seq.queued) : 0xFF;
      v.step = seq.run && seq.step >= 0 ? static_cast<std::uint8_t>(seq.step) : 0xFF;
      v.locked = seq.locked;
      v.bpm = static_cast<float>(seq.run ? seq_bpm_now : (seq.bpm_set > 0 ? seq.bpm_set : (master_bpm_manual > 0 ? master_bpm_manual : 120.0)));
      v.swing = seq.swing;
      for (int p = 0; p < kSeqPatterns; ++p) v.pattern[p] = seq.pat[p];
      seq_view.write(v);
    }
  }


  // ---- effect chains: control side (non-real-time threads; chain_mx) ---------------------------------------------
  static bool legacy_target(int t) { return (t >= 0 && t < kMaxDecks) || t == kFxMaster; }
  static int model_find(const ChainModel& m, int id) {
    for (int i = 0; i < m.count; ++i)
      if (m.unit[i].info.id == id) return i;
    return -1;
  }
  static int model_find_legacy(const ChainModel& m, int slot) {
    for (int i = 0; i < m.count; ++i)
      if (m.unit[i].info.legacy_slot == slot) return i;
    return -1;
  }
  static FxChainInfo model_info(const ChainModel& m) {
    FxChainInfo o;
    o.exists = m.exists ? 1 : 0;
    o.bypass = m.bypass ? 1 : 0;
    o.wet = m.wet;
    o.count = m.count;
    o.rev = m.rev;
    for (int i = 0; i < m.count; ++i) o.unit[i] = m.unit[i].info;
    return o;
  }
  static void info_set(FxUnitInfo& u, FxField f, double v) {
    const float x = static_cast<float>(v);
    switch (f) {
      case FxField::On: u.on = v > 0.5 ? 1 : 0; break;
      case FxField::Wet: u.wet = std::clamp(x, 0.0f, 1.0f); break;
      case FxField::Param: u.param = std::clamp(x, 0.0f, 1.0f); break;
      case FxField::Beats: u.beats = std::clamp(x, 1.0f / 16, 16.0f); break;
      case FxField::Seconds: u.seconds = v > 0 ? std::min(v, 10.0) : 0; break;
      case FxField::Param2: u.param2 = std::clamp(x, 0.0f, 1.0f); break;
      case FxField::Param3: u.param3 = std::clamp(x, 0.0f, 1.0f); break;
      default: break;
    }
  }
  bool push_cmd(const Command& c) {
    std::lock_guard<std::mutex> lock(send_mutex);
    return commands.push(c);
  }
  FxUnit* new_unit(EffectKind kind, int target, int id, int legacy, std::vector<FxUnit*>& created, ModelUnit& out) {
    FxUnit* u = fx_make_unit(kind, sr, 0x9E3779B9u + 0x85EBCA6Bu * static_cast<std::uint32_t>(target * 65536 + id));
    u->id = id;
    u->legacy = legacy;
    created.push_back(u);
    fx_unit_info(*u, out.info);
    out.ptr = u;
    return u;
  }
  // A plug-in unit: vetted (blocklist, out-of-process probe) and opened here, off the audio thread. With `strict` a failure
  // returns nullptr and `err` says why (an interactive Insert / Replace); otherwise the unit is kept unloaded, passing audio
  // through, and `err` is only a note (a preset that names a plug-in that is gone).
  FxUnit* new_plugin_unit(const std::string& plugin_id, int target, int id, int legacy, std::vector<FxUnit*>& created, ModelUnit& out,
                          bool strict, std::string& err) {
    plugins::PluginInfo info;
    std::string why;
    const bool vetted = plugin_host_vet(plugin_id, info, why);
    if (!vetted && strict) {
      err = why;
      return nullptr;
    }
    FxUnit* u = new_unit(EffectKind::Plugin, target, id, legacy, created, out);
    if (vetted) {
      if (!fx_plugin_attach(*u, info, sr, why)) {
        if (strict) {
          created.pop_back();
          delete u;
          err = why;
          return nullptr;
        }
      }
    } else {
      u->plug = new PluginSlot;
      u->plug->info.id = plugin_id;
      u->plug->error = why;
    }
    if (!why.empty() && !vetted) err += (err.empty() ? "" : "; ") + why;
    return u;
  }
  static int model_new_id(ChainModel& m) {
    for (int tries = 0; tries < 65536; ++tries) {
      const int id = m.next_id;
      m.next_id = m.next_id >= 65535 ? 1 : m.next_id + 1;
      if (model_find(m, id) < 0) return id;
    }
    return 0;
  }

  FxChainInfo chain_info(int t) {
    std::lock_guard<std::mutex> lk(chain_mx);
    const ChainModel& m = models[t];
    if (m.exists) {
      const FxChainInfo snap = chain_views[t].read();
      if (snap.exists && snap.rev == m.rev) return snap;  // what the audio thread is really running (incl. scheduled edits)
    }
    return model_info(m);
  }

  // `legacy`: the fixed slot an Insert (or a Replace of a unit that has none) tags the unit with, -1 for none.
  bool chain_edit(const FxChainEdit& e, FxChainResult& r, int legacy = -1) {
    r = FxChainResult{};
    if (!fx_target_valid(e.target)) {
      r.error = "no such effect chain";
      return false;
    }
    const int t = e.target;
    if (e.verb == FxChainVerb::Get || e.verb == FxChainVerb::Save) {
      r.info = chain_info(t);
      if (e.verb == FxChainVerb::Save) {
        FxPresetExtra extra;
        {
          std::lock_guard<std::mutex> lk(chain_mx);
          const ChainModel& m = models[t];
          for (int i = 0; i < m.count && i < kFxChainMax; ++i)
            if (m.unit[i].ptr && m.unit[i].ptr->kind == EffectKind::Plugin && m.unit[i].ptr->plug) extra.plugin_id[i] = m.unit[i].ptr->plug->info.id;
        }
        r.text = fx_chain_to_json(r.info, &extra);
      }
      r.ok = true;
      return true;
    }
    if (static_cast<int>(e.verb) >= static_cast<int>(FxChainVerb::Count)) {
      r.error = "unknown chain operation";
      return false;
    }
    std::lock_guard<std::mutex> lk(chain_mx);
    ChainModel& live = models[t];
    ChainModel m = live;
    std::vector<FxUnit*> created;
    bool structural = false;
    bool set_chain_after = false;
    auto fail = [&](const std::string& msg) {
      r.error = msg;
      for (FxUnit* u : created) delete u;
      r.info = model_info(live);
      r.ok = false;
      return false;
    };
    const auto kind_ok = [](EffectKind k) { return k != EffectKind::None && static_cast<int>(k) < static_cast<int>(EffectKind::Count); };
    switch (e.verb) {
      case FxChainVerb::Insert: {
        if (!kind_ok(e.kind)) return fail("unknown effect");
        if (m.count >= kFxChainMax) return fail("a chain holds at most 8 effects");
        const int id = model_new_id(m);
        if (!id) return fail("no free unit id");
        const int pos = e.pos < 0 || e.pos > m.count ? m.count : e.pos;
        ModelUnit mu;
        FxUnit* u;
        if (e.kind == EffectKind::Plugin) {
          std::string perr;
          u = new_plugin_unit(e.text, t, id, legacy, created, mu, true, perr);
          if (!u) return fail(perr);
        } else {
          u = new_unit(e.kind, t, id, legacy, created, mu);
        }
        if (e.value > 0.5) {
          fx_unit_set(*u, FxField::On, 1);
          fx_unit_info(*u, mu.info);
        }
        for (int i = m.count; i > pos; --i) m.unit[i] = m.unit[i - 1];
        m.unit[pos] = mu;
        ++m.count;
        r.id = id;
        structural = true;
        break;
      }
      case FxChainVerb::Remove: {
        const int i = model_find(m, e.id);
        if (i < 0) return fail("no such effect in the chain");
        for (int k = i; k + 1 < m.count; ++k) m.unit[k] = m.unit[k + 1];
        --m.count;
        structural = true;
        break;
      }
      case FxChainVerb::Move: {
        const int i = model_find(m, e.id);
        if (i < 0) return fail("no such effect in the chain");
        const int to = std::clamp(e.pos, 0, m.count - 1);
        const ModelUnit mu = m.unit[i];
        for (int k = i; k + 1 < m.count; ++k) m.unit[k] = m.unit[k + 1];
        for (int k = m.count - 1; k > to; --k) m.unit[k] = m.unit[k - 1];
        m.unit[to] = mu;
        structural = i != to;
        if (!structural) {  // nothing to do
          r.info = model_info(live);
          r.ok = true;
          return true;
        }
        break;
      }
      case FxChainVerb::Replace: {
        if (!kind_ok(e.kind)) return fail("unknown effect");
        const int i = model_find(m, e.id);
        if (i < 0) return fail("no such effect in the chain");
        const bool was_on = m.unit[i].info.on != 0;
        const int tag = m.unit[i].info.legacy_slot;
        ModelUnit mu;
        FxUnit* u;
        if (e.kind == EffectKind::Plugin) {
          std::string perr;
          u = new_plugin_unit(e.text, t, e.id, legacy >= 0 ? legacy : tag, created, mu, true, perr);
          if (!u) return fail(perr);
        } else {
          u = new_unit(e.kind, t, e.id, legacy >= 0 ? legacy : tag, created, mu);
        }
        if (was_on && legacy < 0) {
          fx_unit_set(*u, FxField::On, 1);
          fx_unit_info(*u, mu.info);
        }
        m.unit[i] = mu;
        r.id = e.id;
        structural = true;
        break;
      }
      case FxChainVerb::Clear:
        m.count = 0;
        structural = live.count > 0;
        break;
      case FxChainVerb::Load: {
        FxChainInfo spec;
        FxPresetExtra extra;
        std::string perr;
        if (!fx_chain_from_json(e.text, spec, perr, &extra)) return fail("bad preset: " + perr);
        m.count = 0;
        for (int i = 0; i < spec.count; ++i) {
          const FxUnitInfo& su = spec.unit[i];
          const int id = model_new_id(m);
          ModelUnit mu;
          FxUnit* u;
          if (su.kind == EffectKind::Plugin) {
            std::string note;
            u = new_plugin_unit(extra.plugin_id[i], t, id, -1, created, mu, false, note);
            if (!note.empty()) r.error += (r.error.empty() ? "" : "; ") + note;
          } else {
            u = new_unit(su.kind, t, id, -1, created, mu);
          }
          fx_unit_set(*u, FxField::On, su.on ? 1 : 0);
          fx_unit_set(*u, FxField::Wet, su.wet);
          fx_unit_set(*u, FxField::Param, su.param);
          fx_unit_set(*u, FxField::Param2, su.param2);
          fx_unit_set(*u, FxField::Param3, su.param3);
          fx_unit_set(*u, FxField::Beats, su.beats);
          fx_unit_set(*u, FxField::Seconds, su.seconds);
          u->wet_s = u->wet;
          u->param_s = u->param;
          u->param2_s = u->param2;
          u->param3_s = u->param3;
          fx_unit_info(*u, mu.info);
          m.unit[m.count++] = mu;
        }
        m.bypass = spec.bypass != 0;
        m.wet = spec.wet;
        structural = true;
        set_chain_after = true;
        break;
      }
      case FxChainVerb::Set: {
        const int i = model_find(m, e.id);
        if (i < 0) return fail("no such effect in the chain");
        if (e.field >= kFxFieldPluginParam) {  // a plug-in parameter: lock free on the plug-in, no command needed
          FxUnit* pu = live.unit[i].ptr;
          if (!pu || pu->kind != EffectKind::Plugin) return fail("not a plug-in");
          if (!fx_plugin_set_param(*pu, e.field - kFxFieldPluginParam, e.value)) return fail("no such plug-in parameter");
          r.id = e.id;
          r.info = model_info(live);
          r.ok = true;
          return true;
        }
        if (e.field < 0 || e.field >= static_cast<int>(FxField::Count)) return fail("unknown effect parameter");
        if (!std::isfinite(e.value)) return fail("not a number");
        Command c;
        c.op = Op::FxUnitSet;
        c.deck = static_cast<std::uint8_t>(t);
        c.i = (e.field << 16) | e.id;
        c.f = static_cast<float>(e.value);
        c.d = e.value;
        if (!push_cmd(c)) return fail("engine command queue full");
        info_set(live.unit[i].info, static_cast<FxField>(e.field), e.value);
        r.id = e.id;
        r.info = model_info(live);
        r.ok = true;
        return true;
      }
      case FxChainVerb::SetChain: {
        if ((e.field != 0 && e.field != 1) || !std::isfinite(e.value)) return fail("unknown chain parameter");
        Command c;
        c.op = Op::FxChainSet;
        c.deck = static_cast<std::uint8_t>(t);
        c.i = e.field;
        c.f = static_cast<float>(e.value);
        if (!push_cmd(c)) return fail("engine command queue full");
        if (e.field == 0) live.bypass = e.value > 0.5;
        else live.wet = std::clamp(static_cast<float>(e.value), 0.0f, 1.0f);
        live.exists = live.exists || live.bypass || live.wet != 1.0f;
        r.info = model_info(live);
        r.ok = true;
        return true;
      }
      default: return fail("unknown chain operation");
    }
    if (structural) {
      auto* st = new FxChainState;
      st->count = m.count;
      m.rev = live.rev + 1;
      st->rev = m.rev;
      for (int i = 0; i < m.count; ++i) st->unit[i] = m.unit[i].ptr;
      m.exists = true;
      Command c;
      c.op = Op::FxChainSwap;
      c.deck = static_cast<std::uint8_t>(t);
      c.chain = st;
      if (!push_cmd(c)) {
        delete st;
        return fail("engine command queue full");
      }
      if (set_chain_after) {
        Command b;
        b.op = Op::FxChainSet;
        b.deck = static_cast<std::uint8_t>(t);
        b.i = 0;
        b.f = m.bypass ? 1.0f : 0.0f;
        push_cmd(b);
        b.i = 1;
        b.f = m.wet;
        push_cmd(b);
      }
      live = m;
    }
    r.info = model_info(live);
    r.ok = true;
    return true;
  }

  bool plugin_op(const PluginOp& op, PluginOpResult& r) {
    r = PluginOpResult{};
    if (!fx_target_valid(op.target)) return r.error = "no such effect chain", false;
    if (static_cast<int>(op.kind) >= static_cast<int>(PluginOpKind::Count)) return r.error = "unknown plug-in operation", false;
    std::lock_guard<std::mutex> lk(chain_mx);
    const ChainModel& m = models[op.target];
    const int i = model_find(m, op.id);
    FxUnit* u = i >= 0 ? m.unit[i].ptr : nullptr;
    if (!u || u->kind != EffectKind::Plugin) return r.error = "that unit is not a plug-in", false;
    switch (op.kind) {
      case PluginOpKind::Info: r.data = fx_plugin_info_json(*u); r.ok = true; return true;
      case PluginOpKind::GetState: r.ok = fx_plugin_get_state(*u, r.data, r.error); return r.ok;
      case PluginOpKind::SetState: r.ok = fx_plugin_set_state(*u, op.data, r.error); return r.ok;
      case PluginOpKind::EditorOpen: r.ok = fx_plugin_editor_open(*u, op.target, op.id, r.error); return r.ok;
      case PluginOpKind::EditorClose:
        r.ok = fx_plugin_editor_close(*u);
        if (!r.ok) r.error = "the plug-in window did not close in time";
        return r.ok;
      case PluginOpKind::EditorQuery: r.data = fx_plugin_editor_json(*u); r.ok = true; return true;
      case PluginOpKind::ProgramList: r.ok = fx_plugin_programs_json(*u, r.data, r.error); return r.ok;
      case PluginOpKind::ProgramSelect: r.ok = fx_plugin_program_select(*u, op.data, r.error); return r.ok;
      case PluginOpKind::PresetList: r.ok = fx_plugin_presets_json(*u, r.data, r.error); return r.ok;
      case PluginOpKind::PresetLoad: r.ok = fx_plugin_preset_load(*u, op.data, r.error); return r.ok;
      case PluginOpKind::PresetSave: r.ok = fx_plugin_preset_save(*u, op.data, r.data, r.error); return r.ok;
      default: return r.error = "unknown plug-in operation", false;
    }
  }

  // Op::FxSelect on a fixed slot: insert, replace or remove the unit tagged with that slot.
  void legacy_select(const Command& c) {
    if (!legacy_target(c.deck) || c.i < 0 || c.i >= kFxSlots) return;
    int k = static_cast<int>(c.d);
    EffectKind kind = k > 0 && k < static_cast<int>(EffectKind::Count) ? static_cast<EffectKind>(k) : EffectKind::None;
    if (kind != EffectKind::None && (effect_info(kind)->colour || kind == EffectKind::Plugin)) kind = EffectKind::None;  // colour effects belong to Op::ColorFx
    FxChainEdit e;
    e.target = c.deck;
    FxChainResult r;
    int idx, pos = 0;
    {
      std::lock_guard<std::mutex> lk(chain_mx);
      const ChainModel& m = models[c.deck];
      idx = model_find_legacy(m, c.i);
      if (idx >= 0) {
        e.id = m.unit[idx].info.id;
      } else {
        for (int i = 0; i < m.count; ++i)
          if (m.unit[i].info.legacy_slot >= 0 && m.unit[i].info.legacy_slot < c.i) pos = i + 1;
      }
    }
    if (kind == EffectKind::None) {
      if (idx < 0) return;
      e.verb = FxChainVerb::Remove;
    } else if (idx >= 0) {
      e.verb = FxChainVerb::Replace;
      e.kind = kind;
    } else {
      e.verb = FxChainVerb::Insert;
      e.kind = kind;
      e.pos = pos;
    }
    if (!chain_edit(e, r, c.i)) DH_LOG(Warn, "effect slot %d: %s", c.i + 1, r.error.c_str());
  }
  // FxEnable / FxWet / FxParam / FxTime on a fixed slot: keep the control-side description in step.
  void legacy_update(const Command& c) {
    if (!legacy_target(c.deck) || c.i < 0 || c.i >= kFxSlots) return;
    std::lock_guard<std::mutex> lk(chain_mx);
    ChainModel& m = models[c.deck];
    const int i = model_find_legacy(m, c.i);
    if (i < 0) return;
    FxUnitInfo& u = m.unit[i].info;
    switch (c.op) {
      case Op::FxEnable: info_set(u, FxField::On, c.f > 0.5f ? 1 : 0); break;
      case Op::FxWet: info_set(u, FxField::Wet, c.f); break;
      case Op::FxParam: info_set(u, FxField::Param, c.f); break;
      case Op::FxTime:
        info_set(u, FxField::Beats, c.f);
        info_set(u, FxField::Seconds, c.d > 0 ? c.d : 0);
        break;
      default: break;
    }
  }

  void render(float* out, std::uint32_t frames, const float* mic_frames = nullptr) {
    if (timing_on) note_callback_time();
    Command c;
    while (commands.pop(c)) apply(c);
    std::memset(out, 0, sizeof(float) * frames * static_cast<std::size_t>(channels));
    std::uint32_t done = 0;
    while (done < frames) {
      int n = static_cast<int>(std::min<std::uint32_t>(kChunk, frames - done));
      if (n_clock + n_deck > 0) sched_begin_chunk(n);  // may shorten the chunk to land a trigger on its first sample
      inject_in = mic_frames ? mic_frames + static_cast<std::size_t>(done) * 2 : nullptr;
      render_chunk(out + static_cast<std::size_t>(done) * static_cast<std::size_t>(channels), n);
      done += static_cast<std::uint32_t>(n);
      clock += static_cast<std::uint64_t>(n);
    }
    inject_seen = mic_frames != nullptr;
    inject_in = nullptr;
    publish();
    clock_pub.store(clock, std::memory_order_release);
  }


  void push_tap(const float* stereo, std::size_t frames) {
    if (!input_tap_on.load(std::memory_order_acquire)) return;
    const std::size_t n = input_tap.push(stereo, frames);
    if (n < frames) input_tap_lost.fetch_add(frames - n, std::memory_order_relaxed);
  }

  // ---- microphone input (non-real-time; input_mutex held) --------------------------------------------------------
  void capture(const float* in, ma_uint32 frames) {
    float buf[256 * 2];
    const int C = cap_channels, f0 = cap_first;
    const bool st = cap_stereo;
    for (ma_uint32 done = 0; done < frames;) {
      const ma_uint32 n = std::min<ma_uint32>(256, frames - done);
      for (ma_uint32 k = 0; k < n; ++k) {
        const float* fr = in + static_cast<std::size_t>(done + k) * static_cast<std::size_t>(C) + f0;
        buf[2 * k] = fr[0];
        buf[2 * k + 1] = st ? fr[1] : fr[0];
      }
      mic_in.push(buf, n);
      push_tap(buf, n);
      done += n;
    }
    cap_pushes.fetch_add(1, std::memory_order_relaxed);
  }
  static void output_notification(const ma_device_notification* n) {
    if (n->type == ma_device_notification_type_stopped) static_cast<Impl*>(n->pDevice->pUserData)->out_stopped.store(true);
  }
  static void capture_callback(ma_device* device, void*, const void* input, ma_uint32 frames) {
    if (input) static_cast<Impl*>(device->pUserData)->capture(static_cast<const float*>(input), frames);
  }
  static void capture_notification(const ma_device_notification* n) {
    if (n->type == ma_device_notification_type_stopped) static_cast<Impl*>(n->pDevice->pUserData)->cap_stopped.store(true);
  }

  // Stops feeding the channel (waits until the output thread has left the buffer) and releases the device.
  void close_device() {
    mic_open.store(false, std::memory_order_seq_cst);
    for (int i = 0; i < 400 && mic_in_use.load(std::memory_order_acquire); ++i) std::this_thread::sleep_for(std::chrono::microseconds(500));
    if (cap_dev_ok) ma_device_uninit(&cap_dev);
    if (cap_ctx_ok) ma_context_uninit(&cap_ctx);
    cap_dev_ok = cap_ctx_ok = cap_offline = false;
    in_rate_pub.store(0);
    std::lock_guard<std::mutex> lock(name_mutex);
    in_name_pub.clear();
  }

  bool open_device(std::string& error) {
    close_device();
    cap_stopped.store(false);
    if (init_context(&cap_ctx, in_cfg.null_backend) != MA_SUCCESS) {
      error = "could not initialise the audio system";
      return false;
    }
    cap_ctx_ok = true;
    ma_device_info* infos = nullptr;
    ma_uint32 count = 0;
    ma_context_get_devices(&cap_ctx, nullptr, nullptr, &infos, &count);
    const ma_device_id* id = nullptr;
    std::string name = "system default input";
    const std::string hint = lower(in_cfg.device_hint);
    for (ma_uint32 i = 0; i < count; ++i) {
      if (!hint.empty() && lower(infos[i].name).find(hint) != std::string::npos) {
        id = &infos[i].id;
        name = infos[i].name;
        break;
      }
      if (hint.empty() && infos[i].isDefault) name = infos[i].name;
    }
    if (!hint.empty() && !id && !in_cfg.null_backend) {  // an explicit pick is never replaced by another device
      error = "input device not found: " + in_cfg.device_hint;
      close_device();
      return false;
    }
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.pDeviceID = id;
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = 0;  // the device's own layout; the wanted channel(s) are picked in the callback
    cfg.sampleRate = 0;
    cfg.periodSizeInMilliseconds = 10;
    cfg.performanceProfile = ma_performance_profile_low_latency;
    cfg.dataCallback = &Impl::capture_callback;
    cfg.notificationCallback = &Impl::capture_notification;
    cfg.pUserData = this;
    if (ma_device_init(&cap_ctx, &cfg, &cap_dev) != MA_SUCCESS) {
      error = "could not open input device: " + name;
      close_device();
      return false;
    }
    cap_dev_ok = true;
    const int have = static_cast<int>(cap_dev.capture.channels);
    const int want = std::clamp(in_cfg.channel, 0, 62), need = want + (in_cfg.stereo ? 2 : 1);
    if (need > have) {
      error = "input device " + name + " has only " + std::to_string(have) + " channel" + (have == 1 ? "" : "s");
      close_device();
      return false;
    }
    cap_channels = have;
    cap_first = want;
    cap_stereo = in_cfg.stereo;
    const std::uint32_t isr = cap_dev.sampleRate;
    const std::uint32_t period_in = cap_dev.capture.internalPeriodSizeInFrames ? cap_dev.capture.internalPeriodSizeInFrames : isr / 100;
    const std::uint32_t period_out = dev_ok && dev.playback.internalPeriodSizeInFrames ? dev.playback.internalPeriodSizeInFrames : 512;
    const double out_in_in = static_cast<double>(period_out) * isr / std::max<std::uint32_t>(sr, 8000);
    const std::size_t target = static_cast<std::size_t>(std::clamp(2.0 * period_in + 2.0 * out_in_in, 0.02 * isr, 0.1 * isr));
    mic_in.init(isr, sr, target);
    cap_pushes.store(0);
    seen_pushes = 0;
    seen_at = std::chrono::steady_clock::now();
    if (ma_device_start(&cap_dev) != MA_SUCCESS) {
      error = "could not start input device: " + name;
      close_device();
      return false;
    }
    in_rate_pub.store(isr);
    {
      std::lock_guard<std::mutex> lock(name_mutex);
      in_name_pub = name;
    }
    in_lost_pub.store(false);
    mic_open.store(true, std::memory_order_seq_cst);
    DH_LOG(Info, "input: %s, ch %d%s of %d, %u Hz, period %u, buffer %zu frames", name.c_str(), want, in_cfg.stereo ? "+1" : "", have, isr,
           period_in, target);
    return true;
  }

  // Hot-unplug and reopening, called from collect_garbage (a regular non-real-time thread).
  void poll_input() {
    std::unique_lock<std::mutex> lock(input_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    const auto now = std::chrono::steady_clock::now();
    if (cap_dev_ok) {
      const std::uint64_t pushes = cap_pushes.load(std::memory_order_relaxed);
      if (pushes != seen_pushes) {
        seen_pushes = pushes;
        seen_at = now;
      }
      if (cap_stopped.load() || now - seen_at > std::chrono::milliseconds(1500)) {
        DH_LOG(Warn, "input: %s went away; the output keeps running", in_cfg.device_hint.c_str());
        close_device();  // the output never waits for this: the channel just turns silent
        in_lost = true;
        in_lost_pub.store(true);
        retry_at = now + std::chrono::seconds(3);
      }
    } else if (in_wanted && in_lost && now >= retry_at) {
      std::string error;
      if (open_device(error)) in_lost = false;
      else retry_at = now + std::chrono::seconds(3);
    }
  }

  static std::int64_t mono_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  static void data_callback(ma_device* device, void* output, const void*, ma_uint32 frames) {
    Impl& s = *static_cast<Impl*>(device->pUserData);
    const std::int64_t t0 = mono_ns();
    if (s.test_stalled.load(std::memory_order_relaxed)) return;  // tests only: as if never called
    s.last_callback.store(t0, std::memory_order_relaxed);
    const std::uint64_t before = s.clock;
    s.render(static_cast<float*>(output), frames);
    if (const std::uint32_t every = s.test_slow_every.load(std::memory_order_relaxed); every > 0 && ++s.test_slow_n >= every) {
      s.test_slow_n = 0;  // tests only: spin (no sleep, no syscall) as a slow plug-in would
      const std::int64_t until = t0 + static_cast<std::int64_t>(s.test_slow_us.load(std::memory_order_relaxed)) * 1000;
      while (mono_ns() < until) {
      }
    }
    s.monitor.on_callback(t0, mono_ns(), frames, s.sr, before);
  }
};

Engine::Engine() : impl_(std::make_unique<Impl>()) {
  impl_->prepare_audio();
  impl_->publish();
}

Engine::~Engine() {
  stop();
  close_input();
  {
    std::lock_guard<std::mutex> lk(impl_->stem_mx);
    impl_->stem_quit = true;
  }
  impl_->stem_cv.notify_all();
  if (impl_->stem_thread.joinable()) impl_->stem_thread.join();
  Command c;
  impl_->rec.abort();
  std::unordered_set<FxUnit*> fx_units;
  std::unordered_set<FxChainState*> fx_states;
  while (impl_->commands.pop(c)) {
    delete c.track;
    delete c.sample;
    delete c.stems;
    if (c.op == Op::FxChainSwap && c.chain) {
      fx_states.insert(c.chain);
      for (int i = 0; i < c.chain->count; ++i) fx_units.insert(c.chain->unit[i]);
    }
  }
  for (const FxChainRT& rt : impl_->chains) {
    std::vector<FxUnit*> us;
    std::vector<FxChainState*> ss;
    rt.collect(us, ss);
    fx_units.insert(us.begin(), us.end());
    fx_states.insert(ss.begin(), ss.end());
  }
  {
    FxGarbage g;
    while (impl_->fx_garbage.pop(g)) {
      if (g.unit) fx_units.insert(g.unit);
      if (g.state) fx_states.insert(g.state);
    }
  }
  for (FxUnit* u : fx_units) delete u;
  for (FxChainState* st : fx_states) delete st;
  for (auto& sl : impl_->sampler_slots) delete sl.s;
  { LoadedSample* ls = nullptr; while (impl_->sample_garbage.pop(ls)) delete ls; }
  for (Deck& d : impl_->decks) {
    delete d.trk;
    delete d.stems;
  }
  delete impl_->pv.trk;
  delete impl_->pv.old;
  collect_garbage();
}

std::vector<std::string> Engine::output_devices() {
  std::vector<std::string> names;
  ma_context ctx;
  if (init_context(&ctx) != MA_SUCCESS) return names;
  ma_device_info* infos = nullptr;
  ma_uint32 count = 0;
  if (ma_context_get_devices(&ctx, &infos, &count, nullptr, nullptr) == MA_SUCCESS) {
    for (ma_uint32 i = 0; i < count; ++i) names.emplace_back(infos[i].name);
  }
  ma_context_uninit(&ctx);
  return names;
}

bool Engine::start(const OutputConfig& requested, std::string& error) {
  Impl& s = *impl_;
  // Opens the device `config` names (stops a running stream first).
  const auto open = [&](const OutputConfig& config, std::string& error) -> bool {
  stop();
  if (init_context(&s.ctx, config.null_backend) != MA_SUCCESS) {
    error = "could not initialise the audio system";
    return false;
  }
  s.ctx_ok = true;

  ma_device_info* infos = nullptr;
  ma_uint32 count = 0;
  ma_context_get_devices(&s.ctx, &infos, &count, nullptr, nullptr);
  const ma_device_id* id = nullptr;
  s.dev_name = "system default";
  const std::string hint = lower(config.device_hint);
  for (ma_uint32 i = 0; i < count; ++i) {
    if (!hint.empty() && lower(infos[i].name).find(hint) != std::string::npos) {
      id = &infos[i].id;
      s.dev_name = infos[i].name;
      break;
    }
    if (hint.empty() && infos[i].isDefault) s.dev_name = infos[i].name;
  }
  if (!hint.empty() && !id) {
    for (ma_uint32 i = 0; i < count; ++i)
      if (infos[i].isDefault) s.dev_name = infos[i].name;
  }

  ma_uint32 native_channels = 2;
  ma_device_info info;
  if (ma_context_get_device_info(&s.ctx, ma_device_type_playback, id, &info) == MA_SUCCESS) {
    for (ma_uint32 i = 0; i < info.nativeDataFormatCount; ++i)
      native_channels = std::max(native_channels, info.nativeDataFormats[i].channels);
  }

  ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
  cfg.playback.pDeviceID = id;
  cfg.playback.format = ma_format_f32;
  cfg.playback.channels = native_channels >= 4 && !config.null_backend ? std::min<ma_uint32>(native_channels, 8) : 2;
  cfg.sampleRate = 0;  // use the device's own rate
  cfg.periodSizeInFrames = config.period_frames;
  cfg.performanceProfile = ma_performance_profile_low_latency;
  cfg.dataCallback = &Impl::data_callback;
  cfg.notificationCallback = &Impl::output_notification;
  cfg.pUserData = &s;
  if (const ma_result r = ma_device_init(&s.ctx, &cfg, &s.dev); r != MA_SUCCESS) {
    error = "could not open audio device: " + s.dev_name + " (" + ma_result_description(r) + ")";
    ma_context_uninit(&s.ctx);
    s.ctx_ok = false;
    return false;
  }
  s.dev_ok = true;
  s.sr = s.dev.sampleRate;
  s.channels = static_cast<int>(s.dev.playback.channels);
  s.master_ch = config.master_channel + 1 < s.channels ? config.master_channel : 0;
  s.phones_ch = (s.channels >= 4 && config.phones_channel >= 0 && config.phones_channel + 1 < s.channels &&
                 config.phones_channel != s.master_ch)
                    ? config.phones_channel
                    : -1;
  s.prepare_audio();  // rebuild filters, stretchers and effect memory for this rate

  s.off_init = false;
  s.timing_on = true;
  {  // the buffer the device itself works in, at the callback's rate (miniaudio may split or join it)
    const ma_uint32 in_rate = s.dev.playback.internalSampleRate ? s.dev.playback.internalSampleRate : s.sr;
    s.monitor.restart(static_cast<std::uint32_t>(static_cast<std::uint64_t>(s.dev.playback.internalPeriodSizeInFrames) * s.sr / in_rate),
                      !config.null_backend);  // the null device has no clock to fall behind (it polls every 10 ms)
  }
  s.test_stalled.store(false);
  s.last_callback.store(Impl::mono_ns());
  if (ma_device_start(&s.dev) != MA_SUCCESS) {
    error = "could not start audio device: " + s.dev_name;
    stop();
    return false;
  }
  s.out_stopped.store(false);  // closing the device before this one stopped it too
  DH_LOG(Info, "audio: %s, %d ch, %u Hz, period %u, headphones %s, direct %s", s.dev_name.c_str(), s.channels,
         s.sr, s.dev.playback.internalPeriodSizeInFrames, s.phones_ch >= 0 ? "on" : "off (stereo device)",
         s.dev.playback.converter.isPassthrough ? "yes" : "no (converted)");
  return true;
  };

  if (requested.null_backend) {
    s.fallback = false;
    return open(requested, error);
  }
  // Already on the null device: leave it running (no restart, no gap) unless a real output opens now.
  if (s.fallback && !real_output_opens(requested.device_hint)) {
    error = "No audio output";
    return false;
  }
  s.fallback = false;
  if (open(requested, error)) return true;
  // No usable output (no sound card, or the sound server is gone): keep the engine, UI and API alive on the
  // null backend and report the failure; the caller's periodic device check retries the real device.
  const std::string reason = error;
  OutputConfig quiet = requested;
  quiet.null_backend = true;
  quiet.device_hint.clear();
  std::string ignored;
  if (open(quiet, ignored)) {
    s.fallback = true;
    s.dev_name = "No audio output";
    DH_LOG(Warn, "audio: %s; running on the null output until a device appears", reason.c_str());
  }
  error = "No audio output";
  return false;
}

void Engine::stop() {
  Impl& s = *impl_;
  if (s.dev_ok) ma_device_uninit(&s.dev);
  if (s.ctx_ok) ma_context_uninit(&s.ctx);
  s.dev_ok = s.ctx_ok = false;
  s.timing_on = false;
  s.fallback = false;
}

void Engine::test_drop_output() {
  if (impl_->dev_ok) ma_device_stop(&impl_->dev);
}
void Engine::test_stall_output() { impl_->test_stalled.store(true); }
bool Engine::stalled() const {
  return running() && Impl::mono_ns() - impl_->last_callback.load(std::memory_order_relaxed) > kStalledAfterNs;
}
bool Engine::running() const { return impl_->dev_ok && !impl_->fallback && !impl_->out_stopped.load(); }  // false on the null fallback: callers retry
std::string Engine::device_name() const { return impl_->dev_name; }
int Engine::output_channels() const { return impl_->channels; }
std::uint32_t Engine::sample_rate() const { return impl_->sr; }

void Engine::send(const Command& c) {
  if (c.op >= Op::FxSelect && c.op <= Op::FxParam) {  // the fixed slots are a view onto the default chain
    if (c.op == Op::FxSelect) {
      impl_->legacy_select(c);
      return;
    }
    impl_->legacy_update(c);
  }
  std::lock_guard<std::mutex> lock(impl_->send_mutex);
  if (!impl_->commands.push(c)) {
    DH_LOG(Warn, "engine command queue full; dropped a command");
    delete c.track;
    delete c.sample;
    delete c.stems;
    delete c.seq;
  }
}

bool Engine::stems_attach_set(int deck, std::unique_ptr<StemSet> set) {
  if (deck < 0 || deck >= kMaxDecks || !set) return false;
  Impl::stems_to_disk_if_wanted(*set);
  if (set->disk) {
    const DeckView dv = impl_->deck_views[deck].read();
    const std::int64_t at[2] = {static_cast<std::int64_t>(dv.position), static_cast<std::int64_t>(dv.cue)};
    set->disk->warm(at, 2);
  }
  Command c;
  c.op = Op::StemAttach;
  c.deck = static_cast<std::uint8_t>(deck);
  c.stems = set.release();
  send(c);
  return true;
}

bool Engine::stems_attach(int deck, std::int64_t track_id, const std::string& path, std::string& error) {
  Impl& s = *impl_;
  if (deck < 0 || deck >= kMaxDecks || path.empty() || path.size() > 1024) {
    error = "bad request";
    return false;
  }
  s.stem_state[deck].store(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lk(s.stem_mx);
    s.stem_jobs.push_back(Impl::StemJob{deck, track_id, path});
    if (!s.stem_thread.joinable()) {
      s.stem_thread = std::thread([this] {
        Impl& im = *impl_;
        for (;;) {
          Impl::StemJob job;
          {
            std::unique_lock<std::mutex> lk(im.stem_mx);
            im.stem_cv.wait(lk, [&] { return im.stem_quit || !im.stem_jobs.empty(); });
            if (im.stem_quit) return;
            job = std::move(im.stem_jobs.front());
            im.stem_jobs.pop_front();
          }
          auto set = std::make_unique<StemSet>();
          std::string err;
          if (!stemset_load_file(job.path, *set, err)) {
            DH_LOG(Warn, "stems: %s (%s)", err.c_str(), job.path.c_str());
            int expect = 1;
            im.stem_state[job.deck].compare_exchange_strong(expect, 3);
            continue;
          }
          set->track_id = job.track_id;
          if (set->disk) {  // streamed straight into the store: make the windows around the deck's position resident
            const DeckView dv0 = im.deck_views[job.deck].read();
            const std::int64_t at0[2] = {static_cast<std::int64_t>(dv0.position), static_cast<std::int64_t>(dv0.cue)};
            set->disk->warm(at0, 2);
          }
          // The track may still be on its way (load and attach race): wait until the deck shows it, at most a few seconds.
          for (int k = 0; k < 300 && job.track_id != 0; ++k) {
            {
              std::lock_guard<std::mutex> lk(im.stem_mx);
              if (im.stem_quit) return;
            }
            const DeckView dv = im.deck_views[job.deck].read();
            if (dv.loaded && dv.track_id == job.track_id) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
          Command c;
          c.op = Op::StemAttach;
          c.deck = static_cast<std::uint8_t>(job.deck);
          c.stems = set.release();
          send(c);
        }
      });
    }
  }
  s.stem_cv.notify_one();
  return true;
}

void Engine::load(int deck, std::unique_ptr<LoadedTrack> track) {
  if (track && track->audio) {
    // audio.track_storage = disk: the samples move to a disk-backed store (the decoded copy is freed with the old
    // LoadedTrack audio once nobody else holds it); the windows around the load position and the cues are made resident now.
    std::shared_ptr<const TrackAudio> disk_audio = track_audio_to_disk(track->audio);
    if (disk_audio != track->audio) {
      track->audio = disk_audio;
      std::int64_t at[kHotCues + 2];
      int n = 0;
      at[n++] = static_cast<std::int64_t>(track->cue_point);
      at[n++] = 0;
      for (int i = 0; i < kHotCues; ++i)
        if (track->hot_cue[i] >= 0) at[n++] = static_cast<std::int64_t>(track->hot_cue[i]);
      track->audio->disk->warm(at, n);
    }
  }
  Command c;
  c.op = Op::Load;
  c.deck = static_cast<std::uint8_t>(deck);
  c.track = track.release();
  send(c);
}

void Engine::preview_load(std::unique_ptr<LoadedTrack> track) {
  if (!track || !track->audio) return;
  Command c;
  c.op = Op::PreviewLoad;
  c.track = track.release();
  send(c);
}

PreviewView Engine::preview() const { return impl_->preview_view.read(); }

void Engine::set_track_meta(int deck, std::int64_t track_id, const TrackMeta& meta) {
  if (deck < 0 || deck >= kMaxDecks) return;
  auto t = std::make_unique<LoadedTrack>();
  t->track_id = track_id;
  t->bpm = meta.bpm;
  t->grid = meta.grid;
  t->memory_cues = meta.memory_cues;
  Command c;
  c.op = Op::ReplaceMeta;
  c.deck = static_cast<std::uint8_t>(deck);
  c.track = t.release();
  send(c);
}

EngineHealth Engine::health() const {
  const Impl& s = *impl_;
  const CallbackMonitor& m = s.monitor;
  EngineHealth h;
  h.callbacks = m.callbacks();
  h.xruns = m.xruns();
  h.late_callbacks = m.late_callbacks();
  h.callback_max_us = static_cast<double>(m.max_ns()) / 1e3;
  h.callback_mean_us = static_cast<double>(m.mean_ns()) / 1e3;
  h.callback_busy_s = static_cast<double>(m.busy_total_ns()) / 1e9;
  h.period_us = static_cast<double>(m.period_ns()) / 1e3;
  h.sample_rate = m.sample_rate() ? m.sample_rate() : s.sr;
  h.buffer_frames = m.frames();
  h.rss_bytes = process_rss_bytes();
  h.uptime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - s.born).count();
  return h;
}

void Engine::test_slow_callbacks(std::uint32_t us, std::uint32_t every) {
  impl_->test_slow_us.store(us, std::memory_order_relaxed);
  impl_->test_slow_every.store(every, std::memory_order_relaxed);
}

std::uint64_t Engine::clock_frames() const { return impl_->clock_pub.load(std::memory_order_acquire); }
double Engine::clock_seconds() const { return static_cast<double>(clock_frames()) / impl_->sr; }

std::uint64_t Engine::clock_at_wall(std::chrono::steady_clock::time_point t) const {
  const Impl& s = *impl_;
  const ClockSnap cs = s.clock_snap.read();
  if (!s.dev_ok || !cs.valid) return clock_frames();
  const double secs = std::chrono::duration<double>(t.time_since_epoch()).count() - cs.offset;
  return secs <= 0 ? 0 : static_cast<std::uint64_t>(secs * s.sr);
}

std::uint64_t Engine::schedule(const Command& c, const Schedule& when) {
  Impl& s = *impl_;
  if (c.op == Op::Load || c.op == Op::SamplerLoad || c.op == Op::FxSelect || (c.op >= Op::SchedInsert && !(c.op >= Op::SamplerSlice && c.op != Op::SeqPatternSwap)) || c.op == Op::SeqPatternSwap || c.seq || c.track || c.sample) return 0;  // FxSelect is structural: it builds an effect and cannot run on the audio thread
  if (when.kind > ScheduleKind::DeckBeat) return 0;
  if (when.kind != ScheduleKind::ClockFrame && when.deck >= kMaxDecks) return 0;
  if (when.kind == ScheduleKind::DeckBeat && when.relative && !(when.beat > 0)) return 0;
  std::lock_guard<std::mutex> lock(s.send_mutex);
  std::uint32_t slot;
  while (s.sched_free.pop(slot)) s.sched_free_slots.push_back(slot);
  if (s.sched_free_slots.empty()) return 0;
  slot = s.sched_free_slots.back();
  s.sched_free_slots.pop_back();
  const std::uint64_t id = ++s.sched_next_id;
  SchedPayload& p = s.sched_pool[slot];
  p.cmd = c;
  p.when = when;
  p.id = id;
  Command ins;
  ins.op = Op::SchedInsert;
  ins.i = static_cast<std::int32_t>(slot);
  s.sched_live[id & kLiveMask].store(id);  // before the push: the audio thread may retire it at once
  s.sched_pending.fetch_add(1);
  if (!s.commands.push(ins)) {
    s.sched_pending.fetch_sub(1);
    s.sched_live[id & kLiveMask].store(0);
    s.sched_free_slots.push_back(slot);
    return 0;
  }
  return id;
}

bool Engine::cancel(std::uint64_t id) {
  Impl& s = *impl_;
  if (id == 0) return false;
  std::lock_guard<std::mutex> lock(s.send_mutex);
  if (s.sched_live[id & kLiveMask].load() != id) return false;
  Command c;
  c.op = Op::SchedCancel;
  c.d = static_cast<double>(id);
  return s.commands.push(c);
}

std::size_t Engine::scheduled_count() const {
  const std::int64_t n = impl_->sched_pending.load();
  return n > 0 ? static_cast<std::size_t>(n) : 0;
}

void Engine::cancel_all() {
  Command c;
  c.op = Op::SchedCancelAll;
  send(c);
}

SamplerView Engine::sampler(int slot) const { return impl_->sampler_views[std::clamp(slot, 0, kSamplerSlots - 1)].read(); }

void Engine::sampler_load(int slot, std::unique_ptr<LoadedSample> sample) {
  Command c;
  c.op = Op::SamplerLoad;
  c.deck = static_cast<std::uint8_t>(std::clamp(slot, 0, 255));
  c.sample = sample.release();
  send(c);
}

StepSeqView Engine::step_seq() const { return impl_->seq_view.read(); }

bool Engine::seq_pattern_set(int pattern, const std::string& text) {
  if (pattern < 0 || pattern >= kSeqPatterns) return false;
  auto d = std::make_unique<SeqPatternData>();
  if (!seq_pattern_from_text(text, *d)) return false;
  Command c;
  c.op = Op::SeqPatternSwap;
  c.i = pattern;
  c.seq = d.release();
  send(c);
  return true;
}

bool Engine::record_open(const std::string& path, bool pre_clip, std::string& error, bool include_mic) {
  if (!impl_->rec.open(path, impl_->sr, error)) return false;
  Command c;
  c.op = Op::RecStart;
  c.f = pre_clip ? 1.0f : 0.0f;
  c.i = include_mic ? 0 : 1;
  send(c);
  return true;
}
void Engine::record_stop() {
  Command c;
  c.op = Op::RecStop;
  send(c);
}
void Engine::record_close() {
  record_stop();
  for (int i = 0; i < 400 && impl_->rec.state() != Recorder::Done && impl_->rec.state() != Recorder::Idle; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  if (impl_->rec.state() != Recorder::Done && impl_->rec.state() != Recorder::Idle) impl_->rec.abort();
  impl_->rec.close();
}
RecorderStatus Engine::recorder_status() const {
  RecorderStatus st;
  const Recorder& r = impl_->rec;
  const int s = r.state();
  st.open = s == Recorder::Armed || s == Recorder::Recording || s == Recorder::Stopping;
  st.recording = s == Recorder::Recording;
  st.finished = r.finished();
  st.error = r.error();
  st.seconds = r.seconds();
  st.dropped_frames = r.dropped();
  st.bytes = r.bytes();
  return st;
}
void Engine::stream_enable(bool on, bool pre_clip, bool include_mic) {
  Command c;
  c.op = Op::StreamEnable;
  c.i = (on ? 1 : 0) | (include_mic ? 0 : 2);
  c.f = pre_clip ? 1.0f : 0.0f;
  send(c);
}
void Engine::input_tap_enable(bool on) {
  Impl& s = *impl_;
  if (on) {
    if (s.input_tap.capacity() == 0) s.input_tap.init(std::size_t{1} << 17);  // once: the capture thread only pushes while the flag is up
    float junk[512 * 2];
    while (s.input_tap.pop(junk, 512) > 0) {
    }
    s.input_tap_lost.store(0);
  }
  s.input_tap_on.store(on, std::memory_order_release);
}
std::size_t Engine::input_tap_read(float* out, std::size_t max_frames) { return impl_->input_tap.capacity() ? impl_->input_tap.pop(out, max_frames) : 0; }
std::uint64_t Engine::input_tap_dropped() const { return impl_->input_tap_lost.load(); }
std::size_t Engine::stream_read(float* out, std::size_t max_frames) { return impl_->stream.pop(out, max_frames); }
std::uint64_t Engine::stream_dropped_frames() const { return impl_->stream_dropped.load(); }

DeckView Engine::deck(int index) const { return impl_->deck_views[std::clamp(index, 0, kMaxDecks - 1)].read(); }
MixerView Engine::mixer() const { return impl_->mixer_view.read(); }
bool Engine::poll(EngineEvent& out) { return impl_->events.pop(out); }

bool Engine::fx_chain_edit(const FxChainEdit& edit, FxChainResult& result) { return impl_->chain_edit(edit, result); }
bool Engine::plugin_op(const PluginOp& op, PluginOpResult& result) { return impl_->plugin_op(op, result); }

FxChainInfo Engine::fx_chain(int target) const {
  if (!fx_target_valid(target)) return FxChainInfo{};
  return impl_->chain_info(target);
}

void Engine::collect_garbage() {
  impl_->poll_input();
  LoadedTrack* t = nullptr;
  while (impl_->garbage.pop(t)) delete t;
  LoadedSample* ls = nullptr;
  while (impl_->sample_garbage.pop(ls)) delete ls;
  StemSet* sset = nullptr;
  while (impl_->stem_garbage.pop(sset)) delete sset;
  SeqPatternData* spd = nullptr;
  while (impl_->seq_garbage.pop(spd)) delete spd;
  FxGarbage g;
  while (impl_->fx_garbage.pop(g)) {
    delete g.unit;
    delete g.state;
  }
}

void Engine::configure_offline(std::uint32_t sample_rate, int channels) {
  impl_->sr = sample_rate;
  impl_->channels = channels;
  impl_->master_ch = 0;
  impl_->phones_ch = channels >= 4 ? 2 : -1;
  impl_->prepare_audio();
}

void Engine::render(float* out, std::uint32_t frames) { impl_->render(out, frames); }

// ---- microphone input ------------------------------------------------------------------------------------------
bool Engine::open_input(const InputConfig& config, std::string& error) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> lock(s.input_mutex);
  s.in_cfg = config;
  s.in_cfg.channel = std::clamp(config.channel, 0, 62);
  s.in_wanted = true;
  s.in_lost = false;
  s.in_lost_pub.store(false);
  error.clear();
  if (s.open_device(error)) return true;
  // The device is not there (yet): keep trying quietly, like a hot-unplugged one.
  s.in_lost = true;
  s.in_lost_pub.store(true);
  s.retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  return false;
}

void Engine::close_input() {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> lock(s.input_mutex);
  s.in_wanted = false;
  s.in_lost = false;
  s.in_lost_pub.store(false);
  s.close_device();
}

std::vector<std::string> Engine::input_devices() {
  std::vector<std::string> names;
  ma_context ctx;
  if (init_context(&ctx) != MA_SUCCESS) return names;
  ma_device_info* infos = nullptr;
  ma_uint32 count = 0;
  if (ma_context_get_devices(&ctx, nullptr, nullptr, &infos, &count) == MA_SUCCESS)
    for (ma_uint32 i = 0; i < count; ++i) names.emplace_back(infos[i].name);
  ma_context_uninit(&ctx);
  return names;
}

InputStatus Engine::input_status() const {
  const Impl& s = *impl_;
  InputStatus st;
  st.open = s.mic_open.load(std::memory_order_acquire);
  st.lost = s.in_lost_pub.load();
  st.sample_rate = s.in_rate_pub.load();
  if (st.open && s.mic_in.in_rate() > 0) st.latency_ms = 1000.0 * static_cast<double>(s.mic_in.fill_frames()) / s.mic_in.in_rate();
  st.underruns = s.mic_in.underruns();
  st.overruns = s.mic_in.overruns();
  {
    std::lock_guard<std::mutex> lock(const_cast<Impl&>(s).name_mutex);
    st.name = s.in_name_pub;
  }
  return st;
}

void Engine::configure_offline_input(std::uint32_t input_sample_rate) {
  Impl& s = *impl_;
  std::lock_guard<std::mutex> lock(s.input_mutex);
  s.close_device();
  s.mic_in.init(input_sample_rate, s.sr, static_cast<std::size_t>(0.03 * input_sample_rate));
  s.cap_offline = true;
  s.in_rate_pub.store(input_sample_rate);
  {
    std::lock_guard<std::mutex> nl(s.name_mutex);
    s.in_name_pub = "offline input";
  }
  s.mic_open.store(true, std::memory_order_seq_cst);
}

std::size_t Engine::feed_input(const float* interleaved_stereo, std::size_t frames) {
  Impl& s = *impl_;
  s.mic_in.push(interleaved_stereo, frames);
  s.push_tap(interleaved_stereo, frames);
  return frames;
}

void Engine::render_with_input(float* out, const float* in, std::uint32_t frames) { impl_->render(out, frames, in); }


}  // namespace deckhand

namespace deckhand {

namespace {
FxChainEdit edit_of(FxChainVerb v, int target) {
  FxChainEdit e;
  e.verb = v;
  e.target = target;
  return e;
}
}  // namespace

void IEngine::stems_detach(int deck) {
  Command c;
  c.op = Op::StemDetach;
  c.deck = static_cast<std::uint8_t>(deck);
  send(c);
}
void IEngine::stem_set(int deck, int stem, StemField field, double value) {
  Command c;
  c.op = Op::StemParam;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = (stem << 8) | static_cast<int>(field);
  c.f = static_cast<float>(value);
  send(c);
}
void IEngine::stem_preset(int deck, StemPresetId p) {
  Command c;
  c.op = Op::StemPreset;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = static_cast<int>(p);
  send(c);
}
void IEngine::set_track_key(int deck, int key_index) {
  Command c;
  c.op = Op::TrackKey;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = key_index;
  send(c);
}
void IEngine::key_match(int deck) {
  Command c;
  c.op = Op::KeyMatch;
  c.deck = static_cast<std::uint8_t>(deck);
  send(c);
}
void IEngine::key_follow(int deck, int on) {
  Command c;
  c.op = Op::KeyFollow;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = on;
  send(c);
}
// ---- sampler: slices, scratch, step sequencer (protocol 8) ------------------------------------------------------
std::string seq_pattern_to_text(const SeqPatternData& p) {
  static const char* hex = "0123456789abcdef";
  std::string t = "dhseq1";
  for (int st = 0; st < kSeqSteps; ++st) {
    t += ';';
    unsigned mask = 0;
    for (int k = 0; k < kSamplerSlots; ++k)
      if (p.cell[st][k] & 0x80) mask |= 1u << k;
    if (!mask) {
      t += '-';
      continue;
    }
    for (int sh = 12; sh >= 0; sh -= 4) t += hex[(mask >> sh) & 15u];
    t += ':';
    for (int k = 0; k < kSamplerSlots; ++k) {
      if (!(mask & (1u << k))) continue;
      const int v = std::clamp(p.cell[st][k] & 0x7F, 1, kSeqVelMax);
      t += hex[v >> 4];
      t += hex[v & 15];
      const int sl = p.slice[st][k];
      if (sl >= 1 && sl <= 16) {
        t += '@';
        t += hex[sl - 1];
      }
    }
  }
  return t;
}

bool seq_pattern_from_text(const std::string& text, SeqPatternData& out) {
  const auto hv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  SeqPatternData d;
  std::size_t at = 0;
  const auto next = [&]() -> std::string {
    const std::size_t e = text.find(';', at);
    std::string tok = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
    at = e == std::string::npos ? text.size() + 1 : e + 1;
    return tok;
  };
  if (text.size() > 2000 || next() != "dhseq1") return false;
  for (int st = 0; st < kSeqSteps; ++st) {
    if (at > text.size()) return false;
    const std::string tok = next();
    if (tok == "-") continue;
    if (tok.size() < 6 || tok[4] != ':') return false;
    unsigned mask = 0;
    for (int j = 0; j < 4; ++j) {
      const int h = hv(tok[static_cast<std::size_t>(j)]);
      if (h < 0) return false;
      mask = mask << 4 | static_cast<unsigned>(h);
    }
    std::size_t pos = 5;
    for (int k = 0; k < kSamplerSlots; ++k) {
      if (!(mask & (1u << k))) continue;
      if (pos + 2 > tok.size()) return false;
      const int hi = hv(tok[pos]), lo = hv(tok[pos + 1]);
      if (hi < 0 || lo < 0) return false;
      const int v = hi * 16 + lo;
      if (v < 1 || v > kSeqVelMax) return false;
      d.cell[st][k] = static_cast<std::uint8_t>(0x80 | v);
      pos += 2;
      if (pos < tok.size() && tok[pos] == '@') {
        if (pos + 1 >= tok.size()) return false;
        const int sl = hv(tok[pos + 1]);
        if (sl < 0) return false;
        d.slice[st][k] = static_cast<std::uint8_t>(sl + 1);
        pos += 2;
      }
    }
    if (pos != tok.size()) return false;
  }
  if (at <= text.size()) return false;  // more than 16 steps
  out = d;
  return true;
}

std::string IEngine::seq_pattern_text(int pattern) const {
  if (pattern < 0 || pattern >= kSeqPatterns) return {};
  return seq_pattern_to_text(step_seq().pattern[pattern]);
}
void IEngine::seq_run(int on) {
  Command c;
  c.op = Op::SeqRun;
  c.i = on;
  send(c);
}
void IEngine::seq_bpm(double bpm) {
  Command c;
  c.op = Op::SeqBpm;
  c.f = static_cast<float>(bpm);
  send(c);
}
void IEngine::seq_swing(double swing) {
  Command c;
  c.op = Op::SeqSwing;
  c.f = static_cast<float>(swing);
  send(c);
}
void IEngine::seq_step(int pattern, int step, int slot, bool on, float velocity, int slice) {
  if (pattern < 0 || pattern >= kSeqPatterns || step < 0 || step >= kSeqSteps || slot < 0 || slot >= kSamplerSlots) return;
  Command c;
  c.op = Op::SeqStep;
  c.deck = static_cast<std::uint8_t>(slot);
  c.i = pattern * kSeqSteps + step;
  if (slice == -2) c.i |= 1 << 8;
  else if (slice >= 0 && slice < 16) c.i |= (slice + 2) << 8;
  c.d = on ? 1.0 : 0.0;
  c.f = velocity;
  send(c);
}
void IEngine::seq_select(int pattern, bool at_next_bar) {
  Command c;
  c.op = Op::SeqSelect;
  c.i = pattern;
  c.d = at_next_bar ? 1.0 : 0.0;
  send(c);
}
void IEngine::seq_record(int on) {
  Command c;
  c.op = Op::SeqRecord;
  c.i = on;
  send(c);
}
void IEngine::seq_clear(int pattern, int slot) {
  Command c;
  c.op = Op::SeqClear;
  c.i = pattern;
  c.d = slot;
  send(c);
}
void IEngine::sampler_slice(int slot, int slices) {
  Command c;
  c.op = Op::SamplerSlice;
  c.deck = static_cast<std::uint8_t>(std::clamp(slot, 0, 255));
  c.i = slices;
  send(c);
}
void IEngine::sampler_slice_trigger(int slot, int slice, float velocity) {
  Command c;
  c.op = Op::SamplerSliceTrigger;
  c.deck = static_cast<std::uint8_t>(std::clamp(slot, 0, 255));
  c.i = slice;
  c.f = velocity;
  send(c);
}
void IEngine::sampler_scratch(int slot, int mode, double seconds) {
  Command c;
  c.op = Op::SamplerScratch;
  c.deck = static_cast<std::uint8_t>(std::clamp(slot, 0, 255));
  c.i = mode;
  c.d = seconds;
  send(c);
}

void IEngine::cue_only(int deck, int on) {
  Command c;
  c.op = Op::CueOnly;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = on;
  send(c);
}
void IEngine::key_reset(int deck) {
  Command c;
  c.op = Op::KeyReset;
  c.deck = static_cast<std::uint8_t>(deck);
  send(c);
}
void IEngine::key_sync_config(int deck, int mode, bool fine, double limit_semitones) {
  Command c;
  c.op = Op::KeySyncConfig;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = (mode ? 1 : 0) | (fine ? 0x100 : 0);
  c.f = static_cast<float>(limit_semitones);
  send(c);
}
void IEngine::stems_enable(int deck, int on) {
  Command c;
  c.op = Op::StemEnable;
  c.deck = static_cast<std::uint8_t>(deck);
  c.i = on;
  send(c);
}

int IEngine::fx_insert(int target, EffectKind kind, int pos, bool on) {
  FxChainEdit e = edit_of(FxChainVerb::Insert, target);
  e.kind = kind;
  e.pos = pos;
  e.value = on ? 1 : 0;
  FxChainResult r;
  return fx_chain_edit(e, r) ? r.id : 0;
}
bool IEngine::fx_remove(int target, int id) {
  FxChainEdit e = edit_of(FxChainVerb::Remove, target);
  e.id = id;
  FxChainResult r;
  return fx_chain_edit(e, r);
}
bool IEngine::fx_move(int target, int id, int pos) {
  FxChainEdit e = edit_of(FxChainVerb::Move, target);
  e.id = id;
  e.pos = pos;
  FxChainResult r;
  return fx_chain_edit(e, r);
}
int IEngine::fx_replace(int target, int id, EffectKind kind) {
  FxChainEdit e = edit_of(FxChainVerb::Replace, target);
  e.id = id;
  e.kind = kind;
  FxChainResult r;
  return fx_chain_edit(e, r) ? r.id : 0;
}
bool IEngine::fx_set(int target, int id, FxField field, double value) {
  FxChainEdit e = edit_of(FxChainVerb::Set, target);
  e.id = id;
  e.field = static_cast<int>(field);
  e.value = value;
  FxChainResult r;
  return fx_chain_edit(e, r);
}
bool IEngine::fx_chain_bypass(int target, bool bypass) {
  FxChainEdit e = edit_of(FxChainVerb::SetChain, target);
  e.field = 0;
  e.value = bypass ? 1 : 0;
  FxChainResult r;
  return fx_chain_edit(e, r);
}
bool IEngine::fx_chain_wet(int target, double wet) {
  FxChainEdit e = edit_of(FxChainVerb::SetChain, target);
  e.field = 1;
  e.value = wet;
  FxChainResult r;
  return fx_chain_edit(e, r);
}
bool IEngine::fx_chain_clear(int target) {
  FxChainResult r;
  return fx_chain_edit(edit_of(FxChainVerb::Clear, target), r);
}
std::string IEngine::fx_chain_save(int target) {
  FxChainResult r;
  return fx_chain_edit(edit_of(FxChainVerb::Save, target), r) ? r.text : std::string();
}
bool IEngine::fx_chain_load(int target, const std::string& json, std::string* error) {
  FxChainEdit e = edit_of(FxChainVerb::Load, target);
  e.text = json;
  FxChainResult r;
  const bool ok = fx_chain_edit(e, r);
  if (error) *error = r.error;
  return ok;
}

}  // namespace deckhand
