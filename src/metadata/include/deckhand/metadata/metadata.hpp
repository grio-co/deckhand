#pragma once
// Opt-in metadata fill from an open music database (MusicBrainz).
//
// Off by default. Nothing leaves the machine unless the setting kSettingEnabled is "1" and the user selected tracks to look up. What
// is sent for each track: its artist and title, in the query string of one HTTPS request (and the id of the chosen release in a
// second one). Album and duration stay on this machine and are used to pick between the answers. File paths and the library
// are never sent. Nothing is written to the library until the caller passes accepted proposals to Service::apply().
//
// The database holds no musical key: key stays with local analysis.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "deckhand/library/library.hpp"

namespace deckhand::metadata {

constexpr const char* kSettingEnabled = "metadata.musicbrainz.enabled";  // "1" = lookups allowed; anything else = off (the default)
constexpr const char* kSource = "metadata";                               // journal source of the edits apply() makes
constexpr const char* kBaseUrl = "https://musicbrainz.org/ws/2/";
// Automatic fill (docs/METADATA.md, "Automatic fill"): a second opt-in on top of kSettingEnabled. With both on, tracks that a watched
// folder brings in are looked up by themselves and matches of at least kAutoApplyConfidence fill their empty fields.
constexpr const char* kSettingAuto = "metadata.auto";                     // "1" = on; anything else = off (the default)
constexpr double kAutoApplyConfidence = 0.90;
// ... unless the track already names an album and the matched release is another one (below this similarity): year, genre and
// label would then be those of a different release, so the match waits for review instead.
constexpr double kAutoApplySameAlbum = 0.85;
// Identifying by sound (AcoustID): a third opt-in, for tracks without an artist or a title. Sends an audio fingerprint, never audio.
constexpr const char* kSettingAcoustId = "metadata.acoustid.enabled";     // "1" = on; anything else = off (the default)
constexpr const char* kSettingAcoustIdKey = "metadata.acoustid.key";      // the application key acoustid.org issued to the user
constexpr const char* kAcoustIdUrl = "https://api.acoustid.org/v2/lookup";

// True when this build can make requests (DECKHAND_WITH_METADATA and a TLS library); false in the stub build.
bool network_built();
// Exactly "DeckHand/<version>": no URL, no contact details.
std::string user_agent();
bool enabled(Library& lib);
void set_enabled(Library& lib, bool on);
bool auto_enabled(Library& lib);       // kSettingAuto and kSettingEnabled
void set_auto_enabled(Library& lib, bool on);
bool acoustid_enabled(Library& lib);   // kSettingAcoustId, kSettingEnabled and a key

// ---- text normalisation and similarity (normalize.cpp) ---------------------------------------------------------------
struct Normalized {
  std::string base;               // lower case, no diacritics or punctuation, no "the", no feat./remaster suffixes
  std::set<std::string> variant;  // remix / edit / live / dub ... qualifiers that make a different recording
};
Normalized normalize_title(const std::string& title);
// Artist names: "&", "and", "feat." and "," split the credit into a sorted token set; "the" is dropped.
std::string normalize_artist(const std::string& artist);
double title_similarity(const std::string& a, const std::string& b);   // 0..1; differing variants cost 25 %
double artist_similarity(const std::string& a, const std::string& b);  // 0..1
std::string percent_encode(const std::string& s);

// ---- transport and clock (injected in tests) -----------------------------------------------------------------------------
struct HttpRequest {
  std::string url;  // https only
  std::string user_agent;
  // For requests other than a plain GET (the AI services): the method, extra header lines and the body. A request with a
  // body or extra headers is never redirected, so what it carries (an API key) goes to the named host only.
  std::string method = "GET";
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int timeout_ms = 15000;
  std::size_t max_bytes = 2u << 20;  // response size cap
  // A redirect is followed to the same host only, unless the other host is one of these or a sub-domain of one (cover
  // pictures are served from archive.org's download servers). Only for a plain GET, which carries nothing but its URL.
  std::vector<std::string> redirect_hosts;
};
struct HttpResponse {
  int status = 0;            // 0 = no response (see error)
  std::string body;
  std::string retry_after;   // header value, seconds
  std::string error;         // transport-level failure text
};
class Transport {
 public:
  virtual ~Transport() = default;
  virtual HttpResponse get(const HttpRequest& r) = 0;
};
// HTTPS GET over OpenSSL: certificates and host name are verified against the system trust store, at most 3 redirects (https, same
// host), response capped. Returns a transport that always fails with "not built" in the stub build.
std::shared_ptr<Transport> make_https_transport(const std::string& ca_file = {});

class Clock {
 public:
  virtual ~Clock() = default;
  virtual std::int64_t now_ms() = 0;  // monotonic
  virtual void sleep_ms(std::int64_t ms) = 0;
};
std::shared_ptr<Clock> system_clock();

// ---- rate-limited client -------------------------------------------------------------------------------------------------
struct RatePolicy {
  std::int64_t min_interval_ms = 1000;  // one request per second
  int max_retries = 3;                  // after a 503 or 429
  std::int64_t backoff_base_ms = 2000;  // doubles per retry, or Retry-After when longer
  std::int64_t backoff_cap_ms = 30000;
};
class RateLimitedClient {
 public:
  RateLimitedClient(std::shared_ptr<Transport> t, std::shared_ptr<Clock> c, std::string user_agent, RatePolicy p = {});
  HttpResponse get(const std::string& url, const std::atomic<bool>* cancel = nullptr);
  int requests_made() const { return requests_; }
  void set_redirect_hosts(std::vector<std::string> hosts) { redirect_hosts_ = std::move(hosts); }  // HttpRequest::redirect_hosts of every request

 private:
  std::shared_ptr<Transport> t_;
  std::shared_ptr<Clock> c_;
  std::string ua_;
  RatePolicy p_;
  std::int64_t last_start_ = 0;
  bool started_ = false;
  int requests_ = 0;
  std::vector<std::string> redirect_hosts_;
};

// ---- provider --------------------------------------------------------------------------------------------------------------
// The only data about a track that a provider may be given.
struct TrackQuery {
  std::string artist, title;
  std::string album;             // used locally to choose a release; never sent
  std::int64_t duration_ms = 0;  // used locally; never sent
};
// One recording on one release.
struct Candidate {
  std::string recording_id, release_id;
  std::string title, artist, album, label, isrc;
  std::string status;                      // Official, Promotion, Bootleg ...
  std::string primary_type;                // Album, Single, EP ...
  std::set<std::string> secondary_types;   // Compilation, Live, Remix ...
  int year = 0, track_number = 0;
  std::int64_t duration_ms = 0;
  std::vector<std::string> genres;         // most voted first
  std::string source_url;                  // page of the recording on the database
};
struct SearchResult {
  bool ok = false;
  std::string error;
  std::vector<Candidate> candidates;  // one per (recording, release); a recording without releases yields one with no album
};

class Provider {
 public:
  virtual ~Provider() = default;
  virtual std::string name() const = 0;
  virtual SearchResult search(const TrackQuery& q, const std::atomic<bool>* cancel) = 0;
  // Fills album-level detail (label, genres, track number, year) of one candidate. False on failure; the candidate is kept as it was.
  virtual bool detail(Candidate& c, const std::atomic<bool>* cancel, std::string* error) = 0;
};

class MusicBrainz : public Provider {
 public:
  MusicBrainz(std::shared_ptr<RateLimitedClient> http, std::string base_url = kBaseUrl, int limit = 10);
  std::string name() const override { return "MusicBrainz"; }
  SearchResult search(const TrackQuery& q, const std::atomic<bool>* cancel) override;
  bool detail(Candidate& c, const std::atomic<bool>* cancel, std::string* error) override;
  // Pure parts, exposed for tests.
  std::string search_url(const TrackQuery& q) const;
  std::string release_url(const std::string& release_id) const;
  static SearchResult parse_search(const std::string& json);
  static bool parse_release(const std::string& json, Candidate& c, std::string* error);

 private:
  std::shared_ptr<RateLimitedClient> http_;
  std::string base_;
  int limit_;
};

// ---- matching --------------------------------------------------------------------------------------------------------------
struct MatchOptions {
  double min_confidence = 0.80;
  std::int64_t duration_tolerance_ms = 5000;  // a candidate further off is a different version and is dropped (unless duration is unknown)
  double min_title = 0.85, min_artist = 0.70;
};
struct Scored {
  Candidate c;
  double confidence = 0;  // 0..1
  double rank = 0;        // confidence minus penalties for compilations, live and unofficial releases
  double title = 0, artist = 0, duration = 0, album = 0;
};
// Every candidate that passes the gates, best first.
std::vector<Scored> score_candidates(const TrackQuery& q, const std::vector<Candidate>& c, const MatchOptions& o);

// ---- identifying by sound (acoustid.cpp) ------------------------------------------------------------------------------------
// What the fpcalc helper (Chromaprint's command-line tool, a separate program that DeckHand runs and does not link) says about a file.
struct Fingerprint {
  std::string text;    // the compressed fingerprint, as fpcalc prints it
  int duration_s = 0;  // whole seconds
};
// The helper to run: the environment variable DECKHAND_FPCALC, else `fpcalc` on PATH, in /opt/homebrew/bin or in /usr/local/bin. "" = none.
std::string find_fpcalc();
bool parse_fpcalc(const std::string& json, Fingerprint& out, std::string* error);
// Runs `fpcalc -json <path>` (60 s limit). False with *error when there is no helper, it failed, or this platform cannot run one.
bool fingerprint_file(const std::string& fpcalc, const std::string& path, Fingerprint& out, std::string* error);

struct AcoustIdMatch {
  double score = 0;  // 0..1, how well the fingerprint matched
  std::string recording_id, title, artist;
  std::int64_t duration_ms = 0;
};
class AcoustId {
 public:
  AcoustId(std::shared_ptr<RateLimitedClient> http, std::string client_key, std::string base_url = kAcoustIdUrl);
  // Best match first. False with *error on a transport or service error; true with no matches when the sound is unknown.
  bool identify(const Fingerprint& f, std::vector<AcoustIdMatch>& out, std::string* error, const std::atomic<bool>* cancel = nullptr);
  // Pure parts, exposed for tests.
  std::string lookup_url(const Fingerprint& f) const;
  static bool parse(const std::string& json, std::vector<AcoustIdMatch>& out, std::string* error);

 private:
  std::shared_ptr<RateLimitedClient> http_;
  std::string key_, base_;
};

// Names a file that has no usable artist or title. Service asks one only for such tracks.
class Identifier {
 public:
  virtual ~Identifier() = default;
  // True with artist, title and duration of `out` set and `score` 0..1; false with *error ("" = simply not known).
  virtual bool identify(const std::string& path, TrackQuery& out, double& score, std::string* error, const std::atomic<bool>* cancel) = 0;
};
// fpcalc + AcoustID. Matches below `min_score` are not used.
std::shared_ptr<Identifier> make_acoustid_identifier(std::shared_ptr<AcoustId> service, std::string fpcalc, double min_score = 0.85);

// ---- proposals -------------------------------------------------------------------------------------------------------------
struct Proposal {
  std::int64_t track_id = 0;
  std::string field;     // album, year, genre, title, artist (applicable); label, isrc, track_number (information only)
  std::string current;   // as stored ("" = empty)
  std::string proposed;
  double confidence = 0;
  std::string source_url;
  std::string provider;
  bool info_only = false;      // the library has no column for it: shown, never applied
  bool overwrites = false;     // current is not empty
  bool edited_by_hand = false; // the journal shows the user (or the API) set this field
  bool placeholder = false;    // current is only the file's name, put there because the file had no tag: replacing it is not an overwrite
};
enum class Status { Ok, Disabled, Skipped, NoMatch, LowConfidence, Error, Cancelled };
struct TrackProposals {
  std::int64_t track_id = 0;
  Status status = Status::Skipped;
  std::string message;
  double confidence = 0;
  std::string matched;  // "artist - title" the database holds
  std::string album;    // the release the proposals come from ("" = none matched)
  std::string release_id;  // ... and its id on the database, for the cover (cover.hpp)
  std::vector<Proposal> proposals;
};
struct FillOptions {
  MatchOptions match;
  bool overwrite_nonempty = false;  // also propose a change for a field that already has a value
  bool overwrite_edited = false;    // ... even one the user edited by hand
  std::set<std::string> fields = {"album", "year", "genre"};  // title and artist are only proposed when listed here
  bool lookup_release = true;       // second request for label, genre, track number and year
};
struct ApplyOptions {
  bool allow_overwrite = false;     // proposals with overwrites = true are skipped unless set
  bool overwrite_edited = false;
};
struct ApplyResult {
  int applied = 0, skipped = 0;
  std::int64_t batch_id = 0;                 // journal batch: Service::undo(batch_id) restores everything applied
  std::vector<std::string> skipped_reasons;  // "<track> <field>: why"
};

using ProgressFn = std::function<void(std::size_t done, std::size_t total)>;

// One lookup without a library: search, score, and (o.lookup_release) the release detail of the best candidate. `best` is set when
// status is Ok. This is the whole network part of Service::propose(); the background tagger (tagger.hpp) calls it directly.
struct Lookup {
  Status status = Status::Skipped;
  std::string message;
  double confidence = 0;
  std::string matched;      // "artist - title" the database holds
  Candidate best;
  std::string provider;     // Provider::name()
  bool identified = false;  // artist and title came from the sound (Identifier), not from the file's tags
  bool partial = false;     // the release detail could not be fetched: album and year are there, genre and label are not
};
Lookup lookup(Provider& provider, const TrackQuery& q, const FillOptions& o, const std::atomic<bool>* cancel = nullptr);

class Service {
 public:
  // Default transport and clock are the real ones; tests inject fakes. The provider is built on them (MusicBrainz).
  explicit Service(Library& lib, std::shared_ptr<Transport> t = nullptr, std::shared_ptr<Clock> c = nullptr, RatePolicy rate = {});
  Service(Library& lib, std::shared_ptr<Provider> provider);
  // Tracks without an artist or a title are skipped unless an identifier is set; with one they are named from their sound first.
  void set_identifier(std::shared_ptr<Identifier> id) { identifier_ = std::move(id); }

  bool enabled() const;
  // Looks the tracks up (one request per second) and returns proposals; changes nothing. Disabled when the opt-in setting is not "1".
  std::vector<TrackProposals> propose(const std::vector<std::int64_t>& track_ids, const FillOptions& o = {},
                                      const ProgressFn& progress = {}, const std::atomic<bool>* cancel = nullptr);
  // The proposals a lookup made earlier (by the background tagger) gives for a track, without any request. Not gated by enabled():
  // nothing is sent. The same rules as propose() decide which fields are proposed.
  TrackProposals propose_from(std::int64_t track_id, const Lookup& known, const FillOptions& o = {});
  // Writes the accepted proposals through Library::edit_track under one journal batch.
  ApplyResult apply(const std::vector<Proposal>& accepted, const ApplyOptions& o = {});
  UndoResult undo(std::int64_t batch_id);

 private:
  void add_proposals(const TrackRow& row, const Lookup& l, const FillOptions& o, TrackProposals& tp);
  Library& lib_;
  std::shared_ptr<Provider> provider_;
  std::shared_ptr<Identifier> identifier_;
};

const char* status_name(Status s);

}  // namespace deckhand::metadata
