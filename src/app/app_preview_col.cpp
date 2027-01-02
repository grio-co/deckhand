// The track list's preview column: every track's whole waveform with its cues, the way the deck overview shows the loaded
// one. The picture is a small overview kept in the library (Library::overview), written whenever a track is decoded (deck
// load, pre-listen), for the tracks of the playlist or folder open in the list, and for the highlighted track. A click
// in the waveform pre-listens from that point.
#include <algorithm>
#include <cmath>

#include "app_impl.hpp"
#include "deckhand/library/cloud.hpp"

namespace deckhand {

using namespace deckhand::detail;

// The track's waveform reduced to `columns` points for a picture of the whole track. Every point is mostly the average
// of the stretch it stands for, with a share of its peak: taking only the loudest moment of several seconds makes every
// column tall and the picture one solid block. The result is scaled so the loudest column is full height.
std::vector<WavePoint> App::pool_wave(const TrackAudio& audio, std::size_t columns) {
  const std::vector<WavePoint>& w = audio.drawn();
  std::vector<WavePoint> out;
  if (w.empty() || columns == 0) return out;
  std::vector<float> v(columns * 3, 0.0f);
  float top = 0;
  for (std::size_t c = 0; c < columns; ++c) {
    const std::size_t a = c * w.size() / columns, b = std::min(w.size(), std::max(a + 1, (c + 1) * w.size() / columns));
    float sum[3] = {0, 0, 0}, peak[3] = {0, 0, 0};
    for (std::size_t i = a; i < b; ++i) {
      const float p[3] = {static_cast<float>(w[i].low), static_cast<float>(w[i].mid), static_cast<float>(w[i].high)};
      for (int k = 0; k < 3; ++k) {
        sum[k] += p[k];
        peak[k] = std::max(peak[k], p[k]);
      }
    }
    const float n = static_cast<float>(std::max<std::size_t>(1, b - a));
    for (int k = 0; k < 3; ++k) {
      v[c * 3 + static_cast<std::size_t>(k)] = 0.75f * sum[k] / n + 0.25f * peak[k];
      top = std::max(top, v[c * 3 + static_cast<std::size_t>(k)]);
    }
  }
  const float scale = top > 1 ? 255.0f / top : 1.0f;
  out.resize(columns);
  for (std::size_t c = 0; c < columns; ++c) {
    out[c].low = static_cast<std::uint8_t>(std::min(255.0f, v[c * 3] * scale));
    out[c].mid = static_cast<std::uint8_t>(std::min(255.0f, v[c * 3 + 1] * scale));
    out[c].high = static_cast<std::uint8_t>(std::min(255.0f, v[c * 3 + 2] * scale));
  }
  return out;
}

std::vector<std::uint8_t> App::make_overview(const TrackAudio& audio, std::size_t columns) {
  std::vector<std::uint8_t> out;
  for (const WavePoint& p : pool_wave(audio, columns)) out.insert(out.end(), {p.low, p.mid, p.high});
  return out;
}

void App::store_overview(Library& lib, std::int64_t track_id, const TrackAudio& audio) {
  if (track_id <= 0 || !lib.overview(track_id).empty()) return;
  const std::vector<std::uint8_t> lmh = make_overview(audio);
  if (!lmh.empty()) lib.set_overview(track_id, lmh);
}

// One track is decoded and gets its overview (nothing happens when it has one, or cannot be decoded).
void App::overview_fill_job(Library& lib, std::int64_t track_id) {
  if (track_id > 0 && lib.overview(track_id).empty()) {
    if (const auto row = lib.track(track_id); row && !cloud_only(row->path)) {
      std::string error;
      if (const std::shared_ptr<TrackAudio> audio = decode_file(row->path, error)) store_overview(lib, track_id, *audio);
    }
  }
  overview_filled_id_ = track_id;  // the list reads it again
  overview_fill_pending_ = false;
}

// Which tracks get a waveform made: the ones of the playlist or folder that is open in the list, one at a time, and
// first of all the highlighted one. The whole collection is never worked through: there only the highlighted track.
// Only while the preview column is shown.
void App::overview_fill_tick(double now) {
  if (const std::int64_t filled = overview_filled_id_.exchange(0)) row_waves_.erase(filled);
  if (std::find(bcols_.begin(), bcols_.end(), "preview") == bcols_.end()) return;
  std::int64_t sel = 0;
  {
    std::lock_guard<std::mutex> lock(browse_mutex_);
    if (rows_dirty_) return;  // the list is being rebuilt
    const std::size_t n = rows_.size();
    if (sel_ >= 0 && sel_ < static_cast<int>(n)) sel = rows_.id(static_cast<std::size_t>(sel_));
    // the list changed (another playlist or folder, a search, a sort): its tracks are the ones to do
    const std::int64_t first = n ? rows_.id(0) : 0, last = n ? rows_.id(n - 1) : 0;
    if (view_ != overview_view_ || playlist_id_ != overview_playlist_ || n != overview_rows_ || first != overview_first_ || last != overview_last_) {
      overview_view_ = view_;
      overview_playlist_ = playlist_id_;
      overview_rows_ = n;
      overview_first_ = first;
      overview_last_ = last;
      overview_queue_.clear();
      overview_next_ = 0;
      if (view_ != TreeItem::Collection && view_ != TreeItem::Missing)  // (a missing file has no waveform to make)
        for (std::size_t i = 0; i < n; ++i) overview_queue_.push_back(rows_.id(i));
    }
  }
  if (sel != overview_sel_) {
    overview_sel_ = sel;
    overview_sel_since_ = now;
  }
  if (overview_fill_pending_) return;
  std::int64_t want = 0;
  if (sel > 0 && sel != overview_asked_ && now - overview_sel_since_ >= 0.25) {  // the highlighted track goes first
    overview_asked_ = sel;
    want = sel;
  } else if (overview_next_ < overview_queue_.size()) {
    want = overview_queue_[overview_next_++];
  }
  if (want <= 0) return;
  if (const auto it = row_waves_.find(want); it != row_waves_.end() && !it->second.lmh.empty()) return;  // known to have one
  overview_fill_pending_ = true;
  Job j;
  j.kind = Job::FillOverviews;
  j.track_id = want;
  post(j);
}

bool App::draw_row_wave(const Rect& cell, const TrackRow& t, bool pressed) {
  if (cell.w < 12 || cell.h < 6) return false;
  const double now = now_seconds();
  auto it = row_waves_.find(t.id);
  // Read from the library for the rows on screen only, a few a frame; read again now and then (new cues, the fill-in).
  if ((it == row_waves_.end() || now - it->second.fetched > (it->second.lmh.empty() ? 2.0 : 5.0)) && row_wave_fetches_ < 3) {
    ++row_wave_fetches_;
    if (row_waves_.size() > 600) row_waves_.clear();
    RowWave& w = row_waves_[t.id];
    w.lmh = lib_->overview(t.id);
    for (int k = 0; k < 3; ++k) {  // each band's quiet level: what a tenth of the track stays under, and a bit below that
      std::vector<std::uint8_t> v;
      for (std::size_t i = static_cast<std::size_t>(k); i < w.lmh.size(); i += 3) v.push_back(w.lmh[i]);
      w.floor[k] = 0;
      if (v.empty()) continue;
      std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 10), v.end());
      w.floor[k] = 0.7f * static_cast<float>(v[v.size() / 10]);
    }
    w.cues = lib_->cues(t.id);
    w.fetched = now;
    it = row_waves_.find(t.id);
  }
  dl_.rrect(cell.x, cell.y, cell.w, cell.h, 2, rgba(12, 13, 16, 150));
  if (it == row_waves_.end()) return false;
  const RowWave& w = it->second;
  const std::size_t n = w.lmh.size() / 3;
  const float mid = cell.y + cell.h / 2, half = cell.h / 2 - 1;
  if (n > 0) {
    // The three bands drawn over each other like the deck waveform: bass (blue) behind, mids (orange), highs (white) in
    // front. Each band is stretched between its own quiet level and its loudest and bent (squared), so a breakdown, a
    // build-up and a drop differ plainly in a strip this small instead of filling it from end to end.
    const int bars = std::max(1, static_cast<int>(cell.w));
    const float bw = cell.w / static_cast<float>(bars);
    static const Color kInk[3] = {rgba(36, 104, 255), rgba(255, 152, 38), rgba(248, 248, 248)};
    static const float kScale[3] = {1.0f, 0.76f, 0.46f};
    for (int k = 0; k < 3; ++k) {
      const float floor = w.floor[k], span = std::max(1.0f, 255.0f - floor);
      for (int b = 0; b < bars; ++b) {
        const std::size_t a = static_cast<std::size_t>(b) * n / static_cast<std::size_t>(bars);
        const std::size_t e = std::min(n, std::max(a + 1, static_cast<std::size_t>(b + 1) * n / static_cast<std::size_t>(bars)));
        std::uint8_t v = 0;
        for (std::size_t i = a; i < e; ++i) v = std::max(v, w.lmh[i * 3 + static_cast<std::size_t>(k)]);
        const float lvl = std::clamp((static_cast<float>(v) - floor) / span, 0.0f, 1.0f);
        const float hh = half * kScale[k] * (0.08f + 0.92f * lvl * lvl);
        if (v == 0 || hh < 0.4f) continue;
        dl_.rect(cell.x + static_cast<float>(b) * bw, mid - hh, bw, hh * 2, kInk[k]);
      }
    }
  }
  const double dur = static_cast<double>(t.duration_ms);
  if (dur > 0) {
    for (const Cue& c : w.cues) {  // memory cues: a small tick on top; hot cues: a line in the cue's colour
      const float x = cell.x + cell.w * static_cast<float>(std::clamp(c.start_ms / dur, 0.0, 1.0));
      if (c.slot < 0) {
        dl_.rect(x, cell.y, 1, 3, theme_.warn);
      } else {  // a small flag on top and a hairline, so the waveform stays readable under eight of them
        const Color col = c.color >= 0 ? rgba((c.color >> 16) & 255, (c.color >> 8) & 255, c.color & 255) : kHot[std::clamp(c.slot, 0, kHotCues - 1)];
        dl_.rect(x, cell.y, 1, cell.h, with_alpha(col, 150));
        dl_.rect(x - 1, cell.y, 3, 3, col);
      }
    }
  }
  for (int d = 0; d < kMaxDecks; ++d) {  // where the decks holding this track are
    const DeckView& v = views_[d];
    if (v.loaded && v.track_id == t.id && v.length > 0)
      dl_.rect(cell.x + cell.w * static_cast<float>(std::clamp(v.position / v.length, 0.0, 1.0)), cell.y, 1, cell.h, deck_color(d));
  }
  const PreviewView pv = engine_->preview();
  const bool mine = pv.loaded && pv.track_id == t.id && pv.length > 0;
  if (mine) dl_.rect(cell.x + cell.w * static_cast<float>(std::clamp(pv.position / pv.length, 0.0, 1.0)) - 1, cell.y - 1, 2, cell.h + 2, rgba(255, 255, 255));
  if (!pressed || !cell.contains(in_.x, in_.y)) return false;
  const double frac = std::clamp(static_cast<double>((in_.x - cell.x) / cell.w), 0.0, 1.0);
  Command c;
  if (mine) {  // already pre-listening to it: jump there and play
    c.op = Op::PreviewSeek;
    c.d = std::min(frac, 0.999) * pv.length;
    engine_->send(c);
    c.op = Op::PreviewPlay;
    c.i = 1;
    engine_->send(c);
    return true;
  }
  preview_seek_frac_ = frac;
  std::string error;
  if (!preview_start(t.id, true, error)) {
    preview_seek_frac_ = -1;
    if (!error.empty()) status_note_ = error;
  }
  return true;
}

}  // namespace deckhand
