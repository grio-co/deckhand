// A tiny VST3 effect module for DeckHand's tests, written against the plain C API only. Built by CMake into the build
// directory as a proper bundle (never installed, never shipped).
//
// Classes: "Dh Test Gain" (component + separate controller, connected through the connection points), "Dh Test Single" (one
// object that is both component and controller). Parameters: Gain (dB), Tempo / Playing / Beat echoes (read-only, written
// by the processor through the output parameter queues from the host's process context), Link (read-only, set by the
// controller when the component's hello message arrives), Mode (3-value list), Secret (hidden) and Bypass (flag).
// State: gain and mode. Latency: 64 samples.
// Editor: the controller of "Dh Test Gain" offers a view ("editor", macOS NSView only; "Dh Test Single" has none). Its attached() puts a
// plain NSView into the parent (dh_testview_mac.mm), canResize is true with a 200x120 .. 800x600 constraint, and the module exports
// test hooks (dh_fixture_stats, dh_fixture_edit, dh_fixture_request_resize, dh_fixture_reset) so a test can read what the host did and make the
// "plug-in" act as if the user used its window (begin/perform/endEdit on the host's component handler, resizeView on its frame).
// With DH_FIXTURE_CRASH the processor writes to address 0 in process() (and the classes have other ids): the crash fixture.
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "vst3_c_api.h"

#if defined(__APPLE__)
extern "C" void* dh_fixture_nsview_create(int w, int h);                // a retained NSView of that size
extern "C" void dh_fixture_nsview_attach(void* parent, void* view);     // addSubview
extern "C" void dh_fixture_nsview_detach(void* view);                   // removeFromSuperview + release
extern "C" void dh_fixture_nsview_resize(void* view, int w, int h);
#endif

#if defined(_WIN32)
#define DH_EXPORT extern "C" __declspec(dllexport)
#else
#define DH_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

#ifdef DH_FIXTURE_CRASH
constexpr std::uint32_t kLast = 0x10;
#else
constexpr std::uint32_t kLast = 0x00;
#endif
// class ids (logical words)
#define DH_CID(n) SMTG_INLINE_UID(0xD3C4A001u, 0x4448434Bu, 0x54455354u, 0x474E0000u + (n))
const Steinberg_TUID kCidComp = DH_CID(1 + kLast), kCidCtrl = DH_CID(2 + kLast), kCidSingle = DH_CID(3 + kLast);

enum Kind { kComponent = 0, kController = 1, kSingle = 2 };
enum ParamIds : std::uint32_t { kGain = 0, kTempoEcho = 1, kLink = 2, kMode = 3, kPlayingEcho = 4, kBeatEcho = 5, kSecret = 9, kBypass = 10, kProgram = 11 };
constexpr int kNumParams = 9;
const std::uint32_t kIds[kNumParams] = {kGain, kTempoEcho, kLink, kMode, kPlayingEcho, kBeatEcho, kSecret, kBypass, kProgram};
// Programs (IUnitInfo): unit 1 "Programs" owns program list 100; the program-change parameter has three steps' worth of values.
constexpr int kProgramListId = 100, kNumPrograms = 3;
const char* const kProgramNames[kNumPrograms] = {"Flat", "Boost", "Cut"};
const double kProgramGain[kNumPrograms] = {24.0 / 36.0, 30.0 / 36.0, 12.0 / 36.0};  // normalised gain: 0 dB, +6 dB, -12 dB
const double kProgramMode[kNumPrograms] = {0.0, 1.0, 0.5};
int program_of(double norm) {
  const int i = (int)std::floor(norm * (kNumPrograms - 1) + 0.5);
  return i < 0 ? 0 : i >= kNumPrograms ? kNumPrograms - 1 : i;
}

struct Plug {
  Steinberg_Vst_IComponent comp;
  Steinberg_Vst_IAudioProcessor proc;
  Steinberg_Vst_IEditController ctrl;
  Steinberg_Vst_IConnectionPoint cp;
  Steinberg_Vst_IUnitInfo unit;
  std::atomic<int> rc;
  int kind;
  Steinberg_Vst_IHostApplication* host;
  Steinberg_Vst_IComponentHandler* handler;
  Steinberg_Vst_IConnectionPoint* peer;
  double vals[16];  // controller side: normalised by id
  double gain_norm, mode_norm;  // processor side
  bool processing;
  Steinberg_IPlugView view;  // controller only
  Steinberg_IPlugFrame* frame;
  void* nsview;
  int vw, vh;
  bool vattached;
};

Plug* from_comp(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, comp)); }
Plug* from_proc(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, proc)); }
Plug* from_ctrl(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, ctrl)); }
Plug* from_cp(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, cp)); }
Plug* from_unit(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, unit)); }
Plug* from_view(void* p) { return reinterpret_cast<Plug*>(static_cast<char*>(p) - offsetof(Plug, view)); }

bool same(const char* a, const Steinberg_TUID b) { return std::memcmp(a, b, 16) == 0; }

Steinberg_tresult plug_qi(Plug* s, const Steinberg_TUID iid, void** obj) {
  void* r = nullptr;
  const bool has_comp = s->kind != kController, has_ctrl = s->kind != kComponent, has_cp = s->kind != kSingle;
  if (same(iid, Steinberg_FUnknown_iid)) r = has_comp ? static_cast<void*>(&s->comp) : static_cast<void*>(&s->ctrl);
  else if (same(iid, Steinberg_Vst_IComponent_iid) && has_comp) r = &s->comp;
  else if (same(iid, Steinberg_Vst_IAudioProcessor_iid) && has_comp) r = &s->proc;
  else if (same(iid, Steinberg_Vst_IEditController_iid) && has_ctrl) r = &s->ctrl;
  else if (same(iid, Steinberg_Vst_IConnectionPoint_iid) && has_cp) r = &s->cp;
  else if (same(iid, Steinberg_Vst_IUnitInfo_iid) && has_ctrl) r = &s->unit;
  if (!r) {
    *obj = nullptr;
    return Steinberg_kNoInterface;
  }
  ++s->rc;
  *obj = r;
  return Steinberg_kResultOk;
}
template <Plug* (*F)(void*)>
Steinberg_tresult SMTG_STDMETHODCALLTYPE qi(void* p, const Steinberg_TUID iid, void** obj) {
  return plug_qi(F(p), iid, obj);
}
template <Plug* (*F)(void*)>
Steinberg_uint32 SMTG_STDMETHODCALLTYPE addref(void* p) {
  return (Steinberg_uint32)++F(p)->rc;
}
template <Plug* (*F)(void*)>
Steinberg_uint32 SMTG_STDMETHODCALLTYPE release(void* p) {
  Plug* s = F(p);
  const int n = --s->rc;
  if (n == 0) {
    if (s->peer) s->peer->lpVtbl->release(s->peer);
    if (s->host) reinterpret_cast<Steinberg_FUnknown*>(s->host)->lpVtbl->release(reinterpret_cast<Steinberg_FUnknown*>(s->host));
    delete s;
  }
  return (Steinberg_uint32)n;
}

void put16(Steinberg_Vst_TChar* d, const char* s, int cap = 128) {
  int i = 0;
  for (; s[i] && i < cap - 1; ++i) d[i] = (char16_t)s[i];
  d[i] = 0;
}

double gain_plain(double n) { return -24.0 + 36.0 * n; }

// ---- IComponent / IPluginBase ----------------------------------------------------------------------------------------
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_init(void* p, Steinberg_FUnknown* ctx) {
  Plug* s = from_comp(p);
  if (ctx && !s->host) {
    void* o = nullptr;
    if (ctx->lpVtbl->queryInterface(ctx, Steinberg_Vst_IHostApplication_iid, &o) == Steinberg_kResultOk) s->host = static_cast<Steinberg_Vst_IHostApplication*>(o);
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_term(void*) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_ctrl_class(void* p, Steinberg_TUID id) {
  Plug* s = from_comp(p);
  if (s->kind == kSingle) return Steinberg_kNotImplemented;
  std::memcpy(id, kCidCtrl, 16);
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_io(void*, Steinberg_Vst_IoMode) { return Steinberg_kResultOk; }
Steinberg_int32 SMTG_STDMETHODCALLTYPE c_buscount(void*, Steinberg_Vst_MediaType t, Steinberg_Vst_BusDirection d) {
  if (t != Steinberg_Vst_MediaTypes_kAudio) return 0;
  return d == Steinberg_Vst_BusDirections_kInput ? 2 : 1;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_businfo(void*, Steinberg_Vst_MediaType t, Steinberg_Vst_BusDirection d, Steinberg_int32 i, Steinberg_Vst_BusInfo* b) {
  if (t != Steinberg_Vst_MediaTypes_kAudio || i < 0 || i >= (d == Steinberg_Vst_BusDirections_kInput ? 2 : 1)) return Steinberg_kInvalidArgument;
  b->mediaType = t;
  b->direction = d;
  b->channelCount = 2;
  put16(b->name, i == 0 ? (d == Steinberg_Vst_BusDirections_kInput ? "Input" : "Output") : "Sidechain");
  b->busType = i == 0 ? Steinberg_Vst_BusTypes_kMain : Steinberg_Vst_BusTypes_kAux;
  b->flags = i == 0 ? Steinberg_Vst_BusInfo_BusFlags_kDefaultActive : 0;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_routing(void*, Steinberg_Vst_RoutingInfo*, Steinberg_Vst_RoutingInfo*) { return Steinberg_kNotImplemented; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_activate_bus(void*, Steinberg_Vst_MediaType, Steinberg_Vst_BusDirection, Steinberg_int32, Steinberg_TBool) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_active(void*, Steinberg_TBool) { return Steinberg_kResultOk; }

bool read_all(Steinberg_IBStream* st, void* d, int n) {
  Steinberg_int32 got = 0;
  return st->lpVtbl->read(st, d, n, &got) == Steinberg_kResultOk && got == n;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_set_state(void* p, Steinberg_IBStream* st) {
  Plug* s = from_comp(p);
  char magic[4];
  double g, m;
  if (!st || !read_all(st, magic, 4) || std::memcmp(magic, "DHT1", 4) != 0 || !read_all(st, &g, 8) || !read_all(st, &m, 8)) return Steinberg_kResultFalse;
  if (g == 0.4242) *static_cast<volatile int*>(nullptr) = 1;  // test hook: a state that crashes the plug-in (preset load containment)
  s->gain_norm = g;
  s->mode_norm = m;
  if (s->kind == kSingle) {
    s->vals[kGain] = g;
    s->vals[kMode] = m;
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE c_get_state(void* p, Steinberg_IBStream* st) {
  Plug* s = from_comp(p);
  Steinberg_int32 w = 0;
  const double g = s->kind == kSingle ? s->vals[kGain] : s->gain_norm, m = s->kind == kSingle ? s->vals[kMode] : s->mode_norm;
  char magic[4] = {'D', 'H', 'T', '1'};
  st->lpVtbl->write(st, magic, 4, &w);
  st->lpVtbl->write(st, const_cast<double*>(&g), 8, &w);
  st->lpVtbl->write(st, const_cast<double*>(&m), 8, &w);
  return Steinberg_kResultOk;
}

// ---- IAudioProcessor -------------------------------------------------------------------------------------------------
Steinberg_tresult SMTG_STDMETHODCALLTYPE a_set_arr(void*, Steinberg_Vst_SpeakerArrangement* ins, Steinberg_int32 ni, Steinberg_Vst_SpeakerArrangement* outs, Steinberg_int32 no) {
  return ni >= 1 && no >= 1 && ins[0] == Steinberg_Vst_SpeakerArr_kStereo && outs[0] == Steinberg_Vst_SpeakerArr_kStereo ? Steinberg_kResultOk : Steinberg_kResultFalse;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE a_get_arr(void*, Steinberg_Vst_BusDirection, Steinberg_int32 i, Steinberg_Vst_SpeakerArrangement* a) {
  if (i < 0 || i > 1) return Steinberg_kInvalidArgument;
  *a = Steinberg_Vst_SpeakerArr_kStereo;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE a_can(void*, Steinberg_int32 sz) { return sz == Steinberg_Vst_SymbolicSampleSizes_kSample32 ? Steinberg_kResultOk : Steinberg_kResultFalse; }
Steinberg_uint32 SMTG_STDMETHODCALLTYPE a_latency(void*) { return 64; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE a_setup(void*, Steinberg_Vst_ProcessSetup*) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE a_processing(void* p, Steinberg_TBool on) {
  from_proc(p)->processing = on != 0;
  return Steinberg_kResultOk;
}
Steinberg_uint32 SMTG_STDMETHODCALLTYPE a_tail(void*) { return 0; }

void out_param(Steinberg_Vst_ProcessData* d, Steinberg_Vst_ParamID id, double v) {
  if (!d->outputParameterChanges) return;
  Steinberg_int32 idx = 0;
  Steinberg_Vst_IParamValueQueue* q = d->outputParameterChanges->lpVtbl->addParameterData(d->outputParameterChanges, &id, &idx);
  if (!q) return;
  Steinberg_int32 pi = 0;
  q->lpVtbl->addPoint(q, 0, v, &pi);
}

Steinberg_tresult SMTG_STDMETHODCALLTYPE a_process(void* p, Steinberg_Vst_ProcessData* d) {
  Plug* s = from_proc(p);
  if (d->inputParameterChanges) {
    Steinberg_Vst_IParameterChanges* pc = d->inputParameterChanges;
    const int n = pc->lpVtbl->getParameterCount(pc);
    for (int i = 0; i < n; ++i) {
      Steinberg_Vst_IParamValueQueue* q = pc->lpVtbl->getParameterData(pc, i);
      if (!q) continue;
      const int pts = q->lpVtbl->getPointCount(q);
      if (pts < 1) continue;
      Steinberg_int32 off = 0;
      double v = 0;
      q->lpVtbl->getPoint(q, pts - 1, &off, &v);
      const Steinberg_Vst_ParamID id = q->lpVtbl->getParameterId(q);
      if (id == kGain) s->gain_norm = v;
      else if (id == kMode) s->mode_norm = v;
      else if (id == kProgram) {
        s->gain_norm = kProgramGain[program_of(v)];
        s->mode_norm = kProgramMode[program_of(v)];
      }
      if (s->kind == kSingle && id < 16) s->vals[id] = v;
      if (s->kind == kSingle && id == kProgram) {
        s->vals[kGain] = s->gain_norm;
        s->vals[kMode] = s->mode_norm;
      }
    }
  }
  if (d->numSamples <= 0) return Steinberg_kResultOk;
#ifdef DH_FIXTURE_CRASH
  *static_cast<volatile int*>(nullptr) = 1;
#endif
  if (d->numInputs < 1 || d->numOutputs < 1 || d->inputs[0].numChannels < 2 || d->outputs[0].numChannels < 2) return Steinberg_kInvalidArgument;
  const double lin = std::pow(10.0, gain_plain(s->gain_norm) / 20.0);
  for (int c = 0; c < 2; ++c) {
    const float* in = d->inputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32[c];
    float* out = d->outputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32[c];
    for (int i = 0; i < d->numSamples; ++i) out[i] = (float)(in[i] * lin);
  }
  if (d->processContext) {
    const Steinberg_Vst_ProcessContext* cx = d->processContext;
    if (cx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid) out_param(d, kTempoEcho, cx->tempo / 1000.0);
    out_param(d, kPlayingEcho, (cx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying) ? 1.0 : 0.0);
    if (cx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid) out_param(d, kBeatEcho, cx->projectTimeMusic / 1000.0);
  }
  return Steinberg_kResultOk;
}

// ---- IConnectionPoint ------------------------------------------------------------------------------------------------
Steinberg_tresult SMTG_STDMETHODCALLTYPE cp_connect(void* p, Steinberg_Vst_IConnectionPoint* other) {
  Plug* s = from_cp(p);
  if (s->peer) s->peer->lpVtbl->release(s->peer);
  s->peer = other;
  if (other) reinterpret_cast<Steinberg_FUnknown*>(other)->lpVtbl->addRef(other);
  if (s->kind == kComponent && other && s->host) {  // say hello through a host-made message
    void* o = nullptr;
    Steinberg_TUID mid, miid;
    std::memcpy(mid, Steinberg_Vst_IMessage_iid, 16);
    std::memcpy(miid, Steinberg_Vst_IMessage_iid, 16);
    if (s->host->lpVtbl->createInstance(s->host, mid, miid, &o) == Steinberg_kResultOk && o) {
      auto* m = static_cast<Steinberg_Vst_IMessage*>(o);
      m->lpVtbl->setMessageID(m, "hello");
      Steinberg_Vst_IAttributeList* al = m->lpVtbl->getAttributes(m);
      if (al) al->lpVtbl->setInt(al, "answer", 42);
      other->lpVtbl->notify(other, m);
      reinterpret_cast<Steinberg_FUnknown*>(m)->lpVtbl->release(reinterpret_cast<Steinberg_FUnknown*>(m));
    }
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE cp_disconnect(void* p, Steinberg_Vst_IConnectionPoint*) {
  Plug* s = from_cp(p);
  if (s->peer) s->peer->lpVtbl->release(s->peer);
  s->peer = nullptr;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE cp_notify(void* p, Steinberg_Vst_IMessage* m) {
  Plug* s = from_cp(p);
  if (!m || std::strcmp(m->lpVtbl->getMessageID(m), "hello") != 0) return Steinberg_kResultFalse;
  Steinberg_Vst_IAttributeList* al = m->lpVtbl->getAttributes(m);
  Steinberg_int64 v = 0;
  if (al && al->lpVtbl->getInt(al, "answer", &v) == Steinberg_kResultOk && v == 42) s->vals[kLink] = 1.0;
  return Steinberg_kResultOk;
}

// ---- IEditController -------------------------------------------------------------------------------------------------
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_init(void* p, Steinberg_FUnknown* ctx) {
  Plug* s = from_ctrl(p);
  if (ctx && !s->host) {
    void* o = nullptr;
    if (ctx->lpVtbl->queryInterface(ctx, Steinberg_Vst_IHostApplication_iid, &o) == Steinberg_kResultOk) s->host = static_cast<Steinberg_Vst_IHostApplication*>(o);
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_term(void*) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_set_comp_state(void* p, Steinberg_IBStream* st) {
  Plug* s = from_ctrl(p);
  char magic[4];
  double g, m;
  if (!st || !read_all(st, magic, 4) || std::memcmp(magic, "DHT1", 4) != 0 || !read_all(st, &g, 8) || !read_all(st, &m, 8)) return Steinberg_kResultFalse;
  s->vals[kGain] = g;
  s->vals[kMode] = m;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_set_state(void*, Steinberg_IBStream*) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_get_state(void*, Steinberg_IBStream* st) {
  Steinberg_int32 w = 0;
  st->lpVtbl->write(st, const_cast<char*>("CTRL"), 4, &w);
  return Steinberg_kResultOk;
}
Steinberg_int32 SMTG_STDMETHODCALLTYPE e_count(void*) { return kNumParams; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_info(void*, Steinberg_int32 i, Steinberg_Vst_ParameterInfo* pi) {
  if (i < 0 || i >= kNumParams) return Steinberg_kInvalidArgument;
  std::memset(pi, 0, sizeof *pi);
  pi->id = kIds[i];
  pi->unitId = 0;
  switch (kIds[i]) {
    case kGain: put16(pi->title, "Gain"); put16(pi->shortTitle, "Gain"); put16(pi->units, "dB"); pi->defaultNormalizedValue = 24.0 / 36.0; pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate; break;
    case kTempoEcho: put16(pi->title, "Tempo echo"); pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly; break;
    case kLink: put16(pi->title, "Link"); pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly; break;
    case kMode: put16(pi->title, "Mode"); pi->stepCount = 2; pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate | Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList; break;
    case kPlayingEcho: put16(pi->title, "Playing echo"); pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly; break;
    case kBeatEcho: put16(pi->title, "Beat echo"); pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly; break;
    case kProgram:
      put16(pi->title, "Program");
      pi->unitId = 1;
      pi->stepCount = kNumPrograms - 1;
      pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange | Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList | Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate;
      break;
    case kSecret: put16(pi->title, "Secret"); pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden; break;
    default: put16(pi->title, "Bypass"); pi->stepCount = 1; pi->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kIsBypass | Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate; break;
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_string(void* p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v, Steinberg_Vst_String128 out) {
  (void)p;
  char b[64];
  if (id == kGain) std::snprintf(b, sizeof b, "%.1f dB", gain_plain(v));
  else if (id == kMode) std::snprintf(b, sizeof b, "%s", v < 0.25 ? "Off" : v < 0.75 ? "Low" : "High");
  else if (id == kTempoEcho) std::snprintf(b, sizeof b, "%.0f BPM", v * 1000.0);
  else std::snprintf(b, sizeof b, "%.3f", v);
  put16(out, b);
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_value(void*, Steinberg_Vst_ParamID, Steinberg_Vst_TChar*, Steinberg_Vst_ParamValue*) { return Steinberg_kResultFalse; }
Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE e_n2p(void*, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
  if (id == kGain) return gain_plain(v);
  if (id == kMode) return std::floor(v * 2.0 + 0.5);
  if (id == kProgram) return std::floor(v * (kNumPrograms - 1) + 0.5);
  return v;
}
Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE e_p2n(void*, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
  if (id == kGain) return (v + 24.0) / 36.0;
  if (id == kMode) return v / 2.0;
  if (id == kProgram) return v / (kNumPrograms - 1);
  return v;
}
Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE e_get(void* p, Steinberg_Vst_ParamID id) { return id < 16 ? from_ctrl(p)->vals[id] : 0.0; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_set(void* p, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
  if (id >= 16) return Steinberg_kInvalidArgument;
  Plug* s = from_ctrl(p);
  s->vals[id] = v;
  if (id == kProgram) {  // the controller knows what a program sets
    s->vals[kGain] = kProgramGain[program_of(v)];
    s->vals[kMode] = kProgramMode[program_of(v)];
  }
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE e_handler(void* p, Steinberg_Vst_IComponentHandler* h) {
  from_ctrl(p)->handler = h;
  return Steinberg_kResultOk;
}
// ---- IUnitInfo -------------------------------------------------------------------------------------------------------
Steinberg_int32 SMTG_STDMETHODCALLTYPE u_unit_count(void*) { return 2; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_unit_info(void*, Steinberg_int32 i, Steinberg_Vst_UnitInfo* u) {
  if (i < 0 || i > 1) return Steinberg_kInvalidArgument;
  std::memset(u, 0, sizeof *u);
  u->id = i == 0 ? Steinberg_Vst_kRootUnitId : 1;
  u->parentUnitId = i == 0 ? Steinberg_Vst_kNoParentUnitId : Steinberg_Vst_kRootUnitId;
  put16(u->name, i == 0 ? "Root" : "Programs");
  u->programListId = i == 0 ? Steinberg_Vst_kNoProgramListId : kProgramListId;
  return Steinberg_kResultOk;
}
Steinberg_int32 SMTG_STDMETHODCALLTYPE u_list_count(void*) { return 1; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_list_info(void*, Steinberg_int32 i, Steinberg_Vst_ProgramListInfo* l) {
  if (i != 0) return Steinberg_kInvalidArgument;
  std::memset(l, 0, sizeof *l);
  l->id = kProgramListId;
  put16(l->name, "Factory");
  l->programCount = kNumPrograms;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_prog_name(void*, Steinberg_Vst_ProgramListID l, Steinberg_int32 i, Steinberg_Vst_String128 n) {
  if (l != kProgramListId || i < 0 || i >= kNumPrograms) return Steinberg_kInvalidArgument;
  put16(n, kProgramNames[i]);
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_prog_info(void*, Steinberg_Vst_ProgramListID, Steinberg_int32, Steinberg_Vst_CString, Steinberg_Vst_String128) { return Steinberg_kNotImplemented; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_has_pitch(void*, Steinberg_Vst_ProgramListID, Steinberg_int32) { return Steinberg_kResultFalse; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_pitch_name(void*, Steinberg_Vst_ProgramListID, Steinberg_int32, Steinberg_int16, Steinberg_Vst_String128) { return Steinberg_kResultFalse; }
Steinberg_Vst_UnitID SMTG_STDMETHODCALLTYPE u_selected(void*) { return Steinberg_Vst_kRootUnitId; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_select(void*, Steinberg_Vst_UnitID) { return Steinberg_kResultFalse; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_by_bus(void*, Steinberg_Vst_MediaType, Steinberg_Vst_BusDirection, Steinberg_int32, Steinberg_int32, Steinberg_Vst_UnitID*) { return Steinberg_kResultFalse; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE u_set_data(void*, Steinberg_int32, Steinberg_int32, Steinberg_IBStream*) { return Steinberg_kNotImplemented; }
Steinberg_Vst_IUnitInfoVtbl g_unit_vt = {&qi<from_unit>, &addref<from_unit>, &release<from_unit>, &u_unit_count, &u_unit_info, &u_list_count, &u_list_info, &u_prog_name,
                                         &u_prog_info, &u_has_pitch, &u_pitch_name, &u_selected, &u_select, &u_by_bus, &u_set_data};

// ---- the editor view -------------------------------------------------------------------------------------------------
enum Stat { kCreated, kAttached, kRemoved, kOnSize, kFrameSet, kFrameCleared, kLastW, kLastH, kResizeAccepted, kEdits, kViewReleased, kStatCount };
std::atomic<long long> g_stats[kStatCount];
Plug* g_view_plug = nullptr;  // the plug whose view is attached (last one wins)

Steinberg_tresult SMTG_STDMETHODCALLTYPE v_qi(void* p, const Steinberg_TUID iid, void** obj) {
  if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPlugView_iid)) {
    ++from_view(p)->rc;
    *obj = p;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_uint32 SMTG_STDMETHODCALLTYPE v_addref(void* p) { return (Steinberg_uint32)++from_view(p)->rc; }
Steinberg_uint32 SMTG_STDMETHODCALLTYPE v_release(void* p) {
  ++g_stats[kViewReleased];
  Plug* s = from_view(p);
  const int n = --s->rc;
  if (n == 0) {
    if (s->peer) s->peer->lpVtbl->release(s->peer);
    if (s->host) reinterpret_cast<Steinberg_FUnknown*>(s->host)->lpVtbl->release(reinterpret_cast<Steinberg_FUnknown*>(s->host));
    delete s;
  }
  return (Steinberg_uint32)n;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_supported(void*, Steinberg_FIDString type) {
#if defined(__APPLE__)
  return std::strcmp(type, "NSView") == 0 ? Steinberg_kResultTrue : Steinberg_kResultFalse;
#else
  (void)type;
  return Steinberg_kResultFalse;
#endif
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_attached(void* p, void* parent, Steinberg_FIDString type) {
  Plug* s = from_view(p);
  if (!parent || std::strcmp(type, "NSView") != 0 || s->vattached) return Steinberg_kResultFalse;
#if defined(__APPLE__)
  s->nsview = dh_fixture_nsview_create(s->vw, s->vh);
  dh_fixture_nsview_attach(parent, s->nsview);
#endif
  s->vattached = true;
  g_view_plug = s;
  ++g_stats[kAttached];
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_removed(void* p) {
  Plug* s = from_view(p);
  if (!s->vattached) return Steinberg_kResultFalse;
#if defined(__APPLE__)
  dh_fixture_nsview_detach(s->nsview);
#endif
  s->nsview = nullptr;
  s->vattached = false;
  if (g_view_plug == s) g_view_plug = nullptr;
  ++g_stats[kRemoved];
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_wheel(void*, float) { return Steinberg_kResultFalse; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_key(void*, Steinberg_char16, Steinberg_int16, Steinberg_int16) { return Steinberg_kResultFalse; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_getsize(void* p, Steinberg_ViewRect* r) {
  Plug* s = from_view(p);
  r->left = r->top = 0;
  r->right = s->vw;
  r->bottom = s->vh;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_onsize(void* p, Steinberg_ViewRect* r) {
  Plug* s = from_view(p);
  s->vw = r->right - r->left;
  s->vh = r->bottom - r->top;
  g_stats[kLastW] = s->vw;
  g_stats[kLastH] = s->vh;
  ++g_stats[kOnSize];
#if defined(__APPLE__)
  if (s->nsview) dh_fixture_nsview_resize(s->nsview, s->vw, s->vh);
#endif
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_focus(void*, Steinberg_TBool) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_setframe(void* p, Steinberg_IPlugFrame* f) {
  Plug* s = from_view(p);
  if (f) f->lpVtbl->addRef(f);
  if (s->frame) s->frame->lpVtbl->release(s->frame);
  s->frame = f;
  ++g_stats[f ? kFrameSet : kFrameCleared];
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_canresize(void*) { return Steinberg_kResultTrue; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE v_check(void*, Steinberg_ViewRect* r) {
  int w = r->right - r->left, h = r->bottom - r->top;
  w = w < 200 ? 200 : w > 800 ? 800 : w;
  h = h < 120 ? 120 : h > 600 ? 600 : h;
  r->right = r->left + w;
  r->bottom = r->top + h;
  return Steinberg_kResultOk;
}
Steinberg_IPlugViewVtbl g_view_vt = {&v_qi, &v_addref, &v_release, &v_supported, &v_attached, &v_removed, &v_wheel, &v_key, &v_key,
                                     &v_getsize, &v_onsize, &v_focus, &v_setframe, &v_canresize, &v_check};

Steinberg_IPlugView* SMTG_STDMETHODCALLTYPE e_view(void* p, Steinberg_FIDString name) {
  Plug* s = from_ctrl(p);
  if (s->kind != kController || !name || std::strcmp(name, "editor") != 0) return nullptr;  // "Dh Test Single" has no window
  ++g_stats[kCreated];
  ++s->rc;
  return &s->view;
}

Steinberg_Vst_IComponentVtbl g_comp_vt = {&qi<from_comp>, &addref<from_comp>, &release<from_comp>, &c_init, &c_term, &c_ctrl_class, &c_io, &c_buscount, &c_businfo, &c_routing,
                                          &c_activate_bus, &c_active, &c_set_state, &c_get_state};
Steinberg_Vst_IAudioProcessorVtbl g_proc_vt = {&qi<from_proc>, &addref<from_proc>, &release<from_proc>, &a_set_arr, &a_get_arr, &a_can, &a_latency, &a_setup, &a_processing, &a_process, &a_tail};
Steinberg_Vst_IEditControllerVtbl g_ctrl_vt = {&qi<from_ctrl>, &addref<from_ctrl>, &release<from_ctrl>, &e_init, &e_term, &e_set_comp_state, &e_set_state, &e_get_state, &e_count,
                                               &e_info, &e_string, &e_value, &e_n2p, &e_p2n, &e_get, &e_set, &e_handler, &e_view};
Steinberg_Vst_IConnectionPointVtbl g_cp_vt = {&qi<from_cp>, &addref<from_cp>, &release<from_cp>, &cp_connect, &cp_disconnect, &cp_notify};

Plug* make_plug(int kind) {
  Plug* s = new (std::nothrow) Plug;
  if (!s) return nullptr;
  s->comp.lpVtbl = &g_comp_vt;
  s->proc.lpVtbl = &g_proc_vt;
  s->ctrl.lpVtbl = &g_ctrl_vt;
  s->cp.lpVtbl = &g_cp_vt;
  s->unit.lpVtbl = &g_unit_vt;
  s->rc = 1;
  s->kind = kind;
  s->host = nullptr;
  s->handler = nullptr;
  s->peer = nullptr;
  std::memset(s->vals, 0, sizeof s->vals);
  s->view.lpVtbl = &g_view_vt;
  s->frame = nullptr;
  s->nsview = nullptr;
  s->vw = 320;
  s->vh = 200;
  s->vattached = false;
  s->vals[kGain] = s->gain_norm = 24.0 / 36.0;
  s->vals[kMode] = s->mode_norm = 0.0;
  s->processing = false;
  return s;
}

// ---- factory ---------------------------------------------------------------------------------------------------------
struct Factory {
  Steinberg_IPluginFactory3 f;
};
constexpr int kClasses = 3;
const char* const kNames[kClasses] = {
#ifdef DH_FIXTURE_CRASH
    "Dh Test Crash", "Dh Test Crash Controller", "Dh Test Crash Single"
#else
    "Dh Test Gain", "Dh Test Gain Controller", "Dh Test Single"
#endif
};
const char* tuid_of(int i) {
  return i == 0 ? kCidComp : i == 1 ? kCidCtrl : kCidSingle;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_qi(void* p, const Steinberg_TUID iid, void** obj) {
  if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginFactory_iid) || same(iid, Steinberg_IPluginFactory2_iid) || same(iid, Steinberg_IPluginFactory3_iid)) {
    *obj = p;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_uint32 SMTG_STDMETHODCALLTYPE f_addref(void*) { return 2; }
Steinberg_uint32 SMTG_STDMETHODCALLTYPE f_release(void*) { return 1; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_info(void*, Steinberg_PFactoryInfo* i) {
  std::memset(i, 0, sizeof *i);
  std::strcpy(i->vendor, "DeckHand tests");
  std::strcpy(i->url, "");
  std::strcpy(i->email, "");
  i->flags = 16;  // unicode
  return Steinberg_kResultOk;
}
Steinberg_int32 SMTG_STDMETHODCALLTYPE f_count(void*) { return kClasses; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_class(void*, Steinberg_int32 i, Steinberg_PClassInfo* c) {
  if (i < 0 || i >= kClasses) return Steinberg_kInvalidArgument;
  std::memset(c, 0, sizeof *c);
  std::memcpy(c->cid, tuid_of(i), 16);
  c->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
  std::strcpy(c->category, i == 1 ? "Component Controller Class" : "Audio Module Class");
  std::strcpy(c->name, kNames[i]);
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_class2(void*, Steinberg_int32 i, Steinberg_PClassInfo2* c) {
  if (i < 0 || i >= kClasses) return Steinberg_kInvalidArgument;
  std::memset(c, 0, sizeof *c);
  std::memcpy(c->cid, tuid_of(i), 16);
  c->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
  std::strcpy(c->category, i == 1 ? "Component Controller Class" : "Audio Module Class");
  std::strcpy(c->name, kNames[i]);
  std::strcpy(c->subCategories, i == 1 ? "" : "Fx|Gain");
  std::strcpy(c->vendor, "DeckHand tests");
  std::strcpy(c->version, "1.2.3");
  std::strcpy(c->sdkVersion, "VST 3.8.0");
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_class_u(void*, Steinberg_int32, Steinberg_PClassInfoW*) { return Steinberg_kNotImplemented; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_ctx(void*, Steinberg_FUnknown*) { return Steinberg_kResultOk; }
Steinberg_tresult SMTG_STDMETHODCALLTYPE f_create(void*, Steinberg_FIDString cid, Steinberg_FIDString iid, void** obj) {
  *obj = nullptr;
  int which = -1;
  for (int i = 0; i < kClasses; ++i)
    if (std::memcmp(cid, tuid_of(i), 16) == 0) which = i;
  if (which < 0) return Steinberg_kInvalidArgument;
  Plug* s = make_plug(which == 0 ? kComponent : which == 1 ? kController : kSingle);
  if (!s) return Steinberg_kOutOfMemory;
  const Steinberg_tresult r = plug_qi(s, iid, obj);
  --s->rc;  // the creation reference moves to the interface the caller got
  if (r != Steinberg_kResultOk) delete s;
  return r;
}
Steinberg_IPluginFactory3Vtbl g_f_vt = {&f_qi, &f_addref, &f_release, &f_info, &f_count, &f_class, &f_create, &f_class2, &f_class_u, &f_ctx};
Factory g_factory = {{&g_f_vt}};

}  // namespace

// Test hooks (looked up with dlsym on the module): what the host did to the view, and "user" actions in it.
DH_EXPORT void dh_fixture_stats(long long* out, int n) {
  for (int i = 0; i < n && i < kStatCount; ++i) out[i] = g_stats[i].load();
}
DH_EXPORT void dh_fixture_reset() {
  for (auto& v : g_stats) v = 0;
}
// A user drags the Gain knob in the window: begin / perform / end on the host's component handler.
DH_EXPORT int dh_fixture_edit(double norm) {
  Plug* s = g_view_plug;
  if (!s || !s->handler) return 0;
  s->vals[kGain] = norm;
  s->handler->lpVtbl->beginEdit(s->handler, kGain);
  s->handler->lpVtbl->performEdit(s->handler, kGain, norm);
  s->handler->lpVtbl->endEdit(s->handler, kGain);
  ++g_stats[kEdits];
  return 1;
}
// The plug-in asks for a new size through IPlugFrame::resizeView; returns the host's answer (0 = ok).
DH_EXPORT int dh_fixture_request_resize(int w, int h) {
  Plug* s = g_view_plug;
  if (!s || !s->frame) return -1;
  Steinberg_ViewRect r{0, 0, w, h};
  const int res = (int)s->frame->lpVtbl->resizeView(s->frame, &s->view, &r);
  if (res == 0) ++g_stats[kResizeAccepted];
  return res;
}

#if defined(__APPLE__)
DH_EXPORT bool bundleEntry(void*) { return true; }
DH_EXPORT bool bundleExit() { return true; }
#elif defined(_WIN32)
DH_EXPORT bool InitDll() { return true; }
DH_EXPORT bool ExitDll() { return true; }
#else
DH_EXPORT bool ModuleEntry(void*) { return true; }
DH_EXPORT bool ModuleExit() { return true; }
#endif
DH_EXPORT Steinberg_IPluginFactory* SMTG_STDMETHODCALLTYPE GetPluginFactory() { return reinterpret_cast<Steinberg_IPluginFactory*>(&g_factory.f); }
