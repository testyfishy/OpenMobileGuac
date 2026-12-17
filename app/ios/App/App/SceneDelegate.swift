import UIKit
import Capacitor

class SceneDelegate: UIResponder, UIWindowSceneDelegate {
    enum DuoScreenKind: String {
        case outer
        case inner
        case none
    }

    var window: UIWindow?
    private var keyboardObservers: [NSObjectProtocol] = []
    private var lastKeyboardFloating: Bool?
    private var lastDuoScreen: DuoScreenKind?

    /// Classifies an iPhone Duo display purely from the active `UIWindowScene` coordinate space
    /// (never `UIScreen.main`, which is ambiguous across dual displays). Standard iPhones always
    /// have an aspect ratio >= 1.75 (16:9 or 19.5:9); iPhone Duo uses a wide ~1.45 cover screen
    /// (`466 × 678 pt`) and a ~1.42 inner screen (`626–669 × 890–951 pt`).
    static func classifyDuoScreen(for scene: UIWindowScene) -> DuoScreenKind {
        guard UIDevice.current.userInterfaceIdiom == .phone else { return .none }
        let bounds = scene.coordinateSpace.bounds.size
        let shortSide = min(bounds.width, bounds.height)
        let longSide = max(bounds.width, bounds.height)
        guard shortSide > 0, longSide > 0 else { return .none }
        let ratio = longSide / shortSide
        if shortSide >= 410 && shortSide <= 540 && ratio >= 1.25 && ratio <= 1.65 {
            return .outer
        }
        if shortSide > 540 && shortSide < 740 && ratio >= 1.15 && ratio <= 1.65 {
            return .inner
        }
        return .none
    }

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options connectionOptions: UIScene.ConnectionOptions) {
        guard let windowScene = scene as? UIWindowScene else { return }

        window = UIWindow(windowScene: windowScene)
        window?.rootViewController = CAPBridgeViewController()
        window?.makeKeyAndVisible()

        installFloatingKeyboardObserver()
        syncDuoScreenState(for: windowScene, forcePublish: true)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.6) { [weak self, weak windowScene] in
            guard let self, let windowScene else { return }
            self.syncDuoScreenState(for: windowScene, forcePublish: true)
        }

        SceneDelegateProxy.shared.scene(scene, willConnectTo: session, options: connectionOptions)
    }

    func sceneDidBecomeActive(_ scene: UIScene) {
        guard let windowScene = scene as? UIWindowScene else { return }
        syncDuoScreenState(for: windowScene, forcePublish: true)
    }

    func windowScene(
        _ windowScene: UIWindowScene,
        didUpdate previousCoordinateSpace: UICoordinateSpace,
        interfaceOrientation previousInterfaceOrientation: UIInterfaceOrientation,
        traitCollection previousTraitCollection: UITraitCollection
    ) {
        syncDuoScreenState(for: windowScene, forcePublish: false)
    }

    func sceneDidDisconnect(_ scene: UIScene) {
        for observer in keyboardObservers {
            NotificationCenter.default.removeObserver(observer)
        }
        keyboardObservers.removeAll()
    }

    func scene(_ scene: UIScene, openURLContexts URLContexts: Set<UIOpenURLContext>) {
        SceneDelegateProxy.shared.scene(scene, openURLContexts: URLContexts)
    }

    func scene(_ scene: UIScene, continue userActivity: NSUserActivity) {
        SceneDelegateProxy.shared.scene(scene, continue: userActivity)
    }

    /// Enforces portrait-only orientation whenever the app is on the iPhone Duo outer cover
    /// screen (including immediately snapping back to portrait if folded from inner landscape)
    /// and notifies the WebView of cover ↔ inner transitions.
    private func syncDuoScreenState(for windowScene: UIWindowScene, forcePublish: Bool) {
        let kind = Self.classifyDuoScreen(for: windowScene)
        let changed = lastDuoScreen != kind
        if changed {
            lastDuoScreen = kind
        }

        let needsOrientationUpdate = changed || (kind == .outer && windowScene.interfaceOrientation.isLandscape)
        if needsOrientationUpdate {
            if #available(iOS 16.0, *) {
                window?.rootViewController?.setNeedsUpdateOfSupportedInterfaceOrientations()
                if kind == .outer && windowScene.interfaceOrientation.isLandscape {
                    let prefs = UIWindowScene.GeometryPreferences.iOS(interfaceOrientations: .portrait)
                    windowScene.requestGeometryUpdate(prefs) { _ in }
                }
            }
        }

        if changed || forcePublish {
            publishDuoScreen(kind)
        }
    }

    private func publishDuoScreen(_ kind: DuoScreenKind) {
        guard let vc = window?.rootViewController as? CAPBridgeViewController,
              let webView = vc.bridge?.webView
        else { return }
        let value = kind.rawValue
        let js = "window.__omgDuoScreen='\(value)';window.dispatchEvent(new CustomEvent('omg-duo-screen',{detail:{screen:'\(value)'}}));"
        webView.evaluateJavaScript(js, completionHandler: nil)
    }

    /// Detects iPadOS floating/undocked software keyboards by comparing the keyboard frame width
    /// against this scene's window width (floating keyboards are ~320 pt wide, < 75% of window
    /// width; docked keyboards span 100%). Publishes `window.__omgKeyboardFloating` so the web
    /// session keeps the remote desktop full-size whenever the user pinches the keyboard to float.
    private func installFloatingKeyboardObserver() {
        guard UIDevice.current.userInterfaceIdiom == .pad else { return }
        let nc = NotificationCenter.default
        let changeObs = nc.addObserver(
            forName: UIResponder.keyboardWillChangeFrameNotification,
            object: nil,
            queue: .main
        ) { [weak self] notification in
            guard let self,
                  let win = self.window,
                  let endFrame = notification.userInfo?[UIResponder.keyboardFrameEndUserInfoKey] as? CGRect
            else { return }
            let localFrame = win.convert(endFrame, from: nil)
            let windowWidth = win.bounds.width
            let isFloating =
                windowWidth > 0 &&
                localFrame.height >= 120 &&
                localFrame.width > 0 &&
                localFrame.width < windowWidth * 0.75
            self.publishFloatingState(isFloating)
        }
        let hideObs = nc.addObserver(
            forName: UIResponder.keyboardWillHideNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.publishFloatingState(false)
        }
        keyboardObservers = [changeObs, hideObs]
    }

    private func publishFloatingState(_ floating: Bool) {
        guard lastKeyboardFloating != floating else { return }
        lastKeyboardFloating = floating
        guard let vc = window?.rootViewController as? CAPBridgeViewController,
              let webView = vc.bridge?.webView
        else { return }
        let flag = floating ? "true" : "false"
        let js = "window.__omgKeyboardFloating=\(flag);window.dispatchEvent(new CustomEvent('omg-keyboard-floating',{detail:{floating:\(flag)}}));"
        webView.evaluateJavaScript(js, completionHandler: nil)
    }
}
