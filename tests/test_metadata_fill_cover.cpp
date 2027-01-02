// Covers for matched tracks: the picture frame written into an MP3's ID3v2 tag (what is kept, what is refused), the store and the
// one request per release, redirects to the archive's download hosts, and the background tagger's cover pass. The transport is
// canned: nothing here reaches the network. Every file is made here, in a temporary folder.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "check.hpp"
#include "deckhand/metadata/cover.hpp"
#include "deckhand/metadata/metadata.hpp"
#include "deckhand/metadata/tagger.hpp"
#include "http_parse.hpp"

using namespace deckhand;
namespace md = deckhand::metadata;
namespace fs = std::filesystem;

namespace {

const char* const kRelease = "0f0e0d0c-1111-4222-8333-444455556666";
const char* const kOther = "aaaaaaaa-1111-4222-8333-444455556666";

struct FakeClock : md::Clock {
  std::int64_t t = 100000;
  std::int64_t now_ms() override { return t; }
  void sleep_ms(std::int64_t ms) override { t += ms; }
};

struct FakeTransport : md::Transport {
  std::vector<std::string> urls;
  std::vector<std::string> redirect_hosts;
  int status = 200;
  std::string body;
  md::HttpResponse get(const md::HttpRequest& r) override {
    urls.push_back(r.url);
    redirect_hosts = r.redirect_hosts;
    md::HttpResponse x;
    x.status = status;
    x.body = status == 200 ? body : std::string();
    return x;
  }
};

struct TempDir {
  fs::path dir;
  explicit TempDir(const char* name) {
    dir = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  std::string path(const char* name) const { return (dir / name).generic_string(); }
};

void put(const std::string& p, const std::string& bytes) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
std::string get(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::string jpeg(std::size_t n) {
  std::string s = "\xFF\xD8\xFF\xE0";
  for (std::size_t i = s.size(); i < n; ++i) s.push_back(static_cast<char>(i * 7 + 3));
  return s;
}
std::string audio(std::size_t n) {
  std::string s = "\xFF\xFB\x90\x64";
  for (std::size_t i = s.size(); i < n; ++i) s.push_back(static_cast<char>(i * 13 + 1));
  return s;
}
std::string synchsafe(std::uint32_t v) {
  std::string s;
  for (int shift = 21; shift >= 0; shift -= 7) s.push_back(static_cast<char>((v >> shift) & 0x7F));
  return s;
}
std::string be32(std::uint32_t v) {
  std::string s;
  for (int shift = 24; shift >= 0; shift -= 8) s.push_back(static_cast<char>((v >> shift) & 0xFF));
  return s;
}
std::string frame(int version, const char* id, const std::string& content) {
  return std::string(id) + (version == 4 ? synchsafe(static_cast<std::uint32_t>(content.size())) : be32(static_cast<std::uint32_t>(content.size()))) +
         std::string(2, '\0') + content;
}
std::string tag(int version, const std::string& frames, std::size_t padding, char flags = 0) {
  std::string s = "ID3";
  s.push_back(static_cast<char>(version));
  s.push_back('\0');
  s.push_back(flags);
  return s + synchsafe(static_cast<std::uint32_t>(frames.size() + padding)) + frames + std::string(padding, '\0');
}

// The frames of a well-formed ID3v2.3 / 2.4 tag at the start of `file`, and where the tag ends.
struct Parsed {
  int version = 0;
  std::vector<std::pair<std::string, std::string>> frames;
  std::size_t end = 0;
};
Parsed parse(const std::string& file) {
  Parsed p;
  CHECK(file.size() >= 10 && file.compare(0, 3, "ID3") == 0 && file[5] == 0);
  p.version = file[3];
  const auto u = [&](std::size_t i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(file[i])); };
  const std::size_t body = (u(6) << 21) | (u(7) << 14) | (u(8) << 7) | u(9);
  p.end = 10 + body;
  CHECK(p.end <= file.size());
  std::size_t pos = 10;
  while (pos + 10 <= p.end && file[pos] != 0) {
    const std::size_t n = p.version == 4 ? (u(pos + 4) << 21) | (u(pos + 5) << 14) | (u(pos + 6) << 7) | u(pos + 7)
                                         : (u(pos + 4) << 24) | (u(pos + 5) << 16) | (u(pos + 6) << 8) | u(pos + 7);
    CHECK(pos + 10 + n <= p.end);
    p.frames.emplace_back(file.substr(pos, 4), file.substr(pos + 10, n));
    pos += 10 + n;
  }
  for (std::size_t i = pos; i < p.end; ++i) CHECK(file[i] == 0);
  return p;
}
std::string apic(const std::string& picture) { return std::string(1, '\0') + "image/jpeg" + std::string(1, '\0') + "\x03" + std::string(1, '\0') + picture; }

struct FakeProvider : md::Provider {
  int searches = 0;
  std::string name() const override { return "Fake"; }
  md::SearchResult search(const md::TrackQuery& q, const std::atomic<bool>*) override {
    ++searches;
    md::SearchResult r;
    r.ok = true;
    md::Candidate c;
    c.recording_id = "rec-1";
    c.release_id = kRelease;
    c.title = q.title;
    c.artist = q.artist;
    c.album = "Dusk Tapes";
    c.status = "Official";
    c.primary_type = "Album";
    c.duration_ms = q.duration_ms;
    r.candidates.push_back(c);
    return r;
  }
  bool detail(md::Candidate&, const std::atomic<bool>*, std::string*) override { return true; }
};

}  // namespace

int main() {
  {  // small parts
    CHECK(md::picture_format(jpeg(40)) == "jpeg" && md::picture_format("\x89PNG\r\n\x1a\n....") == "png");
    CHECK(md::picture_format("GIF89a").empty() && md::picture_format("").empty());
    CHECK(md::is_mp3_name("/m/a.mp3") && md::is_mp3_name("/m/A.MP3") && !md::is_mp3_name("/m/a.flac") && !md::is_mp3_name("mp3"));
    CHECK(md::cover_state_from_name("embedded") == md::CoverState::Embedded && md::cover_state_from_name("x") == md::CoverState::Unknown);
    // a redirect leaves the host only for a host that was named, or a sub-domain of it
    md::http::Url base;
    CHECK(md::http::parse_https_url("https://coverartarchive.org/release/x/front-500", &base));
    const std::vector<std::string> allow = {"archive.org"};
    CHECK(md::http::resolve_redirect(base, "https://archive.org/download/a.jpg").empty());
    CHECK(md::http::resolve_redirect(base, "https://archive.org/download/a.jpg", allow) == "https://archive.org/download/a.jpg");
    CHECK(md::http::resolve_redirect(base, "https://ia800.us.archive.org/1/a.jpg", allow) == "https://ia800.us.archive.org/1/a.jpg");
    CHECK(md::http::resolve_redirect(base, "https://evilarchive.org/a.jpg", allow).empty());
    CHECK(md::http::resolve_redirect(base, "https://archive.org.evil.example/a.jpg", allow).empty());
    CHECK(md::http::resolve_redirect(base, "http://archive.org/a.jpg", allow).empty());
  }

  TempDir tmp("deckhand-test-cover");
  const std::string pic = jpeg(300), sound = audio(5000);

  {  // ID3v2.3: the frames that were there stay byte for byte, the picture is added, the audio is the same
    const std::string f = tmp.path("v23.mp3");
    const std::string title = frame(3, "TIT2", std::string(1, '\0') + "Nightfall");
    put(f, tag(3, title, 64) + sound);
    CHECK(md::id3_picture_state(f) == md::TagPicture::HasNot);
    std::string msg;
    CHECK(md::embed_id3_picture(f, pic, &msg) == md::Embed::Done);
    const std::string now = get(f);
    const Parsed p = parse(now);
    CHECK(p.version == 3 && p.frames.size() == 2 && p.frames[0].first == "TIT2" && p.frames[0].second == std::string(1, '\0') + "Nightfall");
    CHECK(p.frames[1].first == "APIC" && p.frames[1].second == apic(pic));
    CHECK(now.substr(p.end) == sound);
    CHECK(md::id3_picture_state(f) == md::TagPicture::Has);
    // a file that has a picture is never changed again
    CHECK(md::embed_id3_picture(f, jpeg(500), &msg) == md::Embed::HasPicture && get(f) == now);
    // no temporary file is left beside it
    int beside = 0;
    for (const auto& e : fs::directory_iterator(tmp.dir)) beside += e.path().filename().string().find("dhcover") != std::string::npos ? 1 : 0;
    CHECK(beside == 0);
  }
  {  // ID3v2.4: frame sizes are written the way that version writes them (300 bytes would read as 172 otherwise)
    const std::string f = tmp.path("v24.mp3");
    const std::string artist = frame(4, "TPE1", std::string(1, '\3') + "Aurora Vale"), big = frame(4, "COMM", std::string(200, 'x'));
    put(f, tag(4, artist + big, 0) + sound);
    CHECK(md::embed_id3_picture(f, pic) == md::Embed::Done);
    const std::string now = get(f);
    const Parsed p = parse(now);
    CHECK(p.version == 4 && p.frames.size() == 3 && p.frames[0].first == "TPE1" && p.frames[1].second == std::string(200, 'x'));
    CHECK(p.frames[2].first == "APIC" && p.frames[2].second == apic(pic) && now.substr(p.end) == sound);
  }
  {  // no tag: one is put in front of the audio
    const std::string f = tmp.path("bare.mp3");
    put(f, sound);
    CHECK(md::embed_id3_picture(f, pic) == md::Embed::Done);
    const std::string now = get(f);
    const Parsed p = parse(now);
    CHECK(p.version == 3 && p.frames.size() == 1 && p.frames[0].first == "APIC" && now.substr(p.end) == sound);
  }
  {  // everything this code is not sure of is refused, and the file stays as it was
    const std::string title = frame(3, "TIT2", std::string(1, '\0') + "Nightfall");
    std::string v22 = tag(2, "", 20), cut = tag(3, title, 64);
    cut.resize(cut.size() - 30);  // the header promises more than the file holds
    std::string junk = tag(3, title, 16);
    junk[junk.size() - 4] = 'x';  // something after the frames that is not padding
    std::string bad_size = tag(3, title, 16);
    bad_size[10 + 4] = '\x7F';    // a frame that says it is larger than the tag
    const std::vector<std::pair<const char*, std::string>> refused = {
        {"riff.mp3", std::string("RIFF....WAVEfmt ") + sound},
        {"v22.mp3", v22 + sound},
        {"unsync.mp3", tag(3, title, 16, static_cast<char>(0x80)) + sound},
        {"extended.mp3", tag(3, title, 16, 0x40) + sound},
        {"footer.mp3", tag(4, frame(4, "TIT2", "x"), 16, 0x10) + sound},
        {"cut.mp3", cut},
        {"junk.mp3", junk + sound},
        {"badsize.mp3", bad_size + sound},
        {"tiny.mp3", "ID3"},
    };
    for (const auto& [name, bytes] : refused) {
      const std::string f = tmp.path(name);
      put(f, bytes);
      std::string msg;
      CHECK(md::id3_picture_state(f) == md::TagPicture::Unsupported);
      CHECK(md::embed_id3_picture(f, pic, &msg) == md::Embed::Unsupported && !msg.empty() && get(f) == bytes);
    }
    const std::string f = tmp.path("ok.mp3");
    put(f, sound);
    CHECK(md::embed_id3_picture(f, "not a picture") == md::Embed::Error && get(f) == sound);
    CHECK(md::embed_id3_picture(tmp.path("missing.mp3"), pic) == md::Embed::Error);
  }

  {  // the store: one request per release, kept, linked to the file, written into MP3s only
    const std::string dir = tmp.path("covers");
    auto tr = std::make_shared<FakeTransport>();
    tr->body = pic;
    md::RatePolicy once;
    once.max_retries = 0;
    md::Covers covers(dir, std::make_shared<md::RateLimitedClient>(tr, std::make_shared<FakeClock>(), "DeckHand/test", once));
    CHECK(covers.url_of(kRelease) == std::string("https://coverartarchive.org/release/") + kRelease + "/front-500");
    const std::string a = tmp.path("a.mp3"), b = tmp.path("b.mp3"), flac = tmp.path("c.flac");
    put(a, sound);
    put(b, sound);
    put(flac, "fLaC....");
    // a release id that is not one never becomes a request or a file name
    CHECK(covers.cover(a, "../../etc/passwd", true).state == md::CoverState::None && tr->urls.empty());
    CHECK(covers.cover(a, "rel-1", true).state == md::CoverState::None && tr->urls.empty());
    // embedding off: kept and linked, the file untouched
    CHECK(covers.cover(a, kRelease, false).state == md::CoverState::Stored && tr->urls.size() == 1 && get(a) == sound);
    CHECK(tr->urls[0] == covers.url_of(kRelease) && tr->redirect_hosts == std::vector<std::string>{"archive.org"});
    CHECK(!covers.file_of(kRelease).empty() && get(covers.file_of(kRelease)) == pic && covers.file_for_track(a) == covers.file_of(kRelease));
    CHECK(covers.file_for_track(b).empty());
    // embedding on: written into the MP3, from the store (no second request for the same release)
    CHECK(covers.cover(a, kRelease, true).state == md::CoverState::Embedded && covers.cover(b, kRelease, true).state == md::CoverState::Embedded);
    CHECK(tr->urls.size() == 1 && md::id3_picture_state(a) == md::TagPicture::Has && md::id3_picture_state(b) == md::TagPicture::Has);
    // a file with a picture of its own: nothing is asked, nothing is written
    const std::string had = get(a);
    CHECK(covers.cover(a, kOther, true).state == md::CoverState::Own && tr->urls.size() == 1 && get(a) == had);
    // not an MP3: kept for DeckHand to show, the file untouched
    CHECK(covers.cover(flac, kRelease, true).state == md::CoverState::Stored && get(flac) == "fLaC...." && !covers.file_for_track(flac).empty());
    // a tag that cannot be extended: kept, the file untouched
    const std::string odd = tmp.path("odd.mp3"), odd_bytes = tag(2, "", 20) + sound;
    put(odd, odd_bytes);
    CHECK(covers.cover(odd, kRelease, true).state == md::CoverState::Unsupported && get(odd) == odd_bytes && !covers.file_for_track(odd).empty());
    // the archive has none: remembered, not asked again
    const std::string d = tmp.path("d.mp3");
    put(d, sound);
    tr->status = 404;
    CHECK(covers.cover(d, kOther, true).state == md::CoverState::None && tr->urls.size() == 2);
    CHECK(covers.cover(d, kOther, true).state == md::CoverState::None && tr->urls.size() == 2 && get(d) == sound);
    // the service is busy: a failure, to be tried again
    const char* const third = "bbbbbbbb-1111-4222-8333-444455556666";
    tr->status = 503;
    CHECK(covers.cover(d, third, true).state == md::CoverState::Failed && get(d) == sound);
    tr->status = 200;
    CHECK(covers.cover(d, third, true).state == md::CoverState::Embedded);
    // an answer that is not a picture is no cover
    const char* const fourth = "cccccccc-1111-4222-8333-444455556666";
    const std::string e = tmp.path("e.mp3");
    put(e, sound);
    tr->body = "<html>";
    CHECK(covers.cover(e, fourth, true).state == md::CoverState::None && get(e) == sound);
    // without a network only what is stored is used
    md::Covers offline(dir, nullptr);
    CHECK(offline.cover(e, kRelease, true).state == md::CoverState::Embedded);
    put(e, sound);
    CHECK(offline.cover(e, "dddddddd-1111-4222-8333-444455556666", true).state == md::CoverState::Failed && get(e) == sound);
  }

  {  // the tagger: a matched file gets its cover in the pass after its lookup, and is not looked up again for having changed
    const std::string music = tmp.path("music");
    fs::create_directories(music);
    const std::string f = music + "/night.mp3", wav = music + "/night.wav";
    put(f, sound);
    put(wav, "RIFF....");
    auto tr = std::make_shared<FakeTransport>();
    tr->body = pic;
    auto covers = std::make_shared<md::Covers>(tmp.path("tagger-covers"), std::make_shared<md::RateLimitedClient>(tr, std::make_shared<FakeClock>(), "DeckHand/test"));
    auto provider = std::make_shared<FakeProvider>();
    md::Tagger::Hooks h;
    std::int64_t now = 2000000000;
    h.list = [&](const std::string&) {
      std::vector<md::FileInfo> v;
      for (const std::string& p : {f, wav}) {
        md::FileInfo i;
        CHECK(md::file_info(p, i));
        v.push_back(i);
      }
      return v;
    };
    h.read_tags = [](const std::string&, md::TrackQuery& q) {
      q.artist = "Aurora Vale";
      q.title = "Nightfall";
      q.duration_ms = 241000;
      return true;
    };
    h.now = [&] { return now; };
    md::TaggerConfig c;
    c.enabled = true;
    c.folders = {music};
    CHECK(c.covers && c.embed_covers);  // both are on unless switched off
    md::ResultStore store;
    {
      md::TaggerConfig off = c;
      off.covers = false;
      md::Tagger t(off, store, provider, nullptr, h);
      t.set_covers(covers);
      const auto pass = t.run_once(10);
      CHECK(pass.looked_up == 2 && pass.matched == 2 && pass.covers == 0 && tr->urls.empty() && get(f) == sound);
    }
    {
      md::TaggerConfig keep = c;
      keep.embed_covers = false;
      md::Tagger t(keep, store, provider, nullptr, h);
      t.set_covers(covers);
      const auto pass = t.run_once(10);
      CHECK(pass.looked_up == 0 && pass.covers == 2 && pass.embedded == 0 && tr->urls.size() == 1 && get(f) == sound);
      CHECK(store.find(f)->cover == "stored" && store.find(wav)->cover == "stored");
      CHECK(t.run_once(10).covers == 0);
    }
    {
      md::Tagger t(c, store, provider, nullptr, h);  // embedding switched on afterwards: the MP3 gets it, from the store
      t.set_covers(covers);
      const auto pass = t.run_once(10);
      CHECK(pass.looked_up == 0 && pass.covers == 1 && pass.embedded == 1 && tr->urls.size() == 1);
      CHECK(md::id3_picture_state(f) == md::TagPicture::Has && get(wav) == "RIFF....");
      md::FileInfo i;
      CHECK(md::file_info(f, i) && store.find(f)->cover == "embedded" && store.find(f)->size == i.size && store.find(f)->mtime == i.mtime);
      const auto again = t.run_once(10);  // the file is larger now, and still the file the answer is for
      CHECK(again.looked_up == 0 && again.covers == 0 && provider->searches == 2);
    }
    // the settings and a stored answer keep the cover fields through their files
    md::TaggerConfig d = c;
    d.embed_covers = false;
    const md::TaggerConfig back = md::TaggerConfig::from_json(d.to_json());
    CHECK(back == d && !(back == c) && back.covers && !back.embed_covers);
    const md::StoredLookup s = md::stored_from_json(md::stored_to_json(*store.find(f)));
    CHECK(s.cover == "embedded" && s.cover_tried == now && s.lookup.best.release_id == kRelease);
  }

  std::puts("metadata covers ok");
  return 0;
}
