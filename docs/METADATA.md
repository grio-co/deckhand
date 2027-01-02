# Metadata fill from an open music database

DeckHand can fill in missing tags (album, year, genre) for tracks you select, using the public MusicBrainz web service. It is
**off by default**. With only this switch on, nothing is looked up unless you select tracks and ask.

Two more switches, each off by default and each dead while the lookup itself is off, change that on purpose:
**automatic fill** looks up the tracks that watched folders bring in, and **name tracks by their sound** identifies files that
have no artist or title. Both are described below. With automatic fill on, the background tagger (docs/TAGGER.md) does the same
lookups while DeckHand is closed.

## What is sent, to whom, when

- **To:** `musicbrainz.org`, over HTTPS (`https://musicbrainz.org/ws/2/`). The certificate chain and host name are verified
  against the system trust store; there is no fallback to plain HTTP.
- **When:** only after you turned the lookup on, and only for tracks you selected and asked to look up. Nothing is sent at start-up,
  on import or on a schedule, unless you also turned on the automatic fill (below).
- **What, per track:** the track's **artist and title**, as text in the query of one request. If a good match is found, a second
  request carries the database's own release id (not your data).
- **Never sent:** file paths or names, album, duration, rating, cues, playlists, the library or anything else. Album and duration stay
  on this machine and are only used to choose between the answers.
- **Request headers:** `User-Agent: DeckHand/<version>` and nothing else (no URL, name, e-mail address or other
  contact detail). Your IP address is visible to the service as for any web request.
- **Rate:** at most one request per second. On HTTP 503 or 429 DeckHand waits (2 s, doubling, or the `Retry-After` time, capped at
  30 s) and retries up to 3 times, then gives up on that track.
- **Limits:** at most 3 redirects (https, same host only), responses over 2 MB are refused, 15 s timeout per request.

## What is written

Nothing, until you accept. A lookup returns **proposals**: field, current value, proposed value, confidence and the source page
on the database. Accepted proposals are written through the library's normal tag edit, so they appear in the edit history
(source `metadata`) and are undone as one batch.

Rules the matcher follows:

- Titles and artists are compared after normalising case, punctuation, diacritics, a leading "The", `feat.` credits and
  remaster/original-mix suffixes. A remix, edit, dub or live qualifier on one side only counts as a different recording.
- A candidate's length must be within 5 s of the track's (when both are known).
- Original releases are preferred over compilations, live and unofficial releases.
- Below the confidence threshold (default 80 %) nothing is proposed.
- A field that already has a value is not touched unless the caller asks for overwriting; a field you edited by hand (according to
  the edit history) is not touched unless the caller asks for that as well. A proposal is skipped when the field changed after the
  lookup.
- Tracks without an artist or a title are skipped.
- Label, ISRC and track number are shown as information only; the library has no field for them.

## Automatic fill

Setting `metadata.auto` (`1` = on; needs `metadata.musicbrainz.enabled` as well). With it on:

- Every track that a watched music folder adds to the library is queued and looked up on the same worker, two at a time, at
  the same one request per second. A lookup you start yourself goes first.
- A match of **90 % or better** fills the track's empty fields at once, unless the track already names an album and the
  matched release is a different one: the year, genre and label would be that other release's, so such a match waits for
  review like a weaker one. Nothing that already has a value is replaced. Each
  slice is a batch in the edit history with source `metadata`, undone there like any other; "Undo last batch" in the panel
  takes the most recent one.
- A match between the threshold (80 %) and 90 % changes nothing: it is added to the review list of "Fill in track details",
  where you accept or reject it. Tracks with no match are not listed.
- If the background tagger already stored an answer for the same file (same path, size and modification time), that answer
  is used and no request is made.
- Tracks already in the library when you turn it on are not looked up. Select them and use "Look up" for those.
- What is sent is the same as for a lookup you start: artist and title, nothing else. Turning the switch off drops what is
  queued.

## Naming tracks by their sound (AcoustID)

Setting `metadata.acoustid.enabled` (`1` = on; needs the lookup itself, an application key in `metadata.acoustid.key` and the
`fpcalc` helper). It applies only to tracks **without an artist or a title**, which are otherwise skipped.

- **The helper.** `fpcalc` is the command-line tool of Chromaprint. DeckHand does not contain or link it; it runs the one
  installed on the machine (`DECKHAND_FPCALC`, else `fpcalc` on the PATH, in `/opt/homebrew/bin` or `/usr/local/bin`) as a
  separate program, with the file as its only argument and a 60 s limit. Without it, such tracks stay skipped.
- **To:** `api.acoustid.org`, over HTTPS, with the same certificate checks and limits as above, at most three requests a second.
- **What, per track:** the fingerprint `fpcalc` computed (a compact description of how the first two minutes sound; the audio
  cannot be rebuilt from it), the length in whole seconds, and your application key. **Never** the audio, the file name or path.
- **The key.** AcoustID asks every application to register. Get a key at https://acoustid.org/new-application (sign in, register an application; the address is shown under the field) and type it into the field under
  the switch in Settings (it is drawn as dots and never shown again once saved; text fields do not take a paste), or set it with
  `deckhandctl metadata acoustid-key KEY` (or `PUT /v1/metadata {"acoustid_key": "..."}`). It is stored in the library's
  settings on this machine and copied to the background tagger's settings file, which only your account can read.
- **Then:** a sound match of 85 % or better gives an artist and a title; those go to MusicBrainz as for any other track.
  The confidence of the result is never higher than the sound match. For such a track, title and artist are proposed too. A
  title that is only the file's name (what a file without tags is called when it is added) counts as empty; a title the file
  did carry is not replaced.

## Covers

A lookup that matched names a release. With covers on (the default once the lookup itself is on), DeckHand and the
background tagger also get that release's front cover.

- **What is sent, to whom:** one request to `coverartarchive.org` (run by the same foundation as MusicBrainz) for the
  database's own id of the matched release, answered by a redirect to the Internet Archive's download servers
  (`archive.org`), where the picture is. Nothing of yours is in it: no artist, title, file name or path. One request per
  release, at most one a second; a release the archive has no cover for is not asked about again for 30 days.
- **When:** in the application, for a track whose proposals were applied (by you, or by the automatic fill). In the
  background tagger, for every file it matched, including the ones matched before covers existed: those need no new
  lookup, only the picture.
- **Where it is kept:** `<data>/covers/<release id>.jpg` (500 pixels), with a small file per audio file that names its
  release. The deck's platter shows that picture for a file that has none in its own tags.
- **Written into the file** (setting `metadata.covers.embed`, on unless set to `0`): an MP3 that has no picture gets the
  cover as the front-cover picture of its ID3v2 tag. This is the one thing the metadata fill writes into your music
  files; the text fields still go to the library only.
  - A file that already has a picture is never changed, and nothing is fetched for it.
  - Only the tag at the start of the file is rewritten. The frames that were there are kept byte for byte and the audio
    is copied unchanged, into a new file beside the old one that replaces it in one step: at any moment the file is
    either the old one or the new one. On macOS its extended attributes (Finder tags, "where from") and permissions go
    with it; its creation date becomes the moment of the change.
  - A tag this code is not sure of is left alone, and the cover is only kept in the store: ID3v2.2, a tag with
    unsynchronisation, an extended header or a footer, one that is not well formed, and a file with no tag that does
    not start with MPEG audio. Other formats (FLAC, M4A, WAV, AIFF) are never written to.
  - The file's size and date change, so the library takes its fingerprint again the next time it sees the file.
  - **Undo does not take a cover out again.** Undoing a batch restores the library's fields; the picture stays in the
    file.
- **Switches:** Settings, "Metadata fill": "Fetch the cover picture of matched tracks" and "Write the cover into MP3
  files that have no picture". Command line: `deckhandctl metadata covers on|off` and `embed-covers on|off`. Settings
  `metadata.covers` and `metadata.covers.embed`, both on unless set to `0`, both without effect while the lookup is off.
  `deckhandctl metadata fill --apply 1` fetches no covers; the REST routes have no switch for them yet.

## Musical key

The database holds no musical key and DeckHand does not invent another source for it. Key stays with DeckHand's local analysis.

## Turning it on and off

- Setting `metadata.musicbrainz.enabled`: `1` = lookups allowed, anything else (the default) = off. With it off no request is made.
- Command line: `deckhandctl metadata auto on|off`, `acoustid on|off`, `acoustid-key KEY` for the two further switches.
- Command line: `deckhandctl metadata status | enable | disable`, then
  `deckhandctl metadata fill --ids 1,2,3` (prints proposals; add `--apply 1` to accept all of them) and
  `deckhandctl metadata undo BATCH_ID`.
- Build: `-DDECKHAND_WITH_METADATA=OFF` (or a platform without a TLS library) builds a stub: the network part always fails with
  "this build has no network lookup".

- Application: Settings, section "Metadata fill", has the three switches, says what each sends, the field for the AcoustID key,
  and what the background tagger last reported: a line, a bar of how many of the watched folders' files it has looked up, and
  its last problem if it had one. The panel `ui.metadata` (default shortcut
  `mod+alt+shift+m`) works on the browser selection at the moment it opens: **Look up** runs on a worker thread with progress and
  Cancel, each proposal is shown as current > proposed with its confidence and can be accepted or rejected (a change to a value
  that is already there starts rejected), **Apply** writes the accepted ones as one batch and **Undo last batch** restores it.
  The edit history (Trash and history panel, `GET /v1/library/edits`) shows these edits with source `metadata`.
- REST: `GET` and `PUT /v1/metadata` (status with proposals; the opt-ins `enabled`, `auto`, `acoustid` and `acoustid_key`), `POST /v1/metadata/lookup | cancel | review | apply | undo`
  (docs/API.md). A lookup is refused with 403 while the opt-in is off.
- Tests never reach the network: they inject a canned transport, and the HTTPS transport refuses to open a socket while the
  environment variable `DECKHAND_NO_NETWORK` is set (CMake sets it for every ctest test).

## Not verified

AcoustID: the request and the answer are written from the service's published format and tested against hand-written samples;
no request has been made with a real key. The output of the real `fpcalc` was checked against what DeckHand reads from it.

MusicBrainz was tried against the real service on 2026-12-31 with three tracks: the search, the release lookup, the TLS
connection and macOS trust-store loading worked, and its "busy" answers (HTTP 503) were retried and reported as designed.
Which release wins when a recording is on several is not always the one the file names (seen: an album track matched to a
later compilation), which is why the automatic fill leaves such a match for review. Still not verified: system trust-store
loading on Windows and Linux.
