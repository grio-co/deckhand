#include "fx_plugin.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>

#include "deckhand/core/utf8_path.hpp"
#include "deckhand/audio/plugin_host.hpp"
#include "deckhand/plugins/editor.hpp"
#include "deckhand/plugins/preset.hpp"
#include "fx.hpp"

namespace deckhand {

namespace {
void esc(std::string& o, const std::string& s) {
  o += '"';
  for (const unsigned char c : s) {
    if (c == '"' || c == '\\') {
      o += '\\';
      o += static_cast<char>(c);
    } else if (c < 0x20) {
      o += ' ';
    } else {
      o += static_cast<char>(c);
    }
  }
  o += '"';
}
std::string num(double v) {
  if (!std::isfinite(v)) v = 0;
  char b[40];
  std::snprintf(b, sizeof b, "%.9g", v);
  for (char* p = b; *p; ++p)
    if (*p == ',') *p = '.';
  return b;
}
}  // namespace

bool fx_plugin_attach(FxUnit& u, const plugins::PluginInfo& info, double sr, std::string& error) {
  delete u.plug;
  u.plug = new PluginSlot;
  u.plug->info = info;
  u.plug->sr = sr;
  std::string err;
  u.plug->loaded = u.plug->eff.load(info, sr, &err);
  if (!u.plug->loaded) {
    u.plug->error = err.empty() ? "the plug-in did not open" : err;
    error = u.plug->error;
    return false;
  }
  u.plug->eff.set_on(u.on);
  u.plug->eff.set_wet(u.wet);
  return true;
}

void fx_plugin_rate(FxUnit& u, double sr) {
  PluginSlot* s = u.plug;
  if (!s || !s->loaded || s->sr == sr) return;
  std::vector<std::uint8_t> state;
  s->eff.save_state(state);
  std::string err;
  // Device stopped: nothing is running the effect. load() replaces the instance (the old one closes).
  if (!s->eff.load(s->info, sr, &err)) {
    s->loaded = false;
    s->error = err.empty() ? "the plug-in did not reopen at the new sample rate" : err;
    return;
  }
  if (!state.empty()) s->eff.restore_state(state.data(), state.size());
  s->eff.set_on(u.on);
  s->eff.set_wet(u.wet);
  s->sr = sr;
}

void fx_plugin_run(FxUnit& u, const FxCtx& cx, float* buf, int n) {
  PluginSlot* s = u.plug;
  if (!s || !s->loaded) return;
  if (cx.bf > 0) s->eff.set_transport(60.0 * cx.sr / cx.bf, cx.beat_pos, true);
  s->eff.set_on(u.on);
  s->eff.set_wet(u.wet);
  s->eff.run(buf, n);
}

bool fx_plugin_busy(const FxUnit& u) { return u.plug && u.plug->loaded && (u.on || u.plug->eff.busy()); }

std::string fx_plugin_info_json(const FxUnit& u) {
  const PluginSlot* s = u.plug;
  std::string o = "{\"id\":";
  esc(o, s ? s->info.id : std::string());
  o += ",\"name\":";
  esc(o, s ? s->info.name : std::string());
  o += ",\"maker\":";
  esc(o, s ? s->info.maker : std::string());
  o += std::string(",\"loaded\":") + (s && s->loaded ? "true" : "false") + ",\"error\":";
  esc(o, s ? s->error : std::string("no plug-in"));
  if (s && s->loaded) {
    plugins::PluginInstance* in = const_cast<PluginSlot*>(s)->eff.instance();
    o += ",\"editor\":";
    {
      std::string why;
      plugins::EditorSupport sup = in->editor_support(&why);
      if (sup != plugins::EditorSupport::No && !plugins::editors_supported()) {
        sup = plugins::EditorSupport::No;
        why = plugins::editors_unsupported_reason();
      }
      esc(o, sup == plugins::EditorSupport::Yes ? "yes" : sup == plugins::EditorSupport::Maybe ? "maybe" : "no");
      o += ",\"editor_reason\":";
      esc(o, why);
      o += std::string(",\"editor_open\":") + (plugins::editor_is_open(in) ? "true" : "false");
    }
    o += ",\"render_errors\":" + std::to_string(in->render_errors()) + ",\"latency\":" + num(in->latency_seconds()) + ",\"params\":[";
    const auto& ps = in->params();
    for (std::size_t i = 0; i < ps.size(); ++i) {
      const plugins::ParamInfo& p = ps[i];
      if (i) o += ',';
      const double plain = in->get_plain(p.id);
      o += "{\"index\":" + std::to_string(i) + ",\"name\":";
      esc(o, p.name);
      o += ",\"unit\":";
      esc(o, p.unit);
      o += ",\"group\":";
      esc(o, p.group);
      o += ",\"min\":" + num(p.min) + ",\"max\":" + num(p.max) + ",\"default\":" + num(p.def) + ",\"steps\":" + std::to_string(p.steps) +
           ",\"read_only\":" + (p.read_only ? "true" : "false") + ",\"log\":" + (p.logarithmic ? "true" : "false") +
           ",\"norm\":" + num(in->get_norm(p.id)) + ",\"plain\":" + num(plain) + ",\"text\":";
      esc(o, in->value_string(p.id, plain));
      o += ",\"values\":[";
      for (std::size_t k = 0; k < p.value_strings.size() && k < 64; ++k) {
        if (k) o += ',';
        esc(o, p.value_strings[k]);
      }
      o += "]}";
    }
    o += "]";
  } else {
    o += ",\"params\":[]";
  }
  return o + "}";
}

bool fx_plugin_get_state(FxUnit& u, std::string& out, std::string& error) {
  out.clear();
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  std::vector<std::uint8_t> v;
  if (!u.plug->eff.instance()->save_state(v)) return error = "the plug-in could not save its state", false;
  if (v.size() > kPluginBlobMax) return error = "the plug-in state is too large", false;
  out.assign(reinterpret_cast<const char*>(v.data()), v.size());
  return true;
}

bool fx_plugin_set_state(FxUnit& u, const std::string& blob, std::string& error) {
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  if (blob.empty() || blob.size() > kPluginBlobMax) return error = "bad state", false;
  plugins::PluginInstance* in = u.plug->eff.instance();
  if (!in->restore_state(reinterpret_cast<const std::uint8_t*>(blob.data()), blob.size())) return error = "the plug-in refused the state", false;
  in->flush_params();
  return true;
}

bool fx_plugin_set_param(FxUnit& u, int index, double norm) {
  if (!u.plug || !u.plug->loaded || index < 0 || index >= u.plug->eff.param_count() || !std::isfinite(norm)) return false;
  u.plug->eff.set_param(index, static_cast<float>(norm < 0 ? 0 : norm > 1 ? 1 : norm));
  return true;
}

// ---- programs and preset files ---------------------------------------------------------------------------------------
bool fx_plugin_programs_json(FxUnit& u, std::string& out, std::string& error) {
  out.clear();
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  plugins::PluginInstance* in = u.plug->eff.instance();
  const std::vector<plugins::PresetInfo> ps = in->presets();
  out = std::string("{\"supported\":") + (ps.empty() ? "false" : "true") + ",\"current\":" + std::to_string(ps.empty() ? -1 : in->current_preset()) +
        ",\"programs\":[";
  for (std::size_t i = 0; i < ps.size() && i < 4096; ++i) {
    if (i) out += ',';
    out += "{\"number\":" + std::to_string(ps[i].number) + ",\"name\":";
    esc(out, ps[i].name);
    out += '}';
  }
  out += "]}";
  return true;
}

bool fx_plugin_program_select(FxUnit& u, const std::string& number_text, std::string& error) {
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  char* end = nullptr;
  const long n = std::strtol(number_text.c_str(), &end, 10);
  if (number_text.empty() || !end || *end != '\0' || n < -1000000 || n > 1000000) return error = "bad program number", false;
  if (!u.plug->eff.instance()->load_preset(static_cast<int>(n))) return error = "the plug-in has no such program", false;
  return true;
}

bool fx_plugin_presets_json(FxUnit& u, std::string& out, std::string& error) {
  out.clear();
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  const plugins::PluginInfo& info = u.plug->info;
  out = "{\"extension\":";
  esc(out, plugins::preset_extension(info.format));
  out += ",\"folders\":[";
  bool first = true;
  for (const auto& f : plugins::preset_folders(info)) {
    if (!first) out += ',';
    first = false;
    out += "{\"path\":";
    esc(out, f.first);
    out += ",\"scope\":";
    esc(out, f.second);
    out += '}';
  }
  out += "],\"presets\":[";
  first = true;
  for (const auto& p : plugins::list_preset_files(info)) {
    if (!first) out += ',';
    first = false;
    out += "{\"name\":";
    esc(out, p.name);
    out += ",\"path\":";
    esc(out, p.path);
    out += ",\"scope\":";
    esc(out, p.scope);
    out += '}';
  }
  out += "]}";
  return true;
}

bool fx_plugin_preset_load(FxUnit& u, const std::string& path, std::string& error) {
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  if (path.empty() || path.size() > 1024 || path.find('\0') != std::string::npos) return error = "bad preset path", false;
  return u.plug->eff.instance()->load_preset_file(path, &error);
}

bool fx_plugin_preset_save(FxUnit& u, const std::string& name_or_path, std::string& written, std::string& error) {
  written.clear();
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  const std::string path = plugins::preset_save_path(u.plug->info, name_or_path, &error);
  if (path.empty()) return false;
  const auto stem = deckhand::utf8_path(path).stem().u8string();
  const std::string name(stem.begin(), stem.end());
  if (!u.plug->eff.instance()->save_preset_file(path, name, &error)) return false;
  written = path;
  return true;
}

// ---- plug-in windows -------------------------------------------------------------------------------------------------
namespace {
struct EditorReg {
  std::mutex mx;
  std::map<const plugins::PluginInstance*, std::pair<int, int>> who;  // instance -> (target, unit id)
  std::map<const plugins::PluginInstance*, std::string> ids;          // plug-in id while its window is open (crash marker)
  FxEditorNotify notify;
  bool sink_set = false;
};
EditorReg& reg() {
  static EditorReg r;
  return r;
}

void editor_event(const plugins::PluginInstance* inst, plugins::EditorEvent ev) {
  int target = -1, unit = -1;
  std::string id;
  FxEditorNotify fn;
  {
    EditorReg& r = reg();
    std::lock_guard<std::mutex> lk(r.mx);
    const auto it = r.who.find(inst);
    if (it == r.who.end()) return;
    target = it->second.first;
    unit = it->second.second;
    fn = r.notify;
    if (ev != plugins::EditorEvent::Edited) {
      const auto ii = r.ids.find(inst);
      if (ii != r.ids.end()) id = ii->second;
      r.who.erase(it);
      r.ids.erase(inst);
    }
  }
  if (!id.empty()) plugin_host_editor_mark(id, false);
  if (fn) fn(target, unit, ev == plugins::EditorEvent::ClosedByUser ? 0 : ev == plugins::EditorEvent::ClosedByHost ? 1 : 2);
}
}  // namespace

void fx_plugin_editor_set_notify(FxEditorNotify fn) {
  EditorReg& r = reg();
  std::lock_guard<std::mutex> lk(r.mx);
  r.notify = std::move(fn);
}

bool fx_plugin_editor_open(FxUnit& u, int target, int unit_id, std::string& error) {
  if (!u.plug || !u.plug->loaded) return error = "the plug-in is not loaded", false;
  if (!plugins::editors_supported()) return error = plugins::editors_unsupported_reason(), false;
  plugins::PluginInstance* in = u.plug->eff.instance();
  std::string why;
  if (in->editor_support(&why) == plugins::EditorSupport::No) return error = why.empty() ? "this plug-in has no window" : why, false;
  const std::string id = u.plug->info.id;
  if (!plugin_host_editor_allowed(id, error)) return false;
  EditorReg& r = reg();
  {
    std::lock_guard<std::mutex> lk(r.mx);
    if (!r.sink_set) {
      plugins::set_editor_event_sink(&editor_event);
      r.sink_set = true;
    }
    r.who[in] = {target, unit_id};
    r.ids[in] = id;
  }
  const bool was_open = plugins::editor_is_open(in);
  if (!was_open) plugin_host_editor_mark(id, true);  // a crash while the window exists leaves this behind (see plugin_host_editor_recover)
  if (!plugins::editor_open(in, u.plug->info.name.empty() ? std::string("Plug-in") : u.plug->info.name, &error)) {
    if (!was_open) {
      plugin_host_editor_mark(id, false);
      std::lock_guard<std::mutex> lk(r.mx);
      r.who.erase(in);
      r.ids.erase(in);
    }
    return false;
  }
  return true;
}

bool fx_plugin_editor_close(FxUnit& u) {
  if (!u.plug || !u.plug->loaded) return true;
  return plugins::editor_close(u.plug->eff.instance());
}

std::string fx_plugin_editor_json(const FxUnit& u) {
  std::string o = "{\"supported\":";
  o += plugins::editors_supported() ? "true" : "false";
  plugins::PluginInstance* in = (u.plug && u.plug->loaded) ? const_cast<PluginSlot*>(u.plug)->eff.instance() : nullptr;
  std::string why = in ? std::string() : std::string("the plug-in is not loaded");
  plugins::EditorSupport sup = plugins::EditorSupport::No;
  if (in) sup = in->editor_support(&why);
  if (sup != plugins::EditorSupport::No && !plugins::editors_supported()) {
    sup = plugins::EditorSupport::No;
    why = plugins::editors_unsupported_reason();
  }
  o += ",\"support\":";
  esc(o, sup == plugins::EditorSupport::Yes ? "yes" : sup == plugins::EditorSupport::Maybe ? "maybe" : "no");
  o += ",\"reason\":";
  esc(o, why);
  const plugins::EditorWindowInfo w = in ? plugins::editor_window_info(in) : plugins::EditorWindowInfo{};
  o += std::string(",\"open\":") + (w.open ? "true" : "false") + ",\"visible\":" + (w.visible ? "true" : "false") +
       ",\"width\":" + std::to_string(w.content.width) + ",\"height\":" + std::to_string(w.content.height) +
       ",\"resizable\":" + (w.resizable ? "true" : "false") + "}";
  return o;
}

void fx_plugin_editor_close_all() { plugins::editor_close_all(); }

}  // namespace deckhand
