// Third-party audio effect plug-in hosting: format-neutral interface. Backends: Audio Units (macOS) and VST3 (macOS,
// Windows, Linux); each has a scan function and an open function behind the same two entry points
// (scan_installed / open_plugin), so callers never see the format.
//
// Threading: everything is non-real-time (open, params(), save_state, load_preset, reset, ...) except
// process(), set_*()/get_*() of parameters (any thread, lock free) and bypass. Never call two methods that are not
// marked thread-safe concurrently with process().
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace deckhand::plugins {

enum class Format : std::uint8_t { AudioUnit = 0, Vst3 = 1 };

struct PluginInfo {
  Format format = Format::AudioUnit;
  std::string id;            // stable, format-prefixed: "au:<type>:<subtype>:<manufacturer>" (hex codes) or "vst3:<32 hex digits of the class id>"
  std::string name;          // "Delay"
  std::string maker;         // "Apple"
  std::string type, subtype, manufacturer;  // AU: the four character codes as text ("aufx", "dely", "appl"). VST3: type = the
                                             // class's sub-categories joined by '|' ("Fx|Delay"), the others empty
  std::string path;          // VST3: the module (bundle folder or file) the class lives in; empty for AU
  std::uint32_t type_code = 0, subtype_code = 0, manufacturer_code = 0;
  std::uint32_t version = 0;  // as reported by the format (AU: 0xMMMMmmbb; VST3: the class version text packed 0xMMmmpp.. or hashed)
  bool has_midi = false;      // music effect (aumf): accepts MIDI too; audio only is hosted this round
  bool blocked = false;       // set by the catalog when the id is on the blocklist
};

struct ParamInfo {
  std::uint32_t id = 0;
  std::string name, unit, group;
  double min = 0, max = 1, def = 0;
  int steps = 0;                         // 0 = continuous; N >= 2 = N discrete values (min, min+1, ... for indexed)
  std::vector<std::string> value_strings;  // names of the discrete values (may be empty)
  bool read_only = false;
  bool logarithmic = false;  // normalised mapping is logarithmic (min must be > 0)
};

struct PresetInfo {
  int number = 0;
  std::string name;
};

// What the host tells a plug-in about time (tempo-synced units read it through the format's own host callbacks).
struct HostTransport {
  double tempo_bpm = 0;  // 0 = unknown
  double beat = 0;       // position in beats at the start of the next process() call
  bool playing = false;
};

// ---- plug-in windows (src/plugins/editor.hpp for the window side) ---------------------------------------------------------
// Does the plug-in offer its own window? No: never (reason says why); Maybe: only asking tells (VST3: createView is a
// main-thread call, so the answer comes with the first open); Yes: the plug-in publishes a view.
enum class EditorSupport : std::uint8_t { No = 0, Maybe, Yes };
struct EditorSize {
  int width = 0, height = 0;  // points (AppKit units)
  bool operator==(const EditorSize& o) const { return width == o.width && height == o.height; }
  bool operator!=(const EditorSize& o) const { return !(*this == o); }
};
// The plug-in's own view, one per open window. Main thread only (every method), created by PluginInstance::create_editor
// and destroyed before the instance (the window layer guarantees the order). `parent` is the native container:
// an NSView* on macOS.
class PluginEditor {
 public:
  virtual ~PluginEditor() { /* backends close() in their own destructor */ }
  // Puts the plug-in's view into `parent` (an empty container view of size() points). False with *err when the plug-in
  // refuses; the editor is then unusable.
  virtual bool attach(void* parent, std::string* err) = 0;
  virtual EditorSize size() const = 0;  // the view's preferred size, valid before attach
  virtual bool resizable() const = 0;
  virtual EditorSize constrain(EditorSize want) { return want; }  // the size the plug-in would accept closest to `want`
  virtual void host_resized(EditorSize) {}                        // the window was resized by the user (after constrain())
  virtual void close() = 0;                                       // detach and release the view; idempotent
  // Set by the window layer. Called on the main thread when the plug-in asks for another size (VST3 IPlugFrame::resizeView,
  // an AU view resizing itself). The callback resizes the window and returns the size it applied.
  std::function<EditorSize(EditorSize)> on_plugin_resize;
};

class PluginInstance {
 public:
  virtual ~PluginInstance() = default;
  virtual const PluginInfo& info() const = 0;
  virtual double sample_rate() const = 0;
  virtual int max_block() const = 0;

  // Stereo in / out. `in` and `out` may alias (in place). Any frames count; blocks longer than max_block() are
  // split internally. No allocation, no locks. A plug-in render error passes the input through and bumps
  // render_errors().
  virtual void process(const float* const* in, float* const* out, int frames) = 0;
  virtual void set_bypass(bool on) = 0;  // thread-safe; bypassed = input copied to output, plug-in not run
  virtual bool bypass() const = 0;
  virtual double tail_seconds() const = 0;     // how long the plug-in rings after silence (0 = none)
  virtual double latency_seconds() const = 0;  // report only: the host does not compensate
  virtual int latency_frames() const = 0;
  virtual void reset() = 0;  // clears delay lines and tails; call off the audio thread or between blocks
  virtual std::uint64_t render_errors() const = 0;

  // ---- parameters -------------------------------------------------------------------------------------------------
  virtual const std::vector<ParamInfo>& params() const = 0;     // fixed after open
  virtual int param_index(std::uint32_t id) const = 0;          // -1 when unknown
  // Plain values are in the parameter's own unit (ParamInfo::min..max). set_* is thread-safe and lock free: the value
  // is queued and applied at the start of the next process() (or by flush_params()). get_* returns the queued value
  // when one is pending, else the plug-in's value.
  virtual bool set_plain(std::uint32_t id, double v) = 0;
  virtual bool set_norm(std::uint32_t id, double n) = 0;  // n in 0..1
  virtual double get_plain(std::uint32_t id) const = 0;
  virtual double get_norm(std::uint32_t id) const = 0;
  virtual double to_norm(std::uint32_t id, double plain) const = 0;
  virtual double to_plain(std::uint32_t id, double norm) const = 0;
  virtual std::string value_string(std::uint32_t id, double plain) const = 0;  // "250 ms", "Low Pass"; non-RT
  virtual void flush_params() = 0;  // apply queued values now (call when process() is not running)

  // ---- state and presets (non-RT) -------------------------------------------------------------------------------------
  // The blob is opaque to the caller (AU: a binary property list of the ClassInfo). It is only valid for the plug-in
  // that produced it. restore_state also re-reads all parameter values.
  virtual bool save_state(std::vector<std::uint8_t>& out) = 0;
  virtual bool restore_state(const std::uint8_t* data, std::size_t size) = 0;
  virtual std::vector<PresetInfo> presets() = 0;  // factory presets
  virtual bool load_preset(int number) = 0;
  // Factory programs. presets() lists them (VST3: the program list of the unit that owns the program-change parameter, read
  // through IUnitInfo; Audio Unit: the factory presets); load_preset(number) selects one, and the plug-in's saved state then
  // reflects it exactly as it would after an edit. current_preset() is the selected number, -1 when none or unknown.
  virtual int current_preset() { return -1; }
  // Preset files (preset.hpp): .vstpreset for VST3, .aupreset for Audio Units. `path` is a full file path (the caller picks
  // it with preset_save_path); `name` is stored in the file. Loading makes the plug-in's saved state what the file holds.
  // Both are non-RT, false with *err when the plug-in or the file refuses.
  virtual bool save_preset_file(const std::string& path, const std::string& name, std::string* err) {
    (void)path;
    (void)name;
    if (err) *err = "this plug-in cannot save preset files";
    return false;
  }
  virtual bool load_preset_file(const std::string& path, std::string* err) {
    (void)path;
    if (err) *err = "this plug-in cannot load preset files";
    return false;
  }

  // ---- host tempo and position ----------------------------------------------------------------------------------------
  // set_transport is real-time safe and applies from the next process() call, which then advances the beat by the frames
  // it renders. Formats without host callbacks ignore it. query_host_transport asks the plug-in's own host-callback
  // channel what a unit would read (the AU property round trip); false when unsupported. Used by tests.
  virtual void set_transport(const HostTransport&) {}
  virtual bool query_host_transport(HostTransport&) { return false; }

  // ---- plug-in window (main thread, see editor.hpp) -------------------------------------------------------------------
  // Whether the plug-in may have a window; any thread, no side effects.
  virtual EditorSupport editor_support(std::string* reason = nullptr) const {
    if (reason) *reason = "plug-in windows are not available on this platform yet";
    return EditorSupport::No;
  }
  // Creates the plug-in's view (main thread). nullptr with *err ("this plug-in has no window", ...) when there is none.
  virtual std::unique_ptr<PluginEditor> create_editor(std::string* err) {
    if (err) *err = "plug-in windows are not available on this platform yet";
    return nullptr;
  }
  // Called from any thread whenever the plug-in itself changed a parameter (an edit made in its window; VST3 performEdit,
  // an AU parameter event). The host's parameter mirror is already updated when this runs. Empty function = none.
  virtual void set_edit_listener(std::function<void()>) {}
};

// Lists installed effect plug-ins without instantiating any of them (metadata only). Blocklist is not applied here.
std::vector<PluginInfo> scan_installed();
// A string that changes when the installed set (or the OS) may have changed; used to stamp the cache.
std::string scan_fingerprint();
// Opens a plug-in at `sample_rate`, stereo in / stereo out, rendering at most `max_block` frames at a time.
// Allocates (non-RT). nullptr on failure with *err set.
std::unique_ptr<PluginInstance> open_plugin(const PluginInfo& info, double sample_rate, int max_block, std::string* err = nullptr);
// True when this build can host plug-ins at all (false = stub: scan returns nothing, open fails).
bool hosting_supported();
// A throw-away helper executable (`deckhand-plugin-probe`) in which modules that have to be loaded to be listed (VST3
// bundles without a moduleinfo.json) are enumerated, so a module that crashes while loading costs the helper, not the
// scanner. Default: `deckhand-plugin-probe` beside the running executable, or $DECKHAND_PLUGIN_PROBE. Empty path or a
// missing file = such modules are left out (nothing is ever loaded in the scanning process).
void set_scan_helper(const std::string& exe);

}  // namespace deckhand::plugins
