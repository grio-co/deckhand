import UIKit
import UniformTypeIdentifiers

/// Owns the C core handle and the platform callbacks. The only file that talks to the C API.
final class CoreBridge {
    private(set) var app: OpaquePointer!
    /// Settings > Bluetooth MIDI. The core calls it from inside a frame, so the shell acts on the next run-loop turn.
    var onShowBluetooth: (() -> Void)?
    weak var files: FileAccess? {
        didSet {
            dh_app_set_add_files(app, { user in
                guard let user else { return }
                let bridge = Unmanaged<CoreBridge>.fromOpaque(user).takeUnretainedValue()
                DispatchQueue.main.async { bridge.files?.addFiles() }
            }, Unmanaged.passUnretained(self).toOpaque())
        }
    }
    /// True while a picker is up inside a core callback: the core is in the middle of a frame and must not be
    /// entered again. Files and route changes that arrive meanwhile wait for the next frame; touches are the picker's.
    private(set) var modal = false
    private var deferred: [() -> Void] = []
    private func whenFree(_ f: @escaping () -> Void) { if modal { deferred.append(f) } else { f() } }

    private func choose(_ types: [UTType], into out: UnsafeMutablePointer<CChar>, cap: UInt32) -> Bool {
        modal = true
        defer { modal = false }
        guard let url = files?.chooseBlocking(types) else { return false }
        return Self.copy(url.path, into: out, cap: cap)
    }
    /// Web links go to the browser; a folder in Documents is shown in the Files app.
    private static func openExternally(_ target: String) -> Bool {
        let url: URL?
        if target.hasPrefix("https://") {
            url = URL(string: target)
        } else {
            var isFolder: ObjCBool = false
            guard FileManager.default.fileExists(atPath: target, isDirectory: &isFolder), isFolder.boolValue else { return false }
            var parts = URLComponents(url: URL(fileURLWithPath: target, isDirectory: true), resolvingAgainstBaseURL: false)
            parts?.scheme = "shareddocuments"
            url = parts?.url
        }
        guard let url else { return false }
        UIApplication.shared.open(url)
        return true
    }

    private static func copy(_ s: String, into out: UnsafeMutablePointer<CChar>, cap: UInt32) -> Bool {
        let bytes = s.utf8CString
        guard bytes.count <= Int(cap) else { return false }
        bytes.withUnsafeBufferPointer { out.update(from: $0.baseAddress!, count: $0.count) }
        return true
    }
    private static func from(_ user: UnsafeMutableRawPointer) -> CoreBridge {
        Unmanaged<CoreBridge>.fromOpaque(user).takeUnretainedValue()
    }

    init(dataDir: String, resourceDir: String) {
        var platform = dh_platform(user: Unmanaged.passUnretained(self).toOpaque(), rasterise_text: { _, utf8, px, weight, out in
            guard let utf8, let out else { return false }
            return TextRasteriser.rasterise(String(cString: utf8), pixelSize: CGFloat(px), bold: weight != 0, into: out)
        }, show_bluetooth_midi: { user in
            guard let user else { return }
            let bridge = CoreBridge.from(user)
            DispatchQueue.main.async { bridge.onShowBluetooth?() }
        }, choose_folder: { user, _, out, cap in
            guard let user, let out else { return false }
            return CoreBridge.from(user).choose([.folder], into: out, cap: cap)
        }, list_export_targets: { user, out, cap in
            guard let user, let out else { return false }
            let list = CoreBridge.from(user).files?.exportTargets() ?? []
            return CoreBridge.copy(list.joined(separator: "\n"), into: out, cap: cap)
        }, request_quit: nil, choose_file: { user, _, out, cap in
            guard let user, let out else { return false }
            return CoreBridge.from(user).choose([.movie, .image, .item], into: out, cap: cap)
        }, video_display_count: { _ in VideoOutput.shared.displayCount },
           video_output_open: { _, _ in VideoOutput.shared.open() ? 1 : 0 },
           video_output_close: { _ in VideoOutput.shared.close() },
           video_output_is_open: { _ in VideoOutput.shared.isOpen ? 1 : 0 },
           video_output_set_fullscreen: { _, _ in },  // an external display is always filled
           video_output_is_fullscreen: { _ in VideoOutput.shared.isOpen ? 1 : 0 },
           video_output_present: { _, bgra, width, height, stride in
            guard let bgra else { return }
            VideoOutput.shared.present(bgra, width: Int(width), height: Int(height), stride: Int(stride))
        }, open_external: { _, target in
            guard let target else { return false }
            return CoreBridge.openExternally(String(cString: target))
        })
        app = dataDir.withCString { d in
            resourceDir.withCString { r in
                // The shell owns the AVAudioSession (manage_audio false); the core opens the route.
                var cfg = dh_config(data_dir: d, resource_dir: r, log_level: 1, touch: true, manage_audio: false)
                return dh_app_create(&platform, &cfg)
            }
        }
    }
    deinit { dh_app_destroy(app) }

    func setDisplay(size: CGSize, scale: CGFloat, insets: UIEdgeInsets) {
        let s = Float(scale)
        dh_app_set_display(app, Float(size.width) * s, Float(size.height) * s, s,
                           Float(insets.left) * s, Float(insets.top) * s, Float(insets.right) * s, Float(insets.bottom) * s)
    }
    func pointer(_ k: dh_ptr_kind, id: UInt32, x: Float, y: Float, clicks: Int32 = 1) { dh_app_pointer(app, k, id, x, y, clicks) }
    func contextClick(x: Float, y: Float) { dh_app_context_click(app, x, y) }
    func hover(x: Float, y: Float) { dh_app_hover(app, x, y) }
    /// Off the screen or back on it. Not deferred like the calls below: no frame is drawn in the background, and the
    /// core takes this call from any state.
    func setBackground(_ on: Bool) { dh_app_set_background(app, on) }
    /// What the fingers should feel from the last frame.
    func takeHaptic() -> dh_haptic { dh_app_take_haptic(app) }
    func scroll(x: Float, y: Float, dx: Float, dy: Float) { dh_app_scroll(app, x, y, dx, dy) }
    func zoom(x: Float, y: Float, magnification: Float) { dh_app_zoom(app, x, y, magnification) }
    func modifiers(_ mods: UInt32) { dh_app_modifiers(app, mods) }
    func key(_ k: dh_key, mods: UInt32 = 0) { dh_app_key(app, k, mods) }
    func keyEvent(_ physical: UInt32, _ ch: UInt32, _ mods: UInt32, _ down: Bool, _ rep: Bool) -> Bool {
        dh_app_key_event(app, physical, ch, mods, down, rep)
    }
    func keysReleased() { dh_app_key_release_all(app) }
    func text(_ s: String) { dh_app_text(app, s) }
    func audioRouteChanged() { whenFree { [unowned self] in dh_app_audio_route(app) } }
    /// `point` in pixels is where it was dropped; negative: nowhere in particular.
    func openFile(_ path: String, at point: CGPoint = CGPoint(x: -1, y: -1)) {
        whenFree { [unowned self] in dh_app_open_file(app, path, Float(point.x), Float(point.y)) }
    }
    func frame(dt: Double) -> UnsafePointer<dh_frame>? {
        guard !modal else { return nil }
        let waiting = deferred
        deferred = []
        waiting.forEach { $0() }
        return dh_app_frame(app, dt)
    }
}
