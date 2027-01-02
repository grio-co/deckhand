# The background tagger

`deckhand-tagger` looks up the audio files of DeckHand's watched folders while DeckHand is closed, so that a file which lands
in a watched folder has its album, year and genre waiting the next time DeckHand sees it. It is a separate small program: no
window, no library access, and **off until you turn the automatic fill on in DeckHand** (docs/METADATA.md).

## How the parts fit

- **DeckHand owns the settings.** The opt-ins (lookup, automatic fill, naming by sound) and the watched folders live in
  DeckHand's library. Whenever one changes, and at every start, DeckHand copies them to `<data>/tagger/config.json`. The
  tagger reads that file again before every pass. With the automatic fill off, the file says off and the tagger sends nothing.
- **The tagger owns the answers.** It never opens the library. What it finds goes to `<data>/tagger/results.json`, one entry
  per file, with the file's size and modification time.
- **DeckHand applies them.** When a watched folder brings a track into the library, DeckHand first looks for a stored answer
  for that file (same path, size and modification time) and uses it without any request. It goes through the same rules and
  the same edit history as a lookup made in the application: sure matches (90 % or better) fill empty fields, weaker ones wait
  for review, and every change can be undone. The lookup you start yourself in "Fill in track details" uses stored answers too.
- **Other programs can ask it directly.** The tagger serves a small API on this computer only (below). Rig uses it without
  DeckHand running.

`<data>` is DeckHand's data folder (`~/Library/Application Support/DeckHand` on macOS; `--data DIR` chooses another).

## What it does on each pass

Every `scan_interval_seconds` (60 by default, never less than 30) it lists the audio files of the watched folders, by
extension, skipping hidden files and folders. A file is looked up once, and again only when its size or modification time
changes. A file that changed in the last `settle_seconds` (60) is left alone, so a recording or a download still being
written is not looked up half-finished. A lookup that failed (no network, service busy) is tried again after an hour.

What is sent, to whom, and at what rate is exactly what docs/METADATA.md describes for the application: artist and title to
musicbrainz.org at one request per second; and, only with "name tracks by their sound" on, a fingerprint and length of files
without an artist or title to acoustid.org.

After the lookups of a pass, matched files get their cover (docs/METADATA.md, "Covers"): the front cover of the matched
release is fetched from coverartarchive.org into `<data>/covers`, once per release, and, unless that is switched off,
written into an MP3 that has no picture of its own. That is the only thing the tagger writes into an audio file, and only
into its tag. A file changed this way is not looked up again: its answer is kept under its new size and date. `covers` and
`embed_covers` in the settings file are both on unless DeckHand's settings (or `config --covers 0`, `--embed-covers 0`)
turn them off.

## Commands

    deckhand-tagger run [--port N]     the service (a login item runs this); --port 0 (the default) takes any free port
    deckhand-tagger once               one pass over the folders, then exit
    deckhand-tagger status             what the running service last reported
    deckhand-tagger lookup FILE        look one file up now and print the answer
    deckhand-tagger config [--enabled 0|1] [--add-folder DIR] [--remove-folder DIR] [--acoustid 0|1] [--acoustid-key KEY]

`config` shows the settings, or changes them for a machine where DeckHand does not run. Where DeckHand runs, it writes its own
settings over them at its next start.

## Running it at login (macOS)

    scripts/install-tagger-macos.sh              # sign, install and start it as a login item
    scripts/install-tagger-macos.sh --uninstall  # stop it and remove the login item (settings and results stay)

The script copies `build/deckhand-tagger` to `<data>/bin/`, signs it with your Developer ID (hardened runtime, no
entitlements; the identity comes from `DECKHAND_SIGN_IDENTITY` or `.signing.local`, as for the application) and loads
`~/Library/LaunchAgents/org.deckhand.tagger.plist`. It runs at low priority and writes to `~/Library/Logs/DeckHand/tagger.log`.
Only one tagger runs per data folder: a second one says so and exits.

## The local API

Plain HTTP on `127.0.0.1` only; the port is in `<data>/tagger/status.json` (`"port"`). Every route needs
`Authorization: Bearer <token>`; the token is the one line of `<data>/tagger/token`, a file only your account can read.

| Route | Scope | What |
|---|---|---|
| `GET /v1/tagger/status` | `read` | `enabled`, `folders`, `seen`, `waiting`, `stored`, `matched`, `acoustid`, `fpcalc`, `covers_on`, `embed_covers`, `covers` (files with a cover), `embedded` (written into the file), `port`, `pid`, `updated`, `last_error` |
| `GET /v1/tagger/results?path=FILE` | `read` | The stored answer for one file (`results` is empty when there is none) |
| `GET /v1/tagger/results?since=UNIX&limit=N` | `read` | The newest answers first (200 by default, 1000 at most) |
| `POST /v1/tagger/lookup` `{"path": "FILE"}` | `control` | Looks one file up now and stores the answer. 403 while the tagger is off, 404 when it is not an audio file |

An answer: `path`, `size`, `mtime`, `looked_up`, the `artist` and `title` that were asked, and `lookup` with `status`
(`ok`, `no_match`, `low_confidence`, `skipped`, `error`), `confidence`, `matched`, `identified` (named by its sound) and, when
`ok`, `best`: `title`, `artist`, `album`, `year`, `genres`, `label`, `isrc`, `track_number`, `recording_id`, `release_id`,
`source_url`. Once its cover was dealt with: `cover` (`embedded`, `stored`, `own` = the file has its own picture,
`unsupported` = kept in the store, the file's tag was left alone, `none` = the archive has none, `failed`), `cover_message`
and `cover_tried`.

## Not verified

- Windows and Linux: the program builds from the same sources but has only been run on macOS; there is no login-item script
  for them, and on Windows nothing stops a second instance on the same folder.
- AcoustID against the real service (see docs/METADATA.md).
- A whole watched folder against the real service: single files were looked up on MusicBrainz through the tagger and
  through its API (2026-12-31), and the login item was installed, signed and seen running with lookups off; a full pass
  over a real folder, and a login item reading a folder macOS guards (Desktop, Documents, Downloads), were not run.
