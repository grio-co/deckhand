// The application side of the metadata fill: the opt-in gate, the worker thread with progress and cancel, review, apply as one journal
// batch with source "metadata", and undo. The transport and clock are canned: nothing here can reach the network.
#include <atomic>
#include <functional>
#include <mutex>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/app/metadata_job.hpp"
#include "deckhand/library/library.hpp"
#include "deckhand/metadata/tagger.hpp"

using namespace deckhand;

namespace {

struct FakeClock : metadata::Clock {
  std::int64_t t = 100000;
  std::int64_t now_ms() override { return t; }
  void sleep_ms(std::int64_t ms) override { t += ms; }
};

struct FakeTransport : metadata::Transport {
  std::mutex m;
  std::vector<std::string> urls, agents;
  std::function<void()> on_first;  // runs inside the first request (to cancel mid-lookup)
  metadata::HttpResponse get(const metadata::HttpRequest& r) override {
    {
      std::lock_guard<std::mutex> lock(m);
      urls.push_back(r.url);
      agents.push_back(r.user_agent);
    }
    if (on_first) {
      auto f = std::move(on_first);
      on_first = nullptr;
      f();
    }
    metadata::HttpResponse x;
    x.status = 200;
    if (r.url.find("/recording?") != std::string::npos)
      x.body = R"J({"count":1,"offset":0,"recordings":[{"id":"aaaaaaaa-0000-0000-0000-000000000001","score":100,"title":"Nightfall","length":241000,
  "artist-credit":[{"name":"Aurora Vale","artist":{"name":"Aurora Vale"}}],"tags":[{"count":2,"name":"house"}],
  "releases":[{"id":"rel-orig","title":"Dusk Tapes","status":"Official","date":"2016-03-09","release-group":{"primary-type":"Album","secondary-types":[]}}]}]})J";
    else
      x.body = R"J({"id":"rel-orig","title":"Dusk Tapes","status":"Official","date":"2016-03-09","genres":[{"count":5,"name":"house"}]})J";
    return x;
  }
};

struct Env {
  std::filesystem::path dir;
  std::string db;
  std::shared_ptr<FakeClock> clock = std::make_shared<FakeClock>();
  std::shared_ptr<FakeTransport> tr = std::make_shared<FakeTransport>();
  std::unique_ptr<Library> lib;
  explicit Env(const char* name) {
    dir = std::filesystem::temp_directory_path() / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    db = (dir / "library.db").string();
    lib = std::make_unique<Library>(db);
  }
  ~Env() {
    lib.reset();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  std::int64_t add(const char* file, const char* title, const char* artist) {
    NewTrack t;
    t.path = (dir / file).string();
    t.title = title;
    t.artist = artist;
    t.duration_ms = 241000;
    return lib->upsert_track(t);
  }
};

}  // namespace

int main() {
  {
    Env e("deckhand_test_metadata_job");
    const auto a = e.add("a.mp3", "Nightfall", "Aurora Vale");
    const auto b = e.add("b.mp3", "Nightfall", "Aurora Vale");
    MetadataJob job(e.db, e.tr, e.clock);
    // off by default: refused, no request
    CHECK(!job.enabled());
    std::string err;
    CHECK(!job.start({a}, {}, err) && !err.empty() && e.tr->urls.empty());
    CHECK(!job.status().enabled);
    // on: a lookup runs on the worker thread and ends with proposals; nothing is written yet
    job.set_enabled(true);
    CHECK(job.enabled() && job.status().enabled);
    CHECK(job.start({a, b}, {}, err));
    job.wait();
    const auto st = job.status();
    CHECK(!st.running && st.done == 2 && st.total == 2);
    const auto res = job.results();
    CHECK(res.size() == 2 && res[0].status == metadata::Status::Ok && !res[0].rows.empty());
    for (const auto& ag : e.tr->agents) CHECK(ag.rfind("DeckHand/", 0) == 0 && ag.find(' ') == std::string::npos && ag.find("http") == std::string::npos);
    CHECK(e.lib->track(a)->album.empty());
    // review: reject the first track's album, accept the rest
    CHECK(job.set_accepted(a, "album", false));
    CHECK(!job.set_accepted(a, "nonsense", true));
    metadata::ApplyResult ar;
    CHECK(job.apply(false, ar, err));
    CHECK(ar.applied > 0 && ar.batch_id > 0);
    CHECK(e.lib->track(a)->album.empty() && e.lib->track(b)->album == "Dusk Tapes");
    bool seen = false;
    for (const auto& r : e.lib->recent_edits(20)) seen = seen || r.source == "metadata";
    CHECK(seen);
    CHECK(job.status().last_batch == ar.batch_id);
    // undo restores the batch
    UndoResult ur;
    CHECK(job.undo_last(ur, err) && ur.status == UndoStatus::Ok);
    CHECK(e.lib->track(b)->album.empty());
    CHECK(!job.undo_last(ur, err));  // nothing more to undo
    // turning it off refuses a new lookup
    job.set_enabled(false);
    CHECK(!job.start({a}, {}, err));
  }
  {
    // cancel in the middle: the track being looked up finishes, the rest are marked cancelled
    Env e("deckhand_test_metadata_job_cancel");
    std::vector<std::int64_t> ids;
    for (int i = 0; i < 3; ++i) ids.push_back(e.add(("t" + std::to_string(i) + ".mp3").c_str(), "Nightfall", "Aurora Vale"));
    MetadataJob job(e.db, e.tr, e.clock);
    job.set_enabled(true);
    e.tr->on_first = [&] { job.cancel(); };
    std::string err;
    CHECK(job.start(ids, {}, err));
    job.wait();
    const auto res = job.results();
    CHECK(res.size() == 3 && res[2].status == metadata::Status::Cancelled);
    CHECK(!job.status().running);
    metadata::ApplyResult ar;
    CHECK(job.apply(false, ar, err));  // what was found can still be applied
  }
  // ---- automatic fill: tracks a watched folder brought in ----
  {
    Env e("deckhand_test_metadata_job_auto");
    const auto a = e.add("a.mp3", "Nightfall", "Aurora Vale");
    const auto b = e.add("b.mp3", "Nightfall", "Aurora Vale");
    MetadataJob job(e.db, e.tr, e.clock);
    // everything off: queued tracks are dropped and nothing is sent
    job.enqueue_auto({a});
    job.wait();
    CHECK(e.tr->urls.empty() && e.lib->track(a)->album.empty());
    // the automatic fill alone is not enough: the lookup itself is still off
    job.set_auto_enabled(true);
    job.enqueue_auto({a});
    job.wait();
    CHECK(e.tr->urls.empty() && !job.status().auto_on && e.lib->track(a)->album.empty());
    job.set_enabled(true);
    CHECK(job.status().auto_on);
    // a sure match fills the empty fields by itself
    const std::uint64_t changes = job.changes();
    job.enqueue_auto({a, b});
    job.wait();
    CHECK(e.lib->track(a)->album == "Dusk Tapes" && e.lib->track(b)->album == "Dusk Tapes" && e.lib->track(a)->genre == "House");
    MetadataJob::Status st = job.status();
    CHECK(st.auto_filled == 6 && st.auto_waiting == 0 && !st.running && st.last_batch > 0 && job.changes() > changes);
    CHECK(job.results().empty());  // nothing left to review
    bool journalled = false;
    for (const auto& ed : e.lib->recent_edits(20)) journalled = journalled || (ed.source == "metadata" && ed.batch_id == st.last_batch);
    CHECK(journalled);
    // ... and is undone like any other batch
    UndoResult ur;
    std::string err;
    CHECK(job.undo_last(ur, err) && ur.status == UndoStatus::Ok && e.lib->track(a)->album.empty() && e.lib->track(b)->album.empty());

    // a match that is good but not sure (the length is 4.5 s off) changes nothing: it waits in the review list
    NewTrack nt;
    nt.path = (e.dir / "c.mp3").string();
    nt.title = "Nightfall";
    nt.artist = "Aurora Vale";
    nt.duration_ms = 245500;
    const auto c = e.lib->upsert_track(nt);
    job.enqueue_auto({c});
    job.wait();
    CHECK(e.lib->track(c)->album.empty());
    auto res = job.results();
    CHECK(res.size() == 1 && res[0].track_id == c && res[0].confidence >= 0.8 && res[0].confidence < metadata::kAutoApplyConfidence);
    metadata::ApplyResult ar;
    CHECK(job.apply(false, ar, err) && ar.applied == 3 && e.lib->track(c)->album == "Dusk Tapes");

    // sure of the recording, but the track already names another album: the year and genre on offer are that other
    // release's, so nothing is written by itself
    nt.path = (e.dir / "other-album.mp3").string();
    nt.duration_ms = 241000;
    nt.album = "Greatest Hits";
    const auto oa = e.lib->upsert_track(nt);
    job.enqueue_auto({oa});
    job.wait();
    CHECK(e.lib->track(oa)->genre.empty() && e.lib->track(oa)->album == "Greatest Hits");
    res = job.results();
    const MetadataJob::Track* waiting = nullptr;
    for (const auto& t : res)
      if (t.track_id == oa) waiting = &t;
    CHECK(waiting && !waiting->rows.empty());
    CHECK(waiting->confidence >= metadata::kAutoApplyConfidence);  // sure enough to be written, were it the same release
    // the same album, written a little differently, is the same release
    nt.path = (e.dir / "same-album.mp3").string();
    nt.album = "dusk tapes";
    const auto sa = e.lib->upsert_track(nt);
    job.enqueue_auto({sa});
    job.wait();
    CHECK(e.lib->track(sa)->genre == "House" && e.lib->track(sa)->album == "dusk tapes");
    job.clear();
    nt.album.clear();

    // an answer the background tagger stored for the same file is used without a request
    nt.path = (e.dir / "d.mp3").string();
    nt.duration_ms = 241000;
    const auto d = e.lib->upsert_track(nt);
    {
      std::FILE* f = std::fopen(nt.path.c_str(), "wb");
      CHECK(f);
      std::fputs("audio", f);
      std::fclose(f);
    }
    metadata::StoredLookup stored;
    metadata::FileInfo fi;
    CHECK(metadata::file_info(nt.path, fi));
    stored.path = fi.path;
    stored.size = fi.size;
    stored.mtime = fi.mtime;
    stored.lookup.status = metadata::Status::Ok;
    stored.lookup.confidence = 0.97;
    stored.lookup.provider = "MusicBrainz";
    stored.lookup.best.title = "Nightfall";
    stored.lookup.best.artist = "Aurora Vale";
    stored.lookup.best.album = "Stored Album";
    stored.lookup.best.year = 2011;
    const std::string tagger = metadata::tagger_dir(e.dir.string());
    metadata::ResultStore store(tagger + "/results.json");
    store.put(stored);
    CHECK(store.save(&err));
    job.set_tagger_dir(tagger);
    const std::size_t sent = e.tr->urls.size();
    job.enqueue_auto({d});
    job.wait();
    CHECK(e.tr->urls.size() == sent && e.lib->track(d)->album == "Stored Album");
    // the file changed since the tagger looked: its answer is for another file, so the track is looked up
    {
      std::FILE* f = std::fopen(nt.path.c_str(), "wb");
      CHECK(f);
      std::fputs("other audio, longer", f);
      std::fclose(f);
    }
    nt.path = (e.dir / "e.mp3").string();
    const auto e2 = e.lib->upsert_track(nt);
    stored.path = nt.path;  // stored under e.mp3, with d.mp3's old size: e.mp3 does not exist, so it cannot match
    store.put(stored);
    CHECK(store.save(&err));
    job.enqueue_auto({e2});
    job.wait();
    CHECK(e.tr->urls.size() == sent + 2 && e.lib->track(e2)->album == "Dusk Tapes");

    // switched off again: what is queued is dropped
    job.set_auto_enabled(false);
    const auto g = e.add("g.mp3", "Nightfall", "Aurora Vale");
    const std::size_t sent2 = e.tr->urls.size();
    job.enqueue_auto({g});
    job.wait();
    CHECK(e.tr->urls.size() == sent2 && e.lib->track(g)->album.empty() && !job.status().auto_on);
    // a lookup the user asks for still works while the automatic fill is off
    CHECK(job.start({g}, {}, err));
    job.wait();
    CHECK(job.results().size() == 1 && job.results()[0].status == metadata::Status::Ok);
  }
  std::puts("metadata job ok");
  return 0;
}
