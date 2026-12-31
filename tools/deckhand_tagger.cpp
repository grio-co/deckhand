// deckhand-tagger: the background tagger (docs/TAGGER.md). Looks up the audio files of DeckHand's watched folders while DeckHand is
// closed, keeps the answers in <data>/tagger/results.json and serves them on a local API. It never opens the library and sends
// nothing unless DeckHand's opt-ins are on (they are copied into <data>/tagger/config.json).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include "deckhand/api/auth.hpp"
#include "deckhand/api/server.hpp"
#include "deckhand/audio/track.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/metadata/tagger.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

using namespace deckhand;
using metadata::TaggerConfig;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

const char* opt(int argc, char** argv, const char* name, const char* fallback) {
  for (int i = 2; i + 1 < argc; ++i)
    if (!std::strcmp(argv[i], name)) return argv[i + 1];
  return fallback;
}

std::string data_dir(int argc, char** argv) {
  const std::string given = opt(argc, argv, "--data", "");
  if (!given.empty()) return given;
#if defined(_WIN32)
  const char* a = std::getenv("APPDATA");
  return std::string(a ? a : ".") + "\\DeckHand";
#else
  const char* h = std::getenv("HOME");
  return std::string(h ? h : ".") + "/Library/Application Support/DeckHand";
#endif
}

int usage() {
  std::fprintf(stderr,
               "usage: deckhand-tagger <command> [--data DIR]\n"
               "  run [--port N]        the service: watches the folders, serves the local API (a login item runs this)\n"
               "  once                  one pass over the folders, then exit\n"
               "  status                what the running service last reported\n"
               "  lookup FILE           look one file up now and print the answer\n"
               "  config [--enabled 0|1] [--add-folder DIR] [--remove-folder DIR] [--acoustid 0|1] [--acoustid-key KEY]\n"
               "         [--covers 0|1] [--embed-covers 0|1]\n"
               "                        show or change the settings (DeckHand writes them from its own when it runs)\n"
               "With the settings off nothing is sent. On: artist and title of each new file go to musicbrainz.org; with --acoustid 1,\n"
               "an audio fingerprint of files without those goes to acoustid.org. With covers on, the release id of a match goes to\n"
               "coverartarchive.org, and unless --embed-covers is 0 the picture is written into MP3s that have none. See docs/TAGGER.md.\n");
  return 2;
}

metadata::Tagger::Hooks real_hooks() {
  metadata::Tagger::Hooks h;
  h.read_tags = [](const std::string& path, metadata::TrackQuery& q) {
    FileTags tags;
    if (!read_file_tags(path, tags)) return false;
    q.artist = tags.artist;
    q.title = tags.title;
    q.album = tags.album;
    q.duration_ms = tags.duration_ms;
    return true;
  };
  return h;
}

void print_stored(const metadata::StoredLookup& s) {
  const metadata::Lookup& l = s.lookup;
  std::printf("%s\n  asked: %s - %s\n  %s%s%s", s.path.c_str(), s.artist.c_str(), s.title.c_str(), metadata::status_name(l.status),
              l.message.empty() ? "" : " - ", l.message.c_str());
  if (!l.matched.empty()) std::printf("\n  matched: %s (%.0f%%)%s", l.matched.c_str(), l.confidence * 100, l.identified ? ", named by its sound" : "");
  if (l.status == metadata::Status::Ok) {
    const metadata::Candidate& c = l.best;
    std::printf("\n  album: %s\n  year: %d\n  genre: %s\n  label: %s\n  %s", c.album.c_str(), c.year, c.genres.empty() ? "" : c.genres.front().c_str(),
                c.label.c_str(), c.source_url.c_str());
  }
  std::printf("\n");
}

// One service per folder. The lock is held for as long as the process lives; the system drops it when the process ends.
bool take_lock(const std::string& dir) {
#if defined(_WIN32)
  (void)dir;
  return true;
#else
  const int fd = open((dir + "/lock").c_str(), O_CREAT | O_RDWR, 0600);
  if (fd < 0) return false;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return false;
  }
  return true;  // kept open on purpose
#endif
}

// The token other programs of this user (DeckHand, Rig) present to the local API: <dir>/token, readable by the owner only.
bool ensure_token(api::TokenStore& tokens, const std::string& dir, std::string* error) {
  std::string secret;
  if (metadata::read_whole_file(dir + "/token", secret)) {
    while (!secret.empty() && (secret.back() == '\n' || secret.back() == '\r' || secret.back() == ' ')) secret.pop_back();
    api::TokenInfo info;
    if (tokens.authenticate(secret, "127.0.0.1", &info) == api::TokenStore::Result::Ok) return true;
  }
  api::TokenStore::Created made;
  if (!tokens.create("local", {"read", "control"}, 0, {"127.0.0.1", "::1"}, &made, error)) return false;
  return metadata::write_private_file(dir + "/token", made.secret + "\n", error);
}

int run(const std::string& dir, int port, bool once) {
  if (!take_lock(dir)) {
    std::fprintf(stderr, "deckhand-tagger: another one is already running on %s\n", dir.c_str());
    return 1;
  }
  metadata::TaggerService::Parts parts;
  parts.hooks = real_hooks();
  metadata::TaggerService service(dir, parts);
  if (once) {
    for (;;) {
      const auto pass = service.tick(5, &g_stop);
      std::printf("seen %d, looked up %d, matched %d, waiting %d, covers %d (%d written into files)\n", pass.seen, pass.looked_up,
                  pass.matched, pass.waiting, pass.covers, pass.embedded);
      if ((pass.looked_up < 5 && pass.covers < 5) || g_stop) break;
    }
    return 0;
  }
  api::TokenStore tokens(dir + "/tokens.json");
  std::string err;
  if (!tokens.load(&err) || !ensure_token(tokens, dir, &err)) {
    std::fprintf(stderr, "deckhand-tagger: %s\n", err.c_str());
    return 1;
  }
  api::ApiConfig cfg;
  cfg.bind_address = "127.0.0.1";  // this computer only
  cfg.port = static_cast<std::uint16_t>(port);
  api::ApiServer server(tokens, cfg);
  if (!service.add_routes(server, &err) || !server.start(&err)) {
    std::fprintf(stderr, "deckhand-tagger: cannot serve the local API: %s\n", err.c_str());
    return 1;
  }
  service.set_port(server.port());
  std::fprintf(stderr, "deckhand-tagger: serving http://127.0.0.1:%d, settings and results in %s\n", server.port(), dir.c_str());
  while (!g_stop) {
    const auto pass = service.tick(5, &g_stop);
    if (pass.looked_up > 0)
      std::fprintf(stderr, "deckhand-tagger: looked up %d (%d matched), %d waiting of %d\n", pass.looked_up, pass.matched, pass.waiting, pass.seen);
    if (pass.covers > 0)
      std::fprintf(stderr, "deckhand-tagger: covers for %d file(s), %d written into the file\n", pass.covers, pass.embedded);
    if (pass.looked_up >= 5 || pass.covers >= 5) continue;  // more to do: no pause between slices (the lookups themselves keep to one request a second)
    const int wait_s = service.scan_interval_seconds();
    for (int i = 0; i < wait_s * 4 && !g_stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  server.stop();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string cmd = argv[1];
  const std::string dir = metadata::tagger_dir(data_dir(argc, argv));
  std::error_code ec;
  std::filesystem::create_directories(utf8_path(dir), ec);
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  const std::string config_file = dir + "/config.json";

  if (cmd == "run") return run(dir, std::atoi(opt(argc, argv, "--port", "0")), false);
  if (cmd == "once") return run(dir, 0, true);
  if (cmd == "status") {
    std::string text;
    if (!metadata::read_whole_file(dir + "/status.json", text)) {
      std::printf("the tagger has not run on %s yet\n", dir.c_str());
      return 1;
    }
    std::printf("%s\n", text.c_str());
    return 0;
  }
  if (cmd == "config") {
    TaggerConfig c;
    std::string err;
    if (!metadata::load_tagger_config(config_file, c, &err)) {
      std::fprintf(stderr, "error: %s\n", err.c_str());
      return 1;
    }
    const TaggerConfig before = c;
    if (*opt(argc, argv, "--enabled", "")) c.enabled = std::atoi(opt(argc, argv, "--enabled", "0")) != 0;
    if (*opt(argc, argv, "--acoustid", "")) c.acoustid = std::atoi(opt(argc, argv, "--acoustid", "0")) != 0;
    if (*opt(argc, argv, "--acoustid-key", "")) c.acoustid_key = opt(argc, argv, "--acoustid-key", "");
    if (*opt(argc, argv, "--covers", "")) c.covers = std::atoi(opt(argc, argv, "--covers", "1")) != 0;
    if (*opt(argc, argv, "--embed-covers", "")) c.embed_covers = std::atoi(opt(argc, argv, "--embed-covers", "1")) != 0;
    for (int i = 2; i + 1 < argc; ++i) {
      std::string d = argv[i + 1];
      while (d.size() > 1 && d.back() == '/') d.pop_back();
      if (!std::strcmp(argv[i], "--add-folder") && std::find(c.folders.begin(), c.folders.end(), d) == c.folders.end()) c.folders.push_back(d);
      if (!std::strcmp(argv[i], "--remove-folder")) c.folders.erase(std::remove(c.folders.begin(), c.folders.end(), d), c.folders.end());
    }
    if (!(c == before) && !metadata::save_tagger_config(config_file, c, &err)) {
      std::fprintf(stderr, "error: %s\n", err.c_str());
      return 1;
    }
    std::printf("lookups: %s\nname files by their sound: %s (key %s, fpcalc %s)\n", c.enabled ? "on" : "off", c.acoustid ? "on" : "off",
                c.acoustid_key.empty() ? "not set" : "set", metadata::find_fpcalc().empty() ? "not found" : "found");
    std::printf("covers: %s\nwrite covers into MP3s without a picture: %s\nfolders:\n", c.covers ? "on" : "off",
                c.covers && c.embed_covers ? "on" : "off");
    for (const std::string& f : c.folders) std::printf("  %s\n", f.c_str());
    return 0;
  }
  if (cmd == "lookup" && argc >= 3) {
    TaggerConfig c;
    std::string err;
    if (!metadata::load_tagger_config(config_file, c, &err)) {
      std::fprintf(stderr, "error: %s\n", err.c_str());
      return 1;
    }
    if (!c.enabled) {
      std::fprintf(stderr, "the tagger is off: turn automatic fill on in DeckHand's settings, or run `deckhand-tagger config --enabled 1`\n");
      return 1;
    }
    // On its own results, in memory: the running service owns the file.
    metadata::ResultStore store;
    auto http = std::make_shared<metadata::RateLimitedClient>(metadata::make_https_transport(), metadata::system_clock(), metadata::user_agent());
    std::shared_ptr<metadata::Identifier> identifier;
    if (c.acoustid && !c.acoustid_key.empty() && !metadata::find_fpcalc().empty())
      identifier = metadata::make_acoustid_identifier(std::make_shared<metadata::AcoustId>(http, c.acoustid_key), metadata::find_fpcalc());
    metadata::Tagger tagger(c, store, std::make_shared<metadata::MusicBrainz>(http), identifier, real_hooks());
    const metadata::StoredLookup s = tagger.lookup_file(argv[2], &g_stop);
    print_stored(s);
    return s.lookup.status == metadata::Status::Ok ? 0 : 1;
  }
  return usage();
}
