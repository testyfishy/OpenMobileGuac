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

constexpr UINT WM_OMG_SIGNIN_DONE = WM_APP + 1;
constexpr UINT WM_OMG_SESSION_STATE = WM_APP + 2;
constexpr UINT WM_OMG_FRAME_READY = WM_APP + 3;
constexpr UINT WM_OMG_CLIPBOARD_RX = WM_APP + 4;
constexpr UINT WM_OMG_DESKTOP_NAME = WM_APP + 5;
constexpr UINT WM_OMG_TLS_PROMPT = WM_APP + 6;

constexpr UINT_PTR kStatsTimerId = 1001;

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

constexpr int IDC_TB_BACK = 301;
constexpr int IDC_TB_RECONNECT = 302;
constexpr int IDC_TB_SPEED = 303;
constexpr int IDC_TB_CAS = 304;
constexpr int IDC_TB_CAPTURE = 305;
constexpr int IDC_TB_SCALE = 306;
constexpr int IDC_TB_CAD = 307;
constexpr int IDC_TB_FULLSCREEN = 308;

struct TlsPromptPayload {
    const std::string* hostKey = nullptr;
    const std::string* fingerprint = nullptr;
    bool isMismatch = false;
    bool accepted = false;
};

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

} // namespace

MainWindow::MainWindow() = default;

MainWindow::~MainWindow()
{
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

    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontMono_) DeleteObject(fontMono_);
    if (brWindow_) DeleteObject(brWindow_);
    if (brPanel_) DeleteObject(brPanel_);
    if (brSurface_) DeleteObject(brSurface_);
}

bool MainWindow::create(HINSTANCE hInst, int nCmdShow)
{
    hInst_ = hInst;
    config_.load(ConfigStore::defaultPortablePath());
    http_.setConfigStore(&config_);
    http_.setTlsTrustPrompt([this](const std::string& hostKey, const std::string& fp, bool isMismatch) {
        return promptTlsTrustOnUiThread(hostKey, fp, isMismatch);
    });

    brWindow_ = CreateSolidBrush(theme::kBgWindow);
    brPanel_ = CreateSolidBrush(theme::kBgPanel);
    brSurface_ = CreateSolidBrush(theme::kBgSurface);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &MainWindow::wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow_;
    wc.lpszClassName = kWndClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    WNDCLASSEXW cwc{};
    cwc.cbSize = sizeof(cwc);
    cwc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    cwc.lpfnWndProc = &MainWindow::canvasWndProc;
    cwc.hInstance = hInst_;
    cwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cwc.hbrBackground = brWindow_;
    cwc.lpszClassName = kCanvasClassName;
    if (!RegisterClassExW(&cwc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    const int w = config_.prefs().windowWidth;
    const int h = config_.prefs().windowHeight;
    hwnd_ = CreateWindowExW(
        0,
        kWndClassName,
        L"OpenMobileGuac Desktop",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, w, h,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) {
        return false;
    }

    dpi_ = GetDpiForWindow(hwnd_);
    theme::applyDarkTitleBar(hwnd_);
    createControls();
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
            // Allow Tab navigation between controls in Launcher mode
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
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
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
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::createControls()
{
    auto mkStatic = [&](const wchar_t* text) {
        return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
                               0, 0, 10, 10, hwnd_, nullptr, hInst_, nullptr);
    };
    auto mkBtn = [&](const wchar_t* text, int id) {
        return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                               0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };
    auto mkEdit = [&](int id, DWORD extraStyle = 0) {
        return CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
                               0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };

    // Launcher sidebar
    const std::wstring brandTitle = toWide(std::string("OpenMobileGuac Desktop v") + OMG_DESKTOP_VERSION);
    lblBrand_ = mkStatic(brandTitle.c_str());
    const std::wstring portLabel = config_.isPortableLocation()
        ? L"Portable mode · omg-desktop.json (DPAPI encrypted)"
        : L"Profile · %LOCALAPPDATA%\\OpenMobileGuac (DPAPI encrypted)";
    lblPortable_ = mkStatic(portLabel.c_str());

    listProfiles_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_PROFILES)), hInst_, nullptr);

    btnAddGuac_ = mkBtn(L"+ Guacamole", IDC_BTN_ADD_GUAC);
    btnAddVnc_ = mkBtn(L"+ Direct VNC", IDC_BTN_ADD_VNC);
    btnDeleteProfile_ = mkBtn(L"Delete", IDC_BTN_DEL_PROFILE);

    // Editor pane
    lblEditHeader_ = mkStatic(L"Server Profile");
    lblName_ = mkStatic(L"Label");
    editName_ = mkEdit(IDC_EDIT_NAME);
    lblAddr_ = mkStatic(L"Address (URL or host:5900)");
    editAddr_ = mkEdit(IDC_EDIT_ADDR);
    lblUser_ = mkStatic(L"Username");
    editUser_ = mkEdit(IDC_EDIT_USER);
    lblPass_ = mkStatic(L"Password");
    editPass_ = mkEdit(IDC_EDIT_PASS, ES_PASSWORD);
    chkRemember_ = CreateWindowExW(
        0, L"BUTTON", L"Remember password (Windows DPAPI encrypted)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_REMEMBER)), hInst_, nullptr);
    SendMessageW(chkRemember_, BM_SETCHECK, BST_CHECKED, 0);
    btnSaveProfile_ = mkBtn(L"Save Profile", IDC_BTN_SAVE_PROFILE);
    btnConnectProfile_ = mkBtn(L"Sign In / Connect", IDC_BTN_CONNECT_PROFILE);

    // Connections list (Guacamole)
    lblConnsHeader_ = mkStatic(L"Remote Connections (double-click to open)");
    editFilter_ = mkEdit(IDC_EDIT_FILTER);
    SendMessageW(editFilter_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Filter connections..."));
    listConns_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_CONNS)), hInst_, nullptr);
    btnLaunchConn_ = mkBtn(L"Open Selected Connection", IDC_BTN_LAUNCH_CONN);
    lblStatus_ = mkStatic(L"Ready — add your Apache Guacamole server or Direct VNC host to begin.");

    // Session toolbar controls (hidden in Launcher mode)
    btnBack_ = mkBtn(L"← Servers", IDC_TB_BACK);
    btnReconnect_ = mkBtn(L"Reconnect", IDC_TB_RECONNECT);
    btnSpeedQuality_ = mkBtn(L"Mode: Speed", IDC_TB_SPEED);
    btnCas_ = mkBtn(L"CAS: Crisp", IDC_TB_CAS);
    btnCaptureKeys_ = mkBtn(L"Keys: Normal", IDC_TB_CAPTURE);
    btnScale_ = mkBtn(L"Scale: Fit", IDC_TB_SCALE);
    btnCad_ = mkBtn(L"Ctrl+Alt+Del", IDC_TB_CAD);
    btnFullscreen_ = mkBtn(L"Fullscreen (F11)", IDC_TB_FULLSCREEN);
    lblSessionStats_ = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | SS_RIGHT | SS_CENTERIMAGE,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, nullptr);
    canvasHwnd_ = CreateWindowExW(
        0, kCanvasClassName, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);
}

void MainWindow::applyFonts()
{
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontMono_) DeleteObject(fontMono_);

    fontNormal_ = theme::createUiFont(dpi_, 10, FW_NORMAL);
    fontBold_ = theme::createUiFont(dpi_, 11, FW_SEMIBOLD);
    fontMono_ = CreateFontW(
        -MulDiv(9, static_cast<int>(dpi_), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    HWND normalCtrls[] = {
        lblPortable_, listProfiles_, btnAddGuac_, btnAddVnc_, btnDeleteProfile_,
        lblName_, editName_, lblAddr_, editAddr_, lblUser_, editUser_, lblPass_, editPass_,
        chkRemember_, btnSaveProfile_, btnConnectProfile_, editFilter_, listConns_, btnLaunchConn_, lblStatus_,
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_, btnScale_, btnCad_, btnFullscreen_,
    };
    for (HWND h : normalCtrls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    }
    HWND boldCtrls[] = {lblBrand_, lblEditHeader_, lblConnsHeader_};
    for (HWND h : boldCtrls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
    }
    if (lblSessionStats_) {
        SendMessageW(lblSessionStats_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);
    }
}

void MainWindow::switchMode(ViewMode mode)
{
    mode_ = mode;
    const int showLauncher = (mode == ViewMode::Launcher) ? SW_SHOW : SW_HIDE;
    const int showSession = (mode == ViewMode::Session && !fullscreen_) ? SW_SHOW : SW_HIDE;

    HWND launcherCtrls[] = {
        lblBrand_, lblPortable_, listProfiles_, btnAddGuac_, btnAddVnc_, btnDeleteProfile_,
        lblEditHeader_, lblName_, editName_, lblAddr_, editAddr_, lblUser_, editUser_, lblPass_, editPass_,
        chkRemember_, btnSaveProfile_, btnConnectProfile_, lblConnsHeader_, editFilter_, listConns_,
        btnLaunchConn_, lblStatus_,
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
        renderer_.initialize(canvasHwnd_, std::max(1, static_cast<int>(crc.right - crc.left)),
                             std::max(1, static_cast<int>(crc.bottom - crc.top)));
        kbHook_.setEnabled(config_.prefs().captureKeyboard);
        updateToolbarLabels();
        SetFocus(canvasHwnd_);
    } else {
        kbHook_.setEnabled(false);
        if (fullscreen_) {
            toggleFullscreen();
        }
        renderer_.shutdown();
        SetWindowTextW(hwnd_, L"OpenMobileGuac Desktop");
    }

    layoutControls();
    InvalidateRect(hwnd_, nullptr, TRUE);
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
        const int barH = fullscreen_ ? 0 : S(38);
        if (!fullscreen_) {
            int x = S(8);
            const int y = S(5);
            const int bh = S(28);
            const int gap = S(6);
            auto place = [&](HWND ctrl, int bw) {
                MoveWindow(ctrl, x, y, bw, bh, TRUE);
                x += bw + gap;
            };
            place(btnBack_, S(84));
            place(btnReconnect_, S(84));
            place(btnSpeedQuality_, S(104));
            place(btnCas_, S(92));
            place(btnCaptureKeys_, S(112));
            place(btnScale_, S(88));
            place(btnCad_, S(96));
            place(btnFullscreen_, S(118));
            const int remW = std::max(S(100), w - x - S(10));
            MoveWindow(lblSessionStats_, x, y, remW, bh, TRUE);
        }
        const int canvasH = std::max(1, h - barH);
        if (canvasHwnd_) {
            MoveWindow(canvasHwnd_, 0, barH, w, canvasH, TRUE);
        }
        renderer_.resizeSwapChain(w, canvasH);
        if (session_) {
            renderSessionFrame();
        }
        return;
    }

    // Launcher layout: Left sidebar (290px) + Right main area
    const int pad = S(16);
    const int gap = S(10);
    const int leftW = std::min(S(300), std::max(S(220), w / 3));
    const int statusH = S(26);

    MoveWindow(lblBrand_, pad, pad, leftW, S(24), TRUE);
    const int btnRowH = S(30);
    const int sideBtnY = h - pad - statusH - btnRowH - S(6);
    const int listTop = pad + S(32);
    const int listH = std::max(S(100), sideBtnY - listTop - gap);
    MoveWindow(listProfiles_, pad, listTop, leftW, listH, TRUE);

    const int bw3 = (leftW - gap * 2) / 3;
    MoveWindow(btnAddGuac_, pad, sideBtnY, bw3, btnRowH, TRUE);
    MoveWindow(btnAddVnc_, pad + bw3 + gap, sideBtnY, bw3, btnRowH, TRUE);
    MoveWindow(btnDeleteProfile_, pad + (bw3 + gap) * 2, sideBtnY, leftW - (bw3 + gap) * 2, btnRowH, TRUE);

    // Right column
    const int rx = pad + leftW + S(20);
    const int rw = std::max(S(320), w - rx - pad);
    int y = pad;

    MoveWindow(lblEditHeader_, rx, y, rw, S(24), TRUE);
    y += S(28);

    const int colGap = S(12);
    const int halfW = (rw - colGap) / 2;
    const int editH = S(28);
    const int lblH = S(18);

    MoveWindow(lblName_, rx, y, halfW, lblH, TRUE);
    MoveWindow(lblAddr_, rx + halfW + colGap, y, rw - halfW - colGap, lblH, TRUE);
    y += lblH + S(3);
    MoveWindow(editName_, rx, y, halfW, editH, TRUE);
    MoveWindow(editAddr_, rx + halfW + colGap, y, rw - halfW - colGap, editH, TRUE);
    y += editH + S(10);

    MoveWindow(lblUser_, rx, y, halfW, lblH, TRUE);
    MoveWindow(lblPass_, rx + halfW + colGap, y, rw - halfW - colGap, lblH, TRUE);
    y += lblH + S(3);
    MoveWindow(editUser_, rx, y, halfW, editH, TRUE);
    MoveWindow(editPass_, rx + halfW + colGap, y, rw - halfW - colGap, editH, TRUE);
    y += editH + S(10);

    MoveWindow(chkRemember_, rx, y, S(310), S(24), TRUE);
    const int actW = S(130);
    MoveWindow(btnSaveProfile_, rx + rw - actW * 2 - gap, y - S(2), actW, S(30), TRUE);
    MoveWindow(btnConnectProfile_, rx + rw - actW, y - S(2), actW, S(30), TRUE);
    y += S(40);

    MoveWindow(lblConnsHeader_, rx, y, rw - S(210), S(22), TRUE);
    MoveWindow(editFilter_, rx + rw - S(200), y - S(2), S(200), S(26), TRUE);
    y += S(30);

    const int launchBtnY = h - pad - statusH - S(34);
    const int connsH = std::max(S(80), launchBtnY - y - S(8));
    MoveWindow(listConns_, rx, y, rw, connsH, TRUE);
    MoveWindow(btnLaunchConn_, rx, launchBtnY, S(210), S(30), TRUE);
    MoveWindow(lblPortable_, rx + S(224), launchBtnY + S(5), std::max(S(100), rw - S(224)), S(22), TRUE);

    MoveWindow(lblStatus_, pad, h - statusH - S(6), w - pad * 2, statusH, TRUE);
}

void MainWindow::refreshProfileList()
{
    SendMessageW(listProfiles_, LB_RESETCONTENT, 0, 0);
    int selectIdx = -1;
    const auto& profiles = config_.profiles();
    for (size_t i = 0; i < profiles.size(); ++i) {
        const auto& p = profiles[i];
        const std::string tag = (p.kind == ProfileKind::DirectVnc) ? "[VNC]  " : "[Guac] ";
        const std::string label = tag + (p.name.empty() ? p.address : p.name);
        const std::wstring w = toWide(label);
        SendMessageW(listProfiles_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
        if (p.id == selectedProfileId_) {
            selectIdx = static_cast<int>(i);
        }
    }
    if (selectIdx >= 0) {
        SendMessageW(listProfiles_, LB_SETCURSEL, static_cast<WPARAM>(selectIdx), 0);
    }
}

void MainWindow::loadProfileIntoEditor(const ServerProfile* p)
{
    if (!p) {
        editingKind_ = ProfileKind::Guacamole;
        SetWindowTextW(lblEditHeader_, L"New Apache Guacamole Server");
        setEditUtf8(editName_, "");
        setEditUtf8(editAddr_, "");
        setEditUtf8(editUser_, "");
        setEditUtf8(editPass_, "");
        SendMessageW(chkRemember_, BM_SETCHECK, BST_CHECKED, 0);
        SetWindowTextW(btnConnectProfile_, L"Sign In");
        return;
    }

    editingKind_ = p->kind;
    SetWindowTextW(
        lblEditHeader_,
        (p->kind == ProfileKind::DirectVnc) ? L"Direct VNC Host (RFB 3.8)" : L"Apache Guacamole Server");
    setEditUtf8(editName_, p->name);
    setEditUtf8(editAddr_, p->address);
    setEditUtf8(editUser_, p->username);
    setEditUtf8(editPass_, p->password);
    SendMessageW(chkRemember_, BM_SETCHECK, p->rememberPassword ? BST_CHECKED : BST_UNCHECKED, 0);
    SetWindowTextW(
        btnConnectProfile_,
        (p->kind == ProfileKind::DirectVnc) ? L"Connect VNC" : L"Sign In");
}

void MainWindow::saveEditorToProfile(bool createNew, ProfileKind forcedKind)
{
    if (createNew) {
        selectedProfileId_.clear();
        editingKind_ = forcedKind;
        ServerProfile blank;
        blank.kind = forcedKind;
        blank.name = (forcedKind == ProfileKind::DirectVnc) ? "Dell Precision (VNC)" : "Home Guacamole";
        blank.address = (forcedKind == ProfileKind::DirectVnc) ? "192.168.1.50:5900" : "";
        loadProfileIntoEditor(&blank);
        setStatusText(forcedKind == ProfileKind::DirectVnc
                          ? "Enter your VNC host:port and optional password, then click Save or Connect VNC."
                          : "Enter your Guacamole URL and credentials, then click Save or Sign In.");
        SetFocus(editAddr_);
        return;
    }

    const std::string addr = trim(getEditUtf8(editAddr_));
    if (addr.empty()) {
        setStatusText("Please enter a server address first.");
        return;
    }

    ServerProfile p;
    p.id = selectedProfileId_.empty() ? generateProfileId() : selectedProfileId_;
    p.kind = editingKind_;
    p.name = trim(getEditUtf8(editName_));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = trim(getEditUtf8(editUser_));
    p.password = getEditUtf8(editPass_);
    p.rememberPassword = (SendMessageW(chkRemember_, BM_GETCHECK, 0, 0) == BST_CHECKED);

    config_.upsertProfile(p);
    selectedProfileId_ = p.id;
    config_.save(config_.activePath());
    refreshProfileList();
    setStatusText("Saved profile '" + p.name + "' to portable config.");
}

void MainWindow::deleteSelectedProfile()
{
    if (selectedProfileId_.empty()) return;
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
    setStatusText("Profile removed.");
}

void MainWindow::signInOrConnectSelected()
{
    saveEditorToProfile(false, editingKind_);
    ServerProfile* profile = config_.findProfile(selectedProfileId_);
    if (!profile) return;

    if (profile->kind == ProfileKind::DirectVnc) {
        launchDirectVnc(*profile);
        return;
    }

    // Apache Guacamole background sign-in + connection tree fetch
    if (authThread_.joinable()) {
        authThread_.join();
    }

    const ServerProfile snapshot = *profile;
    setStatusText("Connecting to " + snapshot.address + "...");
    EnableWindow(btnConnectProfile_, FALSE);

    authThread_ = std::thread([this, snapshot]() {
        AsyncSignInResult res;
        res.profileId = snapshot.id;

        std::string probeErr;
        const std::string resolved = resolveGuacServerUrl(http_, snapshot.address, probeErr);
        if (resolved.empty()) {
            res.error = "Server probe failed: " + probeErr;
        } else {
            const auto loginRes = guacLogin(
                http_,
                resolved,
                {{"username", snapshot.username}, {"password", snapshot.password}});
            if (!loginRes.ok) {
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

        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingSignIn_ = std::move(res);
        }
        PostMessageW(hwnd_, WM_OMG_SIGNIN_DONE, 0, 0);
    });
}

void MainWindow::onAsyncSignInComplete()
{
    EnableWindow(btnConnectProfile_, TRUE);
    AsyncSignInResult res;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        res = std::move(pendingSignIn_);
    }

    if (!res.ok) {
        setStatusText("Sign-in error: " + res.error);
        return;
    }

    activeAuth_ = std::move(res.auth);
    allConnections_ = std::move(res.connections);
    refreshConnectionList();

    char msg[160];
    std::snprintf(msg, sizeof(msg), "Signed in as %s — %zu connection(s) available. Double-click one to connect.",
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
        if (!filter.empty() && hay.find(filter) == std::string::npos) {
            continue;
        }
        filteredConnections_.push_back(c);
        std::string proto = c.protocol;
        for (char& ch : proto) {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        }
        std::string label = "[" + proto + "]  " + c.name;
        if (!c.groupPath.empty()) {
            label += "   (" + c.groupPath + ")";
        }
        const std::wstring w = toWide(label);
        SendMessageW(listConns_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
    }
    if (!filteredConnections_.empty()) {
        SendMessageW(listConns_, LB_SETCURSEL, 0, 0);
    }
}

void MainWindow::launchSelectedGuacConnection()
{
    const LRESULT sel = SendMessageW(listConns_, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || static_cast<size_t>(sel) >= filteredConnections_.size()) {
        setStatusText("Select a connection from the list first.");
        return;
    }

    lastSessionKind_ = ProfileKind::Guacamole;
    lastGuacConn_ = filteredConnections_[static_cast<size_t>(sel)];

    SessionCallbacks cbs;
    cbs.onStateChanged = [this](SessionState state, const std::string& msg) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingState_ = state;
            pendingStateMsg_ = msg;
        }
        PostMessageW(hwnd_, WM_OMG_SESSION_STATE, 0, 0);
    };
    cbs.onFrameReady = [this]() {
        if (!framePending_) {
            framePending_ = true;
            PostMessageW(hwnd_, WM_OMG_FRAME_READY, 0, 0);
        }
    };
    cbs.onClipboard = [this](const std::string& text) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingClipText_ = text;
        }
        PostMessageW(hwnd_, WM_OMG_CLIPBOARD_RX, 0, 0);
    };
    cbs.onDesktopName = [this](const std::string& name) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingDesktopName_ = name;
        }
        PostMessageW(hwnd_, WM_OMG_DESKTOP_NAME, 0, 0);
    };

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + lastGuacConn_.name).c_str());

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top - theme::scaleDpi(38, dpi_)));

    auto guac = std::make_unique<GuacSession>(http_, std::move(cbs));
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

    SessionCallbacks cbs;
    cbs.onStateChanged = [this](SessionState state, const std::string& msg) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingState_ = state;
            pendingStateMsg_ = msg;
        }
        PostMessageW(hwnd_, WM_OMG_SESSION_STATE, 0, 0);
    };
    cbs.onFrameReady = [this]() {
        if (!framePending_) {
            framePending_ = true;
            PostMessageW(hwnd_, WM_OMG_FRAME_READY, 0, 0);
        }
    };
    cbs.onClipboard = [this](const std::string& text) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingClipText_ = text;
        }
        PostMessageW(hwnd_, WM_OMG_CLIPBOARD_RX, 0, 0);
    };
    cbs.onDesktopName = [this](const std::string& name) {
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingDesktopName_ = name;
        }
        PostMessageW(hwnd_, WM_OMG_DESKTOP_NAME, 0, 0);
    };

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + profile.name).c_str());

    auto vnc = std::make_unique<DirectVncSession>(std::move(cbs));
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
        // Re-launch directly using saved connection info
        SessionCallbacks cbs;
        cbs.onStateChanged = [this](SessionState state, const std::string& msg) {
            {
                std::lock_guard<std::mutex> lock(asyncMu_);
                pendingState_ = state;
                pendingStateMsg_ = msg;
            }
            PostMessageW(hwnd_, WM_OMG_SESSION_STATE, 0, 0);
        };
        cbs.onFrameReady = [this]() {
            if (!framePending_) {
                framePending_ = true;
                PostMessageW(hwnd_, WM_OMG_FRAME_READY, 0, 0);
            }
        };
        cbs.onClipboard = [this](const std::string& text) {
            {
                std::lock_guard<std::mutex> lock(asyncMu_);
                pendingClipText_ = text;
            }
            PostMessageW(hwnd_, WM_OMG_CLIPBOARD_RX, 0, 0);
        };
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
        const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top - theme::scaleDpi(38, dpi_)));
        auto guac = std::make_unique<GuacSession>(http_, std::move(cbs));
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
    SetWindowTextW(btnSpeedQuality_, p.speedMode ? L"Mode: Speed" : L"Mode: Quality");
    SetWindowTextW(
        btnCas_,
        p.casSharpness == 2 ? L"CAS: Max" : (p.casSharpness == 1 ? L"CAS: Crisp" : L"CAS: Off"));
    SetWindowTextW(btnCaptureKeys_, p.captureKeyboard ? L"Keys: Captured" : L"Keys: Normal");
    SetWindowTextW(btnScale_, p.scaleFit ? L"Scale: Fit" : L"Scale: 1:1");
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
            hwnd_,
            HWND_TOP,
            mi.rcMonitor.left,
            mi.rcMonitor.top,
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
        SetFocus(canvasHwnd_);
        mouseButtonMask_ |= 2u;
        break;
    case WM_MBUTTONUP:
        mouseButtonMask_ &= ~2u;
        break;
    case WM_RBUTTONDOWN:
        SetFocus(canvasHwnd_);
        mouseButtonMask_ |= 4u;
        break;
    case WM_RBUTTONUP:
        mouseButtonMask_ &= ~4u;
        break;
    default:
        break;
    }

    session_->sendPointer(rx, ry, mouseButtonMask_);
    renderSessionFrame();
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
        bit = (delta > 0) ? 8u : 16u; // Up / Down
    } else {
        bit = (delta > 0) ? 64u : 32u; // Right / Left
    }
    session_->sendPointer(rx, ry, mouseButtonMask_ | bit);
    session_->sendPointer(rx, ry, mouseButtonMask_);
}

void MainWindow::handleKeyEvent(UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_) return;
    const bool pressed = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
    const UINT vk = static_cast<UINT>(wParam);

    // Local F11 toggles fullscreen cleanly (unless Capture Keys is enabled)
    if (pressed && vk == VK_F11 && !config_.prefs().captureKeyboard) {
        toggleFullscreen();
        return;
    }
    // Ctrl+Alt+Shift toggles fullscreen toolbar back in fullscreen mode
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

void MainWindow::setStatusText(const std::string& text)
{
    if (lblStatus_) {
        SetWindowTextW(lblStatus_, toWide(text).c_str());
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
            MessageBoxW(hwnd_, toWide(msg).c_str(), L"OpenMobileGuac Connection Error", MB_OK | MB_ICONWARNING);
            disconnectToLauncher();
            setStatusText("Error: " + msg);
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

bool MainWindow::promptTlsTrustOnUiThread(
    const std::string& hostKey,
    const std::string& sha256Hex,
    bool isMismatch)
{
    TlsPromptPayload payload{&hostKey, &sha256Hex, isMismatch, false};
    SendMessageW(hwnd_, WM_OMG_TLS_PROMPT, 0, reinterpret_cast<LPARAM>(&payload));
    return payload.accepted;
}

LRESULT MainWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_SIZE:
        layoutControls();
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

    case WM_PAINT: {
        if (mode_ == ViewMode::Session && session_) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            EndPaint(hwnd_, &ps);
            renderSessionFrame();
            return 0;
        }
        break;
    }

    case WM_ERASEBKGND:
        if (mode_ == ViewMode::Session && renderer_.isHardwareAccelerated()) {
            return 1; // D3D11 owns the background — zero flicker
        }
        break;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgWindow);
        return reinterpret_cast<LRESULT>(brWindow_);
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgSurface);
        return reinterpret_cast<LRESULT>(brSurface_);
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        switch (id) {
        case IDC_LIST_PROFILES:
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
        case IDC_BTN_ADD_GUAC:
            saveEditorToProfile(true, ProfileKind::Guacamole);
            return 0;
        case IDC_BTN_ADD_VNC:
            saveEditorToProfile(true, ProfileKind::DirectVnc);
            return 0;
        case IDC_BTN_DEL_PROFILE:
            deleteSelectedProfile();
            return 0;
        case IDC_BTN_SAVE_PROFILE:
            saveEditorToProfile(false, editingKind_);
            return 0;
        case IDC_BTN_CONNECT_PROFILE:
            signInOrConnectSelected();
            return 0;
        case IDC_EDIT_FILTER:
            if (code == EN_CHANGE) refreshConnectionList();
            return 0;
        case IDC_LIST_CONNS:
            if (code == LBN_DBLCLK) launchSelectedGuacConnection();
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
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_SPEED:
            config_.prefs().speedMode = !config_.prefs().speedMode;
            config_.save(config_.activePath());
            if (session_) session_->setSpeedMode(config_.prefs().speedMode);
            updateToolbarLabels();
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_CAS:
            config_.prefs().casSharpness = (config_.prefs().casSharpness + 1) % 3;
            config_.save(config_.activePath());
            renderer_.setCasLevel(config_.prefs().casSharpness);
            updateToolbarLabels();
            renderSessionFrame();
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_CAPTURE:
            config_.prefs().captureKeyboard = !config_.prefs().captureKeyboard;
            config_.save(config_.activePath());
            kbHook_.setEnabled(config_.prefs().captureKeyboard);
            updateToolbarLabels();
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_SCALE:
            config_.prefs().scaleFit = !config_.prefs().scaleFit;
            config_.save(config_.activePath());
            renderer_.setScaleFit(config_.prefs().scaleFit);
            updateToolbarLabels();
            renderSessionFrame();
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_CAD:
            sendCtrlAltDel();
            SetFocus(hwnd_);
            return 0;
        case IDC_TB_FULLSCREEN:
            toggleFullscreen();
            SetFocus(hwnd_);
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        handleMouseEvent(msg, wParam, lParam);
        return 0;

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        handleWheelEvent(msg, wParam, lParam);
        return 0;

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
                    buf, sizeof(buf), "%s  |  %.0f ms  ·  %.0f fps  |  %dx%d",
                    st.codecLabel.c_str(), st.rttMs, st.fps, st.remoteWidth, st.remoteHeight);
            } else {
                std::snprintf(buf, sizeof(buf), "%s  |  Connecting...", st.codecLabel.c_str());
            }
            SetWindowTextW(lblSessionStats_, toWide(buf).c_str());
        }
        return 0;

    case WM_OMG_SIGNIN_DONE:
        onAsyncSignInComplete();
        return 0;

    case WM_OMG_SESSION_STATE:
        onAsyncSessionState();
        return 0;

    case WM_OMG_FRAME_READY:
        framePending_ = false;
        renderSessionFrame();
        return 0;

    case WM_OMG_CLIPBOARD_RX:
        onAsyncClipboardRemote();
        return 0;

    case WM_OMG_DESKTOP_NAME:
        onAsyncDesktopName();
        return 0;

    case WM_OMG_TLS_PROMPT: {
        auto* p = reinterpret_cast<TlsPromptPayload*>(lParam);
        if (p && p->hostKey && p->fingerprint) {
            const std::string header = p->isMismatch
                ? "WARNING: TLS certificate CHANGED for " + *p->hostKey + "!\n\n"
                : "Untrusted / self-signed TLS certificate for " + *p->hostKey + ".\n\n";
            const std::string body = header
                + "SHA-256 fingerprint:\n" + *p->fingerprint + "\n\n"
                + "Trust and pin this certificate in omg-desktop.json?";
            const int choice = MessageBoxW(
                hwnd_,
                toWide(body).c_str(),
                p->isMismatch ? L"TLS Certificate Mismatch!" : L"Trust Server Certificate?",
                MB_YESNO | (p->isMismatch ? MB_ICONWARNING : MB_ICONQUESTION) | MB_DEFBUTTON2);
            p->accepted = (choice == IDYES);
        }
        return 0;
    }

    case WM_DESTROY: {
        KillTimer(hwnd_, kStatsTimerId);
        if (!fullscreen_) {
            RECT rc{};
            if (GetWindowRect(hwnd_, &rc)) {
                config_.prefs().windowWidth = std::max(640, static_cast<int>(rc.right - rc.left));
                config_.prefs().windowHeight = std::max(480, static_cast<int>(rc.bottom - rc.top));
            }
        }
        config_.save(config_.activePath());
        if (session_) {
            session_->disconnect();
            session_.reset();
        }
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace omg
