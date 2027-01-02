#pragma once
// Private header shared by the App translation units (app.cpp, app_skin.cpp, app_panels.cpp, app_legacy.cpp).
#include <unordered_map>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

#include "browser_layouts.hpp"
#include "confirm_dialog.hpp"
#include "deckhand/library/backup.hpp"
#include "cue_follow_confirm.hpp"
#include "export_report.hpp"
#include "shared_playlist_ui.hpp"
#include "status_indicators.hpp"
#include "browser_panes.hpp"
#include "trash_history.hpp"
#include "deckhand/app/api_bridge.hpp"
#include "deckhand/app/auto_analyse.hpp"
#include "deckhand/ai/ai.hpp"
#include "deckhand/app/autodj.hpp"
#include "deckhand/app/automix.hpp"
#include "deckhand/core/secret_store.hpp"
#include "deckhand/library/cloud.hpp"
#include "add_reveal.hpp"
#include "deckhand/app/metadata_job.hpp"
#include "mixer_prefs.hpp"
#include "deckhand/app/play_queue.hpp"
#include "deckhand/app/capi.h"
#include "deckhand/app/controller_prefs.hpp"
#include "deckhand/app/controls.hpp"
#include "deckhand/app/cue_suggest.hpp"
#include "deckhand/app/keymap.hpp"
#include "deckhand/app/lighting_bridge.hpp"
#include "deckhand/app/next_tracks.hpp"
#include "deckhand/app/seq_store.hpp"
#include "deckhand/app/prep_mode.hpp"
#include "deckhand/app/stems_service.hpp"
#include "deckhand/power/sleep_guard.hpp"
#include "session_record.hpp"
#include "session_view.hpp"
#include "deckhand/app/capture_service.hpp"
#include "deckhand/app/video_service.hpp"
#include "deckhand/app/stream_bridge.hpp"
#include "deckhand/audio/engine.hpp"
#include "deckhand/audio/grid_edit.hpp"
#include "deckhand/audio/remote_engine.hpp"
#include "deckhand/gfx/draw.hpp"
#include "deckhand/gfx/png.hpp"
#include "deckhand/midi/pad_config.hpp"
#include "deckhand/i18n/i18n.hpp"
#include "deckhand/import/import.hpp"
#include "deckhand/library/keys.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/library/palette.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/log/log.hpp"
#include "deckhand/skin/windows.hpp"
#include "deckhand/midi/controller.hpp"
#include "deckhand/services/track_analysis.hpp"
#include "deckhand/services/usb_export.hpp"
#include "deckhand/sync/sync.hpp"
#include "hub_api.hpp"
#include "skin_view.hpp"
#include "touch_gesture.hpp"

namespace deckhand {
namespace detail {

using gfx::Align;
using gfx::Color;
using gfx::rgba;
using gfx::with_alpha;

static_assert(sizeof(gfx::Vertex) == sizeof(dh_vertex), "vertex layouts must match");

inline Color mix(Color a, Color b, float t) {
  const auto ch = [&](int shift) {
    const float x = static_cast<float>((a >> shift) & 0xFF), y = static_cast<float>((b >> shift) & 0xFF);
    return static_cast<Color>(std::lround(x + (y - x) * t)) << shift;
  };
  return ch(0) | ch(8) | ch(16) | (a & 0xFF000000u);
}
std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
inline std::string fmt(const char* f, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, f);
  std::vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return buf;
}

inline std::string clock_text(double seconds) {
  const bool neg = seconds < 0;
  const int total = static_cast<int>(std::fabs(seconds));
  return fmt("%s%d:%02d", neg ? "-" : "", total / 60, total % 60);
}

inline void utf8_pop(std::string& s) {
  while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();
  if (!s.empty()) s.pop_back();
}

inline double now_seconds() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// A memory cue or a saved loop (end >= 0) of the loaded track, in frames. Persisted as library cues without a slot.
struct MemCue {
  double frame = 0, end = -1;
  std::string label;
  int color = -1;  // 0xRRGGBB, -1 = default colour
};

struct DeckInfo {
  TrackRow row;
  std::shared_ptr<const TrackAudio> audio;
  std::vector<GridSection> grid;
  std::vector<WavePoint> overview;
  bool loading = false;
  std::string error;
  double gain_db = 0;
  // track preparation: names and colours of the hot cues (positions live in the engine), memory cues, grid lock
  std::string hot_label[kHotCues];
  int hot_color[kHotCues];
  std::vector<MemCue> mem;
  bool grid_locked = false;
  StoredPhrases phrases;  // sections drawn on the waveform; empty until analysed
  std::vector<MixLink> links_out, links_in;  // linked mix points: out of this track (marked at from_ms), into it (marked at to_ms)
  StoredVocals vocals;    // where the singing is (thin band on the waveform); empty until analysed
  bool has_vocals = false;
  std::shared_ptr<const gfx::Image> art;  // the cover stored in the file's tags, as a disc for the platter (null: none)
  DeckInfo() {
    for (int& c : hot_color) c = -1;
  }
};

// The tracks of one "separate stems" request and what came of them so far.
struct StemBatch {
  std::vector<std::int64_t> ids;
  std::size_t next = 0;  // the first track not looked at yet
  int queued = 0, ready = 0, later = 0;
  bool switching = false;  // another model was picked while the queue still works with the old one
};

struct Job {
  enum Kind { Load, Reattach, AddFile, Import, SaveMainCue, SaveHotCue, ClearHotCue, HistoryStart, HistoryUpdate, Export, RecFinish, LoadSample, Sync, SyncInfo, RestoreSamples,
              SaveGrid, SaveMemCues, SaveHotStyle, SaveTrackColor, Reanalyse, PreviewLoad, SuggestCues, SyncCues, StemsReady, VerifyStick, SeqSave, RefreshLinks, Duplicates,
              ExportCheck, FollowCues, SharedOp, ScanFolder, FillOverviews, StemsFailed, ImportForeign, SyncGrid, StemsList } kind = Load;
  int deck = -1;
  std::int64_t track_id = 0;
  std::string path;
  int slot = 0;
  double ms = 0;
  // track preparation payloads
  double ms_end = -1;                 // SaveHotCue: loop end
  std::vector<BeatSection> grid;      // SaveGrid
  std::vector<Cue> cues;              // SaveMemCues
  std::string text;                   // SaveHotStyle: the name
  int color = -1;                     // SaveHotStyle / SaveTrackColor
  bool flag = false;                  // SaveGrid: lock the grid; PreviewLoad: start playing; ExportCheck: show the report even when it is clean
  std::int64_t batch = 0;             // FollowCues: the journal batch of the grid edit
  std::shared_ptr<ApiExportRequest> export_req;  // Export: every option (null = the panel / settings)
  std::shared_ptr<StemBatch> stems;               // StemsList
};

struct TreeItem {
  enum Kind { Collection, Folder, Playlist, HistoryHeader, HistorySession, Smart, DiskHeader, DiskFolder, Missing, Dynamic } kind = Collection;  // Missing: the built-in list of tracks whose file is gone
  std::int64_t id = 0;
  int depth = 0;
  std::string name;
  int count = 0;
  std::string path{};  // DiskFolder: the directory
  bool watched = false;  // DiskFolder: a watched music folder (rescanned at start and when opened)
};

inline std::int64_t wall_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

inline std::string date_text(std::int64_t ms) {
  const std::time_t t = static_cast<std::time_t>(ms / 1000);
  std::tm tm{};
  localtime_r(&t, &tm);
  char buf[32];
  std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &tm);
  return buf;
}

using Rect = skin::Rect;
constexpr int kUiDecks = 4;  // decks the UI can show (the engine runs kMaxDecks)

constexpr Color kHot[kHotCues] = {rgba(255, 92, 92),  rgba(255, 160, 60), rgba(250, 220, 70), rgba(110, 220, 90),
                                  rgba(60, 210, 200), rgba(80, 150, 255), rgba(170, 110, 255), rgba(255, 110, 200),
                                  rgba(255, 140, 120), rgba(255, 200, 120), rgba(210, 230, 110), rgba(130, 235, 160),
                                  rgba(110, 225, 235), rgba(130, 180, 255), rgba(200, 150, 255), rgba(255, 150, 220)};

struct SkinEntry {
  std::string name, path;  // name = file or folder stem
  bool phone = false;      // has a layout for a phone
};

// What the settings panel shows about library sync. Written by the loader thread (it owns the SyncEngine's
// library connection), read by the UI thread; guarded by App::state_mutex_.
struct SyncSummary {
  bool running = false;        // a sync job is queued or running
  bool known = false;          // a status has been read at least once
  std::int64_t last_ms = 0;    // last completed sync (0 = never)
  bool last_ok = true;
  std::string error;           // last failure
  int sent = -1, received = -1;  // changes of the last sync run in this session (-1 = unknown)
  int other_devices = 0;       // devices seen in the folder besides this one
  int skipped = 0;             // files of other devices the last run could not use (passphrase mismatch)
  int links_pending = 0;       // linked mix points known here whose track is not in this library yet
  int analysis_applied = 0;    // analysis items written into the library from other devices
  // The audio step of the last run (valid when audio_ran).
  bool audio_ran = false, audio_ok = true;
  std::string audio_error;
  int audio_exported = 0, audio_already = 0, audio_imported = 0, audio_relinked = 0, audio_skipped = 0, audio_waiting_budget = 0,
      audio_waiting_files = 0, audio_failed = 0;
  std::uint64_t audio_exported_bytes = 0, audio_imported_bytes = 0, audio_store_bytes = 0;
  int audio_removed = 0, audio_cleanup_pending = 0;  // stored audio nothing uses any more: deleted this run / still inside its grace period
  std::uint64_t audio_freed_bytes = 0;
};

// One window of the UI. In single-window mode these exist too (they hold the arrangement of the modules that are
// docked into the one window); with a multi-window shell each is a native window.
struct Win {
  std::uint32_t id = 0;
  std::string name;   // skin window id ("main", "four", "browser") or "panel"
  std::string role;   // main, browser, ... or the panel kind
  bool panel = false; // the application panel window (settings, ...)
  int skin_index = -1;
  skin::WinState st;  // persisted per skin: position, user scale, size, visibility, stacking, docked-to
  float pt_w = 0, pt_h = 0;               // content size the core wants, points
  std::uint32_t move_seq = 1;
  float px_w = 0, px_h = 0, backing = 1;  // as the shell reported them
  bool reported = false;                  // the shell told us where the window is
  bool placed = false;                    // the core chose or restored the position (a position the shell merely made up does not count)
  ui::Input raw;                          // pointer state of this window (points)
  std::unique_ptr<ui::SkinView> view;
  skin::WindowShape shape;
  bool shape_built = false;
  std::vector<dh_vertex> vtx;
  std::vector<std::uint32_t> idx;
  std::vector<dh_draw_cmd> cmds;
  dh_frame frame{};
  bool popup = false;                     // panel anchored to a control: closes when it loses focus
  bool has_anchor = false;
  float anchor_x = 0, anchor_y = 0;       // desktop point the pop-up hangs from
  bool focused = false;
  bool in_drag = false;                   // moved by a core-driven drag: ignore the shell's move echoes
  bool dirty = false;
  double dirty_at = 0;
  std::string title;
  float user_scale() const { return st.scale; }
};

// A single-line text field shared by the overlays: the focused one receives typed text.
struct Field {
  std::string text;
  bool secret = false;  // drawn as dots
};

// State of the recording panel (what the user has picked and is editing; the recording itself is the CaptureService).
struct CaptureUi {
  std::vector<std::string> devices;
  std::string device;           // "" = the system default input
  int channel = 0;
  bool stereo = true;
  bool again = false;           // show the recorder although a finished side is held
  bool seen_stopped = false;    // the finished side has been handed to the analysis
  float in_scroll = 0, list_scroll = 0;
  int drag = -1, sel = -1;      // split point being dragged / selected (index)
  std::uint64_t drag_frame = 0;
  std::vector<float> env;       // the side's envelope for the width drawn
  int env_w = 0;
  bool env_dirty = true;
  Field name, artist, album;
  std::vector<Field> titles;
  bool dc = false, rumble = false, declick = false, normalise = false, fades = false, aiff = false, flac = false;
  int bits = 24;
  double min_gap = 1.0, min_depth = 15.0;
  std::string note;
};

}  // namespace detail

using namespace detail;

// Programs and preset files of one plug-in unit, as the chain editor shows them (read from the engine, see app_chain.cpp).
struct ChainPluginPresets {
  int target = -1, unit = -1;
  bool read = false, supported = false;
  int current = -1;
  std::vector<std::pair<int, std::string>> programs;  // number, name
  struct File { std::string name, path, scope; };
  std::vector<File> files;
};

class App final : public ControlSink, public ApiHost, public ui::SkinHost {
 public:
  App(const dh_platform& platform, const dh_config& config);
  ~App() override;

  void set_display(float w, float h, float scale, float il, float it, float ir, float ib) {
    width_px_ = w;
    height_px_ = h;
    scale_ = scale > 0 ? scale : 1;
    inset_[0] = il / scale_;
    inset_[1] = it / scale_;
    inset_[2] = ir / scale_;
    inset_[3] = ib / scale_;
  }
  void set_modifiers(std::uint32_t mods) { mods_ = mods; }
  void pointer(dh_ptr_kind kind, float x, float y, int clicks, std::uint32_t id = 0);
  void context_click(float x, float y);
  void hover(float x, float y);  // a trackpad pointer on a touch device
  bool keep_awake() const { return keep_awake_; }  // a deck is playing
  Haptic take_haptic() { return std::exchange(felt_, Haptic::None); }
  void set_background(bool on);  // the shell's window left the screen or came back (capi.h)
  // The host's menu in place of the top row of buttons (capi.h).
  void set_host_menu(bool shown) { host_menu_ = shown; }
  std::uint32_t host_menu(dh_menu_entry* out, std::uint32_t cap);
  void host_menu_run(const std::string& id);
  void scroll(float dy) { raw_.scroll += dy / (scale_ * fit_); }
  void scroll_at(float x, float y, float dy) {
    if (touch_ && !raw_.down) {  // a trackpad on a touch device: no pointer moves precede the scroll
      raw_.x = x / (scale_ * fit_);
      raw_.y = y / (scale_ * fit_);
    }
    scroll(dy);
  }
  void pinch(float magnification) { raw_.magnify += magnification; }
  void key(dh_key key, std::uint32_t mods);
  void text(const char* utf8);
  // Keyboard shortcuts (app_keys.cpp). key_event is the full-fidelity path (physical key, key-up, repeat); it returns true when
  // a shortcut took the key, and the shell must then not also send its text. key() and text() stay for shells that only know those.
  bool key_event(std::uint32_t physical, std::uint32_t character, std::uint32_t mods, bool down, bool repeat);
  void key_release_all();
  // For the API: the effective keymap as JSON, and replacing the user's overrides (a .dhkeys text; "" resets to the defaults).
  std::string keymap_json();
  bool keymap_set_user(const std::string& dhkeys_text, std::vector<std::string>& warnings, std::string& error);
  std::string api_keymap_json() override { return keymap_json(); }
  bool api_keymap_set(const std::string& t, std::vector<std::string>& w, std::string& e) override { return keymap_set_user(t, w, e); }
  StemService* api_stems() override { return stems_.get(); }
  LightingBridge* api_lighting() override { return lighting_.get(); }
  AutomixService* api_automix() override { return automix_.get(); }
  CaptureService* api_capture() override { return capture_.get(); }
  VideoService* api_video() override { return video_.get(); }
  bool api_automix_control(const std::string& name, bool has_value, double value, std::string& error) override {
    return automix_control(name, has_value, value, error);
  }
  void set_add_files(void (*fn)(void*), void* user) {
    add_files_ = fn;
    add_files_user_ = user;
  }
  void open_file(const std::string& path, float x, float y);
  void audio_route() { audio_recheck_ = true; }
  const dh_frame* frame();

  // ---- multi-window shells (app_windows.cpp) ----
  void set_capabilities(std::uint32_t caps) { caps_ = caps; }
  void begin_frame(double dt);
  std::uint32_t window_list(dh_window_info* out, std::uint32_t cap);
  void window_display(std::uint32_t id, float w_px, float h_px, float backing);
  const dh_frame* window_frame(std::uint32_t id);
  const dh_frame* end_frame();
  void window_pointer(std::uint32_t id, dh_ptr_kind kind, float x, float y, int clicks);
  void window_context_click(std::uint32_t id, float x, float y);
  void window_scroll(std::uint32_t id, float dy);
  void window_pinch(std::uint32_t id, float magnification);
  void window_open_file(std::uint32_t id, const std::string& path, float x, float y);
  dh_hit hit_test(std::uint32_t id, float x, float y);
  void window_drag(std::uint32_t id, dh_drag_kind kind, dh_drag_phase phase, float gx, float gy, std::uint32_t mods);
  void window_event(std::uint32_t id, dh_window_event kind, float a, float b);
  void window_set_visible(std::uint32_t id, bool visible);
  void windows_reset();
  std::string api_debug_windows() override;
  std::string api_debug_hit(const std::string& window, float x, float y) override;

  // ApiHost (called from API threads)
  IEngine& api_engine() override { return *engine_; }
  bool api_load(int deck, std::int64_t track_id, std::string& error) override {
    if (engine_->deck(deck).playing) {
      error = "deck is playing; stop it before loading";
      return false;
    }
    request_load(deck, track_id);
    return true;
  }
  void api_add_file(const std::string& path, int deck) override {
    Job j;
    j.kind = Job::AddFile;
    j.path = path;
    j.deck = deck >= 0 && !engine_->deck(deck).playing ? deck : -1;
    post(j);
  }
  std::string api_export_report() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return last_export_report_;
  }
  bool api_export(const std::string& destination, std::int64_t playlist_id, std::string& error, bool convert_incompatible,
                  const std::string& player_profile) override {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (exporting_) {
        error = "an export is already running";
        return false;
      }
      exporting_ = true;
    }
    Job j;
    j.kind = Job::Export;
    j.path = destination;
    j.track_id = playlist_id;
    j.flag = convert_incompatible;
    j.text = player_profile;
    post(j);
    return true;
  }
  bool api_export_ex(const ApiExportRequest& req, std::string& error) override {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (exporting_) {
        error = "an export is already running";
        return false;
      }
      exporting_ = true;
    }
    Job j;
    j.kind = Job::Export;
    j.path = req.destination;
    j.export_req = std::make_shared<ApiExportRequest>(req);
    post(j);
    return true;
  }
  std::string api_device_backup_dir() override { return data_dir_ + "/device-backups"; }
  void api_library_changed() override { rows_dirty_ = true; }
  void api_tracks_added() override {
    rows_dirty_ = true;
    if (analyser_) analyser_->enqueue_unanalysed();
  }
  std::string api_analysis_json() override;
  void api_sync_run() override {
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      sync_.running = true;
    }
    post_kind(Job::Sync);
  }
  std::string api_sync_json() override;
  void api_browser_changed() override {
    browser_reload_ = true;
    settings_synced_ = true;
    rows_dirty_ = true;
  }
  void api_cues_changed(const std::vector<std::int64_t>& track_ids) override {
    for (const std::int64_t id : track_ids) {
      for (int d = 0; d < kMaxDecks; ++d) {
        bool holds = false;
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          holds = decks_[d].row.id == id && decks_[d].audio;
        }
        if (!holds) continue;
        Job j;
        j.kind = Job::SyncCues;
        j.track_id = id;
        post(std::move(j));
        break;
      }
    }
  }
  bool api_record(bool start, std::string& path, std::string& error) override { return record(start, path, error); }
  void api_load_sample(int slot, const std::string& path) override {
    Job j;
    j.kind = Job::LoadSample;
    j.slot = slot;
    j.path = path;
    post(j);
  }
  bool api_prep(int deck, const std::string& action, const PrepArgs& args, std::string& error) override {
    return prep(deck, action, args, error);
  }
  std::string api_deck_prep_json(int deck) override;
  bool api_preview_load(std::int64_t track_id, bool play, std::string& error) override { return preview_start(track_id, play, error); }
  std::string api_preview_title() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return preview_.title;
  }
  std::string api_status() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return status_;
  }
  std::string api_audio_device() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return audio_label_;
  }

  std::mutex used_mutex_;
  std::unordered_map<std::string, std::chrono::steady_clock::time_point> used_;
  // ControlSink (called from the controller thread)
  void command(const Command& c) override {
    engine_->send(c);
    if (c.op != Op::JogTurn && c.op != Op::JogTouch) mark_used(command_control_name(c));
  }
  // A control was used by a controller or a shortcut: its widget lights up for a moment (any thread).
  void mark_used(const std::string& control);
  float used_glow(const std::string& control);  // 1 just used .. 0 not lit
  void browse(int steps) override;
  void browse_press() override;
  void load_selected(int deck) override;

  // ui::SkinHost (UI thread)
  bool read_number(const ui::Target& t, double& v) override;
  bool read_text(const ui::Target& t, std::string& out) override;
  bool read_flag(const ui::Target& t) override;
  void press(const ui::Target& t) override;
  void release(const ui::Target& t) override;
  void felt(Haptic h) override { if (touch_ && h > felt_) felt_ = h; }
  void set_number(const ui::Target& t, double v) override;
  double beat_age_ms(const ui::Target& t) override;
  float activity(const ui::Target& t) override;
  void control_lit(const ui::Target& t, const skin::Rect& r, float lit) override;  // app_autodj.cpp: AutoDJ's sparkles
  void draw_custom(const skin::ResolvedWidget& w, const ui::Target& t, const skin::Style& st, const Rect& r) override;

 private:
  // ---- background work ----------------------------------------------------------
  void post(Job j) {
    {
      std::lock_guard<std::mutex> lock(job_mutex_);
      jobs_.push_back(std::move(j));
    }
    job_cv_.notify_one();
  }
  void post_kind(Job::Kind k) {
    Job j;
    j.kind = k;
    post(std::move(j));
  }
  void loader_main();
  void control_main();
  void run_job(Library& lib, const Job& j);
  void sync_job(Library& lib, bool run);
  // ---- watched music folders (app_folders.cpp) ----
  void add_music_folder(const std::string& dir);  // UI thread: watch it, show the Folders source, scan it
  void choose_music_folder();                     // UI thread: the folder dialog, then add_music_folder
  void request_scan(const std::string& dir);      // any thread; "" = every watched folder. Runs on the loader thread.
  void scan_job(Library& lib);
  bool finish_cloud_track(Library& lib, std::int64_t id, const std::string& path);  // false while the file is not here
  std::int64_t add_track_file(Library& lib, const std::string& path, bool* fresh = nullptr);  // loader thread
  std::mutex scan_mutex_;
  std::vector<std::string> scan_requests_;  // scan_mutex_
  bool scan_running_ = false;               // scan_mutex_: a ScanFolder job is queued or running
  std::deque<std::string> scan_todo_;       // loader thread: new files still to add
  int scan_added_ = 0;                      // loader thread
  std::string add_folder_pending_;          // UI thread: "+" was clicked in the tree; the dialog opens after the tree is drawn
  void restore_sampler(Library& lib, bool reload);
  // start_ms > 0: the deck is left paused there in place of the track's load cue (a deck of the last run, put back).
  void load_track(Library& lib, int deck, std::int64_t track_id, bool attach_only = false, double start_ms = 0);
  std::vector<session_record::Deck> decks_on_now() const;
  // Gives the deck the stems of its track when the stem cache has them (setting stems.auto_attach, default on).
  void attach_stems(Library& lib, int deck, std::int64_t track_id);
  // Separates the stems of the tracks that have none yet. manual: the user asked (says what happened); otherwise the
  // automatic setting (stems.auto_separate) did, and only a problem is reported.
  void request_stems(Library& lib, const std::vector<std::int64_t>& ids, bool manual);
  // The same, asked for by the user for any number of tracks: the loader thread does it a few tracks at a time, so
  // neither the screen nor a deck load waits for a whole folder. Any thread.
  void post_stems(std::vector<std::int64_t> ids);
  // Looks at the next `limit` tracks of the batch. False: separation is not possible (the status says why).
  bool stems_step(Library& lib, StemBatch& batch, bool manual, std::size_t limit);
  void stems_report(const StemBatch& batch);
  bool auto_separate(Library& lib) { return lib.setting("stems.auto_separate", "0") == "1"; }
  int pad_bank_[kMaxDecks] = {};  // 0: pads 1-8, 1: 9-16 (skin pad grids with fewer than 16 pads)
  // ---- performance pads (app_pads.cpp). UI thread unless noted.
  PadConfig pad_cfg_;                      // what the hot cue, pad FX and beat jump pads do
  std::string pad_cfg_text_;               // its text, for the control thread (state_mutex_)
  std::atomic<bool> pad_cfg_push_{true};   // the hub has not been given it yet
  int pad_mode_[kMaxDecks] = {};           // 0 hot cue, 1 pad FX, 2 beat jump, 3 sampler; above: the controller's other modes
  double pad_mode_local_[kMaxDecks] = {};  // when the mode was set on screen
  bool pad_shift_[kMaxDecks] = {};         // SHIFT held on the controller
  int pad_jump_page_ = 0;                  // beat jump sizes are multiplied by 2^page
  double pads_polled_ = 0;
  int pads_tab_ = 0;                       // the mode the pads panel shows
  int pad_fx_held_ = 0;                    // (deck + 1) * 100 + pad of the pad FX pad held on screen
  Rect pads_row_rect_[kSamplerSlots];      // the panel's sampler rows: a file dropped on one loads into the slot
  std::uint32_t jog_art_id_[kMaxDecks] = {};
  std::shared_ptr<const gfx::Image> jog_art_src_[kMaxDecks];
  static std::string beats_text(float beats);
  // ---- waveform previews in the track list (app_preview_col.cpp)
  struct RowWave {
    std::vector<std::uint8_t> lmh;  // Library::overview
    float floor[3] = {0, 0, 0};     // each band's quiet level (0..255), for drawing
    std::vector<Cue> cues;
    double fetched = 0;
  };
  std::unordered_map<std::int64_t, RowWave> row_waves_;  // UI thread (browse_mutex_ held while the list is drawn)
  int row_wave_fetches_ = 0;                             // this frame
  std::atomic<double> preview_seek_frac_{-1};            // where the preview being loaded starts (0..1), -1: its start
  std::atomic<bool> overview_fill_pending_{false};        // the highlighted track is being decoded for its overview
  std::atomic<std::int64_t> overview_filled_id_{0};      // the track that job just finished with
  std::int64_t overview_sel_ = 0, overview_asked_ = 0;   // UI thread: the highlighted track, and the one asked for last
  double overview_sel_since_ = 0;
  std::vector<std::int64_t> overview_queue_;             // UI thread: the tracks of the open playlist / folder still to look at
  std::size_t overview_next_ = 0, overview_rows_ = 0;
  TreeItem::Kind overview_view_ = TreeItem::Collection;  // what the queue was built from
  std::int64_t overview_playlist_ = 0, overview_first_ = 0, overview_last_ = 0;
  static std::vector<WavePoint> pool_wave(const TrackAudio& audio, std::size_t columns);
  static std::vector<std::uint8_t> make_overview(const TrackAudio& audio, std::size_t columns = 480);
  void store_overview(Library& lib, std::int64_t track_id, const TrackAudio& audio);  // loader thread
  void overview_fill_job(Library& lib, std::int64_t track_id);                        // loader thread
  void overview_fill_tick(double now);                                                // UI thread, every frame
  // Draws the cell; true when a click in it was taken (the preview starts or seeks there).
  bool draw_row_wave(const Rect& cell, const TrackRow& t, bool pressed);
  void pads_load_config(Library& lib);
  void pads_store_config();
  void pads_poll();
  void set_pad_mode(int di, int mode);
  void pad_fx(int di, int pad, bool on);
  void load_sample_from_selection(int slot);
  void clear_sample(int slot);
  void draw_pads_panel(const Rect& m);
  void setup_engine(const std::vector<std::string>& mapping_folders);
  // ---- the Controller panel (app_controller.cpp) ----
  std::vector<std::string> mapping_folders_;
  std::vector<MappingFileInfo> ctl_files_;
  std::vector<std::string> ctl_names_, ctl_synced_;
  std::size_t ctl_connected_count_ = 0;
  std::atomic<bool> ctl_resync_{false};
  std::atomic<bool> seq_ready_{false};  // the stored patterns are in the engine: changes may be saved now
  SeqWatch seq_watch_;                  // control thread only
  double seq_dirty_at_ = 0;
  bool seq_dirty_ = false;
  int ctl_sel_ = 0;
  ControllerPrefs ctl_prefs_;
  Field f_ctl_ticks_;
  bool ctl_measure_ = false;
  double ctl_measured_ = 0, ctl_measure_poll_ = 0, ctl_last_sync_ = 0;
  std::string ctl_note_;
  void controller_reload();
  // ---- linked mix points and vocal regions (app_links.cpp) ----
  std::atomic<int> links_rev_{0};  // bumped when links or vocal regions changed (the API, the panel, a finished analysis)
  int links_seen_ = 0;             // control thread
  std::thread vocals_thread_;
  std::mutex vocals_mutex_;
  std::condition_variable vocals_cv_;
  struct VocalWork {
    std::int64_t track_id = 0;
    std::string root, key;
  };
  std::deque<VocalWork> vocals_queue_;
  std::set<std::int64_t> vocals_pending_;
  std::vector<MixLink> tag_links_out_, tag_links_in_;  // the track details panel
  std::map<std::int64_t, std::string> tag_link_titles_;
  bool tags_links_stale_ = true;
  void deck_extras_load(Library& lib, DeckInfo& info, std::int64_t track_id);
  void queue_vocals(Library& lib, std::int64_t track_id, bool force);
  void vocals_main();
  void links_refresh_loop();  // control thread: reload what decks draw when links_rev_ moved
  bool link_decks(int from_deck, int to_deck);  // 0-based; UI thread
  void tag_links_refresh();
  void draw_tag_links(const Rect& r);
  void draw_link_marks(const DeckInfo& info, const Rect& r, double sr, const std::function<float(double)>& x_of, const ui::Theme& th);
  std::int64_t api_deck_track(int deck) override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return deck >= 0 && deck < kMaxDecks && decks_[deck].audio ? decks_[deck].row.id : 0;
  }
  void api_links_changed() override { ++links_rev_; }
  void controller_sync(double now);
  void controller_select(int index);
  void controller_apply();
  bool controller_switch_decks(int layer = -1);  // every connected controller with switchable deck sides; true when one switched
  void draw_controller(const Rect& m);
  std::string controllers_json(Library& lib);  // called from API threads with the API's own library handle
  std::string api_controllers_json(Library& lib) override { return controllers_json(lib); }
  void start_signal_watch();
  void stop_signal_watch();
  void start_audio();
  void restart_audio();
  void apply_track_storage();
  void apply_input(bool force);  // microphone input from the settings (opens nothing while none is chosen)
  void set_status(const std::string& s) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    status_ = s;
    DH_LOG(Info, "%s", s.c_str());
  }
  void request_load(int deck, std::int64_t track_id);
  void setup_automix();
  bool automix_control(const std::string& action, bool has_value, double value, std::string& error);
  // ---- AutoDJ and the AI settings (app_autodj.cpp)
  void setup_autodj();
  void autodj_glow_tick();                     // keeps the controls of running automix ramps lit
  void autodj_refresh_advisers();              // who decides per deck, from the settings and the stored keys
  std::int64_t autodj_generate();              // builds a set and stores it as a playlist; 0 = nothing to build from
  bool autodj_control(const std::string& action, bool has_value, double value, std::string& error);
  std::string autodj_line(const autodj::LogEntry& e) const;
  void draw_autodj(const Rect& m);
  void draw_autodj_presence(bool with_box = true);  // while AutoDJ runs: the sparkling edge and, on one window, the status box
  bool autodj_box_window(const Win& w) const;     // of several windows, the one that carries the status box
  void draw_star(float cx, float cy, float size, Color c);
  void draw_ai_section(float x, float& y, float rw);
  void ai_fields_load();
  void commit_ai_fields();
  void queue_selected(bool play_next);
  bool record(bool start, std::string& path, std::string& error);
  std::string source_db() const {
#if defined(_WIN32)
    const char* base = std::getenv("APPDATA");
    return base ? std::string(base) + "\\Pioneer\\rekordbox\\master.db" : std::string();
#else
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/Library/Pioneer/rekordbox/master.db" : std::string();
#endif
  }

  // ---- browser state (app.cpp) ---------------------------------------------------
  void refresh_rows();
  void move_selection(int steps);
  void apply_tree_selection();
  void commit_rename();
  bool view_is_editable_playlist() const {
    return view_ == TreeItem::Playlist && sort_ == SortKey::Default && search_.empty();
  }

  // ---- track preparation: grid editing, cues, loops, waveform zoom (app_prep.cpp) ---------------------------------
  bool prep(int deck, const std::string& action, const PrepArgs& a, std::string& error);  // any thread
  bool prep_grid(int deck, const std::string& action, const PrepArgs& a, std::string& error);
  bool prep_cue(int deck, const std::string& action, const PrepArgs& a, std::string& error);
  void commit_grid(int deck, std::int64_t track_id, const gridedit::Grid& next, bool push_undo);
  void commit_mem(int deck, std::int64_t track_id, std::vector<MemCue> mem);
  void send_meta(int deck, std::int64_t track_id, const std::vector<GridSection>& grid, const std::vector<MemCue>& mem, double bpm);
  void reanalyse(Library& lib, int deck, std::int64_t track_id);
  // The stored grid and phrases of `track_id` onto a deck that holds it (loader thread); the grid it had is undoable.
  void show_stored_grid(Library& lib, int deck, std::int64_t track_id);
  // "Analyse again" for many tracks, in the background queue (app_analyse.cpp). Any thread.
  void reanalyse_tracks(const std::vector<std::int64_t>& ids);
  void cancel_reanalyse();
  // Cue suggestions for the loaded track (loader thread): free hot slots only, one journalled batch; then the deck is synced.
  void suggest_cues_job(Library& lib, int deck, std::int64_t track_id, bool memory, bool redo = false);
  // Brings the engine and the display of every deck holding `track_id` in step with the library's cues (adds only).
  void sync_deck_cues(Library& lib, std::int64_t track_id, const std::set<int>* replace = nullptr);
  HabitCache habit_cache_;
  void open_cue_editor(int deck, int slot, int mem_index);
  void apply_cue_editor(bool remove);
  void set_wave_zoom(int deck, double seconds);
  // The scroll-speed lock: every deck's scrolling waveform has the same zoom and passes at the same speed on screen.
  void set_wave_lock(bool on, int from_deck);
  double wave_window(int deck, double tempo) const;  // seconds of track the scrolling waveform shows
  // ---- right-click menus and mouseover tips (app_popups.cpp) -------------------------------------------------------
  // One menu at a time, in the window it was opened in. It is drawn after everything else of that window and takes the
  // next click: on an entry that runs it, anywhere else that only closes the menu.
  struct MenuItem {
    std::string label;
    std::function<void()> run;  // empty: a heading, not selectable
    bool checked = false;
    bool separator = false;     // a line before this entry
  };
  void open_menu(std::vector<MenuItem> items);  // at the pointer; uses up the right-click (in_.context)
  void menu_input();                            // start of a window's pass
  void draw_popups(float w, float h);           // end of a window's pass: the menu, or the mouseover tip
  // Mouseover tips (setting ui.tips, on unless "0"): what is under the pointer says what it is once the pointer rests.
  void tip(const Rect& r, const std::string& text);  // for what the application draws itself
  std::string widget_tip(const skin::ResolvedWidget& w, const ui::Target& t);
  void skin_popups(ui::SkinView& view);  // after a skin view's frame: its hovered widget's tip and right-click menu
  void track_menu(std::int64_t track_id);
  void tree_menu(int index);
  void add_analyse_stop(std::vector<MenuItem>& items);
  void deck_menu(int deck);
  void hotcue_menu(int deck, int slot);
  std::vector<MenuItem> wave_menu_items(int deck);
  void load_prep_settings();
  // Marker under the pointer on a zoomed waveform, for dragging and double-click editing: kind 1 hot cue, 2 memory cue, 3 main cue.
  struct CueHit {
    int kind = 0, index = -1;
  };
  CueHit cue_hit_test(int di, const Rect& r, const DeckView& v, const DeckInfo& info, double window, float x, float y) const;

  // ---- skins and layout (app_skin.cpp) ------------------------------------------------
  void scan_skins();
  bool use_skin(const std::string& name, bool persist);
  void cycle_skin();
  bool skin_fits(const SkinEntry& e) const;
  void cycle_language();
  void toggle_layout();
  void do_action(const ui::Target& t);
  void draw_skin_ui();
  // Phrase sections as coloured bands (ms0..ms1 spans x0..x0+w); `labels` adds the name and energy under the band.
  void draw_phrase_bands(const DeckInfo& info, float x0, float y, float w, float h, double ms0, double ms1, bool labels,
                         const ui::Theme& th);
  void draw_wave(int di, const Rect& r, const DeckView& v, const DeckInfo& info, Color base, const ui::Theme& th, bool zoomed);
  void draw_overview(int di, const Rect& r, const DeckView& v, const DeckInfo& info, Color base, const ui::Theme& th);
  void draw_jog(int di, const Rect& r, const DeckView& v, Color base, const skin::Style& st, bool hardware);
  void draw_platter(float cx, float cy, float rad, float turn, float played, bool playing, Color base);
  static constexpr float kJogTop = 0.78f;  // the part of a wheel, from the middle, that scratches; the rim bends
  void draw_pads(const ui::Target& t, const skin::ResolvedWidget& w, const Rect& r, const skin::Style& st);
  void draw_sampler_grid(const Rect& r, int cols, int rows, const ui::Input& in);
  bool import_available();
  void draw_tree(const Rect& r, const ui::Theme& th);
  void draw_tracks(const Rect& r, const ui::Theme& th, const std::string& columns, float row_h);
  void prepare_track_columns(const std::string& columns);                        // UI thread, before taking browse_mutex_
  void draw_tracks_locked(const Rect& r, const ui::Theme& th, float row_h);     // browse_mutex_ held
  void draw_search(const Rect& r, const skin::Style& st, const std::string& hint);
  // ---- pre-listen (app_browser.cpp)
  bool preview_start(std::int64_t track_id, bool play, std::string& error);  // any thread
  void preview_toggle();                                                       // UI thread: the selected row
  void load_preview(Library& lib, std::int64_t track_id, bool play);           // loader thread
  void draw_preview_strip(const Rect& r, Color base);
  // ---- browser columns, selection, drag and drop, compatible filter (app_browser.cpp)
  void load_browser_settings(const std::string& skin_default);
  void save_browser_settings();
  std::vector<std::int64_t> selected_ids();                 // browse_mutex_ held
  bool file_missing(const TrackRow& t);                     // cached per refresh
  std::set<std::int64_t> dynamic_ids_;                      // grids with more than one tempo; cached per refresh
  void tempo_menu_items(std::vector<MenuItem>& items, std::int64_t track_id);  // the per-track tempo override
  void set_tempo_override(std::int64_t track_id, const char* mode);
  // Files that are not on this computer (app_local.cpp).
  std::string local_folder(Library& lib);  // setting local.folder, else Music/DeckHand/Local in the home folder
  void local_start();
  void local_stop();
  void local_main();                                         // the worker
  std::vector<TrackRow> local_candidates(Library& lib);
  void request_local(const std::vector<std::int64_t>& ids);  // any thread
  void request_local_list(std::int64_t id, bool folder);      // any thread: the worker reads the list
  // Work over many files, done by the worker so that the UI thread never waits for a share or a drive.
  struct LocalCmd {
    enum Kind { CopyList, CopyFolder, CopyIds, CopyAll, Restore, RestoreAll } kind = CopyAll;
    std::int64_t id = 0;            // CopyList / CopyFolder
    std::vector<std::int64_t> ids;  // CopyIds / Restore
  };
  void local_post(LocalCmd c);                             // any thread
  void local_run(Library& lib, const LocalCmd& c);         // the worker
  // What the worker found out about the files of the library, for the marks in the tree and the table.
  struct LocalMarks {
    std::set<std::int64_t> lists, missing;  // playlists with a file elsewhere; tracks whose file is gone
    std::map<std::string, bool> dirs;       // directory -> not on this computer
  };
  void local_scan(Library& lib);                           // the worker
  void apply_local_marks();                                // UI thread; takes browse_mutex_
  bool track_remote(const TrackRow& t);                      // cached per refresh
  void local_refresh_marks();                              // asks the worker for a new scan
  void draw_remote_mark(float x, float y, Color c);
  void draw_local_settings(float x, float& y, float rw);
  std::thread local_thread_;
  std::mutex local_mu_;
  std::condition_variable local_cv_;
  std::deque<std::int64_t> local_queue_;     // local_mu_
  std::set<std::int64_t> local_failed_;      // local_mu_: not retried by the automatic step
  bool local_manual_ = false;                // local_mu_: the queue holds something asked for by hand
  std::atomic<int> local_left_{0};
  std::deque<LocalCmd> local_cmds_;          // local_mu_
  bool local_marks_wanted_ = false;          // local_mu_
  std::optional<LocalMarks> local_marks_out_;  // local_mu_: a finished scan the UI has not taken yet
  std::set<std::int64_t> missing_ids_;       // UI thread (browse_mutex_): from the last scan
  std::map<std::string, bool> remote_dir_;   // per directory, replaced by each scan
  std::set<std::int64_t> remote_lists_;      // playlists that hold a file that is not here
  bool compat_reference(double& bpm, std::string& key);     // the track the compatible filter is about
  void drop_rows_on_playlist(std::int64_t playlist_id);     // browse_mutex_ held
  void playlist_action(const std::string& which);
  Color deck_color(int di) const { return theme_.deck[std::clamp(di, 0, 3)]; }
  Rect inner_rect() const;

  // ---- overlays (app_panels.cpp) ----------------------------------------------------
  enum class Panel { None, Settings, Sampler, Learn, Tags, Relink, Export, AddTo, CueEdit, Columns, Smart, Shortcuts, Tools, Suggest, PrepMode, Controller, Pads, Trash, Layouts, Locate, Chain, Capture, Confirm, ExportReport, Shared, Metadata, Video, AutoDj };
  bool overlay_open() const { return panel_ != Panel::None; }
  void open_panel(Panel p);
  void close_panel();
  void commit_settings();
  std::string export_what_();
  void draw_overlays();
  // ---- keyboard shortcuts (app_keys.cpp)
  void load_keymap();
  bool save_keymap();
  bool text_has_keyboard();  // a text field (search, rename, overlay field) is taking typed characters
  void run_key_call(const KeyCall& c);
  void do_ui_action(const std::string& name, bool has_value, double value);
  void draw_shortcuts(const Rect& m);
  void keys_commit_capture(const KeyChord& chord);
  void keys_export_cheat_sheet();
  void draw_settings(const Rect& m);
  // ---- mixer laws (app_mixer.cpp) and the metadata fill (app_metadata.cpp)
  void send_mixer_field(mixer::MixerField f, float v);
  void apply_mixer_settings();                 // load "mixer.*" from the library, send all fields, tell automix
  void resend_mixer();                         // send the cached laws again (after an audio restart)
  void mixer_changed(const mixer::Settings& s);
  void set_mixer_pref(const MixerPref& p, float v);
  void draw_mixer_section(float x, float& y, float rw);
  void api_mixer_apply(const mixer::Settings& s) override;
  MetadataJob* api_metadata() override { return meta_.get(); }
  // ---- video decks (app_video.cpp)
  void video_init();
  void video_tick(double now);
  void open_video_panel();
  void draw_video_section(float x, float& y, float rw);
  void draw_video_panel(const Rect& m);
  void draw_metadata_section(float x, float& y, float rw);
  void draw_metadata_panel(const Rect& m);
  void open_metadata_panel();
  void draw_sampler(const Rect& m);
  void draw_sequencer(const Rect& r);
  void draw_learn(const Rect& m);
  void draw_tags(const Rect& m);
  void draw_relink(const Rect& m);
  void draw_tools(const Rect& m);  // app_tools.cpp: stem models, trash, edit history, duplicates
  void tools_reload();
  void duplicates_job(Library& lib);  // loader thread: hashes some files and looks for duplicates
  // ---- suggestions and preparation mode (app_next.cpp) ----
  void draw_suggest(const Rect& m);
  void draw_prep_mode(const Rect& m);
  void draw_prep_badge();
  bool suggest_key(const std::string& key);
  bool prep_key(const std::string& key);
  std::int64_t selected_track_id();
  std::int64_t next_seed();
  int free_deck() const;
  void next_refresh(bool force);
  void next_load(std::int64_t id);
  void next_queue(std::int64_t id, bool play_next);
  void queue_top_suggestion();
  std::string next_reason(const NextTrack& n);
  void prep_enter();
  void prep_leave();
  void prep_load(int slot, std::int64_t id);
  void draw_export_menu(const Rect& m);
  void draw_add_menu(const Rect& m);
  void draw_cue_edit(const Rect& m);
  void draw_columns_panel(const Rect& m);
  // ---- panes, layouts, trash and history, relocation (app_library_panels.cpp)
  void swap_pane();                          // browse_mutex_ held: exchanges the live browser state with the other pane's
  PaneSnapshot snapshot_live() const;
  void restore_live(const PaneSnapshot& p);
  void save_panes();
  void load_panes();
  void session_view_tick();
  void apply_session_selection();
  void toggle_split();
  void focus_other_pane();
  void draw_browser_panes(const Rect& r, const ui::Theme& th, const std::string& columns, float row_h);
  BrowserLayouts& layouts();
  void apply_layout(const BrowserLayout& l);
  void step_layout(int dir);
  void draw_layouts_panel(const Rect& m);
  void draw_trash_panel(const Rect& m);
  // ---- effect chain editor (app_chain.cpp)
  void open_chain(int target);
  void draw_chain_panel(const Rect& m);
  bool chain_slider(const Rect& track, double v, int id, double& out);
  void draw_locate_panel(const Rect& m);
  void draw_capture_panel(const Rect& m);
  // ---- confirmations, the quit guard, the export report, shared playlists (app_dialogs.cpp)
 public:
  // Asks a question in a small dialog (Panel::Confirm). Any thread; the answer runs on the UI thread. See confirm_dialog.hpp.
  void ask_confirm(ConfirmRequest r) { confirm_q_.ask(std::move(r)); }
  // The shell asks before it quits or closes the main window. True: nothing would be lost, quit now. False: a recording is
  // running, the dialog is up, and the shell waits for request_quit (dh_platform) or dh_app_quit_confirmed.
  bool may_quit();
  bool quit_confirmed() const { return quit_ok_; }

 private:
  void pump_dialogs();                        // UI thread, once per frame: shows the next waiting question, the report, the panel
  void answer_confirm(bool ok);
  void draw_confirm_panel(const Rect& m);
  void draw_export_report(const Rect& m);
  void draw_shared_panel(const Rect& m);
  void request_export(const std::string& destination, std::int64_t list);  // UI thread: check, show the report if needed, then export
  void export_check_job(Library& lib, const Job& j);
  void open_shared_panel();
  void shared_job(Library& lib, const Job& j);
  void queue_shared(const std::string& op, std::int64_t playlist, const std::string& shared_id = {});
  std::string capture_indicator_text();
  std::string mix_indicator_text();
  std::string fx_name(const EffectInfo& info) const;     // the effect's name in the language pack (the built-in English name without one)
  std::string fx_param(const char* english) const;       // a parameter name likewise
  void start_relocate_scan();
  void refresh_pane_rows();  // browse_mutex_ held: rebuilds the tree and the rows of the live pane
  void draw_smart_editor(const Rect& m);
  void open_smart_editor(std::int64_t id);  // 0 = a new smart playlist
  void save_smart_editor();
  bool ui_button(const Rect& r, const std::string& label, bool lit = false, Color lit_color = 0);
  bool ui_toggle(const Rect& r, const std::string& label, bool on);
  void ui_field(const Rect& r, Field& f, const std::string& hint);
  void ui_heading(float x, float y, const std::string& s);
  void begin_export_menu();
  void learn_pick(const std::string& action);
  void save_setting(const std::string& key, const std::string& value) { lib_->set_setting(key, value); }
  bool field_key(dh_key key);
  void draw_cloud_section(float x, float& y, float rw);
  void draw_sync_section(float x, float& y, float rw);
  void draw_backup_section(float x, float& y, float rw);
  // ---- libraries of other DJ software (app_foreign.cpp)
  void draw_foreign_section(float x, float& y, float rw);
  void foreign_import_job(Library& lib, const Job& j);
  struct ForeignFound {
    bool looked = false;
    std::string traktor, serato;  // the collection file and the folder found in the usual places ("" = none)
  } foreign_;
  void draw_microphone_section(float x, float& y, float rw);
  void draw_controller_section(float x, float& y, float rw);
  bool choose_folder(const std::string& title, std::string& out);
  static std::string host_name();

  // ---- windows and modules (app_windows.cpp) -------------------------------------------
  bool multi() const { return (caps_ & DH_CAP_MULTI_WINDOW) != 0; }
  void sync_windows();
  Win* find_win(std::uint32_t id);
  Win* find_win_role(const std::string& role);
  void bind_window(Win& w, int skin_index);
  void load_win_state(Win& w);
  void save_win_state(Win& w);
  void mark_dirty(Win& w) {
    w.dirty = true;
    w.dirty_at = now_;
  }
  void place_modules();
  Rect win_frame_rect(const Win& w) const { return {w.st.x, w.st.y, w.pt_w, w.pt_h}; }
  float win_eff_scale(const Win& w) const;
  void ensure_shape(Win& w);
  void do_window_action(const std::string& action);
  void set_module_visible(const std::string& role, int how);  // 0 hide, 1 show, 2 toggle
  bool module_visible(const std::string& role) const;
  bool module_known(const std::string& role) const;
  static const char* panel_role(Panel p);
  void sync_panel_window();
  void draw_window_pass(Win& w);
  void draw_panel_window(Win& w);
  void compose_single();
  void serve_debug_requests();
  std::string run_on_ui(std::function<std::string()> fn);
  void prepare_frame();
  void collect_uploads(std::vector<dh_tex_upload>& uploads, std::vector<std::uint32_t>& releases);
  Rect panel_size(float w, float h, std::string& title);
  void draw_panel_body(const Rect& m, const std::string& title);

  // ---- legacy code-drawn fallback (app_legacy.cpp) ---------------------------------------
  void draw_legacy();
  bool legacy_button(const Rect& r, const std::string& label, bool lit, Color lit_color);

  bool clicked(const Rect& r) const { return in_.pressed && r.contains(in_.x, in_.y); }

  // Text in the active language. Safe from any thread.
  std::string T(std::string_view id) const { return i18n_.tr(id); }
  std::string T(std::string_view id, const i18n::Args& args) const { return i18n_.tr(id, args); }
  static std::string deck_letter(int deck) { return std::string(1, static_cast<char>('A' + deck)); }

  dh_platform platform_{};  // the shell's callbacks (optional members may be NULL)
  std::string data_dir_, resource_dir_;
  i18n::Catalog i18n_;
  std::unique_ptr<Library> lib_;
  std::unique_ptr<IEngine> engine_;       // in-process Engine or RemoteEngine (engine.process setting)
  RemoteEngine* remote_ = nullptr;        // engine_ when it runs in its own process
  std::unique_ptr<ControllerHub> local_hub_;  // in-process mode only; otherwise the hub lives in the engine process
  std::unique_ptr<MidiIO> midi_;
  std::unique_ptr<HidIO> hid_;
  std::unique_ptr<HubApi> hub_;
  // automix and the play queue (app_automix.cpp); destroyed before the engine, after the API bridge
  std::unique_ptr<Library> queue_lib_, amx_lib_;
  std::unique_ptr<PlayQueue> queue_;
  std::unique_ptr<AutomixHost> amx_host_;
  std::unique_ptr<AutomixService> automix_;
  // AutoDJ (app_autodj.cpp): after automix_, so it is destroyed first
  std::shared_ptr<SecretStore> secrets_;         // the system's secret store: the only place an AI key is kept
  std::unique_ptr<Library> adj_lib_;
  std::unique_ptr<autodj::LibrarySource> adj_source_;
  std::unique_ptr<autodj::ActionLog> adj_log_;
  std::unique_ptr<autodj::Director> adj_;
  std::recursive_mutex adj_mutex_;               // adj_ui_: the panel, a shortcut and the API can all act
  struct AutoDjUi {
    std::string curve = "wave";
    int minutes = 60;
    std::uint32_t variation = 0;
    std::int64_t playlist = 0;                   // the set Start plays (0 = a new one is generated)
    std::string playlist_name;
    std::string who;                             // "Deck 1: the rules   Deck 2: Claude"
    std::string who_deck[2];                     // who decides on decks 1 and 2, by name
    float log_scroll = 0;
    bool follow = true;                          // the log follows its newest line
  } adj_ui_;
  std::atomic<bool> adj_on_{false};              // AutoDJ is running (set by the thread that ticks it)
  float adj_presence_ = 0;                       // 0..1: the edge and the box fade in and out
  double adj_presence_at_ = 0;
  struct AutoDjBox {                             // the status box's text, rebuilt when the log changes
    std::uint64_t revision = ~0ull;
    std::string language;
    std::string doing, next, how, why_title, why;
    bool problem = false;                        // `why` starts with an agent's failure
  } adj_box_;
  std::mutex glow_mutex_;
  std::unordered_map<std::string, std::chrono::steady_clock::time_point> glow_until_;  // control -> end of its ramp
  struct AiTestState {                           // the answer to "does this service work?", shared with the asking thread
    std::mutex m;
    bool done = false, ok = false;
    std::string text;
  };
  struct AiUi {
    bool loaded = false;                         // read from the settings and the secret store since the panel opened
    int tab = 0;                                 // the service whose model, address and key are shown
    bool on = false, has_key = false, store_ok = false;
    std::string deck[kMaxDecks];
    std::string note;
    std::shared_ptr<AiTestState> test;
  } ai_ui_;
  Field f_ai_model_, f_ai_url_, f_ai_key_;
  std::int64_t load_failed_[kMaxDecks] = {};  // track id whose load failed, per deck; state_mutex_
  std::thread signal_thread_;
  bool had_output_ = false, output_was_lost_ = false;  // control thread
  std::vector<session_record::Deck> recorded_decks_;  // control thread: what session.decks says
  double recorded_at_ = 0;                            // control thread: when it was written
  bool restore_decks_ = true;                         // setting session.restore_decks
  std::mutex session_mutex_;                          // the record and its marker, written by the control thread and the shell's
  bool background_ = false, resting_ = false;         // off the screen; and counted as closed meanwhile (session_mutex_)
  void session_presence(bool playing);                // session_mutex_ held
  power::SleepGuard sleep_guard_;  // held while a deck plays (control thread)
  bool keep_awake_ = false;        // the same answer, for a shell that has to do it itself (iOS)
  std::unique_ptr<StemService> stems_;  // before api_: the bridge is destroyed first
  mixer::Settings laws_;  // the laws the engine has (state_mutex_)
  std::unique_ptr<MetadataJob> meta_;
  // Background analysis of tracks that entered the library (auto_analyse.hpp); after habit_cache_, which it shares.
  std::unique_ptr<AutoAnalyser> analyser_;
  void start_analyser();
  AddBurst add_burst_;                     // loader thread: files added by one drop or dialog
  std::atomic<std::int64_t> reveal_id_{0};  // the track to show in the table at the next refresh (browse_mutex_ for the lookup)
  void apply_reveal();                      // browse_mutex_ held
  std::vector<std::int64_t> meta_sel_;  // the tracks the panel will look up (selection when it opened)
  std::string meta_note_;
  bool meta_overwrite_ = false;
  std::uint64_t meta_changes_seen_ = 0, meta_settings_seen_ = 0;
  std::string tagger_line_;                 // what the background tagger last reported, for the settings
  struct TaggerSeen {                       // ... and the numbers behind that line, for the progress bar
    bool alive = false;
    std::int64_t seen = 0, stored = 0;      // audio files in the watched folders, and how many have an answer
    std::string error;                      // its last problem ("" = none)
  } tagger_seen_;
  Field f_acoustid_key_;                    // the AcoustID application key being typed (drawn as dots, never read back)
  std::int64_t tagger_line_at_ms_ = -1;     // when it was read (the file is read every few seconds, not every frame)
  void sync_tagger();                       // the opt-ins and watched folders, into the background tagger's settings file
  std::string tagger_status_line();
  std::unique_ptr<VideoService> video_;     // inert until video.enabled
  VideoService::Settings video_stored_;      // what the library settings hold (the service may change them from other threads)
  bool video_stored_valid_ = false;
  VideoService::Preview video_preview_;
  std::uint32_t video_tex_ = 0;
  int video_tex_w_ = 0, video_tex_h_ = 0;
  double video_tex_at_ = 0;
  std::string video_note_;
  Field f_video_path_;
  std::unique_ptr<CaptureService> capture_;  // likewise
  CaptureUi cap_ui_;
  std::unique_ptr<ApiBridge> api_;
  std::unique_ptr<StreamBridge> stream_;
  std::unique_ptr<LightingBridge> lighting_;  // DMX lighting; off until the user enables it
  gfx::DrawList dl_;

  std::atomic<bool> quit_{false};
  std::thread loader_, control_;
  std::mutex job_mutex_;
  std::condition_variable job_cv_;
  std::deque<Job> jobs_;
  std::int64_t history_session_ = 0, history_row_[kMaxDecks] = {};  // loader thread only

  std::mutex record_mutex_;
  std::string record_path_;

  std::mutex audio_mutex_;  // serialises engine start/stop (UI thread and control thread)
  std::mutex state_mutex_;  // guards the members below, shared with the worker threads
  DeckInfo decks_[kMaxDecks];
  std::string status_, audio_label_, audio_choice_, audio_pref_, last_audio_error_;
  std::uint32_t audio_period_ = 256;
  std::string input_pref_, input_error_;  // audio.input_device ("" = no microphone) and the last open error
  int input_channel_ = 0;                 // audio.input_channel, 0-based
  bool input_stereo_ = false;             // audio.input_stereo
  float talk_depth_ = -12.0f;             // audio.mic_depth, dB
  bool importing_ = false, exporting_ = false;
  std::string last_export_report_;  // JSON of the last export's compatibility check; state_mutex_
  std::atomic<bool> rows_dirty_{true};
  std::atomic<bool> audio_recheck_{false};

  std::mutex browse_mutex_;  // guards the browse state, shared with the controller thread
  std::vector<TreeItem> tree_;
  // The track table: all ids, rows fetched lazily for the part on screen (so a 100k library does not build 100k rows
  // per refresh). id() touches no database and is safe under browse_mutex_ from any thread; operator[] reads the
  // library and is for the UI thread only.
  class TrackList {
   public:
    void set(Library* lib, std::vector<std::int64_t> ids) {
      lib_ = lib;
      ids_ = std::move(ids);
      cache_.clear();
      lo_ = 0;
    }
    std::size_t size() const { return ids_.size(); }
    bool empty() const { return ids_.empty(); }
    std::int64_t id(std::size_t i) const { return ids_[i]; }
    const TrackRow& operator[](std::size_t i) {
      if (i < lo_ || i >= lo_ + cache_.size()) {
        lo_ = i > 32 ? i - 32 : 0;
        const std::size_t hi = std::min(ids_.size(), lo_ + 160);
        cache_.clear();
        for (std::size_t k = lo_; k < hi; ++k) {
          std::optional<TrackRow> row = lib_ ? lib_->track(ids_[k]) : std::nullopt;
          if (!row) {
            row.emplace();  // removed meanwhile: keep the slot, the table is rebuilt on the next refresh
            row->id = ids_[k];
          }
          cache_.push_back(std::move(*row));
        }
      }
      return cache_[i - lo_];
    }

   private:
    Library* lib_ = nullptr;
    std::vector<std::int64_t> ids_;
    std::vector<TrackRow> cache_;  // rows [lo_, lo_ + cache_.size())
    std::size_t lo_ = 0;
  } rows_;
  TreeItem::Kind view_ = TreeItem::Collection;  // what the track table shows
  std::int64_t playlist_id_ = 0;                // playlist or history session, by view_
  int tree_sel_ = 0;                            // index into tree_
  // More than one playlist / folder / smart playlist selected in the tree (shift- or command-click), by kind and id so
  // the set survives a rebuild of the tree. Empty = only tree_sel_.
  std::set<std::pair<int, std::int64_t>> tree_multi_;
  int tree_anchor_ = -1;                        // index the shift-click range starts from
  std::vector<std::string> watch_;              // watched music folders, as of the last tree rebuild
  SortKey sort_ = SortKey::Default;
  bool sort_desc_ = false;
  std::int64_t rename_id_ = 0;  // playlist being renamed in place
  std::string rename_buf_;
  bool rename_fresh_ = false;  // the first typed character replaces the suggested name
  std::int64_t confirm_delete_ = 0;
  float tree_scroll_ = 0;
  int sel_ = 0;
  bool focus_tree_ = false;
  float scroll_ = 0;
  bool follow_sel_ = false;
  std::string search_;
  bool search_focus_ = false;
  std::string disk_path_;                       // the directory shown when view_ is DiskFolder
  std::set<std::string> disk_open_;             // expanded directories of the "Folders" source
  bool disk_on_ = false;                        // the "Folders" source is expanded
  std::map<std::int64_t, std::string> sources_;  // folder view: track -> the playlist it came from
  // The second track table. The live members above always belong to the focused pane; the other pane waits in pane2_.
  struct PaneState {
    TreeItem::Kind view = TreeItem::Collection;
    std::int64_t playlist_id = 0;
    std::string disk_path, search;
    SortKey sort = SortKey::Default;
    bool desc = false;
    int sel = 0, anchor = 0;
    float scroll = 0;
    bool follow = false;
    std::set<int> multi;
    TrackList rows;
    std::map<std::int64_t, std::string> sources;
  } pane2_;
  SplitMode split_ = SplitMode::Off;
  int live_slot_ = 0;  // which of the two screen slots the live pane occupies
  bool panes_loaded_ = false;
  // What is on screen, as the settings have it (session_view.hpp). UI thread, but restore_sel_id_.
  bool view_restored_ = false;
  double view_checked_ = 0;
  std::string view_saved_;                      // setting session.view
  PaneSnapshot saved_live_;                     // the live pane as browser.pane.N has it (browse_mutex_)
  std::atomic<std::int64_t> restore_sel_id_{0};  // the track to select once the restored table has its rows
  bool reload_panes_ = false;  // load_panes applies the settings even with the split off (sort of the single table)
  std::optional<BrowserLayouts> layouts_;
  Field f_layout_name_, f_relink_file_;
  // effect chain editor
  std::uint64_t plugin_scan_seen_ = 0;
  int chain_target_ = kFxMaster;
  int chain_unit_ = 0, chain_page_ = 0;
  bool chain_adding_ = false;
  float chain_add_scroll_ = 0;
  Field f_chain_preset_;
  PluginInfoView chain_pinfo_;
  int chain_pinfo_unit_ = -1, chain_pinfo_target_ = -1;
  double chain_pinfo_at_ = 0;
  bool chain_pinfo_dirty_ = false;
  // Programs and preset files of the selected plug-in unit (read when the unit changes and after every select / load).
  ChainPluginPresets chain_pp_;
  bool chain_pp_open_ = false;  // the preset list is shown instead of the parameters
  int chain_pp_page_ = 0;
  Field f_chain_pp_name_;
  std::atomic<bool> editor_refresh_{false};  // a plug-in window opened / closed / was edited (any thread): re-read the unit's info
  std::vector<std::string> chain_presets_cache_;
  // trash / history panel
  int trash_tab_ = 0;  // 0 trash, 1 history of the selected track, 2 recent edits
  float trash_scroll_ = 0;
  bool trash_confirm_empty_ = false;
  std::string trash_note_;
  // relocation panel
  Field f_locate_;
  RelocateReport loc_report_;
  bool loc_scanned_ = false, loc_siblings_ = false;
  std::int64_t loc_last_batch_ = 0;
  std::string loc_note_;
  struct HistRow {
    HistoryStep step;
    std::string title;
  };
  std::vector<DeletedTrack> trash_cache_;
  std::vector<DeletedPlaylist> trash_pl_cache_;  // playlists, folders and smart playlists in the trash
  std::vector<HistRow> hist_cache_;
  bool trash_dirty_ = true;
  std::future<RelocateReport> loc_future_;

  // ---- library backups (app_backup.cpp)
  struct BackupList {
    std::vector<LibraryBackup> copies;
    std::string pending;  // the copy to be restored at the next start
  };
  void start_backup_job(bool startup, bool manual);
  void take_backup_list();
  std::future<BackupList> backup_future_;  // joins on destruction
  BackupList backups_;
  bool backups_loaded_ = false;
  std::atomic<bool> loc_cancel_{false};

  // ---- track preparation state
  std::atomic<bool> grid_edit_[kMaxDecks] = {};
  double wave_zoom_[kMaxDecks] = {6.0, 6.0, 6.0, 6.0};       // seconds visible in the scrolling waveform
  int settings_tab_ = 0;                                     // the Settings panel's tab (UI thread)
  std::atomic<bool> host_menu_{false};                       // the host shows the menu: skins leave the top row out
  struct HostMenuEntry { std::string id, title; bool checked = false, separator = false; };
  std::vector<HostMenuEntry> host_menu_entries_;             // what the last host_menu call handed out
  std::atomic<bool> wave_lock_{false};                       // setting ui.wave_lock
  std::vector<MenuItem> menu_items_;                         // the open right-click menu (UI thread); empty: none
  std::uint32_t menu_win_ = 0;                               // the window it is open in (0 = the main window)
  float menu_x_ = 0, menu_y_ = 0, menu_w_ = 0;
  bool tips_on_ = true;                                      // setting ui.tips
  int jog_art_mode_ = 2;                                     // setting jog.art: 0 off, 1 static, 2 rotate (with the platter)
  struct TipState { std::string text; float x = 0, y = 0; double since = 0; };
  std::map<std::uint32_t, TipState> tips_;                   // per window: what the pointer rests on, and since when
  std::string tip_now_;                                      // this pass: the tip of what is under the pointer
  std::vector<gridedit::Grid> grid_undo_[kMaxDecks];         // state_mutex_
  std::vector<double> tap_times_[kMaxDecks];                 // state_mutex_
  struct CueDrag {
    int deck = -1, kind = 0, index = -1;
    double frame = 0;      // where the marker would land
    bool moved = false;
  } cue_drag_;
  int scrub_deck_ = -1;
  float scrub_x0_ = 0;
  double scrub_pos0_ = 0;
  int cue_edit_deck_ = -1, cue_edit_slot_ = -1, cue_edit_mem_ = -1, cue_edit_color_ = -1;
  Field f_cue_name_;

  // ---- browser (app_browser.cpp), UI thread
  std::vector<std::string> bcols_;                   // shown columns, in order
  std::map<std::string, float> bwidth_;              // user widths: px, or weight for the flexible columns
  bool bcols_loaded_ = false, key_musical_ = false, show_phrases_ = true, wave_phrases_ = true, compat_on_ = false;
  std::atomic<bool> browser_reload_{false};  // the API changed layouts / split / panes in the settings
  std::atomic<bool> settings_synced_{false};  // set by the sync worker: reload the browser settings
  std::int64_t compat_ref_id_ = 0;
  unsigned frame_count_ = 0;
  std::set<int> multi_;                              // selected row indices (browse_mutex_)
  int anchor_ = 0;
  std::map<std::int64_t, bool> exists_;              // file present, per track, cleared on refresh
  struct RowDrag {
    bool pending = false, active = false, collapse = false;
    float x0 = 0, y0 = 0;
    int row = -1;
  } rdrag_;
  int col_drag_ = -1;
  float col_drag_x_ = 0, col_drag_w_ = 0;
  int col_move_ = -1;  // header being pressed or dragged to a new place
  float col_move_x_ = 0;
  bool col_moving_ = false;
  struct PreviewInfo {
    std::int64_t id = 0;
    std::string title;
    std::vector<WavePoint> overview;
    bool loading = false;
  } preview_;                                        // state_mutex_
  std::atomic<bool> preview_master_{false};          // setting preview.master: also on the master output (default off)
  std::vector<std::int64_t> add_ids_;                // tracks the "add to playlist" menu will add
  struct RuleEdit {
    SmartRule rule;
    Field a, b;
  };
  std::deque<RuleEdit> sm_rules_;
  std::int64_t sm_id_ = 0;
  Field f_sm_name_;
  bool sm_all_ = true, sm_confirm_ = false;

  // ---- UI state (UI thread only)
  ui::Input raw_, in_, ov_;  // raw_ = what the shell sent; in_ = what the main UI sees (blocked under overlays)
  std::uint32_t mods_ = 0;
  int held_ = 0;        // id of the control being held with the pointer
  int drag_deck_ = -1;
  struct JogHold {    // one wheel under one finger, so two wheels can turn at once
    int finger = -1;  // -1: nobody; 0: the pointer (the first finger); 1...: a further finger's slot + 1
    bool top = false;
    float angle = 0;
    HapticTurn felt;
    JogWeight weight;
    double at = 0;    // when the wheel was last moved on
    double settle = 0;  // the finger has gone, the platter is still on its way: until then
  };
  JogHold jog_[kMaxDecks];
  ui::Input jog_input(int finger) const;
  Haptic felt_ = Haptic::None;  // the strongest since the shell last asked
  bool panel_fresh_ = false;
  double import_checked_ = 0;
  bool import_ok_ = false;
  float width_px_ = 1280, height_px_ = 800, scale_ = 1, inset_[4] = {0, 0, 0, 0};
  bool touch_ = false;
  TouchGesture gesture_;               // touch screens only (app.cpp pointer / frame)
  std::array<int, 4> extra_pad_{};     // hot-cue pads held by further fingers, as held_
  void extra_fingers(ui::SkinView& view);
  NextSettings next_set_;
  std::vector<NextTrack> next_items_;
  std::vector<TrackRow> next_rows_;
  std::int64_t next_seed_ = 0;
  std::uint64_t next_rev_ = 0;
  int next_sel_ = 0;
  bool next_dirty_ = true;
  std::unique_ptr<PrepMode> prep_;
  std::string prep_note_;
  Field f_prep_note_;
  TrackFacts prep_facts_[2];
  std::int64_t prep_facts_for_[2] = {0, 0};
  PhrasePoints prep_mix_[2];
  int tools_tab_ = 0, tools_dup_left_ = 0, tools_dup_confirm_ = -1;
  std::vector<StemModelRow> tools_models_;
  std::vector<StemLocalModel> tools_local_models_;  // added to the models folder by hand
  std::vector<std::string> tools_model_problems_;   // manifests DeckHand refuses, with the reason
  std::string tools_model_in_use_;
  bool tools_stem_help_ = false;                    // the "add your own model" instructions are open
  void reload_stem_models();
  std::vector<DeletedTrack> tools_trash_;
  std::vector<TrackEditRecord> tools_edits_;
  std::vector<DuplicateGroup> tools_dups_;
  struct DupResult {
    std::vector<DuplicateGroup> groups;
    int left = 0;  // files still to hash
  };
  std::optional<DupResult> dups_result_;  // state_mutex_: from the loader thread, taken by the Library tools panel
  std::string tools_licence_id_, tools_install_seen_;
  std::string status_note_;  // UI thread; shown via set_status on the next frame
  double now_ = 0;
  std::vector<CloudPlace> cloud_places_;  // Settings, "Cloud storage"
  double cloud_places_at_ = 0;            // when they were looked for
  DeckView views_[kMaxDecks];
  MixerView mixer_;
  DeckInfo info_[kMaxDecks];
  SamplerView samplers_[kSamplerSlots];
  int seq_brush_ = 0;  // slice a step gets when set in the sequencer grid: 0 = the whole sample, n = slice n

  // ---- windows
  std::uint32_t caps_ = 0;  // DH_CAP_* the shell announced (0 = one rectangular window)
  std::vector<std::unique_ptr<Win>> wins_;
  std::uint32_t next_win_id_ = 1;
  int z_counter_ = 1;
  unsigned skin_gen_ = 0, arr_gen_ = ~0u;  // bumped by use_skin(); the arrangement follows
  std::string arr_variant_;
  Win* cur_win_ = nullptr;   // the window being drawn (null: the single window)
  float fit_ = 1;            // single-window fallback: uniform shrink of the docked canvas
  bool any_down_ = false;    // a pointer button is down in some window
  std::mutex dbg_mutex_;
  std::vector<std::function<void()>> dbg_queue_;
  dh_frame end_frame_{};
  std::vector<dh_tex_upload> end_uploads_;
  std::vector<std::uint32_t> end_releases_;
  bool arrangement_reset_ = false;         // windows_reset(): ignore the saved arrangement while rebuilding
  bool panel_anchor_valid_ = false;        // the open pop-up hangs from this desktop point
  float panel_anchor_x_ = 0, panel_anchor_y_ = 0;
  struct DragSession {                     // a core-driven window move or resize
    bool active = false, alone = false;
    std::uint32_t win = 0;
    dh_drag_kind kind = DH_DRAG_MOVE;
    float gx = 0, gy = 0, start_scale = 1;
    skin::Frame start;
    std::string corner, attach;
    std::vector<std::pair<std::uint32_t, skin::Point>> group;  // windows that move along, with their start positions
  } drag_;

  std::unique_ptr<ui::SkinView> skin_;
  ui::Theme theme_ = ui::Theme::defaults();
  std::vector<SkinEntry> skins_;
  std::string skin_name_, variant_ = "main";
  std::string page_ = "decks";  // phone layouts: the page shown
  void (*add_files_)(void*) = nullptr;  // the shell's file picker (dh_app_set_add_files)
  void* add_files_user_ = nullptr;
  bool touch_menu_ = false;     // the Menu button of the touch layouts: the next tap opens what is under it
  bool hovering_ = false;       // touch devices: a trackpad pointer (not a finger) was last, so tips may show
  int menu_rows_ = 1;           // rows per column of the open menu (more than one column when it is taller than the window)
  bool touch_shift_ = false;    // the Shift button of the touch layouts: held until tapped again
  std::string main_window_id() const;  // the skin window drawn as the main one: variant_, or a touch layout
  bool legacy_ = false;
  std::string skin_error_;

  // ---- overlay state
  Panel panel_ = Panel::None;
  Rect panel_rect_;
  ConfirmQueue confirm_q_;       // questions from any thread
  ConfirmState confirm_;         // the one on screen (UI thread)
  Panel confirm_return_ = Panel::None;  // the panel to go back to when the question is declined
  std::atomic<bool> quit_ok_{false}, quit_asked_{false};
  struct ExportReportUi {        // guarded by state_mutex_ except `scroll`
    ExportReport report;
    std::string destination;
    std::int64_t list = 0;
    bool pending_open = false;   // the loader thread has a report ready: the UI thread opens the panel
  } export_ui_;
  struct SharedUi {              // guarded by state_mutex_ except the UI-only fields
    std::int64_t playlist = 0;   // the playlist the panel is about (0 = none selected / not a plain playlist)
    std::string playlist_name;
    SharedStatus status;
    std::vector<JoinChoice> choices;
    std::string note;            // the outcome of the last action
    bool busy = false;
  } shared_ui_;
  std::vector<std::string> export_targets_;
  bool export_other_ = false;  // the last entry of the export menu is "Other folder..." (needs choose_folder)
  Field* focus_ = nullptr;  // focused overlay field
  Field f_light_host_, f_light_universe_;
  bool light_fields_loaded_ = false;
  Field f_period_, f_port_, f_obs_host_, f_obs_port_, f_obs_source_, f_search_learn_;
  Keymap keymap_;                       // keymap_mutex_
  std::mutex keymap_mutex_;
  std::string keymap_user_path_, keymap_warnings_;
  std::string swallow_text_;            // the character of a key a shortcut took: its text event must not type it
  struct KeysUi {
    Field search;
    std::string capture_control;        // the action being rebound ("" = none)
    KeyAction capture_action;
    bool capture_add = false;           // add a chord instead of replacing
    bool have_pending = false;          // a chord that conflicts, waiting for replace / cancel
    KeyChord pending;
    KeyContext pending_ctx = KeyContext::Global;
    std::string pending_other;          // what it is bound to now
    std::string note;
    bool confirm_reset = false;
    float scroll = 0, content = 0;
  } keys_ui_;
  Field f_album_, f_genre_, f_comment_;
  int tag_color_ = 0;
  Field f_title_, f_artist_, f_key_, f_rating_, f_relink_, f_relink_old_, f_sync_folder_, f_sync_name_, f_sync_pass_;
  Field* last_focus_ = nullptr;
  Field f_sync_music_, f_sync_budget_, f_sync_import_, f_sync_cleanup_;
  std::map<std::string, std::string> sv_;  // settings shown in the settings panel
  int tag_rating_ = 0;
  std::string tag_path_;
  float dev_scroll_ = 0, panel_content_h_ = 0;
  std::vector<std::string> output_devices_, input_devices_;
  float in_scroll_ = 0;
  float panel_scroll_ = 0;
  std::int64_t edit_track_ = 0;
  std::string relink_old_;
  bool confirm_remove_ = false;
  struct LearnEntry {
    std::string label, action, group;  // label = "Deck 1 > Play" (group name translated), group = header text
  };
  std::vector<LearnEntry> learn_list_;
  std::string learn_action_, learn_label_, learn_line_, learn_note_;
  bool learn_saved_ = false;
  int sampler_drop_ = -1;
  Rect sampler_slot_rect_[kSamplerSlots];
  std::string sampler_names_[kSamplerSlots];  // guarded by state_mutex_

  SyncSummary sync_;  // guarded by state_mutex_
  std::vector<dh_draw_cmd> cmds_out_;
  std::vector<dh_tex_upload> uploads_out_;
  std::vector<std::uint32_t> releases_out_;
  dh_tex_upload upload_{};
  dh_frame frame_{};
};

}  // namespace deckhand
