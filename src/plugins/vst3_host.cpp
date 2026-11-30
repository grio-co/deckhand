#include "vst3_host.hpp"

#include <algorithm>
#include <cstdlib>

namespace deckhand::plugins::vst3 {
namespace {

// ---- MemStream -----------------------------------------------------------------------------------------------------
Steinberg_tresult DH_STD ms_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_IBStream_iid)) {
    ++static_cast<MemStream*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_tresult DH_STD ms_read(void* s, void* buf, Steinberg_int32 n, Steinberg_int32* got) {
  MemStream* m = static_cast<MemStream*>(s);
  if (n < 0 || !buf) return Steinberg_kInvalidArgument;
  const std::int64_t avail = std::max<std::int64_t>(0, (std::int64_t)m->data.size() - m->pos);
  const std::int64_t k = std::min<std::int64_t>(avail, n);
  if (k > 0) std::memcpy(buf, m->data.data() + m->pos, (std::size_t)k);
  m->pos += k;
  if (got) *got = (Steinberg_int32)k;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD ms_write(void* s, void* buf, Steinberg_int32 n, Steinberg_int32* put) {
  MemStream* m = static_cast<MemStream*>(s);
  if (n < 0 || (!buf && n)) return Steinberg_kInvalidArgument;
  if (m->pos < 0 || m->pos + n > (std::int64_t)(256u << 20)) return Steinberg_kInvalidArgument;  // 256 MB cap
  if ((std::size_t)(m->pos + n) > m->data.size()) m->data.resize((std::size_t)(m->pos + n), 0);
  if (n) std::memcpy(m->data.data() + m->pos, buf, (std::size_t)n);
  m->pos += n;
  if (put) *put = n;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD ms_seek(void* s, Steinberg_int64 pos, Steinberg_int32 mode, Steinberg_int64* result) {
  MemStream* m = static_cast<MemStream*>(s);
  std::int64_t np = 0;
  if (mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekSet) np = pos;
  else if (mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekCur) np = m->pos + pos;
  else if (mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekEnd) np = (std::int64_t)m->data.size() + pos;
  else return Steinberg_kInvalidArgument;
  if (np < 0) return Steinberg_kInvalidArgument;
  m->pos = np;
  if (result) *result = np;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD ms_tell(void* s, Steinberg_int64* pos) {
  if (!pos) return Steinberg_kInvalidArgument;
  *pos = static_cast<MemStream*>(s)->pos;
  return Steinberg_kResultOk;
}
Steinberg_IBStreamVtbl g_ms_vt = {&ms_qi, &obj_addref<MemStream>, &obj_release<MemStream>, &ms_read, &ms_write, &ms_seek, &ms_tell};

// ---- AttrList ------------------------------------------------------------------------------------------------------
Steinberg_tresult DH_STD al_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IAttributeList_iid)) {
    ++static_cast<AttrList*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
AttrList::Val& al_slot(void* s, const char* id) { return static_cast<AttrList*>(s)->vals[id ? id : ""]; }
const AttrList::Val* al_get(void* s, const char* id, int kind) {
  AttrList* a = static_cast<AttrList*>(s);
  const auto it = a->vals.find(id ? id : "");
  return it != a->vals.end() && it->second.kind == kind ? &it->second : nullptr;
}
Steinberg_tresult DH_STD al_set_int(void* s, const char* id, Steinberg_int64 v) {
  AttrList::Val& x = al_slot(s, id);
  x = AttrList::Val{};
  x.kind = 1;
  x.i = v;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_get_int(void* s, const char* id, Steinberg_int64* v) {
  const AttrList::Val* x = al_get(s, id, 1);
  if (!x || !v) return Steinberg_kResultFalse;
  *v = x->i;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_set_float(void* s, const char* id, double v) {
  AttrList::Val& x = al_slot(s, id);
  x = AttrList::Val{};
  x.kind = 2;
  x.f = v;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_get_float(void* s, const char* id, double* v) {
  const AttrList::Val* x = al_get(s, id, 2);
  if (!x || !v) return Steinberg_kResultFalse;
  *v = x->f;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_set_string(void* s, const char* id, const Steinberg_Vst_TChar* str) {
  AttrList::Val& x = al_slot(s, id);
  x = AttrList::Val{};
  x.kind = 3;
  if (str)
    for (std::size_t i = 0; i < 4096 && str[i]; ++i) x.s.push_back(str[i]);
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_get_string(void* s, const char* id, Steinberg_Vst_TChar* out, Steinberg_uint32 bytes) {
  const AttrList::Val* x = al_get(s, id, 3);
  if (!x || !out || bytes < 2) return Steinberg_kResultFalse;
  const std::size_t cap = bytes / 2;
  const std::size_t n = std::min(cap - 1, x->s.size());
  for (std::size_t i = 0; i < n; ++i) out[i] = x->s[i];
  out[n] = 0;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_set_binary(void* s, const char* id, const void* d, Steinberg_uint32 n) {
  AttrList::Val& x = al_slot(s, id);
  x = AttrList::Val{};
  x.kind = 4;
  if (d && n && n <= (64u << 20)) x.b.assign(static_cast<const std::uint8_t*>(d), static_cast<const std::uint8_t*>(d) + n);
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD al_get_binary(void* s, const char* id, const void** d, Steinberg_uint32* n) {
  const AttrList::Val* x = al_get(s, id, 4);
  if (!x || !d || !n) return Steinberg_kResultFalse;
  *d = x->b.data();
  *n = (Steinberg_uint32)x->b.size();
  return Steinberg_kResultOk;
}
Steinberg_Vst_IAttributeListVtbl g_al_vt = {&al_qi,        &obj_addref<AttrList>, &obj_release<AttrList>, &al_set_int,    &al_get_int,
                                            &al_set_float, &al_get_float,         &al_set_string,         &al_get_string, &al_set_binary,
                                            &al_get_binary};

// ---- Message -------------------------------------------------------------------------------------------------------
Steinberg_tresult DH_STD msg_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IMessage_iid)) {
    ++static_cast<Message*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
const char* DH_STD msg_get_id(void* s) { return static_cast<Message*>(s)->id.c_str(); }
void DH_STD msg_set_id(void* s, const char* id) { static_cast<Message*>(s)->id = id ? id : ""; }
Steinberg_Vst_IAttributeList* DH_STD msg_attrs(void* s) { return reinterpret_cast<Steinberg_Vst_IAttributeList*>(&static_cast<Message*>(s)->attrs); }
Steinberg_Vst_IMessageVtbl g_msg_vt = {&msg_qi, &obj_addref<Message>, &obj_release<Message>, &msg_get_id, &msg_set_id, &msg_attrs};

// ---- HostApp -------------------------------------------------------------------------------------------------------
Steinberg_tresult DH_STD ha_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IHostApplication_iid)) {
    ++static_cast<HostApp*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_tresult DH_STD ha_name(void*, Steinberg_Vst_TChar* name) {
  static const char* kName = "DeckHand";
  std::size_t i = 0;
  for (; kName[i]; ++i) name[i] = (char16_t)kName[i];
  name[i] = 0;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD ha_create(void*, char* cid, char* iid, void** obj) {
  *obj = nullptr;
  if (!cid || !iid) return Steinberg_kInvalidArgument;
  if (iid_is(cid, Steinberg_Vst_IMessage_iid) && (iid_is(iid, Steinberg_Vst_IMessage_iid) || iid_is(iid, Steinberg_FUnknown_iid))) {
    *obj = new Message;
    return Steinberg_kResultOk;
  }
  if (iid_is(cid, Steinberg_Vst_IAttributeList_iid) && (iid_is(iid, Steinberg_Vst_IAttributeList_iid) || iid_is(iid, Steinberg_FUnknown_iid))) {
    AttrList* a = new AttrList;
    a->heap = true;
    *obj = a;
    return Steinberg_kResultOk;
  }
  return Steinberg_kNoInterface;
}
Steinberg_Vst_IHostApplicationVtbl g_ha_vt = {&ha_qi, &obj_addref<HostApp>, &obj_release<HostApp>, &ha_name, &ha_create};

// ---- Handler -------------------------------------------------------------------------------------------------------
Steinberg_tresult DH_STD h_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IComponentHandler_iid)) {
    ++static_cast<Handler*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_tresult DH_STD h_begin(void*, Steinberg_Vst_ParamID) { return Steinberg_kResultOk; }
Steinberg_tresult DH_STD h_perform(void* s, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) {
  Handler* h = static_cast<Handler*>(s);
  if (h->sink) h->sink->on_perform_edit(id, v);
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD h_end(void*, Steinberg_Vst_ParamID) { return Steinberg_kResultOk; }
Steinberg_tresult DH_STD h_restart(void* s, Steinberg_int32 flags) {
  Handler* h = static_cast<Handler*>(s);
  if (h->sink) h->sink->on_restart(flags);
  return Steinberg_kResultOk;
}
Steinberg_Vst_IComponentHandlerVtbl g_h_vt = {&h_qi, &obj_addref<Handler>, &obj_release<Handler>, &h_begin, &h_perform, &h_end, &h_restart};

// ---- parameter queues / changes -----------------------------------------------------------------------------------
Steinberg_tresult DH_STD pq_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IParamValueQueue_iid)) {
    ++static_cast<PQueue*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_Vst_ParamID DH_STD pq_id(void* s) { return static_cast<PQueue*>(s)->id; }
Steinberg_int32 DH_STD pq_count(void* s) { return static_cast<PQueue*>(s)->points; }
Steinberg_tresult DH_STD pq_get(void* s, Steinberg_int32 i, Steinberg_int32* off, Steinberg_Vst_ParamValue* v) {
  PQueue* q = static_cast<PQueue*>(s);
  if (i != 0 || q->points < 1) return Steinberg_kResultFalse;
  if (off) *off = q->offset;
  if (v) *v = q->value;
  return Steinberg_kResultOk;
}
Steinberg_tresult DH_STD pq_add(void* s, Steinberg_int32 off, Steinberg_Vst_ParamValue v, Steinberg_int32* index) {
  PQueue* q = static_cast<PQueue*>(s);
  if (off >= q->offset || q->points == 0) {  // keep the latest point only
    q->offset = off;
    q->value = v;
  }
  q->points = 1;
  if (index) *index = 0;
  return Steinberg_kResultOk;
}
Steinberg_Vst_IParamValueQueueVtbl g_pq_vt = {&pq_qi, &obj_addref<PQueue>, &obj_release<PQueue>, &pq_id, &pq_count, &pq_get, &pq_add};

Steinberg_tresult DH_STD pc_qi(void* s, const Steinberg_TUID iid, void** obj) {
  if (iid_is(iid, Steinberg_FUnknown_iid) || iid_is(iid, Steinberg_Vst_IParameterChanges_iid)) {
    ++static_cast<PChanges*>(s)->rc;
    *obj = s;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_int32 DH_STD pc_count(void* s) { return static_cast<PChanges*>(s)->count; }
Steinberg_Vst_IParamValueQueue* DH_STD pc_get(void* s, Steinberg_int32 i) {
  PChanges* c = static_cast<PChanges*>(s);
  if (i < 0 || i >= c->count) return nullptr;
  return reinterpret_cast<Steinberg_Vst_IParamValueQueue*>(&c->q[(std::size_t)i]);
}
Steinberg_Vst_IParamValueQueue* DH_STD pc_add(void* s, const Steinberg_Vst_ParamID* id, Steinberg_int32* index) {
  PChanges* c = static_cast<PChanges*>(s);
  if (!c->sink || !id) return nullptr;  // the plug-in must not add to what the host sends
  for (int i = 0; i < c->count; ++i)
    if (c->q[(std::size_t)i].id == *id) {
      if (index) *index = i;
      return reinterpret_cast<Steinberg_Vst_IParamValueQueue*>(&c->q[(std::size_t)i]);
    }
  if ((std::size_t)c->count >= c->q.size()) return nullptr;
  PQueue& e = c->q[(std::size_t)c->count];
  e.id = *id;
  e.points = 0;
  e.offset = 0;
  if (index) *index = c->count;
  ++c->count;
  return reinterpret_cast<Steinberg_Vst_IParamValueQueue*>(&e);
}
Steinberg_Vst_IParameterChangesVtbl g_pc_vt = {&pc_qi, &obj_addref<PChanges>, &obj_release<PChanges>, &pc_count, &pc_get, &pc_add};

}  // namespace

MemStream::MemStream() : lpVtbl(&g_ms_vt) {}
AttrList::AttrList() : lpVtbl(&g_al_vt) {}
Message::Message() : lpVtbl(&g_msg_vt) {}
HostApp::HostApp() : lpVtbl(&g_ha_vt) {}
Handler::Handler() : lpVtbl(&g_h_vt) {}
PQueue::PQueue() : lpVtbl(&g_pq_vt) {}
PChanges::PChanges(std::size_t capacity, bool as_sink) : lpVtbl(&g_pc_vt), sink(as_sink), q(capacity) {}

HostApp* host_app() {
  static HostApp h;
  return &h;
}

std::string u16_to_u8(const char16_t* s, std::size_t max) {
  std::string o;
  for (std::size_t i = 0; i < max && s[i]; ++i) {
    std::uint32_t c = s[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < max && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
      c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
      ++i;
    }
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) {
      o += (char)(0xC0 | (c >> 6));
      o += (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      o += (char)(0xE0 | (c >> 12));
      o += (char)(0x80 | ((c >> 6) & 0x3F));
      o += (char)(0x80 | (c & 0x3F));
    } else {
      o += (char)(0xF0 | (c >> 18));
      o += (char)(0x80 | ((c >> 12) & 0x3F));
      o += (char)(0x80 | ((c >> 6) & 0x3F));
      o += (char)(0x80 | (c & 0x3F));
    }
  }
  return o;
}

}  // namespace deckhand::plugins::vst3
