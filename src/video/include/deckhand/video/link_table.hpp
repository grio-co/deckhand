#pragma once
// "Track id -> clip + offset" kept in this module's own small JSON file (no library schema change).
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "deckhand/video/mapping.hpp"

namespace deckhand::video {

struct VideoLink {
  std::int64_t track_id = 0;
  std::string path;  // UTF-8
  ClipMapping mapping;
};

class LinkTable {
 public:
  void set(std::int64_t track_id, const std::string& path, const ClipMapping& m = {});
  bool remove(std::int64_t track_id);
  const VideoLink* find(std::int64_t track_id) const;
  std::vector<VideoLink> all() const;  // ordered by track id
  std::size_t size() const { return links_.size(); }
  void clear() { links_.clear(); }

  std::string to_json() const;
  // Replaces the table; on error leaves it unchanged and fills *error.
  bool from_json(const std::string& text, std::string* error = nullptr);
  // A missing file loads as an empty table (true). Written through a temp file and a rename.
  bool load(const std::string& path_utf8, std::string* error = nullptr);
  bool save(const std::string& path_utf8, std::string* error = nullptr) const;

 private:
  std::map<std::int64_t, VideoLink> links_;
};

}  // namespace deckhand::video
