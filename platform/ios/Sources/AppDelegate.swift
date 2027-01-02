import UIKit

@main
final class AppDelegate: UIResponder, UIApplicationDelegate {
    func application(_ application: UIApplication,
                     didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]? = nil) -> Bool { true }
    func application(_ application: UIApplication, configurationForConnecting session: UISceneSession,
                     options: UIScene.ConnectionOptions) -> UISceneConfiguration {
        let c = UISceneConfiguration(name: "Default", sessionRole: session.role)
        c.delegateClass = session.role == .windowExternalDisplayNonInteractive ? ExternalSceneDelegate.self : SceneDelegate.self
        return c
    }
    // Swiped away or shut down while running: close the core so a recording is finished properly.
    func applicationWillTerminate(_ application: UIApplication) { DeckViewController.shutDown() }
}

final class SceneDelegate: UIResponder, UIWindowSceneDelegate {
    var window: UIWindow?
    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options: UIScene.ConnectionOptions) {
        guard let ws = scene as? UIWindowScene else { return }
        // One core per app: a second window (iPad multitasking) is closed again.
        if DeckViewController.exists {
            DeckViewController.open(options.urlContexts)
            UIApplication.shared.requestSceneSessionDestruction(session, options: nil)
            return
        }
        let w = UIWindow(windowScene: ws)
        w.rootViewController = DeckViewController()
        w.makeKeyAndVisible()
        window = w
        DeckViewController.open(options.urlContexts)
    }
    func scene(_ scene: UIScene, openURLContexts contexts: Set<UIOpenURLContext>) {
        DeckViewController.open(contexts)
    }
    func sceneDidEnterBackground(_ scene: UIScene) { if window != nil { DeckViewController.background(true) } }
    func sceneWillEnterForeground(_ scene: UIScene) { if window != nil { DeckViewController.background(false) } }
}

/// A connected external display: only ever shows the video output.
final class ExternalSceneDelegate: UIResponder, UIWindowSceneDelegate {
    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options: UIScene.ConnectionOptions) {
        if let ws = scene as? UIWindowScene { VideoOutput.shared.connected(ws) }
    }
    func sceneDidDisconnect(_ scene: UIScene) {
        if let ws = scene as? UIWindowScene { VideoOutput.shared.disconnected(ws) }
    }
}
