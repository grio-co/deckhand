// Cloud drives: which folders are found, which provider a path belongs to, and that a file that is only in the cloud is
// never opened by what runs on its own (fingerprints, analysis, the tagger), then completed once it is here.
// "Only in the cloud" is decided by a probe here; an unreadable file stands in for one, so opening it would show.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/app/auto_analyse.hpp"
#include "deckhand/app/local_sync.hpp"
#include "deckhand/library/cloud.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/metadata/tagger.hpp"

using namespace deckhand;
namespace fs = std::filesystem;

static void write_wav(const fs::path& p, double seconds) {
  std::ofstream o(p, std::ios::binary);
  const auto le = [&](std::uint32_t v, int n) { for (int i = 0; i < n; ++i) o.put(static_cast<char>(v >> (8 * i))); };
  const std::uint32_t n = static_cast<std::uint32_t>(44100 * seconds);
  o << "RIFF"; le(36 + n * 2, 4); o << "WAVEfmt "; le(16, 4); le(1, 2); le(1, 2); le(44100, 4); le(88200, 4); le(2, 2); le(16, 2);
  o << "data"; le(n * 2, 4);
  for (std::uint32_t i = 0; i < n; ++i) {
    const double beat = std::fmod(i / 44100.0, 0.5);
    le(static_cast<std::uint32_t>(static_cast<std::int16_t>(20000 * std::exp(-beat * 30) * std::sin(beat * 2 * 3.14159265 * 60))), 2);
  }
}

int main() {
  const fs::path base = fs::temp_directory_path() / "deckhand_test_cloud";
  std::error_code ec;
  fs::remove_all(base, ec);
  const fs::path home = base / "home";
  const std::string h = home.generic_string();

  // ---- providers by path; nothing has to exist
  CHECK(cloud_provider_of(h + "/Library/CloudStorage/GoogleDrive-me@example.com/My Drive/a.mp3", h) == "Google Drive");
  CHECK(cloud_provider_of(h + "/Library/CloudStorage/Box-Box/a.mp3", h) == "Box");
  CHECK(cloud_provider_of(h + "/Library/CloudStorage/Dropbox/a.mp3", h) == "Dropbox");
  CHECK(cloud_provider_of(h + "/Library/CloudStorage/OneDrive-Personal/a.mp3", h) == "OneDrive");
  CHECK(cloud_provider_of(h + "/Library/CloudStorage/SomethingNew-me/a.mp3", h) == "SomethingNew");  // unknown apps work too
  CHECK(cloud_provider_of(h + "/OneDrive - Company/a.mp3", h) == "OneDrive");
  CHECK(cloud_provider_of(h + "/Nextcloud/a.mp3", h) == "Nextcloud");
  CHECK(cloud_provider_of(h + "/Music/Dropbox/a.mp3", h).empty());   // only the provider's own folder
  CHECK(cloud_provider_of(h + "/Dropboxes/a.mp3", h).empty());
  CHECK(cloud_provider_of("/Volumes/Stick/a.mp3", h).empty());
  CHECK(cloud_provider_of("/a.mp3", "").empty());

  // ---- places that are there; a link to the same folder is one place
  CHECK(cloud_places(h).empty());
  fs::create_directories(home / "Library/CloudStorage/Box-Box");
  fs::create_directories(home / "Library/CloudStorage/Dropbox");
  fs::create_directories(home / "Nextcloud");
  fs::create_directory_symlink(home / "Library/CloudStorage/Dropbox", home / "Dropbox", ec);
  const auto places = cloud_places(h);
  CHECK(places.size() == 3);
  CHECK(places[0].name == "Box" && places[1].name == "Dropbox" && places[2].name == "Nextcloud");
  CHECK(cloud_request_url().rfind("https://", 0) == 0);

  // ---- a file only in the cloud
  const fs::path dir = home / "Nextcloud/Music";
  fs::create_directories(dir);
  const std::string path = (dir / "Night Drive.wav").generic_string(), other = (dir / "Here.wav").generic_string();
  write_wav(path, 20);
  write_wav(other, 1);
  CHECK(!cloud_only(path));
  std::set<std::string> away{path};
  set_cloud_only_for_testing([&](const std::string& p) { return away.count(p) != 0; });
  const std::string db = (base / "library.db").string();
  {
    Library lib(db);
    NewTrack t;
    t.path = path;
    t.title = "Night Drive";
    const std::int64_t id = lib.upsert_track(t);
    lib.record_fingerprint(id);
    CHECK(lib.unread_track(id));
    CHECK(lib.unread_tracks_in(dir.generic_string()) == std::vector<std::int64_t>{id});
    CHECK(lib.unread_tracks_in((home / "Nextcloud/Mus").generic_string()).empty());

    AutoAnalyser analyser(db, nullptr, {});
    analyser.enqueue(id);
    CHECK(analyser.wait_idle(std::chrono::seconds(20)));
    CHECK(analyser.progress().failed == 0);  // waiting is not failing
    CHECK(lib.beatgrid(id).empty() && !lib.gain_db(id));
    analyser.reanalyse({id});
    CHECK(analyser.wait_idle(std::chrono::seconds(20)));
    CHECK(!lib.gain_db(id));

    std::atomic<bool> stop{false};
    CHECK(metadata::list_audio_files(dir.generic_string(), &stop).size() == 1);

    // here now: only what the library does not know is filled in
    away.clear();
    NewTrack tags;
    tags.path = path;
    tags.title = "Night Drive (Original Mix)";
    tags.artist = "Someone";
    tags.duration_ms = 20000;
    lib.fill_unread_track(id, tags);
    CHECK(lib.track(id)->title == "Night Drive (Original Mix)" && lib.track(id)->artist == "Someone" && lib.track(id)->duration_ms == 20000);
    tags.title = "Something else";
    tags.artist = "Someone else";
    lib.fill_unread_track(id, tags);
    CHECK(lib.track(id)->title == "Night Drive (Original Mix)" && lib.track(id)->artist == "Someone");
    lib.record_fingerprint(id);
    CHECK(!lib.unread_track(id) && lib.unread_tracks_in(dir.generic_string()).empty());
    analyser.enqueue(id);  // the same analyser takes it after having left it
    CHECK(analyser.wait_idle(std::chrono::seconds(60)));
    CHECK(lib.gain_db(id).has_value());

    // ---- a copy inside the chosen folder is never copied again, whatever holds that folder
    const auto r = local_sync::make_local(lib, id, dir.generic_string(), true, 0, [](const std::string&) { return false; });
    CHECK(r.status == local_sync::Result::Status::AlreadyLocal);
  }
  set_cloud_only_for_testing({});
  fs::remove_all(base, ec);
  std::printf("test_cloud: ok\n");
  return 0;
}
