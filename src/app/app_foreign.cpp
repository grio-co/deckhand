// Settings > Library: bringing in a Traktor collection or a Serato library. The usual places are looked at; otherwise the
// user points at the folder. The import itself (deckhand/import/interchange.hpp) runs on the loader thread.
#include <cstdlib>
#include <filesystem>

#include "app_impl.hpp"
#include "deckhand/core/utf8_path.hpp"
#include "deckhand/import/interchange.hpp"

namespace deckhand {

using namespace deckhand::detail;

namespace {
namespace fs = std::filesystem;

std::string text_of(const fs::path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

// collection.nml in `dir`, or the newest one in a "Traktor ..." folder below it.
std::string traktor_collection_in(const fs::path& dir) {
  std::error_code ec;
  if (fs::is_regular_file(dir / "collection.nml", ec)) return text_of(dir / "collection.nml");
  std::string best;
  fs::file_time_type when{};
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (text_of(it->path().filename()).rfind("Traktor", 0) != 0) continue;
    std::error_code e2;
    const fs::path file = it->path() / "collection.nml";
    const auto written = fs::last_write_time(file, e2);
    if (!e2 && (best.empty() || written > when)) {
      best = text_of(file);
      when = written;
    }
  }
  return best;
}
}  // namespace

void App::foreign_import_job(Library& lib, const Job& j) {
  set_status(T("status.importing"));
  const InterchangeStats s = j.text == "traktor" ? import_traktor_nml(lib, j.path) : import_serato(lib, j.path);
  if (!s.ok) {
    set_status(T("foreign.failed", {{"message", s.error}}));
    return;
  }
  rows_dirty_ = true;
  if (analyser_) analyser_->enqueue_unanalysed();
  set_status(T("foreign.done", {{"added", s.tracks_added}, {"matched", s.tracks_matched_by_path + s.tracks_matched_by_name},
                                {"playlists", s.playlists_created}, {"missing", s.tracks_missing_file}}));
}

void App::draw_foreign_section(float x, float& y, float rw) {
  const ui::Theme& th = theme_;
  if (!foreign_.looked) {
    foreign_.looked = true;
    if (const char* home = std::getenv("HOME")) {
      const fs::path base = utf8_path(home);
      foreign_.traktor = traktor_collection_in(base / "Documents" / "Native Instruments");
      std::error_code ec;
      if (fs::is_directory(base / "Music" / "_Serato_", ec)) foreign_.serato = text_of(base / "Music" / "_Serato_");
    }
  }
  ui_heading(x, y, T("foreign.title"));
  y += 18;
  dl_.text(x, y, skin_->fit(T("foreign.hint"), 11, 0, rw), 11, th.dim, Align::Left, rw);
  y += 20;
  const auto start = [this](const std::string& kind, const std::string& path) {
    Job j;
    j.kind = Job::ImportForeign;
    j.text = kind;
    j.path = path;
    post(j);
  };
  struct Row {
    const char* kind;
    const char* label;
    const std::string* found;
  };
  for (const Row& r : {Row{"traktor", "foreign.traktor", &foreign_.traktor}, Row{"serato", "foreign.serato", &foreign_.serato}}) {
    float bx = x;
    if (!r.found->empty()) {
      if (ui_button({bx, y, 200, 24}, T(r.label), false)) start(r.kind, *r.found);
      bx += 208;
    }
    const std::string other = r.found->empty() ? T(r.label) + "..." : T("foreign.choose");
    if (ui_button({bx, y, 200, 24}, other, false)) {
      std::string dir;
      if (choose_folder(T(r.label), dir) && !dir.empty()) {
        const std::string path = std::string(r.kind) == "traktor" ? traktor_collection_in(utf8_path(dir)) : dir;
        if (path.empty()) set_status(T("foreign.no_collection"));
        else start(r.kind, path);
      }
    }
    y += 28;
  }
  y += 12;
}

}  // namespace deckhand
