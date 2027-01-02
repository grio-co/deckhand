// Relocating moved files and browsing by directory. Included at the end of library.cpp (shares its helpers).
namespace {

std::string slashes(std::string p) {
  for (char& c : p)
    if (c == '\\') c = '/';
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}

std::string lower_ascii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string file_name_of(const std::string& path) {
  const std::string p = slashes(path);
  const auto at = p.find_last_of('/');
  return at == std::string::npos ? p : p.substr(at + 1);
}

std::string dir_of(const std::string& path) {
  const std::string p = slashes(path);
  const auto at = p.find_last_of('/');
  return at == std::string::npos ? std::string() : p.substr(0, at);
}

bool audio_extension(const std::string& name) {
  static const char* const exts[] = {"mp3", "flac", "wav", "wave", "aif", "aiff", "aifc", "m4a", "aac", "ogg", "oga", "opus", "wma", "alac", "mp4", "wv", "ape"};
  const auto dot = name.find_last_of('.');
  if (dot == std::string::npos) return false;
  const std::string e = lower_ascii(name.substr(dot + 1));
  for (const char* x : exts)
    if (e == x) return true;
  return false;
}

bool file_exists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::is_regular_file(std::filesystem::path(p), ec);
}

// False when `path` is on a removable or network volume that is not there now: its files are unreachable, not moved.
bool storage_present(const std::string& path) {
  const std::string p = slashes(path);
  std::string volume;
  if (p.size() > 2 && p[1] == ':') {
    volume = p.substr(0, 2) + "/";
  } else {
    for (const auto& [prefix, parts] : {std::pair<const char*, int>{"/Volumes/", 1}, {"/media/", 2}, {"/run/media/", 2}, {"/mnt/", 1}}) {
      if (p.rfind(prefix, 0) != 0) continue;
      std::size_t end = std::strlen(prefix) - 1;
      for (int i = 0; i < parts && end != std::string::npos; ++i) end = p.find('/', end + 1);
      if (end != std::string::npos) volume = p.substr(0, end);
      break;
    }
  }
  std::error_code ec;
  return volume.empty() || std::filesystem::exists(std::filesystem::path(volume), ec);
}

}  // namespace

RelocateReport Library::relocate_scan(const RelocateOptions& o) {
  namespace fs = std::filesystem;
  RelocateReport rep;
  struct Missing {
    std::int64_t id = 0;
    std::string path, name;
    std::int64_t size = 0, duration = 0;
    std::string hash;
  };
  std::vector<Missing> miss;
  {
    Stmt s(db_, "SELECT t.id, r.last_seen_path, t.rel_path, coalesce(t.file_size, 0), coalesce(t.content_hash, ''), coalesce(t.duration_ms, 0)"
                " FROM tracks t JOIN library_roots r ON r.id = t.root_id ORDER BY t.id");
    while (s.step()) {
      Missing m;
      m.id = s.i64(0);
      m.path = join_path(s.text(1), s.text(2));
      if (file_exists(m.path)) continue;
      m.name = lower_ascii(file_name_of(m.path));
      m.size = s.i64(3);
      m.hash = s.text(4);
      m.duration = s.i64(5);
      miss.push_back(std::move(m));
    }
  }
  rep.missing = static_cast<int>(miss.size());
  if (miss.empty()) return rep;

  struct File {
    std::string path;
    std::int64_t size = 0;
  };
  std::vector<File> files;
  std::map<std::string, std::vector<std::size_t>> by_name;
  std::map<std::int64_t, std::vector<std::size_t>> by_size;
  for (const std::string& folder : o.folders) {
    std::error_code ec;
    fs::recursive_directory_iterator it(fs::path(folder), fs::directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end) {
      if (o.cancelled && o.cancelled()) return rep;
      std::error_code e2;
      if (it->is_regular_file(e2) && audio_extension(it->path().filename().string())) {
        File f;
        f.path = it->path().string();
        f.size = static_cast<std::int64_t>(it->file_size(e2));
        if (!e2) {
          files.push_back(f);
          by_name[lower_ascii(it->path().filename().string())].push_back(files.size() - 1);
          by_size[f.size].push_back(files.size() - 1);
        }
      }
      it.increment(ec);
    }
  }
  rep.scanned = static_cast<int>(files.size());
  std::map<std::size_t, std::string> hashes;  // by file index, computed when needed
  const auto hash_of = [&](std::size_t i) -> const std::string& {
    auto at = hashes.find(i);
    if (at == hashes.end()) at = hashes.emplace(i, hash_file(files[i].path)).first;
    return at->second;
  };

  std::map<std::string, int> claims;  // new path -> how many tracks want it
  std::vector<RelocateMatch> found;
  for (const Missing& m : miss) {
    if (o.cancelled && o.cancelled()) break;
    std::vector<std::size_t> hit;
    std::string how;
    bool weak = false;
    if (!m.hash.empty() && m.size > 0) {
      const auto sz = by_size.find(m.size);
      if (sz != by_size.end())
        for (const std::size_t i : sz->second)
          if (hash_of(i) == m.hash) hit.push_back(i);
      if (!hit.empty()) how = "hash";
    }
    if (hit.empty()) {
      const auto nm = by_name.find(m.name);
      if (nm != by_name.end()) {
        for (const std::size_t i : nm->second) {
          const bool size_ok = m.size > 0 && files[i].size == m.size;
          if (m.size > 0 && !size_ok) continue;  // a known size must agree
          std::int64_t d = 0;
          if (o.probe_duration && m.duration > 0) d = o.probe_duration(files[i].path);
          if (d > 0 && std::abs(static_cast<double>(d - m.duration)) > o.duration_tolerance_ms) continue;
          hit.push_back(i);
        }
        // Everything that survived agrees on name (and size / duration where they are known).
        if (!hit.empty()) {
          const bool size_known = m.size > 0;
          const bool dur_known = o.probe_duration && m.duration > 0;
          how = size_known && dur_known ? "name+size+duration" : size_known ? "name+size" : dur_known ? "name+duration" : "name";
          weak = !size_known && !dur_known;
        }
      }
    }
    if (hit.empty()) {
      rep.not_found.push_back(m.id);
    } else if (hit.size() > 1) {
      RelocateAmbiguous a;
      a.track_id = m.id;
      a.old_path = m.path;
      for (const std::size_t i : hit) a.candidates.push_back(files[i].path);
      rep.ambiguous.push_back(std::move(a));
    } else if (weak && !o.allow_name_only) {
      rep.not_found.push_back(m.id);  // only the name agrees: not enough to move a track
    } else {
      RelocateMatch r;
      r.track_id = m.id;
      r.old_path = m.path;
      r.new_path = files[hit[0]].path;
      r.how = how;
      r.weak = weak;
      ++claims[r.new_path];
      found.push_back(std::move(r));
    }
  }
  for (RelocateMatch& r : found) {
    if (claims[r.new_path] > 1) {  // two tracks want one file: neither is guessed
      RelocateAmbiguous a;
      a.track_id = r.track_id;
      a.old_path = r.old_path;
      a.candidates.push_back(r.new_path);
      rep.ambiguous.push_back(std::move(a));
    } else {
      rep.found.push_back(std::move(r));
    }
  }
  return rep;
}

RelocateResult Library::relocate_apply(const std::vector<RelocateMatch>& matches) {
  RelocateResult res;
  if (matches.empty()) return res;
  EditScope scope("user");
  OptionalTx tx(db_);
  for (const RelocateMatch& m : matches) {
    std::string old_path;
    {
      Stmt s(db_, "SELECT r.last_seen_path, t.rel_path FROM tracks t JOIN library_roots r ON r.id = t.root_id WHERE t.id = ?1");
      s.bind(1, m.track_id);
      if (!s.step()) {
        ++res.skipped;
        continue;
      }
      old_path = join_path(s.text(0), s.text(1));
    }
    if (!file_exists(m.new_path) || (m.how != "manual" && file_exists(old_path)) || slashes(old_path) == slashes(m.new_path)) {
      ++res.skipped;
      continue;
    }
    Stmt u(db_, "UPDATE OR IGNORE tracks SET root_id = ?1, rel_path = ?2, format = ?3 WHERE id = ?4");  // size and hash stay: same content
    u.bind(1, kSystemRoot).bind(2, rel_of(m.new_path)).bind(3, extension_of(m.new_path)).bind(4, m.track_id);
    u.run();
    if (sqlite3_changes(db_.handle()) == 0) {  // another track already has that path
      ++res.skipped;
      continue;
    }
    journal_record(m.track_id, "path", old_path, m.new_path);
    ++res.applied;
  }
  res.batch_id = scope.batch();
  tx.commit();
  missing_at_ = 0;
  return res;
}

bool Library::unread_track(std::int64_t track_id) {
  Stmt s(db_, "SELECT coalesce(content_hash, '') = '' FROM tracks WHERE id = ?1");
  s.bind(1, track_id);
  return s.step() && s.i64(0) != 0;
}

std::vector<std::int64_t> Library::unread_tracks_in(const std::string& dir_in) {
  const std::string dir = slashes(dir_in);
  std::vector<std::int64_t> out;
  Stmt s(db_, "SELECT t.id, r.last_seen_path, t.rel_path FROM tracks t JOIN library_roots r ON r.id = t.root_id"
              " WHERE coalesce(t.content_hash, '') = '' ORDER BY t.id");
  while (s.step()) {
    const std::string path = slashes(join_path(s.text(1), s.text(2)));
    if (path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && (dir.back() == '/' || path[dir.size()] == '/')) out.push_back(s.i64(0));
  }
  return out;
}

void Library::fill_unread_track(std::int64_t track_id, const NewTrack& tags) {
  const std::string name = file_name_of(tags.path), stem = name.substr(0, name.find_last_of('.'));
  Stmt u(db_, "UPDATE tracks SET title = CASE WHEN ?1 <> '' AND (coalesce(title, '') = '' OR title = ?2) THEN ?1 ELSE title END,"
              " artist = CASE WHEN coalesce(artist, '') = '' THEN ?3 ELSE artist END,"
              " album = CASE WHEN coalesce(album, '') = '' THEN ?4 ELSE album END,"
              " duration_ms = CASE WHEN coalesce(duration_ms, 0) = 0 THEN ?5 ELSE duration_ms END WHERE id = ?6");
  u.bind(1, tags.title).bind(2, stem).bind(3, tags.artist).bind(4, tags.album).bind(5, tags.duration_ms).bind(6, track_id);
  u.run();
}

void Library::record_fingerprint(std::int64_t track_id) {
  std::string path;
  std::int64_t known_size = 0;
  bool complete = false;
  {
    Stmt s(db_, "SELECT r.last_seen_path, t.rel_path, coalesce(t.file_size, 0), coalesce(t.content_hash, '')"
                " FROM tracks t JOIN library_roots r ON r.id = t.root_id WHERE t.id = ?1");
    s.bind(1, track_id);
    if (!s.step()) return;
    path = join_path(s.text(0), s.text(1));
    known_size = s.i64(2);
    complete = known_size > 0 && !s.text(3).empty();
  }
  std::error_code ec;
  const auto size = std::filesystem::file_size(std::filesystem::path(path), ec);
  if (ec || size == 0) return;
  // A file changed where it lies (a cover written into its tags, its tags edited in another program) has another size: its
  // fingerprint is taken again, or the track could not be recognised after a later move.
  if (complete && static_cast<std::int64_t>(size) == known_size) return;
  const std::string hash = hash_file(path);
  if (hash.empty()) return;
  Stmt u(db_, "UPDATE tracks SET file_size = ?1, content_hash = ?2 WHERE id = ?3");
  u.bind(1, static_cast<std::int64_t>(size)).bind(2, hash).bind(3, track_id);
  u.run();
}

std::optional<std::int64_t> Library::adopt_moved_file(const std::string& path, std::int64_t duration_ms) {
  std::error_code ec;
  const auto bytes = std::filesystem::file_size(std::filesystem::path(path), ec);
  if (ec || bytes == 0) return std::nullopt;
  const std::int64_t size = static_cast<std::int64_t>(bytes);
  const std::string name = lower_ascii(file_name_of(path));
  struct Candidate {
    std::int64_t id = 0, duration = 0;
    std::string path, hash;
    std::int64_t size = 0;
  };
  std::vector<Candidate> candidates;
  {
    Stmt s(db_, "SELECT t.id, r.last_seen_path, t.rel_path, coalesce(t.file_size, 0), coalesce(t.content_hash, ''), coalesce(t.duration_ms, 0)"
                " FROM tracks t JOIN library_roots r ON r.id = t.root_id WHERE t.file_size = ?1 OR instr(lower(t.rel_path), ?2) > 0 ORDER BY t.id");
    s.bind(1, size).bind(2, name);
    while (s.step()) candidates.push_back({s.i64(0), s.i64(5), join_path(s.text(1), s.text(2)), s.text(4), s.i64(3)});
  }
  std::string hash;  // computed only when a candidate needs it
  std::vector<const Candidate*> by_content, by_name;
  for (const Candidate& c : candidates) {
    if (file_exists(c.path) || !storage_present(c.path)) continue;
    const bool same_name = lower_ascii(file_name_of(c.path)) == name;
    if (!c.hash.empty() && c.size > 0) {
      if (c.size != size) continue;
      if (hash.empty()) hash = hash_file(path);
      if (c.hash == hash) by_content.push_back(&c);
    } else if (same_name && (c.size <= 0 || c.size == size) && duration_ms > 0 && c.duration > 0 &&
               std::abs(c.duration - duration_ms) <= 1000) {
      by_name.push_back(&c);
    }
  }
  if (by_content.size() > 1) {  // several copies are gone: only the one with this file's name, if there is just one
    std::erase_if(by_content, [&](const Candidate* c) { return lower_ascii(file_name_of(c->path)) != name; });
    if (by_content.size() != 1) return std::nullopt;
  }
  const std::vector<const Candidate*>& hit = by_content.empty() ? by_name : by_content;
  if (hit.size() != 1) return std::nullopt;
  RelocateMatch m;
  m.track_id = hit[0]->id;
  m.old_path = hit[0]->path;
  m.new_path = path;
  m.how = by_content.empty() ? "name+duration" : "hash";
  if (relocate_apply({m}).applied != 1) return std::nullopt;
  return m.track_id;
}

RelocateResult Library::relink_track(std::int64_t track_id, const std::string& new_path) {
  RelocateMatch m;
  m.track_id = track_id;
  m.new_path = new_path;
  m.how = "manual";
  return relocate_apply({m});
}

RelocateReport Library::relink_siblings(std::int64_t track_id, const std::string& new_path) {
  RelocateReport rep;
  const auto row = track(track_id);
  if (!row) return rep;
  const std::string old_dir = dir_of(row->path), new_dir = dir_of(new_path);
  if (old_dir.empty() || new_dir.empty() || old_dir == new_dir) return rep;
  Stmt s(db_, "SELECT t.id, r.last_seen_path, t.rel_path FROM tracks t JOIN library_roots r ON r.id = t.root_id ORDER BY t.id");
  while (s.step()) {
    const std::int64_t id = s.i64(0);
    if (id == track_id) continue;
    const std::string p = join_path(s.text(1), s.text(2)), n = slashes(p);
    if (n.size() <= old_dir.size() + 1 || n.compare(0, old_dir.size() + 1, old_dir + "/") != 0) continue;
    if (file_exists(p)) continue;
    ++rep.missing;
    // Native separators, as every other stored path has.
    const std::string target = std::filesystem::path(new_dir + "/" + n.substr(old_dir.size() + 1)).make_preferred().string();
    if (!file_exists(target)) {
      rep.not_found.push_back(id);
      continue;
    }
    RelocateMatch m;
    m.track_id = id;
    m.old_path = p;
    m.new_path = target;
    m.how = "sibling";
    rep.found.push_back(std::move(m));
  }
  return rep;
}

// ---- folder views -----------------------------------------------------------------------------------------------------

std::vector<std::int64_t> Library::folder_track_ids(std::int64_t folder_id, const std::string& search, SortKey sort, bool descending,
                                                    std::map<std::int64_t, std::string>* sources) {
  const std::vector<PlaylistNode> nodes = playlists();
  std::vector<std::int64_t> order;  // tree order, each track once
  std::set<std::int64_t> seen;
  const auto walk = [&](auto&& self, const PlaylistNode& n, int depth) -> void {
    if (depth > 32) return;
    if (!n.is_folder) {
      for (const std::int64_t t : playlist_track_ids(n.id)) {
        if (!seen.insert(t).second) continue;
        order.push_back(t);
        if (sources) (*sources)[t] = n.name;
      }
      return;
    }
    for (const PlaylistNode& c : nodes)
      if (c.parent == n.id) self(self, c, depth + 1);
  };
  for (const PlaylistNode& n : nodes)
    if (n.id == folder_id) walk(walk, n, 0);
  const std::vector<std::int64_t> base = track_ids(0, search, sort, descending);
  if (sort != SortKey::Default) {
    std::vector<std::int64_t> out;
    for (const std::int64_t id : base)
      if (seen.count(id)) out.push_back(id);
    return out;
  }
  const std::set<std::int64_t> allowed(base.begin(), base.end());
  std::vector<std::int64_t> out;
  for (const std::int64_t id : order)
    if (allowed.count(id)) out.push_back(id);
  if (descending) std::reverse(out.begin(), out.end());
  return out;
}

// ---- watched music folders ----
namespace {
std::string clean_dir(const std::string& dir_in) {
  std::string d = slashes(dir_in);
  while (d.size() > 1 && d.back() == '/') d.pop_back();
  return d;
}
bool dir_within(const std::string& dir, const std::string& root) {
  return dir == root || (dir.size() > root.size() && dir.compare(0, root.size(), root) == 0 && (root.back() == '/' || dir[root.size()] == '/'));
}
}  // namespace

std::vector<std::string> Library::watch_folders() {
  std::vector<std::string> out;
  std::istringstream in(setting("library.watch_folders"));
  for (std::string line; std::getline(in, line);)
    if (!line.empty()) out.push_back(line);
  return out;
}

bool Library::in_watch_folder(const std::string& dir_in) {
  const std::string dir = clean_dir(dir_in);
  for (const std::string& w : watch_folders())
    if (dir_within(dir, w)) return true;
  return false;
}

bool Library::audio_file_name(const std::string& name) { return audio_extension(name); }

bool Library::add_watch_folder(const std::string& dir_in) {
  const std::string dir = clean_dir(dir_in);
  if (dir.empty() || in_watch_folder(dir)) return false;
  std::string text;
  for (const std::string& w : watch_folders())
    if (!dir_within(w, dir)) text += w + "\n";  // a folder inside the new one is covered by it
  set_setting("library.watch_folders", text + dir + "\n");
  return true;
}

bool Library::remove_watch_folder(const std::string& dir_in) {
  const std::string dir = clean_dir(dir_in);
  std::string text;
  bool found = false;
  for (const std::string& w : watch_folders()) {
    if (w == dir) found = true;
    else text += w + "\n";
  }
  if (found) set_setting("library.watch_folders", text);
  return found;
}

std::vector<std::string> Library::new_files_in(const std::string& dir, const std::function<bool()>& cancelled) {
  std::vector<std::string> out;
  std::error_code ec;
  std::filesystem::recursive_directory_iterator it(deckhand::utf8_path(dir), std::filesystem::directory_options::skip_permission_denied, ec), end;
  while (!ec && it != end) {
    if (cancelled && cancelled()) break;
    std::error_code e2;
    const std::u8string n8 = it->path().filename().u8string(), p8 = it->path().u8string();
    const std::string name(n8.begin(), n8.end());
    if (!name.empty() && name[0] == '.') {  // hidden: ".Trashes", "._song.mp3" ...
      if (it->is_directory(e2)) it.disable_recursion_pending();
    } else if (it->is_regular_file(e2) && audio_extension(name)) {
      const std::string path = slashes(std::string(p8.begin(), p8.end()));
      if (!track_id_for_path(path)) out.push_back(path);
    }
    it.increment(ec);
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<DiskFolder> Library::disk_folders(const std::string& dir_in) {
  std::vector<std::string> paths;
  for (const auto& [id, p] : track_paths(db_, "1=1", 2000000)) paths.push_back(slashes(p));
  std::string dir = slashes(dir_in);
  if (dir == "/") dir.clear();
  const auto children_of = [&](const std::string& d, int& direct) {
    std::map<std::string, DiskFolder> kids;
    direct = 0;
    for (const std::string& p : paths) {
      std::size_t start;
      if (d.empty()) start = !p.empty() && p[0] == '/' ? 1 : 0;
      else if (p.size() > d.size() + 1 && p.compare(0, d.size() + 1, d + "/") == 0) start = d.size() + 1;
      else continue;
      const auto slash = p.find('/', start);
      if (slash == std::string::npos) {
        ++direct;
        continue;
      }
      DiskFolder& f = kids[p.substr(0, slash)];
      f.path = p.substr(0, slash);
      f.name = p.substr(start, slash - start);
      ++f.total;
      if (p.find('/', slash + 1) == std::string::npos) ++f.tracks;
      else f.has_children = true;
    }
    std::vector<DiskFolder> out;
    for (auto& [k, v] : kids) out.push_back(std::move(v));
    return out;
  };
  int direct = 0;
  std::vector<DiskFolder> kids = children_of(dir, direct);
  if (dir.empty()) {  // skip the single-child chain at the top (/Users/name/Music -> start there)
    while (kids.size() == 1 && direct == 0 && kids[0].has_children) kids = children_of(kids[0].path, direct);
  }
  return kids;
}

std::vector<std::int64_t> Library::disk_folder_track_ids(const std::string& dir_in, bool recursive, const std::string& search, SortKey sort,
                                                         bool descending) {
  std::string dir = slashes(dir_in);
  if (dir == "/") dir.clear();
  std::set<std::int64_t> in;
  for (const auto& [id, p0] : track_paths(db_, "1=1", 2000000)) {
    const std::string p = slashes(p0);
    if (p.size() <= dir.size() + 1 || p.compare(0, dir.size() + 1, dir + "/") != 0) continue;
    if (recursive || p.find('/', dir.size() + 1) == std::string::npos) in.insert(id);
  }
  std::vector<std::int64_t> out;
  for (const std::int64_t id : track_ids(0, search, sort, descending))
    if (in.count(id)) out.push_back(id);
  return out;
}
