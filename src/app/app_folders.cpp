// Watched music folders: a folder dropped on the window, or chosen with "+" on the Folders row of the tree, is remembered
// (Library::watch_folders) and its audio files are added to the library. Every watched folder is scanned again when DeckHand
// starts and when it is opened in the tree, so files that appeared since then come in by themselves. Files that went away
// are left alone: their tracks stay in the library and show as missing. A new file that is one of those tracks (moved or
// renamed) takes over that entry instead of being added a second time.
#include <algorithm>
#include <filesystem>
#include <set>

#include "app_impl.hpp"
#include "deckhand/app/metadata_job.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/library/cloud.hpp"

namespace deckhand {

using namespace deckhand::detail;

namespace {
bool dir_within(const std::string& dir, const std::string& root) {
  return dir == root || (dir.size() > root.size() && dir.compare(0, root.size(), root) == 0 && (root.back() == '/' || dir[root.size()] == '/'));
}
std::string last_part(const std::string& dir) {
  const auto at = dir.find_last_of('/');
  return at == std::string::npos || at + 1 >= dir.size() ? dir : dir.substr(at + 1);
}
}  // namespace

std::int64_t App::add_track_file(Library& lib, const std::string& path, bool* fresh) {
  const auto existing = lib.track_id_for_path(path);
  if (fresh) *fresh = !existing;
  if (existing) {
    lib.record_fingerprint(*existing);  // tracks added by earlier versions get one the next time they are seen
    return *existing;
  }
  if (cloud_only(path)) {  // listed by its name; the rest follows when the file is here (finish_cloud_track)
    const std::u8string stem = utf8_path(path).stem().u8string();
    NewTrack t;
    t.path = path;
    t.title.assign(stem.begin(), stem.end());
    rows_dirty_ = true;
    return lib.upsert_track(t);
  }
  FileTags tags;
  read_file_tags(path, tags);
  if (const auto moved = lib.adopt_moved_file(path, tags.duration_ms)) {  // a file we already know, moved or renamed
    if (fresh) *fresh = false;
    rows_dirty_ = true;
    return *moved;
  }
  NewTrack t;
  t.path = path;
  if (tags.title.empty()) {
    const std::u8string stem = utf8_path(path).stem().u8string();
    t.title.assign(stem.begin(), stem.end());
  } else {
    t.title = tags.title;
  }
  t.artist = tags.artist;
  t.album = tags.album;
  t.duration_ms = tags.duration_ms;
  const std::int64_t id = lib.upsert_track(t);
  lib.record_fingerprint(id);
  rows_dirty_ = true;
  if (analyser_) analyser_->enqueue(id);
  return id;
}

// A track that was added while its file was only in the cloud, and whose file is here now.
bool App::finish_cloud_track(Library& lib, std::int64_t id, const std::string& path) {
  if (path_missing(path) || cloud_only(path)) return false;
  FileTags tags;
  read_file_tags(path, tags);
  NewTrack t;
  t.path = path;
  t.title = tags.title;
  t.artist = tags.artist;
  t.album = tags.album;
  t.duration_ms = tags.duration_ms;
  lib.fill_unread_track(id, t);
  lib.record_fingerprint(id);
  rows_dirty_ = true;
  return true;
}

void App::add_music_folder(const std::string& dir_in) {
  std::string dir = dir_in;
  for (char& c : dir)
    if (c == '\\') c = '/';
  while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  const bool fresh = lib_->add_watch_folder(dir);
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    disk_on_ = true;  // show the Folders source, where it appears once it holds a track
    rows_dirty_ = true;
  }
  set_status(T(fresh ? "folder.watching" : "folder.already", {{"name", last_part(dir)}}));
  sync_tagger();
  request_scan(dir);
}

void App::choose_music_folder() {
  std::string dir;
  if (choose_folder(T("folder.choose_title"), dir) && !dir.empty()) add_music_folder(dir);
}

void App::request_scan(const std::string& dir) {
  {
    std::lock_guard<std::mutex> lock(scan_mutex_);
    if (std::find(scan_requests_.begin(), scan_requests_.end(), dir) == scan_requests_.end()) scan_requests_.push_back(dir);
    if (scan_running_) return;  // the running job takes the request when it is done with its own
    scan_running_ = true;
  }
  post_kind(Job::ScanFolder);
}

// One slice of a scan: list what is new (first slice), then add a few files and queue itself again, so that a track being
// loaded to a deck never waits behind a large folder.
void App::scan_job(Library& lib) {
  if (scan_todo_.empty()) {
    std::vector<std::string> asked;
    {
      std::lock_guard<std::mutex> lock(scan_mutex_);
      asked.swap(scan_requests_);
    }
    const std::vector<std::string> watched = lib.watch_folders();
    std::set<std::string> roots;
    for (const std::string& dir : asked) {
      for (const std::string& w : watched) {
        if (dir.empty() || dir_within(w, dir)) roots.insert(w);  // everything, or the watched folders inside what was opened
        else if (dir_within(dir, w)) roots.insert(dir);          // a directory inside a watched folder: just that part
      }
    }
    std::set<std::string> seen;
    for (const std::string& root : roots) {
      try {
        for (std::string& f : lib.new_files_in(root, [this] { return quit_.load(); }))
          if (seen.insert(f).second) scan_todo_.push_back(std::move(f));
      } catch (const std::exception& e) {
        DH_LOG(Warn, "folder scan of %s failed: %s", root.c_str(), e.what());
      }
      for (const std::int64_t id : lib.unread_tracks_in(root)) {
        if (quit_.load()) break;
        try {
          const auto row = lib.track(id);
          if (row && finish_cloud_track(lib, id, row->path) && analyser_) analyser_->enqueue(id);
        } catch (const std::exception& e) {
          DH_LOG(Warn, "could not read track %lld: %s", static_cast<long long>(id), e.what());
        }
      }
    }
  }
  std::vector<std::int64_t> added;
  for (int n = 0; n < 20 && !scan_todo_.empty() && !quit_.load(); ++n) {
    try {
      bool fresh = false;
      const std::int64_t id = add_track_file(lib, scan_todo_.front(), &fresh);
      scan_added_ += fresh ? 1 : 0;
      if (fresh && !lib.unread_track(id)) added.push_back(id);  // one that is only in the cloud cannot be looked up yet
    } catch (const std::exception& e) {
      DH_LOG(Warn, "could not add %s: %s", scan_todo_.front().c_str(), e.what());
    }
    scan_todo_.pop_front();
  }
  // Automatic fill (docs/METADATA.md): the job drops them again unless both opt-ins are on.
  if (meta_ && !added.empty()) meta_->enqueue_auto(added);
  if (quit_.load()) scan_todo_.clear();
  bool more = !scan_todo_.empty();
  if (more) {
    set_status(T("folder.scanning", {{"count", static_cast<int>(scan_todo_.size())}}));
  } else {
    if (scan_added_ > 0) set_status(T("folder.scan_added", {{"count", scan_added_}}));
    scan_added_ = 0;
    rows_dirty_ = true;
    std::lock_guard<std::mutex> lock(scan_mutex_);
    more = !scan_requests_.empty() && !quit_.load();
    if (!more) scan_running_ = false;
  }
  if (more) post_kind(Job::ScanFolder);
}

}  // namespace deckhand
