// Platform callbacks the core can ask the shell for (the optional members of dh_platform).
import AppKit
import CDeckHand
import CoreAudioKit

enum Platform {
  private static var bluetoothWindow: CABTLEMIDIWindowController?

  /// The system's Bluetooth MIDI pairing window. Paired devices then appear through CoreMIDI like any other
  /// controller, in this process and in the audio engine helper alike.
  static func showBluetoothMIDI() {
    if bluetoothWindow == nil { bluetoothWindow = CABTLEMIDIWindowController() }
    bluetoothWindow?.showWindow(nil)
    bluetoothWindow?.window?.makeKeyAndOrderFront(nil)
  }

  /// Set once the user has answered "Quit anyway" to the core's question about a running recording (or the core had nothing to ask).
  static var quitConfirmed = false

  /// dh_platform.request_quit: called by the core on the UI thread inside dh_app_frame. The terminate happens on the next run
  /// loop turn, never from inside the frame.
  static let requestQuit: @convention(c) (UnsafeMutableRawPointer?) -> Void = { _ in
    DispatchQueue.main.async {
      Platform.quitConfirmed = true
      NSApp.terminate(nil)
    }
  }

  static let showBluetooth: @convention(c) (UnsafeMutableRawPointer?) -> Void = { _ in
    Platform.showBluetoothMIDI()
  }

  /// Modal file picker (same contract as chooseFolder), used by the video panel.
  static let chooseFile: @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<CChar>?,
                                         UnsafeMutablePointer<CChar>?, UInt32) -> Bool = { _, title, out, cap in
    guard let out, cap > 1 else { return false }
    let panel = NSOpenPanel()
    panel.canChooseDirectories = false
    panel.canChooseFiles = true
    panel.allowsMultipleSelection = false
    if let title { panel.message = String(cString: title) }
    guard panel.runModal() == .OK, let url = panel.url else { return false }
    let bytes = Array(url.path.utf8)
    guard bytes.count < Int(cap) else { return false }
    for (i, b) in bytes.enumerated() { out[i] = CChar(bitPattern: b) }
    out[bytes.count] = 0
    return true
  }

  // The video output window (dh_video_output.h): the functions are safe to call from any thread.
  static let videoDisplayCount: @convention(c) (UnsafeMutableRawPointer?) -> Int32 = { _ in dh_video_output_display_count() }
  static let videoOpen: @convention(c) (UnsafeMutableRawPointer?, Int32) -> Int32 = { _, d in dh_video_output_open(d) }
  static let videoClose: @convention(c) (UnsafeMutableRawPointer?) -> Void = { _ in dh_video_output_close() }
  static let videoIsOpen: @convention(c) (UnsafeMutableRawPointer?) -> Int32 = { _ in dh_video_output_is_open() }
  static let videoFullscreen: @convention(c) (UnsafeMutableRawPointer?, Int32) -> Void = { _, on in dh_video_output_set_fullscreen(on) }
  static let videoIsFullscreen: @convention(c) (UnsafeMutableRawPointer?) -> Int32 = { _ in dh_video_output_is_fullscreen() }
  static let videoPresent: @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<UInt8>?, Int32, Int32, Int32) -> Void = { _, px, w, h, stride in
    dh_video_output_present(px, w, h, stride)
  }

  /// Modal folder picker. Called by the core on the UI thread while it builds a frame; the view ignores
  /// the draw callbacks that the modal loop may trigger meanwhile.
  static let chooseFolder: @convention(c) (UnsafeMutableRawPointer?, UnsafePointer<CChar>?,
                                           UnsafeMutablePointer<CChar>?, UInt32) -> Bool = { _, title, out, cap in
    guard let out, cap > 1 else { return false }
    let panel = NSOpenPanel()
    panel.canChooseDirectories = true
    panel.canChooseFiles = false
    panel.allowsMultipleSelection = false
    panel.canCreateDirectories = true
    if let title { panel.message = String(cString: title) }
    guard panel.runModal() == .OK, let url = panel.url else { return false }
    let bytes = Array(url.path.utf8)
    guard bytes.count < Int(cap) else { return false }
    for (i, b) in bytes.enumerated() { out[i] = CChar(bitPattern: b) }
    out[bytes.count] = 0
    return true
  }
}
