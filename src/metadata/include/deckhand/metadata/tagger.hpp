#pragma once
// The background tagger (docs/TAGGER.md): looks up the audio files of the watched folders while DeckHand is closed.
//
// It never opens the library. It keeps what it found in its own file (ResultStore, <data>/tagger/results.json); DeckHand reads that
// file when it adds those tracks and applies the answers through its own edit history, so nothing has to be asked twice. Its
// settings (TaggerConfig, <data>/tagger/config.json) are written by DeckHand from the same opt-ins that gate the lookup in the
// application: with them off the tagger sends nothing.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "deckhand/api/json.hpp"
#include "deckhand/api/server.hpp"
#include "deckhand/metadata/cover.hpp"
#include "deckhand/metadata/metadata.hpp"

namespace deckhand::metadata {

// <data>/tagger: config.json, results.json, status.json, token, tokens.json.
std::string tagger_dir(const std::string& data_dir);
// Writes a file only its owner can read (mode 0600), through a temporary file and a rename.
bool write_private_file(const std::string& file, const std::string& text, std::string* error);
bool read_whole_file(const std::string& file, std::string& out);  // false when it cannot be read; at most 64 MB

struct TaggerConfig {
  bool enabled = false;              // off: nothing is looked up and nothing is sent
  std::vector<std::string> folders;  // watched directories, sub-folders included
  bool acoustid = false;             // name files without an artist or title by their sound
  std::string acoustid_key;
  double min_confidence = 0.80;
  int settle_seconds = 60;           // a file is left alone until it has not changed for this long (a recording still running)
  int scan_interval_seconds = 60;
  bool covers = true;                // fetch the front cover of a matched release into <data>/covers
  bool embed_covers = true;          // ... and write it into an MP3 that has no picture of its own

  api::Json to_json() const;
  static TaggerConfig from_json(const api::Json& j);
  bool operator==(const TaggerConfig& o) const;
};
bool load_tagger_config(const std::string& file, TaggerConfig& out, std::string* error = nullptr);  // a missing file is the default
bool save_tagger_config(const std::string& file, const TaggerConfig& c, std::string* error = nullptr);

// Copies DeckHand's own settings (the opt-ins and the watched folders) into the tagger's settings file, when they differ. The
// application and deckhandctl call it after any change. No file is created while everything is off.
bool sync_tagger_config(Library& lib, const std::string& data_dir, std::string* error = nullptr);

struct StoredLookup {
  std::string path;
  std::int64_t size = 0, mtime = 0;  // the file as it was when looked up (bytes, unix seconds)
  std::int64_t looked_up = 0;        // unix seconds
  std::string artist, title;         // what was asked
  Lookup lookup;
  std::string cover;                 // cover_state_name(): "" = not tried yet
  std::string cover_message;
  std::int64_t cover_tried = 0;      // unix seconds
};
api::Json lookup_to_json(const Lookup& l);
Lookup lookup_from_json(const api::Json& j);
api::Json stored_to_json(const StoredLookup& s);
StoredLookup stored_from_json(const api::Json& j);
Status status_from_name(const std::string& name);  // Status::Error for an unknown name

class ResultStore {
 public:
  explicit ResultStore(std::string file = {});  // "" = memory only
  bool load(std::string* error = nullptr);      // a missing file is an empty store
  bool save(std::string* error = nullptr) const;
  const StoredLookup* find(const std::string& path) const;
  void put(StoredLookup r);
  const std::map<std::string, StoredLookup>& all() const { return by_path_; }

 private:
  std::string file_;
  std::map<std::string, StoredLookup> by_path_;
};

struct FileInfo {
  std::string path;
  std::int64_t size = 0, mtime = 0;
};
// Audio files in dir and below, by extension; hidden files and directories are skipped (as the library's folder scan does).
std::vector<FileInfo> list_audio_files(const std::string& dir, const std::atomic<bool>* cancel = nullptr);
bool file_info(const std::string& path, FileInfo& out);

class Tagger {
 public:
  struct Hooks {
    std::function<std::vector<FileInfo>(const std::string& dir)> list;        // empty = list_audio_files
    std::function<bool(const std::string& path, TrackQuery& out)> read_tags;  // artist, title, album and length of a file
    std::function<std::int64_t()> now;                                        // unix seconds; empty = the system clock
  };
  struct Pass {
    int seen = 0;       // audio files in the watched folders
    int waiting = 0;    // changed too recently, or more than this pass took
    int looked_up = 0;
    int matched = 0;
    int covers = 0;     // matched files whose cover was dealt with in this pass
    int embedded = 0;   // ... of which written into the file
  };
  Tagger(TaggerConfig config, ResultStore& store, std::shared_ptr<Provider> provider, std::shared_ptr<Identifier> identifier, Hooks hooks);

  // Without one, or with TaggerConfig::covers off, no cover is fetched or written.
  void set_covers(std::shared_ptr<Covers> covers) { covers_ = std::move(covers); }

  // Looks up at most max_files files that are new, or changed since their stored lookup, then gives at most max_files matched
  // files their cover. Does nothing while the config is off.
  Pass run_once(int max_files, const std::atomic<bool>* cancel = nullptr);
  // Looks one file up now, wherever it is, and stores the answer. Status::Disabled while the config is off.
  StoredLookup lookup_file(const std::string& path, const std::atomic<bool>* cancel = nullptr);
  const TaggerConfig& config() const { return config_; }

 private:
  StoredLookup look(const FileInfo& f, const std::atomic<bool>* cancel);
  bool wants_cover(const StoredLookup& s, std::int64_t t) const;
  std::int64_t now() const;

  TaggerConfig config_;
  ResultStore& store_;
  std::shared_ptr<Provider> provider_;
  std::shared_ptr<Identifier> identifier_;
  std::shared_ptr<Covers> covers_;
  Hooks hooks_;
};

// The running tagger: settings, results, the lookups and the routes of its local API, on one folder (<data>/tagger). The program
// (tools/deckhand_tagger.cpp) adds the process around it: one instance per folder, signals, the server and the token.
class TaggerService {
 public:
  struct Parts {                          // tests inject these; the defaults are the real ones
    std::shared_ptr<Transport> transport;
    std::shared_ptr<Clock> clock;
    Tagger::Hooks hooks;
    std::string fpcalc;                   // "" = find_fpcalc()
    std::string covers_dir;               // "" = the folder "covers" beside dir (<data>/covers)
  };
  explicit TaggerService(std::string dir, Parts parts = {});

  // Reads the settings again when their file changed, looks up at most max_files files, and saves results and status.
  Tagger::Pass tick(int max_files, const std::atomic<bool>* cancel = nullptr);
  int scan_interval_seconds();
  // GET /v1/tagger/status and /v1/tagger/results need the scope "read"; POST /v1/tagger/lookup needs "control".
  bool add_routes(api::ApiServer& server, std::string* error = nullptr);
  void set_port(int port);                // shown in the status, so that other programs find the API
  api::Json status();                     // never waits for a running pass
  std::string last_error();

 private:
  void reload();
  void write_status(const Tagger::Pass& pass);

  std::string dir_;
  Parts parts_;
  std::mutex m_;                          // settings, results and the lookups: one user at a time
  TaggerConfig config_;
  ResultStore store_;
  std::shared_ptr<Provider> provider_;
  std::shared_ptr<RateLimitedClient> sound_http_;
  std::shared_ptr<Covers> covers_;
  std::unique_ptr<Tagger> tagger_;
  bool have_config_ = false;
  std::mutex status_m_;
  api::Json status_;
  std::string last_error_;
  std::int64_t started_ = 0;
  int port_ = 0;
};

}  // namespace deckhand::metadata
