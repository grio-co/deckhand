import UIKit
import UniformTypeIdentifiers

/// Documents folder (exposed in Files via Info.plist), the system pickers, and security-scoped bookmarks so that
/// files and folders picked outside the app stay readable after a relaunch.
/// DRM-protected streaming tracks cannot be read: they are not exposed as files by their apps.
final class FileAccess: NSObject, UIDocumentPickerDelegate, UIAdaptivePresentationControllerDelegate {
    static var documentsURL: URL { FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0] }
    weak var presenter: UIViewController?
    /// A file to hand to the core, with the drop point in pixels (negative: none).
    var onFile: ((URL, CGPoint) -> Void)?
    private static let nowhere = CGPoint(x: -1, y: -1)
    private let key = "deckhand.bookmarks"
    private var open: [URL] = []
    private var done: (([URL]) -> Void)?

    // MARK: pickers

    private func pick(_ types: [UTType], multiple: Bool, then: @escaping ([URL]) -> Void) -> Bool {
        guard var top = presenter, done == nil else { return false }
        while let next = top.presentedViewController { top = next }
        let p = UIDocumentPickerViewController(forOpeningContentTypes: types)
        p.allowsMultipleSelection = multiple
        p.delegate = self
        done = then
        top.present(p, animated: true)
        p.presentationController?.delegate = self
        return true
    }
    private func finish(_ urls: [URL]) {
        let d = done
        done = nil
        d?(urls)
    }
    func documentPicker(_ c: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) { finish(urls) }
    func documentPickerWasCancelled(_ c: UIDocumentPickerViewController) { finish([]) }
    func presentationControllerDidDismiss(_ c: UIPresentationController) { finish([]) }

    /// "Add files": any number of tracks and folders.
    func addFiles() {
        _ = pick([.audio, .folder], multiple: true) { [weak self] urls in
            guard let self else { return }
            for u in urls { self.add(u, at: Self.nowhere) }
        }
    }

    /// The core's "Choose..." buttons want an answer before they return, so this runs the run loop until the
    /// picker closes. The caller must keep the core from being entered again meanwhile (CoreBridge.modal).
    func chooseBlocking(_ types: [UTType]) -> URL? {
        var result: URL?
        var closed = false
        guard pick(types, multiple: false, then: { result = $0.first; closed = true }) else { return nil }
        while !closed { RunLoop.current.run(mode: .default, before: Date(timeIntervalSinceNow: 0.05)) }
        if let result { keep(result) }
        return result
    }

    // MARK: access that outlasts the picker

    /// Opens the security scope (a no-op inside our own container) and remembers it for later launches.
    func keep(_ url: URL) {
        guard url.startAccessingSecurityScopedResource() else { return }
        open.append(url)
        var saved = UserDefaults.standard.array(forKey: key) as? [Data] ?? []
        if let b = try? url.bookmarkData() { saved.append(b) }
        UserDefaults.standard.set(saved, forKey: key)
    }

    /// Re-open bookmarks from earlier launches, dropping duplicates and ones that no longer resolve.
    func restoreBookmarks() {
        var kept: [Data] = []
        var seen = Set<String>()
        for b in UserDefaults.standard.array(forKey: key) as? [Data] ?? [] {
            var stale = false
            guard let u = try? URL(resolvingBookmarkData: b, bookmarkDataIsStale: &stale),
                  !seen.contains(u.path), u.startAccessingSecurityScopedResource() else { continue }
            seen.insert(u.path)
            open.append(u)
            kept.append(stale ? (try? u.bookmarkData()) ?? b : b)
        }
        UserDefaults.standard.set(kept, forKey: key)
    }

    /// Folders picked outside the app (a USB stick, a provider folder): where "Export USB" can write.
    func exportTargets() -> [String] {
        var seen = Set<String>()
        return open.filter { $0.hasDirectoryPath && FileManager.default.fileExists(atPath: $0.path) }
            .map(\.path).filter { seen.insert($0).inserted }
    }

    /// Hands a file to the core; a folder is walked for the audio files in it.
    func add(_ url: URL, at point: CGPoint) {
        keep(url)
        guard url.hasDirectoryPath else {
            onFile?(url, point)
            return
        }
        let walk = FileManager.default.enumerator(at: url, includingPropertiesForKeys: [.contentTypeKey],
                                                  options: [.skipsHiddenFiles])
        var files: [URL] = []
        while let f = walk?.nextObject() as? URL {
            if (try? f.resourceValues(forKeys: [.contentTypeKey]))?.contentType?.conforms(to: .audio) == true {
                files.append(f)
            }
        }
        for f in files.sorted(by: { $0.path < $1.path }) { onFile?(f, Self.nowhere) }
    }

    /// Copies a file that will vanish (a drop or "Open in" that is not in place) into Documents/Imported.
    static func importCopy(of url: URL) -> URL? {
        let fm = FileManager.default
        let dir = documentsURL.appendingPathComponent("Imported", isDirectory: true)
        try? fm.createDirectory(at: dir, withIntermediateDirectories: true)
        let stem = url.deletingPathExtension().lastPathComponent, ext = url.pathExtension
        var to = dir.appendingPathComponent(url.lastPathComponent)
        var n = 2
        while fm.fileExists(atPath: to.path) {
            if fm.contentsEqual(atPath: url.path, andPath: to.path) { return to }
            to = dir.appendingPathComponent("\(stem) \(n)").appendingPathExtension(ext)
            n += 1
        }
        do { try fm.copyItem(at: url, to: to) } catch { return nil }
        return to
    }
}
