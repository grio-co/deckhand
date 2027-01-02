import UIKit
import UniformTypeIdentifiers
import MetalKit

final class DeckView: MTKView, UIKeyInput {
    var onText: ((String) -> Void)?
    var onKey: ((dh_key) -> Void)?
    var wantsKeyboard = false
    override var canBecomeFirstResponder: Bool { true }
    var hasText: Bool { true }
    func insertText(_ text: String) { text == "\n" ? onKey?(DH_KEY_ENTER) : onText?(text) }
    func deleteBackward() { onKey?(DH_KEY_BACKSPACE) }
    var onKeyEvent: ((_ physical: UInt32, _ character: UInt32, _ mods: UInt32, _ down: Bool, _ repeat: Bool) -> Bool)?
    var onKeysReleased: (() -> Void)?
    private var heldKeys = Set<UInt32>()

    private func mods(_ f: UIKeyModifierFlags) -> UInt32 {
        var m: UInt32 = 0
        if f.contains(.shift) { m |= UInt32(DH_MOD_SHIFT) }
        if f.contains(.command) { m |= UInt32(DH_MOD_COMMAND) }
        if f.contains(.alternate) { m |= UInt32(DH_MOD_ALT) }
        if f.contains(.control) { m |= UInt32(DH_MOD_CONTROL) }
        return m
    }
    var onModifiers: ((UInt32) -> Void)?
    func modifiersChanged(_ f: UIKeyModifierFlags) { onModifiers?(mods(f)) }
    private func handle(_ presses: Set<UIPress>, down: Bool) -> Set<UIPress> {
        var rest = presses
        for p in presses {
            guard let k = p.key else { continue }
            var held = k.modifierFlags
            if !down {  // a modifier's own release still reports its flag
                switch k.keyCode {
                case .keyboardLeftShift, .keyboardRightShift: held.remove(.shift)
                case .keyboardLeftGUI, .keyboardRightGUI: held.remove(.command)
                case .keyboardLeftAlt, .keyboardRightAlt: held.remove(.alternate)
                case .keyboardLeftControl, .keyboardRightControl: held.remove(.control)
                default: break
                }
            }
            modifiersChanged(held)
            let usage = UInt32(k.keyCode.rawValue)
            let ch = k.charactersIgnoringModifiers.unicodeScalars.first.map { UInt32($0.value) } ?? 0
            let again = down && heldKeys.contains(usage)
            if down { heldKeys.insert(usage) } else { heldKeys.remove(usage) }
            if onKeyEvent?(usage, ch, mods(k.modifierFlags), down, again) == true { rest.remove(p); continue }
            // Not a shortcut: navigation keys go through the plain key path (text arrives through UIKeyInput).
            let map: [UIKeyboardHIDUsage: dh_key] = [.keyboardUpArrow: DH_KEY_UP, .keyboardDownArrow: DH_KEY_DOWN,
                .keyboardLeftArrow: DH_KEY_LEFT, .keyboardRightArrow: DH_KEY_RIGHT, .keyboardEscape: DH_KEY_ESCAPE,
                .keyboardTab: DH_KEY_TAB]
            if down, let m = map[k.keyCode] { onKey?(m); rest.remove(p) }
        }
        return rest
    }
    override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        super.pressesBegan(handle(presses, down: true), with: event)
    }
    override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        super.pressesEnded(handle(presses, down: false), with: event)
    }
    override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        heldKeys.removeAll(); onKeysReleased?()
        super.pressesCancelled(presses, with: event)
    }
    override func resignFirstResponder() -> Bool { heldKeys.removeAll(); onKeysReleased?(); return super.resignFirstResponder() }
    var keyboardType: UIKeyboardType = .default
    var autocorrectionType: UITextAutocorrectionType = .no

    // Long press is not available for pasting (the core draws the text fields), so a bar above the keyboard does it:
    // API keys and addresses are too long to type.
    override var inputAccessoryView: UIView? { pasteBar }
    private lazy var pasteBar: UIToolbar = {
        let bar = UIToolbar(frame: CGRect(x: 0, y: 0, width: 320, height: 44))
        bar.items = [.flexibleSpace(), UIBarButtonItem(title: "Paste", primaryAction: UIAction { [weak self] _ in
            self?.paste(nil)
        })]
        return bar
    }()
    override func paste(_ sender: Any?) {
        guard let s = UIPasteboard.general.string else { return }
        let line = s.components(separatedBy: .newlines).joined().trimmingCharacters(in: .whitespaces)
        if !line.isEmpty { onText?(line) }
    }
}

final class DeckViewController: UIViewController, MTKViewDelegate, UIDropInteractionDelegate {
    private var core: CoreBridge!
    private var renderer: Renderer!
    private var deck: DeckView { view as! DeckView }
    private let audio = AudioSessionManager()
    private let files = FileAccess()
    private let haptics = Haptics()
    private var touchIDs: [UITouch: UInt32] = [:]
    private var secondary = Set<UITouch>()  // secondary clicks: not pointers
    private var lastSize = CGSize.zero, lastInsets = UIEdgeInsets.zero

    override func loadView() {
        let v = DeckView(frame: .zero)
        v.isMultipleTouchEnabled = true
        v.preferredFramesPerSecond = 60
        view = v
    }

    override func viewDidLoad() {
        super.viewDidLoad()
        guard let r = Renderer(view: deck) else { fatalError("Metal unavailable") }
        renderer = r
        deck.delegate = self
        stayAwake()
        // Audio session first: the core opens its output as soon as it is created.
        audio.start()
        // And the saved file access: the core reloads the decks of the last run at once, also from outside our folder.
        files.restoreBookmarks()
        core = CoreBridge(dataDir: FileAccess.documentsURL.path, resourceDir: Bundle.main.resourcePath ?? "")
        core.onShowBluetooth = { [weak self] in
            guard let self else { return }
            BluetoothControls.present(from: self)
        }
        deck.onText = { [weak self] in self?.core.text($0) }
        deck.onKey = { [weak self] in self?.core.key($0) }
        deck.onKeyEvent = { [weak self] p, c, m, d, r in self?.core.keyEvent(p, c, m, d, r) ?? false }
        deck.onKeysReleased = { [weak self] in self?.core.keysReleased() }
        deck.onModifiers = { [weak self] in self?.core.modifiers($0) }
        // iPad trackpad and mouse wheel. Fingers are handled below; these recognisers take no touches.
        let wheel = UIPanGestureRecognizer(target: self, action: #selector(scrolled(_:)))
        wheel.allowedScrollTypesMask = .all
        wheel.allowedTouchTypes = []
        view.addGestureRecognizer(wheel)
        let pinch = UIPinchGestureRecognizer(target: self, action: #selector(pinched(_:)))
        pinch.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.indirectPointer.rawValue)]
        view.addGestureRecognizer(pinch)
        // A trackpad pointer resting on a control shows its tip.
        view.addGestureRecognizer(UIHoverGestureRecognizer(target: self, action: #selector(hovered(_:))))
        audio.onRouteChange = { [weak self] in self?.core.audioRouteChanged() }
        files.presenter = self
        files.onFile = { [weak self] url, point in self?.core.openFile(url.path, at: point) }
        core.files = files
        view.addInteraction(UIDropInteraction(delegate: self))
        let waiting = Self.pending
        Self.pending = []
        waiting.forEach(open(_:))
        Self.current = self
        #if DEBUG
        // Test hook: SIMCTL_CHILD_DECKHAND_OPEN=<path> opens that file in the core a moment after launch.
        if let path = ProcessInfo.processInfo.environment["DECKHAND_OPEN"] {
            DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in self?.core.openFile(path) }
        }
        #endif
    }

    // MARK: "Open in DeckHand" and drag and drop

    private static weak var current: DeckViewController?
    static var exists: Bool { current != nil }
    static func shutDown() {
        guard let c = current, c.core != nil, !c.core.modal else { return }
        c.deck.isPaused = true
        c.deck.delegate = nil
        c.core = nil
    }
    /// The system ends an app in the background without calling `applicationWillTerminate`; the core saves the decks
    /// and counts as closed properly while it is there with nothing playing.
    static func background(_ on: Bool) {
        current?.core?.setBackground(on)
        if !on { current?.audio.resume() }
    }
    private static var pending: [UIOpenURLContext] = []

    static func open(_ contexts: Set<UIOpenURLContext>) {
        if let c = current { contexts.forEach(c.open(_:)) } else { pending += contexts }
    }
    private func open(_ context: UIOpenURLContext) {
        let url = context.url
        if context.options.openInPlace {
            files.add(url, at: CGPoint(x: -1, y: -1))
        } else if let copy = FileAccess.importCopy(of: url) {  // the system's copy in Documents/Inbox
            try? FileManager.default.removeItem(at: url)
            core.openFile(copy.path)
        }
    }

    func dropInteraction(_ i: UIDropInteraction, canHandle session: UIDropSession) -> Bool {
        session.hasItemsConforming(toTypeIdentifiers: [UTType.audio.identifier])
    }
    func dropInteraction(_ i: UIDropInteraction, sessionDidUpdate session: UIDropSession) -> UIDropProposal {
        UIDropProposal(operation: .copy)
    }
    func dropInteraction(_ i: UIDropInteraction, performDrop session: UIDropSession) {
        let p = session.location(in: deck), s = deck.contentScaleFactor
        let point = CGPoint(x: p.x * s, y: p.y * s)
        for item in session.items where item.itemProvider.hasItemConformingToTypeIdentifier(UTType.audio.identifier) {
            item.itemProvider.loadInPlaceFileRepresentation(forTypeIdentifier: UTType.audio.identifier) { [weak self] url, inPlace, _ in
                // The URL is only good until this returns unless the file is the original: copy it here.
                guard let url, let use = inPlace ? url : FileAccess.importCopy(of: url) else { return }
                DispatchQueue.main.async { self?.files.add(use, at: point) }
            }
        }
    }

    /// The screen neither dims nor locks while DeckHand is on it, playing or not. iOS ignores this for an app in the
    /// background, so the phone sleeps as usual after leaving.
    private func stayAwake() {
        if !UIApplication.shared.isIdleTimerDisabled { UIApplication.shared.isIdleTimerDisabled = true }
    }

    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) {}

    func draw(in view: MTKView) {
        if core.modal { return }  // a picker is up inside the previous frame
        let size = view.bounds.size, insets = view.safeAreaInsets
        if size != lastSize || insets != lastInsets {
            lastSize = size; lastInsets = insets
            core.setDisplay(size: size, scale: view.contentScaleFactor, insets: insets)
        }
        guard let f = core.frame(dt: 1.0 / 60) else { return }
        haptics.play(core.takeHaptic())
        renderer.draw(frame: f.pointee, in: deck)
        stayAwake()  // checked each frame: a system sheet shown over the app may have switched it back
        if f.pointee.wants_text_input != deck.isFirstResponder {
            _ = f.pointee.wants_text_input ? deck.becomeFirstResponder() : deck.resignFirstResponder()
        }
    }

    // MARK: touch -> pointer events (pixels)
    private func send(_ touches: Set<UITouch>, _ kind: dh_ptr_kind) {
        if kind == DH_PTR_DOWN { haptics.prepare() }
        let s = deck.contentScaleFactor
        for t in touches {
            var id = touchIDs[t]
            if id == nil { id = UInt32((0..<10).first { n in !touchIDs.values.contains(UInt32(n)) } ?? 9); touchIDs[t] = id }
            let p = t.location(in: deck)
            core.pointer(kind, id: id!, x: Float(p.x * s), y: Float(p.y * s), clicks: Int32(t.tapCount))
            if kind == DH_PTR_UP || kind == DH_PTR_CANCEL { touchIDs[t] = nil }
        }
    }
    override func touchesBegan(_ t: Set<UITouch>, with e: UIEvent?) {
        if let e { deck.modifiersChanged(e.modifierFlags) }
        // A trackpad or mouse secondary click is a right-click, not a press.
        if let e, e.buttonMask.contains(.secondary), let p = t.first?.location(in: deck) {
            let s = deck.contentScaleFactor
            core.contextClick(x: Float(p.x * s), y: Float(p.y * s))
            secondary.formUnion(t)
            return
        }
        send(t, DH_PTR_DOWN)
    }
    override func touchesMoved(_ t: Set<UITouch>, with e: UIEvent?) { send(t.subtracting(secondary), DH_PTR_MOVE) }
    override func touchesEnded(_ t: Set<UITouch>, with e: UIEvent?) {
        send(t.subtracting(secondary), DH_PTR_UP)
        secondary.subtract(t)
    }
    override func touchesCancelled(_ t: Set<UITouch>, with e: UIEvent?) {
        send(t.subtracting(secondary), DH_PTR_CANCEL)
        secondary.subtract(t)
    }
    override var prefersStatusBarHidden: Bool { true }
    // Faders and pads reach the edges: a first swipe there is DeckHand's, not the system's.
    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge { .all }
    override var prefersHomeIndicatorAutoHidden: Bool { true }

    @objc private func hovered(_ g: UIHoverGestureRecognizer) {
        guard g.state == .began || g.state == .changed else { return }
        let s = deck.contentScaleFactor, p = g.location(in: deck)
        core.hover(x: Float(p.x * s), y: Float(p.y * s))
    }
    @objc private func scrolled(_ g: UIPanGestureRecognizer) {
        let s = deck.contentScaleFactor, p = g.location(in: deck), d = g.translation(in: deck)
        g.setTranslation(.zero, in: deck)
        core.scroll(x: Float(p.x * s), y: Float(p.y * s), dx: Float(d.x * s), dy: Float(d.y * s))
    }
    @objc private func pinched(_ g: UIPinchGestureRecognizer) {
        let s = deck.contentScaleFactor, p = g.location(in: deck)
        core.zoom(x: Float(p.x * s), y: Float(p.y * s), magnification: Float(g.scale - 1))
        g.scale = 1
    }
}
