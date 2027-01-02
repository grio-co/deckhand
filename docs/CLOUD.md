# Cloud storage

DeckHand plays and syncs music from cloud drives through the provider's own app, which shows your files as a folder.
DeckHand does not sign in to any service, holds no keys and has no server of its own, so there is nothing to pay for.

## Providers

| Provider | Mac | Windows, Linux |
|---|---|---|
| iCloud Drive | built in | `iCloudDrive` folder (Windows) |
| Google Drive, Box, Dropbox, OneDrive, Proton Drive, pCloud, MEGA, Nextcloud, ownCloud | the provider's app | the app's usual folder in your home folder |
| Any other | works if its app uses the Mac's cloud folders | choose its folder yourself |

On iPhone and iPad the folder picker shows the providers whose apps are installed. Whether a provider lets a whole folder be
picked there, and not only single files, is up to its app. Not tested yet with each provider.

Settings, Library, "Cloud storage" shows what was found. "Add music folder..." adds a folder from any of them.
"Ask for another provider" opens a prefilled request on DeckHand's GitHub page; nothing is sent until you submit it, which
needs a GitHub account.

## Files that are only in the cloud

Cloud apps often keep only the name of a file on the computer and download it when it is opened. DeckHand does not open
such files by itself: adding a cloud folder does not download it.

- The track is listed under its file name, without tags, tempo or waveform.
- Loading it to a deck, or playing a preview, downloads it. Other loads wait meanwhile, so load ahead of time.
- Once the file is here, DeckHand reads its tags and analyses it: when it was loaded, or at the next scan of the folder
  (at start, or when the folder is opened). Names you changed meanwhile are kept.
- Left alone until then: analysis, "Analyse again", waveforms of the Preview column, looking for duplicates and moved
  files, and the background tagger.
- For a gig, use "Keep on this computer" or "Copy everything now": tracks in a cloud drive count as not being on this
  computer. Copying downloads them.

macOS, iOS and Windows say whether a file is here. On Linux that cannot be told, so a folder that downloads on opening
is downloaded when it is added.

## Your library on several computers

Point library sync ([SYNC.md](SYNC.md)) at a folder in the same cloud drive. Never put the library database itself there.

## Direct sign-in (not built)

Signing in from DeckHand, without the provider's app, would need DeckHand to be registered with every provider. Points to
settle first: Google counts reading a whole Drive as restricted access, which needs its review; access to files picked one by
one does not. Box's documentation asks for a client secret, which cannot be kept in an app people download.
