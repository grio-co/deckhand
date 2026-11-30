// Private: the small COM-style host objects a VST3 plug-in expects (written against the C API header in
// third_party/vst3_c_api): host application, component handler, memory stream, attribute list, message, parameter changes.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "vst3_c_api.h"

#define DH_STD SMTG_STDMETHODCALLTYPE

namespace deckhand::plugins::vst3 {

inline bool iid_is(const char* a, const Steinberg_TUID b) { return std::memcmp(a, b, 16) == 0; }

template <class T>
Steinberg_uint32 DH_STD obj_addref(void* s) {
  return (Steinberg_uint32)(++static_cast<T*>(s)->rc);
}
template <class T>
Steinberg_uint32 DH_STD obj_release(void* s) {
  T* t = static_cast<T*>(s);
  const int n = --t->rc;
  if (n == 0 && t->heap) delete t;
  return (Steinberg_uint32)n;
}

// ---- memory stream (IBStream) ----------------------------------------------------------------------------------------
struct MemStream {
  Steinberg_IBStreamVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  std::vector<std::uint8_t> data;
  std::int64_t pos = 0;
  MemStream();
};

// ---- attribute list and message --------------------------------------------------------------------------------------
struct AttrList {
  Steinberg_Vst_IAttributeListVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  struct Val {
    int kind = 0;  // 1 int, 2 float, 3 string, 4 binary
    std::int64_t i = 0;
    double f = 0;
    std::u16string s;
    std::vector<std::uint8_t> b;
  };
  std::map<std::string, Val> vals;
  AttrList();
};

struct Message {
  Steinberg_Vst_IMessageVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = true;
  std::string id;
  AttrList attrs;
  Message();
};

// ---- host application ------------------------------------------------------------------------------------------------
struct HostApp {
  Steinberg_Vst_IHostApplicationVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  HostApp();
};
HostApp* host_app();  // process-wide, never freed
inline Steinberg_FUnknown* host_unknown() { return reinterpret_cast<Steinberg_FUnknown*>(host_app()); }

// ---- component handler: what the plug-in's controller tells the host -----------------------------------------------------
struct HandlerSink {
  virtual ~HandlerSink() = default;
  virtual void on_perform_edit(std::uint32_t id, double norm) = 0;  // any thread
  virtual void on_restart(std::int32_t flags) = 0;
};
struct Handler {
  Steinberg_Vst_IComponentHandlerVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  HandlerSink* sink = nullptr;
  Handler();
};

// ---- parameter changes ------------------------------------------------------------------------------------------------
struct PQueue {
  Steinberg_Vst_IParamValueQueueVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  std::uint32_t id = 0;
  int points = 0;
  std::int32_t offset = 0;
  double value = 0;
  PQueue();
};
// Host -> plug-in (fixed pool, one point per parameter per block) or plug-in -> host (a sink that remembers the last
// value per parameter; addParameterData hands out pool entries).
struct PChanges {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl;
  std::atomic<int> rc{1};
  bool heap = false;
  bool sink = false;
  std::vector<PQueue> q;
  int count = 0;
  explicit PChanges(std::size_t capacity, bool as_sink);
  PChanges(const PChanges&) = delete;
  PChanges& operator=(const PChanges&) = delete;
  void clear() { count = 0; }
  void add(std::uint32_t id, double v) {  // host side: no allocation
    if ((std::size_t)count >= q.size()) return;
    PQueue& e = q[(std::size_t)count++];
    e.id = id;
    e.points = 1;
    e.offset = 0;
    e.value = v;
  }
};

std::string u16_to_u8(const char16_t* s, std::size_t max);

}  // namespace deckhand::plugins::vst3
