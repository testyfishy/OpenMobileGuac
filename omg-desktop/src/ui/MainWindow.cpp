#include "ui/MainWindow.h"

#include "core/Keysyms.h"
#include "core/Utf8.h"
#include "net/GuacSession.h"
#include "net/RfbClient.h"
#include "ui/Theme.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace omg {

namespace {

constexpr wchar_t kWndClassName[] = L"OMGDesktopMainWindowClass";
constexpr wchar_t kCanvasClassName[] = L"OMGDesktopCanvasClass";
constexpr wchar_t kMfaDialogClass[] = L"OMGDesktopMfaDialogClass";

constexpr UINT WM_OMG_SIGNIN_DONE = WM_APP + 1;
constexpr UINT WM_OMG_SESSION_STATE = WM_APP + 2;
constexpr UINT WM_OMG_FRAME_READY = WM_APP + 3;
constexpr UINT WM_OMG_CLIPBOARD_RX = WM_APP + 4;
constexpr UINT WM_OMG_DESKTOP_NAME = WM_APP + 5;
constexpr UINT WM_OMG_TLS_PROMPT = WM_APP + 6;

constexpr UINT_PTR kStatsTimerId = 1001;
constexpr UINT_PTR kResizeDebounceTimerId = 1002;
constexpr UINT_PTR kHoverSubclassId = 42;

// Control IDs
constexpr int IDC_LIST_PROFILES = 201;
constexpr int IDC_BTN_ADD_GUAC = 202;
constexpr int IDC_BTN_ADD_VNC = 203;
constexpr int IDC_BTN_DEL_PROFILE = 204;
constexpr int IDC_EDIT_NAME = 205;
constexpr int IDC_EDIT_ADDR = 206;
constexpr int IDC_EDIT_USER = 207;
constexpr int IDC_EDIT_PASS = 208;
constexpr int IDC_CHK_REMEMBER = 209;
constexpr int IDC_BTN_SAVE_PROFILE = 210;
constexpr int IDC_BTN_CONNECT_PROFILE = 211;
constexpr int IDC_EDIT_FILTER = 212;
constexpr int IDC_LIST_CONNS = 213;
constexpr int IDC_BTN_LAUNCH_CONN = 214;
constexpr int IDC_BTN_KIND_GUAC = 215;
constexpr int IDC_BTN_KIND_VNC = 216;

constexpr int IDC_TB_BACK = 301;
constexpr int IDC_TB_RECONNECT = 302;
constexpr int IDC_TB_SPEED = 303;
constexpr int IDC_TB_CAS = 304;
constexpr int IDC_TB_CAPTURE = 305;
constexpr int IDC_TB_SCALE = 306;
constexpr int IDC_TB_CAD = 307;
constexpr int IDC_TB_FULLSCREEN = 308;

std::string getEditUtf8(HWND edit)
{
    const int len = GetWindowTextLengthW(edit);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len + 1), L'\0');
    GetWindowTextW(edit, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return toUtf8(buf);
}

void setEditUtf8(HWND edit, std::string_view text)
{
    const std::wstring w = toWide(text);
    SetWindowTextW(edit, w.c_str());
}

std::string generateProfileId()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    char buf[48];
    std::snprintf(buf, sizeof(buf), "srv-%llx", static_cast<unsigned long long>(now));
    return buf;
}

struct MfaModalState {
    bool done = false;
    bool accepted = false;
    std::string fieldName;
    std::string value;
    HWND edit = nullptr;
    HFONT font = nullptr;
    HBRUSH brBg = nullptr;
    HBRUSH brInput = nullptr;
};

LRESULT CALLBACK mfaModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<MfaModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st = static_cast<MfaModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgCard);
        return reinterpret_cast<LRESULT>(st->brBg);
    }
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgInput);
        return reinterpret_cast<LRESULT>(st->brInput);
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        if (id == IDOK) {
            st->value = trim(getEditUtf8(st->edit));
            st->accepted = !st->value.empty();
            st->done = true;
            return 0;
        }
        if (id == IDCANCEL) {
            st->accepted = false;
            st->done = true;
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        st->accepted = false;
        st->done = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

MainWindow::MainWindow() = default;

MainWindow::~MainWindow()
{
    shuttingDown_.store(true);
    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        tlsResponseReady_ = true;
        tlsAccepted_ = false;
    }
    tlsCv_.notify_all();

    if (session_) {
        session_->disconnect();
        session_.reset();
    }
    if (authThread_.joinable()) {
        authThread_.join();
    }
    kbHook_.uninstall();
    clipboard_.detach();
    renderer_.shutdown();

    if (iconLarge_) DestroyIcon(iconLarge_);
    if (iconSmall_) DestroyIcon(iconSmall_);
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontSmall_) DeleteObject(fontSmall_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontTitle_) DeleteObject(fontTitle_);
    if (fontMono_) DeleteObject(fontMono_);
    if (brWindow_) DeleteObject(brWindow_);
    if (brCard_) DeleteObject(brCard_);
    if (brInput_) DeleteObject(brInput_);
    if (brToolbar_) DeleteObject(brToolbar_);
}

LRESULT CALLBACK MainWindow::hoverButtonProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
    auto* self = reinterpret_cast<MainWindow*>(dwRefData);
    if (msg == WM_MOUSEMOVE && self && self->hoveredControl_ != hwnd) {
        self->hoveredControl_ = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && self && self->hoveredControl_ == hwnd) {
        self->hoveredControl_ = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &MainWindow::hoverButtonProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

bool MainWindow::create(HINSTANCE hInst, int nCmdShow)
{
    hInst_ = hInst;
    config_.load(ConfigStore::defaultPortablePath());
    http_.setConfigStore(&config_);
    http_.setTlsTrustPrompt([this](const std::string& hostKey, const std::string& fp, bool isMismatch) {
        return promptTlsTrustFromWorker(hostKey, fp, isMismatch);
    });

    brWindow_ = CreateSolidBrush(theme::kBgWindow);
    brCard_ = CreateSolidBrush(theme::kBgCard);
    brInput_ = CreateSolidBrush(theme::kBgInput);
    brToolbar_ = CreateSolidBrush(theme::kBgToolbar);

    // Load real multi-resolution embedded OMG avocado-monitor icon from app.rc
    iconLarge_ = theme::loadEmbeddedAppIcon(hInst_, 48);
    iconSmall_ = theme::loadEmbeddedAppIcon(hInst_, 16);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS; // Avoid CS_HREDRAW|CS_VREDRAW erase flicker on double-buffered resize
    wc.lpfnWndProc = &MainWindow::wndProc;
    wc.hInstance = hInst_;
    wc.hIcon = iconLarge_;
    wc.hIconSm = iconSmall_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow_;
    wc.lpszClassName = kWndClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    WNDCLASSEXW cwc{};
    cwc.cbSize = sizeof(cwc);
    cwc.style = CS_DBLCLKS;
    cwc.lpfnWndProc = &MainWindow::canvasWndProc;
    cwc.hInstance = hInst_;
    cwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cwc.hbrBackground = brWindow_;
    cwc.lpszClassName = kCanvasClassName;
    if (!RegisterClassExW(&cwc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    // Compute DPI-aware initial window size clamped cleanly inside the monitor work area
    // (fixes Surface 200% DPI opening too small in logical DIPs!).
    const POINT ptZero{0, 0};
    HMONITOR mon = MonitorFromPoint(ptZero, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const int workW = std::max(800, static_cast<int>(mi.rcWork.right - mi.rcWork.left));
    const int workH = std::max(600, static_cast<int>(mi.rcWork.bottom - mi.rcWork.top));

    const UINT sysDpi = GetDpiForSystem();
    const int desiredW = theme::scaleDpi(config_.prefs().windowWidth, sysDpi);
    const int desiredH = theme::scaleDpi(config_.prefs().windowHeight, sysDpi);
    const int initW = std::min(desiredW, workW - 48);
    const int initH = std::min(desiredH, workH - 48);
    const int initX = mi.rcWork.left + (workW - initW) / 2;
    const int initY = mi.rcWork.top + (workH - initH) / 2;

    hwnd_ = CreateWindowExW(
        0,
        kWndClassName,
        L"OpenMobileGuac Desktop",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        initX, initY, initW, initH,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) {
        return false;
    }

    dpi_ = GetDpiForWindow(hwnd_);
    theme::applyDarkTitleBar(hwnd_);
    createControls();
    createTooltips();
    applyFonts();
    refreshProfileList();
    if (!config_.profiles().empty()) {
        SendMessageW(listProfiles_, LB_SETCURSEL, 0, 0);
        selectedProfileId_ = config_.profiles()[0].id;
        loadProfileIntoEditor(&config_.profiles()[0]);
    } else {
        loadProfileIntoEditor(nullptr);
    }

    clipboard_.attach(hwnd_, [this](const std::string& text) {
        if (mode_ == ViewMode::Session && session_ && config_.prefs().syncClipboard) {
            session_->sendClipboard(text);
        }
    });
    clipboard_.setEnabled(config_.prefs().syncClipboard);

    switchMode(ViewMode::Launcher);
    layoutControls();
    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    SetTimer(hwnd_, kStatsTimerId, 500, nullptr);
    return true;
}

int MainWindow::runMessageLoop()
{
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (mode_ == ViewMode::Launcher) {
            // Support Enter key to submit editor or open selected connection
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == listConns_) {
                    launchSelectedGuacConnection();
                    continue;
                }
                if (focus == editName_ || focus == editAddr_ || focus == editUser_ || focus == editPass_) {
                    signInOrConnectSelected();
                    continue;
                }
                if (focus == listProfiles_) {
                    signInOrConnectSelected();
                    continue;
                }
            }
            if (IsDialogMessageW(hwnd_, &msg)) {
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->handleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWindow::canvasWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self) {
        switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            self->renderSessionFrame();
            return 0;
        }
        case WM_ERASEBKGND:
            if (self->renderer_.isHardwareAccelerated()) return 1;
            break;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
            self->handleMouseEvent(msg, wParam, lParam);
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            self->handleWheelEvent(msg, wParam, lParam);
            return 0;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            self->handleKeyEvent(msg, wParam, lParam);
            return 0;
        case WM_KILLFOCUS:
        case WM_CAPTURECHANGED:
            self->releaseRemoteModifiersAndButtons();
            return 0;
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::createControls()
{
    auto mkStatic = [&](const wchar_t* text, DWORD extra = SS_LEFT) {
        return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX | extra,
                               0, 0, 10, 10, hwnd_, nullptr, hInst_, nullptr);
    };
    auto mkBtn = [&](const wchar_t* text, int id) {
        HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                 0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SetWindowSubclass(b, &MainWindow::hoverButtonProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(this));
        return b;
    };
    auto mkEdit = [&](int id, DWORD extraStyle = 0) {
        return CreateWindowExW(0, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
                               0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };

    lblBrand_ = mkStatic(L"OpenMobileGuac");
    const std::wstring sub = toWide(std::string("Desktop v") + OMG_DESKTOP_VERSION + " · Portable");
    lblBrandSub_ = mkStatic(sub.c_str());

    const std::wstring portLabel = config_.isPortableLocation()
        ? L"Portable · omg-desktop.json (DPAPI)"
        : L"Profile · %LOCALAPPDATA%\\OpenMobileGuac";
    lblPortable_ = mkStatic(portLabel.c_str());

    listProfiles_ = CreateWindowExW(
        0, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_PROFILES)), hInst_, nullptr);
    theme::applyDarkScrollbar(listProfiles_);

    lblSidebarEmpty_ = mkStatic(L"No saved servers yet.\nAdd a Guacamole server or\nDirect VNC host to start.", SS_CENTER);

    btnAddGuac_ = mkBtn(L"+ Guacamole", IDC_BTN_ADD_GUAC);
    btnAddVnc_ = mkBtn(L"+ Direct VNC", IDC_BTN_ADD_VNC);
    btnDeleteProfile_ = mkBtn(L"Delete", IDC_BTN_DEL_PROFILE);

    lblEditHeader_ = mkStatic(L"Server Connection");
    btnKindGuac_ = mkBtn(L"Apache Guacamole", IDC_BTN_KIND_GUAC);
    btnKindVnc_ = mkBtn(L"Direct VNC", IDC_BTN_KIND_VNC);

    lblName_ = mkStatic(L"LABEL");
    editName_ = mkEdit(IDC_EDIT_NAME);
    SendMessageW(editName_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"e.g. Home Server"));

    lblAddr_ = mkStatic(L"SERVER URL");
    editAddr_ = mkEdit(IDC_EDIT_ADDR);
    SendMessageW(editAddr_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"e.g. home.example.ts.net:8459"));

    lblUser_ = mkStatic(L"USERNAME");
    editUser_ = mkEdit(IDC_EDIT_USER);
    SendMessageW(editUser_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Username"));

    lblPass_ = mkStatic(L"PASSWORD");
    editPass_ = mkEdit(IDC_EDIT_PASS, ES_PASSWORD);
    SendMessageW(editPass_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Password"));

    chkRemember_ = mkBtn(L"Remember password (DPAPI encrypted)", IDC_CHK_REMEMBER);
    btnSaveProfile_ = mkBtn(L"Save", IDC_BTN_SAVE_PROFILE);
    btnConnectProfile_ = mkBtn(L"Sign In", IDC_BTN_CONNECT_PROFILE);

    lblConnsHeader_ = mkStatic(L"Remote Connections");
    editFilter_ = mkEdit(IDC_EDIT_FILTER);
    SendMessageW(editFilter_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Search connections..."));
    listConns_ = CreateWindowExW(
        0, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_CONNS)), hInst_, nullptr);
    theme::applyDarkScrollbar(listConns_);

    lblConnsEmpty_ = mkStatic(
        L"Sign in to an Apache Guacamole server above to browse your remote desktops and shells.", SS_CENTER);

    btnLaunchConn_ = mkBtn(L"Connect Selected", IDC_BTN_LAUNCH_CONN);
    EnableWindow(btnLaunchConn_, FALSE);
    lblStatus_ = mkStatic(L"Ready — enter your Guacamole server or Direct VNC host and press Enter.");

    // Session toolbar controls
    btnBack_ = mkBtn(L"← Servers", IDC_TB_BACK);
    btnReconnect_ = mkBtn(L"Reconnect", IDC_TB_RECONNECT);
    btnSpeedQuality_ = mkBtn(L"Speed", IDC_TB_SPEED);
    btnCas_ = mkBtn(L"CAS: Crisp", IDC_TB_CAS);
    btnCaptureKeys_ = mkBtn(L"Keys: Normal", IDC_TB_CAPTURE);
    btnScale_ = mkBtn(L"Fit", IDC_TB_SCALE);
    btnCad_ = mkBtn(L"Ctrl+Alt+Del", IDC_TB_CAD);
    btnFullscreen_ = mkBtn(L"Fullscreen", IDC_TB_FULLSCREEN);
    lblSessionStats_ = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | SS_RIGHT | SS_CENTERIMAGE | SS_NOPREFIX,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, nullptr);
    canvasHwnd_ = CreateWindowExW(
        0, kCanvasClassName, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);
}

void MainWindow::createTooltips()
{
    tooltipHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        hwnd_, nullptr, hInst_, nullptr);
    if (!tooltipHwnd_) return;
    SendMessageW(tooltipHwnd_, TTM_SETMAXTIPWIDTH, 0, 320);

    auto addTip = [&](HWND ctrl, const wchar_t* text) {
        if (!ctrl) return;
        TOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = hwnd_;
        ti.uId = reinterpret_cast<UINT_PTR>(ctrl);
        ti.lpszText = const_cast<LPWSTR>(text);
        SendMessageW(tooltipHwnd_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    };

    addTip(btnSpeedQuality_, L"Toggle Speed (low latency + Lossless Text Settle) vs Quality mode");
    addTip(btnCas_, L"Cycle GPU AMD FidelityFX CAS text sharpening: Crisp / Max / Off");
    addTip(btnCaptureKeys_, L"Capture Alt+Tab, Win & OS shortcuts for remote PC (Exit: Ctrl+Alt+Home or Ctrl+Alt+Shift+F11)");
    addTip(btnScale_, L"Toggle aspect-preserving Fit vs 1:1 native pixels");
    addTip(btnCad_, L"Send Ctrl+Alt+Delete to remote PC");
    addTip(btnFullscreen_, L"Toggle Fullscreen (F11 or Ctrl+Alt+Shift to restore toolbar)");
}

void MainWindow::applyFonts()
{
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontSmall_) DeleteObject(fontSmall_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontTitle_) DeleteObject(fontTitle_);
    if (fontMono_) DeleteObject(fontMono_);

    fontNormal_ = theme::createUiFont(dpi_, 10, FW_NORMAL);
    fontSmall_ = theme::createUiFont(dpi_, 8, FW_SEMIBOLD);
    fontBold_ = theme::createUiFont(dpi_, 10, FW_SEMIBOLD);
    fontTitle_ = theme::createUiFont(dpi_, 13, FW_BOLD);
    fontMono_ = CreateFontW(
        -MulDiv(9, static_cast<int>(dpi_), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    HWND normalCtrls[] = {
        lblBrandSub_, lblSidebarEmpty_, lblConnsEmpty_, lblPortable_,
        editName_, editAddr_, editUser_, editPass_, editFilter_, lblStatus_,
        btnAddGuac_, btnAddVnc_, btnDeleteProfile_, btnKindGuac_, btnKindVnc_,
        chkRemember_, btnSaveProfile_, btnConnectProfile_, btnLaunchConn_,
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnFullscreen_,
    };
    for (HWND h : normalCtrls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    }
    HWND smallLbls[] = {lblName_, lblAddr_, lblUser_, lblPass_};
    for (HWND h : smallLbls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
    }
    if (lblBrand_) SendMessageW(lblBrand_, WM_SETFONT, reinterpret_cast<WPARAM>(fontTitle_), TRUE);
    if (lblEditHeader_) SendMessageW(lblEditHeader_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
    if (lblConnsHeader_) SendMessageW(lblConnsHeader_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
    if (lblSessionStats_) SendMessageW(lblSessionStats_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);

    if (listProfiles_) SendMessageW(listProfiles_, LB_SETITEMHEIGHT, 0, theme::scaleDpi(54, dpi_));
    if (listConns_) SendMessageW(listConns_, LB_SETITEMHEIGHT, 0, theme::scaleDpi(46, dpi_));
}

void MainWindow::syncKeyboardHookState()
{
    // Install WH_KEYBOARD_LL ONLY while actively inside a remote session AND Capture Keys is ON
    if (mode_ == ViewMode::Session && config_.prefs().captureKeyboard) {
        kbHook_.install(
            hwnd_,
            [this](uint32_t sym, bool pressed) {
                if (mode_ == ViewMode::Session && session_) {
                    session_->sendKey(sym, pressed);
                }
            },
            [this]() {
                config_.prefs().captureKeyboard = false;
                updateToolbarLabels();
            });
    } else {
        kbHook_.uninstall();
    }
}

void MainWindow::releaseRemoteModifiersAndButtons()
{
    if (mode_ != ViewMode::Session || !session_) return;
    if (mouseButtonMask_ != 0) {
        mouseButtonMask_ = 0;
        const auto cur = session_->framebuffer().cursorSnapshot();
        session_->sendPointer(cur.x, cur.y, 0);
    }
    session_->sendKey(keysym::ControlL, false);
    session_->sendKey(keysym::ControlR, false);
    session_->sendKey(keysym::AltL, false);
    session_->sendKey(keysym::AltR, false);
    session_->sendKey(keysym::ShiftL, false);
    session_->sendKey(keysym::ShiftR, false);
    session_->sendKey(keysym::SuperL, false);
}

void MainWindow::setEditingKind(ProfileKind kind)
{
    editingKind_ = kind;
    const bool isVnc = (kind == ProfileKind::DirectVnc);
    const bool inLauncher = (mode_ == ViewMode::Launcher);

    SetWindowTextW(lblAddr_, isVnc ? L"VNC HOST & PORT" : L"SERVER URL");
    SendMessageW(
        editAddr_, EM_SETCUEBANNER, FALSE,
        reinterpret_cast<LPARAM>(isVnc ? L"e.g. 192.168.1.50:5900" : L"e.g. home.example.ts.net:8459"));
    SetWindowTextW(lblPass_, isVnc ? L"VNC PASSWORD (OPTIONAL, MAX 8 CHARS)" : L"PASSWORD");
    SetWindowTextW(btnConnectProfile_, isVnc ? L"Connect VNC" : L"Sign In");

    // Hide unused Username field in Direct VNC mode
    if (inLauncher) {
        ShowWindow(lblUser_, isVnc ? SW_HIDE : SW_SHOW);
        ShowWindow(editUser_, isVnc ? SW_HIDE : SW_SHOW);
        ShowWindow(editFilter_, isVnc ? SW_HIDE : SW_SHOW);
        ShowWindow(btnLaunchConn_, isVnc ? SW_HIDE : SW_SHOW);
        ShowWindow(listConns_, (!isVnc && !filteredConnections_.empty()) ? SW_SHOW : SW_HIDE);
        ShowWindow(lblConnsEmpty_, (isVnc || filteredConnections_.empty()) ? SW_SHOW : SW_HIDE);
        SetWindowTextW(
            lblConnsHeader_,
            isVnc ? L"Direct VNC Mode (RFB 3.8)" : L"Remote Connections");
        SetWindowTextW(
            lblConnsEmpty_,
            isVnc
                ? L"Direct VNC connects straight to your host over TCP (TCP_NODELAY) with Tight/ZRLE,\nLossless Text Settle, and GPU CAS sharpening.\n\nEnter your VNC host:port above and click Connect VNC."
                : (allConnections_.empty()
                       ? L"Sign in to an Apache Guacamole server above to browse your remote desktops and shells."
                       : L"No connections match your search filter."));
    }

    InvalidateRect(btnKindGuac_, nullptr, FALSE);
    InvalidateRect(btnKindVnc_, nullptr, FALSE);
    InvalidateRect(btnConnectProfile_, nullptr, FALSE);
    layoutControls();
}

void MainWindow::switchMode(ViewMode mode)
{
    mode_ = mode;
    framePending_.store(false, std::memory_order_release);
    const int showLauncher = (mode == ViewMode::Launcher) ? SW_SHOW : SW_HIDE;
    const int showSession = (mode == ViewMode::Session && !fullscreen_) ? SW_SHOW : SW_HIDE;

    HWND launcherCtrls[] = {
        lblBrand_, lblBrandSub_, lblPortable_, btnAddGuac_, btnAddVnc_, btnDeleteProfile_,
        lblEditHeader_, btnKindGuac_, btnKindVnc_, lblName_, editName_, lblAddr_, editAddr_,
        lblUser_, editUser_, lblPass_, editPass_, chkRemember_, btnSaveProfile_, btnConnectProfile_,
        lblConnsHeader_, editFilter_, listConns_, btnLaunchConn_, lblStatus_,
        listProfiles_, lblSidebarEmpty_, lblConnsEmpty_,
    };
    for (HWND h : launcherCtrls) {
        if (h) ShowWindow(h, showLauncher);
    }

    HWND sessionCtrls[] = {
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnFullscreen_, lblSessionStats_,
    };
    for (HWND h : sessionCtrls) {
        if (h) ShowWindow(h, showSession);
    }

    if (canvasHwnd_) ShowWindow(canvasHwnd_, mode == ViewMode::Session ? SW_SHOW : SW_HIDE);

    if (mode == ViewMode::Session) {
        layoutControls();
        RECT crc{};
        GetClientRect(canvasHwnd_, &crc);
        renderer_.setScaleFit(config_.prefs().scaleFit);
        renderer_.setCasLevel(config_.prefs().casSharpness);
        renderer_.initialize(
            canvasHwnd_,
            std::max(1, static_cast<int>(crc.right - crc.left)),
            std::max(1, static_cast<int>(crc.bottom - crc.top)));
        syncKeyboardHookState();
        updateToolbarLabels();
        SetFocus(canvasHwnd_);
    } else {
        syncKeyboardHookState();
        if (fullscreen_) toggleFullscreen();
        renderer_.shutdown();
        SetWindowTextW(hwnd_, L"OpenMobileGuac Desktop");
        // Apply empty-state & protocol visibility
        ShowWindow(listProfiles_, config_.profiles().empty() ? SW_HIDE : SW_SHOW);
        ShowWindow(lblSidebarEmpty_, config_.profiles().empty() ? SW_SHOW : SW_HIDE);
        setEditingKind(editingKind_);
    }

    layoutControls();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::layoutControls()
{
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int w = std::max(1, static_cast<int>(rc.right - rc.left));
    const int h = std::max(1, static_cast<int>(rc.bottom - rc.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    if (mode_ == ViewMode::Session) {
        const int barH = fullscreen_ ? 0 : S(42);
        if (!fullscreen_) {
            int x = S(10);
            const int y = S(6);
            const int bh = S(30);
            const int gap = S(6);
            // Compact widths so all 8 controls + live telemetry fit cleanly even at Surface 200% DPI
            auto place = [&](HWND ctrl, int bw) {
                MoveWindow(ctrl, x, y, bw, bh, TRUE);
                x += bw + gap;
            };
            place(btnBack_, S(82));
            place(btnReconnect_, S(82));
            place(btnSpeedQuality_, S(74));
            place(btnCas_, S(88));
            place(btnCaptureKeys_, S(106));
            place(btnScale_, S(56));
            place(btnCad_, S(92));
            place(btnFullscreen_, S(84));
            const int remW = std::max(S(60), w - x - S(10));
            MoveWindow(lblSessionStats_, x, y, remW, bh, TRUE);
        }
        const int canvasH = std::max(1, h - barH);
        if (canvasHwnd_) {
            MoveWindow(canvasHwnd_, 0, barH, w, canvasH, TRUE);
        }
        if (w > 1 && canvasH > 1) {
            renderer_.resizeSwapChain(w, canvasH);
            if (session_) {
                SetTimer(hwnd_, kResizeDebounceTimerId, 250, nullptr);
            }
        }
        return;
    }

    // Measure actual font height for exact vertical centering inside rounded input cards
    int textH = S(18);
    if (HDC hdc = GetDC(hwnd_)) {
        HGDIOBJ old = SelectObject(hdc, fontNormal_);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(hdc, &tm)) {
            textH = std::max(S(16), static_cast<int>(tm.tmHeight + 2));
        }
        SelectObject(hdc, old);
        ReleaseDC(hwnd_, hdc);
    }

    const int outer = S(18);
    const int cardPad = S(16);
    const int gap = S(14);
    const int statusH = S(24);
    const int contentBottom = h - outer - statusH - S(6);
    const int leftW = std::min(S(295), std::max(S(230), w * 30 / 100));

    // Left Sidebar Card
    rcSidebarCard_ = {outer, outer, outer + leftW, contentBottom};
    const int sx = rcSidebarCard_.left + cardPad;
    const int sw = leftW - cardPad * 2;
    const int iconArea = S(38);
    MoveWindow(lblBrand_, sx + iconArea, rcSidebarCard_.top + cardPad, sw - iconArea, S(24), TRUE);
    MoveWindow(lblBrandSub_, sx + iconArea, rcSidebarCard_.top + cardPad + S(24), sw - iconArea, S(18), TRUE);

    const int btnH = S(32);
    const int sideBtnY = rcSidebarCard_.bottom - cardPad - btnH;
    const int sideListTop = rcSidebarCard_.top + cardPad + S(54);
    const int sideListH = std::max(S(80), sideBtnY - sideListTop - S(12));
    MoveWindow(listProfiles_, sx, sideListTop, sw, sideListH, TRUE);
    MoveWindow(lblSidebarEmpty_, sx + S(8), sideListTop + sideListH / 2 - S(30), sw - S(16), S(64), TRUE);

    const int btnGap = S(6);
    const int delW = S(62);
    const int addW = (sw - btnGap * 2 - delW) / 2;
    MoveWindow(btnAddGuac_, sx, sideBtnY, addW, btnH, TRUE);
    MoveWindow(btnAddVnc_, sx + addW + btnGap, sideBtnY, addW, btnH, TRUE);
    MoveWindow(btnDeleteProfile_, sx + (addW + btnGap) * 2, sideBtnY, sw - (addW + btnGap) * 2, btnH, TRUE);

    // Right Column: Server Editor Card + Bottom Connections Card
    const int rx = rcSidebarCard_.right + gap;
    const int rw = std::max(S(340), w - rx - outer);
    const int editorH = S(234);
    rcEditorCard_ = {rx, outer, rx + rw, outer + editorH};

    const int ex = rcEditorCard_.left + cardPad;
    const int ew = rw - cardPad * 2;
    int ey = rcEditorCard_.top + cardPad;

    const int segW = S(136);
    MoveWindow(lblEditHeader_, ex, ey + S(3), std::max(S(100), ew - segW * 2 - S(14)), S(22), TRUE);
    MoveWindow(btnKindGuac_, ex + ew - segW * 2 - S(6), ey, segW, S(28), TRUE);
    MoveWindow(btnKindVnc_, ex + ew - segW, ey, segW, S(28), TRUE);
    ey += S(38);

    const int colGap = S(14);
    const int halfW = (ew - colGap) / 2;
    const int lblH = S(16);
    const int boxH = std::max(S(34), textH + S(12));
    const int padX = S(10);
    const int padY = std::max(2, (boxH - textH) / 2);

    auto placeInput = [&](int boxIdx, HWND edit, int bx, int by, int bw) {
        rcInputBoxes_[boxIdx] = {bx, by, bx + bw, by + boxH};
        MoveWindow(edit, bx + padX, by + padY, std::max(10, bw - padX * 2), textH, TRUE);
    };

    MoveWindow(lblName_, ex, ey, halfW, lblH, TRUE);
    MoveWindow(lblAddr_, ex + halfW + colGap, ey, ew - halfW - colGap, lblH, TRUE);
    ey += lblH + S(4);
    placeInput(0, editName_, ex, ey, halfW);
    placeInput(1, editAddr_, ex + halfW + colGap, ey, ew - halfW - colGap);
    ey += boxH + S(12);

    const bool isVnc = (editingKind_ == ProfileKind::DirectVnc);
    if (isVnc) {
        rcInputBoxes_[2] = {};
        MoveWindow(lblPass_, ex, ey, ew, lblH, TRUE);
        ey += lblH + S(4);
        placeInput(3, editPass_, ex, ey, ew);
    } else {
        MoveWindow(lblUser_, ex, ey, halfW, lblH, TRUE);
        MoveWindow(lblPass_, ex + halfW + colGap, ey, ew - halfW - colGap, lblH, TRUE);
        ey += lblH + S(4);
        placeInput(2, editUser_, ex, ey, halfW);
        placeInput(3, editPass_, ex + halfW + colGap, ey, ew - halfW - colGap);
    }
    ey += boxH + S(14);

    const int saveW = S(86);
    const int primaryW = S(124);
    const int chkW = std::max(S(160), ew - saveW - primaryW - S(16));
    MoveWindow(chkRemember_, ex, ey, chkW, S(32), TRUE);
    MoveWindow(btnSaveProfile_, ex + ew - saveW - primaryW - S(8), ey, saveW, S(32), TRUE);
    MoveWindow(btnConnectProfile_, ex + ew - primaryW, ey, primaryW, S(32), TRUE);

    // Bottom Connections Card
    rcConnsCard_ = {rx, rcEditorCard_.bottom + gap, rx + rw, contentBottom};
    const int cx = rcConnsCard_.left + cardPad;
    const int cw = rw - cardPad * 2;
    const int cy = rcConnsCard_.top + cardPad;

    const int filterW = std::min(S(230), cw / 2);
    MoveWindow(lblConnsHeader_, cx, cy + S(4), isVnc ? cw : (cw - filterW - S(12)), S(24), TRUE);
    if (isVnc) {
        rcInputBoxes_[4] = {};
    } else {
        placeInput(4, editFilter_, cx + cw - filterW, cy - S(2), filterW);
    }

    const int connBtnY = rcConnsCard_.bottom - cardPad - S(32);
    const int connListTop = cy + boxH + S(10);
    const int connListH = std::max(S(60), connBtnY - connListTop - S(12));
    MoveWindow(listConns_, cx, connListTop, cw, connListH, TRUE);
    MoveWindow(lblConnsEmpty_, cx + S(16), connListTop + std::max(0, connListH / 2 - S(36)),
               cw - S(32), S(76), TRUE);

    MoveWindow(btnLaunchConn_, cx, connBtnY, S(164), S(32), TRUE);
    const int portX = isVnc ? cx : (cx + S(178));
    MoveWindow(lblPortable_, portX, connBtnY + S(6), std::max(S(100), cw - (portX - cx)), S(20), TRUE);

    MoveWindow(lblStatus_, outer + S(2), h - statusH - S(6), w - outer * 2, statusH, TRUE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::paintLauncherBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

    // Double-buffered offscreen paint for zero resize flicker
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    FillRect(memDc, &client, brWindow_);

    const float rad = static_cast<float>(theme::scaleDpi(10, dpi_));
    theme::fillRoundRect(memDc, rcSidebarCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);
    theme::fillRoundRect(memDc, rcEditorCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);
    theme::fillRoundRect(memDc, rcConnsCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);

    // Draw official OMG brand icon next to the title in the sidebar header
    if (iconLarge_) {
        const int sz = theme::scaleDpi(30, dpi_);
        DrawIconEx(
            memDc,
            rcSidebarCard_.left + theme::scaleDpi(16, dpi_),
            rcSidebarCard_.top + theme::scaleDpi(18, dpi_),
            iconLarge_, sz, sz, 0, nullptr, DI_NORMAL);
    }

    // Draw anti-aliased rounded input containers with flagship focus ring (#7FB4FF)
    const HWND edits[5] = {editName_, editAddr_, editUser_, editPass_, editFilter_};
    const float inRad = static_cast<float>(theme::scaleDpi(7, dpi_));
    for (int i = 0; i < 5; ++i) {
        if (rcInputBoxes_[i].right <= rcInputBoxes_[i].left) continue;
        const bool focused = (focusedEdit_ != nullptr && focusedEdit_ == edits[i]);
        theme::fillRoundRect(
            memDc,
            rcInputBoxes_[i],
            inRad,
            theme::kBgInput,
            focused ? theme::kFocusRing : theme::kBorderStrong,
            focused ? 1.5f : 1.0f);
    }

    BitBlt(hdc, 0, 0, cw, ch, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
}

void MainWindow::paintSessionBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(hwnd_, &client);
    if (!fullscreen_) {
        RECT bar{0, 0, client.right, theme::scaleDpi(42, dpi_)};
        FillRect(hdc, &bar, brToolbar_);
        HPEN pen = CreatePen(PS_SOLID, 1, theme::kBorder);
        HGDIOBJ old = SelectObject(hdc, pen);
        MoveToEx(hdc, 0, bar.bottom - 1, nullptr);
        LineTo(hdc, bar.right, bar.bottom - 1);
        SelectObject(hdc, old);
        DeleteObject(pen);
    }
}

void MainWindow::drawOwnerButton(const DRAWITEMSTRUCT& dis)
{
    const int id = static_cast<int>(dis.CtlID);
    if (id == IDC_CHK_REMEMBER) {
        drawOwnerCheckbox(dis);
        return;
    }

    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis.itemState & ODS_DISABLED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const bool hovered = (hoveredControl_ == dis.hwndItem) && !disabled;

    const bool isPrimary = (id == IDC_BTN_CONNECT_PROFILE || id == IDC_BTN_LAUNCH_CONN);
    const bool isDanger = (id == IDC_BTN_DEL_PROFILE);
    const bool isToggleActive =
        (id == IDC_BTN_KIND_GUAC && editingKind_ == ProfileKind::Guacamole)
        || (id == IDC_BTN_KIND_VNC && editingKind_ == ProfileKind::DirectVnc)
        || (id == IDC_TB_SPEED && config_.prefs().speedMode)
        || (id == IDC_TB_CAS && config_.prefs().casSharpness > 0)
        || (id == IDC_TB_CAPTURE && config_.prefs().captureKeyboard);

    COLORREF fill = theme::kBgButton;
    COLORREF border = theme::kBorderStrong;
    COLORREF text = theme::kTextPrimary;

    if (isPrimary) {
        fill = pressed ? theme::kAccentDown : (hovered ? theme::kAccentHover : theme::kAccent);
        border = focused ? theme::kFocusRing : fill;
        text = theme::kAccentInk;
    } else if (isDanger) {
        fill = hovered ? theme::kDangerHover : theme::kDangerBg;
        border = focused ? theme::kFocusRing : theme::kDangerBorder;
        text = theme::kDangerText;
    } else if (isToggleActive) {
        fill = hovered ? RGB(26, 68, 60) : theme::kAccentSoft;
        border = focused ? theme::kFocusRing : theme::kAccent;
        text = theme::kAccentText;
    } else {
        fill = pressed ? theme::kBgButtonDown : (hovered ? theme::kBgButtonHover : theme::kBgButton);
        border = focused ? theme::kFocusRing : (hovered ? theme::kTextMuted : theme::kBorderStrong);
        text = theme::kTextPrimary;
    }
    if (disabled) {
        fill = theme::kBgInput;
        border = theme::kBorder;
        text = theme::kTextMuted;
    }

    const HBRUSH parentBg = (mode_ == ViewMode::Session) ? brToolbar_ : brCard_;
    FillRect(dis.hDC, &dis.rcItem, parentBg);

    RECT rc = dis.rcItem;
    theme::fillRoundRect(
        dis.hDC, rc, static_cast<float>(theme::scaleDpi(7, dpi_)), fill, border, focused ? 1.5f : 1.0f);

    wchar_t caption[128]{};
    GetWindowTextW(dis.hwndItem, caption, static_cast<int>(std::size(caption)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, text);
    HFONT useFont = isPrimary ? fontBold_ : fontNormal_;
    HGDIOBJ oldFont = SelectObject(dis.hDC, useFont);
    DrawTextW(dis.hDC, caption, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis.hDC, oldFont);
}

void MainWindow::drawOwnerCheckbox(const DRAWITEMSTRUCT& dis)
{
    FillRect(dis.hDC, &dis.rcItem, brCard_);
    const int boxSz = theme::scaleDpi(18, dpi_);
    const int cy = (dis.rcItem.top + dis.rcItem.bottom) / 2;
    RECT box{dis.rcItem.left + 1, cy - boxSz / 2, dis.rcItem.left + 1 + boxSz, cy - boxSz / 2 + boxSz};

    const bool hovered = (hoveredControl_ == dis.hwndItem);
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const COLORREF fill = rememberChecked_ ? theme::kAccent : theme::kBgInput;
    const COLORREF border = focused ? theme::kFocusRing
        : (rememberChecked_ ? theme::kAccent : (hovered ? theme::kTextSecondary : theme::kBorderStrong));
    theme::fillRoundRect(dis.hDC, box, static_cast<float>(theme::scaleDpi(4, dpi_)), fill, border, focused ? 1.5f : 1.0f);

    if (rememberChecked_) {
        theme::drawCheckmark(dis.hDC, box, theme::kAccentInk, std::max(1.8f, static_cast<float>(theme::scaleDpi(2, dpi_))));
    }

    RECT textRc = dis.rcItem;
    textRc.left = box.right + theme::scaleDpi(9, dpi_);
    wchar_t caption[128]{};
    GetWindowTextW(dis.hwndItem, caption, static_cast<int>(std::size(caption)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, theme::kTextPrimary);
    HGDIOBJ oldFont = SelectObject(dis.hDC, fontNormal_);
    DrawTextW(dis.hDC, caption, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis.hDC, oldFont);
}

void MainWindow::drawOwnerProfileItem(const DRAWITEMSTRUCT& dis)
{
    if (dis.itemID == static_cast<UINT>(-1)) return;
    const size_t idx = static_cast<size_t>(dis.itemID);
    if (idx >= config_.profiles().size()) return;
    const auto& p = config_.profiles()[idx];
    const bool selected = (dis.itemState & ODS_SELECTED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;

    FillRect(dis.hDC, &dis.rcItem, brCard_);
    RECT card = dis.rcItem;
    InflateRect(&card, -theme::scaleDpi(1, dpi_), -theme::scaleDpi(3, dpi_));

    const COLORREF bg = selected ? theme::kBgSelected : theme::kBgInput;
    const COLORREF border = focused ? theme::kFocusRing : (selected ? theme::kAccent : theme::kBorder);
    theme::fillRoundRect(dis.hDC, card, static_cast<float>(theme::scaleDpi(8, dpi_)), bg, border, selected ? 1.3f : 1.0f);

    const bool isVnc = (p.kind == ProfileKind::DirectVnc);
    const int badgeW = theme::scaleDpi(44, dpi_);
    const int badgeH = theme::scaleDpi(20, dpi_);
    const int padX = theme::scaleDpi(10, dpi_);
    const int midY = (card.top + card.bottom) / 2;
    RECT badge{card.left + padX, midY - badgeH / 2, card.left + padX + badgeW, midY + badgeH / 2};
    theme::fillRoundRect(
        dis.hDC, badge, static_cast<float>(theme::scaleDpi(5, dpi_)),
        isVnc ? theme::kSkyBadgeBg : theme::kAccentSoft,
        isVnc ? theme::kSkyBadgeText : theme::kAccent, 1.0f);

    SetBkMode(dis.hDC, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dis.hDC, fontSmall_);
    SetTextColor(dis.hDC, isVnc ? theme::kSkyBadgeText : theme::kAccentText);
    DrawTextW(dis.hDC, isVnc ? L"VNC" : L"GUAC", -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    const int tx = badge.right + theme::scaleDpi(10, dpi_);
    RECT rTitle{tx, card.top + theme::scaleDpi(6, dpi_), card.right - padX, midY + theme::scaleDpi(2, dpi_)};
    RECT rSub{tx, midY + theme::scaleDpi(1, dpi_), card.right - padX, card.bottom - theme::scaleDpi(5, dpi_)};

    SelectObject(dis.hDC, fontBold_);
    SetTextColor(dis.hDC, theme::kTextPrimary);
    const std::wstring wName = toWide(p.name.empty() ? p.address : p.name);
    DrawTextW(dis.hDC, wName.c_str(), -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    SelectObject(dis.hDC, fontSmall_);
    SetTextColor(dis.hDC, theme::kTextSecondary);
    const std::wstring wAddr = toWide(p.address);
    DrawTextW(dis.hDC, wAddr.c_str(), -1, &rSub, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dis.hDC, oldFont);
}

void MainWindow::drawOwnerConnectionItem(const DRAWITEMSTRUCT& dis)
{
    if (dis.itemID == static_cast<UINT>(-1)) return;
    const size_t idx = static_cast<size_t>(dis.itemID);
    if (idx >= filteredConnections_.size()) return;
    const auto& c = filteredConnections_[idx];
    const bool selected = (dis.itemState & ODS_SELECTED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;

    FillRect(dis.hDC, &dis.rcItem, brCard_);
    RECT card = dis.rcItem;
    InflateRect(&card, -theme::scaleDpi(1, dpi_), -theme::scaleDpi(2, dpi_));

    const COLORREF bg = selected ? theme::kBgSelected : theme::kBgInput;
    const COLORREF border = focused ? theme::kFocusRing : (selected ? theme::kAccent : theme::kBorder);
    theme::fillRoundRect(dis.hDC, card, static_cast<float>(theme::scaleDpi(8, dpi_)), bg, border, selected ? 1.3f : 1.0f);

    const std::string proto = toLowerAscii(c.protocol);
    COLORREF bBg = theme::kAccentSoft;
    COLORREF bText = theme::kAccentText;
    if (proto == "rdp") {
        bBg = theme::kSkyBadgeBg;
        bText = theme::kSkyBadgeText;
    } else if (proto == "ssh" || proto == "telnet") {
        bBg = theme::kAmberBadgeBg;
        bText = theme::kAmberBadgeText;
    }

    const int badgeW = theme::scaleDpi(46, dpi_);
    const int badgeH = theme::scaleDpi(20, dpi_);
    const int padX = theme::scaleDpi(10, dpi_);
    const int midY = (card.top + card.bottom) / 2;
    RECT badge{card.left + padX, midY - badgeH / 2, card.left + padX + badgeW, midY + badgeH / 2};
    theme::fillRoundRect(dis.hDC, badge, static_cast<float>(theme::scaleDpi(5, dpi_)), bBg, bText, 1.0f);

    std::string upperProto = proto;
    for (char& ch : upperProto) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    SetBkMode(dis.hDC, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dis.hDC, fontSmall_);
    SetTextColor(dis.hDC, bText);
    DrawTextW(dis.hDC, toWide(upperProto).c_str(), -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT rTitle{badge.right + theme::scaleDpi(12, dpi_), card.top, card.right - padX, card.bottom};
    SelectObject(dis.hDC, fontNormal_);
    SetTextColor(dis.hDC, theme::kTextPrimary);
    std::string line = c.name;
    if (!c.groupPath.empty()) line += "   ·   " + c.groupPath;
    DrawTextW(dis.hDC, toWide(line).c_str(), -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dis.hDC, oldFont);
}

void MainWindow::refreshProfileList()
{
    SendMessageW(listProfiles_, LB_RESETCONTENT, 0, 0);
    int selectIdx = -1;
    const auto& profiles = config_.profiles();
    for (size_t i = 0; i < profiles.size(); ++i) {
        const auto& p = profiles[i];
        const std::wstring w = toWide(p.name.empty() ? p.address : p.name);
        SendMessageW(listProfiles_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
        if (p.id == selectedProfileId_) selectIdx = static_cast<int>(i);
    }
    if (selectIdx >= 0) {
        SendMessageW(listProfiles_, LB_SETCURSEL, static_cast<WPARAM>(selectIdx), 0);
    }
    if (mode_ == ViewMode::Launcher) {
        ShowWindow(listProfiles_, profiles.empty() ? SW_HIDE : SW_SHOW);
        ShowWindow(lblSidebarEmpty_, profiles.empty() ? SW_SHOW : SW_HIDE);
    }
    EnableWindow(btnDeleteProfile_, !profiles.empty());
    InvalidateRect(btnDeleteProfile_, nullptr, FALSE);
}

void MainWindow::loadProfileIntoEditor(const ServerProfile* p)
{
    if (!p) {
        setEditUtf8(editName_, "");
        setEditUtf8(editAddr_, "");
        setEditUtf8(editUser_, "");
        setEditUtf8(editPass_, "");
        rememberChecked_ = true;
        InvalidateRect(chkRemember_, nullptr, FALSE);
        setEditingKind(ProfileKind::Guacamole);
        return;
    }

    setEditUtf8(editName_, p->name);
    setEditUtf8(editAddr_, p->address);
    setEditUtf8(editUser_, p->username);
    setEditUtf8(editPass_, p->password);
    rememberChecked_ = p->rememberPassword;
    InvalidateRect(chkRemember_, nullptr, FALSE);
    setEditingKind(p->kind);
}

void MainWindow::saveEditorToProfile(bool createNew, ProfileKind forcedKind)
{
    if (createNew) {
        selectedProfileId_.clear();
        ServerProfile blank;
        blank.kind = forcedKind;
        loadProfileIntoEditor(&blank);
        setStatusText(forcedKind == ProfileKind::DirectVnc
                          ? "Enter your VNC host:port and optional password, then click Connect VNC."
                          : "Enter your Guacamole URL and credentials, then click Sign In.");
        SetFocus(editAddr_);
        return;
    }

    const std::string addr = trim(getEditUtf8(editAddr_));
    if (addr.empty()) {
        setStatusText("Please enter a server address first.", true);
        SetFocus(editAddr_);
        return;
    }

    ServerProfile p;
    p.id = selectedProfileId_.empty() ? generateProfileId() : selectedProfileId_;
    p.kind = editingKind_;
    p.name = trim(getEditUtf8(editName_));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = (editingKind_ == ProfileKind::DirectVnc) ? "" : trim(getEditUtf8(editUser_));
    p.password = getEditUtf8(editPass_);
    p.rememberPassword = rememberChecked_;

    config_.upsertProfile(p);
    selectedProfileId_ = p.id;
    config_.save(config_.activePath());
    refreshProfileList();
    setStatusText("Saved profile '" + p.name + "' to portable config.");
}

void MainWindow::deleteSelectedProfile()
{
    if (selectedProfileId_.empty()) return;
    const ServerProfile* p = config_.findProfile(selectedProfileId_);
    const std::string label = p ? p->name : selectedProfileId_;
    const std::wstring prompt = toWide("Remove saved server '" + label + "' from omg-desktop.json?");
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Delete Saved Server", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    config_.removeProfile(selectedProfileId_);
    config_.save(config_.activePath());
    selectedProfileId_.clear();
    refreshProfileList();
    if (!config_.profiles().empty()) {
        selectedProfileId_ = config_.profiles()[0].id;
        SendMessageW(listProfiles_, LB_SETCURSEL, 0, 0);
        loadProfileIntoEditor(&config_.profiles()[0]);
    } else {
        loadProfileIntoEditor(nullptr);
    }
    setStatusText("Removed server '" + label + "'.");
}

bool MainWindow::showMfaPromptDialog(
    const std::vector<GuacMfaField>& fields,
    std::vector<std::pair<std::string, std::string>>& outValues)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &mfaModalProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brCard_;
    wc.lpszClassName = kMfaDialogClass;
    RegisterClassExW(&wc);

    for (const auto& f : fields) {
        if (f.name == "username" || f.name == "password") continue;

        MfaModalState st;
        st.fieldName = f.name;
        st.font = fontNormal_;
        st.brBg = brCard_;
        st.brInput = brInput_;

        const int dw = theme::scaleDpi(380, dpi_);
        const int dh = theme::scaleDpi(170, dpi_);
        RECT prc{};
        GetWindowRect(hwnd_, &prc);
        const int dx = (prc.left + prc.right - dw) / 2;
        const int dy = (prc.top + prc.bottom - dh) / 2;

        HWND dlg = CreateWindowExW(
            WS_EX_DLGMODALFRAME, kMfaDialogClass, L"Two-Factor Verification",
            WS_POPUP | WS_CAPTION | WS_SYSMENU,
            dx, dy, dw, dh, hwnd_, nullptr, hInst_, &st);
        if (!dlg) return false;
        theme::applyDarkTitleBar(dlg);

        const int pad = theme::scaleDpi(16, dpi_);
        const std::wstring prompt = toWide("Enter verification code (" + f.name + "):");
        HWND lbl = CreateWindowExW(0, L"STATIC", prompt.c_str(), WS_CHILD | WS_VISIBLE,
                                   pad, pad, dw - pad * 2 - 16, theme::scaleDpi(22, dpi_), dlg, nullptr, hInst_, nullptr);
        st.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                  pad, pad + theme::scaleDpi(30, dpi_), dw - pad * 2 - 16, theme::scaleDpi(28, dpi_),
                                  dlg, nullptr, hInst_, nullptr);
        HWND okBtn = CreateWindowExW(0, L"BUTTON", L"Verify",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                     dw - pad - theme::scaleDpi(196, dpi_), dh - theme::scaleDpi(76, dpi_),
                                     theme::scaleDpi(86, dpi_), theme::scaleDpi(30, dpi_),
                                     dlg, reinterpret_cast<HMENU>(IDOK), hInst_, nullptr);
        HWND canBtn = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                      WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                      dw - pad - theme::scaleDpi(102, dpi_), dh - theme::scaleDpi(76, dpi_),
                                      theme::scaleDpi(86, dpi_), theme::scaleDpi(30, dpi_),
                                      dlg, reinterpret_cast<HMENU>(IDCANCEL), hInst_, nullptr);
        SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
        SendMessageW(st.edit, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
        SendMessageW(okBtn, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
        SendMessageW(canBtn, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);

        EnableWindow(hwnd_, FALSE);
        ShowWindow(dlg, SW_SHOW);
        SetFocus(st.edit);

        MSG msg{};
        while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(dlg, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        EnableWindow(hwnd_, TRUE);
        DestroyWindow(dlg);
        SetForegroundWindow(hwnd_);

        if (!st.accepted) return false;
        outValues.emplace_back(f.name, st.value);
    }
    return !outValues.empty();
}

void MainWindow::signInOrConnectSelected(const std::vector<std::pair<std::string, std::string>>& extraFields)
{
    saveEditorToProfile(false, editingKind_);
    ServerProfile* profile = config_.findProfile(selectedProfileId_);
    if (!profile) return;

    if (profile->kind == ProfileKind::DirectVnc) {
        launchDirectVnc(*profile);
        return;
    }

    if (authThread_.joinable()) {
        authThread_.join();
    }

    const ServerProfile snapshot = *profile;
    setStatusText("Signing in to " + snapshot.address + "...");
    EnableWindow(btnConnectProfile_, FALSE);
    InvalidateRect(btnConnectProfile_, nullptr, FALSE);

    authThread_ = std::thread([this, snapshot, extraFields]() {
        AsyncSignInResult res;
        res.profileId = snapshot.id;

        std::string probeErr;
        const std::string resolved = resolveGuacServerUrl(http_, snapshot.address, probeErr);
        if (resolved.empty()) {
            res.error = "Server probe failed: " + probeErr;
        } else {
            std::vector<std::pair<std::string, std::string>> fields = {
                {"username", snapshot.username},
                {"password", snapshot.password},
            };
            for (const auto& kv : extraFields) fields.push_back(kv);

            const auto loginRes = guacLogin(http_, resolved, fields);
            if (!loginRes.ok) {
                res.needsMoreInput = loginRes.needsMoreInput;
                res.expectedFields = loginRes.expectedFields;
                res.error = loginRes.errorMessage;
            } else {
                const auto treeRes = guacFetchConnections(http_, loginRes.session);
                if (!treeRes.ok) {
                    res.error = treeRes.errorMessage;
                } else {
                    res.ok = true;
                    res.auth = loginRes.session;
                    res.connections = treeRes.items;
                }
            }
        }

        if (!shuttingDown_.load()) {
            {
                std::lock_guard<std::mutex> lock(asyncMu_);
                pendingSignIn_ = std::move(res);
            }
            PostMessageW(hwnd_, WM_OMG_SIGNIN_DONE, 0, 0);
        }
    });
}

void MainWindow::onAsyncSignInComplete()
{
    EnableWindow(btnConnectProfile_, TRUE);
    InvalidateRect(btnConnectProfile_, nullptr, FALSE);

    AsyncSignInResult res;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        res = std::move(pendingSignIn_);
    }

    if (!res.ok) {
        if (res.needsMoreInput && !res.expectedFields.empty()) {
            std::vector<std::pair<std::string, std::string>> mfaFields;
            if (showMfaPromptDialog(res.expectedFields, mfaFields)) {
                signInOrConnectSelected(mfaFields);
                return;
            }
            setStatusText("Verification cancelled.", true);
            return;
        }
        setStatusText("Sign-in error: " + res.error, true);
        return;
    }

    activeAuth_ = std::move(res.auth);
    allConnections_ = std::move(res.connections);
    refreshConnectionList();

    char msg[160];
    std::snprintf(msg, sizeof(msg), "Signed in as %s — %zu connection(s). Double-click one or press Enter to connect.",
                  activeAuth_.username.c_str(), allConnections_.size());
    setStatusText(msg);
}

void MainWindow::refreshConnectionList()
{
    const std::string filter = toLowerAscii(trim(getEditUtf8(editFilter_)));
    filteredConnections_.clear();
    SendMessageW(listConns_, LB_RESETCONTENT, 0, 0);

    for (const auto& c : allConnections_) {
        const std::string hay = toLowerAscii(c.name + " " + c.protocol + " " + c.groupPath);
        if (!filter.empty() && hay.find(filter) == std::string::npos) continue;
        filteredConnections_.push_back(c);
        const std::wstring w = toWide(c.name);
        SendMessageW(listConns_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
    }
    const bool hasItems = !filteredConnections_.empty();
    if (hasItems) {
        SendMessageW(listConns_, LB_SETCURSEL, 0, 0);
    }
    EnableWindow(btnLaunchConn_, hasItems);
    InvalidateRect(btnLaunchConn_, nullptr, FALSE);
    if (mode_ == ViewMode::Launcher && editingKind_ == ProfileKind::Guacamole) {
        ShowWindow(listConns_, hasItems ? SW_SHOW : SW_HIDE);
        ShowWindow(lblConnsEmpty_, hasItems ? SW_HIDE : SW_SHOW);
        if (!hasItems) {
            SetWindowTextW(
                lblConnsEmpty_,
                allConnections_.empty()
                    ? L"Sign in to an Apache Guacamole server above to browse your remote desktops and shells."
                    : L"No connections match your search filter.");
        }
    }
}

SessionCallbacks MainWindow::makeSessionCallbacks()
{
    SessionCallbacks cbs;
    cbs.onStateChanged = [this](SessionState state, const std::string& msg) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingState_ = state;
            pendingStateMsg_ = msg;
        }
        PostMessageW(hwnd_, WM_OMG_SESSION_STATE, 0, 0);
    };
    cbs.onFrameReady = [this]() {
        if (!shuttingDown_.load()) {
            requestSessionRender();
        }
    };
    cbs.onClipboard = [this](const std::string& text) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingClipText_ = text;
        }
        PostMessageW(hwnd_, WM_OMG_CLIPBOARD_RX, 0, 0);
    };
    cbs.onDesktopName = [this](const std::string& name) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingDesktopName_ = name;
        }
        PostMessageW(hwnd_, WM_OMG_DESKTOP_NAME, 0, 0);
    };
    return cbs;
}

void MainWindow::launchSelectedGuacConnection()
{
    const LRESULT sel = SendMessageW(listConns_, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || static_cast<size_t>(sel) >= filteredConnections_.size()) {
        setStatusText("Select a connection from the list first.", true);
        return;
    }

    lastSessionKind_ = ProfileKind::Guacamole;
    lastGuacConn_ = filteredConnections_[static_cast<size_t>(sel)];

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + lastGuacConn_.name).c_str());

    RECT rc{};
    GetClientRect(canvasHwnd_, &rc);
    const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top));

    auto guac = std::make_unique<GuacSession>(http_, makeSessionCallbacks());
    guac->connect(
        activeAuth_.baseUrl,
        activeAuth_.authToken,
        lastGuacConn_.id,
        lastGuacConn_.dataSource,
        cw,
        ch,
        static_cast<int>(dpi_),
        config_.prefs().speedMode);
    session_ = std::move(guac);
}

void MainWindow::launchDirectVnc(const ServerProfile& profile)
{
    lastSessionKind_ = ProfileKind::DirectVnc;
    lastVncProfile_ = profile;

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + profile.name).c_str());

    auto vnc = std::make_unique<DirectVncSession>(makeSessionCallbacks());
    vnc->connect(profile.address, profile.password, config_.prefs().speedMode);
    session_ = std::move(vnc);
}

void MainWindow::reconnectCurrentSession()
{
    if (session_) {
        session_->disconnect();
        session_.reset();
    }
    if (lastSessionKind_ == ProfileKind::DirectVnc) {
        launchDirectVnc(lastVncProfile_);
    } else if (!lastGuacConn_.id.empty() && !activeAuth_.authToken.empty()) {
        RECT rc{};
        GetClientRect(canvasHwnd_, &rc);
        const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
        const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top));
        auto guac = std::make_unique<GuacSession>(http_, makeSessionCallbacks());
        guac->connect(
            activeAuth_.baseUrl,
            activeAuth_.authToken,
            lastGuacConn_.id,
            lastGuacConn_.dataSource,
            cw,
            ch,
            static_cast<int>(dpi_),
            config_.prefs().speedMode);
        session_ = std::move(guac);
    }
}

void MainWindow::disconnectToLauncher()
{
    KillTimer(hwnd_, kResizeDebounceTimerId);
    if (session_) {
        session_->disconnect();
        session_.reset();
    }
    switchMode(ViewMode::Launcher);
    setStatusText("Disconnected.");
}

void MainWindow::updateToolbarLabels()
{
    const auto& p = config_.prefs();
    SetWindowTextW(btnSpeedQuality_, p.speedMode ? L"Speed" : L"Quality");
    SetWindowTextW(
        btnCas_,
        p.casSharpness == 2 ? L"CAS: Max" : (p.casSharpness == 1 ? L"CAS: Crisp" : L"CAS: Off"));
    SetWindowTextW(btnCaptureKeys_, p.captureKeyboard ? L"Keys: Captured" : L"Keys: Normal");
    SetWindowTextW(btnScale_, p.scaleFit ? L"Fit" : L"1:1");
    HWND btns[] = {btnSpeedQuality_, btnCas_, btnCaptureKeys_, btnScale_};
    for (HWND b : btns) InvalidateRect(b, nullptr, FALSE);
}

void MainWindow::toggleFullscreen()
{
    if (!fullscreen_) {
        savedPlacement_.length = sizeof(savedPlacement_);
        GetWindowPlacement(hwnd_, &savedPlacement_);
        savedStyle_ = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);

        SetWindowLongPtrW(hwnd_, GWL_STYLE, savedStyle_ & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(
            hwnd_, HWND_TOP,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen_ = true;
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, savedStyle_);
        SetWindowPlacement(hwnd_, &savedPlacement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen_ = false;
    }

    const int showTb = (mode_ == ViewMode::Session && !fullscreen_) ? SW_SHOW : SW_HIDE;
    HWND tb[] = {
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnFullscreen_, lblSessionStats_,
    };
    for (HWND h : tb) ShowWindow(h, showTb);
    layoutControls();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::sendCtrlAltDel()
{
    if (!session_) return;
    session_->sendKey(keysym::ControlL, true);
    session_->sendKey(keysym::AltL, true);
    session_->sendKey(keysym::Delete, true);
    session_->sendKey(keysym::Delete, false);
    session_->sendKey(keysym::AltL, false);
    session_->sendKey(keysym::ControlL, false);
}

void MainWindow::handleMouseEvent(UINT msg, WPARAM, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_ || !canvasHwnd_) return;
    const int cx = GET_X_LPARAM(lParam);
    const int cy = GET_Y_LPARAM(lParam);
    int rx = 0, ry = 0;
    if (!renderer_.screenToRemote(cx, cy, rx, ry)) return;

    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        SetFocus(canvasHwnd_);
        SetCapture(canvasHwnd_);
        mouseButtonMask_ |= 1u;
        break;
    case WM_LBUTTONUP:
        mouseButtonMask_ &= ~1u;
        if (mouseButtonMask_ == 0) ReleaseCapture();
        break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        SetFocus(canvasHwnd_);
        SetCapture(canvasHwnd_);
        mouseButtonMask_ |= 2u;
        break;
    case WM_MBUTTONUP:
        mouseButtonMask_ &= ~2u;
        if (mouseButtonMask_ == 0) ReleaseCapture();
        break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        SetFocus(canvasHwnd_);
        SetCapture(canvasHwnd_);
        mouseButtonMask_ |= 4u;
        break;
    case WM_RBUTTONUP:
        mouseButtonMask_ &= ~4u;
        if (mouseButtonMask_ == 0) ReleaseCapture();
        break;
    default:
        break;
    }

    session_->sendPointer(rx, ry, mouseButtonMask_);
    // Coalesce cursor redraw asynchronously instead of blocking WM_MOUSEMOVE on VSync!
    requestSessionRender();
}

void MainWindow::handleWheelEvent(UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_ || !canvasHwnd_) return;
    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    ScreenToClient(canvasHwnd_, &pt);
    int rx = 0, ry = 0;
    if (!renderer_.screenToRemote(pt.x, pt.y, rx, ry)) return;

    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
    uint32_t bit = 0;
    if (msg == WM_MOUSEWHEEL) {
        bit = (delta > 0) ? 8u : 16u;
    } else {
        bit = (delta > 0) ? 64u : 32u;
    }
    session_->sendPointer(rx, ry, mouseButtonMask_ | bit);
    session_->sendPointer(rx, ry, mouseButtonMask_);
}

void MainWindow::handleKeyEvent(UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_) return;
    const bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
    const UINT vk = static_cast<UINT>(wParam);

    if (pressed && vk == VK_F11 && !config_.prefs().captureKeyboard) {
        toggleFullscreen();
        return;
    }
    if (pressed && fullscreen_ && vk == VK_SHIFT
        && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
        toggleFullscreen();
        return;
    }

    const UINT scanCode = static_cast<UINT>((lParam >> 16) & 0xFF);
    const bool extended = ((lParam >> 24) & 1) != 0;
    const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool capsLock = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
    const uint32_t sym = winVkToKeysym(vk, scanCode, extended, shiftDown, capsLock);
    if (sym != 0) {
        session_->sendKey(sym, pressed);
    }
}

void MainWindow::setStatusText(const std::string& text, bool isError)
{
    statusIsError_ = isError;
    if (lblStatus_) {
        SetWindowTextW(lblStatus_, toWide(text).c_str());
        InvalidateRect(lblStatus_, nullptr, TRUE);
    }
}

void MainWindow::requestSessionRender()
{
    if (!framePending_.exchange(true, std::memory_order_acq_rel)) {
        PostMessageW(hwnd_, WM_OMG_FRAME_READY, 0, 0);
    }
}

void MainWindow::renderSessionFrame()
{
    if (mode_ != ViewMode::Session || !session_ || !canvasHwnd_) return;
    renderer_.render(session_->framebuffer(), canvasHwnd_, 0);
}

void MainWindow::onAsyncSessionState()
{
    SessionState state = SessionState::Disconnected;
    std::string msg;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        state = pendingState_;
        msg = pendingStateMsg_;
    }

    if (mode_ == ViewMode::Session) {
        SetWindowTextW(lblSessionStats_, toWide(msg).c_str());
        if (state == SessionState::Error) {
            // Disconnect cleanly BEFORE pumping modal MessageBoxW (avoids re-entrancy!)
            disconnectToLauncher();
            setStatusText("Error: " + msg, true);
            MessageBoxW(hwnd_, toWide(msg).c_str(), L"OpenMobileGuac Connection Error", MB_OK | MB_ICONWARNING);
        }
    }
}

void MainWindow::onAsyncClipboardRemote()
{
    std::string text;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        text = pendingClipText_;
    }
    if (!text.empty() && config_.prefs().syncClipboard) {
        clipboard_.applyRemoteText(text);
    }
}

void MainWindow::onAsyncDesktopName()
{
    std::string name;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        name = pendingDesktopName_;
    }
    if (!name.empty() && mode_ == ViewMode::Session) {
        SetWindowTextW(hwnd_, toWide("OMG Desktop — " + name).c_str());
    }
}

bool MainWindow::promptTlsTrustFromWorker(
    const std::string& hostKey,
    const std::string& sha256Hex,
    bool isMismatch)
{
    if (shuttingDown_.load()) return false;
    std::unique_lock<std::mutex> lock(tlsMu_);
    tlsHostKey_ = hostKey;
    tlsFingerprint_ = sha256Hex;
    tlsMismatch_ = isMismatch;
    tlsRequestActive_ = true;
    tlsResponseReady_ = false;
    tlsAccepted_ = false;

    PostMessageW(hwnd_, WM_OMG_TLS_PROMPT, 0, 0);
    tlsCv_.wait(lock, [&] { return tlsResponseReady_ || shuttingDown_.load(); });
    const bool accepted = tlsAccepted_ && !shuttingDown_.load();
    tlsRequestActive_ = false;
    return accepted;
}

void MainWindow::handlePendingTlsPromptOnUi()
{
    std::string hostKey;
    std::string fp;
    bool mismatch = false;
    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        if (!tlsRequestActive_ || tlsResponseReady_) return;
        hostKey = tlsHostKey_;
        fp = tlsFingerprint_;
        mismatch = tlsMismatch_;
    }

    const std::string header = mismatch
        ? "WARNING: TLS certificate CHANGED for " + hostKey + "!\n\n"
        : "Untrusted / self-signed TLS certificate for " + hostKey + ".\n\n";
    const std::string body = header
        + "SHA-256 fingerprint:\n" + fp + "\n\n"
        + "Trust and pin this certificate in omg-desktop.json?";
    const int choice = MessageBoxW(
        hwnd_,
        toWide(body).c_str(),
        mismatch ? L"TLS Certificate Mismatch!" : L"Trust Server Certificate?",
        MB_YESNO | (mismatch ? MB_ICONWARNING : MB_ICONQUESTION) | MB_DEFBUTTON2);

    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        tlsAccepted_ = (choice == IDYES);
        tlsResponseReady_ = true;
    }
    tlsCv_.notify_all();
}

LRESULT MainWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi) {
            mmi->ptMinTrackSize.x = theme::scaleDpi(820, dpi_);
            mmi->ptMinTrackSize.y = theme::scaleDpi(540, dpi_);
        }
        return 0;
    }

    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (mis) {
            if (mis->CtlID == IDC_LIST_PROFILES) {
                mis->itemHeight = static_cast<UINT>(theme::scaleDpi(54, dpi_));
                return TRUE;
            }
            if (mis->CtlID == IDC_LIST_CONNS) {
                mis->itemHeight = static_cast<UINT>(theme::scaleDpi(46, dpi_));
                return TRUE;
            }
        }
        break;
    }

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            layoutControls();
        }
        return 0;

    case WM_DPICHANGED: {
        dpi_ = HIWORD(wParam);
        applyFonts();
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(
            hwnd_, nullptr,
            suggested->left, suggested->top,
            suggested->right - suggested->left, suggested->bottom - suggested->top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        layoutControls();
        return 0;
    }

    case WM_ERASEBKGND:
        return 1; // Double-buffered WM_PAINT owns background completely

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd_, &ps);
        if (mode_ == ViewMode::Launcher) {
            paintLauncherBackdrop(hdc);
        } else {
            paintSessionBackdrop(hdc);
        }
        EndPaint(hwnd_, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        // Clicking anywhere inside a rounded input card padding focuses its inner EDIT control!
        if (mode_ == ViewMode::Launcher) {
            const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const HWND edits[5] = {editName_, editAddr_, editUser_, editPass_, editFilter_};
            for (int i = 0; i < 5; ++i) {
                if (PtInRect(&rcInputBoxes_[i], pt) && IsWindowVisible(edits[i])) {
                    SetFocus(edits[i]);
                    return 0;
                }
            }
        }
        break;
    }

    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis) break;
        if (dis->CtlType == ODT_BUTTON) {
            drawOwnerButton(*dis);
            return TRUE;
        }
        if (dis->CtlID == IDC_LIST_PROFILES) {
            drawOwnerProfileItem(*dis);
            return TRUE;
        }
        if (dis->CtlID == IDC_LIST_CONNS) {
            drawOwnerConnectionItem(*dis);
            return TRUE;
        }
        break;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND ctrl = reinterpret_cast<HWND>(lParam);
        if (ctrl == lblStatus_) {
            SetTextColor(hdc, statusIsError_ ? theme::kDangerText : theme::kTextSecondary);
            SetBkColor(hdc, theme::kBgWindow);
            return reinterpret_cast<LRESULT>(brWindow_);
        }
        if (ctrl == lblSessionStats_) {
            SetTextColor(hdc, theme::kTextSecondary);
            SetBkColor(hdc, theme::kBgToolbar);
            return reinterpret_cast<LRESULT>(brToolbar_);
        }
        const bool isMuted = (ctrl == lblSidebarEmpty_ || ctrl == lblConnsEmpty_ || ctrl == lblPortable_);
        const bool isSecondary = (ctrl == lblBrandSub_ || ctrl == lblName_ || ctrl == lblAddr_
                                  || ctrl == lblUser_ || ctrl == lblPass_);
        SetTextColor(hdc, isMuted ? theme::kTextMuted : (isSecondary ? theme::kTextSecondary : theme::kTextPrimary));
        SetBkColor(hdc, theme::kBgCard);
        return reinterpret_cast<LRESULT>(brCard_);
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgInput);
        return reinterpret_cast<LRESULT>(brInput_);
    }

    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgCard);
        return reinterpret_cast<LRESULT>(brCard_);
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (id == IDC_EDIT_NAME || id == IDC_EDIT_ADDR || id == IDC_EDIT_USER
            || id == IDC_EDIT_PASS || id == IDC_EDIT_FILTER) {
            if (code == EN_SETFOCUS) {
                focusedEdit_ = reinterpret_cast<HWND>(lParam);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (code == EN_KILLFOCUS) {
                if (focusedEdit_ == reinterpret_cast<HWND>(lParam)) {
                    focusedEdit_ = nullptr;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            if (id == IDC_EDIT_FILTER && code == EN_CHANGE) {
                refreshConnectionList();
                return 0;
            }
            return 0;
        }

        if (id == IDC_LIST_PROFILES) {
            if (code == LBN_SELCHANGE) {
                const LRESULT sel = SendMessageW(listProfiles_, LB_GETCURSEL, 0, 0);
                if (sel != LB_ERR && static_cast<size_t>(sel) < config_.profiles().size()) {
                    const auto& p = config_.profiles()[static_cast<size_t>(sel)];
                    selectedProfileId_ = p.id;
                    loadProfileIntoEditor(&p);
                }
            } else if (code == LBN_DBLCLK) {
                signInOrConnectSelected();
            }
            return 0;
        }

        if (id == IDC_LIST_CONNS) {
            if (code == LBN_DBLCLK) launchSelectedGuacConnection();
            return 0;
        }

        if (code != BN_CLICKED && id != IDOK) {
            return 0;
        }

        switch (id) {
        case IDC_BTN_ADD_GUAC:
            saveEditorToProfile(true, ProfileKind::Guacamole);
            return 0;
        case IDC_BTN_ADD_VNC:
            saveEditorToProfile(true, ProfileKind::DirectVnc);
            return 0;
        case IDC_BTN_DEL_PROFILE:
            deleteSelectedProfile();
            return 0;
        case IDC_BTN_KIND_GUAC:
            setEditingKind(ProfileKind::Guacamole);
            return 0;
        case IDC_BTN_KIND_VNC:
            setEditingKind(ProfileKind::DirectVnc);
            return 0;
        case IDC_CHK_REMEMBER:
            rememberChecked_ = !rememberChecked_;
            InvalidateRect(chkRemember_, nullptr, FALSE);
            return 0;
        case IDC_BTN_SAVE_PROFILE:
            saveEditorToProfile(false, editingKind_);
            return 0;
        case IDC_BTN_CONNECT_PROFILE:
            signInOrConnectSelected();
            return 0;
        case IDC_BTN_LAUNCH_CONN:
            launchSelectedGuacConnection();
            return 0;

        // Session toolbar commands
        case IDC_TB_BACK:
            disconnectToLauncher();
            return 0;
        case IDC_TB_RECONNECT:
            reconnectCurrentSession();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_SPEED:
            config_.prefs().speedMode = !config_.prefs().speedMode;
            config_.save(config_.activePath());
            if (session_) session_->setSpeedMode(config_.prefs().speedMode);
            updateToolbarLabels();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAS:
            config_.prefs().casSharpness = (config_.prefs().casSharpness + 1) % 3;
            config_.save(config_.activePath());
            renderer_.setCasLevel(config_.prefs().casSharpness);
            updateToolbarLabels();
            requestSessionRender();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAPTURE:
            config_.prefs().captureKeyboard = !config_.prefs().captureKeyboard;
            config_.save(config_.activePath());
            syncKeyboardHookState();
            updateToolbarLabels();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_SCALE:
            config_.prefs().scaleFit = !config_.prefs().scaleFit;
            config_.save(config_.activePath());
            renderer_.setScaleFit(config_.prefs().scaleFit);
            updateToolbarLabels();
            requestSessionRender();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAD:
            sendCtrlAltDel();
            SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_FULLSCREEN:
            toggleFullscreen();
            SetFocus(canvasHwnd_);
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (mode_ == ViewMode::Session) {
            handleKeyEvent(msg, wParam, lParam);
            return 0;
        }
        break;

    case WM_CLIPBOARDUPDATE:
        clipboard_.onClipboardUpdate();
        return 0;

    case WM_TIMER:
        if (wParam == kStatsTimerId && mode_ == ViewMode::Session && session_ && !fullscreen_) {
            const auto st = session_->stats();
            char buf[160];
            if (st.remoteWidth > 0 && st.remoteHeight > 0) {
                std::snprintf(
                    buf, sizeof(buf), "%s  |  %.0f ms · %.0f fps  |  %dx%d",
                    st.codecLabel.c_str(), st.rttMs, st.fps, st.remoteWidth, st.remoteHeight);
            } else {
                std::snprintf(buf, sizeof(buf), "%s  |  Connecting...", st.codecLabel.c_str());
            }
            SetWindowTextW(lblSessionStats_, toWide(buf).c_str());
        } else if (wParam == kResizeDebounceTimerId) {
            KillTimer(hwnd_, kResizeDebounceTimerId);
            if (mode_ == ViewMode::Session && session_ && canvasHwnd_) {
                RECT crc{};
                GetClientRect(canvasHwnd_, &crc);
                const int cw = static_cast<int>(crc.right - crc.left);
                const int ch = static_cast<int>(crc.bottom - crc.top);
                if (cw >= 320 && ch >= 240) {
                    session_->sendResize(cw, ch, static_cast<int>(dpi_));
                }
            }
        }
        return 0;

    case WM_OMG_SIGNIN_DONE:
        onAsyncSignInComplete();
        return 0;

    case WM_OMG_SESSION_STATE:
        onAsyncSessionState();
        return 0;

    case WM_OMG_FRAME_READY:
        framePending_.store(false, std::memory_order_release);
        renderSessionFrame();
        return 0;

    case WM_OMG_CLIPBOARD_RX:
        onAsyncClipboardRemote();
        return 0;

    case WM_OMG_DESKTOP_NAME:
        onAsyncDesktopName();
        return 0;

    case WM_OMG_TLS_PROMPT:
        handlePendingTlsPromptOnUi();
        return 0;

    case WM_DESTROY: {
        shuttingDown_.store(true);
        {
            std::lock_guard<std::mutex> lock(tlsMu_);
            tlsResponseReady_ = true;
            tlsAccepted_ = false;
        }
        tlsCv_.notify_all();

        KillTimer(hwnd_, kStatsTimerId);
        KillTimer(hwnd_, kResizeDebounceTimerId);
        if (!fullscreen_) {
            RECT rc{};
            if (GetWindowRect(hwnd_, &rc) && dpi_ > 0) {
                // Persist logical 96-DPI dimensions so resizing across DPIs stays consistent
                config_.prefs().windowWidth = std::max(640, MulDiv(rc.right - rc.left, 96, static_cast<int>(dpi_)));
                config_.prefs().windowHeight = std::max(480, MulDiv(rc.bottom - rc.top, 96, static_cast<int>(dpi_)));
            }
        }
        config_.save(config_.activePath());
        if (session_) {
            session_->disconnect();
            session_.reset();
        }
        if (authThread_.joinable()) {
            authThread_.join();
        }
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace omg
