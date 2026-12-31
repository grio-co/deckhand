// Retagging a file must not look like deleting one track and adding another to the other devices.
#include <string>

#include "sync_dev.hpp"

using namespace syncdev;

namespace {
// An MP3-shaped file: an ID3v2 tag of `tag` text in front of the audio made from `seed`.
std::string tagged(const std::string& tag, int seed) {
  std::string s = "ID3";
  s += '\x04';
  s += '\0';
  s += '\0';
  for (int shift : {21, 14, 7, 0}) s += static_cast<char>((tag.size() >> shift) & 0x7F);
  return s + tag + audio_bytes(seed);
}
}  // namespace

int main() {
  Scenario s("retag");
  Dev &a = s.add("a"), &b = s.add("b");
  const std::string path = a.music + "/song.mp3";
  write_bytes(path, tagged("old title", 1));
  NewTrack t;
  t.path = path;
  t.title = "Old";
  t.artist = "Artist";
  const auto id = a.lib->upsert_track(t);
  s.sync_all();
  CHECK(b.count("SELECT count(*) FROM tracks") == 1);
  const std::string name = SyncEngine::fingerprint_file(path);
  CHECK(row_of(b, name) != 0);

  // A longer tag: the file's size and bytes change, its audio does not.
  write_bytes(path, tagged("a new and much longer title than before", 1));
  CHECK(SyncEngine::fingerprint_file(path) != name);
  s.sync_all();
  CHECK(row_of(a, name) == id);
  CHECK(b.count("SELECT count(*) FROM tracks") == 1 && row_of(b, name) != 0);  // not trashed, no second row

  // Different audio under the same name is a different track.
  write_bytes(path, tagged("old title", 2));
  s.sync_all();
  CHECK(row_of(a, name) == 0 && row_of(a, SyncEngine::fingerprint_file(path)) == id);

  std::puts("test_sync_retag: ok");
  return 0;
}
