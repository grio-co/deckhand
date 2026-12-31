// EXPERIMENTAL: PIONEER/rekordbox/exportLibrary.db, the "OneLibrary" database newer players read. Written from the
// community's description of the tables (docs/EXPORT.md says where the guesses are); never checked against a file made
// by the vendor's software, nor on a player. It is an SQLCipher database, and DeckHand carries no key for it: the user
// supplies one in a file.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "deckhand/export/export.hpp"

namespace deckhand::usbexport::detail {

struct OneLibraryTrack {
  const ExportTrack* track = nullptr;
  std::string path, file_name, analysis_path, date_added;
  std::uint64_t file_size = 0;
  unsigned file_type = 0;
  int bitrate = 0, sample_rate = 0, bit_depth = 16;
};

// False with `error` set when the build has no SQLCipher, or the file is missing, unreadable or empty.
bool read_onelibrary_key(const std::string& key_file, std::string& key, std::string& error);

// Creates the database at `path`, which must not exist.
bool write_onelibrary(const std::string& path, const std::string& key, const std::vector<OneLibraryTrack>& tracks,
                      const std::vector<ExportPlaylist>& playlists, const std::string& today, std::string& error);

}  // namespace deckhand::usbexport::detail
