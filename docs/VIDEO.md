# Video decks

First slice of "Video decks: mix video files, stills and camera input in step with the audio". Module `src/video`
(`dh_video`, CMake option `DECKHAND_WITH_VIDEO`, default ON). Video never carries audio: the audio engine is untouched.

## What exists

| Piece | Where | Notes |
| --- | --- | --- |
| Frames | `frame.hpp` | CPU buffers, packed B,G,R,A, immutable, shared by `FramePtr` |
| Sources | `source.hpp` | `FrameSource::frame_at(t, velocity, jumped)` never blocks; `SyntheticSource` (tests), `StillSource` (PPM everywhere; PNG/JPEG/BMP/GIF/TIFF/HEIC through ImageIO on macOS, WIC on Windows, FFmpeg's image decoders on Linux), macOS decoder (AVAssetReader, hardware decode, own thread, 16-frame cache, pictures scaled to 1280 on the long side); Linux decoder (FFmpeg libavformat/libavcodec/libswscale, `ffmpeg_decoder.cpp`) and Windows decoder (Media Foundation Source Reader, software decode, `mf_decoder.cpp`) on the same thread and cache model (`threaded_source.hpp`: seek plus sequential decode, reverse play re-decodes from the key frame before the wanted time into the cache); a build without FFmpeg reports "video decoding is not available on this platform yet" |
| Mapping | `mapping.hpp` | track time -> clip time with per-link offset, loop or hold; `VideoSlot` follows one deck and detects seeks (movement the clock and rate do not explain, over 0.25 s) |
| Compositor | `compositor.hpp` | aspect-fit bilinear scaling, four layers, integer maths (bit-exact), transitions cut, fade, additive, luma-key; row-wise, spread over a small persistent worker pool (`parallel.hpp`, `DECKHAND_VIDEO_THREADS` overrides the count, 0 = calling thread only), recycled output frames, cached scaling tables: about 2 ms per 1080p frame with two layers (`test_video_bench`) |
| Link table | `link_table.hpp` | `track id -> clip path + offset + loop` in its own JSON file (`{"version":1,"links":[...]}`), written through a temp file and rename; no library schema change |
| Facade | `mixer.hpp` | `VideoMixer`: load/unload clips, links, settings, `tick()` returning the latest output and a generation counter |
| Output window | `platform/macos/VideoOutput` | `dh_video_output.h` C functions, AppKit window with display choice and full screen |

Decks 0 and 2 form the left side of the video crossfader, decks 1 and 3 the right side. Within a side the faded layers
are added and clamped. Transitions (x = crossfader 0..1):

- cut: x < 0.5 left, otherwise right
- fade: `L(1-x) + R x`
- additive: `L min(1,2(1-x)) + R min(1,2x)`, clamped
- luma-key: the right side is keyed over the left by brightness; x=0 left only, x=1 right only, the bright parts of the right appear first

Nothing visible gives opaque black at the output size.

## Calling it

One `VideoMixer` lives on the UI thread (not thread safe). Once per UI frame, fill `TickInput` (per deck: `has_track`,
`track_id`, `track_time` seconds, `rate`, `reverse`, `paused`, video `fader`; plus the audio crossfader 0..1 and a monotonic
`now`) and call `tick()`. When `generation` changed, hand `frame->bgra` to `dh_video_output_present`. On a track load call
`on_track_loaded(deck, track_id)`; it loads the linked clip or clears the deck. With `settings().enabled == false` (the default)
`tick` and `on_track_loaded` do nothing.

## Not done in this slice

- Camera input (needs a permission prompt): not started.
- GPU compositing, rotation metadata of phone videos (ignored on every platform: a portrait phone clip shows sideways), clip audio (by design never). The Windows decoder uses software decoding only (no DXVA), the Linux one FFmpeg's own decoders (no VAAPI).
- Frame-accurate scrubbing for long-GOP files is best effort: a seek decodes from the previous key frame, so the first picture after a far jump can lag a few tens of milliseconds.

## In the app

`VideoService` (`src/app/video_service.*`) owns the one `VideoMixer` behind a mutex and is the only thing the rest of the app talks to.
Everything is inert while `video.enabled` is off (the default): no clip is opened, no decoder thread runs, no window exists, and `tick`
reads nothing. Turning video off unloads every clip and closes the output window.

- Per frame (`App::video_tick`): each deck's position, rate, direction and play state, and the audio crossfader go into `tick()`. A new track
  on a deck loads the clip linked to it (or drops the deck's clip); a clip loaded by hand stays until the track changes.
- Settings, library keys: `video.enabled`, `video.width`, `video.height`, `video.transition` (cut, fade, additive, lumakey),
  `video.follow_audio_crossfader`, `video.crossfader`, `video.display`, `video.fullscreen`. Whatever changes them (panel, shortcut, REST)
  is written back by the UI thread on the next frame.
- Links: `video-links.json` in the data folder, loaded at start and saved on every change.
- Panel: `ui.video` (default shortcut `Mod+Alt+Shift+G`, also a button in the settings): enable, output window (open or close, full screen,
  display), size, transition, follow the audio crossfader or a video crossfader, a clip path (with a "Choose..." file dialog where the shell
  has one), and per deck: load, link to the track on the deck, clear, offset, loop or hold, video fader; a small preview of the output
  picture. Without a decoder the panel says "Video files cannot be decoded on this platform yet" and pictures (PPM, plus the usual formats
  on macOS) still work.
- Controls (keymap, `/v1/controls`, scheduled): `video.toggle`, `video.output.open`, `video.output.fullscreen`, `video.deck1.fader` ..
  `video.deck4.fader`, `video.crossfader` (also stops following the audio crossfader), `video.transition.next`. Controller map files address
  the engine only, so a controller reaches them through the keymap.
- REST: `GET/PUT /v1/video/settings`, `POST /v1/video/output/open`, `POST /v1/video/output/fullscreen`, `GET /v1/video/links`,
  `PUT/DELETE /v1/video/links/{track_id}`, `POST /v1/decks/{deck}/video/load`, `DELETE /v1/decks/{deck}/video` (docs/openapi.yaml).
- Shells: `dh_platform` carries the optional `video_*` output-window callbacks and `choose_file` (capi.h). The macOS shell and DeckHandKit
  fill them from `dh_video_output.h`; the Windows and Linux shells leave them NULL, so opening the window answers "not available yet".
