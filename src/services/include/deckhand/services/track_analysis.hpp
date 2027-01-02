#pragma once
// Runs the analysis module on a decoded track and shapes the result for the library.
#include <string>
#include <vector>

#include "deckhand/analysis/analysis.hpp"
#include "deckhand/audio/track.hpp"
#include "deckhand/library/library.hpp"

namespace deckhand {

struct TrackAnalysis {
  bool has_grid = false, has_key = false, has_gain = false;
  std::vector<BeatSection> grid;
  double bpm = 0;
  std::string key;     // wheel notation, e.g. "8A"
  double gain_db = 0;  // trim that brings the track to the reference loudness
  bool has_audible = false;
  double first_audible_ms = 0, last_audible_ms = 0;
  double suggested_cue_ms = 0;  // load cue: first confident downbeat at or after the first sound
  bool has_phrases = false;     // phrase analysis succeeded (a track too short or silent has none)
  StoredPhrases phrases;        // shaped for Library::set_phrases
};

// Phrase data between the analysis module and the library's stored form.
StoredPhrases to_stored_phrases(const PhraseAnalysis& p);
PhraseAnalysis from_stored_phrases(const StoredPhrases& s);

// The tempo mode and Automatic threshold for one track: its own override ("grid.tempo.<id>"), else the setting
// "grid.tempo_mode" (auto, steady, dynamic) with "grid.dynamic_percent".
constexpr int kDynamicPercentDefault = 15, kDynamicPercentMin = 5, kDynamicPercentMax = 50;
AnalysisOptions analysis_options(Library& lib, std::int64_t track_id);
std::string tempo_override_key(std::int64_t track_id);

// The grid the library stores for the analyser's tempo sections (`bpm`: the track's tempo; `length_ms`: its length).
// Sections within 0.15 BPM of the tempo whose first beats fall within kSameGridMs of the previous section's beats are
// one grid and become a single section from the start of the track; anything else is stored as analysed.
constexpr double kSameGridMs = 30.0;
std::vector<BeatSection> grid_for_library(const std::vector<TempoSection>& sections, double bpm, double length_ms);

TrackAnalysis analyse_track(const TrackAudio& audio, const AnalysisOptions& options = {});

// Where a track starts when it is loaded, in ms: the user's own main cue, else the analysis suggestion according to the
// setting `load_cue_mode` (first_downbeat (default) | first_sound | file_start), else 0. A track analysed before load cues
// existed gets a cheap level scan for its first sound here (no beat or key analysis) and keeps the result.
double initial_cue_ms(Library& lib, std::int64_t track_id, const TrackAudio& audio);

}  // namespace deckhand
