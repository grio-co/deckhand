// Files that are not on this computer (a network share, an external drive): copying them here, pointing the track at
// the copy, and remembering where it came from. Nothing here changes the library's format: the origin of a track is
// kept in the settings "local.origin.<id>" (the path) and "local.linked.<id>" ("1": a copy that can be given up again
// for the original; "0": the library was moved to this computer for good). The original file is never changed.
#pragma once

#include "deckhand/library/library.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace deckhand::local_sync {

// What the automatic step and "sync" do (setting local.mode: copy | move | playlists).
//   Copy       every file is copied here and the track plays from the copy; the copy can be given up again.
//   Move       as Copy, for good: the track belongs here from then on (the origin is remembered, for the record).
//   Playlists  as Copy, but the automatic step only looks at the playlists and folders marked to be kept here.
enum class Mode { Copy, Move, Playlists };
Mode parse_mode(const std::string& s);
const char* mode_name(Mode m);

// True when the path is on the disk this computer starts from (the volume of the home directory or of the root) and not
// in a cloud drive's folder, whose files come and go as the provider's app decides.
// A path that does not exist is judged by its nearest existing parent.
bool is_local(const std::string& path);

// Where the copy of `origin` goes under `folder`: the origin's own folders are kept ("/Volumes/Share/a/b.mp3" ->
// "<folder>/Share/a/b.mp3", "D:\a\b.mp3" -> "<folder>/D/a/b.mp3").
std::string dest_for(const std::string& folder, const std::string& origin);

struct Result {
  enum class Status { Done, AlreadyLocal, SourceMissing, NoSpace, CopyFailed, PathTaken, NoSuchTrack, NoOrigin };
  Status status = Status::Done;
  std::string local_path;  // Done
  std::string detail;      // the reason, for the log
  bool ok() const { return status == Status::Done; }
};

// Copies the track's file under `folder` (verifying what was written), points the track at the copy in one undoable
// edit and remembers the origin. A copy that is already there with the same size is used as it is.
// keep_link: the copy can be given up again (restore_origin). `min_free_bytes` is left free on the destination disk.
// `local` decides what is on this computer already (is_local; a test passes its own).
Result make_local(Library& lib, std::int64_t track_id, const std::string& folder, bool keep_link,
                  std::uint64_t min_free_bytes = 1ull << 30, const std::function<bool(const std::string&)>& local = is_local);

std::string origin_of(Library& lib, std::int64_t track_id);  // "" = the track was never copied here
bool is_linked(Library& lib, std::int64_t track_id);         // copied here and can go back to the original

// Points the track at its original file again (which has to be there) and forgets the origin. delete_copy also removes
// the local copy.
Result restore_origin(Library& lib, std::int64_t track_id, bool delete_copy);

// The playlists and folders kept on this computer (setting local.playlists, ids separated by commas).
std::vector<std::int64_t> kept_playlists(Library& lib);
void set_kept(Library& lib, std::int64_t playlist_id, bool keep);

}  // namespace deckhand::local_sync
