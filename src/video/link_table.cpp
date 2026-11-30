#include "deckhand/video/link_table.hpp"

#include <fstream>
#include <iterator>
#include <system_error>

#include "deckhand/api/json.hpp"
#include "image_internal.hpp"

namespace deckhand::video {

using deckhand::api::Json;

void LinkTable::set(std::int64_t id, const std::string& path, const ClipMapping& m) {
  links_[id] = VideoLink{id, path, m};
}

bool LinkTable::remove(std::int64_t id) { return links_.erase(id) > 0; }

const VideoLink* LinkTable::find(std::int64_t id) const {
  auto it = links_.find(id);
  return it == links_.end() ? nullptr : &it->second;
}

std::vector<VideoLink> LinkTable::all() const {
  std::vector<VideoLink> v;
  v.reserve(links_.size());
  for (const auto& kv : links_) v.push_back(kv.second);
  return v;
}

std::string LinkTable::to_json() const {
  Json root = Json::object();
  root.set("version", 1);
  Json arr = Json::array();
  for (const auto& kv : links_) {
    Json o = Json::object();
    o.set("track", kv.second.track_id);
    o.set("path", kv.second.path);
    o.set("offset", kv.second.mapping.offset);
    o.set("loop", kv.second.mapping.loop);
    arr.push_back(std::move(o));
  }
  root.set("links", std::move(arr));
  return root.dump();
}

bool LinkTable::from_json(const std::string& text, std::string* error) {
  Json root;
  std::string perr;
  if (!Json::try_parse(text, &root, &perr) || !root.is_object()) {
    if (error) *error = perr.empty() ? "video links file is not a JSON object" : perr;
    return false;
  }
  const Json& arr = root["links"];
  if (!arr.is_array()) {
    if (error) *error = "video links file has no links array";
    return false;
  }
  std::map<std::int64_t, VideoLink> next;
  for (std::size_t i = 0; i < arr.size(); ++i) {
    const Json& o = arr.at(i);
    if (!o.is_object() || !o["track"].is_number() || !o["path"].is_string()) continue;  // skip a bad entry, keep the rest
    VideoLink l;
    l.track_id = o["track"].as_int();
    l.path = o["path"].as_string();
    l.mapping.offset = o["offset"].as_double(0);
    l.mapping.loop = o["loop"].as_bool(true);
    next[l.track_id] = std::move(l);
  }
  links_ = std::move(next);
  return true;
}

bool LinkTable::load(const std::string& path_utf8, std::string* error) {
  std::error_code ec;
  const auto p = detail::fs_path(path_utf8);
  if (!std::filesystem::exists(p, ec)) {
    links_.clear();
    return true;
  }
  std::ifstream in(p, std::ios::binary);
  if (!in) {
    if (error) *error = "cannot read video links file";
    return false;
  }
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return from_json(text, error);
}

bool LinkTable::save(const std::string& path_utf8, std::string* error) const {
  const auto p = detail::fs_path(path_utf8);
  auto tmp = p;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error) *error = "cannot write video links file";
      return false;
    }
    const std::string text = to_json();
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) {
      if (error) *error = "cannot write video links file";
      return false;
    }
  }
  std::error_code ec;
  std::filesystem::rename(tmp, p, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    if (error) *error = "cannot replace video links file";
    return false;
  }
  return true;
}

}  // namespace deckhand::video
