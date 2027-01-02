import UIKit

/// Plays what the core says a finger should feel. Follows Settings > Sounds & Haptics > System Haptics; does nothing on
/// devices without the hardware (iPads, the Simulator).
final class Haptics {
    private let tick = UISelectionFeedbackGenerator()
    private let tap = UIImpactFeedbackGenerator(style: .light)
    private let detent = UIImpactFeedbackGenerator(style: .rigid)
    private let pad = UIImpactFeedbackGenerator(style: .heavy)

    /// A finger came down: wake the hardware, so the first touch is felt at once.
    func prepare() { tick.prepare(); tap.prepare(); detent.prepare(); pad.prepare() }

    func play(_ h: dh_haptic) {
        switch h {
        case DH_HAPTIC_TICK: tick.selectionChanged()
        case DH_HAPTIC_TAP: tap.impactOccurred()
        case DH_HAPTIC_DETENT: detent.impactOccurred()
        case DH_HAPTIC_PAD: pad.impactOccurred()
        default: break
        }
    }
}
