// Files that are not on this computer: a worker of its own copies them here (local_sync), so loading tracks never waits
// for a copy; with local.auto on the same worker looks for new ones by itself. The track list marks such files, the
// playlist tree marks the lists that hold one.
#include "app_impl.hpp"

#include "deckhand/app/local_sync.hpp"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#include <chrono>
#include <cstdlib>
#include <filesystem>

namespace deckhand {

namespace ls = local_sync;

std::string App::local_folder(Library& lib) {
  const std::string set = lib.setting("local.folder");
  if (!set.empty()) return set;
#if defined(__APPLE__) && TARGET_OS_IPHONE
  // In Documents, which the Files app shows; HOME/Music is inside the app's container, out of sight.
  return (std::filesystem::path(data_dir_) / "Local").string();
#else
#ifdef _WIN32
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  return (std::filesystem::path(home ? home : data_dir_.c_str()) / "Music" / "DeckHand" / "Local").make_preferred().string();
#endif
}

void App::local_start() {
  local_thread_ = std::thread([this] { local_main(); });
}

void App::local_stop() {  // quit_ is set
  local_cv_.notify_all();
  if (local_thread_.joinable()) local_thread_.join();
}

// The tracks the automatic step looks after: the playlists and folders kept here (mode "playlists"), else everything.
std::vector<TrackRow> App::local_candidates(Library& lib) {
  if (ls::parse_mode(lib.setting("local.mode")) != ls::Mode::Playlists) return lib.tracks(0, "");
  std::vector<TrackRow> out;
  std::set<std::int64_t> seen;
  const std::vector<PlaylistNode> nodes = lib.playlists();
  for (const std::int64_t pid : ls::kept_playlists(lib)) {
    bool folder = false;
    for (const PlaylistNode& n : nodes) folder = folder || (n.id == pid && n.is_folder);
    for (const std::int64_t id : folder ? lib.folder_track_ids(pid, "") : lib.playlist_track_ids(pid)) {
      if (!seen.insert(id).second) continue;
      if (const auto row = lib.track(id)) out.push_back(*row);
    }
  }
  return out;
}

void App::local_main() {
  Library lib(data_dir_ + "/library.db");  // own connection
  int done = 0, failed = 0;
  bool manual = false;
  while (!quit_) {
    std::int64_t id = 0;
    {
      std::unique_lock<std::mutex> lock(local_mu_);
      if (local_queue_.empty()) {
        if (done + failed > 0 && (manual || done > 0)) {  // a run ended: say what came of it
          set_status(failed > 0 ? T("status.local_done_failed", {{"count", done}, {"failed", failed}}) : T("status.local_done", {{"count", done}}));
          rows_dirty_ = true;
        }
        done = failed = 0;
        manual = false;
        local_left_ = 0;
        local_cv_.wait_for(lock, std::chrono::seconds(30), [this] { return quit_.load() || !local_queue_.empty(); });
        if (quit_) return;
        if (local_queue_.empty()) {  // the automatic step: what is not here yet and can be read now
          lock.unlock();
          if (lib.setting("local.auto", "0") == "1") {
            std::vector<std::int64_t> found;
            std::error_code ec;
            for (const TrackRow& t : local_candidates(lib))
              if (!ls::is_local(t.path) && std::filesystem::exists(t.path, ec)) found.push_back(t.id);
            lock.lock();
            for (const std::int64_t f : found)
              if (!local_failed_.count(f)) local_queue_.push_back(f);
            local_left_ = static_cast<int>(local_queue_.size());
          }
          continue;
        }
      }
      id = local_queue_.front();
      local_queue_.pop_front();
      local_left_ = static_cast<int>(local_queue_.size()) + 1;
      manual = manual || local_manual_;
      local_manual_ = false;
    }
    const bool keep = ls::parse_mode(lib.setting("local.mode")) != ls::Mode::Move;
    ls::Result r;
    try {
      r = ls::make_local(lib, id, local_folder(lib), keep);
    } catch (const std::exception& e) {
      r.status = ls::Result::Status::CopyFailed;
      r.detail = e.what();
    }
    if (r.ok()) {
      ++done;
      rows_dirty_ = true;
    } else if (r.status == ls::Result::Status::NoSpace) {  // the rest would fail the same way
      std::lock_guard<std::mutex> lock(local_mu_);
      for (const std::int64_t q : local_queue_) local_failed_.insert(q);
      local_failed_.insert(id);
      local_queue_.clear();
      set_status(T("status.local_no_space", {{"folder", r.detail}}));
      done = failed = 0;
    } else if (r.status != ls::Result::Status::AlreadyLocal) {
      DH_LOG(Warn, "track %lld not copied to this computer: %s", static_cast<long long>(id), r.detail.c_str());
      std::lock_guard<std::mutex> lock(local_mu_);
      local_failed_.insert(id);  // not tried again by the automatic step until asked for by hand
      ++failed;
    }
  }
}

void App::request_local(const std::vector<std::int64_t>& ids) {
  int queued = 0;
  {
    std::lock_guard<std::mutex> lock(local_mu_);
    for (const std::int64_t id : ids) {
      local_failed_.erase(id);
      if (std::find(local_queue_.begin(), local_queue_.end(), id) != local_queue_.end()) continue;
      local_queue_.push_back(id);
      ++queued;
    }
    local_manual_ = true;
    local_left_ = static_cast<int>(local_queue_.size());
  }
  local_cv_.notify_all();
  if (queued > 0) set_status(T("status.local_queued", {{"count", queued}}));
}

// Every file of a playlist or folder of the tree that is not here (browse_mutex_ held by the caller).
void App::request_local_list(std::int64_t id, bool folder) {
  std::vector<std::int64_t> want;
  for (const std::int64_t t : folder ? lib_->folder_track_ids(id, "") : lib_->playlist_track_ids(id))
    if (const auto row = lib_->track(t); row && track_remote(*row)) want.push_back(t);
  if (want.empty()) set_status(T("status.local_nothing"));
  else request_local(want);
}

bool App::track_remote(const TrackRow& t) {
  const std::string dir = std::filesystem::path(t.path).parent_path().string();
  auto it = remote_dir_.find(dir);
  if (it == remote_dir_.end()) it = remote_dir_.emplace(dir, !ls::is_local(t.path)).first;
  return it->second;
}

// Called when the rows are refreshed: which playlists hold a file that is not here.
void App::local_refresh_marks() {
  remote_dir_.clear();
  remote_lists_.clear();
  std::set<std::int64_t> remote;
  for (const TrackRow& t : lib_->tracks(0, ""))
    if (track_remote(t)) remote.insert(t.id);
  if (remote.empty()) return;
  for (const PlaylistNode& n : lib_->playlists()) {
    if (n.is_folder) continue;
    for (const std::int64_t id : lib_->playlist_track_ids(n.id))
      if (remote.count(id)) {
        remote_lists_.insert(n.id);
        break;
      }
  }
}

// The mark of a file that is not on this computer: a small drive.
void App::draw_remote_mark(float x, float y, Color c) {
  dl_.rrect_outline(x, y + 3, 10, 7, 2, c);
  dl_.rect(x + 6, y + 6, 2, 1.5f, c);
}

// Settings, Library: where the copies go, which of the three ways is used, and the automatic step.
void App::draw_local_settings(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  ui_heading(x, y, T("settings.local"));
  y += 18;
  const ls::Mode mode = ls::parse_mode(sv_["local.mode"]);
  const ls::Mode modes[] = {ls::Mode::Copy, ls::Mode::Move, ls::Mode::Playlists};
  const char* const names[] = {"settings.local_copy", "settings.local_move", "settings.local_playlists"};
  const char* const hints[] = {"settings.local_copy_hint", "settings.local_move_hint", "settings.local_playlists_hint"};
  const float bw = (rw - 8) / 3;
  int cur = 0;
  for (int i = 0; i < 3; ++i) {
    if (modes[i] == mode) cur = i;
    if (ui_button({x + (bw + 4) * static_cast<float>(i), y, bw, 24}, T(names[i]), modes[i] == mode) && modes[i] != mode) {
      sv_["local.mode"] = ls::mode_name(modes[i]);
      save_setting("local.mode", sv_["local.mode"]);
    }
  }
  y += 28;
  dl_.text(x, y, skin_->fit(T(hints[cur]), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 20;
  const bool automatic = sv_["local.auto"] == "1";
  if (ui_toggle({x, y, rw, 24}, T("settings.local_auto"), automatic)) {
    sv_["local.auto"] = automatic ? "0" : "1";
    save_setting("local.auto", sv_["local.auto"]);
    {
      std::lock_guard<std::mutex> lock(local_mu_);
      local_failed_.clear();
    }
  }
  y += 28;
  dl_.text(x, y + 5, skin_->fit(T("settings.local_folder", {{"folder", local_folder(*lib_)}}), 11, 0, rw - 132), 11, th.text, Align::Left, rw - 132);
  if (ui_button({x + rw - 124, y, 124, 24}, T("settings.local_choose"))) {
    std::string picked;
    if (choose_folder(T("settings.local_choose"), picked) && !picked.empty()) {
      sv_["local.folder"] = picked;
      save_setting("local.folder", picked);
    }
  }
  y += 28;
  const float hw = (rw - 4) / 2;
  if (ui_button({x, y, hw, 24}, T("settings.local_all_now"))) {
    std::vector<std::int64_t> ids;
    for (const TrackRow& t : lib_->tracks(0, ""))
      if (track_remote(t) && !file_missing(t)) ids.push_back(t.id);
    if (ids.empty()) set_status(T("status.local_nothing"));
    else request_local(ids);
  }
  if (ui_button({x + hw + 4, y, hw, 24}, T("settings.local_release"))) {  // the copies made to be given up again
    int back = 0, kept = 0;
    for (const TrackRow& t : lib_->tracks(0, "")) {
      if (!ls::is_linked(*lib_, t.id)) continue;
      if (ls::restore_origin(*lib_, t.id, true).ok()) ++back;
      else ++kept;
    }
    rows_dirty_ = true;
    set_status(T("status.local_released", {{"count", back}, {"kept", kept}}));
  }
  y += 28;
  const int left = local_left_.load();
  if (left > 0) {
    dl_.text(x, y, T("settings.local_working", {{"count", left}}), 11, th.accent, Align::Left, rw);
    y += 18;
  }
  y += 8;
}

}  // namespace deckhand
