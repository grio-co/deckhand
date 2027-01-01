import UIKit

/// The video output on an external display (docs/VIDEO.md). The core may call from any thread, so state is behind a
/// lock and the views are only touched on the main thread. There is no video window on the device's own screen.
final class VideoOutput {
    static let shared = VideoOutput()
    private let lock = NSLock()
    private var scene: UIWindowScene?
    private var wanted = false
    private var pending = false  // a picture is on its way to the main thread: newer ones are dropped until it is shown
    private var window: UIWindow?  // main thread only

    private func locked<T>(_ f: () -> T) -> T {
        lock.lock()
        defer { lock.unlock() }
        return f()
    }

    var displayCount: Int32 { locked { scene == nil ? 1 : 2 } }
    var isOpen: Bool { locked { wanted && scene != nil } }

    func open() -> Bool {
        let ok = locked { () -> Bool in
            wanted = scene != nil
            return wanted
        }
        if ok { DispatchQueue.main.async { self.update() } }
        return ok
    }
    func close() {
        locked { wanted = false }
        DispatchQueue.main.async { self.update() }
    }

    func connected(_ s: UIWindowScene) {
        locked { scene = s }
        update()
    }
    func disconnected(_ s: UIWindowScene) {
        locked { if scene === s { scene = nil } }
        update()
    }

    private func update() {
        let target = locked { wanted ? scene : nil }
        guard let target else {
            window?.isHidden = true
            window = nil
            return
        }
        if window?.windowScene === target { return }
        let w = UIWindow(windowScene: target)
        let c = UIViewController()
        c.view.backgroundColor = .black
        c.view.layer.contentsGravity = .resizeAspect
        w.rootViewController = c
        w.isHidden = false
        window = w
    }

    /// B,G,R,A bytes; copied before this returns.
    func present(_ bgra: UnsafePointer<UInt8>, width: Int, height: Int, stride: Int) {
        guard width > 0, height > 0, stride >= width * 4 else { return }
        let free = locked { () -> Bool in
            guard wanted, scene != nil, !pending else { return false }
            pending = true
            return true
        }
        guard free else { return }
        let data = Data(bytes: bgra, count: stride * height) as CFData
        let info = CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue)
        let image = CGDataProvider(data: data).flatMap {
            CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: stride,
                    space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: info, provider: $0, decode: nil,
                    shouldInterpolate: true, intent: .defaultIntent)
        }
        DispatchQueue.main.async {
            if let image { self.window?.rootViewController?.view.layer.contents = image }
            self.locked { self.pending = false }
        }
    }
}
