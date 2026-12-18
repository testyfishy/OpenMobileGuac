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
    /// have an aspect ratio >= 1.75 (16:9 or 19.5:9) in both Standard and Display Zoom modes.
    /// Thresholds (360-500 pt outer, 501-739 pt inner) cleanly separate iPhone Duo outer
    /// (`466×678 pt` standard / `~397×578 pt` zoomed) from Duo inner (`626–669×890–951 pt`
    /// standard / `~532–569×757–808 pt` zoomed) under iOS Display Zoom ("Larger Text").
    static func classifyDuoScreen(for scene: UIWindowScene) -> DuoScreenKind {
        guard UIDevice.current.userInterfaceIdiom == .phone else { return .none }
        let bounds = scene.coordinateSpace.bounds.size
        let shortSide = min(bounds.width, bounds.height)
        let longSide = max(bounds.width, bounds.height)
        guard shortSide > 0, longSide > 0 else { return .none }
        let ratio = longSide / shortSide
        if shortSide >= 360 && shortSide <= 500 && ratio >= 1.25 && ratio <= 1.65 {
            return .outer
        }
        if shortSide > 500 && shortSide < 740 && ratio >= 1.15 && ratio <= 1.65 {
            return .inner
        }
        return .none
    }

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options connectionOptions: UIScene.ConnectionOptions) {
        guard let windowScene = scene as? UIWindowScene else { return }

        // Reuse the window instantiated from Main.storyboard when present so we never
        // allocate and discard a duplicate CAPBridgeViewController / WKWebView on launch.
        if window == nil {
            let win = UIWindow(windowScene: windowScene)
            win.rootViewController = CAPBridgeViewController()
            window = win
        }
        window?.makeKeyAndVisible()

        installFloatingKeyboardObserver()
        syncDuoScreenState(for: windowScene, forcePublish: true)
        for delay in [0.3, 1.0, 2.5] {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self, weak windowScene] in
                guard let self, let windowScene else { return }
                self.syncDuoScreenState(for: windowScene, forcePublish: true)
            }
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
            if publishDuoScreen(kind) {
                lastDuoScreen = kind
            }
        }
    }

    @discardableResult
    private func publishDuoScreen(_ kind: DuoScreenKind) -> Bool {
        guard let vc = window?.rootViewController as? CAPBridgeViewController,
              let webView = vc.bridge?.webView
        else { return false }
        let value = kind.rawValue
        let js = "window.__omgDuoScreen='\(value)';window.dispatchEvent(new CustomEvent('omg-duo-screen',{detail:{screen:'\(value)'}}));"
        webView.evaluateJavaScript(js, completionHandler: nil)
        return true
    }

    /// Detects iPadOS floating/undocked software keyboards by comparing the keyboard frame width
    /// against the scene's screen width (works even in narrow Split View / Stage Manager panes)
    /// and checking intersection with this window. Publishes `window.__omgKeyboardFloating` so
    /// the web session keeps the remote desktop full-size whenever the keyboard is floating.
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
            let referenceWidth = max(win.bounds.width, win.windowScene?.screen.bounds.width ?? 0)
            let isFloating =
                referenceWidth > 0 &&
                localFrame.intersects(win.bounds) &&
                localFrame.height >= 120 &&
                localFrame.width > 0 &&
                localFrame.width < referenceWidth * 0.75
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
        guard let vc = window?.rootViewController as? CAPBridgeViewController,
              let webView = vc.bridge?.webView
        else { return }
        lastKeyboardFloating = floating
        let flag = floating ? "true" : "false"
        let js = "window.__omgKeyboardFloating=\(flag);window.dispatchEvent(new CustomEvent('omg-keyboard-floating',{detail:{floating:\(flag)}}));"
        webView.evaluateJavaScript(js, completionHandler: nil)
    }
}
