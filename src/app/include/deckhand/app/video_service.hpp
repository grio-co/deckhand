#pragma once
// The application side of the video decks (docs/VIDEO.md): one VideoMixer behind a mutex, the link file video-links.json in
// the data folder, the settings (library keys "video.*") and the output window hooks the shell provides. Everything is inert
// while video.enabled is false (the default): no clip is opened, no decoder thread runs, no window exists. The UI thread calls
// tick() once per frame; the REST routes and the panel call the rest from any thread.
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace deckhand {

class Library;

class VideoService {
 public:
  static constexpr int kDecks = 4;

  struct Settings {
    bool enabled = false;
    int width = 1280, height = 720;
    std::string transition = "fade";  // cut, fade, additive, luma_key
    bool follow_audio_crossfader = true;
    double crossfader = 0.5;          // used when follow_audio_crossfader is false
    int display = 0;                  // output display, 0 = main
    bool fullscreen = false;          // the output window goes full screen when it opens
  };
  struct Clip {
    bool loaded = false;
    std::string path, name;
    bool still = false;
    double duration = 0;
    int width = 0, height = 0;
    double offset = 0;  // seconds of track time at which the clip starts
    bool loop = true;   // false: hold the last frame
    double fader = 1;
    std::string error;  // last decoder message
  };
  struct Link {
    std::int64_t track_id = 0;
    std::string path;
    double offset = 0;
    bool loop = true;
  };
  struct DeckState {  // what the UI knows of one deck on this frame
    bool has_track = false;
    std::int64_t track_id = 0;
    double track_time = 0;  // seconds
    double rate = 1;        // >= 0
    bool reverse = false;
    bool paused = true;
  };
  struct OutputState {
    bool available = false;  // the shell can show an output window
    bool open = false, fullscreen = false;
    int displays = 0;
  };
  // Supplied by the shell (empty = no output window on this platform). Callable from any thread.
  struct OutputHooks {
    std::function<int()> display_count;
    std::function<bool(int)> open;
    std::function<void()> close;
    std::function<bool()> is_open;
    std::function<void(bool)> set_fullscreen;
    std::function<bool()> is_fullscreen;
    std::function<void(const std::uint8_t*, int, int, int)> present;  // B,G,R,A bytes, stride in bytes
  };
  struct Preview {
    std::uint64_t generation = 0;
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
  };

  explicit VideoService(const std::string& data_dir);
  ~VideoService();
  VideoService(const VideoService&) = delete;
  VideoService& operator=(const VideoService&) = delete;

  static bool compiled();            // the video module is part of this build
  static bool decoding_available();  // video files (not only stills) can be decoded here
  static std::string unavailable_message();  // "video decoding is not available on this platform yet"
  static const char* const* transitions(int& count);

  void set_output_hooks(OutputHooks h);

  Settings settings() const;
  // Validates (false + error on a bad value), applies and returns the stored settings. Turning video off unloads the clips and closes
  // the output window; turning it on re-reads the track of every deck.
  bool apply_settings(const Settings& s, std::string& error);
  static Settings load_settings(Library& lib);
  static void store_settings(Library& lib, const Settings& s);
  static bool validate(const Settings& s, std::string& error);

  // ---- clips (deck is 0-based)
  Clip clip(int deck) const;
  bool load_clip(int deck, const std::string& path, std::string& error);
  void unload_clip(int deck);
  bool set_mapping(int deck, double offset, bool loop);
  void set_fader(int deck, double v);
  double fader(int deck) const;

  // ---- links (track id -> clip), kept in video-links.json
  std::vector<Link> links() const;
  bool find_link(std::int64_t track_id, Link& out) const;
  bool set_link(std::int64_t track_id, const std::string& path, double offset, bool loop, std::string& error);
  bool remove_link(std::int64_t track_id);
  // Links the track on `deck` to the clip loaded there (with its offset and loop).
  bool link_deck_clip(int deck, std::int64_t track_id, std::string& error);

  // ---- output window
  OutputState output_state() const;
  bool output_open(std::string& error);
  void output_close();
  bool output_set_fullscreen(bool on, std::string& error);

  // A video.* control (the part after "video."): toggle, output.open, output.fullscreen, deck1.fader .. deck4.fader, crossfader,
  // transition.next. False with the reason in `error`.
  bool control(const std::string& action, bool has_value, double value, std::string& error);

  // ---- per frame (UI thread)
  void tick(const std::array<DeckState, kDecks>& decks, double audio_crossfader, double now_seconds);
  // True and fills `out` when the picture changed since out.generation. The picture is scaled to at most max_w wide.
  bool preview(int max_w, Preview& out) const;
  std::string last_error() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace deckhand
