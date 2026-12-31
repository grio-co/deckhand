# Library backups

DeckHand copies its library before a new version upgrades it, into `backups/` beside `library.db`
(`library-<UTC time>-upgrade.db`; the newest five are kept). If the copy cannot be made, the library is not upgraded
and DeckHand reports why.

### Going back to an older DeckHand

When a newer DeckHand first opens an existing library, it copies it first, named after the version that used it last
(`library-<UTC time>-v<old version>-upgrade.db`, `vunknown` for versions that did not record one). These count among the
five "before an update" copies. To go back: quit DeckHand, install the old version, then restore that copy with
`deckhandctl restore FILE` or from Settings > Library. Changes made in the newer version since then are not in the copy.
Only the application does this (not `deckhandctl`), and it goes by the version number in the build.

## Crash reports

If DeckHand or its audio engine crashes, a small text file is written to the data folder: version, operating system,
signal or exception and stack addresses. Nothing is uploaded. At the next start it is moved to `crash-reports/` (newest
ten kept) and the status line says where it is.

By hand (add `--data DIR` for a non-default data folder):

    deckhandctl backup              # copy now (safe while DeckHand runs)
    deckhandctl backups             # list the copies, newest first
    deckhandctl restore FILE        # replace the library with a copy; quit DeckHand first

`restore` saves the library it replaces (`...-before-restore.db`; a damaged one is renamed `library.db.damaged-<time>`),
refuses while the library is open, and refuses files that are not a sound DeckHand library or come from a newer
DeckHand. Opening a restored older copy upgrades it again (after another copy).

A restore does not undo changes that already synced: at the next sync DeckHand reads them back ([SYNC.md](SYNC.md)).

Copies contain everything in the library, including the folder-sync passphrase (stored there unencrypted), so they
are readable by their owner only. `restore` keeps the passphrase of the library it replaces, so that an older copy
does not bring back unencrypted sync; a damaged library's passphrase cannot be kept, so check Settings afterwards.

Only `library.db` is covered: not settings files outside it, API tokens or audio files.

## In the application

At start DeckHand runs a quick check of the library and, if it passes and the last "daily" copy is older than 20 hours,
takes a new one (the newest seven are kept). A damaged library is reported in the status line and not copied. Settings >
Library lists the copies, has "Back up now", and restores one: the choice is noted in `restore-pending.txt` and carried
out at the next start, before the library is opened.

## Metadata safety

- **Your audio files are never written to.** Tags, cues, grids, ratings and colours live only in `library.db`. The library, import, sync and analysis code only read audio files; export copies them to the destination (source untouched) and the recorder writes new files.
- **Edit journal.** Every change to a track's title, artist, album, genre, key, comment, rating, year, colour, BPM or grid lock is recorded with its old and new value, source (`user`, `api`, `import`, `sync`, `undo`, `analysis`) and a batch id shared by edits made by one operation. 200 entries are kept per track. An edit can be undone while the field still holds the value the edit set (`undo_edit`, `undo_batch`; REST: `POST /v1/library/edits/{id}/undo`); an undo is journalled too, so it can be undone again.
- **Re-imports keep your edits.** Importing again, or a rescan, does not overwrite a field whose latest journal entry is a user or API edit. `deckhand-cli import --overwrite-edits` (`ImportOptions::overwrite_edited`) replaces them anyway. DeckHand's own analysis results (`analysis`) are not user edits: an import may replace them, and undo lists (`track_history`, `recent_edits`, the history routes) leave them out unless asked. Changes arriving from folder sync are journalled as `sync`; a track deleted by sync goes to the trash.
- **Trash.** Removing a track moves it, with its cues, beat grid and playlist places, to a trash kept 30 days (`deleted_tracks`, `restore_track`, `GET /v1/library/trash`). It is purged when the library opens. Waveform caches are not kept (they are rebuilt by analysis).
- **Playlist trash.** Deleting a playlist, a smart playlist or a folder (with everything in it) keeps it for the same 30 days (`delete_playlist`, `delete_smart_playlist`, `deleted_playlists`, `restore_playlist`, `purge_deleted_playlists`; `deckhandctl playlist-trash`, `restore-playlist`, `purge-playlist-trash`). Restore brings back the contents and their order, the subtree, the place among its siblings, smart rules and a shared-playlist link; the old ids are reused when free. If the old folder is gone it returns to the top level, and a name already used there becomes "Name (restored)". The delete and the restore are journalled (field `playlist_trash`), so `undo_batch` undoes and redoes them. Tracks that left the library meanwhile are skipped. Library schema 11.
