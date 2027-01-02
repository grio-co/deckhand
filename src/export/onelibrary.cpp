#include "onelibrary.hpp"

#include <sqlite3.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

#include "deckhand/core/utf8_path.hpp"

namespace deckhand::usbexport::detail {

bool read_onelibrary_key(const std::string& key_file, std::string& key, std::string& error) {
#if !defined(DECKHAND_WITH_SQLCIPHER)
  (void)key_file;
  (void)key;
  error = "export: this build has no database encryption, so it cannot write OneLibrary";
  return false;
#else
  std::ifstream f(utf8_path(key_file), std::ios::binary);
  key.clear();
  if (f) std::getline(f, key);
  while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
  if (key.empty()) {
    error = "export: cannot read a OneLibrary key from " + key_file;
    return false;
  }
  return true;
#endif
}

namespace {

struct Failure {
  std::string what;
};

struct Close {
  void operator()(sqlite3* db) const { sqlite3_close(db); }
  void operator()(sqlite3_stmt* s) const { sqlite3_finalize(s); }
};

void exec(sqlite3* db, const std::string& sql) {
  // the message never quotes the statement: one of them holds the key
  if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) throw Failure{sqlite3_errmsg(db)};
}

// One prepared INSERT; row() takes the values in column order.
class Insert {
 public:
  Insert(sqlite3* db, const char* sql) : db_(db) {
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK) throw Failure{sqlite3_errmsg(db)};
    stmt_.reset(s);
  }
  template <class... T>
  void row(const T&... values) {
    int i = 0;
    (bind(++i, values), ...);
    if (sqlite3_step(stmt_.get()) != SQLITE_DONE) throw Failure{sqlite3_errmsg(db_)};
    sqlite3_reset(stmt_.get());
    sqlite3_clear_bindings(stmt_.get());
  }

 private:
  void bind(int i, std::int64_t v) { sqlite3_bind_int64(stmt_.get(), i, v); }
  void bind(int i, const std::string& v) { sqlite3_bind_text(stmt_.get(), i, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT); }
  void bind(int i, std::nullptr_t) { sqlite3_bind_null(stmt_.get(), i); }
  sqlite3* db_;
  std::unique_ptr<sqlite3_stmt, Close> stmt_;
};

// The tables and columns of the community description. Those DeckHand has nothing for are created empty.
const char* const kSchema = R"sql(
CREATE TABLE album(album_id INTEGER PRIMARY KEY, name VARCHAR, artist_id INTEGER, image_id INTEGER, isComplation INTEGER, nameForSearch VARCHAR);
CREATE TABLE artist(artist_id INTEGER PRIMARY KEY, name VARCHAR, nameForSearch VARCHAR);
CREATE TABLE category(category_id INTEGER PRIMARY KEY, menuItem_id INTEGER, sequenceNo INTEGER, isVisible INTEGER);
CREATE TABLE color(color_id INTEGER PRIMARY KEY, name VARCHAR);
CREATE TABLE content(content_id INTEGER PRIMARY KEY, title VARCHAR, titleForSearch VARCHAR, subtitle VARCHAR, bpmx100 INTEGER,
  length INTEGER, trackNo INTEGER, discNo INTEGER, artist_id_artist INTEGER, artist_id_remixer INTEGER,
  artist_id_originalArtist INTEGER, artist_id_composer INTEGER, artist_id_lyricist INTEGER, album_id INTEGER, genre_id INTEGER,
  label_id INTEGER, key_id INTEGER, color_id INTEGER, image_id INTEGER, djComment VARCHAR, rating INTEGER, releaseYear INTEGER,
  releaseDate VARCHAR, dateCreated VARCHAR, dateAdded VARCHAR, path VARCHAR, fileName VARCHAR, fileSize INTEGER,
  fileType INTEGER, bitrate INTEGER, bitDepth INTEGER, samplingRate INTEGER, isrc VARCHAR, djPlayCount INTEGER,
  isHotCueAutoLoadOn INTEGER, isKuvoDeliverStatusOn INTEGER, kuvoDeliveryComment VARCHAR, masterDbId INTEGER,
  masterContentId INTEGER, analysisDataFilePath VARCHAR, analysedBits INTEGER, contentLink INTEGER, hasModified INTEGER,
  cueUpdateCount INTEGER, analysisDataUpdateCount INTEGER, informationUpdateCount INTEGER);
CREATE TABLE cue(cue_id INTEGER PRIMARY KEY, content_id INTEGER, kind INTEGER, colorTableIndex INTEGER, cueComment VARCHAR,
  isActiveLoop INTEGER, beatLoopNumerator INTEGER, beatLoopDenominator INTEGER, inUsec INTEGER, outUsec INTEGER,
  in150FramePerSec INTEGER, out150FramePerSec INTEGER, inMpegFrameNumber INTEGER, outMpegFrameNumber INTEGER,
  inMpegAbs INTEGER, outMpegAbs INTEGER, inDecodingStartFramePosition INTEGER, outDecodingStartFramePosition INTEGER,
  inFileOffsetInBlock INTEGER, outFileOffsetInBlock INTEGER, inNumberOfSampleInBlock INTEGER, outNumberOfSampleInBlock INTEGER);
CREATE TABLE genre(genre_id INTEGER PRIMARY KEY, name VARCHAR);
CREATE TABLE history(history_id INTEGER PRIMARY KEY, sequenceNo INTEGER, name VARCHAR, attribute INTEGER, history_id_parent INTEGER);
CREATE TABLE history_content(history_id INTEGER, content_id INTEGER, sequenceNo INTEGER, PRIMARY KEY(history_id, content_id));
CREATE TABLE hotCueBankList(hotCueBankList_id INTEGER PRIMARY KEY, sequenceNo INTEGER, name VARCHAR, image_id INTEGER, attribute INTEGER, hotCueBankList_id_parent INTEGER);
CREATE TABLE hotCueBankList_cue(hotCueBankList_id INTEGER, cue_id INTEGER, sequenceNo INTEGER, PRIMARY KEY(hotCueBankList_id, cue_id));
CREATE TABLE image(image_id INTEGER PRIMARY KEY, path VARCHAR);
CREATE TABLE key(key_id INTEGER PRIMARY KEY, name VARCHAR);
CREATE TABLE label(label_id INTEGER PRIMARY KEY, name VARCHAR);
CREATE TABLE menuItem(menuItem_id INTEGER PRIMARY KEY, kind INTEGER, name VARCHAR);
CREATE TABLE myTag(myTag_id INTEGER PRIMARY KEY, sequenceNo INTEGER, name VARCHAR, attribute INTEGER, myTag_id_parent INTEGER);
CREATE TABLE myTag_content(myTag_id INTEGER, content_id INTEGER, PRIMARY KEY(myTag_id, content_id));
CREATE TABLE playlist(playlist_id INTEGER PRIMARY KEY, sequenceNo INTEGER, name VARCHAR, image_id INTEGER, attribute INTEGER, playlist_id_parent INTEGER);
CREATE TABLE playlist_content(playlist_id INTEGER, content_id INTEGER, sequenceNo INTEGER, PRIMARY KEY(playlist_id, content_id));
CREATE TABLE property(deviceName VARCHAR PRIMARY KEY, dbVersion VARCHAR, numberOfContents INTEGER, createdDate VARCHAR, backGroundColorType INTEGER, myTagMasterDBID INTEGER);
CREATE TABLE recommendedLike(content_id_1 INTEGER, content_id_2 INTEGER, rating INTEGER, createdDate VARCHAR, PRIMARY KEY(content_id_1, content_id_2));
CREATE TABLE sort(sort_id INTEGER PRIMARY KEY, menuItem_id INTEGER, sequenceNo INTEGER, isVisible INTEGER, isSelectedAsSubColumn INTEGER);
)sql";

// name -> id, in order of first use; "" = no row.
class Names {
 public:
  Names(sqlite3* db, const char* sql) : insert_(db, sql) {}
  template <class... T>
  std::int64_t id(const std::string& key, const T&... extra) {
    if (key.empty()) return 0;
    const auto [it, added] = ids_.emplace(key, static_cast<std::int64_t>(ids_.size() + 1));
    if (added) insert_.row(it->second, extra...);
    return it->second;
  }

 private:
  Insert insert_;
  std::map<std::string, std::int64_t> ids_;
};

void fill(sqlite3* db, const std::vector<OneLibraryTrack>& tracks, const std::vector<ExportPlaylist>& playlists, const std::string& today) {
  Names artists(db, "INSERT INTO artist VALUES(?,?,?)"), genres(db, "INSERT INTO genre VALUES(?,?)"),
      keys(db, "INSERT INTO key VALUES(?,?)"), albums(db, "INSERT INTO album VALUES(?,?,?,NULL,0,?)");
  Insert color(db, "INSERT INTO color VALUES(?,?)");
  const char* const colors[8] = {"Pink", "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple"};
  for (int i = 0; i < 8; ++i) color.row(std::int64_t{i + 1}, std::string(colors[i]));

  Insert content(db,
                 "INSERT INTO content(content_id,title,titleForSearch,subtitle,bpmx100,length,trackNo,discNo,artist_id_artist,"
                 "album_id,genre_id,key_id,color_id,djComment,rating,releaseYear,dateCreated,dateAdded,path,fileName,fileSize,"
                 "fileType,bitrate,bitDepth,samplingRate,djPlayCount,isHotCueAutoLoadOn,isKuvoDeliverStatusOn,"
                 "analysisDataFilePath,contentLink,hasModified,cueUpdateCount,analysisDataUpdateCount,informationUpdateCount)"
                 " VALUES(?,?,?,'',?,?,?,0,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,0,1,0,?,0,0,0,0,0)");
  Insert cue(db,
             "INSERT INTO cue(cue_id,content_id,kind,colorTableIndex,cueComment,isActiveLoop,beatLoopNumerator,beatLoopDenominator,"
             "inUsec,outUsec,in150FramePerSec,out150FramePerSec) VALUES(?,?,?,?,?,0,0,0,?,?,?,?)");
  std::int64_t cue_id = 0;
  for (const OneLibraryTrack& r : tracks) {
    const ExportTrack& t = *r.track;
    const std::int64_t artist = artists.id(t.artist, t.artist, t.artist);
    const std::int64_t album =
        t.album.empty() ? 0 : albums.id(std::to_string(artist) + "/" + t.album, t.album, artist, t.album);
    content.row(std::int64_t{t.id}, t.title, t.title, static_cast<std::int64_t>(t.bpm * 100.0 + 0.5), t.duration_ms / 1000,
                std::int64_t{t.track_number}, artist, album, genres.id(t.genre, t.genre), keys.id(t.key, t.key),
                std::int64_t{t.color_id}, t.comment, std::int64_t{t.rating}, std::int64_t{t.year}, r.date_added, r.date_added,
                r.path, r.file_name, static_cast<std::int64_t>(r.file_size), std::int64_t{r.file_type}, std::int64_t{r.bitrate},
                std::int64_t{r.bit_depth}, std::int64_t{r.sample_rate}, r.analysis_path);
    for (const ExportCue& c : t.cues) {
      // As in the vendor's own library: 0 is a memory point, hot cues A, B, C are 1-3 and D to H are 5-9.
      const std::int64_t kind = !c.hot ? 0 : c.slot < 4 ? c.slot : c.slot + 1;
      const bool loop = c.loop_end_ms >= 0;
      cue.row(++cue_id, std::int64_t{t.id}, kind, std::int64_t{c.color_id}, c.label, c.time_ms * 1000,
              loop ? c.loop_end_ms * 1000 : std::int64_t{-1}, c.time_ms * 150 / 1000,
              loop ? c.loop_end_ms * 150 / 1000 : std::int64_t{0});
    }
  }

  Insert list(db, "INSERT INTO playlist(playlist_id,sequenceNo,name,attribute,playlist_id_parent) VALUES(?,?,?,?,?)");
  Insert entry(db, "INSERT OR IGNORE INTO playlist_content VALUES(?,?,?)");  // the key allows a track once per list
  std::map<int, std::int64_t> siblings;
  for (const ExportPlaylist& p : playlists) {
    const std::int64_t seq = ++siblings[p.parent_id], folder = p.is_folder ? 1 : 0;
    if (p.parent_id == 0)
      list.row(std::int64_t{p.id}, seq, p.name, folder, nullptr);
    else
      list.row(std::int64_t{p.id}, seq, p.name, folder, std::int64_t{p.parent_id});
    if (p.is_folder) continue;
    std::int64_t n = 0;
    for (const int track : p.track_ids) entry.row(std::int64_t{p.id}, std::int64_t{track}, ++n);
  }
  Insert property(db, "INSERT INTO property VALUES('',?,?,?,0,0)");
  property.row(std::string("1000"), static_cast<std::int64_t>(tracks.size()), today);
}

}  // namespace

bool write_onelibrary(const std::string& path, const std::string& key, const std::vector<OneLibraryTrack>& tracks,
                      const std::vector<ExportPlaylist>& playlists, const std::string& today, std::string& error) {
  sqlite3* raw = nullptr;
  const int opened = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  const std::unique_ptr<sqlite3, Close> db(raw);
  try {
    if (opened != SQLITE_OK) throw Failure{"cannot create the file"};
    std::string quoted;
    for (const char c : key) quoted += c == '\'' ? std::string("''") : std::string(1, c);
    exec(raw, "PRAGMA key = '" + quoted + "'");
    exec(raw, "PRAGMA journal_mode = MEMORY");
    exec(raw, "BEGIN");
    exec(raw, kSchema);
    fill(raw, tracks, playlists, today);
    exec(raw, "COMMIT");
  } catch (const Failure& f) {
    error = "export: OneLibrary database: " + f.what;
    return false;
  }
  return true;
}

}  // namespace deckhand::usbexport::detail
