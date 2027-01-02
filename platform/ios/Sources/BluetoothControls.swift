import UIKit
import AVKit
import CoreAudioKit

/// Bluetooth and audio-route screens, opened by the core's own "Bluetooth MIDI" button in Settings: CoreAudioKit's
/// pairing list for MIDI controllers, with the system's output picker (Bluetooth / AirPlay / wired) in its bar.
enum BluetoothControls {
    static func present(from presenter: UIViewController) {
        guard presenter.presentedViewController == nil else { return }
        let vc = CABTMIDICentralViewController()
        vc.navigationItem.rightBarButtonItem = UIBarButtonItem(systemItem: .done, primaryAction: UIAction { [weak vc] _ in
            vc?.dismiss(animated: true)
        })
        let route = AVRoutePickerView(frame: CGRect(x: 0, y: 0, width: 40, height: 32))
        route.prioritizesVideoDevices = false
        vc.navigationItem.leftBarButtonItem = UIBarButtonItem(customView: route)
        let nav = UINavigationController(rootViewController: vc)
        nav.modalPresentationStyle = .formSheet
        presenter.present(nav, animated: true)
    }
}
