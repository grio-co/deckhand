// The background tagger's core: its settings file, its results file and one pass over the watched folders. No library, no UI.
#include "deckhand/metadata/tagger.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "deckhand/core/utf8_path.hpp"
#include "deckhand/library/cloud.hpp"

namespace deckhand::metadata {

using api::Json;

namespace {

constexpr std::size_t kMaxFileBytes = 64u << 20;
constexpr std::int64_t kRetryErrorAfterSeconds = 3600;  // a lookup that failed (no network, service busy) is tried again after this

std::string slashes(std::string p) {
  for (char& c : p)
    if (c == '\\') c = '/';
  return p;
}

std::string u8(const std::filesystem::path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

std::int64_t unix_seconds(std::filesystem::file_time_type t) {
  // The file clock's epoch is not the system clock's everywhere: go through "now" on both.
  const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(t - std::filesystem::file_time_type::clock::now() +
                                                                                    std::chrono::system_clock::now());
  return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

Json strings(const std::vector<std::string>& v) {
  Json a = Json::array();
  for (const std::string& s : v) a.push_back(s);
  return a;
}

std::vector<std::string> strings(const Json& a) {
  std::vector<std::string> out;
  if (a.is_array())
    for (std::size_t i = 0; i < a.size(); ++i)
      if (a.at(i).is_string() && !a.at(i).as_string().empty()) out.push_back(a.at(i).as_string());
  return out;
}

}  // namespace

std::string tagger_dir(const std::string& data_dir) { return slashes(data_dir) + "/tagger"; }

bool read_whole_file(const std::string& file, std::string& out) {
  out.clear();
  std::ifstream in(utf8_path(file), std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return out.size() <= kMaxFileBytes;
}

bool write_private_file(const std::string& file, const std::string& text, std::string* error) {
  const auto fail = [&](const std::string& why) {
    if (error) *error = why + ": " + file;
    return false;
  };
  const std::filesystem::path target = utf8_path(file);
  std::filesystem::path tmp = target;
  tmp += ".tmp";
  std::error_code ec;
  std::filesystem::create_directories(target.parent_path(), ec);
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return fail("cannot write");
    // Narrow the permissions before the content goes in.
    std::filesystem::permissions(tmp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) return fail("cannot write");
  }
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return fail("cannot replace");
  }
  return true;
}

// ---- settings --------------------------------------------------------------------------------------------------------------

Json TaggerConfig::to_json() const {
  Json j = Json::object();
  j.set("enabled", enabled);
  j.set("folders", strings(folders));
  j.set("acoustid", acoustid);
  j.set("acoustid_key", acoustid_key);
  j.set("min_confidence", min_confidence);
  j.set("settle_seconds", settle_seconds);
  j.set("scan_interval_seconds", scan_interval_seconds);
  j.set("covers", covers);
  j.set("embed_covers", embed_covers);
  return j;
}

TaggerConfig TaggerConfig::from_json(const Json& j) {
  TaggerConfig c;
  if (!j.is_object()) return c;
  c.enabled = j["enabled"].as_bool(false);
  c.folders = strings(j["folders"]);
  c.acoustid = j["acoustid"].as_bool(false);
  c.acoustid_key = j["acoustid_key"].as_string();
  c.min_confidence = std::clamp(j["min_confidence"].as_double(c.min_confidence), 0.5, 1.0);
  c.settle_seconds = static_cast<int>(std::clamp<std::int64_t>(j["settle_seconds"].as_int(c.settle_seconds), 5, 3600));
  // Never tighter than every 30 s: a folder watch that polls faster only burns the disk.
  c.scan_interval_seconds = static_cast<int>(std::clamp<std::int64_t>(j["scan_interval_seconds"].as_int(c.scan_interval_seconds), 30, 3600));
  c.covers = j["covers"].as_bool(true);
  c.embed_covers = j["embed_covers"].as_bool(true);
  return c;
}

bool TaggerConfig::operator==(const TaggerConfig& o) const {
  return enabled == o.enabled && folders == o.folders && acoustid == o.acoustid && acoustid_key == o.acoustid_key &&
         min_confidence == o.min_confidence && settle_seconds == o.settle_seconds && scan_interval_seconds == o.scan_interval_seconds &&
         covers == o.covers && embed_covers == o.embed_covers;
}

bool load_tagger_config(const std::string& file, TaggerConfig& out, std::string* error) {
  out = TaggerConfig();
  std::string text;
  if (!read_whole_file(file, text)) return true;  // not written yet: off
  Json j;
  std::string perr;
  if (!Json::try_parse(text, &j, &perr) || !j.is_object()) {
    if (error) *error = "unreadable settings file " + file + ": " + perr;
    return false;
  }
  out = TaggerConfig::from_json(j);
  return true;
}

bool save_tagger_config(const std::string& file, const TaggerConfig& c, std::string* error) {
  return write_private_file(file, c.to_json().dump(), error);
}

bool sync_tagger_config(Library& lib, const std::string& data_dir, std::string* error) {
  const std::string file = tagger_dir(data_dir) + "/config.json";
  TaggerConfig c;
  load_tagger_config(file, c);  // an unreadable file is replaced; the timing values of a readable one are kept
  const TaggerConfig before = c;
  c.enabled = auto_enabled(lib);
  c.folders = lib.watch_folders();
  c.acoustid = lib.setting(kSettingAcoustId, "0") == "1";
  c.acoustid_key = lib.setting(kSettingAcoustIdKey);
  c.covers = covers_enabled(lib);
  c.embed_covers = covers_embed(lib);
  std::error_code ec;
  const bool exists = std::filesystem::exists(utf8_path(file), ec);
  if (exists && c == before) return true;
  if (!exists && !c.enabled) return true;
  return save_tagger_config(file, c, error);
}

// ---- results ---------------------------------------------------------------------------------------------------------------

Status status_from_name(const std::string& name) {
  for (Status s : {Status::Ok, Status::Disabled, Status::Skipped, Status::NoMatch, Status::LowConfidence, Status::Error, Status::Cancelled})
    if (name == status_name(s)) return s;
  return Status::Error;
}

Json lookup_to_json(const Lookup& l) {
  Json j = Json::object();
  j.set("status", status_name(l.status));
  j.set("message", l.message);
  j.set("confidence", l.confidence);
  j.set("matched", l.matched);
  j.set("provider", l.provider);
  j.set("identified", l.identified);
  j.set("partial", l.partial);
  if (l.status == Status::Ok) {
    const Candidate& c = l.best;
    Json b = Json::object();
    b.set("recording_id", c.recording_id);
    b.set("release_id", c.release_id);
    b.set("title", c.title);
    b.set("artist", c.artist);
    b.set("album", c.album);
    b.set("label", c.label);
    b.set("isrc", c.isrc);
    b.set("status", c.status);
    b.set("primary_type", c.primary_type);
    b.set("year", c.year);
    b.set("track_number", c.track_number);
    b.set("duration_ms", c.duration_ms);
    b.set("genres", strings(c.genres));
    b.set("source_url", c.source_url);
    j.set("best", std::move(b));
  }
  return j;
}

Lookup lookup_from_json(const Json& j) {
  Lookup l;
  l.status = status_from_name(j["status"].as_string());
  l.message = j["message"].as_string();
  l.confidence = std::clamp(j["confidence"].as_double(), 0.0, 1.0);
  l.matched = j["matched"].as_string();
  l.provider = j["provider"].as_string();
  l.identified = j["identified"].as_bool(false);
  l.partial = j["partial"].as_bool(false);
  const Json& b = j["best"];
  if (l.status == Status::Ok && !b.is_object()) l.status = Status::Error;  // an answer without its content is no answer
  if (b.is_object()) {
    Candidate& c = l.best;
    c.recording_id = b["recording_id"].as_string();
    c.release_id = b["release_id"].as_string();
    c.title = b["title"].as_string();
    c.artist = b["artist"].as_string();
    c.album = b["album"].as_string();
    c.label = b["label"].as_string();
    c.isrc = b["isrc"].as_string();
    c.status = b["status"].as_string();
    c.primary_type = b["primary_type"].as_string();
    c.year = static_cast<int>(b["year"].as_int());
    c.track_number = static_cast<int>(b["track_number"].as_int());
    c.duration_ms = b["duration_ms"].as_int();
    c.genres = strings(b["genres"]);
    c.source_url = b["source_url"].as_string();
  }
  return l;
}

Json stored_to_json(const StoredLookup& s) {
  Json j = Json::object();
  j.set("path", s.path);
  j.set("size", s.size);
  j.set("mtime", s.mtime);
  j.set("looked_up", s.looked_up);
  j.set("artist", s.artist);
  j.set("title", s.title);
  j.set("lookup", lookup_to_json(s.lookup));
  if (!s.cover.empty()) {
    j.set("cover", s.cover);
    j.set("cover_message", s.cover_message);
    j.set("cover_tried", s.cover_tried);
  }
  return j;
}

StoredLookup stored_from_json(const Json& j) {
  StoredLookup s;
  s.path = j["path"].as_string();
  s.size = j["size"].as_int();
  s.mtime = j["mtime"].as_int();
  s.looked_up = j["looked_up"].as_int();
  s.artist = j["artist"].as_string();
  s.title = j["title"].as_string();
  s.lookup = lookup_from_json(j["lookup"]);
  s.cover = cover_state_name(cover_state_from_name(j["cover"].as_string()));
  s.cover_message = j["cover_message"].as_string();
  s.cover_tried = j["cover_tried"].as_int();
  return s;
}

ResultStore::ResultStore(std::string file) : file_(std::move(file)) {}

bool ResultStore::load(std::string* error) {
  by_path_.clear();
  if (file_.empty()) return true;
  std::string text;
  if (!read_whole_file(file_, text)) {
    std::error_code ec;
    if (!std::filesystem::exists(utf8_path(file_), ec)) return true;
    if (error) *error = "cannot read " + file_;
    return false;
  }
  Json j;
  std::string perr;
  api::JsonLimits limits;
  limits.max_bytes = kMaxFileBytes;
  if (!Json::try_parse(text, &j, &perr, limits) || !j.is_object()) {
    if (error) *error = "unreadable results file " + file_ + ": " + perr;
    return false;
  }
  const Json& list = j["results"];
  if (list.is_array())
    for (std::size_t i = 0; i < list.size(); ++i) {
      StoredLookup s = stored_from_json(list.at(i));
      if (!s.path.empty()) by_path_[s.path] = std::move(s);
    }
  return true;
}

bool ResultStore::save(std::string* error) const {
  if (file_.empty()) return true;
  Json list = Json::array();
  for (const auto& [path, s] : by_path_) list.push_back(stored_to_json(s));
  Json j = Json::object();
  j.set("version", 1);
  j.set("results", std::move(list));
  return write_private_file(file_, j.dump(), error);
}

const StoredLookup* ResultStore::find(const std::string& path) const {
  const auto it = by_path_.find(slashes(path));
  return it == by_path_.end() ? nullptr : &it->second;
}

void ResultStore::put(StoredLookup r) {
  r.path = slashes(r.path);
  if (r.path.empty()) return;
  const std::string key = r.path;
  by_path_[key] = std::move(r);
}

// ---- files -----------------------------------------------------------------------------------------------------------------

bool file_info(const std::string& path, FileInfo& out) {
  std::error_code ec;
  const std::filesystem::path p = utf8_path(path);
  if (!std::filesystem::is_regular_file(p, ec)) return false;
  out.path = slashes(path);
  out.size = static_cast<std::int64_t>(std::filesystem::file_size(p, ec));
  if (ec) return false;
  const auto t = std::filesystem::last_write_time(p, ec);
  if (ec) return false;
  out.mtime = unix_seconds(t);
  return true;
}

std::vector<FileInfo> list_audio_files(const std::string& dir, const std::atomic<bool>* cancel) {
  std::vector<FileInfo> out;
  std::error_code ec;
  std::filesystem::recursive_directory_iterator it(utf8_path(dir), std::filesystem::directory_options::skip_permission_denied, ec), end;
  while (!ec && it != end) {
    if (cancel && cancel->load()) break;
    std::error_code e2;
    const std::string name = u8(it->path().filename());
    if (!name.empty() && name[0] == '.') {
      if (it->is_directory(e2)) it.disable_recursion_pending();
    } else if (it->is_regular_file(e2) && Library::audio_file_name(name)) {
      FileInfo f;
      if (!cloud_only(u8(it->path())) && file_info(u8(it->path()), f)) out.push_back(std::move(f));  // reading it would download it
    }
    it.increment(ec);
  }
  std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.path < b.path; });
  return out;
}

// ---- one pass --------------------------------------------------------------------------------------------------------------

Tagger::Tagger(TaggerConfig config, ResultStore& store, std::shared_ptr<Provider> provider, std::shared_ptr<Identifier> identifier, Hooks hooks)
    : config_(std::move(config)), store_(store), provider_(std::move(provider)), identifier_(std::move(identifier)), hooks_(std::move(hooks)) {}

std::int64_t Tagger::now() const {
  if (hooks_.now) return hooks_.now();
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

StoredLookup Tagger::look(const FileInfo& f, const std::atomic<bool>* cancel) {
  StoredLookup s;
  s.path = f.path;
  s.size = f.size;
  s.mtime = f.mtime;
  s.looked_up = now();
  TrackQuery q;
  if (hooks_.read_tags) hooks_.read_tags(f.path, q);
  FillOptions o;
  o.match.min_confidence = config_.min_confidence;
  double sound = 1.0;
  bool identified = false;
  if ((q.artist.empty() || q.title.empty()) && identifier_ && config_.acoustid) {
    TrackQuery heard;
    std::string err;
    if (identifier_->identify(f.path, heard, sound, &err, cancel)) {
      q.artist = heard.artist;
      q.title = heard.title;
      if (q.duration_ms <= 0) q.duration_ms = heard.duration_ms;
      identified = true;
    } else {
      s.lookup.status = cancel && cancel->load() ? Status::Cancelled : err.empty() ? Status::NoMatch : Status::Error;
      s.lookup.message = err.empty() ? "the sound of this file is not known" : err;
      return s;
    }
  }
  s.artist = q.artist;
  s.title = q.title;
  s.lookup = lookup(*provider_, q, o, cancel);
  s.lookup.identified = identified;
  if (identified) s.lookup.confidence = std::min(s.lookup.confidence, sound);
  // Half an answer (the service was busy for the second request) is not kept as the answer: it would never be completed.
  // As a failure it is tried again later, like any other.
  if (s.lookup.status == Status::Ok && s.lookup.partial) s.lookup.status = cancel && cancel->load() ? Status::Cancelled : Status::Error;
  return s;
}

// A matched file that is still the one looked up, and whose cover is not settled: never tried, failed a while ago, or kept in
// the store only while embedding has since been switched on.
bool Tagger::wants_cover(const StoredLookup& s, std::int64_t t) const {
  if (s.lookup.status != Status::Ok || s.lookup.best.release_id.empty()) return false;
  switch (cover_state_from_name(s.cover)) {
    case CoverState::Unknown: return true;
    case CoverState::Failed: return t - s.cover_tried >= kRetryErrorAfterSeconds;
    case CoverState::Stored: return config_.embed_covers && is_mp3_name(s.path);
    default: return false;
  }
}

Tagger::Pass Tagger::run_once(int max_files, const std::atomic<bool>* cancel) {
  Pass pass;
  if (!config_.enabled || !provider_) return pass;
  const std::int64_t t = now();
  std::vector<FileInfo> all;
  for (const std::string& dir : config_.folders) {
    const std::vector<FileInfo> files = hooks_.list ? hooks_.list(dir) : list_audio_files(dir, cancel);
    all.insert(all.end(), files.begin(), files.end());
    for (const FileInfo& f : files) {
      if (cancel && cancel->load()) return pass;
      ++pass.seen;
      if (const StoredLookup* have = store_.find(f.path); have && have->size == f.size && have->mtime == f.mtime) {
        const bool failed = have->lookup.status == Status::Error;
        if (!failed || t - have->looked_up < kRetryErrorAfterSeconds) continue;
      }
      // Still being written (a recording, a download, a copy): wait until it has been quiet for a while.
      if (t - f.mtime < config_.settle_seconds || pass.looked_up >= max_files) {
        ++pass.waiting;
        continue;
      }
      StoredLookup s = look(f, cancel);
      if (s.lookup.status == Status::Cancelled) return pass;
      ++pass.looked_up;
      pass.matched += s.lookup.status == Status::Ok ? 1 : 0;
      store_.put(std::move(s));
    }
  }
  if (!covers_ || !config_.covers) return pass;
  for (const FileInfo& f : all) {
    if (pass.covers >= max_files || (cancel && cancel->load())) break;
    const StoredLookup* have = store_.find(f.path);
    if (!have || have->size != f.size || have->mtime != f.mtime || !wants_cover(*have, t)) continue;
    StoredLookup s = *have;
    const Covers::Outcome o = covers_->cover(f.path, s.lookup.best.release_id, config_.embed_covers, cancel);
    if (cancel && cancel->load()) break;
    s.cover = cover_state_name(o.state);
    s.cover_message = o.message;
    s.cover_tried = t;
    if (o.state == CoverState::Embedded) {
      // The file is now larger and newer: it is still the file this answer is for.
      FileInfo now_is;
      if (file_info(f.path, now_is)) {
        s.size = now_is.size;
        s.mtime = now_is.mtime;
      }
      ++pass.embedded;
    }
    ++pass.covers;
    store_.put(std::move(s));
  }
  return pass;
}

StoredLookup Tagger::lookup_file(const std::string& path, const std::atomic<bool>* cancel) {
  StoredLookup s;
  s.path = slashes(path);
  s.looked_up = now();
  if (!config_.enabled || !provider_) {
    s.lookup.status = Status::Disabled;
    s.lookup.message = "the tagger is off";
    return s;
  }
  FileInfo f;
  if (!file_info(path, f) || !Library::audio_file_name(f.path)) {
    s.lookup.status = Status::Skipped;
    s.lookup.message = "not an audio file";
    return s;
  }
  s = look(f, cancel);
  if (s.lookup.status != Status::Cancelled) store_.put(s);
  return s;
}

}  // namespace deckhand::metadata
