// The single view: forwards input to the core and renders what the core draws.
import AppKit
import CDeckHand
import MetalKit

public final class DeckHandView: MTKView, MTKViewDelegate {
  private var core: OpaquePointer?
  private var renderer: Renderer?
  private var lastFrame = CACurrentMediaTime()

  public override var isFlipped: Bool { true }
  public override var acceptsFirstResponder: Bool { true }

  public override init(frame: CGRect, device: MTLDevice?) {
    super.init(frame: frame, device: device)
    colorPixelFormat = .bgra8Unorm
    preferredFramesPerSecond = 60
    delegate = self
    registerForDraggedTypes([.fileURL])
    addTrackingArea(NSTrackingArea(rect: .zero, options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect],
                                   owner: self, userInfo: nil))
    NotificationCenter.default.addObserver(self, selector: #selector(windowLostKey(_:)),
                                           name: NSWindow.didResignKeyNotification, object: nil)
  }

  public required init(coder: NSCoder) { fatalError("not used") }

  /// Take the keyboard when the view appears, so shortcuts work before the first click. In a host app the focus
  /// would otherwise stay where it was (a sidebar, say) and keys would act there. Deferred: the host's own layout
  /// pass can still move the focus while the view is being added.
  public override func viewDidMoveToWindow() {
    super.viewDidMoveToWindow()
    DispatchQueue.main.async { [weak self] in
      guard let self, let window = self.window else { return }
      window.makeFirstResponder(self)
    }
  }

  /// Where DeckHand keeps its data and finds its resources. The defaults suit the standalone app; a host that
  /// embeds DeckHand passes its own folders (and the helper, if it is not beside the host executable).
  public struct Configuration {
    public var dataDir: String?       // nil: ~/Library/Application Support/DeckHand (or portable mode)
    public var resourceDir: String?   // nil: the main bundle's resources
    public var engineHelper: String?  // nil: deckhand-engine beside the executable
    public var logLevel: String?      // error|warn|info|debug|trace; nil: $DECKHAND_LOG or info
    public init(dataDir: String? = nil, resourceDir: String? = nil, engineHelper: String? = nil, logLevel: String? = nil) {
      self.dataDir = dataDir; self.resourceDir = resourceDir; self.engineHelper = engineHelper; self.logLevel = logLevel
    }
  }

  /// Creates the renderer and the core. Returns false if either cannot start.
  public func start(_ configuration: Configuration = Configuration()) -> Bool {
    guard let device, let renderer = Renderer(device: device, pixelFormat: colorPixelFormat) else {
      NSLog("DeckHand: renderer could not be created")
      return false
    }
    self.renderer = renderer
    if let helper = configuration.engineHelper { setenv("DECKHAND_ENGINE_HELPER", helper, 1) }

    // Portable mode: a file named "portable" beside the app keeps all data next to it.
    let fm = FileManager.default
    let beside = Bundle.main.bundleURL.deletingLastPathComponent()
    let dataDir: String
    if let d = configuration.dataDir {
      dataDir = d
    } else if fm.fileExists(atPath: beside.appendingPathComponent("portable").path) {
      dataDir = beside.appendingPathComponent("DeckHandData").path
    } else {
      let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
        ?? URL(fileURLWithPath: NSHomeDirectory())
      dataDir = support.appendingPathComponent("DeckHand").path
    }
    let levels = ["error": 0, "warn": 1, "info": 2, "debug": 3, "trace": 4]
    let level = levels[configuration.logLevel ?? ProcessInfo.processInfo.environment["DECKHAND_LOG"] ?? "info"] ?? 2
    let resources = configuration.resourceDir ?? Bundle.main.resourcePath ?? ""

    // list_export_targets stays NULL: the core's own scan of /Volumes is right on macOS.
    var platform = dh_platform(user: nil, rasterise_text: rasteriseText, show_bluetooth_midi: Platform.showBluetooth,
                               choose_folder: Platform.chooseFolder, list_export_targets: nil, request_quit: nil,
                               choose_file: Platform.chooseFile, video_display_count: Platform.videoDisplayCount,
                               video_output_open: Platform.videoOpen, video_output_close: Platform.videoClose,
                               video_output_is_open: Platform.videoIsOpen, video_output_set_fullscreen: Platform.videoFullscreen,
                               video_output_is_fullscreen: Platform.videoIsFullscreen, video_output_present: Platform.videoPresent, open_external: nil)
    core = dataDir.withCString { data in
      resources.withCString { res in
        var config = dh_config(data_dir: data, resource_dir: res, log_level: Int32(level), touch: false,
                               manage_audio: true)
        return dh_app_create(&platform, &config)
      }
    }
    if core == nil { NSLog("DeckHand: core could not be created") }
    return core != nil
  }

  /// Before the host quits or closes the window: false = a recording is running, the core is asking the user, do not quit yet.
  /// It becomes true (or `quitAnswered`) once the user has answered "Quit anyway".
  public func mayQuit() -> Bool {
    guard let core else { return true }
    return dh_app_may_quit(core)
  }
  public var quitAnswered: Bool {
    guard let core else { return true }
    return dh_app_quit_confirmed(core)
  }

  public func shutdown() {
    isPaused = true
    removeMenuFromMenuBar()  // the menu drives the core that is about to go
    hostMenu = nil
    if let core { dh_app_destroy(core) }
    core = nil
  }

  public func openFile(_ path: String, at point: CGPoint?) {
    guard let core else { return }
    let s = scale
    path.withCString { dh_app_open_file(core, $0, point.map { Float($0.x) * s } ?? -1, point.map { Float($0.y) * s } ?? -1) }
  }

  private var scale: Float { Float(window?.backingScaleFactor ?? 1) }

  // MARK: drawing
  public func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

  private var inFrame = false  // a modal panel opened by the core (folder picker) can re-enter draw

  public func draw(in view: MTKView) {
    keepMenuInMenuBar()
    guard !inFrame else { return }
    inFrame = true
    defer { inFrame = false }
    guard let core, let renderer, let drawable = currentDrawable, let pass = currentRenderPassDescriptor else { return }
    let size = drawableSize
    dh_app_set_display(core, Float(size.width), Float(size.height), scale, 0, 0, 0, 0)
    let now = CACurrentMediaTime()
    guard let frame = dh_app_frame(core, now - lastFrame) else { return }
    lastFrame = now
    renderer.render(frame.pointee, drawable: drawable, pass: pass, size: size)
  }

  // MARK: the host's menu
  private var hostMenu: DeckHandMenu?
  /// The "DeckHand" menu for this view's core (nil when the core did not start). Asking for it moves the row of
  /// buttons at the top of DeckHand's window into the menu.
  public var deckHandMenu: DeckHandMenu? {
    if hostMenu == nil, let core { hostMenu = DeckHandMenu(core: core) }
    return hostMenu
  }
  /// True: the "DeckHand" menu is kept in the application's menu bar, before the Window menu. It is put back when the
  /// host rebuilds its menu bar (a SwiftUI application does), which is why this is checked on every frame. False takes
  /// it out again. An embedding application gets it through DeckHandSession without doing anything.
  public var keepsMenuInMenuBar = false {
    didSet { if !keepsMenuInMenuBar { removeMenuFromMenuBar() } }
  }
  private var menuBarItem: NSMenuItem?
  private func keepMenuInMenuBar() {
    guard keepsMenuInMenuBar, let main = NSApp.mainMenu, let menu = deckHandMenu else { return }
    if let item = menuBarItem, item.menu === main { return }
    menuBarItem?.submenu = nil  // the old item went with a menu bar that was replaced
    let item = menu.makeItem()
    main.insertItem(item, at: max(1, main.items.count - 2))
    menuBarItem = item
  }
  private func removeMenuFromMenuBar() {
    if let item = menuBarItem, let main = item.menu { main.removeItem(item) }
    menuBarItem?.submenu = nil
    menuBarItem = nil
  }
  /// The same entries as plain values, for SwiftUI commands; `runMenuEntry` runs one.
  public func menuEntries() -> [DeckHandMenuEntry] {
    guard let core else { return [] }
    dh_app_set_host_menu(core, true)
    return DeckHandMenu.entries(core: core)
  }
  public func runMenuEntry(_ id: String) {
    if let core { DeckHandMenu.run(id, core: core) }
  }

  // MARK: pointer
  private func pointer(_ kind: dh_ptr_kind, _ event: NSEvent, clicks: Int) {
    guard let core else { return }
    let p = convert(event.locationInWindow, from: nil)
    dh_app_pointer(core, kind, 0, Float(p.x) * scale, Float(p.y) * scale, Int32(clicks))
  }
  /// True from a Control-click until its button is released: the Mac's other way to right-click, so its release and
  /// drags are not a click's.
  private var controlClick = false
  public override func mouseDown(with event: NSEvent) {
    controlClick = event.modifierFlags.contains(.control)
    guard controlClick else { return pointer(DH_PTR_DOWN, event, clicks: event.clickCount) }
    // Without Control, which on a row would add it to the selection where a right-click picks it.
    if let core { dh_app_modifiers(core, modifiers(event) & ~UInt32(DH_MOD_CONTROL)) }
    rightMouseDown(with: event)
  }
  public override func rightMouseDown(with event: NSEvent) {
    guard let core else { return }
    let p = convert(event.locationInWindow, from: nil)
    dh_app_context_click(core, Float(p.x) * scale, Float(p.y) * scale)
  }
  public override func mouseUp(with event: NSEvent) {
    guard controlClick else { return pointer(DH_PTR_UP, event, clicks: 0) }
    controlClick = false
    if let core { dh_app_modifiers(core, modifiers(event)) }
  }
  public override func mouseDragged(with event: NSEvent) { if !controlClick { pointer(DH_PTR_MOVE, event, clicks: 0) } }
  public override func mouseMoved(with event: NSEvent) { pointer(DH_PTR_MOVE, event, clicks: 0) }

  public override func magnify(with event: NSEvent) {
    guard let core else { return }
    let p = convert(event.locationInWindow, from: nil)
    dh_app_zoom(core, Float(p.x) * scale, Float(p.y) * scale, Float(event.magnification))
  }

  public override func scrollWheel(with event: NSEvent) {
    guard let core else { return }
    let p = convert(event.locationInWindow, from: nil)
    let unit: CGFloat = event.hasPreciseScrollingDeltas ? 1 : 12
    dh_app_scroll(core, Float(p.x) * scale, Float(p.y) * scale, Float(event.scrollingDeltaX * unit) * scale,
                  Float(event.scrollingDeltaY * unit) * scale)
  }

  // MARK: keyboard
  public override func flagsChanged(with event: NSEvent) {
    guard let core else { return }
    dh_app_modifiers(core, modifiers(event))
  }

  /// The shortcuts see every key (including releases, for held cues). A key a shortcut takes is not typed or navigated.
  private func sendKey(_ event: NSEvent, down: Bool) -> Bool {
    guard let core else { return false }
    flagsChanged(with: event)
    let character = event.charactersIgnoringModifiers?.unicodeScalars.first?.value ?? 0
    return dh_app_key_event(core, hidFromMacKey[event.keyCode] ?? 0, character < 0xF700 ? character : 0,
                            modifiers(event), down, down && event.isARepeat)
  }

  private func modifiers(_ event: NSEvent) -> UInt32 {
    var mods: UInt32 = 0
    if event.modifierFlags.contains(.shift) { mods |= UInt32(DH_MOD_SHIFT) }
    if event.modifierFlags.contains(.command) { mods |= UInt32(DH_MOD_COMMAND) }
    if event.modifierFlags.contains(.option) { mods |= UInt32(DH_MOD_ALT) }
    if event.modifierFlags.contains(.control) { mods |= UInt32(DH_MOD_CONTROL) }
    return mods
  }

  /// A key still held (cue) must not stay down when the keyboard goes elsewhere.
  private func releaseKeys() {
    if let core { dh_app_key_release_all(core) }
  }
  public override func resignFirstResponder() -> Bool {
    releaseKeys()
    return super.resignFirstResponder()
  }
  @objc private func windowLostKey(_ note: Notification) {
    if note.object as? NSWindow === window { releaseKeys() }
  }

  public override func keyUp(with event: NSEvent) {
    if !sendKey(event, down: false) { super.keyUp(with: event) }
  }

  public override func keyDown(with event: NSEvent) {
    guard let core else { return }
    if sendKey(event, down: true) { return }
    let mods = modifiers(event)
    let keys: [UInt16: dh_key] = [126: DH_KEY_UP, 125: DH_KEY_DOWN, 123: DH_KEY_LEFT, 124: DH_KEY_RIGHT,
                                  36: DH_KEY_ENTER, 76: DH_KEY_ENTER, 53: DH_KEY_ESCAPE, 51: DH_KEY_BACKSPACE,
                                  48: DH_KEY_TAB]
    if let key = keys[event.keyCode] {
      dh_app_key(core, key, mods)
    } else if !event.modifierFlags.contains(.command), !event.modifierFlags.contains(.control),
              let text = event.characters, !text.isEmpty {
      text.withCString { dh_app_text(core, $0) }
    } else if event.modifierFlags.contains(.command), event.charactersIgnoringModifiers?.lowercased() == "v" {
      pasteText()  // an application without an Edit menu sends Cmd-V here as a key
    } else {
      super.keyDown(with: event)
    }
  }

  /// Edit > Paste of the host application (and its Cmd-V): the clipboard's text goes to the field that has the keyboard.
  @objc public func paste(_ sender: Any?) { pasteText() }

  /// Types the clipboard's text into the core: its first line, without control characters or the spaces around it.
  private func pasteText() {
    guard let core, let raw = NSPasteboard.general.string(forType: .string) else { return }
    let line = raw.split(whereSeparator: { $0.isNewline }).first.map(String.init) ?? ""
    let text = String(line.unicodeScalars.filter { $0.value >= 0x20 && $0.value != 0x7F })
      .trimmingCharacters(in: .whitespaces)
    if !text.isEmpty { text.withCString { dh_app_text(core, $0) } }
  }

  // MARK: drag and drop
  public override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation { .copy }

  public override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
    let point = convert(sender.draggingLocation, from: nil)
    let urls = sender.draggingPasteboard.readObjects(forClasses: [NSURL.self],
                                                     options: [.urlReadingFileURLsOnly: true]) as? [URL] ?? []
    for url in urls { openFile(url.path, at: point) }
    return !urls.isEmpty
  }
}
