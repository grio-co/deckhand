// Library backups: the day's copy and the health check at start, and the Settings section that lists the copies and asks for
// one to be restored. Restoring happens at the next start (deckhand/library/backup.hpp), when nothing has the library open.
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>

#include "app_impl.hpp"

namespace deckhand {

using namespace deckhand::detail;

namespace {
constexpr std::size_t kShown = 8;

// "2026-12-31 14:05" (local time) of a copy, from the file.
std::string when(const std::string& path) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const auto written = fs::last_write_time(fs::path(std::u8string(path.begin(), path.end())), ec);
  if (ec) return {};
  const auto sys = std::chrono::system_clock::now() +
                   std::chrono::duration_cast<std::chrono::system_clock::duration>(written - fs::file_time_type::clock::now());
  const std::time_t t = std::chrono::system_clock::to_time_t(sys);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char out[32];
  std::strftime(out, sizeof out, "%Y-%m-%d %H:%M", &tm);
  return out;
}
}  // namespace

void App::start_backup_job(bool startup, bool manual) {
  if (backup_future_.valid()) {
    if (backup_future_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;  // one at a time
    take_backup_list();
  }
  const std::string db = data_dir_ + "/library.db";
  backup_future_ = std::async(std::launch::async, [this, db, startup, manual] {
    try {
      if (startup) {
        const std::string problem = library_problem(db);
        if (!problem.empty()) {
          DH_LOG(Error, "library check failed: %s", problem.c_str());
          set_status(T("backup.damaged"));
        } else {
          daily_backup(db);
        }
      }
      if (manual) {
        backup_library(db, "manual");
        set_status(T("backup.done"));
      }
    } catch (const std::exception& e) {
      DH_LOG(Warn, "library backup failed: %s", e.what());
      set_status(T("backup.failed", {{"message", std::string(e.what())}}));
    }
    BackupList list;
    list.copies = library_backups(db);
    if (list.copies.size() > kShown) list.copies.resize(kShown);
    list.pending = pending_restore(db);
    return list;
  });
}

void App::take_backup_list() {
  if (!backup_future_.valid() || backup_future_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
  backups_ = backup_future_.get();
  backups_loaded_ = true;
}

void App::draw_backup_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  const std::string db = data_dir_ + "/library.db";
  take_backup_list();
  ui_heading(x, y, T("backup.title"));
  y += 18;
  dl_.text(x, y, skin_->fit(T("backup.hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 20;
  const bool busy = backup_future_.valid();
  if (ui_button({x, y, 200, 24}, T(busy ? "backup.working" : "backup.now"), busy) && !busy) start_backup_job(false, true);
  y += 30;
  if (!backups_loaded_ && !busy) start_backup_job(false, false);
  if (!backups_.pending.empty()) {
    dl_.text(x, y + 5, skin_->fit(T("backup.pending", {{"time", when(backups_.pending)}}), 12, 0, rw - 130), 12, th.warn, Align::Left, rw - 130);
    if (ui_button({x + rw - 120, y, 120, 24}, T("backup.cancel"), false)) {
      cancel_restore(db);
      backups_.pending.clear();
    }
    y += 28;
  }
  for (std::size_t i = 0; i < backups_.copies.size(); ++i) {
    const LibraryBackup& b = backups_.copies[i];
    const std::string time = when(b.path);
    const std::string line = T("backup.row", {{"time", time}, {"kind", T("backup.kind_" + std::string(b.reason == "before-restore" ? "before" : b.reason))},
                                              {"count", static_cast<int>(b.tracks)}});
    dl_.text(x, y + 5, skin_->fit(line, 12, 0, rw - 130), 12, th.text, Align::Left, rw - 130);
    if (ui_button({x + rw - 120, y, 120, 24}, T("backup.restore"), false)) {
      ConfirmRequest q;
      q.id = "backup.restore";
      q.title = T("backup.title");
      q.message = T("backup.confirm", {{"time", time}});
      q.details = {T("backup.confirm_effect"), T("backup.confirm_sync")};
      q.ok_label = T("backup.restore");
      q.cancel_label = T("export.report_cancel");
      q.danger = true;
      q.on_ok = [this, db, path = b.path] {
        try {
          request_restore(db, path);
          backups_.pending = path;
          set_status(T("backup.scheduled"));
        } catch (const std::exception& e) {
          set_status(T("backup.failed", {{"message", std::string(e.what())}}));
        }
      };
      ask_confirm(std::move(q));
    }
    y += 26;
  }
  y += 12;
}

}  // namespace deckhand
