// The stem service's model install, end to end, with local files in place of downloads (nothing is fetched):
// catalogue -> gates -> download hook -> SHA-256 check -> Demucs conversion -> manifest -> installed / usable -> remove.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "check.hpp"
#include "deckhand/app/stems_service.hpp"
#include "deckhand/stems/cache.hpp"
#include "deckhand/stems/stems.hpp"

namespace fs = std::filesystem;
using namespace deckhand;

namespace {
const StemModelRow* find_row(const std::vector<StemModelRow>& rows, const std::string& id) {
  for (const StemModelRow& r : rows)
    if (r.entry.id == id) return &r;
  return nullptr;
}

// Waits until the install worker leaves "running" (event-driven, no polling).
std::string wait_install(StemService& svc, std::mutex& m, std::condition_variable& cv, bool& finished) {
  std::unique_lock<std::mutex> lock(m);
  cv.wait_for(lock, std::chrono::minutes(10), [&] { return finished; });
  lock.unlock();
  return svc.install_state().state;
}

// Queues the first track of a run, as the app does, with a manifest whose model file and a track that do not exist: the
// job must fail, and no call may block. (The first enqueue used to wait for a lock its own thread held.)
void test_first_enqueue(const fs::path& data) {
  fs::create_directories(data / "models");
  std::ofstream(data / "models" / "demucs-htdemucs.dhstems.json")
      << R"({"format":"deckhand-stems-model/1","id":"demucs-htdemucs","name":"test","file":"none.onnx","licence":"test",)"
      << R"("source_url":"https://example.invalid/none","sha256":")" << std::string(64, '0')
      << R"(","sample_rate":44100,"segment_frames":343980,"overlap":0.25,"channels":2,"pipeline":"htdemucs-core",)"
      << R"("stems":["drums","bass","other","vocals"]})";
  std::promise<bool> done;
  std::future<bool> result = done.get_future();
  std::thread worker([&] {
    StemService svc(data.string(), DH_RESOURCE_DIR, [] { return false; });
    std::string error;
    std::uint64_t job = 0;
    bool ok = svc.enqueue(1, (data / "missing.wav").string(), "missing", job, error) == StemService::Result::Ok && job != 0;
    if (!ok) std::fprintf(stderr, "enqueue: %s\n", error.c_str());
    svc.pause();
    ok = ok && svc.status().user_paused;
    svc.resume();
    bool failed = false;
    for (int i = 0; i < 1000 && !failed; ++i) {
      for (const auto& j : svc.status().jobs) failed = failed || (j.id == job && j.state == stems::JobState::Failed);
      if (!failed) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    done.set_value(ok && failed);
  });
  if (result.wait_for(std::chrono::seconds(40)) != std::future_status::ready) {
    std::fprintf(stderr, "queueing a track blocked (deadlock in StemService)\n");
    std::_Exit(1);  // the blocked thread cannot be joined
  }
  worker.join();
  CHECK(result.get());
  fs::remove_all(data);
}
// Requests as the application makes them, with a tiny real model: what runs while a deck plays, one job per track,
// taking back the automatic ones, and what a row shows.
void test_requests(const fs::path& data) {
  fs::remove_all(data);
  fs::create_directories(data / "models");
  const fs::path model = data / "models" / "gain4.onnx";
  fs::copy_file(fs::path(DH_STEMS_TEST_DIR) / "gain4_bsct.onnx", model);
  std::string sha;
  CHECK(stems::sha256_file(model, sha));
  std::ofstream(data / "models" / "gain4.dhstems.json")
      << R"({"format":"deckhand-stems-model/1","id":"gain4","name":"test","file":"gain4.onnx","licence":"test","source_url":"test","sha256":")" << sha
      << R"(","sample_rate":44100,"segment_frames":4096,"channels":2,"input":{"name":"mix","layout":"BTC"},)"
      << R"("output":{"name":"stems","layout":"BSCT"},"stems":["drums","bass","other","vocals"]})";
  const auto write = [&](const char* name, float level) {
    stems::Audio a;
    a.sample_rate = 44100;
    a.l.assign(20000, level);
    a.r.assign(20000, -level);
    const fs::path p = data / name;
    std::string e;
    CHECK(stems::write_wav(p.string(), a, 16, &e));
    return p.string();
  };

  std::mutex m;
  std::condition_variable cv;
  std::set<std::int64_t> ready, failed, on_decks;
  bool playing = true;
  StemService svc(
      data.string(), DH_RESOURCE_DIR, [&] { std::lock_guard<std::mutex> l(m); return playing; },
      [&] { std::lock_guard<std::mutex> l(m); return std::vector<std::int64_t>(on_decks.begin(), on_decks.end()); });
  svc.set_ready_sink([&](std::int64_t id) { std::lock_guard<std::mutex> l(m); ready.insert(id); cv.notify_all(); });
  svc.set_failed_sink([&](std::int64_t id, const std::string&) { std::lock_guard<std::mutex> l(m); failed.insert(id); cv.notify_all(); });
  const auto wait_for = [&](std::set<std::int64_t>& set, std::int64_t id) {
    std::unique_lock<std::mutex> l(m);
    return cv.wait_for(l, std::chrono::seconds(60), [&] { return set.count(id) != 0; });
  };
  std::this_thread::sleep_for(std::chrono::milliseconds(700));  // one tick of the watcher: "a deck is playing"

  std::uint64_t a = 0, b = 0, c = 0, again = 0;
  std::string error;
  using Origin = StemService::Origin;
  using Kind = StemRowState::Kind;
  CHECK(svc.row_state(1).kind == Kind::None);
  CHECK(svc.enqueue(1, write("a.wav", 0.1f), "a", a, error, Origin::Auto) == StemService::Result::Ok);
  CHECK(svc.enqueue(2, write("b.wav", 0.2f), "b", b, error, Origin::Auto) == StemService::Result::Ok);
  CHECK(svc.enqueue(3, write("c.wav", 0.3f), "c", c, error) == StemService::Result::Ok);
  CHECK(svc.enqueue(3, write("c.wav", 0.3f), "c", again, error, Origin::Auto) == StemService::Result::Ok && again == c);
  CHECK(svc.row_state(1).kind == Kind::Queued && svc.row_state(3).kind == Kind::Queued);

  { std::lock_guard<std::mutex> l(m); on_decks = {1}; }  // track 1 goes onto a deck
  CHECK(wait_for(ready, 1));
  CHECK(svc.row_state(1).kind == Kind::Ready && !svc.stems_file(1).empty());
  CHECK(svc.row_state(2).kind == Kind::Queued && svc.row_state(3).kind == Kind::Queued);  // not on a deck: they wait

  svc.cancel_auto();  // the automatic setting was switched off: 2 goes, 3 was asked for
  CHECK(svc.row_state(2).kind == Kind::None && svc.row_state(3).kind == Kind::Queued);
  { std::lock_guard<std::mutex> l(m); playing = false; }
  CHECK(wait_for(ready, 3));
  CHECK(svc.row_state(3).kind == Kind::Ready && svc.stems_file(2).empty());

  CHECK(svc.enqueue(4, (data / "gone.wav").string(), "gone", a, error) == StemService::Result::Ok);
  CHECK(wait_for(failed, 4));
  CHECK(svc.row_state(4).kind == Kind::Failed && !svc.row_state(4).error.empty());
}

void test_model_choice(const fs::path& data) {
  CHECK(pick_stem_model({}, "x").empty());
  CHECK(pick_stem_model({"a", "demucs-htdemucs", "demucs-htdemucs-ft"}, "") == "demucs-htdemucs");
  CHECK(pick_stem_model({"a", "demucs-htdemucs", "demucs-htdemucs-ft"}, "demucs-htdemucs-ft") == "demucs-htdemucs-ft");
  CHECK(pick_stem_model({"a", "demucs-htdemucs"}, "removed") == "demucs-htdemucs");
  CHECK(pick_stem_model({"b", "c"}, "") == "b");

  // Two hand-added models in the folder, and one manifest DeckHand must refuse with a reason.
  fs::remove_all(data);
  fs::create_directories(data / "models");
  std::string sha;
  for (const char* id : {"first", "second"}) {
    const fs::path model = data / "models" / (std::string(id) + ".onnx");
    fs::copy_file(fs::path(DH_STEMS_TEST_DIR) / "gain4_bsct.onnx", model);
    CHECK(stems::sha256_file(model, sha));
    std::ofstream(data / "models" / (std::string(id) + ".dhstems.json"))
        << R"({"format":"deckhand-stems-model/1","id":")" << id << R"(","file":")" << id << R"(.onnx","licence":"test","source_url":"https://example.org/","sha256":")"
        << sha << R"(","sample_rate":44100,"segment_frames":4096,"input":{"name":"mix","layout":"BTC"},)"
        << R"("output":{"name":"stems","layout":"BSCT"},"stems":["drums","bass","other","vocals"]})";
  }
  std::ofstream(data / "models" / "broken.dhstems.json") << R"({"format":"deckhand-stems-model/1","id":"broken"})";
  StemService svc(data.string(), DH_RESOURCE_DIR, [] { return false; });
  std::vector<std::string> problems;
  const auto local = svc.local_models(&problems);
  CHECK(local.size() == 2 && local[0].id == "first" && local[0].file_present);
  CHECK(problems.size() == 1 && problems[0].find("broken.dhstems.json: ") == 0);
  CHECK(fs::is_directory(svc.models_folder()));
  CHECK(svc.model_in_use() == "first");

  std::mutex m;
  std::condition_variable cv;
  int ready = 0;
  svc.set_ready_sink([&](std::int64_t) {
    { std::lock_guard<std::mutex> l(m); ++ready; cv.notify_all(); }
    // Stay inside the finished job for a while: the next request arrives before the queue has let go of it.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  });
  const auto wait_for = [&](int n) {
    std::unique_lock<std::mutex> l(m);
    return cv.wait_for(l, std::chrono::seconds(60), [&] { return ready >= n; });
  };
  stems::Audio a;
  a.sample_rate = 44100;
  a.l.assign(20000, 0.1f);
  a.r.assign(20000, -0.1f);
  const fs::path wav = data / "a.wav";
  std::string error;
  CHECK(stems::write_wav(wav.string(), a, 16, &error));
  std::uint64_t job = 0;
  CHECK(svc.enqueue(1, wav.string(), "a", job, error) == StemService::Result::Ok);
  CHECK(wait_for(1));
  CHECK(svc.has_current_stems(1) && svc.track(1).model == "first");

  svc.set_model("second");  // the old stems stay playable but are no longer the chosen model's
  CHECK(svc.model_in_use() == "second" && !svc.has_current_stems(1) && !svc.stems_file(1).empty());
  CHECK(!svc.model_switch_pending());  // nothing is waiting, so the new choice starts at once
  CHECK(svc.enqueue(1, wav.string(), "a", job, error) == StemService::Result::Ok);
  CHECK(wait_for(2));
  CHECK(svc.has_current_stems(1) && svc.track(1).model == "second");
  svc.set_model("");  // automatic: any model's stems will do
  CHECK(svc.has_current_stems(1));
}
}  // namespace

int main() {
  const fs::path data = fs::temp_directory_path() / "deckhand_test_stems_service";
  fs::remove_all(data);
  fs::create_directories(data);
  StemService svc(data.string(), DH_RESOURCE_DIR, [] { return false; });

  // Both Demucs catalogue entries are installable through the same converter.
  const auto rows = svc.models();
  const StemModelRow* single = find_row(rows, "demucs-htdemucs");
  const StemModelRow* bag = find_row(rows, "demucs-htdemucs-ft");
  CHECK(single && bag);
  CHECK(single->entry.kind == "demucs" && single->entry.install_supported && single->entry.files.size() == 1);
  CHECK(bag->entry.kind == "demucs" && bag->entry.install_supported && bag->entry.files.size() == 4);

  std::string error;
  CHECK(svc.install("no-such-model", true, error) == StemService::Result::NotFound);
  if (!svc.available()) {
    std::printf("stems disabled in this build: install checks skipped\n");
    fs::remove_all(data);
    return 0;
  }
  CHECK(svc.install("demucs-htdemucs", false, error) == StemService::Result::NeedLicence);
  test_first_enqueue(fs::temp_directory_path() / "deckhand_test_stems_enqueue");
  test_requests(fs::temp_directory_path() / "deckhand_test_stems_requests");
  test_model_choice(fs::temp_directory_path() / "deckhand_test_stems_choice");
  fs::remove_all(fs::temp_directory_path() / "deckhand_test_stems_requests");

  // A recipe combines installed models: with its parts missing the install is refused (409), naming what is missing.
  const auto recipe_rows = svc.models();
  const StemModelRow* recipe = find_row(recipe_rows, "recipe-roformer-demucs");
  CHECK(recipe && recipe->entry.kind == "recipe" && recipe->entry.files.empty() && recipe->entry.requires_ids.size() == 2);
  error.clear();
  CHECK(svc.install("recipe-roformer-demucs", true, error) == StemService::Result::Refused);
  CHECK(error.find("melband-roformer-vocals") != std::string::npos && error.find("demucs-htdemucs") != std::string::npos);
  CHECK(!find_row(svc.models(), "recipe-roformer-demucs")->installed);

  std::mutex m;
  std::condition_variable cv;
  bool finished = false;
  svc.set_event_sink([&](const std::string& type, const std::string&, const std::string& state, float, const std::string&) {
    if (type != "stems.install" || state == "running") return;
    std::lock_guard<std::mutex> lock(m);
    finished = true;
    cv.notify_all();
  });
  const auto reset = [&] {
    std::lock_guard<std::mutex> lock(m);
    finished = false;
  };

  // A download that delivers the wrong bytes is refused by the hash check, and nothing is left installed.
  int calls = 0;
  svc.set_downloader([&](const std::string&, const fs::path& dest, std::uint64_t expected, const std::function<void(std::uint64_t)>& cb,
                         const std::atomic<bool>*, std::string*) {
    ++calls;
    std::ofstream(dest, std::ios::binary) << std::string(static_cast<std::size_t>(expected < 4096 ? expected : 4096), 'x');
    if (cb) cb(expected);
    return true;
  });
  reset();
  CHECK(svc.install("demucs-htdemucs", true, error) == StemService::Result::Ok);
  CHECK(wait_install(svc, m, cv, finished) == "failed");
  CHECK(calls >= 1 && !svc.install_state().error.empty());
  CHECK(!find_row(svc.models(), "demucs-htdemucs")->usable);

  // The real checkpoints, copied from third_party/models in place of the download (skipped when they are not there).
  const fs::path ckdir = fs::path(DH_STEMS_MODELS_DIR) / "demucs";
  const auto local = [&](const std::string& url, const fs::path& dest, std::uint64_t, const std::function<void(std::uint64_t)>& cb,
                         const std::atomic<bool>*, std::string*) {
    const fs::path src = ckdir / fs::path(url).filename();
    if (!fs::exists(src)) return false;
    fs::copy_file(src, dest, fs::copy_options::overwrite_existing);
    if (cb) cb(fs::file_size(dest));
    return true;
  };
  const auto have_all = [&](const StemModelRow& r) {
    for (const auto& f : r.entry.files)
      if (!fs::exists(ckdir / fs::path(f.url).filename())) return false;
    return true;
  };
  const auto run_install = [&](const std::string& id) {
    svc.set_downloader(local);
    reset();
    CHECK(svc.install(id, true, error) == StemService::Result::Ok);
    const std::string state = wait_install(svc, m, cv, finished);
    if (state != "done") std::fprintf(stderr, "install %s: %s\n", id.c_str(), svc.install_state().error.c_str());
    CHECK(state == "done");
    const StemModelRow* row = find_row(svc.models(), id);
    CHECK(row && row->installed && row->usable);
    CHECK(svc.remove(id));
    CHECK(!find_row(svc.models(), id)->installed);
  };
  if (have_all(*single)) run_install("demucs-htdemucs");
  else std::printf("  (htdemucs checkpoint not downloaded: full install skipped)\n");
  // The four-checkpoint bag converts four 160 MB models: only with DH_STEMS_FULL_INSTALL=1.
  if (std::getenv("DH_STEMS_FULL_INSTALL") && have_all(*bag)) run_install("demucs-htdemucs-ft");

  fs::remove_all(data);
  std::printf("test_stems_service passed\n");
  return 0;
}
