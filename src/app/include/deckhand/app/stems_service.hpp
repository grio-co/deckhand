#pragma once
// Stem separation as the application sees it: model install / remove, the background queue and the on-disk cache, owned in
// one place so the API bridge and the settings panel share state. Plain data in, plain data out (no JSON, no UI).
// While any deck plays, only the tracks that are on a deck are separated (their stems are wanted now); the rest of the
// queue waits until all decks are stopped.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "deckhand/stems/model_install.hpp"
#include "deckhand/stems/queue.hpp"

namespace deckhand {

struct StemModelRow {
  stems::CatalogueEntry entry;
  bool installed = false, usable = false;
  std::uint64_t installed_bytes = 0;
  std::string licence_accepted_at;
};

// A model the user put into the models folder by hand (not in the catalogue).
struct StemLocalModel {
  std::string id, name, licence, source_url;
  bool file_present = false;
};

// The model the queue will use: the user's choice when it is installed, otherwise the faster Demucs, otherwise the first one.
std::string pick_stem_model(const std::vector<std::string>& usable, const std::string& chosen);

struct StemInstallState {
  std::string id;
  std::string state = "idle";  // idle | running | done | failed | cancelled
  float progress = 0;
  std::string error;
};

struct StemStatus {
  bool available = false;
  std::string why_not;   // when !available
  std::string backend;
  std::string model;     // the model the queue uses ("" = none installed)
  std::uint64_t cache_bytes = 0, cache_cap = 0;
  std::size_t cache_entries = 0;
  bool paused = false, user_paused = false, auto_paused = false;
  std::size_t pending = 0;
  std::vector<stems::JobInfo> jobs;
};

struct StemTrackInfo {
  bool cached = false;
  std::string key, model;
  std::uint64_t bytes = 0;
  bool queued = false;
  std::uint64_t job = 0;
  std::string state;  // job state when queued / known
  float progress = 0;
};

// What the track list shows for one track.
struct StemRowState {
  enum class Kind { None, Queued, Running, Ready, Failed };
  Kind kind = Kind::None;
  float progress = 0;
  std::string error;  // why, when Failed
};

class StemService {
 public:
  // deck_playing: true while any deck plays; loaded_tracks: the library ids on the decks. Both are called from the watcher
  // thread and must be thread-safe.
  using LoadedFn = std::function<std::vector<std::int64_t>()>;
  StemService(std::string data_dir, std::string resource_dir, std::function<bool()> deck_playing, LoadedFn loaded_tracks = {});
  ~StemService();

  // type: "stems.install" | "stems.job"; id: model id or job id; state / progress / error as in the status structs.
  using EventFn = std::function<void(const std::string& type, const std::string& id, const std::string& state, float progress,
                                     const std::string& error)>;
  void set_event_sink(EventFn fn);
  // Replaces the downloader of model installs (tests use local files); empty = the default downloader.
  void set_downloader(stems::DownloadFn fn) { downloader_ = std::move(fn); }

  bool available(std::string* why = nullptr) const;
  StemStatus status();
  std::vector<StemModelRow> models();
  // Hand-added models; `problems` receives one line for every manifest DeckHand refuses, with the reason.
  std::vector<StemLocalModel> local_models(std::vector<std::string>* problems = nullptr);
  std::filesystem::path models_folder() const;  // created when missing
  void set_model(const std::string& id);        // the user's choice ("" = automatic); a busy queue finishes on its model first
  std::string model_in_use();                   // "" when none is installed
  // Cached stems of this track that the chosen model made (any model's, when nothing is chosen).
  bool has_current_stems(std::int64_t track_id);
  bool model_switch_pending();                  // the choice differs from the model the busy queue still uses

  enum class Result { Ok, NotFound, NeedLicence, Unavailable, Busy, Refused };
  // Starts the download + conversion on a worker thread. `error` carries the reason unless Ok.
  Result install(const std::string& model_id, bool accept_licence, std::string& error);
  bool cancel_install();
  StemInstallState install_state();
  bool remove(const std::string& model_id);

  // Manual: the user asked for this track. Auto: the automatic setting did, and cancel_auto() takes it back. A track that
  // is already waiting or being separated keeps its one job.
  enum class Origin { Manual, Auto };
  Result enqueue(std::int64_t track_id, const std::string& path, const std::string& label, std::uint64_t& job, std::string& error,
                 Origin origin = Origin::Manual);
  void cancel_auto();  // drops every job the user did not ask for
  StemRowState row_state(std::int64_t track_id);
  // Called (from the queue's thread) when a separation of `track_id` failed.
  void set_failed_sink(std::function<void(std::int64_t track_id, const std::string& error)> fn);
  bool cancel_job(std::uint64_t job);
  void pause();   // the user's pause; auto-pause is separate
  void resume();
  StemTrackInfo track(std::int64_t track_id);
  // Path of the cache file holding the stems of this track ("" when there is none yet): what the engine reads for playback.
  std::string stems_file(std::int64_t track_id);
  // Where the cached stems of a track live: the cache folder and the entry key (false when there are none yet).
  bool cache_ref(std::int64_t track_id, std::string& root, std::string& key);
  // Called (from the queue's thread) when a separation of `track_id` finished and its stems are in the cache.
  void set_ready_sink(std::function<void(std::int64_t track_id)> fn);
  bool evict_track(std::int64_t track_id);  // drops the cached stems of this track; true when something was removed

 private:
  void watch();
  void apply_pause();
  void apply_pause_locked();
  void emit(const std::string& type, const std::string& id, const std::string& state, float progress, const std::string& error);
  bool ensure_queue(std::string& error, std::unique_ptr<stems::StemQueue>& old);
  void job_changed(const stems::JobInfo& j);
  void apply_loaded(const std::vector<std::int64_t>& ids);
  void load_index();
  std::string picked_locked() const;
  void save_index();

  std::string data_dir_, resource_dir_;
  std::function<bool()> deck_playing_;
  LoadedFn loaded_tracks_;
  stems::StemCache cache_;

  std::mutex mu_;
  std::unique_ptr<stems::StemQueue> queue_;
  std::string queue_model_;
  std::string chosen_model_;
  std::map<std::uint64_t, std::int64_t> job_track_;      // job -> track id
  std::map<std::int64_t, std::string> track_key_;        // track id -> cache key (persisted)
  std::map<std::int64_t, std::string> track_model_;
  struct Live {
    std::uint64_t job = 0;
    stems::JobState state = stems::JobState::Queued;
    float progress = 0;
    bool wanted = false;  // asked for by the user
  };
  std::map<std::int64_t, Live> live_;            // tracks waiting or being separated
  std::map<std::int64_t, std::string> failed_;  // track -> why its last separation failed
  std::set<std::int64_t> loaded_;                // on a deck
  EventFn sink_;
  std::function<void(std::int64_t)> ready_;
  std::function<void(std::int64_t, const std::string&)> fail_;

  std::mutex install_mu_;
  StemInstallState install_;
  stems::DownloadFn downloader_;
  std::atomic<bool> install_cancel_{false};
  std::thread install_thread_;

  std::atomic<bool> user_paused_{false}, auto_paused_{false}, quit_{false};
  std::thread watcher_;
};

}  // namespace deckhand
