// The "DeckHand" menu: what the row of buttons at the top of DeckHand's window offers (settings, MIDI learn, decks, pads,
// sampler, recording, export, import, language, skin), as a menu the host puts in its menu bar. The standalone shell and
// an application that embeds DeckHand (Rig) use the same one. The core lists the entries and runs them (dh_app_menu);
// creating the menu tells the core to leave the row out of its window.
import AppKit
import CDeckHand

public struct DeckHandMenuEntry: Identifiable {
  public let id: String
  public let title: String
  public let checked: Bool
  public let separatorBefore: Bool
}

public final class DeckHandMenu: NSObject, NSMenuDelegate {
  public let menu = NSMenu(title: "DeckHand")
  private let core: OpaquePointer

  /// `core` is the dh_app the menu drives; it must outlive the menu's use.
  public init(core: OpaquePointer) {
    self.core = core
    super.init()
    dh_app_set_host_menu(core, true)
    menu.delegate = self
    menu.autoenablesItems = false
    rebuild()
  }

  /// A menu bar item holding the menu, for NSApp.mainMenu. A host application shows it as "DeckHand"; DeckHand's own
  /// application, whose first menu already carries that name, passes another title.
  public func makeItem(title: String = "DeckHand") -> NSMenuItem {
    menu.title = title
    let item = NSMenuItem(title: title, action: nil, keyEquivalent: "")
    item.submenu = menu
    return item
  }

  /// The entries as plain values, for a host that draws its own menu (SwiftUI commands).
  public static func entries(core: OpaquePointer) -> [DeckHandMenuEntry] {
    var raw = [dh_menu_entry](repeating: dh_menu_entry(), count: 32)
    let n = Int(min(dh_app_menu(core, &raw, UInt32(raw.count)), UInt32(raw.count)))
    return raw.prefix(n).compactMap { e in
      guard let id = e.id, let title = e.title else { return nil }
      return DeckHandMenuEntry(id: String(cString: id), title: String(cString: title), checked: e.checked, separatorBefore: e.separator)
    }
  }

  public static func run(_ id: String, core: OpaquePointer) {
    id.withCString { dh_app_menu_run(core, $0) }
  }

  public func menuNeedsUpdate(_ menu: NSMenu) { rebuild() }

  private func rebuild() {
    menu.removeAllItems()
    for entry in DeckHandMenu.entries(core: core) {
      if entry.separatorBefore && !menu.items.isEmpty { menu.addItem(.separator()) }
      let item = NSMenuItem(title: entry.title, action: #selector(pick(_:)), keyEquivalent: "")
      item.target = self
      item.representedObject = entry.id
      item.state = entry.checked ? .on : .off
      menu.addItem(item)
    }
  }

  @objc private func pick(_ item: NSMenuItem) {
    guard let id = item.representedObject as? String else { return }
    DeckHandMenu.run(id, core: core)
  }
}
