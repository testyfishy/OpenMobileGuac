import UIKit
import Capacitor

class SceneDelegate: UIResponder, UIWindowSceneDelegate {
    var window: UIWindow?
    private var keyboardObservers: [NSObjectProtocol] = []
    private var lastKeyboardFloating: Bool?

    func scene(_ scene: UIScene, willConnectTo session: UISceneSession, options connectionOptions: UIScene.ConnectionOptions) {
        guard let windowScene = scene as? UIWindowScene else { return }

        window = UIWindow(windowScene: windowScene)
        window?.rootViewController = CAPBridgeViewController()
        window?.makeKeyAndVisible()

        installFloatingKeyboardObserver()

        SceneDelegateProxy.shared.scene(scene, willConnectTo: session, options: connectionOptions)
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
