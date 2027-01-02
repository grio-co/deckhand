#pragma once
// Skin-driven UI: loads a .dhskin, solves its layout, and draws and drives the generic widgets (panels,
// labels, buttons, knobs, faders, meters). Widgets that need application data or special interaction
// (waveforms, jog, pads, track browser, playlist tree, text fields) are handed to the SkinHost.
// Everything here runs on the UI thread. Coordinates are logical points (the layout is solved at scale 1
// for the window size in points; the DrawList applies the backing scale).
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "deckhand/gfx/draw.hpp"
#include "deckhand/i18n/i18n.hpp"
#include "deckhand/skin/skin.hpp"
#include "haptics.hpp"

namespace deckhand::ui {

struct Input {
  float x = 0, y = 0, scroll = 0;
  float magnify = 0;  // trackpad pinch since the last frame: > 0 spreads (zoom in)
  bool down = false, pressed = false, released = false;
  int clicks = 0;
  bool context = false;  // a right-click (or two-finger click) this frame, at x / y
  bool shift = false;
};

gfx::Color to_gfx(skin::Color c, float opacity = 1.0f);
gfx::Color lerp_color(gfx::Color a, gfx::Color b, float t);

// Colours the application's own overlays and complex widgets use. Built from the skin's tokens when it
// defines the usual names (bg panel panel2 line text dim accent ...), else defaults.
struct Theme {
  gfx::Color bg, panel, panel2, line, text, dim, accent, warn, good, hover;
  gfx::Color deck[4];
  static Theme defaults();
  static Theme from_skin(const skin::Skin& sk);
};

enum class Special { None, TempoRange, FxSelect, Step, SetValue };

// What a skin binding means to the application. The ONE place that spells the translation between skin
// names ("deck[1].play", "mixer.ch[2].eq.high") and control-table names ("deck1.play", "deck2.eq_high") or
// application actions is map_binding() in skin_view.cpp.
struct Target {
  enum class Type { None, Control, Action, Info } type = Type::None;
  std::string name;  // control-table name (Control), action id (Action), value id (Info)
  int deck = -1;     // 0-based deck for deck[N]. / mixer.ch[N]. bindings
  int index = -1;    // 0-based effect slot
  double lo = 0, hi = 1, def = 0;  // value range and the double-click default
  bool invert = false;             // fader runs the other way (tempo: faster towards the bottom)
  bool momentary = false;          // button acts on press and release (CUE)
  Special special = Special::None;
  double step = 0;
  explicit operator bool() const { return type != Type::None; }
};
Target map_binding(std::string_view skin_binding);

class SkinHost {
 public:
  virtual ~SkinHost() = default;
  virtual bool read_number(const Target&, double& v) = 0;
  virtual bool read_text(const Target&, std::string& out) = 0;
  virtual bool read_flag(const Target&) = 0;  // on-state of a toggle, or a `show=` condition
  virtual void press(const Target&) = 0;
  virtual void release(const Target&) = 0;
  virtual void set_number(const Target&, double v) = 0;
  // Seconds since the last beat of the deck the widget is bound to (negative if none).
  virtual double beat_age_ms(const Target&) = 0;
  // How brightly to light the widget bound to this control because it was just used (0 = not at all, 1 = fully).
  virtual float activity(const Target&) { return 0.0f; }
  // A finger should feel this (touch screens that can vibrate).
  virtual void felt(Haptic) {}
  // Called at the end of a frame, on top of every widget, for each control that was drawn lit (activity above zero):
  // the host may draw more there (AutoDJ's sparkles).
  virtual void control_lit(const Target&, const skin::Rect&, float /*lit*/) {}
  virtual void draw_custom(const skin::ResolvedWidget&, const Target&, const skin::Style&, const skin::Rect&) = 0;
};

class SkinView {
 public:
  SkinView(gfx::DrawList& dl, const i18n::Catalog& catalog) : dl_(dl), catalog_(catalog) {}
  ~SkinView() = default;
  SkinView(const SkinView&) = delete;
  SkinView& operator=(const SkinView&) = delete;

  // Loads a skin file or directory. Returns false with the messages in `error` when it does not parse.
  bool load(const std::string& path, std::string& error);
  bool loaded() const { return skin_ != nullptr; }
  const skin::Skin* skin() const { return skin_.get(); }
  const Theme& theme() const { return theme_; }
  bool has_window(const std::string& id) const { return skin_ && skin_->find_window(id); }
  // Another view of the same skin (one per window): shares the parsed skin and the uploaded images, so the GPU holds
  // each atlas once however many windows draw it. The other view keeps the images alive as long as any view uses them.
  void share_assets(const SkinView& primary);
  void set_touch(bool t) { touch_ = t; }

  // Solves the layout for the window in points, inside the safe-area insets. Cheap when nothing changed.
  void layout(const std::string& window, float w, float h, float il, float it, float ir, float ib);
  // Everything the layout produces is shifted by (x, y): a window drawn inside a bigger canvas (single-window fallback).
  void set_origin(float x, float y) { ox_ = x; oy_ = y; }
  const skin::Layout& current() const { return layout_; }
  float min_w() const { return min_w_; }
  float min_h() const { return min_h_; }

  void frame(SkinHost& host, const Input& in, double now_s);
  // Touch screens: a further finger (slot 0..kExtraFingers-1) on a button, knob or fader, beside the pointer given to
  // frame(). Call before frame(), each frame that finger is down or has just been lifted.
  static constexpr int kExtraFingers = 4;
  void extra_pointer(SkinHost& host, int slot, const Input& in);
  // What is at (x, y): the widget's index, or -1 for no list or zoomed waveform there. `wave` tells the two apart.
  int surface_at(float x, float y, bool& wave) const;
  // What the widget at (x, y) is bound to (nullptr: no widget there), without moving the pointer.
  const Target* target_at(float x, float y) const;
  // The widget under the pointer after frame() and what it is bound to (nullptr: none), for mouseover tips and menus.
  const skin::ResolvedWidget* hot_widget() const {
    return hot_ >= 0 && static_cast<std::size_t>(hot_) < layout_.widgets.size() ? &layout_.widgets[static_cast<std::size_t>(hot_)] : nullptr;
  }
  const Target* hot_target() const {
    return hot_ >= 0 && static_cast<std::size_t>(hot_) < slots_.size() ? &slots_[static_cast<std::size_t>(hot_)].target : nullptr;
  }

  // Resolved text of a widget (label/button), shared with the host for its own widgets.
  std::string text_of(const skin::ResolvedWidget& w, const Target& t, SkinHost& host, bool on);
  void draw_label(const skin::Rect& r, const std::string& s, const skin::Style& st, gfx::Align align, bool vcenter = true);
  bool bold_font(const skin::Style& st) const;
  std::string fit(const std::string& s, float size, int weight, float max_w);
  bool pointer_over_interactive(float x, float y) const;  // a widget that wants the pointer is at (x, y) (layout coordinates)
  // The widget rectangle of the last press that started on a button, layout coordinates (pop-ups anchor to it).
  const skin::Rect& last_press_rect() const { return press_rect_; }
  const std::string& window_id() const { return window_; }
  // Is anything painted at (x, y) (a visible background fill or sprite pixel)? Decides the opaque area of a transparent
  // window that declares neither mask nor shape.
  bool painted_at(float x, float y) const;
  // The rectangle of the widget with this id (layout coordinates); false when there is none.
  bool find_rect(const std::string& id, skin::Rect& out) const;

 private:
  struct Slot {
    Target target, show;
    skin::PathCurve curve;      // `path` widgets: the track, in viewbox units
    float vb_w = 0, vb_h = 0;   // viewbox of the path data
    bool show_negate = false;
    skin::Style shown;
    bool shown_valid = false;
    double started[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
  };
  void relayout(bool reset_slots);
  void draw_sprite(const std::string& sprite, const skin::Rect& r, float opacity, float radians);
  int pick(float x, float y) const;
  bool widget_hit(const skin::ResolvedWidget& w, const skin::Rect& r, float x, float y, bool force_alpha = false) const;  // rotation, alpha shape
  void draw_path_fader(const skin::ResolvedWidget& w, const Slot& slot, const skin::Style& st, const skin::Rect& r, double n);
  void draw_arc(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n);
  double path_value(const Slot& slot, const skin::Rect& r, float x, float y) const;
  skin::Rect hit_rect(const skin::ResolvedWidget& w) const;
  void draw_widget(int i, SkinHost& host, const Input& in, double now_s, double dt_ms, bool hidden);
  void draw_knob(const skin::ResolvedWidget& w, const Target& t, const skin::Style& st, const skin::Rect& r, double v, bool bipolar,
                 const std::string& label);
  void draw_hardware_fader(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n);
  void draw_hardware_knob(const skin::Style& st, float cx, float cy, float rad, double n);
  void draw_fader(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double n, bool bipolar);
  void draw_meter(const skin::ResolvedWidget& w, const skin::Style& st, const skin::Rect& r, double level);
  void handle_drag(SkinHost& host, const Input& in);
  void handle_pointer(SkinHost& host, const Input& in);  // press, release and drag of the current grab

  gfx::DrawList& dl_;
  const i18n::Catalog& catalog_;
  std::shared_ptr<const skin::Skin> skin_;
  Theme theme_ = Theme::defaults();
  skin::Layout layout_;
  std::vector<Slot> slots_;
  std::vector<char> hidden_;       // per widget: its own show= is false, or an ancestor's is
  struct LitMark {
    int widget = 0;
    skin::Rect rect;
    float lit = 0;
  };
  std::vector<LitMark> lit_marks_;  // the controls drawn lit this frame
  std::vector<char> node_hidden_;  // per skin node, as last handed to the layout solver
  struct Tex {
    std::uint32_t id = 0;
    int w = 0, h = 0;
  };
  struct TexSet {  // atlas name -> uploaded image (skin directories only); removes the images when the last view lets go
    explicit TexSet(gfx::DrawList& d) : dl(d) {}
    ~TexSet() {
      for (const auto& kv : map) dl.remove_image(kv.second.id);
    }
    gfx::DrawList& dl;
    std::map<std::string, Tex> map;
  };
  std::shared_ptr<TexSet> textures_;
  float ox_ = 0, oy_ = 0, ox_done_ = 0, oy_done_ = 0;  // origin as requested / as last solved
  skin::Rect press_rect_;
  std::size_t window_index_ = 0;
  std::string window_;
  float lw_ = 0, lh_ = 0, insets_[4] = {0, 0, 0, 0}, min_w_ = 0, min_h_ = 0;
  bool touch_ = false;
  int hot_ = -1, active_ = -1;
  float drag_y_ = 0, drag_x_ = 0;
  double drag_start_ = 0;
  HapticSlide slide_;
  StickySlide stick_;
  struct Grab {  // what one finger holds; the pointer's lives in the members above
    int active = -1;
    float drag_y = 0, drag_x = 0;
    double drag_start = 0;
    HapticSlide slide;
    StickySlide stick;
    bool down = false;
  };
  std::array<Grab, kExtraFingers> extra_{};
  void swap_grab(Grab& g);
  static double rest_of(const Target& t);  // where the control rests, in the drag's 0..1
  double last_now_ = 0;
};

}  // namespace deckhand::ui
