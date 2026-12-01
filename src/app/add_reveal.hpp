#pragma once
// Showing what was just added: which row of the track table to select, and how many files one drop or dialog brought.
#include <cstdint>
#include <optional>
#include <string>

namespace deckhand {

// The row to scroll to and select after files were added: only when the table can contain the new track (the whole
// collection, nothing typed in the search field) and it is in it. `ids` is anything with size() and id(i); the user's sort
// order is never changed, the row is simply found where the sort put it.
template <class Ids>
std::optional<int> reveal_row(bool collection_view, const std::string& search, const Ids& ids, std::int64_t track_id) {
  if (track_id <= 0 || !collection_view || !search.empty()) return std::nullopt;
  for (std::size_t i = 0; i < ids.size(); ++i)
    if (ids.id(i) == track_id) return static_cast<int>(i);
  return std::nullopt;
}

// Counts the files added in one burst (a drop of many files, or a multi-file dialog, arrives as one job per file): a file
// that follows the previous one within `gap_s` seconds belongs to the same burst. Loader thread only.
class AddBurst {
 public:
  explicit AddBurst(double gap_s = 2.0) : gap_(gap_s) {}
  // `now_s`: a monotonic clock in seconds. `is_new`: the file was not in the library yet. Returns the new tracks so far in this burst.
  int note(double now_s, bool is_new) {
    if (!started_ || now_s - last_ > gap_) count_ = 0;
    started_ = true;
    last_ = now_s;
    if (is_new) ++count_;
    return count_;
  }

 private:
  double gap_, last_ = 0;
  bool started_ = false;
  int count_ = 0;
};

}  // namespace deckhand
