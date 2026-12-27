# Two-hour gig soak

Runs DeckHand like a set (two decks, effects, recording, overlay) for two hours and records whether the sound output
stayed clean. Tool: `tools/soak/soak.py` (Python standard library only; its own checks: `python3 tools/soak/test_soak.py`).

## Before
- Close other heavy work: no compiling, no exports, no backups. A busy Mac causes late callbacks that say nothing about
  DeckHand.
- Use a copy of the app with a file named `portable` beside it, so the run has its own library and settings. Keep the
  folder on a drive with room for the recording: 24-bit stereo is about 1 GB an hour at 48 kHz.
- Add 15 or more real tracks and put them in one playlist. Let the analysis finish.
- Load short samples into sampler slots 1 to 4 (the tool triggers them).
- For the overlay set `stream.overlay` to `1`; for OBS see [STREAMING.md](../STREAMING.md). Restart DeckHand after changing
  these. Add the overlay to an OBS scene and keep OBS open.
- Plug in the controller and choose its audio output. Turn off sleep: `caffeinate -dims` in another terminal.

## Run
    python3 tools/soak/soak.py run --minutes 120 --out DIR \
        --token-file APP_FOLDER/DeckHandData/api-admin-token.txt --playlist ID --drive --record --overlay

`--drive` starts automix on the playlist and moves an effect, a filter or a sampler pad every 20 to 60 seconds. Without
`--drive` and `--record` the tool only watches, for a set you play yourself.

Mix by hand on the controller for the first 20 minutes and for a few minutes every half hour. Touching a deck makes automix
yield; the tool starts it again when it has stopped. **Listen, and write down the time of anything you hear.**

Ctrl-C ends early and still writes the report. `soak.py report DIR` writes it again.

## Result
`DIR/summary.md`, `chart.svg`, `samples.csv`, `meta.json`. The verdict is PASS, FAIL, or INCOMPLETE when something could not
be judged (for example a run under two hours).

| Check | Passes when |
|---|---|
| Dropouts (xruns) | none during the run |
| Late callbacks | none took longer than its period |
| Engine kept running, API answered | no restart, no failed sample |
| Memory flat | the lowest value of each 10 minutes rises by less than 5 MB an hour, for the engine and the app |
| Always a deck playing | in every sample (with `--drive`) |
| Overlay answered | every request |
| Recording | no dropped frames, length matches the clock, no lost or repeated audio buffer |

## What it does not prove
- **Dropouts are inferred from timing** (docs/API.md, `engine/health`): one that does not delay DeckHand's callback, for example
  inside the driver or the USB connection, is not counted. Your ears are the check for those.
- **The recording is taken inside the engine**, before the sound card. A clean file does not mean the speakers were clean.
- Clicks that are not lost or repeated buffers are not detected.
- On the null device (silent test runs) dropouts are not counted, and late callbacks are shown but not judged: its
  callbacks run on an ordinary thread, not the sound system's realtime one.
