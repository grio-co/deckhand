// The background tagger and what it shares with the application: the lookup without a library, naming a file by its sound
// (fpcalc + AcoustID), the tagger's settings and results files, one pass over watched folders, the proposals a stored answer
// gives, and the routes of the local API. Providers, transports, helpers and clocks are canned: nothing here reaches the network.
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/api/auth.hpp"
#include "deckhand/api/server.hpp"
#include "deckhand/api/test_client.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/metadata/metadata.hpp"
#include "deckhand/metadata/tagger.hpp"

using namespace deckhand;
using api::Json;
namespace md = deckhand::metadata;

namespace {

struct FakeProvider : md::Provider {
  int searches = 0;
  bool fail = false;
  bool fail_detail = false;
  std::string name() const override { return "Fake"; }
  md::SearchResult search(const md::TrackQuery& q, const std::atomic<bool>*) override {
    ++searches;
    md::SearchResult r;
    if (fail) {
      r.error = "offline";
      return r;
    }
    r.ok = true;
    md::Candidate c;
    c.recording_id = "rec-1";
    c.release_id = "rel-1";
    c.title = q.title;
    c.artist = q.artist;
    c.album = "Dusk Tapes";
    c.status = "Official";
    c.primary_type = "Album";
    c.year = 2016;
    c.duration_ms = q.duration_ms;
    c.source_url = "https://example.invalid/recording/rec-1";
    r.candidates.push_back(c);
    return r;
  }
  bool detail(md::Candidate& c, const std::atomic<bool>*, std::string* error) override {
    if (fail_detail) {
      if (error) *error = "service busy";
      return false;
    }
    c.genres = {"house"};
    c.label = "Low Tide";
    c.track_number = 3;
    return true;
  }
};

struct FakeIdentifier : md::Identifier {
  bool known = true;
  int calls = 0;
  bool identify(const std::string&, md::TrackQuery& out, double& score, std::string* error, const std::atomic<bool>*) override {
    ++calls;
    if (error) error->clear();
    if (!known) return false;
    out.artist = "Aurora Vale";
    out.title = "Nightfall";
    out.duration_ms = 241000;
    score = 0.93;
    return true;
  }
};

struct FakeClock : md::Clock {
  std::int64_t t = 100000;
  std::int64_t now_ms() override { return t; }
  void sleep_ms(std::int64_t ms) override { t += ms; }
};

struct FakeTransport : md::Transport {
  std::vector<std::string> urls;
  std::string sound_body;  // what the sound database answers
  md::HttpResponse get(const md::HttpRequest& r) override {
    urls.push_back(r.url);
    md::HttpResponse x;
    x.status = 200;
    if (r.url.find("acoustid") != std::string::npos)
      x.body = sound_body;
    else if (r.url.find("/recording?") != std::string::npos)
      x.body = R"J({"count":1,"offset":0,"recordings":[{"id":"aaaaaaaa-0000-0000-0000-000000000001","score":100,"title":"Nightfall","length":241000,
  "artist-credit":[{"name":"Aurora Vale","artist":{"name":"Aurora Vale"}}],"tags":[{"count":2,"name":"house"}],
  "releases":[{"id":"rel-orig","title":"Dusk Tapes","status":"Official","date":"2016-03-09","release-group":{"primary-type":"Album","secondary-types":[]}}]}]})J";
    else
      x.body = R"J({"id":"rel-orig","title":"Dusk Tapes","status":"Official","date":"2016-03-09","genres":[{"count":5,"name":"house"}]})J";
    return x;
  }
};

struct TempDir {
  std::filesystem::path dir;
  explicit TempDir(const char* name) {
    dir = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  std::string path(const char* name) const { return (dir / name).string(); }
};

void write_file(const std::string& p, const std::string& text) {
  std::ofstream f(p, std::ios::binary);
  f << text;
}

const char* kSoundOk = R"J({"status":"ok","results":[
  {"id":"r-low","score":0.41,"recordings":[{"id":"mb-other","title":"Another Song","duration":200,"artists":[{"id":"a9","name":"Someone"}]}]},
  {"id":"r-top","score":0.97,"recordings":[
     {"id":"mb-long","title":"Nightfall (Extended Mix)","duration":420,"artists":[{"id":"a1","name":"Aurora Vale"}]},
     {"id":"mb-right","title":"Nightfall","duration":241,"artists":[{"id":"a1","name":"Aurora Vale","joinphrase":" & "},{"id":"a2","name":"Kite"}]},
     {"id":"mb-untitled","duration":241}]}]})J";

// ---- a blocking HTTP client over the test socket ----
struct Http {
  int status = 0;
  std::string body;
  Json json() const { return body.empty() ? Json() : Json::parse(body); }
};

Http call(std::uint16_t port, const std::string& method, const std::string& target, const std::string& token, const std::string& body = "") {
  api::testing::TestClient c;
  std::string err;
  CHECK(c.connect("127.0.0.1", port, false, &err));
  std::string r = method + " " + target + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n";
  if (!token.empty()) r += "Authorization: Bearer " + token + "\r\n";
  if (method == "POST") r += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
  r += "\r\n" + body;
  CHECK(c.send(r));
  std::string buf;
  char tmp[8192];
  for (;;) {
    const long n = c.recv(tmp, sizeof tmp, 4000);
    if (n > 0) buf.append(tmp, static_cast<std::size_t>(n));
    else break;  // Connection: close ends the answer
  }
  Http h;
  const auto p = buf.find("\r\n\r\n");
  CHECK(p != std::string::npos && buf.size() > 12);
  h.status = std::atoi(buf.c_str() + 9);
  h.body = buf.substr(p + 4);
  return h;
}

std::string url_encode(const std::string& s) { return md::percent_encode(s); }

}  // namespace

int main() {
  // ---- the lookup without a library ----
  {
    FakeProvider p;
    md::TrackQuery q;
    q.title = "Nightfall";
    CHECK(md::lookup(p, q, {}).status == md::Status::Skipped && p.searches == 0);  // no artist: nothing is asked
    q.artist = "Aurora Vale";
    q.duration_ms = 241000;
    const md::Lookup l = md::lookup(p, q, {});
    CHECK(l.status == md::Status::Ok && l.provider == "Fake" && l.confidence > 0.9);
    CHECK(l.best.album == "Dusk Tapes" && l.best.year == 2016 && l.best.label == "Low Tide" && l.best.genres.size() == 1);
    CHECK(l.matched == "Aurora Vale - Nightfall" && !l.identified);
    CHECK(!l.partial);
    p.fail_detail = true;  // the second request fails: what the search gave is kept, and marked as half an answer
    const md::Lookup half = md::lookup(p, q, {});
    CHECK(half.status == md::Status::Ok && half.partial && half.best.album == "Dusk Tapes" && half.best.genres.empty());
    CHECK(md::lookup_from_json(md::lookup_to_json(half)).partial);
    p.fail = true;
    const md::Lookup bad = md::lookup(p, q, {});
    CHECK(bad.status == md::Status::Error && bad.message == "offline");
  }

  // ---- the fpcalc helper ----
  {
    md::Fingerprint f;
    std::string err;
    CHECK(md::parse_fpcalc(R"J({"duration": 241.38, "fingerprint": "AQADtEmUaEkS"})J", f, &err));
    CHECK(f.text == "AQADtEmUaEkS" && f.duration_s == 241);
    CHECK(!md::parse_fpcalc("ERROR: could not open", f, &err) && !err.empty());
    CHECK(!md::parse_fpcalc(R"J({"duration": 0, "fingerprint": ""})J", f, &err));
    CHECK(!md::fingerprint_file("", "/tmp/x.mp3", f, &err) && err.find("not installed") != std::string::npos);
    dh_test_setenv("DECKHAND_FPCALC", "/nonexistent/fpcalc");
    CHECK(md::find_fpcalc().empty());  // a helper that was named and is not there is not replaced by another one
#if !defined(_WIN32)
    // A stand-in helper: answers only when its second argument is the file itself, so a name with spaces, quotes and
    // shell characters has to arrive as one untouched argument.
    TempDir t("deckhand_test_tagger_fpcalc");
    const std::string helper = t.path("fpcalc");
    write_file(helper, "#!/bin/sh\n[ \"$1\" = \"-json\" ] && [ -f \"$2\" ] && [ $# -eq 2 ] || exit 3\n"
                       "printf '{\"duration\": 200.6, \"fingerprint\": \"AQADfake\"}'\n");
    std::filesystem::permissions(helper, std::filesystem::perms::owner_all);
    const std::string odd = t.path("it's a $(touch nope) \"song\"; x.mp3");
    write_file(odd, "x");
    dh_test_setenv("DECKHAND_FPCALC", helper.c_str());
    CHECK(md::find_fpcalc() == helper);
    CHECK(md::fingerprint_file(helper, odd, f, &err));
    CHECK(f.text == "AQADfake" && f.duration_s == 201);
    CHECK(!std::filesystem::exists(t.dir / "nope") && !std::filesystem::exists("nope"));
    CHECK(!md::fingerprint_file(helper, t.path("missing.mp3"), f, &err) && !err.empty());
#endif
    dh_test_setenv("DECKHAND_FPCALC", "/nonexistent/fpcalc");
  }

  // ---- the sound database ----
  {
    std::vector<md::AcoustIdMatch> m;
    std::string err;
    CHECK(md::AcoustId::parse(kSoundOk, m, &err));
    CHECK(m.size() == 3 && m[0].score > 0.96 && m[2].title == "Another Song");  // the recording without a title is left out
    CHECK(!md::AcoustId::parse(R"J({"status":"error","error":{"code":4,"message":"invalid API key"}})J", m, &err));
    CHECK(err.find("invalid API key") != std::string::npos && m.empty());
    CHECK(!md::AcoustId::parse("<html>", m, &err));

    auto tr = std::make_shared<FakeTransport>();
    tr->sound_body = kSoundOk;
    auto http = std::make_shared<md::RateLimitedClient>(tr, std::make_shared<FakeClock>(), md::user_agent());
    md::AcoustId svc(http, "my key&1");
    md::Fingerprint f;
    f.text = "AQAD-_x";
    f.duration_s = 241;
    const std::string url = svc.lookup_url(f);
    CHECK(url.rfind("https://api.acoustid.org/v2/lookup?", 0) == 0);
    CHECK(url.find("client=my%20key%261") != std::string::npos && url.find("duration=241") != std::string::npos);
    CHECK(url.find("fingerprint=AQAD-_x") != std::string::npos && url.find("meta=recordings") != std::string::npos);
    CHECK(svc.identify(f, m, &err));
    // best score first, and of its recordings the one as long as the file
    CHECK(m.size() == 3 && m[0].recording_id == "mb-right" && m[0].artist == "Aurora Vale & Kite" && m[0].duration_ms == 241000);
    CHECK(tr->urls.size() == 1);
    md::AcoustId no_key(http, "");
    CHECK(!no_key.identify(f, m, &err) && tr->urls.size() == 1);  // without a key nothing is sent
  }

  // ---- settings and results files ----
  {
    TempDir t("deckhand_test_tagger_files");
    md::TaggerConfig c;
    CHECK(md::load_tagger_config(t.path("tagger/config.json"), c) && !c.enabled && c.folders.empty());  // no file: off
    c.enabled = true;
    c.folders = {"/music/a", "/music/b"};
    c.acoustid = true;
    c.acoustid_key = "k";
    c.scan_interval_seconds = 45;
    std::string err;
    CHECK(md::save_tagger_config(t.path("tagger/config.json"), c, &err));
    md::TaggerConfig back;
    CHECK(md::load_tagger_config(t.path("tagger/config.json"), back) && back == c);
#if !defined(_WIN32)
    const auto perms = std::filesystem::status(t.path("tagger/config.json")).permissions();
    CHECK((perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) == std::filesystem::perms::none);
#endif
    // A watch never polls faster than every 30 s, whatever the file says.
    Json fast = c.to_json();
    fast.set("scan_interval_seconds", 1);
    CHECK(md::TaggerConfig::from_json(fast).scan_interval_seconds == 30);
    write_file(t.path("broken.json"), "{nope");
    CHECK(!md::load_tagger_config(t.path("broken.json"), back, &err) && !back.enabled);

    md::ResultStore store(t.path("tagger/results.json"));
    CHECK(store.load() && store.all().empty());
    FakeProvider p;
    md::TrackQuery q;
    q.artist = "Aurora Vale";
    q.title = "Nightfall";
    md::StoredLookup s;
    s.path = "/music/a/one.mp3";
    s.size = 1234;
    s.mtime = 1700000000;
    s.looked_up = 1700000100;
    s.artist = q.artist;
    s.title = q.title;
    s.lookup = md::lookup(p, q, {});
    store.put(s);
    CHECK(store.save(&err));
    md::ResultStore again(t.path("tagger/results.json"));
    CHECK(again.load(&err) && again.all().size() == 1);
    const md::StoredLookup* got = again.find("/music/a/one.mp3");
    CHECK(got && got->size == 1234 && got->mtime == 1700000000 && got->lookup.status == md::Status::Ok);
    CHECK(got->lookup.best.album == "Dusk Tapes" && got->lookup.best.year == 2016 && got->lookup.best.genres == s.lookup.best.genres);
    CHECK(got->lookup.best.source_url == s.lookup.best.source_url && got->lookup.confidence == s.lookup.confidence);
    CHECK(!again.find("/music/a/two.mp3"));
    CHECK(md::status_from_name("no_match") == md::Status::NoMatch && md::status_from_name("whatever") == md::Status::Error);
    // "ok" without its content is not an answer
    Json hollow = md::lookup_to_json(s.lookup);
    hollow.set("best", Json());
    CHECK(md::lookup_from_json(hollow).status == md::Status::Error);
  }

  // ---- one pass over the watched folders ----
  {
    auto provider = std::make_shared<FakeProvider>();
    auto ident = std::make_shared<FakeIdentifier>();
    std::int64_t now = 1700001000;
    std::vector<md::FileInfo> files = {{"/m/settled.mp3", 10, now - 500}, {"/m/recording.mp3", 20, now - 5}, {"/m/untagged.mp3", 30, now - 500}};
    md::Tagger::Hooks h;
    h.list = [&](const std::string&) { return files; };
    h.read_tags = [](const std::string& path, md::TrackQuery& q) {
      if (path.find("untagged") != std::string::npos) return true;  // readable, but no artist or title
      q.artist = "Aurora Vale";
      q.title = "Nightfall";
      q.duration_ms = 241000;
      return true;
    };
    h.now = [&] { return now; };
    md::TaggerConfig c;
    c.folders = {"/m"};
    md::ResultStore store;
    {
      md::Tagger off(c, store, provider, ident, h);  // off: nothing is asked
      const auto pass = off.run_once(10);
      CHECK(pass.seen == 0 && pass.looked_up == 0 && provider->searches == 0 && ident->calls == 0);
      CHECK(off.lookup_file("/m/settled.mp3").lookup.status == md::Status::Disabled && provider->searches == 0);
    }
    c.enabled = true;
    {
      md::Tagger t(c, store, provider, ident, h);  // naming by sound is off: the untagged file is only noted
      const auto pass = t.run_once(10);
      CHECK(pass.seen == 3 && pass.looked_up == 2 && pass.matched == 1 && pass.waiting == 1);  // the file still being written waits
      CHECK(provider->searches == 1 && ident->calls == 0);
      CHECK(store.find("/m/settled.mp3")->lookup.status == md::Status::Ok && store.find("/m/settled.mp3")->artist == "Aurora Vale");
      CHECK(store.find("/m/untagged.mp3")->lookup.status == md::Status::Skipped && !store.find("/m/recording.mp3"));
      const auto second = t.run_once(10);  // nothing is asked twice
      CHECK(second.looked_up == 0 && provider->searches == 1);
      now += 120;  // the recording ended two minutes ago
      const auto third = t.run_once(10);
      CHECK(third.looked_up == 1 && third.waiting == 0 && provider->searches == 2);
      files[0].mtime += 50;  // the first file was replaced
      files[0].size = 11;
      CHECK(t.run_once(10).looked_up == 1 && provider->searches == 3 && store.find("/m/settled.mp3")->size == 11);
    }
    {
      c.acoustid = true;
      files[2].mtime += 1;  // changed, so it is looked at again
      md::Tagger t(c, store, provider, ident, h);
      const auto pass = t.run_once(10);
      CHECK(pass.looked_up == 1 && pass.matched == 1 && ident->calls == 1);
      const md::StoredLookup* s = store.find("/m/untagged.mp3");
      CHECK(s && s->lookup.identified && s->title == "Nightfall" && s->lookup.confidence <= 0.93 + 1e-9);
      ident->known = false;
      files[2].mtime += 1;
      CHECK(t.run_once(10).matched == 0 && store.find("/m/untagged.mp3")->lookup.status == md::Status::NoMatch);
    }
    {
      // A failed lookup is not final, and not hammered either: again after an hour.
      md::ResultStore s2;
      md::TaggerConfig c2;
      c2.enabled = true;
      c2.folders = {"/m"};
      files = {{"/m/a.mp3", 1, now - 500}, {"/m/b.mp3", 1, now - 500}, {"/m/c.mp3", 1, now - 500}};
      provider->fail = true;
      provider->searches = 0;
      md::Tagger t(c2, s2, provider, nullptr, h);
      const auto limited = t.run_once(2);  // at most two per pass
      CHECK(limited.looked_up == 2 && limited.waiting == 1 && provider->searches == 2);
      CHECK(t.run_once(5).looked_up == 1 && provider->searches == 3);
      CHECK(t.run_once(5).looked_up == 0 && s2.find("/m/a.mp3")->lookup.status == md::Status::Error);
      provider->fail = false;
      now += 3601;
      const auto retry = t.run_once(5);
      CHECK(retry.looked_up == 3 && retry.matched == 3);
      // Half an answer is not kept as the answer: it counts as failed and is completed on a later pass.
      provider->fail_detail = true;
      files.push_back({"/m/d.mp3", 1, now - 500});
      const auto half = t.run_once(5);
      CHECK(half.looked_up == 1 && half.matched == 0 && s2.find("/m/d.mp3")->lookup.status == md::Status::Error);
      provider->fail_detail = false;
      CHECK(t.run_once(5).looked_up == 0);
      now += 3601;
      CHECK(t.run_once(5).matched == 1 && s2.find("/m/d.mp3")->lookup.best.genres.size() == 1);
    }
  }

  // ---- what a stored answer, and a name from the sound, propose for a library track ----
  {
    TempDir t("deckhand_test_tagger_library");
    Library lib(t.path("library.db"));
    NewTrack nt;
    nt.path = t.path("tagged.mp3");
    nt.title = "Nightfall";
    nt.artist = "Aurora Vale";
    nt.duration_ms = 241000;
    const std::int64_t tagged = lib.upsert_track(nt);
    nt.path = t.path("03 untitled take.mp3");
    nt.title = "03 untitled take";  // what a file without tags is called: its name
    nt.artist.clear();
    const std::int64_t untagged = lib.upsert_track(nt);

    auto provider = std::make_shared<FakeProvider>();
    md::TrackQuery q;
    q.artist = "Aurora Vale";
    q.title = "Nightfall";
    q.duration_ms = 241000;
    const md::Lookup known = md::lookup(*provider, q, {});
    provider->searches = 0;

    md::Service svc(lib, provider);
    // A stored answer needs no request and is not gated by the opt-in: nothing is sent.
    md::TrackProposals tp = svc.propose_from(tagged, known);
    CHECK(tp.status == md::Status::Ok && provider->searches == 0);
    std::string fields;
    for (const auto& p : tp.proposals) fields += p.field + (p.info_only ? "(i) " : " ");
    CHECK(fields == "album year genre label(i) track_number(i) ");
    CHECK(svc.propose_from(999999, known).status == md::Status::Skipped);
    TrackEdit rename;
    rename.title = "Something Else Entirely";
    lib.edit_track(tagged, rename);
    CHECK(svc.propose_from(tagged, known).status == md::Status::NoMatch);  // the answer was to another question

    // Without an identifier a track with no artist is skipped; with one it is named from its sound first.
    md::set_enabled(lib, true);
    CHECK(svc.propose({untagged}).front().status == md::Status::Skipped && provider->searches == 0);
    auto ident = std::make_shared<FakeIdentifier>();
    svc.set_identifier(ident);
    tp = svc.propose({untagged}).front();
    CHECK(tp.status == md::Status::Ok && ident->calls == 1 && provider->searches == 1);
    CHECK(tp.confidence <= 0.93 + 1e-9 && tp.confidence > 0.9);  // never surer than the sound match
    const md::Proposal* title = nullptr;
    const md::Proposal* artist = nullptr;
    for (const auto& p : tp.proposals) {
      if (p.field == "title") title = &p;
      if (p.field == "artist") artist = &p;
    }
    CHECK(title && title->proposed == "Nightfall" && title->placeholder && !title->overwrites);
    CHECK(artist && artist->proposed == "Aurora Vale" && !artist->overwrites);
    const md::ApplyResult ar = svc.apply(tp.proposals);  // no permission to overwrite: the file name is not a value
    CHECK(ar.applied == 5 && ar.batch_id > 0);
    CHECK(lib.track(untagged)->title == "Nightfall" && lib.track(untagged)->artist == "Aurora Vale" && lib.track(untagged)->album == "Dusk Tapes");
    CHECK(svc.undo(ar.batch_id).status == UndoStatus::Ok && lib.track(untagged)->title == "03 untitled take");
    // A title the file did carry is a value: it is not replaced.
    TrackEdit own;
    own.title = "My Own Name";
    lib.edit_track(untagged, own);
    tp = svc.propose({untagged}).front();
    for (const auto& p : tp.proposals) CHECK(p.field != "title");
    ident->known = false;
    CHECK(svc.propose({untagged}).front().status == md::Status::NoMatch);

    // DeckHand's settings into the tagger's file: nothing is written while everything is off.
    md::set_enabled(lib, false);
    std::string err;
    CHECK(md::sync_tagger_config(lib, t.dir.string(), &err) && !std::filesystem::exists(t.dir / "tagger" / "config.json"));
    lib.add_watch_folder(t.path("music"));
    md::set_auto_enabled(lib, true);
    CHECK(!md::auto_enabled(lib));  // the automatic fill needs the lookup itself
    md::set_enabled(lib, true);
    CHECK(md::auto_enabled(lib) && !md::acoustid_enabled(lib));
    CHECK(md::sync_tagger_config(lib, t.dir.string(), &err));
    md::TaggerConfig c;
    CHECK(md::load_tagger_config(md::tagger_dir(t.dir.string()) + "/config.json", c) && c.enabled && c.folders.size() == 1 && !c.acoustid);
    lib.set_setting(md::kSettingAcoustId, "1");
    CHECK(!md::acoustid_enabled(lib));  // no key yet
    lib.set_setting(md::kSettingAcoustIdKey, "k1");
    CHECK(md::acoustid_enabled(lib));
    md::set_enabled(lib, false);
    CHECK(md::sync_tagger_config(lib, t.dir.string(), &err));
    CHECK(md::load_tagger_config(md::tagger_dir(t.dir.string()) + "/config.json", c) && !c.enabled && c.acoustid && c.acoustid_key == "k1");
  }

  // ---- the running service and its local API ----
  {
    TempDir t("deckhand_test_tagger_service");
    const std::string dir = md::tagger_dir(t.dir.string());
    std::filesystem::create_directories(t.dir / "music" / "sub");
    std::filesystem::create_directories(t.dir / "music" / ".hidden");
    write_file(t.path("music/sub/one.mp3"), "x");
    write_file(t.path("music/notes.txt"), "x");
    write_file(t.path("music/.hidden/two.mp3"), "x");
    write_file(t.path("elsewhere.mp3"), "x");
    CHECK(md::list_audio_files(t.path("music")).size() == 1);  // by extension; hidden directories are skipped

    auto tr = std::make_shared<FakeTransport>();
    md::TaggerService::Parts parts;
    parts.transport = tr;
    parts.clock = std::make_shared<FakeClock>();
    parts.fpcalc = "/nonexistent/fpcalc";
    parts.hooks.read_tags = [](const std::string&, md::TrackQuery& q) {
      q.artist = "Aurora Vale";
      q.title = "Nightfall";
      q.duration_ms = 241000;
      return true;
    };
    std::int64_t ahead = 0;
    parts.hooks.now = [&] {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() + ahead;
    };
    md::TaggerService service(dir, parts);
    CHECK(service.tick(5).seen == 0 && tr->urls.empty());  // no settings file: off
    CHECK(service.status()["enabled"].as_bool(true) == false);

    md::TaggerConfig c;
    c.enabled = true;
    c.folders = {t.path("music")};
    CHECK(md::save_tagger_config(dir + "/config.json", c));
    const auto fresh = service.tick(5);  // the settings are read again; the file was written a moment ago
    CHECK(fresh.seen == 1 && fresh.waiting == 1 && fresh.looked_up == 0 && tr->urls.empty());
    ahead = 600;
    const auto pass = service.tick(5);
    CHECK(pass.looked_up == 1 && pass.matched == 1 && tr->urls.size() == 2);
    for (const std::string& u : tr->urls) CHECK(u.find("one.mp3") == std::string::npos && u.find("deckhand_test_tagger_service") == std::string::npos);  // no path is sent
    CHECK(std::filesystem::exists(dir + "/results.json") && std::filesystem::exists(dir + "/status.json"));
    CHECK(service.status()["stored"].as_int() == 1 && service.status()["matched"].as_int() == 1);
    CHECK(service.tick(5).looked_up == 0 && tr->urls.size() == 2);

    api::TokenStore tokens;
    api::TokenStore::Created reader, both;
    CHECK(tokens.create("reader", {"read"}, 0, {}, &reader) && tokens.create("both", {"read", "control"}, 0, {}, &both));
    api::ApiServer server(tokens, api::ApiConfig());
    std::string err;
    CHECK(service.add_routes(server, &err) && server.start(&err));
    const std::uint16_t port = server.port();
    service.set_port(port);
    CHECK(call(port, "GET", "/v1/tagger/status", "").status == 401);  // every route needs the token
    Http h = call(port, "GET", "/v1/tagger/status", reader.secret);
    CHECK(h.status == 200 && h.json()["port"].as_int() == port && h.json()["stored"].as_int() == 1);
    h = call(port, "GET", "/v1/tagger/results", reader.secret);
    CHECK(h.status == 200 && h.json()["results"].size() == 1);
    CHECK(h.json()["results"].at(0)["lookup"]["best"]["album"].as_string() == "Dusk Tapes");
    h = call(port, "GET", "/v1/tagger/results?path=" + url_encode(t.path("music/sub/one.mp3")), reader.secret);
    CHECK(h.status == 200 && h.json()["results"].size() == 1);
    h = call(port, "GET", "/v1/tagger/results?path=" + url_encode(t.path("music/none.mp3")), reader.secret);
    CHECK(h.status == 200 && h.json()["results"].size() == 0);
    h = call(port, "GET", "/v1/tagger/results?since=99999999999", reader.secret);
    CHECK(h.status == 200 && h.json()["results"].size() == 0);
    // Looking a file up on request: needs "control", a path and an audio file.
    const std::string body = "{\"path\":" + Json(t.path("elsewhere.mp3")).dump() + "}";
    CHECK(call(port, "POST", "/v1/tagger/lookup", reader.secret, body).status == 403);
    CHECK(call(port, "POST", "/v1/tagger/lookup", both.secret, "{}").status == 400);
    CHECK(call(port, "POST", "/v1/tagger/lookup", both.secret, "{\"path\":" + Json(t.path("music/notes.txt")).dump() + "}").status == 404);
    h = call(port, "POST", "/v1/tagger/lookup", both.secret, body);
    CHECK(h.status == 200 && h.json()["lookup"]["status"].as_string() == "ok" && tr->urls.size() == 4);
    CHECK(call(port, "GET", "/v1/tagger/results", reader.secret).json()["results"].size() == 2);
    // Switched off (by DeckHand, in the file): the next request sends nothing.
    c.enabled = false;
    CHECK(md::save_tagger_config(dir + "/config.json", c));
    CHECK(call(port, "POST", "/v1/tagger/lookup", both.secret, body).status == 403 && tr->urls.size() == 4);
    CHECK(service.tick(5).seen == 0);
    server.stop();
  }

  std::puts("metadata tagger ok");
  return 0;
}
