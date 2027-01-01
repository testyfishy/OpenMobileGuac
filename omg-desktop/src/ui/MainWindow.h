#pragma once

#include "core/ConfigStore.h"
#include "net/GuacApi.h"
#include "net/HttpClient.h"
#include "render/D3D11Renderer.h"
#include "ui/ClipboardBridge.h"
#include "ui/KeyboardHook.h"
#include "ui/RemoteSession.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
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
    static LRESULT CALLBACK hoverButtonProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
    LRESULT handleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void createControls();
    void createTooltips();
    void applyFonts();
    void layoutControls();
    void switchMode(ViewMode mode);
    void syncKeyboardHookState();
    void releaseRemoteModifiersAndButtons();

    // Custom GDI+ anti-aliased dark painting
    void paintLauncherBackdrop(HDC hdc);
    void paintSessionBackdrop(HDC hdc);
    void drawOwnerButton(const DRAWITEMSTRUCT& dis);
    void drawOwnerCheckbox(const DRAWITEMSTRUCT& dis);
    void drawOwnerProfileItem(const DRAWITEMSTRUCT& dis);
    void drawOwnerConnectionItem(const DRAWITEMSTRUCT& dis);

    // Launcher actions
    void setEditingKind(ProfileKind kind);
    void refreshProfileList();
    void loadProfileIntoEditor(const ServerProfile* p);
    void saveEditorToProfile(bool createNew, ProfileKind forcedKind);
    void deleteSelectedProfile();
    void signInOrConnectSelected(const std::vector<std::pair<std::string, std::string>>& extraFields = {});
    void refreshConnectionList();
    void launchSelectedGuacConnection();
    void launchDirectVnc(const ServerProfile& profile);
    void reconnectCurrentSession();
    void disconnectToLauncher();
    bool showMfaPromptDialog(const std::vector<GuacMfaField>& fields, std::vector<std::pair<std::string, std::string>>& outValues);

    // Session UI & input
    SessionCallbacks makeSessionCallbacks();
    void updateToolbarLabels();
    void toggleFullscreen();
    void sendCtrlAltDel();
    void handleMouseEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void handleWheelEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void handleKeyEvent(UINT msg, WPARAM wParam, LPARAM lParam);
    void setStatusText(const std::string& text, bool isError = false);
    void requestSessionRender();
    void renderSessionFrame();

    // Worker thread completion handlers (invoked on UI thread via WM_APP)
    void onAsyncSignInComplete();
    void onAsyncSessionState();
    void onAsyncClipboardRemote();
    void onAsyncDesktopName();
    bool promptTlsTrustFromWorker(const std::string& hostKey, const std::string& sha256Hex, bool isMismatch);
    void handlePendingTlsPromptOnUi();

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND tooltipHwnd_ = nullptr;
    UINT dpi_ = 96;
    HICON iconLarge_ = nullptr;
    HICON iconSmall_ = nullptr;
    HFONT fontNormal_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HFONT fontBold_ = nullptr;
    HFONT fontTitle_ = nullptr;
    HFONT fontMono_ = nullptr;
    HBRUSH brWindow_ = nullptr;
    HBRUSH brCard_ = nullptr;
    HBRUSH brInput_ = nullptr;
    HBRUSH brToolbar_ = nullptr;

    ConfigStore config_;
    HttpClient http_;
    D3D11Renderer renderer_;
    KeyboardHook kbHook_;
    ClipboardBridge clipboard_;

    ViewMode mode_ = ViewMode::Launcher;
    bool fullscreen_ = false;
    WINDOWPLACEMENT savedPlacement_{};
    DWORD savedStyle_ = 0;
    HWND hoveredControl_ = nullptr;
    HWND focusedEdit_ = nullptr;
    bool rememberChecked_ = true;
    bool statusIsError_ = false;

    // Painted card layout rects
    RECT rcSidebarCard_{};
    RECT rcEditorCard_{};
    RECT rcConnsCard_{};
    RECT rcInputBoxes_[5]{}; // Name, Addr, User, Pass, Filter

    // Launcher child controls
    HWND lblBrand_ = nullptr;
    HWND lblBrandSub_ = nullptr;
    HWND lblSidebarEmpty_ = nullptr;
    HWND lblPortable_ = nullptr;
    HWND listProfiles_ = nullptr;
    HWND btnAddGuac_ = nullptr;
    HWND btnAddVnc_ = nullptr;
    HWND btnDeleteProfile_ = nullptr;

    HWND lblEditHeader_ = nullptr;
    HWND btnKindGuac_ = nullptr;
    HWND btnKindVnc_ = nullptr;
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
    HWND lblConnsEmpty_ = nullptr;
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
    std::atomic<bool> framePending_{false};
    std::atomic<bool> shuttingDown_{false};

    // Deadlock-free TLS trust prompt handoff (PostMessageW + CV)
    std::mutex tlsMu_;
    std::condition_variable tlsCv_;
    bool tlsRequestActive_ = false;
    bool tlsResponseReady_ = false;
    bool tlsAccepted_ = false;
    std::string tlsHostKey_;
    std::string tlsFingerprint_;
    bool tlsMismatch_ = false;

    // Background sign-in thread & cross-thread handoff
    std::thread authThread_;
    struct AsyncSignInResult {
        bool ok = false;
        bool needsMoreInput = false;
        std::vector<GuacMfaField> expectedFields;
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
