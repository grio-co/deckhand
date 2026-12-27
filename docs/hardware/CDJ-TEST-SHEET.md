# CDJ / XDJ test sheet: does a club player read a DeckHand stick?

This is the only hardware check of the USB export (ROADMAP M9). Print it, take a pen, and plan for **about 30 minutes
on the player**. Nothing on the player is changed: DeckHand only reads what the player shows. Background:
[docs/EXPORT.md](../EXPORT.md).

Player: ____________________  Firmware (Utility / Info screen): __________  Date / place: ____________________

DeckHand build (About box, or `git rev-parse --short HEAD`): __________  Stick: brand ________ size ______ file system FAT32 / exFAT

---

## A. At home, the day before (about 20 minutes)

You need one **empty** USB stick you name for this (any data on it will be mixed with the export: use an empty one).
exFAT only if the player's manual lists it; otherwise FAT32. Optional **second stick** (the other file system) carries
the unconverted trap from step 2.

1. In DeckHand, make these playlists (all from music you own):

   | Playlist | What goes in | Why |
   |---|---|---|
   | `DH-1 Formats` | one each: MP3 320, MP3 VBR, AAC/M4A, FLAC, WAV 16/44.1, WAV 24/96, AIFF | every codec the player claims |
   | `DH-2 Names` | 4 tracks with a Japanese title, accented artist (é ü ñ), a 120-character title, a title with `/ : ? "` | strings and file names |
   | `DH-3 Cues` | 3 tracks: hot cues A–H set (one named, several coloured), 4 memory cues, one memory loop, one saved loop; one track with hot cues in slots 9–16 too | cue and loop tables |
   | `DH-4 Traps` | one 32-bit float WAV (stick 1 converts it; stick 2 carries it as it is) | the conversion and the "will not play" warning |
   | `DH-5 Big` | 100 tracks, nested in a folder `DH Folder / DH-5 Big` | page chaining, browsing speed, folders |
   | `DH-6 Stems` (optional) | 1 track with stems cached, exported with `--stems acapella+instrumental` | extra tracks and the mirrored "Stems" folder |

   Set key, genre, rating, colour and a comment on at least two tracks of `DH-1`.
2. Find the playlist ids (`deckhandctl playlists`), then export **only these playlists** (without `--playlist` the
   whole library is exported). Replace `/Volumes/DHTEST` with your stick and the ids with yours:

       deckhandctl export /Volumes/DHTEST --playlist ID1 --playlist ID2 --playlist ID3 --playlist ID4 --playlist ID5 --playlist ID6 --convert 1 --stems acapella+instrumental
       deckhandctl verify-device /Volumes/DHTEST

   Optional stick 2 (`/Volumes/DHTEST2`), `DH-4` only and **without** `--convert`:

       deckhandctl export /Volumes/DHTEST2 --playlist ID4

   `verify-device` must say no errors. Write the preflight warnings it lists here: ______________________________
3. Take a copy for comparison afterwards (reads the stick only):

       deckhandctl backup-device /Volumes/DHTEST /Volumes/iGo360-Scratch/scratch/deckhand/cdj-backups --audio 1

4. Eject properly. Charge your phone (photos).

---

## B. At the player (about 30 minutes)

Tick each box: ✅ works · ❌ fails (write what you saw) · ➖ not tried. **Take a photo** where it says 📷.

### B1. Stick and browsing (5 min)
- [ ] Stick is recognised; the source button lights and the player shows it as a library source (not just "folder" browsing) 📷
- [ ] Top level shows Playlist, and the categories the player usually lists (Artist, Album, Track, BPM, Key…)
- [ ] `Playlist` lists DH-1 … DH-6 and the folder `DH Folder`; the folder opens to `DH-5 Big`
- [ ] Browse by Artist, by BPM, by Key: entries appear and are sorted sensibly
- [ ] Scrolling through `DH-5 Big` (100 tracks) is quick; last track reachable
- [ ] Track search (if the player has a keyboard) finds a DH-2 title

### B2. Loading and playback (10 min). Load each `DH-1` track on deck 1
| Track | Loads | Plays | Waveform (overview) | Waveform (zoomed, colour) | BPM shown | Key shown |
|---|---|---|---|---|---|---|
| MP3 320 | | | | | | |
| MP3 VBR | | | | | | |
| AAC/M4A | | | | | | |
| FLAC | | | | | | |
| WAV 16/44.1 | | | | | | |
| WAV 24/96 | | | | | | |
| AIFF | | | | | | |

- [ ] Track info screen: title, artist, album, genre, comment, rating and colour match DeckHand 📷 (one track)
- [ ] Playing MP3 VBR: needle search / jump to the last minute lands at the right place (seek accuracy)
- [ ] Waveform colours look like a three-band waveform, not noise or flat 📷

### B3. Beat grid (5 min)
- [ ] With a 4/4 track playing, the beat counter / bar marks line up with the kicks (listen for 30 s at the start and after a jump to the middle)
- [ ] Quantise on: a hot cue jump lands on the beat
- [ ] Beat sync between two DeckHand tracks on two players (if two are linked) keeps them together for a minute

### B4. Cues and loops (`DH-3`) (5 min)
- [ ] Hot cues A–H present in the right places, with the colours set in DeckHand 📷
- [ ] The named hot cue shows its name (if the player shows names)
- [ ] Memory cues: the 4 appear on the waveform; CALL steps through them
- [ ] Memory loop and saved loop: activate, length correct, loops cleanly
- [ ] The track with slots 9–16: only A–H appear, no error (expected: 9–16 are not exported)

### B5. Traps and extras (5 min)
- [ ] `DH-4`: the **converted** float WAV loads and plays
- [ ] Stick 2, `DH-4`: the **unconverted** float WAV: what does the player say? ______________________ 📷 (expected: it will not load)
- [ ] Stick 2 is recognised at all (the other file system) ✅ / ❌
- [ ] `DH-2`: names show correctly (Japanese, accents, long title truncated sensibly, punctuation) 📷
- [ ] `DH-6` (optional): folder `Stems` exists; acapella and instrumental load and play in time with the original
- [ ] Pull the stick out while a track plays: the player behaves normally (deck keeps or stops as usual); re-insert and reload works
- [ ] History: after playing 3 tracks, eject and keep the stick as it is: do not open it on a computer before step C

### B6. If something fails
Write the exact message, photograph the screen, note the track and the playlist. Don't retry more than twice, move on.
Overall: **the player reads the stick** ✅ / ❌. Main problems: _____________________________________________

---

## C. Back home (10 minutes, with Claude)
1. Plug the stick in. **Don't save anything to it.** Copy it read-only for comparison:

       deckhandctl backup-device /Volumes/DHTEST /Volumes/iGo360-Scratch/scratch/deckhand/cdj-backups --audio 0
       deckhandctl verify-device /Volumes/DHTEST

   (Players may write history or settings files to the stick; the second backup shows what they changed.)
2. Hand over this sheet (photo of each page) and the photos. Results go into `docs/hardware/CDJ-RESULTS.md`, and
   each failure becomes a fix plus a test before the next visit.

## What this sheet does not prove
Other player models and firmware versions, SD cards, very large libraries (thousands of tracks), and anything
the player does over a network link. Each player tried later gets its own copy of this sheet.
