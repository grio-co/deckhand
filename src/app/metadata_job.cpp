#include "deckhand/app/metadata_job.hpp"

#include <algorithm>
#include <chrono>

#include "deckhand/metadata/tagger.hpp"

namespace deckhand {

namespace {

constexpr std::size_t kAutoSlice = 2;  // tracks per slice of the automatic fill: the library connection is free again in between

MetadataJob::Track track_of(Library& lib, const metadata::TrackProposals& tp) {
  MetadataJob::Track t;
  t.track_id = tp.track_id;
  t.status = tp.status;
  t.message = tp.message;
  t.matched = tp.matched;
  t.confidence = tp.confidence;
  t.release_id = tp.release_id;
  if (const auto row = lib.track(tp.track_id)) t.label = row->artist + " - " + row->title;
  for (const auto& p : tp.proposals) {
    MetadataJob::Row r;
    r.p = p;
    r.accepted = !p.info_only && !p.overwrites;  // a change of an existing value is never accepted by default
    t.rows.push_back(std::move(r));
  }
  return t;
}

// The answer the background tagger stored for this track's file, when the file is still the one it looked up; else a lookup.
metadata::TrackProposals propose_one(metadata::Service& svc, const metadata::ResultStore& store, Library& lib, std::int64_t id,
                                     const metadata::FillOptions& o, const std::atomic<bool>* cancel) {
  if (const auto row = lib.track(id))
    if (const metadata::StoredLookup* s = store.find(row->path)) {
      const metadata::Status st = s->lookup.status;
      metadata::FileInfo f;
      if ((st == metadata::Status::Ok || st == metadata::Status::NoMatch || st == metadata::Status::LowConfidence) &&
          metadata::file_info(row->path, f) && f.size == s->size && f.mtime == s->mtime)
        return svc.propose_from(id, s->lookup, o);
    }
  return svc.propose({id}, o, {}, cancel).front();
}

}  // namespace

MetadataJob::MetadataJob(const std::string& db_path, std::shared_ptr<metadata::Transport> t, std::shared_ptr<metadata::Clock> c,
                         metadata::RatePolicy rate)
    : db_path_(db_path), transport_(std::move(t)), clock_(std::move(c)), rate_(rate), lib_(new Library(db_path)) {
  std::lock_guard<std::mutex> lock(lib_m_);
  read_flags();
}

MetadataJob::~MetadataJob() {
  quit_ = true;
  cancel_ = true;
  if (worker_.joinable()) worker_.join();
}

void MetadataJob::read_flags() {
  auto_on_ = metadata::auto_enabled(*lib_);
  acoustid_on_ = lib_->setting(metadata::kSettingAcoustId, "0") == "1";
  acoustid_key_ = !lib_->setting(metadata::kSettingAcoustIdKey).empty();
  covers_on_ = metadata::enabled(*lib_) && metadata::covers_enabled(*lib_);
  covers_embed_ = covers_on_ && metadata::covers_embed(*lib_);
}

metadata::Service MetadataJob::service() {
  std::shared_ptr<metadata::Transport> t = transport_ ? transport_ : metadata::make_https_transport();
  std::shared_ptr<metadata::Clock> c = clock_ ? clock_ : metadata::system_clock();
  if (!provider_)
    provider_ = std::make_shared<metadata::MusicBrainz>(std::make_shared<metadata::RateLimitedClient>(t, c, metadata::user_agent(), rate_));
  metadata::Service svc(*lib_, provider_);
  if (metadata::acoustid_enabled(*lib_)) {
    const std::string helper = fpcalc_.empty() ? metadata::find_fpcalc() : fpcalc_;
    if (!helper.empty()) {
      if (!sound_http_) {
        metadata::RatePolicy sound = rate_;
        sound.min_interval_ms = std::min<std::int64_t>(rate_.min_interval_ms, 350);  // the sound database allows three requests a second
        sound_http_ = std::make_shared<metadata::RateLimitedClient>(t, c, metadata::user_agent(), sound);
      }
      svc.set_identifier(metadata::make_acoustid_identifier(
          std::make_shared<metadata::AcoustId>(sound_http_, lib_->setting(metadata::kSettingAcoustIdKey)), helper));
    }
  }
  return svc;
}

bool MetadataJob::enabled() {
  std::lock_guard<std::mutex> lock(lib_m_);
  return metadata::enabled(*lib_);
}

void MetadataJob::set_enabled(bool on) {
  if (!on) {
    cancel();
    std::lock_guard<std::mutex> lock(m_);
    auto_queue_.clear();
  }
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::set_enabled(*lib_, on);
  read_flags();
  ++settings_;
}

void MetadataJob::set_auto_enabled(bool on) {
  if (!on) {
    std::lock_guard<std::mutex> lock(m_);
    auto_queue_.clear();
  }
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::set_auto_enabled(*lib_, on);
  read_flags();
  ++settings_;
}

void MetadataJob::set_acoustid_enabled(bool on) {
  std::lock_guard<std::mutex> lock(lib_m_);
  lib_->set_setting(metadata::kSettingAcoustId, on ? "1" : "0");
  read_flags();
  ++settings_;
}

void MetadataJob::set_acoustid_key(const std::string& key) {
  std::lock_guard<std::mutex> lock(lib_m_);
  lib_->set_setting(metadata::kSettingAcoustIdKey, key);
  read_flags();
  ++settings_;
}

void MetadataJob::set_covers_enabled(bool on) {
  if (!on) {
    std::lock_guard<std::mutex> lock(m_);
    cover_queue_.clear();
  }
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::set_covers_enabled(*lib_, on);
  read_flags();
  ++settings_;
}

void MetadataJob::set_covers_embed(bool on) {
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::set_covers_embed(*lib_, on);
  read_flags();
  ++settings_;
}

void MetadataJob::set_covers_dir(const std::string& dir) {
  std::lock_guard<std::mutex> lock(m_);
  covers_dir_ = dir;
}

void MetadataJob::set_tagger_dir(const std::string& dir) {
  std::lock_guard<std::mutex> lock(m_);
  tagger_dir_ = dir;
}

void MetadataJob::spawn_locked() {
  if (worker_.joinable()) worker_.join();  // it has left work(): its last act was to clear working_ under m_
  working_ = true;
  worker_ = std::thread([this] { work(); });
}

bool MetadataJob::start(const std::vector<std::int64_t>& ids, const metadata::FillOptions& o, std::string& error) {
  bool on = true;  // the connection is busy only while a lookup runs, and none runs while the lookup is off
  if (lib_m_.try_lock()) {
    on = metadata::enabled(*lib_);
    lib_m_.unlock();
  }
  if (!on) {
    error = "metadata lookup is off: enable it in the settings first (it sends artist and title of the selected tracks to MusicBrainz)";
    return false;
  }
  if (ids.empty()) {
    error = "no tracks to look up";
    return false;
  }
  std::lock_guard<std::mutex> lock(m_);
  if (running_) {
    error = "a lookup is already running";
    return false;
  }
  tracks_.clear();
  done_ = 0;
  total_ = ids.size();
  note_.clear();
  cancel_ = false;
  running_ = true;
  request_ = Request{ids, o};
  if (!working_) spawn_locked();
  return true;
}

void MetadataJob::enqueue_auto(const std::vector<std::int64_t>& ids) {
  if (ids.empty() || quit_) return;
  std::lock_guard<std::mutex> lock(m_);
  auto_queue_.insert(auto_queue_.end(), ids.begin(), ids.end());
  if (!working_) spawn_locked();
}

// The worker: a lookup the user asked for first, else a slice of the automatic fill, until there is neither.
void MetadataJob::work() {
  for (;;) {
    std::optional<Request> req;
    std::vector<std::int64_t> slice;
    std::optional<CoverWork> cover;
    {
      std::lock_guard<std::mutex> lock(m_);
      if (quit_) {
        request_.reset();
        auto_queue_.clear();
        cover_queue_.clear();
      }
      if (request_) {
        req = std::move(request_);
        request_.reset();
      } else if (!auto_queue_.empty()) {
        const std::size_t n = std::min(kAutoSlice, auto_queue_.size());
        slice.assign(auto_queue_.begin(), auto_queue_.begin() + static_cast<std::ptrdiff_t>(n));
        auto_queue_.erase(auto_queue_.begin(), auto_queue_.begin() + static_cast<std::ptrdiff_t>(n));
      } else if (!cover_queue_.empty()) {
        cover = cover_queue_.front();
        cover_queue_.erase(cover_queue_.begin());
      } else {
        running_ = false;
        working_ = false;
        return;
      }
    }
    if (req) {
      run(std::move(req->ids), req->o);
      running_ = false;
    } else if (cover) {
      cover_one(*cover);
    } else {
      auto_slice(slice);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));  // let whoever waits for the connection (a switch, Apply) in
    }
  }
}

void MetadataJob::run(std::vector<std::int64_t> ids, metadata::FillOptions o) {
  std::string dir;
  {
    std::lock_guard<std::mutex> l(m_);
    dir = tagger_dir_;
  }
  // One connection for the whole lookup; apply() and undo() wait for it (the lookup is the only long part and can be cancelled).
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::Service svc = service();
  metadata::ResultStore store(dir.empty() ? std::string() : dir + "/results.json");
  store.load();
  std::vector<Track> tracks;
  for (std::size_t n = 0; n < ids.size(); ++n) {
    tracks.push_back(track_of(*lib_, propose_one(svc, store, *lib_, ids[n], o, &cancel_)));
    std::lock_guard<std::mutex> l(m_);
    done_ = n + 1;
    total_ = ids.size();
  }
  std::lock_guard<std::mutex> l(m_);
  tracks_ = std::move(tracks);
  done_ = ids.size();
  note_ = cancel_ ? "cancelled" : "";
}

// The cover of one track whose details were just filled in. The connection is held only to read the track and, after a cover
// went into its file, to take the file's fingerprint again; never while the request is under way.
void MetadataJob::cover_one(const CoverWork& w) {
  std::string dir, path;
  bool embed = false;
  {
    std::lock_guard<std::mutex> l(m_);
    dir = covers_dir_;
  }
  if (dir.empty()) return;
  {
    std::lock_guard<std::mutex> lock(lib_m_);
    read_flags();
    if (!covers_on_) return;  // switched off since it was queued: nothing is sent
    embed = covers_embed_;
    const auto row = lib_->track(w.track_id);
    if (!row) return;
    path = row->path;
  }
  if (!cover_http_)
    cover_http_ = std::make_shared<metadata::RateLimitedClient>(transport_ ? transport_ : metadata::make_https_transport(),
                                                                clock_ ? clock_ : metadata::system_clock(), metadata::user_agent(), rate_);
  const metadata::Covers::Outcome o = metadata::Covers(dir, cover_http_).cover(path, w.release_id, embed, &quit_);
  if (o.state != metadata::CoverState::Embedded) return;
  std::lock_guard<std::mutex> lock(lib_m_);
  lib_->record_fingerprint(w.track_id);
  ++covers_written_;
}

void MetadataJob::auto_slice(const std::vector<std::int64_t>& ids) {
  std::string dir;
  {
    std::lock_guard<std::mutex> l(m_);
    dir = tagger_dir_;
  }
  std::vector<Track> review;
  std::vector<CoverWork> covers;
  metadata::ApplyResult applied;
  {
    std::lock_guard<std::mutex> lock(lib_m_);
    read_flags();
    if (!auto_on_) {  // switched off since they were queued: nothing is sent
      std::lock_guard<std::mutex> l(m_);
      auto_queue_.clear();
      return;
    }
    metadata::Service svc = service();
    metadata::ResultStore store(dir.empty() ? std::string() : dir + "/results.json");
    store.load();
    std::vector<metadata::Proposal> sure;
    for (const std::int64_t id : ids) {
      if (quit_) break;
      const metadata::TrackProposals tp = propose_one(svc, store, *lib_, id, {}, &quit_);
      if (tp.status != metadata::Status::Ok) continue;
      // Sure of the recording is not sure of the release: a track that already names another album keeps its fields until
      // the user has looked (the year, genre and label on offer belong to that other release).
      const auto row = lib_->track(id);
      const bool same_release = !row || row->album.empty() || tp.album.empty() ||
                                metadata::title_similarity(row->album, tp.album) >= metadata::kAutoApplySameAlbum;
      if (tp.confidence >= metadata::kAutoApplyConfidence && same_release) {
        for (const auto& p : tp.proposals)
          if (!p.info_only && !p.overwrites) sure.push_back(p);
        if (covers_on_ && !tp.release_id.empty()) covers.push_back({id, tp.release_id});
      } else if (!tp.proposals.empty()) {
        review.push_back(track_of(*lib_, tp));
      }
    }
    if (!sure.empty()) applied = svc.apply(sure);
  }
  std::lock_guard<std::mutex> l(m_);
  for (Track& t : review) {
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [&](const Track& x) { return x.track_id == t.track_id; }), tracks_.end());
    tracks_.push_back(std::move(t));
  }
  cover_queue_.insert(cover_queue_.end(), covers.begin(), covers.end());
  if (applied.applied > 0) {
    last_batch_ = applied.batch_id;
    auto_filled_ += static_cast<std::size_t>(applied.applied);
    ++changes_;
  }
}

void MetadataJob::cancel() { cancel_ = true; }

void MetadataJob::wait() {
  if (worker_.joinable()) worker_.join();
}

MetadataJob::Status MetadataJob::status() {
  Status s;
  s.network_built = metadata::network_built();
  s.running = running_;
  s.cancelling = running_ && cancel_;
  {
    std::lock_guard<std::mutex> lock(m_);
    s.done = done_;
    s.total = total_;
    s.last_batch = last_batch_;
    s.note = note_;
    s.auto_waiting = auto_queue_.size();
    s.auto_filled = auto_filled_;
    s.covers_waiting = cover_queue_.size();
    for (const Track& t : tracks_)
      for (const Row& r : t.rows) s.proposals += r.p.info_only ? 0 : 1;
  }
  // The setting is read without blocking on a running lookup: the panel calls this every frame.
  if (lib_m_.try_lock()) {
    s.enabled = metadata::enabled(*lib_);
    read_flags();
    lib_m_.unlock();
  } else {
    s.enabled = true;  // a lookup is running, so it was on
  }
  s.auto_on = auto_on_;
  s.acoustid_on = acoustid_on_;
  s.acoustid_key = acoustid_key_;
  s.changes = changes_;
  s.covers_on = covers_on_;
  s.covers_embed = covers_embed_;
  s.covers_written = covers_written_;
  return s;
}

std::vector<MetadataJob::Track> MetadataJob::results() {
  std::lock_guard<std::mutex> lock(m_);
  return tracks_;
}

bool MetadataJob::set_accepted(std::int64_t track_id, const std::string& field, bool accepted) {
  std::lock_guard<std::mutex> lock(m_);
  for (Track& t : tracks_)
    if (t.track_id == track_id)
      for (Row& r : t.rows)
        if (r.p.field == field && !r.p.info_only) {
          r.accepted = accepted;
          return true;
        }
  return false;
}

void MetadataJob::set_all_accepted(bool accepted) {
  std::lock_guard<std::mutex> lock(m_);
  for (Track& t : tracks_)
    for (Row& r : t.rows)
      if (!r.p.info_only) r.accepted = accepted;
}

bool MetadataJob::apply(bool allow_overwrite, metadata::ApplyResult& out, std::string& error) {
  if (running_) {
    error = "wait for the lookup to finish or cancel it";
    return false;
  }
  std::vector<metadata::Proposal> accepted;
  std::vector<CoverWork> covers;
  {
    std::lock_guard<std::mutex> lock(m_);
    for (const Track& t : tracks_) {
      const std::size_t before = accepted.size();
      for (const Row& r : t.rows)
        if (r.accepted && !r.p.info_only) accepted.push_back(r.p);
      if (accepted.size() > before && !t.release_id.empty()) covers.push_back({t.track_id, t.release_id});
    }
  }
  if (accepted.empty()) {
    error = "nothing is accepted";
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(lib_m_);
    metadata::Service svc(*lib_, std::shared_ptr<metadata::Provider>());  // apply() never uses the provider
    metadata::ApplyOptions ao;
    ao.allow_overwrite = allow_overwrite;
    out = svc.apply(accepted, ao);
  }
  std::lock_guard<std::mutex> lock(m_);
  if (out.batch_id > 0) last_batch_ = out.batch_id;
  if (out.applied > 0 && covers_on_ && !quit_) {  // the worker fetches them: nothing is asked on the caller's thread
    cover_queue_.insert(cover_queue_.end(), covers.begin(), covers.end());
    if (!working_) spawn_locked();
  }
  // The applied rows leave the list; skipped ones (overwrites without permission) stay for review.
  for (Track& t : tracks_)
    t.rows.erase(std::remove_if(t.rows.begin(), t.rows.end(),
                                [&](const Row& r) { return r.accepted && !r.p.info_only && (allow_overwrite || !r.p.overwrites); }),
                 t.rows.end());
  note_.clear();
  return true;
}

bool MetadataJob::undo_last(UndoResult& out, std::string& error) {
  std::int64_t batch;
  {
    std::lock_guard<std::mutex> lock(m_);
    batch = last_batch_;
  }
  if (batch <= 0) {
    error = "nothing to undo";
    return false;
  }
  std::lock_guard<std::mutex> lock(lib_m_);
  metadata::Service svc(*lib_, std::shared_ptr<metadata::Provider>());
  out = svc.undo(batch);
  if (out.status == UndoStatus::Ok) {
    std::lock_guard<std::mutex> l(m_);
    last_batch_ = 0;
  }
  return true;
}

void MetadataJob::clear() {
  if (running_) return;
  std::lock_guard<std::mutex> lock(m_);
  tracks_.clear();
  done_ = total_ = 0;
  note_.clear();
}

}  // namespace deckhand
