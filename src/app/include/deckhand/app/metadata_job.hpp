#pragma once
// The application side of the opt-in metadata fill (docs/METADATA.md): one lookup at a time on a worker thread with progress and
// cancel, the proposals kept for review, accepting or rejecting each, applying them as one journal batch and undoing the last batch.
// The panel (ui.metadata) and the REST routes drive the same object. Nothing is looked up unless metadata::enabled() is true.
//
// Automatic fill (a second opt-in, metadata::kSettingAuto): tracks a watched folder brought in are queued with enqueue_auto() and
// looked up on the same worker, a few at a time, whenever no lookup the user asked for is waiting. A match of at least
// metadata::kAutoApplyConfidence fills the track's empty fields at once (a journal batch per slice, source "metadata"); a weaker
// one is kept in the review list. Answers the background tagger already stored (docs/TAGGER.md) are used before any request.
//
// Covers (metadata/cover.hpp): a track whose proposals were applied, by hand or by the automatic fill, is queued for the front
// cover of its release. The same worker fetches it when nothing else waits, and writes it into an MP3 that has no picture.
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "deckhand/metadata/cover.hpp"
#include "deckhand/metadata/metadata.hpp"

namespace deckhand {

class MetadataJob {
 public:
  struct Status {
    bool enabled = false;       // the opt-in setting
    bool network_built = false; // this build can make requests
    bool running = false;
    bool cancelling = false;
    std::size_t done = 0, total = 0;
    std::size_t proposals = 0;  // proposals waiting for review (applicable ones)
    std::int64_t last_batch = 0;
    std::string note;           // last message ("" = none)
    bool auto_on = false;       // the automatic fill opt-in (and the lookup itself)
    bool acoustid_on = false;   // naming files by their sound is switched on
    bool acoustid_key = false;  // ... and an application key is set
    std::size_t auto_waiting = 0;  // tracks queued for the automatic fill
    std::size_t auto_filled = 0;   // fields the automatic fill wrote since the start
    bool covers_on = false;        // covers are fetched for matched tracks (and the lookup itself is on)
    bool covers_embed = false;     // ... and written into MP3s that have no picture
    std::size_t covers_waiting = 0;
    std::size_t covers_written = 0;  // covers written into files since the start
    std::uint64_t changes = 0;     // moves whenever the automatic fill changed the library: the browser reloads then
  };
  struct Row {                  // one proposal with the review state
    metadata::Proposal p;
    bool accepted = true;
  };
  struct Track {
    std::int64_t track_id = 0;
    std::string label;          // "artist - title" as stored
    metadata::Status status = metadata::Status::Skipped;
    std::string message, matched;
    double confidence = 0;
    std::string release_id;     // of the matched release ("" = none): what its cover is asked by
    std::vector<Row> rows;
  };

  // db_path: the library file (the job opens its own connection). Tests inject the canned transport and clock.
  explicit MetadataJob(const std::string& db_path, std::shared_ptr<metadata::Transport> t = nullptr, std::shared_ptr<metadata::Clock> c = nullptr,
                       metadata::RatePolicy rate = {});
  ~MetadataJob();
  MetadataJob(const MetadataJob&) = delete;
  MetadataJob& operator=(const MetadataJob&) = delete;

  bool enabled();
  void set_enabled(bool on);
  void set_auto_enabled(bool on);
  void set_acoustid_enabled(bool on);
  void set_acoustid_key(const std::string& key);
  // <data>/tagger: where the background tagger keeps its answers. "" (the default) = none are used.
  void set_tagger_dir(const std::string& dir);
  void set_covers_enabled(bool on);
  void set_covers_embed(bool on);
  // <data>/covers: where covers are kept. "" (the default) = none are fetched or written.
  void set_covers_dir(const std::string& dir);
  // Queues tracks for the automatic fill. Dropped by the worker when the opt-ins are off.
  void enqueue_auto(const std::vector<std::int64_t>& track_ids);
  std::uint64_t changes() const { return changes_; }            // see Status::changes; cheap enough for every frame
  std::uint64_t settings_serial() const { return settings_; }   // moves whenever one of the switches above was set
  void set_fpcalc(const std::string& helper) { fpcalc_ = helper; }  // tests; "" = metadata::find_fpcalc()
  // Starts a lookup of these tracks. False with error when the opt-in is off, a lookup is running or there is nothing to look up.
  bool start(const std::vector<std::int64_t>& track_ids, const metadata::FillOptions& o, std::string& error);
  void cancel();
  void wait();  // blocks until the worker is idle
  Status status();
  std::vector<Track> results();
  // Review: accept or reject one proposal (track id and field) or all of them.
  bool set_accepted(std::int64_t track_id, const std::string& field, bool accepted);
  void set_all_accepted(bool accepted);
  // Writes the accepted, applicable proposals as one journal batch (source "metadata"). Applied proposals leave the list.
  bool apply(bool allow_overwrite, metadata::ApplyResult& out, std::string& error);
  // Reverts the last applied batch.
  bool undo_last(UndoResult& out, std::string& error);
  void clear();

 private:
  struct Request {
    std::vector<std::int64_t> ids;
    metadata::FillOptions o;
  };
  void spawn_locked();  // m_ held, running_ false
  void work();
  void run(std::vector<std::int64_t> ids, metadata::FillOptions o);
  void auto_slice(const std::vector<std::int64_t>& ids);
  struct CoverWork {
    std::int64_t track_id = 0;
    std::string release_id;
  };
  void cover_one(const CoverWork& w);
  metadata::Service service();  // lib_m_ held
  void read_flags();            // lib_m_ held
  std::string db_path_;
  std::shared_ptr<metadata::Transport> transport_;
  std::shared_ptr<metadata::Clock> clock_;
  metadata::RatePolicy rate_;
  std::mutex m_;
  std::unique_ptr<Library> lib_;  // guarded by lib_m_ (the worker and the callers share it)
  std::mutex lib_m_;
  std::thread worker_;
  std::atomic<bool> cancel_{false}, running_{false};  // running_: a lookup the user asked for is waiting or under way
  std::atomic<bool> quit_{false};                     // stops the automatic fill too
  bool working_ = false;                              // the worker thread is alive (guarded by m_)
  std::optional<Request> request_;                    // guarded by m_
  std::vector<std::int64_t> auto_queue_;              // guarded by m_
  std::vector<CoverWork> cover_queue_;                // guarded by m_
  std::size_t auto_filled_ = 0;
  std::atomic<std::size_t> covers_written_{0};
  std::atomic<bool> covers_on_{false}, covers_embed_{false};
  std::string covers_dir_;                            // guarded by m_
  std::shared_ptr<metadata::RateLimitedClient> cover_http_;  // the worker's
  std::atomic<std::uint64_t> changes_{0}, settings_{0};
  std::atomic<bool> auto_on_{false}, acoustid_on_{false}, acoustid_key_{false};  // last read values, for status()
  std::string tagger_dir_, fpcalc_;
  std::shared_ptr<metadata::Provider> provider_;      // one rate limit for every lookup of this job
  std::shared_ptr<metadata::RateLimitedClient> sound_http_;
  std::size_t done_ = 0, total_ = 0;
  std::vector<Track> tracks_;
  std::int64_t last_batch_ = 0;
  std::string note_;
};

}  // namespace deckhand
