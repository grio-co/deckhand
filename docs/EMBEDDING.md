# Embedding DeckHand in another macOS app

`platform/macos/DeckHandKit` is a Swift package with the same view the standalone app uses. A host (for example Rig)
shows DeckHand inline and can pop it out into its own window without restarting anything.

```sh
scripts/build-embed.sh      # builds the core, merges it into build/embed/libdeckhand_core.a, writes Package.swift, builds the package
```

Add `platform/macos/DeckHandKit` as a local package dependency (its `Package.swift` is generated and holds this machine's
build path, so it is not committed). Then:

```swift
import DeckHandKit

let session = DeckHandSession(configuration: .init(
    dataDir: "<host data folder>/DeckHand",        // library, settings, logs
    resourceDir: "<host>/Resources/DeckHand",       // lang/, skins/, controllers/*.dhmap, keymaps/, stem-models/
    engineHelper: "<host>.app/Contents/MacOS/deckhand-engine"))   // nil: beside the host executable
// SwiftUI:  DeckHandEmbed(session: session)       // inline panel
// session.popOut() / session.dock()                // one view moves between panel and window; audio never stops
// session.shutdown()                               // at quit
```

- **Link the Security framework.** The core keeps the API keys of AI services in the Keychain (service
  `org.deckhand.DeckHand`), so the host links `Security.framework` next to the frameworks it already links for DeckHand.
- **One core, one view.** Pop-out moves the same view to a window; closing the window docks it back (`onDock`).
- **Engine process.** The audio engine is the separate `deckhand-engine` helper (built to `build/deckhand-engine`).
  The host ships it, signs it with its own identity (hardened runtime, no entitlements) and passes its path.
  The helper exits when the host does.
- **One instance per data folder.** While DeckHand runs (embedded or stand-alone), a second one on the same data folder
  refuses to start and says which process holds it; `DeckHandSession.lastStartError` gives the host that text. Rig
  offers to quit the stand-alone app and start its own.
- **Both at once** works only with separate data folders (for example a portable stand-alone copy): both open the
  controller and the audio device, and both react to the controller. Only the first gets the REST API on
  127.0.0.1:7373; the second logs "Address already in use" and runs without it.
- **Keyboard.** The view takes keyboard focus when it appears and handles DeckHand's shortcuts itself.
- **Example host:** `swift run EmbedHostExample` in the package folder (env `DECKHAND_DATA`, `DECKHAND_RESOURCES`,
  `DECKHAND_ENGINE_HELPER`).

Verified: package builds; standalone app still builds and signs from the same sources; the example host shows DeckHand
inline, pops it out into its own window, and docks it back (window-only screenshots of each state; the docked image is
byte-identical in size to the first); the core uses the host's data folder and launches the helper from the given path;
the helper exits with the host. Self-check: `DECKHAND_SNAPSHOT=<dir> swift run EmbedHostExample` (saves the three states).
Verified inside Rig with a DDJ-FLX4 attached: drawing, controller and audio device connected, track load, mouse and
keyboard play/pause (inline and popped out), meters, no dropouts in the engine's health figures, pop out, bring back,
stop, start and quit (the helper exits and frees the port).
Not verified: audio by ear, trackpad pinch, physical controls on the controller, notarising a host that bundles the helper.
