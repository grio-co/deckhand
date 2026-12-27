import UIKit

/// Owns the C core handle and the platform callbacks. The only file that talks to the C API.
final class CoreBridge {
    private(set) var app: OpaquePointer!
    /// Settings > Bluetooth MIDI. The core calls it from inside a frame, so the shell acts on the next run-loop turn.
    var onShowBluetooth: (() -> Void)?

    init(dataDir: String, resourceDir: String) {
        // No folder/file picker, export targets or video output window on iOS yet (nil = core default / not available).
        var platform = dh_platform(user: Unmanaged.passUnretained(self).toOpaque(), rasterise_text: { _, utf8, px, weight, out in
            guard let utf8, let out else { return false }
            return TextRasteriser.rasterise(String(cString: utf8), pixelSize: CGFloat(px), bold: weight != 0, into: out)
        }, show_bluetooth_midi: { user in
            guard let user else { return }
            let bridge = Unmanaged<CoreBridge>.fromOpaque(user).takeUnretainedValue()
            DispatchQueue.main.async { bridge.onShowBluetooth?() }
        }, choose_folder: nil, list_export_targets: nil,
           request_quit: nil, choose_file: nil, video_display_count: nil, video_output_open: nil, video_output_close: nil,
           video_output_is_open: nil, video_output_set_fullscreen: nil, video_output_is_fullscreen: nil, video_output_present: nil)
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
    func scroll(x: Float, y: Float, dx: Float, dy: Float) { dh_app_scroll(app, x, y, dx, dy) }
    func zoom(x: Float, y: Float, magnification: Float) { dh_app_zoom(app, x, y, magnification) }
    func modifiers(_ mods: UInt32) { dh_app_modifiers(app, mods) }
    func key(_ k: dh_key, mods: UInt32 = 0) { dh_app_key(app, k, mods) }
    func keyEvent(_ physical: UInt32, _ ch: UInt32, _ mods: UInt32, _ down: Bool, _ rep: Bool) -> Bool {
        dh_app_key_event(app, physical, ch, mods, down, rep)
    }
    func keysReleased() { dh_app_key_release_all(app) }
    func text(_ s: String) { dh_app_text(app, s) }
    func audioRouteChanged() { dh_app_audio_route(app) }
    func openFile(_ path: String) { dh_app_open_file(app, path, -1, -1) }
    func frame(dt: Double) -> UnsafePointer<dh_frame>? { dh_app_frame(app, dt) }
}
