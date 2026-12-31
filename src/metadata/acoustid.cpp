// Identifying a file by its sound: the fpcalc helper makes a fingerprint, the AcoustID web service names the recording.
//
// fpcalc is Chromaprint's command-line tool. DeckHand runs it as a separate program when it is installed and never links the
// library, so nothing of it is part of DeckHand (see THIRD-PARTY-NOTICES.md). What is sent to acoustid.org: the fingerprint, the
// length in whole seconds and the user's own application key. Never audio, file names or paths.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>

#include "deckhand/api/json.hpp"
#include "deckhand/metadata/metadata.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_IPHONE)
#define DH_CAN_RUN_FPCALC 0
#else
#define DH_CAN_RUN_FPCALC 1
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace deckhand::metadata {

using api::Json;

std::string find_fpcalc() {
#if defined(_WIN32)
  const char sep = ';';
  const char* const name = "fpcalc.exe";
#else
  const char sep = ':';
  const char* const name = "fpcalc";
#endif
  const auto usable = [](const std::string& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::is_regular_file(std::filesystem::path(p), ec);
  };
  if (const char* given = std::getenv("DECKHAND_FPCALC"); given && *given) return usable(given) ? std::string(given) : std::string();
  std::vector<std::string> dirs;
  if (const char* path = std::getenv("PATH")) {
    const std::string all = path;
    for (std::size_t a = 0; a <= all.size();) {
      const std::size_t b = std::min(all.find(sep, a), all.size());
      if (b > a) dirs.push_back(all.substr(a, b - a));
      a = b + 1;
    }
  }
#if !defined(_WIN32)
  // A program started at login has a short PATH: also look where the usual package managers put it.
  dirs.push_back("/opt/homebrew/bin");
  dirs.push_back("/usr/local/bin");
#endif
  for (const std::string& d : dirs) {
    const std::string p = d + "/" + name;
    if (usable(p)) return p;
  }
  return {};
}

bool parse_fpcalc(const std::string& json, Fingerprint& out, std::string* error) {
  std::string perr;
  Json j;
  if (!Json::try_parse(json, &j, &perr) || !j.is_object()) {
    if (error) *error = "fpcalc did not answer in JSON";
    return false;
  }
  out.text = j["fingerprint"].as_string();
  out.duration_s = static_cast<int>(std::lround(j["duration"].as_double()));
  if (out.text.empty() || out.duration_s <= 0) {
    if (error) *error = "fpcalc gave no fingerprint";
    return false;
  }
  return true;
}

bool fingerprint_file(const std::string& fpcalc, const std::string& path, Fingerprint& out, std::string* error) {
  const auto fail = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (fpcalc.empty()) return fail("the fpcalc helper is not installed");
#if !DH_CAN_RUN_FPCALC
  (void)path;
  (void)out;
  return fail("this platform cannot run the fpcalc helper");
#else
  int fds[2];
  if (pipe(fds) != 0) return fail("pipe failed");
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addclose(&fa, fds[0]);
  // The path is one argument of its own: no shell reads it.
  const std::string flag = "-json";
  char* const argv[] = {const_cast<char*>(fpcalc.c_str()), const_cast<char*>(flag.c_str()), const_cast<char*>(path.c_str()), nullptr};
  pid_t pid = 0;
  const int rc = posix_spawn(&pid, fpcalc.c_str(), &fa, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(fds[1]);
  if (rc != 0) {
    close(fds[0]);
    return fail("cannot start the fpcalc helper");
  }
  fcntl(fds[0], F_SETFL, O_NONBLOCK);
  constexpr std::size_t kMaxOutput = 1u << 20;
  constexpr int kTimeoutMs = 60000;
  std::string text;
  const auto t0 = std::chrono::steady_clock::now();
  int status = 0;
  bool timed_out = false;
  for (;;) {
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0)
      if (text.size() < kMaxOutput) text.append(buf, static_cast<std::size_t>(n));
    if (waitpid(pid, &status, WNOHANG) == pid) {
      while ((n = read(fds[0], buf, sizeof buf)) > 0)
        if (text.size() < kMaxOutput) text.append(buf, static_cast<std::size_t>(n));
      break;
    }
    if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() > kTimeoutMs) {
      kill(pid, SIGKILL);  // our own child, by exact pid
      waitpid(pid, &status, 0);
      timed_out = true;
      break;
    }
    usleep(5000);
  }
  close(fds[0]);
  if (timed_out) return fail("fpcalc took too long");
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return fail("fpcalc could not read the file");
  return parse_fpcalc(text, out, error);
#endif
}

AcoustId::AcoustId(std::shared_ptr<RateLimitedClient> http, std::string client_key, std::string base_url)
    : http_(std::move(http)), key_(std::move(client_key)), base_(std::move(base_url)) {}

std::string AcoustId::lookup_url(const Fingerprint& f) const {
  return base_ + "?format=json&client=" + percent_encode(key_) + "&meta=recordings&duration=" + std::to_string(f.duration_s) +
         "&fingerprint=" + percent_encode(f.text);
}

bool AcoustId::parse(const std::string& json, std::vector<AcoustIdMatch>& out, std::string* error) {
  out.clear();
  std::string perr;
  Json j;
  if (!Json::try_parse(json, &j, &perr) || !j.is_object()) {
    if (error) *error = "unreadable answer from the sound database";
    return false;
  }
  if (j["status"].as_string() != "ok") {
    const std::string why = j["error"]["message"].as_string();
    if (error) *error = "the sound database refused the request" + (why.empty() ? std::string() : ": " + why);
    return false;
  }
  const Json& results = j["results"];
  if (results.is_array())
    for (std::size_t i = 0; i < results.size(); ++i) {
      const Json& r = results.at(i);
      const Json& recs = r["recordings"];
      if (!recs.is_array()) continue;
      for (std::size_t k = 0; k < recs.size(); ++k) {
        const Json& rec = recs.at(k);
        AcoustIdMatch m;
        m.score = r["score"].as_double();
        m.recording_id = rec["id"].as_string();
        m.title = rec["title"].as_string();
        m.duration_ms = static_cast<std::int64_t>(std::llround(rec["duration"].as_double() * 1000.0));
        const Json& artists = rec["artists"];
        if (artists.is_array())
          for (std::size_t a = 0; a < artists.size(); ++a) {
            const std::string name = artists.at(a)["name"].as_string();
            if (name.empty()) continue;
            m.artist += name;
            if (a + 1 < artists.size()) {
              const std::string join = artists.at(a)["joinphrase"].as_string();
              m.artist += join.empty() ? std::string(", ") : join;
            }
          }
        if (!m.title.empty() && !m.artist.empty()) out.push_back(std::move(m));
      }
    }
  std::stable_sort(out.begin(), out.end(), [](const AcoustIdMatch& a, const AcoustIdMatch& b) { return a.score > b.score; });
  return true;
}

bool AcoustId::identify(const Fingerprint& f, std::vector<AcoustIdMatch>& out, std::string* error, const std::atomic<bool>* cancel) {
  out.clear();
  const auto fail = [&](const std::string& why) {
    if (error) *error = why;
    return false;
  };
  if (key_.empty()) return fail("no AcoustID application key is set");
  const HttpResponse r = http_->get(lookup_url(f), cancel);
  if (cancel && cancel->load()) return fail("cancelled");
  if (r.status == 0) return fail(r.error.empty() ? "no answer from the sound database" : r.error);
  // The service answers a refused request (a wrong key, for one) with status 400 and the reason in the same JSON shape.
  if (r.status != 200 && r.body.empty()) return fail("the sound database answered " + std::to_string(r.status));
  if (!parse(r.body, out, error)) return false;
  // Of the recordings the best fingerprint stands for, prefer the one as long as this file.
  const std::int64_t want = static_cast<std::int64_t>(f.duration_s) * 1000;
  std::stable_sort(out.begin(), out.end(), [want](const AcoustIdMatch& a, const AcoustIdMatch& b) {
    if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
    const std::int64_t da = a.duration_ms > 0 ? std::llabs(a.duration_ms - want) : INT64_MAX;
    const std::int64_t db = b.duration_ms > 0 ? std::llabs(b.duration_ms - want) : INT64_MAX;
    return da < db;
  });
  return true;
}

namespace {

class AcoustIdIdentifier : public Identifier {
 public:
  AcoustIdIdentifier(std::shared_ptr<AcoustId> service, std::string fpcalc, double min_score)
      : service_(std::move(service)), fpcalc_(std::move(fpcalc)), min_score_(min_score) {}

  bool identify(const std::string& path, TrackQuery& out, double& score, std::string* error, const std::atomic<bool>* cancel) override {
    if (error) error->clear();
    Fingerprint f;
    if (!fingerprint_file(fpcalc_, path, f, error)) return false;
    std::vector<AcoustIdMatch> found;
    if (!service_->identify(f, found, error, cancel)) return false;
    if (found.empty() || found.front().score < min_score_) return false;  // not known: no error text
    out.artist = found.front().artist;
    out.title = found.front().title;
    out.duration_ms = static_cast<std::int64_t>(f.duration_s) * 1000;
    score = found.front().score;
    return true;
  }

 private:
  std::shared_ptr<AcoustId> service_;
  std::string fpcalc_;
  double min_score_;
};

}  // namespace

std::shared_ptr<Identifier> make_acoustid_identifier(std::shared_ptr<AcoustId> service, std::string fpcalc, double min_score) {
  return std::make_shared<AcoustIdIdentifier>(std::move(service), std::move(fpcalc), min_score);
}

}  // namespace deckhand::metadata
