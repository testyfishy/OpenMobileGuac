#pragma once

#include "core/ConfigStore.h"
#include "net/GuacApi.h"
#include "net/WinHttpClient.h"
#include "render/D3D11Renderer.h"
#include "ui/ClipboardBridge.h"
#include "ui/KeyboardHook.h"
#include "ui/RemoteSession.h"

#include <windows.h>

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace omg {

class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    bool create(HINSTANCE hInst, int nCmdShow);
    int runMessageLoop();

private:
    enum class ViewMode { Launcher, Session };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK canvasWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void createControls();
    void applyFonts();
    void layoutControls();
    void switchMode(ViewMode mode);

    // Launcher actions
    void refreshProfileList();
    void loadProfileIntoEditor(const ServerProfile* p);
    void saveEditorToProfile(bool createNew, ProfileKind forcedKind);
    void deleteSelectedProfile();
    void signInOrConnectSelected();
    void refreshConnectionList();
    void launchSelectedGuacConnection();
    void launchDirectVnc(const ServerProfile& profile);
    void reconnectCurrentSession();
    void disconnectToLauncher();

    // Session UI & input
    void updateToolbarLabels();
    void toggleFullscreen();
    void sendCtrlAltDel();
    void handleMouseEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void handleWheelEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void handleKeyEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void setStatusText(const std::string& text);
    void renderSessionFrame();

    // Worker thread completion handlers (invoked on UI thread via WM_APP)
    void onAsyncSignInComplete();
    void onAsyncSessionState();
    void onAsyncClipboardRemote();
    void onAsyncDesktopName();
    bool promptTlsTrustOnUiThread(const std::string& hostKey, const std::string& sha256Hex, bool isMismatch);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    HFONT fontNormal_ = nullptr;
    HFONT fontBold_ = nullptr;
    HFONT fontMono_ = nullptr;
    HBRUSH brWindow_ = nullptr;
    HBRUSH brPanel_ = nullptr;
    HBRUSH brSurface_ = nullptr;

    ConfigStore config_;
    WinHttpClient http_;
    D3D11Renderer renderer_;
    KeyboardHook kbHook_;
    ClipboardBridge clipboard_;

    ViewMode mode_ = ViewMode::Launcher;
    bool fullscreen_ = false;
    WINDOWPLACEMENT savedPlacement_{};
    DWORD savedStyle_ = 0;

    // Launcher child controls
    HWND lblBrand_ = nullptr;
    HWND lblPortable_ = nullptr;
    HWND listProfiles_ = nullptr;
    HWND btnAddGuac_ = nullptr;
    HWND btnAddVnc_ = nullptr;
    HWND btnDeleteProfile_ = nullptr;

    HWND lblEditHeader_ = nullptr;
    HWND lblName_ = nullptr;
    HWND editName_ = nullptr;
    HWND lblAddr_ = nullptr;
    HWND editAddr_ = nullptr;
    HWND lblUser_ = nullptr;
    HWND editUser_ = nullptr;
    HWND lblPass_ = nullptr;
    HWND editPass_ = nullptr;
    HWND chkRemember_ = nullptr;
    HWND btnSaveProfile_ = nullptr;
    HWND btnConnectProfile_ = nullptr;

    HWND lblConnsHeader_ = nullptr;
    HWND editFilter_ = nullptr;
    HWND listConns_ = nullptr;
    HWND btnLaunchConn_ = nullptr;
    HWND lblStatus_ = nullptr;

    // Session toolbar controls
    HWND btnBack_ = nullptr;
    HWND btnReconnect_ = nullptr;
    HWND btnSpeedQuality_ = nullptr;
    HWND btnCas_ = nullptr;
    HWND btnCaptureKeys_ = nullptr;
    HWND btnScale_ = nullptr;
    HWND btnCad_ = nullptr;
    HWND btnFullscreen_ = nullptr;
    HWND lblSessionStats_ = nullptr;
    HWND canvasHwnd_ = nullptr;

    // Launcher state
    std::string selectedProfileId_;
    ProfileKind editingKind_ = ProfileKind::Guacamole;
    GuacAuthSession activeAuth_;
    std::vector<GuacConnectionItem> allConnections_;
    std::vector<GuacConnectionItem> filteredConnections_;

    // Active remote session
    std::unique_ptr<IRemoteSession> session_;
    ProfileKind lastSessionKind_ = ProfileKind::Guacamole;
    GuacConnectionItem lastGuacConn_;
    ServerProfile lastVncProfile_;
    uint32_t mouseButtonMask_ = 0;
    bool framePending_ = false;

    // Background sign-in thread & cross-thread handoff
    std::thread authThread_;
    struct AsyncSignInResult {
        bool ok = false;
        GuacAuthSession auth;
        std::vector<GuacConnectionItem> connections;
        std::string error;
        std::string profileId;
    };
    std::mutex asyncMu_;
    AsyncSignInResult pendingSignIn_;
    SessionState pendingState_ = SessionState::Disconnected;
    std::string pendingStateMsg_;
    std::string pendingClipText_;
    std::string pendingDesktopName_;
};

} // namespace omg
