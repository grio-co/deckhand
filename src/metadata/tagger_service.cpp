// The running tagger: the loop step and the routes of its local API (docs/TAGGER.md).
#include <algorithm>
#include <chrono>
#include <cstdlib>

#include "deckhand/metadata/tagger.hpp"

#if defined(_WIN32)
#include <process.h>
#define DH_GETPID _getpid
#else
#include <unistd.h>
#define DH_GETPID getpid
#endif

namespace deckhand::metadata {

using api::Json;
using api::Request;
using api::Response;

namespace {
std::int64_t unix_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
}  // namespace

TaggerService::TaggerService(std::string dir, Parts parts)
    : dir_(std::move(dir)), parts_(std::move(parts)), store_(dir_ + "/results.json"), started_(unix_now()) {
  std::shared_ptr<Transport> t = parts_.transport ? parts_.transport : make_https_transport();
  std::shared_ptr<Clock> c = parts_.clock ? parts_.clock : system_clock();
  provider_ = std::make_shared<MusicBrainz>(std::make_shared<RateLimitedClient>(t, c, user_agent()));
  RatePolicy sound;
  sound.min_interval_ms = 350;  // the sound database allows three requests a second
  sound_http_ = std::make_shared<RateLimitedClient>(t, c, user_agent(), sound);
  if (parts_.fpcalc.empty()) parts_.fpcalc = find_fpcalc();
  if (parts_.covers_dir.empty()) {
    const auto cut = dir_.find_last_of("/\\");
    parts_.covers_dir = (cut == std::string::npos ? std::string(".") : dir_.substr(0, cut)) + "/covers";
  }
  covers_ = std::make_shared<Covers>(parts_.covers_dir, std::make_shared<RateLimitedClient>(t, c, user_agent()));
  std::string err;
  if (!store_.load(&err)) last_error_ = err;
  std::lock_guard<std::mutex> lock(m_);
  reload();
  write_status({});
}

void TaggerService::reload() {
  TaggerConfig c;
  std::string err;
  if (!load_tagger_config(dir_ + "/config.json", c, &err)) {
    std::lock_guard<std::mutex> lock(status_m_);
    last_error_ = err;
    c = TaggerConfig();  // unreadable settings: off
  }
  if (have_config_ && c == config_) return;
  config_ = c;
  have_config_ = true;
  std::shared_ptr<Identifier> identifier;
  if (config_.acoustid && !config_.acoustid_key.empty() && !parts_.fpcalc.empty())
    identifier = make_acoustid_identifier(std::make_shared<AcoustId>(sound_http_, config_.acoustid_key), parts_.fpcalc);
  tagger_ = std::make_unique<Tagger>(config_, store_, provider_, identifier, parts_.hooks);
  tagger_->set_covers(covers_);
}

void TaggerService::write_status(const Tagger::Pass& pass) {
  int matched = 0, covers = 0, embedded = 0;
  for (const auto& [path, s] : store_.all()) {
    matched += s.lookup.status == Status::Ok ? 1 : 0;
    const CoverState cs = cover_state_from_name(s.cover);
    covers += cs == CoverState::Stored || cs == CoverState::Embedded || cs == CoverState::Unsupported ? 1 : 0;
    embedded += cs == CoverState::Embedded ? 1 : 0;
  }
  Json j = Json::object();
  j.set("pid", static_cast<std::int64_t>(DH_GETPID()));
  j.set("version", user_agent());
  j.set("started", started_);
  j.set("updated", unix_now());
  j.set("enabled", config_.enabled);
  j.set("folders", static_cast<std::int64_t>(config_.folders.size()));
  j.set("network", network_built());
  j.set("acoustid", config_.acoustid && !config_.acoustid_key.empty());
  j.set("fpcalc", !parts_.fpcalc.empty());
  j.set("seen", pass.seen);
  j.set("waiting", pass.waiting);
  j.set("stored", static_cast<std::int64_t>(store_.all().size()));
  j.set("matched", matched);
  j.set("covers_on", config_.covers);
  j.set("embed_covers", config_.covers && config_.embed_covers);
  j.set("covers", covers);
  j.set("embedded", embedded);
  std::string err;
  {
    std::lock_guard<std::mutex> lock(status_m_);
    j.set("port", port_);
    j.set("last_error", last_error_);
    status_ = j;
  }
  write_private_file(dir_ + "/status.json", j.dump(), &err);
}

Tagger::Pass TaggerService::tick(int max_files, const std::atomic<bool>* cancel) {
  std::lock_guard<std::mutex> lock(m_);
  reload();
  const Tagger::Pass pass = tagger_->run_once(max_files, cancel);
  if (pass.looked_up > 0 || pass.covers > 0) {
    std::string err;
    if (!store_.save(&err)) {
      std::lock_guard<std::mutex> l(status_m_);
      last_error_ = err;
    }
  }
  write_status(pass);
  return pass;
}

int TaggerService::scan_interval_seconds() {
  std::lock_guard<std::mutex> lock(m_);
  return config_.scan_interval_seconds;
}

void TaggerService::set_port(int port) {
  {
    std::lock_guard<std::mutex> lock(status_m_);
    port_ = port;
  }
  std::lock_guard<std::mutex> lock(m_);
  write_status({});
}

Json TaggerService::status() {
  std::lock_guard<std::mutex> lock(status_m_);
  return status_;
}

std::string TaggerService::last_error() {
  std::lock_guard<std::mutex> lock(status_m_);
  return last_error_;
}

bool TaggerService::add_routes(api::ApiServer& server, std::string* error) {
  const bool a = server.add_route("GET", "/v1/tagger/status", "read", [this](const Request&) { return Response::ok(status()); }, error);
  const bool b = server.add_route("GET", "/v1/tagger/results", "read", [this](const Request& rq) {
    std::lock_guard<std::mutex> lock(m_);
    Json list = Json::array();
    if (const auto p = rq.query.find("path"); p != rq.query.end()) {
      if (const StoredLookup* s = store_.find(p->second)) list.push_back(stored_to_json(*s));
    } else {
      std::int64_t since = 0, limit = 200;
      if (const auto q = rq.query.find("since"); q != rq.query.end()) since = std::atoll(q->second.c_str());
      if (const auto q = rq.query.find("limit"); q != rq.query.end()) limit = std::clamp<std::int64_t>(std::atoll(q->second.c_str()), 1, 1000);
      std::vector<const StoredLookup*> newest;
      for (const auto& [path, s] : store_.all())
        if (s.looked_up >= since) newest.push_back(&s);
      std::stable_sort(newest.begin(), newest.end(), [](const StoredLookup* x, const StoredLookup* y) { return x->looked_up > y->looked_up; });
      if (static_cast<std::int64_t>(newest.size()) > limit) newest.resize(static_cast<std::size_t>(limit));
      for (const StoredLookup* s : newest) list.push_back(stored_to_json(*s));
    }
    Json j = Json::object();
    j.set("results", std::move(list));
    return Response::ok(std::move(j));
  }, error);
  const bool c = server.add_route("POST", "/v1/tagger/lookup", "control", [this](const Request& rq) {
    const std::string path = rq.body["path"].as_string();
    if (path.empty()) return Response::error(400, "path is required");
    std::lock_guard<std::mutex> lock(m_);
    reload();
    if (!config_.enabled) return Response::error(403, "the tagger is off: turn automatic fill on in DeckHand's settings first");
    const StoredLookup s = tagger_->lookup_file(path);
    if (s.lookup.status == Status::Skipped && s.size == 0) return Response::error(404, "not an audio file: " + path);
    std::string err;
    if (!store_.save(&err)) {
      std::lock_guard<std::mutex> l(status_m_);
      last_error_ = err;
    }
    return Response::ok(stored_to_json(s));
  }, error);
  return a && b && c;
}

}  // namespace deckhand::metadata
