#pragma once
// Cover pictures for matched tracks (docs/METADATA.md, "Covers").
//
// A lookup that matched names a release. Its front cover is fetched from the Cover Art Archive (one request that carries the
// database's own release id and nothing else), kept in <data>/covers, and, unless that is switched off, written into the tags of
// an MP3 that has no picture of its own. A file that already has a picture is never changed, and neither is a file whose tag
// cannot be extended safely. The audio of a file is never touched: only the tag at its start is rewritten, into a copy that
// replaces the file in one step.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "deckhand/metadata/metadata.hpp"

namespace deckhand::metadata {

constexpr const char* kCoverArtUrl = "https://coverartarchive.org/";
// Both are on unless set to "0". They only matter while the lookup itself (kSettingEnabled) is on.
constexpr const char* kSettingCovers = "metadata.covers";             // fetch covers for matched tracks
constexpr const char* kSettingCoversEmbed = "metadata.covers.embed";  // ... and write them into MP3s without a picture
bool covers_enabled(Library& lib);
void set_covers_enabled(Library& lib, bool on);
bool covers_embed(Library& lib);
void set_covers_embed(Library& lib, bool on);

std::string covers_dir(const std::string& data_dir);  // <data>/covers
// "jpeg", "png", or "" for anything else.
std::string picture_format(const std::string& bytes);
bool is_mp3_name(const std::string& path);

// ---- the picture in an MP3's ID3v2 tag ----------------------------------------------------------------------------------
enum class TagPicture { Has, HasNot, Unsupported, Unreadable };
// Whether the file's ID3v2 tag holds a picture. Unsupported: a tag this code will not rewrite (ID3v2.2, unsynchronised, with an
// extended header or a footer, or not well formed), or a file that has no tag and does not start with MPEG audio.
TagPicture id3_picture_state(const std::string& path, std::string* why = nullptr);
enum class Embed { Done, HasPicture, Unsupported, Error };
// Adds `picture` (a JPEG or PNG file's bytes) as the front cover. The existing frames are kept byte for byte and the audio is
// copied unchanged; the result is written beside the file and renamed over it, so the file is either the old or the new one.
// Nothing is written unless the answer is Done.
Embed embed_id3_picture(const std::string& path, const std::string& picture, std::string* message = nullptr);

// ---- the store ----------------------------------------------------------------------------------------------------------
enum class CoverState {
  Unknown,      // not tried yet
  None,         // the archive has no front cover for the release
  Stored,       // kept in the store and linked to the file; the file was not changed (embedding is off, or it is not an MP3)
  Own,          // the file has a picture of its own: left alone, nothing fetched
  Embedded,     // written into the file's tags (and kept in the store)
  Unsupported,  // kept in the store; the file's tag cannot be extended safely
  Failed,       // the request or the write failed: worth another try later
};
const char* cover_state_name(CoverState s);
CoverState cover_state_from_name(const std::string& name);  // Unknown for anything else

class Covers {
 public:
  struct Outcome {
    CoverState state = CoverState::Unknown;
    std::string message;
  };
  // dir: <data>/covers. http may be null: then only what is already in the store is used.
  Covers(std::string dir, std::shared_ptr<RateLimitedClient> http, std::string base_url = kCoverArtUrl);

  // The stored picture of a release, or "".
  std::string file_of(const std::string& release_id) const;
  // The stored picture linked to an audio file by cover(), or "".
  std::string file_for_track(const std::string& path) const;
  // Gives the file the cover of the release: fetched unless stored, linked, and embedded when `embed` and the file is an MP3.
  Outcome cover(const std::string& path, const std::string& release_id, bool embed, const std::atomic<bool>* cancel = nullptr);
  std::string url_of(const std::string& release_id) const;  // exposed for tests

 private:
  bool fetch(const std::string& release_id, Outcome& out, const std::atomic<bool>* cancel);
  std::string dir_;
  std::shared_ptr<RateLimitedClient> http_;
  std::string base_;
};

}  // namespace deckhand::metadata
