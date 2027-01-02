// DeckHand application core: owns the library, engine and controllers, and runs the UI loop.
// The UI itself is drawn from a skin (app_skin.cpp, skin_view.cpp); overlays live in app_panels.cpp and the
// code-drawn fallback in app_legacy.cpp.
#include "deckhand/sync/sync.hpp"
#include "app_impl.hpp"
#include "session_record.hpp"
#include "crash_report.hpp"
#include "diagnostics_devices.hpp"
#include "cover_art.hpp"
#include "deckhand/metadata/tagger.hpp"
#include "mixer_prefs.hpp"
#include "deckhand/app/instance_lock.hpp"
#include "deckhand/analysis/analysis.hpp"
#include "deckhand/core/key_math.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/library/cloud.hpp"
#include "deckhand/broadcast/json.hpp"
#include "deckhand/app/chain_presets.hpp"
#include "deckhand/app/sync_settings.hpp"
#include "deckhand/app/plugin_service.hpp"
#include "deckhand/audio/plugin_host.hpp"
#include "deckhand/audio/track_storage.hpp"
#include "deckhand/export/export.hpp"
#include "deckhand/export/export_device.hpp"

#include <cctype>
#include <cstdlib>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#define DH_HAVE_ENGINE_PROCESS 1
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#elif defined(_WIN32)
#define DH_HAVE_ENGINE_PROCESS 1
#include "deckhand/audio/ipc_win32.hpp"
#endif

namespace deckhand {

namespace {
// Tracks kept inside the data folder (recordings, captures, files copied into the iOS app's Documents) follow it when
// it moves: iOS gives an app a new container path on reinstall and on some updates, and a desktop data folder can be
// moved by hand. The folder's absolute path is remembered in ".data-dir"; when it differs at start-up, paths under the
// old location are rewritten. Only '/'-rooted paths (macOS, iOS, Linux).
void follow_moved_data_dir(Library& lib, const std::string& data_dir) {
  std::string here = data_dir;
  while (here.size() > 1 && here.back() == '/') here.pop_back();
  if (here.empty() || here[0] != '/') return;
  const std::filesystem::path marker = utf8_path(here + "/.data-dir");
  std::string before;
  {
    std::ifstream in(marker);
    std::getline(in, before);
  }
  if (!before.empty() && before != here && before[0] == '/') {
    const int n = lib.relink_prefix(before + "/", here + "/");
    DH_LOG(Info, "Data folder moved from %s; %d track path(s) updated", before.c_str(), n);
  }
  if (before != here) {
    std::ofstream out(marker, std::ios::trunc);
    out << here << '\n';
  }
}
}  // namespace

// =================================================================================
App::App(const dh_platform& platform, const dh_config& config)
    : platform_(platform),
      data_dir_(config.data_dir ? config.data_dir : "."),
      resource_dir_(config.resource_dir ? config.resource_dir : ""),
      dl_([platform](const std::string& s, float px, int weight, gfx::Bitmap& out) {
        if (!platform.rasterise_text) return false;
        dh_bitmap b{};
        if (!platform.rasterise_text(platform.user, s.c_str(), px, weight, &b) || !b.alpha) return false;
        out.width = static_cast<int>(b.w);
        out.height = static_cast<int>(b.h);
        out.ascent = b.ascent;
        out.alpha.assign(b.alpha, b.alpha + static_cast<std::size_t>(b.w) * b.h);
        std::free(b.alpha);
        return true;
      }) {
  std::filesystem::create_directories(data_dir_);
  chain_presets_set_dir(data_dir_ + "/fx-presets");
  plugin_service().set_dir(data_dir_ + "/plugins");  // before any engine exists: it vets plug-ins here
  log::set_level(static_cast<log::Level>(std::clamp(config.log_level, 0, 4)));
  log::set_file(data_dir_ + "/deckhand.log");
  DH_LOG(Info, "DeckHand starting; data in %s", data_dir_.c_str());
  const std::vector<std::string> crashes = crash_report::take(data_dir_);
  crash_report::install(data_dir_, "app");

  const std::string db_path = data_dir_ + "/library.db";
  std::string restore_status;  // the key of the line to show once the language is loaded
  try {
    if (!apply_pending_restore(db_path).empty()) restore_status = "backup.restored";
  } catch (const std::exception& e) {
    DH_LOG(Error, "the library was not restored: %s", e.what());
    restore_status = "backup.restore_failed";
  }
  bool version_copied = true;  // false: not recorded, so that the copy is tried again next time
  try {
    const std::string copy = backup_before_new_version(db_path, crash_report::app_version());
    if (!copy.empty()) DH_LOG(Info, "new DeckHand version: the library was copied first, to %s", copy.c_str());
  } catch (const std::exception& e) {
    version_copied = false;
    DH_LOG(Error, "the library was not copied before this new version: %s", e.what());
  }
  try {
    lib_ = std::make_unique<Library>(db_path);
  } catch (const std::exception& e) {
    const std::vector<LibraryBackup> copies = library_backups(db_path);
    if (copies.empty()) throw;
    throw std::runtime_error(std::string(e.what()) + " (to restore the newest copy, run: deckhandctl restore \"" + copies.front().path + "\")");
  }
  follow_moved_data_dir(*lib_, data_dir_);

  if (version_copied) lib_->set_setting("app.version", crash_report::app_version());

  if (!resource_dir_.empty()) {
    i18n_.load_builtin(resource_dir_ + "/lang/en.dhlang");
    i18n_.load_directory(resource_dir_ + "/lang");
  }
  i18n_.load_directory(data_dir_ + "/lang");  // packs the user installed
  i18n_.set_language(lib_->setting("ui.language", "en"));
  touch_ = config.touch;
  audio_pref_ = lib_->setting("audio.device", "");
  audio_period_ = static_cast<std::uint32_t>(std::clamp(std::atoi(lib_->setting("audio.period", "256").c_str()), 64, 2048));
  input_pref_ = lib_->setting("audio.input_device", "");  // empty (the default): no microphone, no capture device
  input_channel_ = std::clamp(std::atoi(lib_->setting("audio.input_channel", "1").c_str()) - 1, 0, 61);
  input_stereo_ = lib_->setting("audio.input_stereo", "0") == "1";
  talk_depth_ = std::clamp(static_cast<float>(std::atof(lib_->setting("audio.mic_depth", "-12").c_str())), -24.0f, 0.0f);
  show_phrases_ = lib_->setting("ui.show_phrases", "1") != "0";
  tips_on_ = lib_->setting("ui.tips", "1") != "0";
  {
    const std::string art = lib_->setting("jog.art", "rotate");
    jog_art_mode_ = art == "off" ? 0 : art == "static" ? 1 : 2;
  }
  variant_ = lib_->setting("ui.layout", "main") == "four" ? "four" : "main";
  load_prep_settings();
  load_keymap();
  preview_master_ = lib_->setting("preview.master", "0") == "1";

  std::vector<std::string> folders;
  if (!resource_dir_.empty()) folders.push_back(resource_dir_ + "/controllers");
  folders.push_back(data_dir_ + "/controllers");
  mapping_folders_ = folders;
  apply_track_storage();  // before the engine: a helper process inherits it
  setup_engine(folders);

  scan_skins();
  skin_ = std::make_unique<ui::SkinView>(dl_, i18n_);
  skin_->set_touch(touch_);
  if (!use_skin(lib_->setting("ui.skin", "default"), false)) use_skin("default", false);

  if (remote_ && remote_->attached_existing() && engine_->running()) {
    // Re-attached to an engine that kept playing: leave the output alone and adopt its state.
    std::lock_guard<std::mutex> lock(state_mutex_);
    audio_label_ = fmt("%s  %d ch  %.1f kHz", engine_->device_name().c_str(), engine_->output_channels(),
                       engine_->sample_rate() / 1000.0);
    audio_choice_ = audio_pref_.empty() ? std::string() : "pref:" + audio_pref_;
  } else {
    start_audio();
  }
  apply_input(false);
  setup_automix();
  setup_autodj();
  meta_ = std::make_unique<MetadataJob>(data_dir_ + "/library.db");
  meta_->set_tagger_dir(metadata::tagger_dir(data_dir_));
  meta_->set_covers_dir(metadata::covers_dir(data_dir_));
  sync_tagger();
  apply_mixer_settings();
  // read before the control thread starts writing this run's record
  const std::vector<session_record::Deck> unfinished = session_record::take(data_dir_);
  const bool closed_badly = session_record::mark_running(data_dir_);
  if (closed_badly) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    DH_LOG(Warn, "the last run of DeckHand did not close properly; a macOS crash report, if one was made, is in ~/Library/Logs/DiagnosticReports");
#else
    DH_LOG(Warn, "the last run of DeckHand did not close properly");
#endif
  }
  loader_ = std::thread([this] { loader_main(); });
  local_start();
  control_ = std::thread([this] { control_main(); });
  vocals_thread_ = std::thread([this] { vocals_main(); });
  if (remote_ && remote_->attached_existing()) {
    for (int i = 0; i < kMaxDecks; ++i) {  // rebuild the deck displays (waveforms) from what the engine holds
      std::int64_t id = 0;
      std::string path;
      if (!remote_->deck_info(i, id, path) || id == 0) continue;
      Job j;
      j.kind = Job::Reattach;
      j.deck = i;
      j.track_id = id;
      post(j);
    }
    set_status(T("engine.attached"));
  }
  // The decks of the last run come back paused where they stood: always after a run that did not close properly, and
  // after a proper close unless the user turned that off. A surviving engine still has its decks.
  restore_decks_ = lib_->setting("session.restore_decks", "1") != "0";
  if (!unfinished.empty() && !(remote_ && remote_->attached_existing()) && (closed_badly || restore_decks_)) {
    for (const session_record::Deck& d : unfinished) {
      if (d.deck >= kMaxDecks) continue;
      Job j;
      j.kind = Job::Load;
      j.deck = d.deck;
      j.track_id = d.track_id;
      j.ms = d.position_ms;
      post(j);
    }
    if (closed_badly) set_status(T("session.restored"));
  }
  if (remote_ && remote_->attached_existing() && engine_->running()) {
    Job j;  // the engine kept its samples: only bring the slot names back
    j.kind = Job::RestoreSamples;
    j.slot = 0;
    post(j);
  } else {
    Job j;  // a fresh engine has empty slots: load the samples the user had
    j.kind = Job::RestoreSamples;
    j.slot = 1;
    post(j);
  }

  capture_ = std::make_unique<CaptureService>(*engine_, data_dir_ + "/Captures");
  video_init();  // inert until video.enabled is turned on
  stems_ = std::make_unique<StemService>(data_dir_, resource_dir_, [this] {
    for (int i = 0; i < kMaxDecks; ++i)
      if (engine_->deck(i).playing) return true;
    return false;
  }, [this] {
    std::vector<std::int64_t> ids;
    for (int i = 0; i < kMaxDecks; ++i)
      if (const DeckView v = engine_->deck(i); v.loaded && v.track_id > 0) ids.push_back(v.track_id);
    return ids;
  });
  stems_->set_model(lib_->setting("stems.model", ""));
  stems_->set_failed_sink([this](std::int64_t track_id, const std::string& error) {
    Job j;
    j.kind = Job::StemsFailed;
    j.track_id = track_id;
    j.text = error;
    post(j);
  });
  stems_->set_ready_sink([this](std::int64_t track_id) {
    Job j;
    j.kind = Job::StemsReady;
    j.track_id = track_id;
    post(j);
  });
  api_ = std::make_unique<ApiBridge>(*this, data_dir_);
  stream_ = std::make_unique<StreamBridge>(*engine_, data_dir_, [this](int deck, TrackRow& row) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!decks_[deck].audio) return false;
    row = decks_[deck].row;
    return true;
  });

  lighting_ = std::make_unique<LightingBridge>();
  lighting_->open(data_dir_);  // reads lighting.json; starts only when it says enabled

  if (!lib_->setting("sync.folder").empty()) {  // bring in other devices' changes first
    Job j;
    j.kind = Job::Sync;
    post(j);
  }
  request_scan({});  // watched music folders: add what appeared since the last run
  if (!restore_status.empty()) set_status(T(restore_status));
  if (diagnostics::device_watch_enabled(data_dir_)) {
    const std::vector<std::string> gone = diagnostics::observe_devices(
        data_dir_, {crash_report::os_description(), hub_->connected(), engine_->devices()});
    if (!gone.empty()) {
      std::string names;
      for (const std::string& n : gone) names += (names.empty() ? "" : ", ") + n;
      set_status(T("diag.devices_gone", {{"devices", names}}));
    }
  }
  for (const std::string& report : crashes) {
    DH_LOG(Warn, "crash report from an earlier run: %s", report.c_str());
    set_status(T("crash.report", {{"path", report}}));
  }
  start_backup_job(true, false);  // check the library and take the day's copy, off the UI thread
  pads_load_config(*lib_);
  // Import by itself only when it can succeed: without the key file the user gets the message when they ask for it.
  if (lib_->track_count() == 0 && import_v6_available() && std::filesystem::exists(source_db()) &&
      std::filesystem::exists(data_dir_ + "/source-v6.key")) {
    Job j;
    j.kind = Job::Import;
    post(j);
  }
  start_analyser();
}

App::~App() {
  loc_cancel_ = true;  // a running search for moved files stops
  analyser_.reset();   // its hooks reach the API bridge and the job queue: first
  api_.reset();  // stop outside callers first
  if (lighting_) lighting_->close();  // one dark frame, outputs closed
  stems_.reset();
  stream_.reset();
  quit_ = true;
  job_cv_.notify_all();
  vocals_cv_.notify_all();
  if (vocals_thread_.joinable()) vocals_thread_.join();
  if (loader_.joinable()) loader_.join();
  local_stop();
  if (control_.joinable()) control_.join();
  if (restore_decks_) {  // closed properly: the next start finds the decks as they are now
    session_record::save(data_dir_, decks_on_now());
  } else {
    session_record::remove(data_dir_);
  }
  session_record::mark_closed(data_dir_);
  // Devices plugged in during this run count as seen. The system version cannot have changed since the start.
  if (diagnostics::device_watch_enabled(data_dir_))
    diagnostics::observe_devices(data_dir_, {crash_report::os_description(), hub_->connected(), engine_->devices()});
  stop_signal_watch();
  if (local_hub_) local_hub_->set_hid_io(nullptr);
  hid_.reset();
  if (local_hub_) local_hub_->set_io(nullptr);
  midi_.reset();
  if (remote_) {
    // Normal quit stops the engine process too. With engine.keep_alive_on_quit it stays, but only while a deck is
    // playing; a crash or kill always leaves it running.
    bool playing = false;
    for (int i = 0; i < kMaxDecks; ++i) playing = playing || engine_->deck(i).playing;
    if (lib_->setting("engine.keep_alive_on_quit", "0") == "1" && playing) remote_->detach();
    else remote_->shutdown_remote(120);
  } else {
    plugin_host_editor_close_all();  // plug-in windows go before the plug-ins
    plugin_host_editor_set_notify(nullptr);
    engine_->stop();
  }
}

// audio.track_storage (memory | disk): configures this process and the environment the engine helper is started with, so
// both agree. A helper that is already running keeps what it was started with; the setting reaches it when it restarts.
void App::apply_track_storage() {
  namespace ts = track_storage;
  ts::Config c = ts::config();
  if (!ts::parse_mode(lib_->setting("audio.track_storage", "memory"), c.mode)) c.mode = ts::Mode::Memory;
  c.cache_dir = data_dir_ + "/cache/tracks";  // data_dir_ is already the portable folder in portable mode
  ts::configure(c);
  const auto put = [](const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
  };
  put("DECKHAND_TRACK_STORAGE", ts::mode_name(c.mode));
  put("DECKHAND_TRACK_CACHE_DIR", c.cache_dir);
}

// Chooses where the engine runs: its own process (engine.process = separate, the default on desktop macOS) or
// inside this one. If the helper cannot be started the app falls back to in-process audio rather than none.
void App::setup_engine(const std::vector<std::string>& mapping_folders) {
#if defined(DH_HAVE_ENGINE_PROCESS) && !(defined(__APPLE__) && TARGET_OS_IPHONE)
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
  const char* default_mode = "separate";
#else
  const char* default_mode = "inprocess";  // until the helper is proven on this platform
#endif
  const char* forced = std::getenv("DECKHAND_ENGINE_PROCESS");
  const std::string mode = forced && *forced ? forced : lib_->setting("engine.process", default_mode);
  if (mode == "separate") {
    RemoteEngine::Options o;
    o.data_dir = data_dir_;
    o.resource_dir = resource_dir_;
    o.log_level = static_cast<int>(log::level());
    // A host that embeds DeckHand in another executable says where the helper is (default: beside the executable).
    if (const char* h = std::getenv("DECKHAND_ENGINE_HELPER"); h && *h) o.helper_path = h;
    // The windows do not exist yet while the core is being created, so nothing can paint during this wait: the status
    // line is set for a host that does (the text stays until the first frame), and the log says what is going on.
    o.on_start_wait = [this](int seconds) {
      set_status(T("engine.starting", {{"seconds", seconds}}));
      DH_LOG(Info, "waiting for the audio engine to start (%d s)", seconds);
    };
    auto remote = std::make_unique<RemoteEngine>(o);
    std::string error;
    if (remote->connect(error)) {
      remote_ = remote.get();
      remote->set_status_callback([this](RemoteEngine::Status s, const std::string& message) {
        switch (s) {
          case RemoteEngine::Status::Died:
            set_status(T("engine.died"));
            break;
          case RemoteEngine::Status::Restarted: {
            {
              std::lock_guard<std::mutex> lock(state_mutex_);
              for (DeckInfo& d : decks_) d = DeckInfo{};  // the new engine has empty decks
            }
            ctl_resync_ = true;  // the new engine has no controller settings yet
            seq_ready_ = false;  // nor patterns: do not save its empty ones over the stored ones
            start_audio();
            apply_input(true);  // the new engine has no input open
            Job j;  // the new engine has empty sampler slots too
            j.kind = Job::RestoreSamples;
            j.slot = 1;
            post(j);
            set_status(T("engine.restarted"));
            break;
          }
          case RemoteEngine::Status::GaveUp:
            set_status(T("engine.gave_up"));
            break;
          case RemoteEngine::Status::LoadRejected: {
            const std::string prefix = "the engine refused the sample: ";
            if (message.compare(0, prefix.size(), prefix) == 0) set_status(T("engine.refused_sample", {{"reason", message.substr(prefix.size())}}));
            else set_status(T("engine.refused_track"));
            break;
          }
          default: break;
        }
      });
      remote->set_ui_request_handler([this](const RemoteEngine::UiRequest& r) {
        switch (r.kind) {
          case RemoteEngine::UiRequest::ControlUsed: mark_used(command_control_name(r.command)); break;
          case RemoteEngine::UiRequest::Browse: browse(r.value); break;
          case RemoteEngine::UiRequest::BrowsePress: browse_press(); break;
          case RemoteEngine::UiRequest::LoadSelected: load_selected(r.value); break;
          case RemoteEngine::UiRequest::PluginEditorClosed:  // a plug-in window is gone (user, or the engine removed its unit)
          case RemoteEngine::UiRequest::PluginEditorsReset:  // the engine process was replaced: none is open any more
            editor_refresh_ = true;
            break;
        }
      });
      hub_ = std::make_unique<RemoteHub>(*remote);
      engine_ = std::move(remote);
      start_signal_watch();
      return;
    }
    DH_LOG(Error, "engine process unavailable (%s); using in-process audio", error.c_str());
    set_status(T("engine.fallback", {{"error", error}}));
  }
#endif
  engine_ = std::make_unique<Engine>();
  // Plug-in windows in this process: a window left open by a run that crashed is disabled for its plug-in (the same
  // containment the engine process applies), and window events refresh the chain panel. The window system itself is the
  // shell's own main loop (macOS), so nothing needs pumping here.
  for (const std::string& id : plugin_host_editor_recover()) DH_LOG(Warn, "the previous run died with a window of plug-in %s open: its window is disabled now", id.c_str());
  plugin_host_editor_set_notify([this](int, int, int) { editor_refresh_ = true; });
  local_hub_ = std::make_unique<ControllerHub>(*this, load_mappings(mapping_folders));
  midi_ = create_midi_io(
      [this](const std::string& device, const std::uint8_t* data, std::size_t n) { local_hub_->midi(device, data, n); },
      [this] {
        local_hub_->devices_changed();
        audio_recheck_ = true;
      });
  local_hub_->set_io(midi_.get());
  hid_ = create_hid_io(
      [this](const std::string& id, int report, const std::uint8_t* data, std::size_t n) {
        if (local_hub_) local_hub_->hid(id, report, data, n);
      },
      [this] {
        if (local_hub_) local_hub_->devices_changed();
      });
  if (hid_) local_hub_->set_hid_io(hid_.get());
  hub_ = std::make_unique<LocalHub>(*local_hub_);
}

// A normal quit stops the engine process. SIGTERM / SIGHUP / SIGINT count as normal; a crash or SIGKILL does not.
#if defined(DH_HAVE_ENGINE_PROCESS) && !defined(_WIN32)
namespace {
int g_signal_pipe[2] = {-1, -1};
void on_quit_signal(int s) {
  const char c = static_cast<char>(s);
  if (g_signal_pipe[1] >= 0) (void)!write(g_signal_pipe[1], &c, 1);
}
}  // namespace
#endif

void App::start_signal_watch() {
#if defined(_WIN32)
  // Ctrl+C / Ctrl+Break / console close / logoff / shutdown count as a normal quit; a killed process does not (ipc_win32.cpp).
  ipc::set_quit_handler([this] {
    DH_LOG(Info, "console or session end: stopping the audio engine and quitting");
    if (remote_) remote_->shutdown_remote(120);
  });
#elif defined(DH_HAVE_ENGINE_PROCESS)
  if (pipe(g_signal_pipe) != 0) return;
  for (const int fd : g_signal_pipe) fcntl(fd, F_SETFD, FD_CLOEXEC);
  struct sigaction sa {};
  sa.sa_handler = on_quit_signal;
  sigemptyset(&sa.sa_mask);
  for (const int sig : {SIGTERM, SIGHUP, SIGINT}) sigaction(sig, &sa, nullptr);
  signal_thread_ = std::thread([this] {
    char c = 0;
    if (read(g_signal_pipe[0], &c, 1) != 1 || c == 0) return;
    DH_LOG(Info, "signal %d: stopping the audio engine and quitting", static_cast<int>(c));
    if (remote_) remote_->shutdown_remote(120);
    signal(c, SIG_DFL);
    raise(c);
  });
#endif
}

void App::stop_signal_watch() {
#if defined(_WIN32)
  ipc::set_quit_handler(nullptr);  // waits for a handler that is running
#elif defined(DH_HAVE_ENGINE_PROCESS)
  if (!signal_thread_.joinable()) return;
  const char zero = 0;
  (void)!write(g_signal_pipe[1], &zero, 1);
  signal_thread_.join();
  for (const int sig : {SIGTERM, SIGHUP, SIGINT}) signal(sig, SIG_DFL);
  for (int& fd : g_signal_pipe) {
    close(fd);
    fd = -1;
  }
#endif
}

void App::start_audio() {
  std::lock_guard<std::mutex> audio_lock(audio_mutex_);
  OutputConfig c;
  std::string pref;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pref = audio_pref_;
    c.period_frames = audio_period_;
  }
  std::string match;
  int master = 0, phones = 2;
  const auto lower = [](std::string x) {
    std::transform(x.begin(), x.end(), x.begin(), [](unsigned char ch) { return std::tolower(ch); });
    return x;
  };
  if (hub_->audio_hint(match, master, phones)) {
    for (const std::string& name : engine_->devices()) {
      if (lower(name).find(match) != std::string::npos) {
        c.device_hint = match;
        c.master_channel = master;
        c.phones_channel = phones;
      }
    }
  }
  const std::string followed = c.device_hint;  // what following the controller would pick
  c.follow_controller = pref.empty();
  if (!pref.empty()) c.device_hint = lower(pref);  // an explicit choice wins over the controller
  std::string error;
  const bool ok = engine_->start(c, error);  // stops a running stream first
  if (ok) resend_mixer();
  std::lock_guard<std::mutex> lock(state_mutex_);
  audio_choice_ = pref.empty() ? followed : "pref:" + pref;
  if (ok) {
    audio_label_ = fmt("%s  %d ch  %.1f kHz", engine_->device_name().c_str(), engine_->output_channels(),
                       engine_->sample_rate() / 1000.0);
  } else {
    audio_label_ = T("app.no_audio");
    if (error != last_audio_error_) {  // retried every two seconds: report a failure once
      status_ = error;
      DH_LOG(Error, "%s", error.c_str());
    }
  }
  last_audio_error_ = ok ? std::string() : error;
}

void App::restart_audio() { start_audio(); }

void App::resend_mixer() {
  mixer::Settings s;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    s = laws_;
  }
  for (const auto& p : mixer_prefs()) send_mixer_field(p.field, mixer_value(s, p.field));
}

void App::apply_input(bool force) {
  std::string pref;
  int channel;
  bool stereo;
  float depth;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pref = input_pref_;
    channel = input_channel_;
    stereo = input_stereo_;
    depth = talk_depth_;
  }
  Command d;
  d.op = Op::MicTalkoverDepth;
  d.f = depth;
  engine_->send(d);
  const InputStatus st = engine_->input_status();
  if (pref.empty()) {  // no microphone chosen: make sure no capture device is open
    if (st.open || st.lost) engine_->close_input();
    std::lock_guard<std::mutex> lock(state_mutex_);
    input_error_.clear();
    return;
  }
  if (!force && (st.open || st.lost)) return;  // an engine that kept running already has its input
  InputConfig c;
  c.device_hint = pref;
  c.channel = channel;
  c.stereo = stereo;
  std::string error;
  const bool ok = engine_->open_input(c, error);
  std::lock_guard<std::mutex> lock(state_mutex_);
  input_error_ = ok ? std::string() : error;
  if (!ok) DH_LOG(Warn, "microphone input: %s", error.c_str());
}

void App::control_main() {
  double last_audio_check = now_seconds(), last_tick = last_audio_check, last_sync = last_audio_check;
  struct Played {
    std::int64_t track_id = 0;
    double seconds = 0, saved = 0;
    bool logged = false;
  } played[kMaxDecks];
  while (!quit_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (remote_) remote_->heartbeat();  // tells the engine process this UI is alive
    EngineEvent e;
    while (engine_->poll(e)) {
      if (e.type == EventType::ScheduledFired || e.type == EventType::ScheduledDropped) {
        if (automix_) automix_->on_engine_event(e);
        if (prep_) prep_->on_engine_event(e);
        if (api_) api_->engine_event(e);  // only ever produced by API requests, so api_ exists
        continue;
      }
      if (e.track_id == 0) continue;
      Job j;
      j.track_id = e.track_id;
      j.slot = e.slot;
      if (e.type == EventType::HotCueSet) {
        const DeckView dv = engine_->deck(e.deck);
        j.kind = Job::SaveHotCue;
        j.ms = e.frame / dv.sample_rate * 1000.0;
        // a hot loop that was moved keeps its length (the engine sets both ends before it reports)
        if (e.slot >= 0 && e.slot < kHotCues && dv.hot_cue_end[e.slot] > dv.hot_cue[e.slot] && std::fabs(dv.hot_cue[e.slot] - e.frame) < 1.0)
          j.ms_end = dv.hot_cue_end[e.slot] / dv.sample_rate * 1000.0;
        post(j);
      } else if (e.type == EventType::HotCueCleared) {
        j.kind = Job::ClearHotCue;
        post(j);
        if (e.slot >= 0 && e.slot < kHotCues && e.deck < kMaxDecks) {  // its name and colour go with it
          std::lock_guard<std::mutex> lock(state_mutex_);
          decks_[e.deck].hot_label[e.slot].clear();
          decks_[e.deck].hot_color[e.slot] = -1;
        }
      } else if (e.type == EventType::CueSet) {  // the main cue point is the track's load cue from now on
        const DeckView dv = engine_->deck(e.deck);
        if (dv.sample_rate > 0) {
          j.kind = Job::SaveMainCue;
          j.ms = e.frame / dv.sample_rate * 1000.0;
          post(j);
        }
      }
    }
    if (automix_) automix_->tick();
    if (adj_) {
      adj_->tick();
      adj_on_ = adj_->status().running;
      autodj_glow_tick();
    }
    if (prep_) prep_->tick();
    if (lighting_) lighting_->tick(*engine_);
    DeckView views[kMaxDecks];
    for (int i = 0; i < kMaxDecks; ++i) views[i] = engine_->deck(i);
    bool any_playing = false;
    for (const DeckView& v : views) any_playing = any_playing || (v.loaded && v.playing);
    sleep_guard_.set(any_playing);
    keep_awake_ = any_playing;
    const double now = now_seconds();
    {
      std::lock_guard<std::mutex> lock(session_mutex_);
      session_presence(any_playing);  // a deck that stops in the background: at rest from then on
      if (std::vector<session_record::Deck> on_decks = decks_on_now(); session_record::worth_saving(recorded_decks_, on_decks, now - recorded_at_)) {
        session_record::save(data_dir_, on_decks);
        recorded_decks_ = std::move(on_decks);
        recorded_at_ = now;
      }
    }
    // Play history: a track counts once it has been audible for a few seconds.
    for (int i = 0; i < kMaxDecks; ++i) {
      Played& p = played[i];
      const DeckView& v = views[i];
      if (v.track_id != p.track_id) p = Played{v.track_id, 0, 0, false};
      if (v.loaded && v.playing && v.fader > 0.05f) p.seconds += now - last_tick;
      if (p.track_id != 0 && !p.logged && p.seconds >= 8.0) {
        p.logged = true;
        Job j;
        j.kind = Job::HistoryStart;
        j.deck = i;
        j.track_id = p.track_id;
        j.ms = static_cast<double>(wall_ms()) - p.seconds * 1000.0;
        post(j);
      }
      if (p.logged && p.seconds - p.saved >= 15.0) {
        p.saved = p.seconds;
        Job j;
        j.kind = Job::HistoryUpdate;
        j.deck = i;
        j.track_id = p.track_id;
        j.ms = p.seconds * 1000.0;
        post(j);
      }
    }
    last_tick = now;
    {
      const MixerView mixer = engine_->mixer();
      SamplerView samplers[kSamplerSlots];
      for (int i = 0; i < kSamplerSlots; ++i) samplers[i] = engine_->sampler(i);
      if (local_hub_) local_hub_->tick(views, kMaxDecks, &mixer, samplers, kSamplerSlots, now);
    }
    links_refresh_loop();
    if (seq_ready_) {  // save sequencer edits (patterns, tempo, swing) a moment after the last change
      if (seq_watch_.changed(engine_->step_seq())) seq_dirty_ = true, seq_dirty_at_ = now;
      if (seq_dirty_ && now - seq_dirty_at_ > 1.5) {
        seq_dirty_ = false;
        Job j;
        j.kind = Job::SeqSave;
        post(j);
      }
    } else {
      seq_watch_ = SeqWatch{};
      seq_dirty_ = false;
    }
    engine_->collect_garbage();
    if (const bool output = engine_->running(); output != had_output_) {  // say so: silence alone explains nothing
      if (!output) set_status(T("audio.output_lost")), output_was_lost_ = true;
      else if (output_was_lost_) set_status(T("audio.output_back"));
      had_output_ = output;
    }

    // Follow controllers being plugged in or removed: use their audio interface when present.
    // (with the engine in its own process it follows controllers and reopens lost devices by itself)
    if (now - last_sync > 300.0) {  // library sync every five minutes when a folder is set
      last_sync = now;
      Job j;
      j.kind = Job::Sync;
      post(j);
    }
    if (!remote_ && (audio_recheck_.exchange(false) || now - last_audio_check > 2.0)) {
      last_audio_check = now;
      std::string match, want;
      int master = 0, phones = 2;
      if (hub_->audio_hint(match, master, phones)) {
        for (const std::string& name : engine_->devices()) {
          std::string low = name;
          std::transform(low.begin(), low.end(), low.begin(), [](unsigned char ch) { return std::tolower(ch); });
          if (low.find(match) != std::string::npos) want = match;
        }
      }
      std::string have;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        have = audio_choice_;
      }
      bool explicit_pref;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        explicit_pref = !audio_pref_.empty();
      }
      bool resting;
      {
        std::lock_guard<std::mutex> lock(session_mutex_);
        resting = resting_;
      }
      const bool stalled = !resting && engine_->stalled();  // at rest in the background the output may stay stopped
      if (stalled) DH_LOG(Warn, "the audio output stopped by itself; opening it again");
      if ((!explicit_pref && want != have) || !engine_->running() || stalled) start_audio();
    }
  }
}

void App::loader_main() {
  Library lib(data_dir_ + "/library.db");  // own connection for background work
  while (!quit_) {
    Job j;
    {
      std::unique_lock<std::mutex> lock(job_mutex_);
      job_cv_.wait(lock, [&] { return quit_ || !jobs_.empty(); });
      if (quit_) return;
      j = std::move(jobs_.front());
      jobs_.pop_front();
    }
    try {
      run_job(lib, j);
    } catch (const std::exception& e) {
      DH_LOG(Warn, "a background job stopped: %s", e.what());
      set_status(T("status.error", {{"message", e.what()}}));
      std::lock_guard<std::mutex> lock(state_mutex_);
      importing_ = exporting_ = false;
      if (j.deck >= 0 && j.deck < kMaxDecks) decks_[j.deck].loading = false;
    }
  }
}

void App::run_job(Library& lib, const Job& j) {
  switch (j.kind) {
    case Job::Load: load_track(lib, j.deck, j.track_id, false, j.ms); break;
    case Job::Reattach: load_track(lib, j.deck, j.track_id, true); break;
    case Job::RefreshLinks: {
      DeckInfo fresh;
      deck_extras_load(lib, fresh, j.track_id);
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (j.deck >= 0 && j.deck < kMaxDecks && decks_[j.deck].row.id == j.track_id) {
        decks_[j.deck].links_out = std::move(fresh.links_out);
        decks_[j.deck].links_in = std::move(fresh.links_in);
        decks_[j.deck].vocals = std::move(fresh.vocals);
        decks_[j.deck].has_vocals = fresh.has_vocals;
      }
      break;
    }
    case Job::StemsReady:  // a separation finished: a deck that holds this track and has no stems yet gets them live
      queue_vocals(lib, j.track_id, true);  // and its vocal regions are found, off this thread
      for (int d = 0; d < kMaxDecks; ++d) {
        const DeckView v = engine_->deck(d);
        if (v.loaded && v.track_id == j.track_id && v.stems_state == 0) attach_stems(lib, d, j.track_id);
      }
      break;
    case Job::StemsList:  // a few tracks, then back to the end of the queue: a deck load asked meanwhile goes first
      if (!stems_ || !j.stems || !stems_step(lib, *j.stems, true, 32)) break;
      if (j.stems->next < j.stems->ids.size()) post(j);
      else stems_report(*j.stems);
      break;
    case Job::StemsFailed:
      if (const auto row = lib.track(j.track_id)) set_status(T("status.stems_failed", {{"title", row->title}, {"error", j.text}}));
      break;
    case Job::AddFile: {
      bool fresh = false;
      const std::int64_t id = add_track_file(lib, j.path, &fresh);
      const int burst = add_burst_.note(now_seconds(), fresh);
      if (burst > 1) set_status(T("status.added_many", {{"count", burst}}));
      else if (const auto row = lib.track(id)) set_status(T("status.added", {{"title", row->title}}));
      reveal_id_ = id;  // the table shows it at its next refresh (when it can contain it)
      rows_dirty_ = true;
      if (j.deck >= 0) load_track(lib, j.deck, id);
      break;
    }
    case Job::ScanFolder: scan_job(lib); break;
    case Job::ImportForeign: foreign_import_job(lib, j); break;
    case Job::Duplicates: duplicates_job(lib); break;
    case Job::FillOverviews: overview_fill_job(lib, j.track_id); break;
    case Job::Sync: sync_job(lib, true); break;
    case Job::SyncInfo: sync_job(lib, false); break;
    case Job::RestoreSamples:
      restore_sampler(lib, j.slot != 0);
      if (j.slot != 0) restore_sequencer(lib, *engine_);  // a fresh engine has empty patterns; an attached one kept its own
      seq_ready_ = true;
      break;
    case Job::SeqSave: save_sequencer(lib, engine_->step_seq()); break;
    case Job::Import: {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        importing_ = true;
        status_ = T("status.importing");
      }
      ImportOptions o;
      o.source_db = source_db();
      o.analysis_root = std::filesystem::path(o.source_db).parent_path().string() + "/share";
      o.scratch_dir = data_dir_ + "/scratch";
      std::ifstream key(data_dir_ + "/source-v6.key");
      std::getline(key, o.key);
      while (!o.key.empty() && std::isspace(static_cast<unsigned char>(o.key.back()))) o.key.pop_back();
      if (o.key.empty()) throw std::runtime_error("import needs the key file " + data_dir_ + "/source-v6.key");
      const ImportStats s = import_library_v6(lib, o);
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        importing_ = false;
      }
      rows_dirty_ = true;
      if (analyser_) analyser_->enqueue_unanalysed();
      set_status(T("status.imported", {{"added", s.tracks_added}, {"updated", s.tracks_updated}, {"playlists", s.playlists}}));
      break;
    }
    case Job::SaveMainCue: lib.set_main_cue_ms(j.track_id, j.ms); break;
    case Job::SaveHotCue: lib.set_hot_cue(j.track_id, j.slot, j.ms, j.ms_end); break;
    case Job::ClearHotCue: lib.clear_hot_cue(j.track_id, j.slot); break;
    case Job::SaveGrid:
      if (j.ms >= 0) {  // an edited grid: sections, the track's tempo, and the lock that keeps analysis away from it
        // One journal batch (undoable) for grid, tempo and lock. The cues that sit on the old grid follow it according to
        // the setting cues_follow_grid: always (moved with it), never (left), ask (a question, answered by FollowCues).
        const CueFollow mode = cue_follow_from(lib.setting("cues_follow_grid", "ask"));
        const GridCommit c = lib.commit_grid(j.track_id, j.grid, j.ms, j.flag, mode);
        if (cue_follow_needs_question(mode, c)) {
          lib.set_setting("cues_follow_pending", std::to_string(j.track_id) + ":" + std::to_string(c.batch_id));
          ask_confirm(cue_follow_request(i18n_, j.track_id, c, [this](std::int64_t track, std::int64_t batch) {
            Job f;
            f.kind = Job::FollowCues;
            f.track_id = track;
            f.batch = batch;
            post(f);
          }));
        } else if (c.applied && !c.proposal.moves.empty()) {
          set_status(T("cues.followed", {{"count", static_cast<int>(c.proposal.moves.size())}}));
          sync_deck_cues(lib, j.track_id);
        }
      } else {
        lib.set_grid_locked(j.track_id, j.flag);
      }
      break;
    case Job::SaveMemCues: lib.replace_memory_cues(j.track_id, j.cues); break;
    case Job::SaveHotStyle: {
      bool exists = false;
      for (const Cue& c : lib.cues(j.track_id))
        if (c.slot == j.slot && c.kind != CueKind::Memory) exists = true;
      if (!exists) lib.set_hot_cue(j.track_id, j.slot, j.ms, j.ms_end);  // the cue's own save has not run yet
      lib.set_hot_cue_style(j.track_id, j.slot, j.text, j.color);
      break;
    }
    case Job::SaveTrackColor: lib.set_track_color(j.track_id, j.color); rows_dirty_ = true; break;
    case Job::Reanalyse: reanalyse(lib, j.deck, j.track_id); break;
    case Job::SuggestCues: suggest_cues_job(lib, j.deck, j.track_id, j.flag, j.slot == 1); break;  // slot 1: redo
    case Job::SyncCues: sync_deck_cues(lib, j.track_id); break;
    case Job::SyncGrid:
      for (int d = 0; d < kMaxDecks; ++d)
        if (!engine_->deck(d).playing) show_stored_grid(lib, d, j.track_id);
      break;
    case Job::PreviewLoad: load_preview(lib, j.track_id, j.flag); break;
    case Job::Export: {
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        exporting_ = true;
      }
      UsbExportRequest req;
      req.destination = j.path;
      const ApiExportRequest* ar = j.export_req.get();
      req.keep_existing = !ar && lib.setting("export.keep_existing", "1") == "1";  // the API and CLI replace, as before
      if (!ar) req.onelibrary_key_file = onelibrary_key_file(data_dir_);
      req.convert_incompatible = j.flag || (ar && ar->convert_incompatible) || lib.setting("export.convert_incompatible") == "1";
      const std::string profile = ar && !ar->player_profile.empty() ? ar->player_profile : j.text;
      req.player_profile = profile.empty() ? lib.setting("export.player_profile") : profile;
      if (ar) {
        req.playlist_ids = ar->playlist_ids;
        if (ar->smart_playlist_id > 0) req.smart_playlist_ids.push_back(ar->smart_playlist_id);
      } else if (j.track_id > 0) {
        req.playlist_ids.push_back(j.track_id);
      } else if (j.track_id < 0) {
        req.smart_playlist_ids.push_back(-j.track_id);  // a smart playlist, sent negative
      }
      if (ar && ar->stems_given) {
        req.stem_mixes = ar->stem_mixes;
        req.stem_mixes_by_playlist = ar->stem_mixes_by_playlist;
        req.stem_bits = ar->stem_bits;
        req.stems_inline = ar->stems_inline;
        if (!ar->stems_folder.empty()) req.stems_folder = ar->stems_folder;
      } else {  // the export panel's choice: 0 off, 1 acapella + instrumental, 2 all four
        const std::string mode = lib.setting("export.stems", "0");
        req.stem_mixes = mode == "1" ? usbexport::kMixesAcapellaInstrumental : mode == "2" ? usbexport::kMixesFourStems : 0;
        req.stems_inline = lib.setting("export.stems_inline", "0") == "1";
        req.stem_bits = lib.setting("export.stem_bits", "24") == "16" ? 16 : 24;
      }
      if (req.stem_mixes != 0 || !req.stem_mixes_by_playlist.empty())
        req.stem_lookup = [this](std::int64_t id, const std::string&) { return stems_ ? stems_->stems_file(id) : std::string(); };
      UsbExportResult res;
      std::string error;
      const bool ok = export_library_to_usb(lib, req, res, error, [&](int done, int total, const std::string& title) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        status_ = T("status.exporting", {{"done", done}, {"total", total}, {"title", title}});
        return !quit_.load();
      });
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        exporting_ = false;
        if (!res.report_json.empty() || res.required_bytes != 0) {
          std::string names = "[";
          for (std::size_t i = 0; i < res.no_stems.size(); ++i) names += (i ? "," : "") + broadcast::Json::quote(res.no_stems[i]);
          names += "]";
          last_export_report_ = "{\"report\":" + (res.report_json.empty() ? std::string("null") : res.report_json) +
                                ",\"converted\":" + std::to_string(res.converted) +
                                ",\"remaining_will_not_play\":" + std::to_string(res.remaining_will_not_play) +
                                ",\"stem_tracks\":" + std::to_string(res.stem_tracks) + ",\"no_stems\":" + names +
                                ",\"cues_not_exported\":" + std::to_string(res.cues_not_exported) +
                                ",\"required_bytes\":" + std::to_string(res.required_bytes) +
                                ",\"available_bytes\":" + std::to_string(res.available_bytes) +
                                ",\"ok\":" + (ok ? "true" : "false") + ",\"error\":" + broadcast::Json::quote(ok ? std::string() : error) + "}";
        }
      }
      if (!ok) set_status(T("status.export_failed", {{"message", error}}));
      else if (res.missing_files) set_status(T("status.exported_missing", {{"tracks", res.tracks}, {"playlists", res.playlists}, {"missing", res.missing_files}}));
      else if (res.cues_not_exported > 0 && res.converted == 0 && res.remaining_will_not_play == 0)
        set_status(T("status.exported_cues", {{"tracks", res.tracks}, {"cues", res.cues_not_exported}, {"path", j.path}}));
      else if (res.converted > 0 || res.remaining_will_not_play > 0)
        set_status(T("status.exported_report", {{"tracks", res.tracks}, {"converted", res.converted}, {"remaining", res.remaining_will_not_play}, {"path", j.path}}));
      else set_status(T("status.exported", {{"tracks", res.tracks}, {"playlists", res.playlists}, {"path", j.path}}));
      break;
    }
    case Job::ExportCheck: export_check_job(lib, j); break;
    case Job::SharedOp: shared_job(lib, j); break;
    case Job::FollowCues: {  // the answer "move them" to the question after a grid edit
      const FollowResult f = lib.apply_cue_follow(j.track_id, j.batch);
      if (f.status == FollowStatus::Ok) {
        lib.set_setting("cues_follow_pending", "");
        set_status(T("cues.followed", {{"count", static_cast<int>(f.proposal.moves.size())}}));
        sync_deck_cues(lib, j.track_id);
      } else {
        set_status(T("cues.follow_failed"));
      }
      break;
    }
    case Job::VerifyStick: {  // "Check this stick": the pre-gig check, summarised in the status line
      usbexport::DeviceReport rep;
      usbexport::verify_device(j.path, rep);
      std::string first;
      for (const auto& p : rep.problems)
        if (p.error) {
          first = p.message;
          break;
        }
      set_status(rep.ok ? T("status.stick_ok", {{"tracks", static_cast<int>(rep.tracks)}, {"playlists", static_cast<int>(rep.playlists)}})
                        : T("status.stick_problems", {{"count", static_cast<int>(rep.problems.size())}, {"first", first}}));
      break;
    }
    case Job::RecFinish:
      engine_->record_close();  // waits for the writer to finalise the file
      set_status(T("status.recording_saved", {{"path", j.path}}));
      break;
    case Job::LoadSample: {
      std::string error;
      std::string sample_path = j.path;
      if (sample_path.empty() && j.track_id > 0) {  // the track selected in the browser
        if (const auto row = lib.track(j.track_id)) sample_path = row->path;
      }
      if (sample_path.empty()) {  // nothing to load: the slot is emptied
        if (j.slot < 0 || j.slot >= kSamplerSlots) break;
        engine_->sampler_load(j.slot, nullptr);
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          sampler_names_[j.slot].clear();
        }
        lib.set_setting("sampler.slot." + std::to_string(j.slot + 1), "");
        set_status(T("pads.cleared", {{"slot", j.slot + 1}}));
        break;
      }
      const std::shared_ptr<TrackAudio> audio = decode_file(sample_path, error);
      if (!audio) {
        set_status(T("status.error", {{"message", error}}));
        break;
      }
      auto sample = std::make_unique<LoadedSample>();
      sample->audio = audio;
      engine_->sampler_load(j.slot, std::move(sample));
      if (j.slot >= 0 && j.slot < kSamplerSlots) {
        {
          std::lock_guard<std::mutex> lock(state_mutex_);
          sampler_names_[j.slot] = std::filesystem::path(sample_path).stem().string();
        }
        lib.set_setting("sampler.slot." + std::to_string(j.slot + 1), sample_path);  // restored at the next start
      }
      set_status(T("status.sample_loaded", {{"slot", j.slot + 1}, {"title", std::filesystem::path(sample_path).stem().string()}}));
      break;
    }
    case Job::HistoryStart:
      if (history_session_ == 0) history_session_ = lib.begin_history_session();
      history_row_[j.deck] = lib.add_history(history_session_, j.track_id, std::string(1, static_cast<char>('A' + j.deck)),
                                             static_cast<std::int64_t>(j.ms));
      rows_dirty_ = true;
      break;
    case Job::HistoryUpdate:
      if (history_row_[j.deck]) lib.set_history_played(history_row_[j.deck], static_cast<std::int64_t>(j.ms));
      break;
  }
}

std::string App::api_sync_json() {
  SyncSummary s;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    s = sync_;
  }
  const auto num = [](const char* k, long long v) { return std::string("\"") + k + "\":" + std::to_string(v); };
  const auto esc = [](const std::string& t) {
    std::string o = "\"";
    for (const unsigned char c : t) {
      if (c == '"' || c == '\\') o += '\\';
      if (c >= 0x20) o += static_cast<char>(c);
    }
    return o + "\"";
  };
  std::string j = "{\"running\":" + std::string(s.running ? "true" : "false") + ",\"known\":" + (s.known ? "true" : "false") +
                  ",\"last_ok\":" + (s.last_ok ? "true" : "false") + ",\"error\":" + esc(s.error) + "," + num("last_ms", s.last_ms) + "," +
                  num("other_devices", s.other_devices) + "," + num("sent", s.sent) + "," + num("received", s.received) + "," +
                  num("files_skipped", s.skipped) + "," + num("links_pending", s.links_pending) + "," + num("analysis_applied", s.analysis_applied) +
                  ",\"audio\":";
  if (!s.audio_ran) return j + "null}";
  j += "{\"ok\":" + std::string(s.audio_ok ? "true" : "false") + ",\"error\":" + esc(s.audio_error) + "," + num("exported", s.audio_exported) + "," +
       num("exported_bytes", static_cast<long long>(s.audio_exported_bytes)) + "," + num("already_stored", s.audio_already) + "," +
       num("imported", s.audio_imported) + "," + num("imported_bytes", static_cast<long long>(s.audio_imported_bytes)) + "," +
       num("relinked", s.audio_relinked) + "," + num("skipped", s.audio_skipped) + "," + num("waiting_budget", s.audio_waiting_budget) + "," +
       num("waiting_files", s.audio_waiting_files) + "," + num("failed", s.audio_failed) + "," +
       num("store_bytes", static_cast<long long>(s.audio_store_bytes)) + "," + num("removed", s.audio_removed) + "," +
       num("freed_bytes", static_cast<long long>(s.audio_freed_bytes)) + "," + num("cleanup_pending", s.audio_cleanup_pending) + "}";
  return j + "}";
}

// The name other devices see this one by: the host name without a ".local" suffix.
std::string App::host_name() {
  char buf[256] = {};
#if defined(DH_HAVE_ENGINE_PROCESS) && !defined(_WIN32)
  if (gethostname(buf, sizeof buf - 1) != 0) buf[0] = 0;
#else
  if (const char* c = std::getenv("COMPUTERNAME")) std::snprintf(buf, sizeof buf, "%s", c);
#endif
  std::string n = buf;
  const std::size_t dot = n.find('.');
  if (dot != std::string::npos && dot > 0) n.resize(dot);
  return n.empty() ? "DeckHand" : n;
}

// Loader thread. run = false only reads the folder's status (devices, last sync) without syncing.
void App::sync_job(Library& lib, bool run) {
  const std::string folder = lib.setting("sync.folder");
  if (folder.empty()) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    sync_ = SyncSummary{};
    return;
  }
  deckhand::sync::SyncConfig cfg;
  cfg.folder = folder;
  cfg.device_name = lib.setting("sync.device_name", host_name());
  if (cfg.device_name.empty()) cfg.device_name = host_name();
  cfg.passphrase = lib.setting("sync.password");  // "password" in the name: write-only over the API, never synced
  load_sync_options(lib, cfg);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    sync_.running = run;
  }
  deckhand::sync::SyncEngine engine(lib, cfg);
  deckhand::sync::SyncResult r;
  deckhand::sync::AudioReport ar;
  bool audio_ran = false;
  if (run) {
    r = engine.sync_once();
    for (const std::string& w : r.warnings) DH_LOG(Warn, "sync: %s", w.c_str());
    if (r.ok && sync_audio_wanted(cfg)) {  // audio files go after the metadata: imports link to tracks that just arrived
      ar = engine.sync_audio();
      audio_ran = true;
      for (const std::string& w : ar.warnings) DH_LOG(Warn, "sync audio: %s", w.c_str());
    }
  }
  const deckhand::sync::Status st = engine.status();
  const std::vector<deckhand::sync::DeviceInfo> devices = engine.devices();
  int others = 0;
  for (const auto& d : devices) others += d.is_self ? 0 : 1;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    sync_.running = false;
    sync_.known = true;
    sync_.last_ms = st.last_sync_ms;
    sync_.other_devices = others;
    if (run) {
      sync_.last_ok = r.ok;
      sync_.error = r.ok ? std::string() : r.error;
      if (r.ok) {
        sync_.sent = r.records_written;
        sync_.received = r.records_applied;
        sync_.skipped = r.files_skipped;
        sync_.links_pending = r.links_pending;
        sync_.analysis_applied = r.analysis_applied;
        sync_.audio_ran = audio_ran;
        if (audio_ran) {
          sync_.audio_ok = ar.ok;
          sync_.audio_error = ar.error;
          sync_.audio_exported = ar.exported;
          sync_.audio_already = ar.already_stored;
          sync_.audio_imported = ar.imported;
          sync_.audio_relinked = ar.relinked;
          sync_.audio_skipped = ar.skipped;
          sync_.audio_waiting_budget = ar.waiting_budget;
          sync_.audio_waiting_files = ar.waiting_files;
          sync_.audio_failed = ar.failed;
          sync_.audio_exported_bytes = ar.exported_bytes;
          sync_.audio_imported_bytes = ar.imported_bytes;
          sync_.audio_store_bytes = ar.store_bytes;
          sync_.audio_removed = ar.removed;
          sync_.audio_freed_bytes = ar.freed_bytes;
          sync_.audio_cleanup_pending = ar.cleanup_pending;
        }
      }
    } else if (!st.last_error.empty() && sync_.last_ms == 0) {
      sync_.last_ok = false;
      sync_.error = st.last_error;
    }
  }
  if (!run) return;
  if (!r.ok) {
    set_status(T("status.sync_failed", {{"message", r.error}}));
  } else if (r.records_written > 0 || r.records_applied > 0 || ar.imported > 0 || ar.relinked > 0) {
    rows_dirty_ = true;
    if (analyser_) analyser_->enqueue_unanalysed();
    if (r.records_applied > 0) settings_synced_ = true;
    set_status(T("status.synced", {{"sent", r.records_written}, {"files", r.records_applied}}));
  }
}

// Sampler slots remember their file in library settings (sampler.slot.N). `reload` = the engine's slots are
// empty (fresh engine): decode and load them; otherwise only the names are restored (re-attached engine).
void App::restore_sampler(Library& lib, bool reload) {
  for (int i = 0; i < kSamplerSlots && !quit_; ++i) {
    const std::string path = lib.setting("sampler.slot." + std::to_string(i + 1));
    if (path.empty()) continue;
    const std::string name = std::filesystem::path(path).stem().string();
    if (!reload) {
      if (engine_->sampler(i).loaded) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        sampler_names_[i] = name;
      }
      continue;
    }
    if (engine_->sampler(i).loaded || !std::filesystem::exists(path)) continue;
    std::string error;
    const std::shared_ptr<TrackAudio> audio = decode_file(path, error);
    if (!audio) {
      DH_LOG(Warn, "sampler slot %d: %s", i + 1, error.c_str());
      continue;
    }
    auto sample = std::make_unique<LoadedSample>();
    sample->audio = audio;
    engine_->sampler_load(i, std::move(sample));
    std::lock_guard<std::mutex> lock(state_mutex_);
    sampler_names_[i] = name;
  }
}

void App::set_background(bool on) {
  bool playing = false;
  for (int i = 0; i < kMaxDecks; ++i) {
    const DeckView v = engine_->deck(i);
    playing = playing || (v.loaded && v.playing);
  }
  std::lock_guard<std::mutex> lock(session_mutex_);
  background_ = on;
  session_presence(playing);  // now, not at the control thread's next turn: the process may be stopped before it
}

// Keeps the marker of a running session in step with whether the system may end this process without a word.
void App::session_presence(bool playing) {
  const bool rest = session_record::at_rest(background_, playing);
  if (rest == resting_) return;
  resting_ = rest;
  if (rest) {
    session_record::rest(data_dir_, decks_on_now());
  } else {
    session_record::mark_running(data_dir_);
  }
}

// The decks that hold a track, and where each one stands.
std::vector<session_record::Deck> App::decks_on_now() const {
  std::vector<session_record::Deck> on;
  for (int i = 0; i < kMaxDecks; ++i) {
    const DeckView v = engine_->deck(i);
    if (v.loaded && v.track_id > 0) on.push_back({i, v.track_id, v.sample_rate > 0 ? v.position / v.sample_rate * 1000.0 : 0.0});
  }
  return on;
}

void App::load_track(Library& lib, int deck, std::int64_t track_id, bool attach_only, double start_ms) {
  auto row = lib.track(track_id);
  if (deck >= 0 && deck < kMaxDecks && !row) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    load_failed_[deck] = track_id;
  }
  if (!row || deck < 0 || deck >= kMaxDecks) return;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    decks_[deck].loading = true;
    decks_[deck].error.clear();
  }
  const bool from_cloud = cloud_only(row->path);  // opening the file downloads it
  if (from_cloud) set_status(T("cloud.downloading", {{"title", row->title}}));
  std::string error;
  const std::shared_ptr<TrackAudio> audio = decode_file(row->path, error);
  if (!audio && from_cloud) error = T("cloud.download_failed", {{"title", row->title}});
  if (audio && from_cloud && lib.unread_track(track_id) && finish_cloud_track(lib, track_id, row->path)) row = lib.track(track_id);
  if (!audio || !row) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    decks_[deck].loading = false;
    load_failed_[deck] = track_id;
    decks_[deck].error = row && path_missing(row->path) ? T("deck.file_not_found", {{"path", row->path}}) : error;
    DH_LOG(Warn, "deck %d: %s", deck + 1, decks_[deck].error.c_str());
    return;
  }
  const double sr = audio->sample_rate;
  auto loaded = std::make_unique<LoadedTrack>();
  loaded->audio = audio;
  loaded->track_id = track_id;
  loaded->path = row->path;
  loaded->bpm = row->bpm;
  std::vector<BeatSection> grid = lib.beatgrid(track_id);
  const bool grid_locked = lib.grid_locked(track_id);
  std::string key_text = row->key;
  std::optional<double> gain = lib.gain_db(track_id);
  if (grid.empty() || !gain) {  // not analysed yet: do it once and keep the result (the same code the background queue runs)
    if (analyser_) analyser_->deck_took(track_id);  // the queue will not decode it again
    const TrackAnalysis a = analyse_track(*audio, analysis_options(lib, track_id));
    const AnalysisState st = store_analysis(lib, track_id, a, false);
    grid = st.grid;
    key_text = st.key;
    gain = st.gain;
    if (st.grid_written) loaded->bpm = st.bpm;
    rows_dirty_ = true;
  }
  ensure_last_sound(lib, track_id, *audio);  // automix's default mix-out needs the end of the last sound
  loaded->key_index = keymath::parse(key_text);  // key sync needs the analysed key; -1 reports "no key"
  loaded->cue_point = initial_cue_ms(lib, track_id, *audio) / 1000.0 * sr;
  for (const BeatSection& b : grid) {
    loaded->grid.push_back({b.first_beat_ms / 1000.0 * sr, b.bpm, b.bar_beat});
  }
  DeckInfo info;
  for (const Cue& c : lib.cues(track_id)) {
    const double frame = c.start_ms / 1000.0 * sr;
    if (c.slot < 0) {  // memory cues and saved loops
      MemCue m;
      m.frame = frame;
      m.end = c.kind == CueKind::Loop && c.end_ms > c.start_ms ? c.end_ms / 1000.0 * sr : -1;
      m.label = c.label;
      m.color = c.color;
      info.mem.push_back(std::move(m));
      if (c.kind == CueKind::Memory) loaded->memory_cues.push_back(frame);
    } else if (c.slot < kHotCues) {
      loaded->hot_cue[c.slot] = frame;
      loaded->hot_loop_end[c.slot] = c.kind == CueKind::Loop ? c.end_ms / 1000.0 * sr : -1;
      info.hot_label[c.slot] = c.label;
      info.hot_color[c.slot] = c.color;
    }
  }
  // "First hot cue": the earliest one in the track; without one the load cue above stays. A saved main cue still wins.
  if (lib.setting("load_cue_mode") == "first_hot_cue" && !lib.track_cues(track_id).main_cue_ms) {
    double first = -1;
    for (int i = 0; i < kHotCues; ++i)
      if (loaded->hot_cue[i] >= 0 && (first < 0 || loaded->hot_cue[i] < first)) first = loaded->hot_cue[i];
    if (first >= 0) loaded->cue_point = first;
  }
  std::sort(loaded->memory_cues.begin(), loaded->memory_cues.end());
  std::sort(info.mem.begin(), info.mem.end(), [](const MemCue& a, const MemCue& b) { return a.frame < b.frame; });
  info.grid_locked = grid_locked;
  if (auto sp = lib.phrases(track_id)) info.phrases = std::move(*sp);
  deck_extras_load(lib, info, track_id);

  info.row = *row;
  info.row.key = key_text;
  if (loaded->bpm > 0) info.row.bpm = loaded->bpm;
  info.gain_db = gain.value_or(0.0);
  info.audio = audio;
  info.grid = loaded->grid;
  info.overview = pool_wave(*audio, 800);
  info.overview.resize(800);  // a track without a waveform: flat
  if (attach_only) {  // the engine already holds this track: only rebuild what the UI shows
    if (engine_->deck(deck).track_id != track_id) return;
  } else {
    const int loaded_key = loaded->key_index;
    engine_->load(deck, std::move(loaded));
    Command g;  // loudness trim from analysis, kept within a sane range
    g.op = Op::AutoGain;
    g.deck = static_cast<std::uint8_t>(deck);
    g.f = static_cast<float>(std::clamp(gain.value_or(0.0), -12.0, 12.0));
    engine_->send(g);
    if (start_ms > 0) {  // a deck of the last run: paused where it stood
      Command at;
      at.op = Op::Seek;
      at.deck = static_cast<std::uint8_t>(deck);
      at.d = start_ms / 1000.0 * sr;
      engine_->send(at);
    }
    engine_->set_track_key(deck, loaded_key);
    if (lighting_) {
      LightingTrack lt;
      lt.track_id = track_id;
      std::vector<LightingGridSection> gs;
      for (const BeatSection& b : grid) gs.push_back({b.first_beat_ms, b.bpm, b.bar_beat});
      lighting_beats_from_grid(gs, static_cast<double>(audio->frames) / sr * 1000.0, lt.beats_ms, lt.downbeat_phase);
      if (auto sp = lib.phrases(track_id)) {
        for (const StoredPhraseSection& x : sp->sections) {
          PhraseSection ps;
          ps.start_ms = x.start_ms;
          ps.end_ms = x.end_ms;
          ps.start_bar = x.start_bar;
          ps.end_bar = x.end_bar;
          ps.bars = x.bars;
          ps.energy = x.energy;
          ps.label = x.label;
          ps.label_confidence = x.label_confidence;
          ps.kind = x.kind;
          lt.phrases.push_back(std::move(ps));
        }
      }
      lt.rgb = row->color > 0 ? static_cast<std::uint32_t>(row->color) & 0xFFFFFFu : 0u;
      lighting_->set_track(deck, loaded_key, std::move(lt));
    }  // key sync reports "no key" without it
    apply_key_sync_settings(*engine_, parse_key_sync_settings(lib.setting("keysync.mode"), lib.setting("keysync.fine"), lib.setting("keysync.limit")), deck);
  }
  attach_stems(lib, deck, track_id);
  if (auto_separate(lib)) request_stems(lib, {track_id}, false);
  info.art = load_cover_disc(row->path);  // the picture in the file's tags, for the platter
  if (!info.art) {  // ... or the cover the metadata fill keeps for a file it could not, or may not, write one into
    const std::string kept = metadata::Covers(metadata::covers_dir(data_dir_), nullptr).file_for_track(row->path);
    if (!kept.empty()) info.art = load_picture_disc(kept);
  }
  store_overview(lib, track_id, *audio);  // the track list's preview column
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    decks_[deck] = std::move(info);
    grid_undo_[deck].clear();
    tap_times_[deck].clear();
  }
  DH_LOG(Info, "deck %d loaded: %s - %s (%.1f s, %u Hz)", deck + 1, row->artist.c_str(), row->title.c_str(),
         static_cast<double>(audio->frames) / sr, audio->sample_rate);
}

void App::attach_stems(Library& lib, int deck, std::int64_t track_id) {
  if (!stems_) return;
  queue_vocals(lib, track_id, false);  // a track with stems but no (or old) vocal regions gets them
  if (lib.setting("stems.auto_attach", "1") == "0") return;
  const std::string file = stems_->stems_file(track_id);
  if (file.empty()) return;
  std::string error;
  if (!engine_->stems_attach(deck, track_id, file, error)) DH_LOG(Warn, "deck %d: stems not attached: %s", deck + 1, error.c_str());
}

void App::request_stems(Library& lib, const std::vector<std::int64_t>& ids, bool manual) {
  if (!stems_) return;
  StemBatch batch;
  batch.ids = ids;
  batch.switching = manual && stems_->model_switch_pending();
  if (stems_step(lib, batch, manual, ids.size()) && manual) stems_report(batch);
}

void App::post_stems(std::vector<std::int64_t> ids) {
  if (!stems_ || ids.empty()) return;
  Job j;
  j.kind = Job::StemsList;
  j.stems = std::make_shared<StemBatch>();
  j.stems->ids = std::move(ids);
  j.stems->switching = stems_->model_switch_pending();
  post(std::move(j));
}

bool App::stems_step(Library& lib, StemBatch& batch, bool manual, std::size_t limit) {
  for (std::size_t n = 0; n < limit && batch.next < batch.ids.size(); ++n) {
    const std::int64_t id = batch.ids[batch.next++];
    const auto row = lib.track(id);
    if (!row) continue;
    // Stems made by another model are redone only when the user asks, never by the automatic setting.
    if (!stems_->stems_file(id).empty()) {
      if (!manual || stems_->has_current_stems(id)) {
        ++batch.ready;
        continue;
      }
      if (batch.switching) {  // the queue would only find the old stems again
        ++batch.later;
        continue;
      }
    }
    std::uint64_t job = 0;
    std::string error;
    const std::string label = row->artist.empty() ? row->title : row->artist + " - " + row->title;
    const StemService::Result res =
        stems_->enqueue(id, row->path, label, job, error, manual ? StemService::Origin::Manual : StemService::Origin::Auto);
    if (res != StemService::Result::Ok) {  // the same reason would hold for every other track
      bool have_model = false;
      for (const StemModelRow& m : stems_->models()) have_model = have_model || (m.installed && m.usable);
      set_status(have_model ? T("status.stems_unavailable", {{"why", error}}) : T("status.stems_no_model"));
      return false;
    }
    ++batch.queued;
  }
  return true;
}

void App::stems_report(const StemBatch& batch) {
  if (batch.later > 0) set_status(T("status.stems_model_busy"));
  else if (batch.queued > 0) set_status(T("status.stems_queued", {{"count", batch.queued}}));
  else if (batch.ready > 0) set_status(T("status.stems_ready_already"));
}

// Starts or stops recording the master output. Safe from any thread.
bool App::record(bool start, std::string& path, std::string& error) {
  std::lock_guard<std::mutex> lock(record_mutex_);
  const RecorderStatus st = engine_->recorder_status();
  if (start) {
    if (st.recording) {
      error = "already recording";
      path = record_path_;
      return false;
    }
    if (st.open) engine_->record_close();
    const std::string dir = data_dir_ + "/Recordings";
    std::filesystem::create_directories(dir);
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char name[64];
    std::strftime(name, sizeof name, "DeckHand %Y-%m-%d %H.%M.%S.wav", &tm);
    record_path_ = dir + "/" + name;
    if (!engine_->record_open(record_path_, false, error)) return false;
    path = record_path_;
    set_status(T("status.recording", {{"path", record_path_}}));
    return true;
  }
  if (!st.recording) {
    error = "not recording";
    return false;
  }
  engine_->record_stop();
  if (record_path_.empty()) record_path_ = engine_->recorder_path();  // recording started by a previous UI
  path = record_path_;
  Job j;
  j.kind = Job::RecFinish;
  j.path = record_path_;
  post(j);
  return true;
}

void App::request_load(int deck, std::int64_t track_id) {
  if (deck < 0 || deck >= kMaxDecks || track_id == 0) return;
  if (engine_->deck(deck).playing) {  // never replace a track that is playing
    set_status(T("deck.playing_stop_first", {{"deck", deck_letter(deck)}}));
    return;
  }
  Command stop;  // a track that goes to a deck is no longer pre-listened
  stop.op = Op::PreviewStop;
  engine_->send(stop);
  Job j;
  j.kind = Job::Load;
  j.deck = deck;
  j.track_id = track_id;
  post(j);
}

// ---- controller thread entry points ---------------------------------------------------
void App::browse(int steps) {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  if (focus_tree_) {
    tree_sel_ = std::clamp(tree_sel_ + steps, 0, std::max(0, static_cast<int>(tree_.size()) - 1));
    apply_tree_selection();
  } else {
    move_selection(steps);
  }
}

void App::browse_press() {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  focus_tree_ = !focus_tree_;
}

void App::load_selected(int deck) {
  if (deck >= kLoadToSamplerSlot) {  // SHIFT + an empty sampler pad on the controller
    load_sample_from_selection(deck - kLoadToSamplerSlot);
    return;
  }
  std::int64_t id = 0;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    if (rows_dirty_ || sel_ < 0 || sel_ >= static_cast<int>(rows_.size())) return;
    id = rows_.id(static_cast<std::size_t>(sel_));
  }
  request_load(deck, id);
}

// ---- input ----------------------------------------------------------------------------
void App::pointer(dh_ptr_kind kind, float x, float y, int clicks, std::uint32_t id) {
  if (touch_ && !multi()) {  // fingers: see touch_gesture.hpp
    if (kind == DH_PTR_DOWN) hovering_ = false;
    const float px = x / (scale_ * fit_), py = y / (scale_ * fit_);
    if (kind == DH_PTR_DOWN) {
      TouchGesture::Area area = TouchGesture::Area::Control;
      int region = -1;
      if (overlay_open()) {
        area = TouchGesture::Area::List;
      } else {
        const auto look = [&](const ui::SkinView& v, int base) {
          bool wave = false;
          if (const int i = v.surface_at(px, py, wave); i >= 0) {
            area = wave ? TouchGesture::Area::Wave : TouchGesture::Area::List;
            region = base + i;
          }
        };
        bool docked = false;
        int base = 0;
        for (const auto& w : wins_) {
          if (!w->panel && w->role != "main" && w->st.visible) docked = true;
        }
        if (!docked && skin_) look(*skin_, 0);
        if (docked)
          for (const auto& w : wins_) {
            if (w->view && !w->panel && w->st.visible) look(*w->view, base);
            base += 100000;
          }
      }
      gesture_.down(id, px, py, clicks, area, region, now_seconds());
    } else if (kind == DH_PTR_MOVE) {
      gesture_.move(id, px, py);
    } else {
      gesture_.up(id, px, py, kind == DH_PTR_CANCEL);
    }
    return;
  }
  raw_.x = x / (scale_ * fit_);
  raw_.y = y / (scale_ * fit_);
  if (kind == DH_PTR_DOWN) {
    raw_.down = raw_.pressed = true;
    raw_.clicks = clicks;
  } else if (kind == DH_PTR_UP || kind == DH_PTR_CANCEL) {
    raw_.down = false;
    raw_.released = true;
  }
}

void App::hover(float x, float y) {
  if (!gesture_.idle()) return;
  raw_.x = x / (scale_ * fit_);
  raw_.y = y / (scale_ * fit_);
  hovering_ = true;
}

void App::context_click(float x, float y) {
  raw_.x = x / (scale_ * fit_);
  raw_.y = y / (scale_ * fit_);
  raw_.context = true;
}

void App::apply_tree_selection() {  // browse_mutex_ held
  if (tree_sel_ < 0 || tree_sel_ >= static_cast<int>(tree_.size())) return;
  const TreeItem& item = tree_[static_cast<std::size_t>(tree_sel_)];
  confirm_delete_ = 0;
  tree_multi_.clear();  // a click with shift or command puts its selection back (draw_tree)
  if (item.kind == TreeItem::HistoryHeader) return;  // a heading shows nothing
  if (item.kind == TreeItem::DiskHeader) {
    disk_on_ = !disk_on_;
    if (disk_on_) request_scan({});
    rows_dirty_ = true;
    return;
  }
  if (item.kind == TreeItem::DiskFolder) {
    request_scan(item.path);  // a watched folder (or one that holds or lies in one) is brought up to date when it is opened
    disk_path_ = item.path;
    if (!disk_open_.erase(item.path)) disk_open_.insert(item.path);  // a second click closes it again
  }
  view_ = item.kind;
  playlist_id_ = item.id;
  sel_ = 0;
  scroll_ = 0;
  rows_dirty_ = true;
  save_panes();
}

void App::commit_rename() {  // browse_mutex_ held, UI thread
  rename_fresh_ = false;
  if (rename_id_ != 0 && !rename_buf_.empty()) lib_->rename_playlist(rename_id_, rename_buf_);
  rename_id_ = 0;
  rename_buf_.clear();
  rows_dirty_ = true;
}

void App::move_selection(int steps) {  // browse_mutex_ held
  if (rows_.empty()) return;
  sel_ = std::clamp(sel_ + steps, 0, static_cast<int>(rows_.size()) - 1);
  follow_sel_ = true;
}

void App::key(dh_key key, std::uint32_t mods) {
  if (focus_ && field_key(key)) return;  // an overlay text field has the keyboard
  if (panel_ == Panel::Confirm && key == DH_KEY_ENTER) {
    answer_confirm(true);
    return;
  }
  if (panel_ != Panel::None) {
    if (key == DH_KEY_ESCAPE) {
      if (panel_ == Panel::Shortcuts && !keys_ui_.capture_control.empty()) keys_ui_.capture_control.clear();
      else close_panel();
    }
    return;
  }
  std::int64_t load_id = 0;
  int load_deck = -1;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    const bool have = sel_ >= 0 && sel_ < static_cast<int>(rows_.size());
    if (rename_id_ != 0) {  // the name field takes the keyboard
      if (key == DH_KEY_ENTER) commit_rename();
      else if (key == DH_KEY_ESCAPE) rename_id_ = 0;
      else if (key == DH_KEY_BACKSPACE) {
        if (rename_fresh_) rename_buf_.clear();
        else utf8_pop(rename_buf_);
        rename_fresh_ = false;
      }
      return;
    }
    switch (key) {
      case DH_KEY_UP:
      case DH_KEY_DOWN: {
        const int step = key == DH_KEY_UP ? -1 : 1;
        if (focus_tree_) {
          tree_sel_ = std::clamp(tree_sel_ + step, 0, std::max(0, static_cast<int>(tree_.size()) - 1));
          apply_tree_selection();
        } else if ((mods & DH_MOD_ALT) && have && view_is_editable_playlist()) {
          const int to = sel_ + step;  // reorder within the playlist
          if (to >= 0 && to < static_cast<int>(rows_.size())) {
            lib_->move_in_playlist(playlist_id_, sel_, to);
            sel_ = to;
            follow_sel_ = true;
            rows_dirty_ = true;
          }
        } else {
          move_selection(step);
        }
        break;
      }
      case DH_KEY_LEFT:
      case DH_KEY_RIGHT:
        if ((mods & (DH_MOD_SHIFT | DH_MOD_COMMAND)) && have) {
          load_deck = key == DH_KEY_LEFT ? 0 : 1;
          load_id = rows_.id(static_cast<std::size_t>(sel_));
        }
        break;
      case DH_KEY_ENTER:
        if (search_focus_) {
          search_focus_ = false;
        } else if (have) {
          load_deck = engine_->deck(0).playing ? 1 : 0;
          load_id = rows_.id(static_cast<std::size_t>(sel_));
        }
        break;
      case DH_KEY_ESCAPE:
        if (!search_.empty()) rows_dirty_ = true;
        search_.clear();
        search_focus_ = false;
        break;
      case DH_KEY_BACKSPACE:
        if (!search_.empty()) {
          utf8_pop(search_);
          sel_ = 0;
          rows_dirty_ = true;
        }
        break;
      case DH_KEY_TAB: focus_tree_ = !focus_tree_; break;
    }
  }
  if (load_deck >= 0) request_load(load_deck, load_id);
}

void App::text(const char* utf8) {
  if (!utf8 || !*utf8 || static_cast<unsigned char>(*utf8) < 0x20) return;
  if (!swallow_text_.empty()) {  // the text event of a key a shortcut already took (shells that send both)
    const std::string typed = utf8;
    std::string key = swallow_text_;
    swallow_text_.clear();
    const auto fold = [](std::string s) {
      for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return s;
    };
    if (fold(typed) == fold(key)) return;
  }
  if (focus_) {
    if (focus_->text.size() < 200) focus_->text += utf8;
    return;
  }
  if (panel_ != Panel::None) return;
  std::lock_guard<std::mutex> lock(browse_mutex_);
  if (rename_id_ != 0) {
    if (rename_fresh_) rename_buf_.clear();
    rename_fresh_ = false;
    if (rename_buf_.size() < 120) rename_buf_ += utf8;
    return;
  }
  search_ += utf8;  // typing anywhere searches the library
  search_focus_ = true;
  sel_ = 0;
  scroll_ = 0;
  rows_dirty_ = true;
}

void App::open_file(const std::string& path, float x, float y) {
  {
    std::error_code ec;
    if (std::filesystem::is_directory(utf8_path(path), ec)) {  // a folder: watch it and add what is in it
      add_music_folder(path);
      return;
    }
  }
  const float px = x / (scale_ * fit_), py = y / (scale_ * fit_);
  if (panel_ == Panel::Pads && pads_tab_ == 3 && x >= 0) {  // dropped on a sampler row of the pads panel
    for (int i = 0; i < kSamplerSlots; ++i) {
      if (pads_row_rect_[i].contains(px, py)) {
        Job j;
        j.kind = Job::LoadSample;
        j.slot = i;
        j.path = path;
        post(j);
        return;
      }
    }
  }
  if (panel_ == Panel::Sampler && x >= 0) {  // dropped on a sampler slot
    for (int i = 0; i < kSamplerSlots; ++i) {
      if (sampler_slot_rect_[i].contains(px, py)) {
        Job j;
        j.kind = Job::LoadSample;
        j.slot = i;
        j.path = path;
        post(j);
        return;
      }
    }
  }
  Job j;
  j.kind = Job::AddFile;
  j.path = path;
  if (x >= 0 && y >= 0) {
    if (skin_ && skin_->loaded() && !legacy_) {  // the deck under the drop point, by the widgets' bindings
      const auto& ws = skin_->current().widgets;
      for (std::size_t i = ws.size(); i-- > 0;) {
        if (ws[i].bind.empty() || !ws[i].rect.contains(px, py)) continue;
        const ui::Target t = ui::map_binding(ws[i].bind);
        if (t.deck >= 0 && t.deck < kMaxDecks) {
          j.deck = t.deck;
          break;
        }
      }
    }
    // Before the first layout, or off any deck widget in the upper part of the window: left half = deck A.
    if (j.deck < 0 && py < (height_px_ / (scale_ * fit_)) * 0.5f && (!skin_ || skin_->current().widgets.empty()))
      j.deck = px < (width_px_ / (scale_ * fit_)) / 2 ? 0 : 1;
  }
  if (j.deck >= 0 && engine_->deck(j.deck).playing) j.deck = -1;
  post(j);
}

void App::refresh_rows() {
  std::lock_guard<std::mutex> lock(browse_mutex_);
  if (split_ != SplitMode::Off) {  // the other pane keeps its own source, sort and search: bring it up to date too
    swap_pane();
    refresh_pane_rows();
    swap_pane();
  }
  refresh_pane_rows();
  apply_reveal();
  apply_session_selection();
}

void App::refresh_pane_rows() {
  // Flatten the playlist tree depth-first, then append the play history.
  const std::vector<PlaylistNode> nodes = lib_->playlists();
  tree_.clear();
  tree_.push_back({TreeItem::Collection, 0, 0, T("browser.collection"), static_cast<int>(lib_->track_count())});
  // Built in, under the Collection: every track whose file is not where the library has it. The files are looked at by
  // the local worker (app_local.cpp), never here: a share that does not answer must not stop the UI.
  tree_.push_back({TreeItem::Missing, 0, 1, T("browser.missing"), static_cast<int>(missing_ids_.size())});
  const std::vector<std::int64_t> dynamic = lib_->dynamic_tempo_ids();
  dynamic_ids_ = {dynamic.begin(), dynamic.end()};
  tree_.push_back({TreeItem::Dynamic, 0, 1, T("browser.dynamic"), static_cast<int>(dynamic_ids_.size())});
  const auto add_children = [&](auto&& self, std::int64_t parent, int depth) -> void {
    if (depth > 16) return;
    for (const PlaylistNode& n : nodes) {
      if (n.parent != parent) continue;
      tree_.push_back({n.is_folder ? TreeItem::Folder : TreeItem::Playlist, n.id, depth, n.name, n.track_count});
      if (n.is_folder) self(self, n.id, depth + 1);
    }
  };
  add_children(add_children, 0, 0);
  for (const SmartPlaylist& sp : lib_->smart_playlists())  // saved rule sets: live, counted when the tree is built
    tree_.push_back({TreeItem::Smart, sp.id, 0, sp.name, static_cast<int>(lib_->query_ids(sp.rules, sp.match_all).size())});
  {  // the library by the directories of its files (opens and closes like a folder)
    watch_ = lib_->watch_folders();
    tree_.push_back({TreeItem::DiskHeader, 0, 0, T("browser.disk"), 0});
    if (disk_on_ || view_ == TreeItem::DiskFolder) {
      const auto add_disk = [&](auto&& self, const std::string& dir, int depth) -> void {
        if (depth > 12) return;
        int shown = 0;
        for (const DiskFolder& f : lib_->disk_folders(dir)) {
          if (++shown > 300) break;
          TreeItem it{TreeItem::DiskFolder, 0, depth, f.name, f.total};
          it.path = f.path;
          it.watched = std::find(watch_.begin(), watch_.end(), f.path) != watch_.end();
          tree_.push_back(std::move(it));
          if (f.has_children && disk_open_.count(f.path)) self(self, f.path, depth + 1);
        }
      };
      add_disk(add_disk, std::string(), 1);
    }
  }
  const auto sessions = lib_->history_sessions();
  if (!sessions.empty()) {
    tree_.push_back({TreeItem::HistoryHeader, 0, 0, T("browser.history"), 0});
    for (std::size_t i = 0; i < sessions.size() && i < 30; ++i)
      tree_.push_back({TreeItem::HistorySession, sessions[i].id, 1, date_text(sessions[i].started_at_ms), sessions[i].entries});
  }
  for (auto it = tree_multi_.begin(); it != tree_multi_.end();) {  // drop what is no longer in the tree
    const bool there = std::any_of(tree_.begin(), tree_.end(), [&](const TreeItem& t) { return static_cast<int>(t.kind) == it->first && t.id == it->second; });
    it = there ? std::next(it) : tree_multi_.erase(it);
  }
  // Keep the tree selection on the item being viewed, even when the tree changed.
  tree_sel_ = 0;
  bool found = view_ == TreeItem::Collection || view_ == TreeItem::DiskFolder;  // a directory may sit under a closed parent
  for (std::size_t i = 0; i < tree_.size(); ++i) {
    if (tree_[i].kind == view_ && tree_[i].id == playlist_id_ && (view_ != TreeItem::DiskFolder || tree_[i].path == disk_path_)) {
      tree_sel_ = static_cast<int>(i);
      found = true;
    }
  }
  if (!found) {
    view_ = TreeItem::Collection;
    playlist_id_ = 0;
  }
  if (view_ == TreeItem::HistorySession) {
    std::vector<std::int64_t> ids;
    for (const HistoryEntry& e : lib_->history(playlist_id_)) {
      if (lib_->track(e.track_id)) ids.push_back(e.track_id);
    }
    rows_.set(lib_.get(), std::move(ids));
  } else if (view_ == TreeItem::Dynamic) {  // the Collection's order and search, the multi-tempo grids only
    sources_.clear();
    std::vector<std::int64_t> ids;
    for (const std::int64_t id : lib_->track_ids(0, search_, sort_, sort_desc_))
      if (dynamic_ids_.count(id)) ids.push_back(id);
    rows_.set(lib_.get(), std::move(ids));
  } else {
    sources_.clear();
    std::vector<std::int64_t> ids = view_ == TreeItem::DiskFolder ? lib_->disk_folder_track_ids(disk_path_, true, search_, sort_, sort_desc_)
                                    : view_ == TreeItem::Folder   ? lib_->folder_track_ids(playlist_id_, search_, sort_, sort_desc_, &sources_)
                                    : view_ == TreeItem::Smart ? lib_->smart_track_ids(playlist_id_, search_, sort_, sort_desc_)
                                                           : lib_->track_ids(view_ == TreeItem::Playlist ? playlist_id_ : 0, search_, sort_, sort_desc_);
    if (view_ == TreeItem::Missing) std::erase_if(ids, [&](std::int64_t id) { return missing_ids_.count(id) == 0; });
    double ref_bpm = 0;
    std::string ref_key;
    if (compat_on_ && compat_reference(ref_bpm, ref_key)) {  // keep what mixes with the reference: same / adjacent wheel keys, tempo within 6 % (or half / double)
      std::vector<SmartRule> rules;
      const KeyInfo k = parse_key(ref_key);
      if (k) {
        SmartRule r;
        r.field = SmartRule::Field::Key;
        r.text = compatible_key_list(k);
        rules.push_back(r);
      }
      if (ref_bpm > 0) {
        SmartRule r;
        r.field = SmartRule::Field::BpmNear;
        r.lo = ref_bpm;
        r.hi = 0.06;
        rules.push_back(r);
      }
      const std::vector<std::int64_t> ok = lib_->query_ids(rules, true);
      const std::set<std::int64_t> keep(ok.begin(), ok.end());
      std::erase_if(ids, [&](std::int64_t id) { return keep.count(id) == 0; });
    }
    rows_.set(lib_.get(), std::move(ids));
  }
  exists_.clear();
  local_refresh_marks();
  sel_ = rows_.empty() ? 0 : std::clamp(sel_, 0, static_cast<int>(rows_.size()) - 1);
  {
    std::set<int> keep;  // the selection survives a refresh as far as it still fits
    for (const int i : multi_)
      if (i >= 0 && i < static_cast<int>(rows_.size())) keep.insert(i);
    multi_ = std::move(keep);
    if (!rows_.empty() && multi_.empty()) multi_.insert(sel_);
  }
}

// Everything a frame needs before any pixel is drawn: test aids, status, library rows, one consistent snapshot of the
// engine and deck state. Shared by the single-window frame() and the multi-window begin_frame().
void App::prepare_frame() {
  now_ = now_seconds();
  swallow_text_.clear();
  if (frame_count_ < 900 && ++frame_count_ > 90 && panel_ == Panel::None) {  // test aid: DECKHAND_OPEN_PANEL=columns|smart|smart-new|cue1|settings opens that overlay once, for screenshots
    if (const char* want = std::getenv("DECKHAND_OPEN_PANEL")) {
      const std::string w = want;
      if (w == "columns") open_panel(Panel::Columns);
      else if (w == "settings") open_panel(Panel::Settings);
      else if (w == "smart-new") open_smart_editor(0);
      else if (w == "smart" && !lib_->smart_playlists().empty()) open_smart_editor(lib_->smart_playlists().front().id);
      else if (w == "cue1" && engine_->deck(0).hot_cue[0] >= 0) open_cue_editor(0, 0, -1);
      if (panel_ != Panel::None) frame_count_ = 900;
    }
  }
  if (!status_note_.empty()) {
    set_status(status_note_);
    status_note_.clear();
  }
  overview_fill_tick(now_seconds());
  row_wave_fetches_ = 0;
  if (!add_folder_pending_.empty()) {  // "+" on the Folders row of the tree
    add_folder_pending_.clear();
    choose_music_folder();
  }
  pump_dialogs();
  {  // plug-in rescan: progress while it runs, the outcome when it ends
    const PluginScanStatus ps = plugin_service().status();
    if (ps.running) {
      set_status(T("chain.scanning", {{"done", ps.done}, {"total", ps.total}, {"name", ps.current}}));
    } else if (ps.generation != plugin_scan_seen_) {
      if (plugin_scan_seen_ != 0 || ps.blocked_now > 0) set_status(T("chain.scan_done", {{"message", ps.last_message}}));
      plugin_scan_seen_ = ps.generation;
    }
  }
  if (meta_) {
    // The automatic fill wrote tags: show them. A switch was set (here or over the API): tell the background tagger.
    if (const std::uint64_t n = meta_->changes(); n != meta_changes_seen_) {
      meta_changes_seen_ = n;
      rows_dirty_ = true;
    }
    if (const std::uint64_t n = meta_->settings_serial(); n != meta_settings_seen_) {
      meta_settings_seen_ = n;
      sync_tagger();
    }
  }
  apply_local_marks();
  session_view_tick();
  if (rows_dirty_.exchange(false)) refresh_rows();

  for (int i = 0; i < kMaxDecks; ++i) views_[i] = engine_->deck(i);
  mixer_ = engine_->mixer();
  for (int i = 0; i < kSamplerSlots; ++i) samplers_[i] = engine_->sampler(i);
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (int i = 0; i < kMaxDecks; ++i) info_[i] = decks_[i];
  }
  video_tick(now_);

  if (compat_on_) {  // the compatible filter follows the track it is about
    std::int64_t ref = 0;
    for (int i = 0; i < kMaxDecks && !ref; ++i)
      if (views_[i].loaded && views_[i].playing) ref = views_[i].track_id;
    for (int i = 0; i < kMaxDecks && !ref; ++i)
      if (views_[i].loaded) ref = views_[i].track_id;
    if (ref != compat_ref_id_) {
      compat_ref_id_ = ref;
      rows_dirty_ = true;
    }
  }
}

const dh_frame* App::frame() {
  prepare_frame();
  serve_debug_requests();
  sync_windows();
  const bool docked = !multi() && skin_ && skin_->loaded() && !legacy_ && [&] {  // modules shown inside the one window
    for (const auto& w : wins_)
      if (!w->panel && w->role != "main" && w->st.visible) return true;
    return false;
  }();
  if (!docked) fit_ = 1;
  const float eff = scale_ * fit_;
  const float w = width_px_ / eff, h = height_px_ / eff;
  dl_.begin(width_px_, height_px_, eff);
  dl_.rect(0, 0, w, h, theme_.bg);

  if (touch_) gesture_.step(now_, raw_);
  raw_.shift = (mods_ & DH_MOD_SHIFT) != 0 || touch_shift_;
  if (touch_menu_ && raw_.pressed) {  // Menu was tapped before: this tap is a right-click, unless it is on Menu again
    const ui::Target* t = skin_ ? skin_->target_at(raw_.x, raw_.y) : nullptr;
    if (!t || t->type != ui::Target::Type::Action || t->name != "menu_mode") {
      raw_.context = true;
      raw_.pressed = raw_.down = false;
      touch_menu_ = false;
    }
  }
  in_ = raw_;
  if (overlay_open()) {  // the overlay owns the pointer: the main UI sees it far away and never pressed
    in_.x = in_.y = -1e4f;
    in_.pressed = false;
    in_.clicks = 0;
    in_.scroll = 0;
    in_.magnify = 0;
  }
  any_down_ = raw_.down;
  menu_input();

  if (docked) compose_single();
  else if (skin_ && skin_->loaded() && !legacy_) draw_skin_ui();
  else draw_legacy();
  draw_popups(w, h);
  const float saved_scale = scale_;
  scale_ = eff;  // the overlays and the pointer bookkeeping below work in the same units the layout does
  draw_overlays();
  scale_ = saved_scale;

  raw_.pressed = raw_.released = raw_.context = false;
  raw_.clicks = 0;
  raw_.scroll = 0;
  raw_.magnify = 0;

  // ---- hand the frame to the shell ----------------------------------------------------------
  cmds_out_.clear();
  for (const gfx::DrawCmd& c : dl_.commands()) {
    if (c.index_count == 0) continue;
    dh_draw_cmd o{};
    o.texture_id = c.texture;
    std::copy(std::begin(c.clip), std::end(c.clip), std::begin(o.clip));
    o.idx_offset = c.index_offset;
    o.idx_count = c.index_count;
    cmds_out_.push_back(o);
  }
  frame_ = dh_frame{};
  frame_.vtx = reinterpret_cast<const dh_vertex*>(dl_.vertices().data());
  frame_.vtx_count = static_cast<std::uint32_t>(dl_.vertices().size());
  frame_.idx = dl_.indices().data();
  frame_.idx_count = static_cast<std::uint32_t>(dl_.indices().size());
  frame_.cmds = cmds_out_.data();
  frame_.cmd_count = static_cast<std::uint32_t>(cmds_out_.size());
  collect_uploads(uploads_out_, releases_out_);
  frame_.uploads = uploads_out_.empty() ? nullptr : uploads_out_.data();
  frame_.upload_count = static_cast<std::uint32_t>(uploads_out_.size());
  frame_.releases = releases_out_.empty() ? nullptr : releases_out_.data();
  frame_.release_count = static_cast<std::uint32_t>(releases_out_.size());
  frame_.clear_rgba[0] = static_cast<float>(theme_.bg & 0xFF) / 255.0f;
  frame_.clear_rgba[1] = static_cast<float>((theme_.bg >> 8) & 0xFF) / 255.0f;
  frame_.clear_rgba[2] = static_cast<float>((theme_.bg >> 16) & 0xFF) / 255.0f;
  frame_.clear_rgba[3] = 1;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    frame_.wants_text_input = search_focus_ || rename_id_ != 0 || focus_ != nullptr;
  }
  return &frame_;
}

// Textures the shell must create, update or destroy before it draws the frame(s): new skin images (whole RGBA textures)
// and the dirty rows of the glyph atlas. One namespace for all windows.
void App::collect_uploads(std::vector<dh_tex_upload>& uploads, std::vector<std::uint32_t>& releases) {
  uploads.clear();
  releases = dl_.take_image_releases();
  for (const gfx::DrawList::ImageUpload& im : dl_.take_image_uploads()) {
    dh_tex_upload u{};
    u.id = im.id;
    u.tex_w = u.w = static_cast<std::uint32_t>(im.width);
    u.tex_h = u.h = static_cast<std::uint32_t>(im.height);
    u.fmt = DH_TEX_RGBA8;
    u.stride = u.tex_w * 4;
    u.pixels = im.pixels;
    uploads.push_back(u);
  }
  int y0 = 0, y1 = 0;
  if (dl_.atlas_dirty(y0, y1)) {
    upload_.id = 1;
    upload_.tex_w = gfx::DrawList::kAtlasWidth;
    upload_.tex_h = gfx::DrawList::kAtlasHeight;
    upload_.fmt = DH_TEX_A8;
    upload_.x = 0;
    upload_.y = static_cast<std::uint32_t>(y0);
    upload_.w = gfx::DrawList::kAtlasWidth;
    upload_.h = static_cast<std::uint32_t>(y1 - y0);
    upload_.stride = gfx::DrawList::kAtlasWidth;
    upload_.pixels = dl_.atlas() + static_cast<std::size_t>(y0) * gfx::DrawList::kAtlasWidth;
    uploads.push_back(upload_);
    dl_.clear_atlas_dirty();
  }
}

}  // namespace deckhand

// ---- C interface -----------------------------------------------------------------------------
struct dh_app {
  std::unique_ptr<deckhand::InstanceLock> lock;  // first member: released last, after the engine process was told to go
  deckhand::App app;
  dh_app(std::unique_ptr<deckhand::InstanceLock> l, const dh_platform& p, const dh_config& c) : lock(std::move(l)), app(p, c) {}
};

namespace {
std::string& last_error() {
  static thread_local std::string e;
  return e;
}
}  // namespace

extern "C" {

dh_app* dh_app_create(const dh_platform* platform, const dh_config* config) {
  if (!platform || !config) return nullptr;
  last_error().clear();
  try {
    // One instance per data folder, decided before any engine process is started or attached to. A folder that cannot
    // hold the lock file (read-only, say) does not stop the start: only a held lock does.
    std::string holder, lock_error;
    std::unique_ptr<deckhand::InstanceLock> lock = deckhand::InstanceLock::acquire(config->data_dir ? config->data_dir : "", holder, lock_error);
    if (!lock && lock_error.empty()) {
      last_error() = deckhand::instance_conflict_message(config->data_dir ? config->data_dir : "", holder);
      std::fprintf(stderr, "%s\n", last_error().c_str());
      return nullptr;
    }
    return new dh_app(std::move(lock), *platform, *config);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "DeckHand failed to start: %s\n", e.what());
    return nullptr;
  }
}
void dh_app_destroy(dh_app* app) { delete app; }
const char* dh_app_last_error(void) { return last_error().c_str(); }
void dh_app_set_display(dh_app* app, float w, float h, float scale, float il, float it, float ir, float ib) {
  app->app.set_display(w, h, scale, il, it, ir, ib);
}
void dh_app_modifiers(dh_app* app, uint32_t mods) { app->app.set_modifiers(mods); }
void dh_app_pointer(dh_app* app, dh_ptr_kind kind, uint32_t id, float x, float y, int clicks) {
  app->app.pointer(kind, x, y, clicks, id);
}
void dh_app_scroll(dh_app* app, float x, float y, float, float dy) { app->app.scroll_at(x, y, dy); }
void dh_app_context_click(dh_app* app, float x, float y) { app->app.context_click(x, y); }
void dh_app_hover(dh_app* app, float x, float y) { app->app.hover(x, y); }
bool dh_app_keep_awake(const dh_app* app) { return app->app.keep_awake(); }
dh_haptic dh_app_take_haptic(dh_app* app) { return static_cast<dh_haptic>(app->app.take_haptic()); }
void dh_app_set_background(dh_app* app, bool background) { app->app.set_background(background); }
void dh_app_set_host_menu(dh_app* app, bool shown) { app->app.set_host_menu(shown); }
uint32_t dh_app_menu(dh_app* app, dh_menu_entry* out, uint32_t cap) { return app->app.host_menu(out, cap); }
void dh_app_menu_run(dh_app* app, const char* id) {
  if (id) app->app.host_menu_run(id);
}
void dh_app_zoom(dh_app* app, float, float, float magnification) { app->app.pinch(magnification); }
void dh_app_key(dh_app* app, dh_key key, uint32_t mods) { app->app.key(key, mods); }
void dh_app_text(dh_app* app, const char* utf8) { app->app.text(utf8); }
bool dh_app_key_event(dh_app* app, uint32_t physical, uint32_t character, uint32_t mods, bool is_down, bool is_repeat) {
  return app->app.key_event(physical, character, mods, is_down, is_repeat);
}
void dh_app_key_release_all(dh_app* app) { app->app.key_release_all(); }
void dh_app_open_file(dh_app* app, const char* path, float x, float y) {
  if (path) app->app.open_file(path, x, y);
}
void dh_app_set_add_files(dh_app* app, void (*fn)(void*), void* user) { app->app.set_add_files(fn, user); }
void dh_app_audio_route(dh_app* app) { app->app.audio_route(); }
bool dh_app_may_quit(dh_app* app) { return app->app.may_quit(); }
bool dh_app_quit_confirmed(dh_app* app) { return app->app.quit_confirmed(); }
const dh_frame* dh_app_frame(dh_app* app, double) { return app->app.frame(); }

void dh_app_set_capabilities(dh_app* app, uint32_t caps) { app->app.set_capabilities(caps); }
void dh_app_begin_frame(dh_app* app, double dt) { app->app.begin_frame(dt); }
uint32_t dh_app_windows(dh_app* app, dh_window_info* out, uint32_t cap) { return app->app.window_list(out, cap); }
void dh_app_window_display(dh_app* app, uint32_t window, float w, float h, float backing) { app->app.window_display(window, w, h, backing); }
const dh_frame* dh_app_window_frame(dh_app* app, uint32_t window) { return app->app.window_frame(window); }
const dh_frame* dh_app_end_frame(dh_app* app) { return app->app.end_frame(); }
void dh_app_window_pointer(dh_app* app, uint32_t window, dh_ptr_kind kind, uint32_t, float x, float y, int clicks) {
  app->app.window_pointer(window, kind, x, y, clicks);
}
void dh_app_window_context_click(dh_app* app, uint32_t window, float x, float y) { app->app.window_context_click(window, x, y); }
void dh_app_window_scroll(dh_app* app, uint32_t window, float, float, float, float dy) { app->app.window_scroll(window, dy); }
void dh_app_window_zoom(dh_app* app, uint32_t window, float, float, float magnification) {
  app->app.window_pinch(window, magnification);
}
void dh_app_window_open_file(dh_app* app, uint32_t window, const char* path, float x, float y) {
  if (path) app->app.window_open_file(window, path, x, y);
}
dh_hit dh_app_hit_test(dh_app* app, uint32_t window, float x, float y) { return app->app.hit_test(window, x, y); }
void dh_app_window_drag(dh_app* app, uint32_t window, dh_drag_kind kind, dh_drag_phase phase, float gx, float gy, uint32_t mods) {
  app->app.window_drag(window, kind, phase, gx, gy, mods);
}
void dh_app_window_event(dh_app* app, uint32_t window, dh_window_event kind, float a, float b) { app->app.window_event(window, kind, a, b); }
void dh_app_window_set_visible(dh_app* app, uint32_t window, bool visible) { app->app.window_set_visible(window, visible); }
void dh_app_windows_reset(dh_app* app) { app->app.windows_reset(); }

}  // extern "C"
