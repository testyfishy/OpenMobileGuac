#include "ui/MainWindow.h"

#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/GuacStatus.h"
#include "core/Keysyms.h"
#include "core/SecureString.h"
#include "core/Utf8.h"
#include "net/GuacSession.h"
#include "net/RfbClient.h"
#include "ui/Theme.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <iterator>

namespace omg {

namespace {

constexpr wchar_t kWndClassName[] = L"OMGDesktopMainWindowClass";
constexpr wchar_t kCanvasClassName[] = L"OMGDesktopCanvasClass";
constexpr wchar_t kOverlayClassName[] = L"OMGDesktopOverlayClass";
constexpr wchar_t kDiagWndClassName[] = L"OMGDesktopDiagWindowClass";
constexpr wchar_t kCredDialogClass[] = L"OMGDesktopCredDialogClass";
constexpr wchar_t kConfirmDialogClass[] = L"OMGDesktopConfirmDialogClass";
constexpr wchar_t kServerEditorDialogClass[] = L"OMGDesktopServerEditorDialogClass";
constexpr wchar_t kSettingsDialogClass[] = L"OMGDesktopSettingsDialogClass";

constexpr UINT WM_OMG_SIGNIN_DONE = WM_APP + 1;
constexpr UINT WM_OMG_SESSION_STATE = WM_APP + 2;
constexpr UINT WM_OMG_FRAME_READY = WM_APP + 3;
constexpr UINT WM_OMG_CLIPBOARD_RX = WM_APP + 4;
constexpr UINT WM_OMG_DESKTOP_NAME = WM_APP + 5;
constexpr UINT WM_OMG_TLS_PROMPT = WM_APP + 6;
constexpr UINT WM_OMG_REQUIRED_PROMPT = WM_APP + 7;

constexpr UINT_PTR kStatsTimerId = 1001;
constexpr UINT_PTR kResizeDebounceTimerId = 1002;
constexpr UINT_PTR kOverlayAnimTimerId = 1003;
constexpr UINT_PTR kHoverSubclassId = 42;

// State A — Onboarding control IDs
constexpr int IDC_OB_KIND_GUAC = 151;
constexpr int IDC_OB_KIND_VNC = 152;
constexpr int IDC_OB_EDIT_NAME = 153;
constexpr int IDC_OB_EDIT_ADDR = 154;
constexpr int IDC_OB_EDIT_USER = 155;
constexpr int IDC_OB_EDIT_PASS = 156;
constexpr int IDC_OB_PASS_TOGGLE = 157;
constexpr int IDC_OB_CHK_REMEMBER = 158;
constexpr int IDC_OB_BTN_PRIMARY = 159;

// State B — Everyday Launcher control IDs
constexpr int IDC_LIST_PROFILES = 201;
constexpr int IDC_BTN_ADD_SERVER = 202;
constexpr int IDC_BTN_SETTINGS = 203;
constexpr int IDC_EDIT_FILTER = 212;
constexpr int IDC_LIST_CONNS = 213;
constexpr int IDC_BTN_LAUNCH_CONN = 214;
constexpr int IDC_BTN_RIGHT_REFRESH = 215;
constexpr int IDC_BTN_RIGHT_EDIT = 216;
constexpr int IDC_BTN_LAUNCHER_LOG = 217;
constexpr int IDC_BTN_VNC_CONNECT = 218;
constexpr int IDC_BTN_VNC_EDIT = 219;

// Session toolbar control IDs
constexpr int IDC_TB_BACK = 301;
constexpr int IDC_TB_RECONNECT = 302;
constexpr int IDC_TB_SPEED = 303;
constexpr int IDC_TB_CAS = 304;
constexpr int IDC_TB_CAPTURE = 305;
constexpr int IDC_TB_SCALE = 306;
constexpr int IDC_TB_CAD = 307;
constexpr int IDC_TB_LOG = 308;
constexpr int IDC_TB_FULLSCREEN = 309;
constexpr int IDC_TB_STATS = 310;

// In-session overlay button IDs
constexpr int IDC_OV_RETRY = 401;
constexpr int IDC_OV_LOG = 402;
constexpr int IDC_OV_CANCEL = 403;
constexpr int IDC_OV_BACK = 404;

// Diagnostics window control IDs
constexpr int IDC_DIAG_EDIT = 501;
constexpr int IDC_DIAG_HIDE_HOSTS = 502;
constexpr int IDC_DIAG_COPY = 503;
constexpr int IDC_DIAG_CLEAR = 504;

// Dark credential modal dynamic IDs
constexpr int IDC_DLG_REMEMBER = 601;
constexpr int IDC_DLG_FIELD_BASE = 700;
constexpr int IDC_DLG_TOGGLE_BASE = 800;

// Dark Server Editor modal control IDs
constexpr int IDC_SE_KIND_GUAC = 901;
constexpr int IDC_SE_KIND_VNC = 902;
constexpr int IDC_SE_EDIT_NAME = 903;
constexpr int IDC_SE_EDIT_ADDR = 904;
constexpr int IDC_SE_EDIT_USER = 905;
constexpr int IDC_SE_EDIT_PASS = 906;
constexpr int IDC_SE_PASS_TOGGLE = 907;
constexpr int IDC_SE_CHK_REMEMBER = 908;
constexpr int IDC_SE_BTN_DELETE = 909;

// Dark Settings modal control IDs
constexpr int IDC_SET_ADD_SERVER = 951;
constexpr int IDC_SET_EDIT_SERVER = 952;
constexpr int IDC_SET_DEL_SERVER = 953;
constexpr int IDC_SET_CHK_SPEED = 954;
constexpr int IDC_SET_CAS_OFF = 955;
constexpr int IDC_SET_CAS_CRISP = 956;
constexpr int IDC_SET_CAS_MAX = 957;
constexpr int IDC_SET_CHK_FIT = 958;
constexpr int IDC_SET_CHK_CLIP = 959;
constexpr int IDC_SET_CHK_CAPTURE = 960;
constexpr int IDC_SET_OPEN_LOG = 961;
constexpr int IDC_SET_CLEAR_ALL = 962;

std::string getEditUtf8(HWND edit)
{
    if (!edit || !IsWindow(edit)) return {};
    const int len = GetWindowTextLengthW(edit);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len + 1), L'\0');
    GetWindowTextW(edit, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    std::string utf8 = toUtf8(buf);
    secureWipeWString(buf);
    return utf8;
}

void setEditUtf8(HWND edit, std::string_view text)
{
    if (!edit || !IsWindow(edit)) return;
    std::wstring w = toWide(text);
    SetWindowTextW(edit, w.c_str());
    secureWipeWString(w);
}

void wipeEditControl(HWND edit) noexcept
{
    if (!edit || !IsWindow(edit)) return;
    const int len = GetWindowTextLengthW(edit);
    if (len > 0) {
        std::wstring zeros(static_cast<size_t>(len), L' ');
        SetWindowTextW(edit, zeros.c_str());
        secureWipeWString(zeros);
    }
    SetWindowTextW(edit, L"");
}

std::string generateProfileId()
{
    return "srv-" + csprngHex(8);
}

bool copyUtf8ToClipboard(HWND owner, const std::string& utf8)
{
    const std::wstring w = toWide(utf8);
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hMem);
    if (dst) {
        std::memcpy(dst, w.c_str(), bytes);
        GlobalUnlock(hMem);
        if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
            GlobalFree(hMem);
            CloseClipboard();
            return false;
        }
    } else {
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

std::string stripTrailingNewlines(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    return s;
}

bool isHttpUrl(std::string_view url) noexcept
{
    return url.size() >= 7
        && (url[0] == 'h' || url[0] == 'H')
        && (url[1] == 't' || url[1] == 'T')
        && (url[2] == 't' || url[2] == 'T')
        && (url[3] == 'p' || url[3] == 'P')
        && url[4] == ':' && url[5] == '/' && url[6] == '/';
}

std::string formatLogTimestamp(int64_t ms)
{
    const std::time_t secs = static_cast<std::time_t>(ms / 1000);
    const int remMs = static_cast<int>(std::abs(ms % 1000));
    std::tm tmBuf{};
    localtime_s(&tmBuf, &secs);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
                  tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec, remMs);
    return buf;
}

const char* logLevelTag(LogLevel lvl) noexcept
{
    switch (lvl) {
    case LogLevel::Warn: return "WARN ";
    case LogLevel::Error: return "ERROR";
    default: return "INFO ";
    }
}

void drawModalCheckbox(
    const DRAWITEMSTRUCT& dis,
    UINT dpi,
    HFONT fontNormal,
    HBRUSH brParent,
    bool checked,
    bool hovered)
{
    FillRect(dis.hDC, &dis.rcItem, brParent);
    const int boxSz = theme::scaleDpi(18, dpi);
    const int cy = (dis.rcItem.top + dis.rcItem.bottom) / 2;
    RECT box{dis.rcItem.left + 1, cy - boxSz / 2, dis.rcItem.left + 1 + boxSz, cy - boxSz / 2 + boxSz};
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const COLORREF fill = checked ? theme::kAccent : theme::kBgInput;
    const COLORREF border = focused ? theme::kFocusRing
        : (checked ? theme::kAccent : (hovered ? theme::kTextSecondary : theme::kBorderStrong));
    theme::fillRoundRect(dis.hDC, box, static_cast<float>(theme::scaleDpi(4, dpi)), fill, border, focused ? 1.5f : 1.0f);
    if (checked) {
        theme::drawCheckmark(dis.hDC, box, theme::kAccentInk, std::max(1.8f, static_cast<float>(theme::scaleDpi(2, dpi))));
    }
    RECT tr = dis.rcItem;
    tr.left = box.right + theme::scaleDpi(9, dpi);
    wchar_t cap[128]{};
    GetWindowTextW(dis.hwndItem, cap, static_cast<int>(std::size(cap)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, theme::kTextPrimary);
    HGDIOBJ oldF = SelectObject(dis.hDC, fontNormal);
    DrawTextW(dis.hDC, cap, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis.hDC, oldF);
}

void drawModalButton(
    const DRAWITEMSTRUCT& dis,
    UINT dpi,
    HFONT fontNormal,
    HFONT fontBold,
    HBRUSH brParent,
    bool isPrimary,
    bool isDanger,
    bool isToggleActive,
    bool hovered)
{
    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis.itemState & ODS_DISABLED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;

    FillRect(dis.hDC, &dis.rcItem, brParent);
    COLORREF fill = theme::kBgButton;
    COLORREF border = theme::kBorderStrong;
    COLORREF text = theme::kTextPrimary;

    if (disabled) {
        fill = theme::kBgInput;
        border = theme::kBorder;
        text = theme::kTextMuted;
    } else if (isPrimary) {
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
    }

    RECT rc = dis.rcItem;
    theme::fillRoundRect(dis.hDC, rc, static_cast<float>(theme::scaleDpi(7, dpi)), fill, border, focused ? 1.5f : 1.0f);
    wchar_t cap[96]{};
    GetWindowTextW(dis.hwndItem, cap, static_cast<int>(std::size(cap)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, text);
    HGDIOBJ oldF = SelectObject(dis.hDC, isPrimary ? fontBold : fontNormal);
    DrawTextW(dis.hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis.hDC, oldF);
}

// ============================================================================
// Flagship Dark GDI+ Modal: Dynamic Credentials (Guac `required` + MFA/TOTP)
// ============================================================================

struct CredFieldWidget {
    CredentialFieldSpec spec;
    HWND edit = nullptr;
    HWND toggleBtn = nullptr;
    bool revealed = false;
    RECT rcLabel{};
    RECT rcHint{};
    RECT rcBox{};
};

struct DarkCredModalState {
    UINT dpi = 96;
    HFONT fontNormal = nullptr;
    HFONT fontSmall = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    HBRUSH brWindow = nullptr;
    HBRUSH brCard = nullptr;
    HBRUSH brInput = nullptr;

    std::string badgeText;
    std::string title;
    std::string subtitle;
    std::string errorBanner;
    std::string primaryLabel = "Continue";
    bool showRemember = false;
    bool rememberChecked = false;

    std::vector<CredFieldWidget> fields;
    HWND chkRemember = nullptr;
    HWND btnOk = nullptr;
    HWND btnCancel = nullptr;
    HWND focusedEdit = nullptr;
    HWND hoveredCtrl = nullptr;

    RECT rcCard{};
    RECT rcBadge{};
    RECT rcTitle{};
    RECT rcSubtitle{};
    RECT rcError{};

    bool done = false;
    bool accepted = false;
    std::vector<std::pair<std::string, std::string>> values;
};

LRESULT CALLBACK credModalHoverProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
    auto* st = reinterpret_cast<DarkCredModalState*>(dwRefData);
    if (msg == WM_MOUSEMOVE && st && st->hoveredCtrl != hwnd) {
        st->hoveredCtrl = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && st && st->hoveredCtrl == hwnd) {
        st->hoveredCtrl = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &credModalHoverProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK credModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<DarkCredModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st = static_cast<DarkCredModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const auto S = [&](int px) { return theme::scaleDpi(px, st->dpi); };

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cw = std::max(1, static_cast<int>(client.right - client.left));
        const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);

        FillRect(mem, &client, st->brWindow);
        theme::fillRoundRect(mem, st->rcCard, static_cast<float>(S(10)), theme::kBgCard, theme::kBorder, 1.0f);

        SetBkMode(mem, TRANSPARENT);
        theme::fillRoundRect(
            mem, st->rcBadge, static_cast<float>(S(5)),
            theme::kAccentSoft, theme::kAccent, 1.0f);
        HGDIOBJ oldFont = SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, toWide(st->badgeText).c_str(), -1, &st->rcBadge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontTitle);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, toWide(st->title).c_str(), -1, &st->rcTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        SelectObject(mem, st->fontNormal);
        SetTextColor(mem, theme::kTextSecondary);
        DrawTextW(mem, toWide(st->subtitle).c_str(), -1, &st->rcSubtitle, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

        if (!st->errorBanner.empty() && st->rcError.bottom > st->rcError.top) {
            theme::fillRoundRect(
                mem, st->rcError, static_cast<float>(S(7)),
                theme::kDangerBg, theme::kDangerBorder, 1.0f);
            RECT er = st->rcError;
            InflateRect(&er, -S(10), -S(6));
            SelectObject(mem, st->fontSmall);
            SetTextColor(mem, theme::kDangerText);
            DrawTextW(mem, toWide(st->errorBanner).c_str(), -1, &er, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        }

        const float inRad = static_cast<float>(S(7));
        for (const auto& f : st->fields) {
            SelectObject(mem, st->fontSmall);
            SetTextColor(mem, theme::kTextSecondary);
            std::string upLabel = f.spec.label;
            for (char& ch : upLabel) {
                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            }
            RECT rl = f.rcLabel;
            DrawTextW(mem, toWide(upLabel).c_str(), -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            const bool focused = (st->focusedEdit != nullptr && st->focusedEdit == f.edit);
            theme::fillRoundRect(
                mem, f.rcBox, inRad,
                theme::kBgInput,
                focused ? theme::kFocusRing : theme::kBorderStrong,
                focused ? 1.5f : 1.0f);

            if (!f.spec.hint.empty() && f.rcHint.bottom > f.rcHint.top) {
                SelectObject(mem, st->fontSmall);
                SetTextColor(mem, theme::kTextMuted);
                RECT rh = f.rcHint;
                DrawTextW(mem, toWide(f.spec.hint).c_str(), -1, &rh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        }

        SelectObject(mem, oldFont);
        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        for (const auto& f : st->fields) {
            if (PtInRect(&f.rcBox, pt) && f.edit) {
                SetFocus(f.edit);
                return 0;
            }
        }
        break;
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgInput);
        return reinterpret_cast<LRESULT>(st->brInput);
    }

    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis || dis->CtlType != ODT_BUTTON) break;
        const int id = static_cast<int>(dis->CtlID);
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);

        if (id == IDC_DLG_REMEMBER) {
            drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->rememberChecked, hovered);
            return TRUE;
        }

        const bool isToggle = (id >= IDC_DLG_TOGGLE_BASE && id < IDC_DLG_TOGGLE_BASE + 64);
        if (isToggle) {
            const bool focused = (dis->itemState & ODS_FOCUS) != 0;
            FillRect(dis->hDC, &dis->rcItem, st->brInput);
            RECT rc = dis->rcItem;
            const COLORREF fill = hovered ? theme::kBgButtonHover : theme::kBgCard;
            const COLORREF border = focused ? theme::kFocusRing : theme::kBorderStrong;
            theme::fillRoundRect(dis->hDC, rc, static_cast<float>(S(5)), fill, border, 1.0f);
            wchar_t cap[32]{};
            GetWindowTextW(dis->hwndItem, cap, static_cast<int>(std::size(cap)));
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, hovered ? theme::kTextPrimary : theme::kTextSecondary);
            HGDIOBJ oldF = SelectObject(dis->hDC, st->fontSmall);
            DrawTextW(dis->hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dis->hDC, oldF);
            return TRUE;
        }

        drawModalButton(*dis, st->dpi, st->fontNormal, st->fontBold, st->brCard, id == IDOK, false, false, hovered);
        return TRUE;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        if (id >= IDC_DLG_FIELD_BASE && id < IDC_DLG_FIELD_BASE + 64) {
            if (code == EN_SETFOCUS) {
                st->focusedEdit = reinterpret_cast<HWND>(lParam);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (code == EN_KILLFOCUS && st->focusedEdit == reinterpret_cast<HWND>(lParam)) {
                st->focusedEdit = nullptr;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        }

        if (code == BN_CLICKED && id >= IDC_DLG_TOGGLE_BASE && id < IDC_DLG_TOGGLE_BASE + 64) {
            const size_t idx = static_cast<size_t>(id - IDC_DLG_TOGGLE_BASE);
            if (idx < st->fields.size() && st->fields[idx].edit) {
                auto& f = st->fields[idx];
                f.revealed = !f.revealed;
                SendMessageW(f.edit, EM_SETPASSWORDCHAR, f.revealed ? 0 : static_cast<WPARAM>(0x25CF), 0);
                SetWindowTextW(f.toggleBtn, f.revealed ? L"Hide" : L"Show");
                InvalidateRect(f.edit, nullptr, TRUE);
                InvalidateRect(f.toggleBtn, nullptr, FALSE);
                SetFocus(f.edit);
            }
            return 0;
        }

        if (id == IDC_DLG_REMEMBER && code == BN_CLICKED) {
            st->rememberChecked = !st->rememberChecked;
            InvalidateRect(st->chkRemember, nullptr, FALSE);
            return 0;
        }

        // Require BN_CLICKED (or direct SendMessage code == 0) so focus notifications
        // like BN_SETFOCUS / BN_KILLFOCUS can never spuriously submit or cancel!
        if (id == IDOK && (code == BN_CLICKED || code == 0)) {
            st->values.clear();
            st->values.reserve(st->fields.size());
            for (const auto& f : st->fields) {
                std::string val = getEditUtf8(f.edit);
                if (!f.spec.multiline) {
                    val = stripTrailingNewlines(std::move(val));
                }
                st->values.emplace_back(f.spec.name, std::move(val));
            }
            st->accepted = true;
            st->done = true;
            return 0;
        }

        if (id == IDCANCEL && (code == BN_CLICKED || code == 0)) {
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

bool runDarkCredentialModal(
    HINSTANCE hInst,
    HWND parent,
    UINT dpi,
    HFONT fontNormal,
    HFONT fontSmall,
    HFONT fontBold,
    HFONT fontTitle,
    HBRUSH brWindow,
    HBRUSH brCard,
    HBRUSH brInput,
    const std::string& windowTitle,
    const std::string& badgeText,
    const std::string& heading,
    const std::string& subtitle,
    const std::string& errorBanner,
    const std::string& primaryLabel,
    const std::vector<CredentialFieldSpec>& specs,
    bool showRemember,
    bool& ioRemember,
    std::vector<std::pair<std::string, std::string>>& outValues)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &credModalProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow;
    wc.lpszClassName = kCredDialogClass;
    RegisterClassExW(&wc);

    const auto S = [&](int px) { return theme::scaleDpi(px, dpi); };

    DarkCredModalState st;
    st.dpi = dpi;
    st.fontNormal = fontNormal;
    st.fontSmall = fontSmall;
    st.fontBold = fontBold;
    st.fontTitle = fontTitle;
    st.brWindow = brWindow;
    st.brCard = brCard;
    st.brInput = brInput;
    st.badgeText = badgeText;
    st.title = heading;
    st.subtitle = subtitle;
    st.errorBanner = errorBanner;
    st.primaryLabel = primaryLabel;
    st.showRemember = showRemember;
    st.rememberChecked = ioRemember;

    const int outer = S(16);
    const int pad = S(18);
    const int cardW = S(432);
    const int innerW = cardW - pad * 2;
    const int clientW = cardW + outer * 2;

    int y = outer + pad;
    st.rcBadge = {outer + pad, y, outer + pad + S(150), y + S(22)};
    y += S(30);
    st.rcTitle = {outer + pad, y, outer + pad + innerW, y + S(26)};
    y += S(28);
    st.rcSubtitle = {outer + pad, y, outer + pad + innerW, y + S(36)};
    y += S(40);

    if (!errorBanner.empty()) {
        st.rcError = {outer + pad, y, outer + pad + innerW, y + S(44)};
        y += S(54);
    }

    int textH = S(18);
    if (HDC hdc = GetDC(parent)) {
        HGDIOBJ old = SelectObject(hdc, fontNormal);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(hdc, &tm)) {
            textH = std::max(S(16), static_cast<int>(tm.tmHeight + 2));
        }
        SelectObject(hdc, old);
        ReleaseDC(parent, hdc);
    }

    st.fields.reserve(specs.size());
    for (const auto& sp : specs) {
        CredFieldWidget fw;
        fw.spec = sp;
        fw.rcLabel = {outer + pad, y, outer + pad + innerW, y + S(16)};
        y += S(20);
        const int boxH = sp.multiline ? S(86) : std::max(S(36), textH + S(14));
        fw.rcBox = {outer + pad, y, outer + pad + innerW, y + boxH};
        y += boxH + S(4);
        if (!sp.hint.empty()) {
            fw.rcHint = {outer + pad, y, outer + pad + innerW, y + S(16)};
            y += S(20);
        } else {
            y += S(8);
        }
        st.fields.push_back(std::move(fw));
    }

    const int rememberY = y + S(2);
    if (showRemember) {
        y += S(32);
    }
    const int btnY = y + S(8);
    const int btnH = S(34);
    y = btnY + btnH + pad;
    st.rcCard = {outer, outer, outer + cardW, y};
    const int clientH = y + outer;

    RECT wr{0, 0, clientW, clientH};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;

    RECT prc{};
    GetWindowRect(parent, &prc);
    const int dx = prc.left + ((prc.right - prc.left) - winW) / 2;
    const int dy = prc.top + ((prc.bottom - prc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle, kCredDialogClass, toWide(windowTitle).c_str(), style,
        dx, dy, winW, winH, parent, nullptr, hInst, &st);
    if (!dlg) return false;
    theme::applyDarkTitleBar(dlg);

    if (HDC hdc = GetDC(dlg)) {
        HGDIOBJ oldF = SelectObject(hdc, fontSmall);
        RECT mrc{0, 0, S(300), S(22)};
        DrawTextW(hdc, toWide(badgeText).c_str(), -1, &mrc, DT_CALCRECT | DT_SINGLELINE);
        SelectObject(hdc, oldF);
        ReleaseDC(dlg, hdc);
        st.rcBadge.right = st.rcBadge.left + std::max(S(80), static_cast<int>(mrc.right - mrc.left) + S(20));
    }

    const int padX = S(10);
    for (size_t i = 0; i < st.fields.size(); ++i) {
        auto& f = st.fields[i];
        const bool hasToggle = (f.spec.secret && !f.spec.multiline);
        const int toggleW = hasToggle ? S(50) : 0;
        const int boxW = f.rcBox.right - f.rcBox.left;
        const int boxH = f.rcBox.bottom - f.rcBox.top;

        DWORD editStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP;
        if (f.spec.multiline) {
            editStyle |= ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | ES_WANTRETURN;
        } else {
            editStyle |= ES_AUTOHSCROLL;
            if (f.spec.secret) editStyle |= ES_PASSWORD;
        }

        const int ex = f.rcBox.left + padX;
        const int ey = f.spec.multiline ? (f.rcBox.top + S(6)) : (f.rcBox.top + std::max(2, (boxH - textH) / 2));
        const int ew = std::max(20, boxW - padX * 2 - (hasToggle ? (toggleW + S(6)) : 0));
        const int eh = f.spec.multiline ? std::max(S(40), boxH - S(12)) : textH;

        f.edit = CreateWindowExW(
            0, L"EDIT", L"", editStyle,
            ex, ey, ew, eh,
            dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DLG_FIELD_BASE + static_cast<int>(i))), hInst, nullptr);
        SendMessageW(f.edit, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal), TRUE);
        if (f.spec.secret && !f.spec.multiline) {
            SendMessageW(f.edit, EM_SETPASSWORDCHAR, static_cast<WPARAM>(0x25CF), 0);
        }
        if (f.spec.multiline) {
            theme::applyDarkScrollbar(f.edit);
        }

        if (hasToggle) {
            const int th = S(24);
            const int ty = f.rcBox.top + (boxH - th) / 2;
            const int tx = f.rcBox.right - padX - toggleW + S(4);
            f.toggleBtn = CreateWindowExW(
                0, L"BUTTON", L"Show", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                tx, ty, toggleW, th,
                dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DLG_TOGGLE_BASE + static_cast<int>(i))), hInst, nullptr);
            SetWindowSubclass(f.toggleBtn, &credModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
        }
    }

    if (showRemember) {
        st.chkRemember = CreateWindowExW(
            0, L"BUTTON", L"Remember for this connection",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            outer + pad, rememberY, innerW, S(26),
            dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DLG_REMEMBER)), hInst, nullptr);
        SetWindowSubclass(st.chkRemember, &credModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
    }

    const int okW = S(116);
    const int canW = S(92);
    st.btnOk = CreateWindowExW(
        0, L"BUTTON", toWide(primaryLabel).c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        outer + pad + innerW - okW, btnY, okW, btnH,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), hInst, nullptr);
    st.btnCancel = CreateWindowExW(
        0, L"BUTTON", L"Cancel",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        outer + pad + innerW - okW - canW - S(8), btnY, canW, btnH,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), hInst, nullptr);
    SetWindowSubclass(st.btnOk, &credModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
    SetWindowSubclass(st.btnCancel, &credModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));

    EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    if (!st.fields.empty() && st.fields[0].edit) {
        SetFocus(st.fields[0].edit);
    }

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                bool inMultiline = false;
                for (const auto& f : st.fields) {
                    if (f.edit == focus && f.spec.multiline) {
                        inMultiline = true;
                        break;
                    }
                }
                const bool ctrlHeld = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (!inMultiline || ctrlHeld) {
                    if (focus == st.btnCancel) {
                        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                    } else {
                        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    }
                    continue;
                }
            }
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    for (auto& f : st.fields) {
        wipeEditControl(f.edit);
    }

    EnableWindow(parent, TRUE);
    DestroyWindow(dlg);
    SetForegroundWindow(parent);

    if (!st.accepted) {
        for (auto& kv : st.values) {
            secureWipeString(kv.second);
        }
        return false;
    }

    ioRemember = st.rememberChecked;
    outValues = std::move(st.values);
    return true;
}

// ============================================================================
// Flagship Dark GDI+ Modal: Confirmation (TLS Trust / HTTP Fallback / Delete / Clear)
// ============================================================================

struct DarkConfirmModalState {
    UINT dpi = 96;
    HFONT fontNormal = nullptr;
    HFONT fontSmall = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    HFONT fontMono = nullptr;
    HBRUSH brWindow = nullptr;
    HBRUSH brCard = nullptr;
    HBRUSH brLog = nullptr;

    std::string badgeText;
    COLORREF badgeBg = theme::kAmberBadgeBg;
    COLORREF badgeFg = theme::kAmberBadgeText;
    std::string title;
    std::string body;
    std::string monoBlock;
    bool dangerPrimary = false;
    bool defaultCancel = true;

    HWND monoEdit = nullptr;
    HWND btnAccept = nullptr;
    HWND btnCancel = nullptr;
    HWND hoveredCtrl = nullptr;

    RECT rcCard{};
    RECT rcBadge{};
    RECT rcTitle{};
    RECT rcBody{};
    RECT rcMonoBox{};

    bool done = false;
    bool accepted = false;
};

LRESULT CALLBACK confirmModalHoverProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
    auto* st = reinterpret_cast<DarkConfirmModalState*>(dwRefData);
    if (msg == WM_MOUSEMOVE && st && st->hoveredCtrl != hwnd) {
        st->hoveredCtrl = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && st && st->hoveredCtrl == hwnd) {
        st->hoveredCtrl = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &confirmModalHoverProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK confirmModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<DarkConfirmModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st = static_cast<DarkConfirmModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const auto S = [&](int px) { return theme::scaleDpi(px, st->dpi); };

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cw = std::max(1, static_cast<int>(client.right - client.left));
        const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);

        FillRect(mem, &client, st->brWindow);
        theme::fillRoundRect(mem, st->rcCard, static_cast<float>(S(10)), theme::kBgCard, theme::kBorder, 1.0f);

        SetBkMode(mem, TRANSPARENT);
        theme::fillRoundRect(mem, st->rcBadge, static_cast<float>(S(5)), st->badgeBg, st->badgeFg, 1.0f);
        HGDIOBJ oldF = SelectObject(mem, st->fontSmall);
        SetTextColor(mem, st->badgeFg);
        DrawTextW(mem, toWide(st->badgeText).c_str(), -1, &st->rcBadge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontTitle);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, toWide(st->title).c_str(), -1, &st->rcTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        SelectObject(mem, st->fontNormal);
        SetTextColor(mem, theme::kTextSecondary);
        DrawTextW(mem, toWide(st->body).c_str(), -1, &st->rcBody, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

        if (!st->monoBlock.empty() && st->rcMonoBox.bottom > st->rcMonoBox.top) {
            theme::fillRoundRect(mem, st->rcMonoBox, static_cast<float>(S(7)), theme::kBgLog, theme::kBorderStrong, 1.0f);
        }

        SelectObject(mem, oldF);
        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgLog);
        return reinterpret_cast<LRESULT>(st->brLog);
    }

    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis || dis->CtlType != ODT_BUTTON) break;
        const int id = static_cast<int>(dis->CtlID);
        const bool isAccept = (id == IDOK);
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);
        drawModalButton(
            *dis, st->dpi, st->fontNormal, st->fontBold, st->brCard,
            isAccept && !st->dangerPrimary,
            isAccept && st->dangerPrimary,
            false,
            hovered);
        return TRUE;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (id == IDOK && (code == BN_CLICKED || code == 0)) {
            st->accepted = true;
            st->done = true;
            return 0;
        }
        if (id == IDCANCEL && (code == BN_CLICKED || code == 0)) {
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

bool runDarkConfirmModal(
    HINSTANCE hInst,
    HWND parent,
    UINT dpi,
    HFONT fontNormal,
    HFONT fontSmall,
    HFONT fontBold,
    HFONT fontTitle,
    HFONT fontMono,
    HBRUSH brWindow,
    HBRUSH brCard,
    HBRUSH brLog,
    const std::string& windowTitle,
    const std::string& badgeText,
    COLORREF badgeBg,
    COLORREF badgeFg,
    const std::string& heading,
    const std::string& body,
    const std::string& monoBlock,
    const std::string& acceptLabel,
    const std::string& cancelLabel,
    bool dangerPrimary,
    bool defaultCancel)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &confirmModalProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow;
    wc.lpszClassName = kConfirmDialogClass;
    RegisterClassExW(&wc);

    const auto S = [&](int px) { return theme::scaleDpi(px, dpi); };

    DarkConfirmModalState st;
    st.dpi = dpi;
    st.fontNormal = fontNormal;
    st.fontSmall = fontSmall;
    st.fontBold = fontBold;
    st.fontTitle = fontTitle;
    st.fontMono = fontMono;
    st.brWindow = brWindow;
    st.brCard = brCard;
    st.brLog = brLog;
    st.badgeText = badgeText;
    st.badgeBg = badgeBg;
    st.badgeFg = badgeFg;
    st.title = heading;
    st.body = body;
    st.monoBlock = monoBlock;
    st.dangerPrimary = dangerPrimary;
    st.defaultCancel = defaultCancel;

    const int outer = S(16);
    const int pad = S(18);
    const int cardW = S(464);
    const int innerW = cardW - pad * 2;
    const int clientW = cardW + outer * 2;

    int bodyH = S(64);
    if (HDC hdc = GetDC(parent)) {
        HGDIOBJ oldF = SelectObject(hdc, fontNormal);
        RECT br{0, 0, innerW, 0};
        DrawTextW(hdc, toWide(body).c_str(), -1, &br, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        bodyH = std::max(S(36), static_cast<int>(br.bottom - br.top) + S(6));
        SelectObject(hdc, oldF);
        ReleaseDC(parent, hdc);
    }

    int y = outer + pad;
    st.rcBadge = {outer + pad, y, outer + pad + S(190), y + S(22)};
    y += S(30);
    st.rcTitle = {outer + pad, y, outer + pad + innerW, y + S(26)};
    y += S(30);
    st.rcBody = {outer + pad, y, outer + pad + innerW, y + bodyH};
    y += bodyH + S(10);

    if (!monoBlock.empty()) {
        st.rcMonoBox = {outer + pad, y, outer + pad + innerW, y + S(62)};
        y += S(74);
    }

    const int btnY = y + S(4);
    const int btnH = S(34);
    y = btnY + btnH + pad;
    st.rcCard = {outer, outer, outer + cardW, y};
    const int clientH = y + outer;

    RECT wr{0, 0, clientW, clientH};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;

    RECT prc{};
    GetWindowRect(parent, &prc);
    const int dx = prc.left + ((prc.right - prc.left) - winW) / 2;
    const int dy = prc.top + ((prc.bottom - prc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle, kConfirmDialogClass, toWide(windowTitle).c_str(), style,
        dx, dy, winW, winH, parent, nullptr, hInst, &st);
    if (!dlg) return false;
    theme::applyDarkTitleBar(dlg);

    if (HDC hdc = GetDC(dlg)) {
        HGDIOBJ oldF = SelectObject(hdc, fontSmall);
        RECT mrc{0, 0, S(340), S(22)};
        DrawTextW(hdc, toWide(badgeText).c_str(), -1, &mrc, DT_CALCRECT | DT_SINGLELINE);
        SelectObject(hdc, oldF);
        ReleaseDC(dlg, hdc);
        st.rcBadge.right = st.rcBadge.left + std::max(S(96), static_cast<int>(mrc.right - mrc.left) + S(20));
    }

    if (!monoBlock.empty()) {
        st.monoEdit = CreateWindowExW(
            0, L"EDIT", toWide(monoBlock).c_str(),
            WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            st.rcMonoBox.left + S(10), st.rcMonoBox.top + S(8),
            (st.rcMonoBox.right - st.rcMonoBox.left) - S(20),
            (st.rcMonoBox.bottom - st.rcMonoBox.top) - S(16),
            dlg, nullptr, hInst, nullptr);
        SendMessageW(st.monoEdit, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono), TRUE);
    }

    const int accW = S(148);
    const int canW = S(96);
    st.btnAccept = CreateWindowExW(
        0, L"BUTTON", toWide(acceptLabel).c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        outer + pad + innerW - accW, btnY, accW, btnH,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), hInst, nullptr);
    st.btnCancel = CreateWindowExW(
        0, L"BUTTON", toWide(cancelLabel).c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
        outer + pad + innerW - accW - canW - S(8), btnY, canW, btnH,
        dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), hInst, nullptr);
    SetWindowSubclass(st.btnAccept, &confirmModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
    SetWindowSubclass(st.btnCancel, &confirmModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));

    EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(defaultCancel ? st.btnCancel : st.btnAccept);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == st.btnAccept) {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                } else if (focus == st.btnCancel) {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                } else {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(defaultCancel ? IDCANCEL : IDOK, BN_CLICKED), 0);
                }
                continue;
            }
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    DestroyWindow(dlg);
    SetForegroundWindow(parent);
    return st.accepted;
}

// ============================================================================
// Flagship Dark GDI+ Modal: + Add Server / Edit Server
// ============================================================================

enum class ServerEditorAction { Cancel, Save, Delete };

struct ServerEditorModalState {
    UINT dpi = 96;
    HFONT fontNormal = nullptr;
    HFONT fontSmall = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    HBRUSH brWindow = nullptr;
    HBRUSH brCard = nullptr;
    HBRUSH brInput = nullptr;

    bool isEditing = false;
    std::string profileId;
    ProfileKind kind = ProfileKind::Guacamole;
    bool rememberChecked = true;
    bool passRevealed = false;
    std::string errorBanner;

    int textH = 18;
    int outer = 16;
    int pad = 18;
    int cardW = 468;

    RECT rcCard{};
    RECT rcBadge{};
    RECT rcTitle{};
    RECT rcError{};
    RECT rcLblName{};
    RECT rcBoxName{};
    RECT rcLblAddr{};
    RECT rcBoxAddr{};
    RECT rcLblUser{};
    RECT rcBoxUser{};
    RECT rcLblPass{};
    RECT rcBoxPass{};

    HWND btnKindGuac = nullptr;
    HWND btnKindVnc = nullptr;
    HWND editName = nullptr;
    HWND editAddr = nullptr;
    HWND editUser = nullptr;
    HWND editPass = nullptr;
    HWND btnPassToggle = nullptr;
    HWND chkRemember = nullptr;
    HWND btnDelete = nullptr;
    HWND btnCancel = nullptr;
    HWND btnSave = nullptr;
    HWND focusedEdit = nullptr;
    HWND hoveredCtrl = nullptr;

    bool done = false;
    ServerEditorAction action = ServerEditorAction::Cancel;
    ServerProfile result;
};

void layoutServerEditorModal(HWND hwnd, ServerEditorModalState& st)
{
    const auto S = [&](int px) { return theme::scaleDpi(px, st.dpi); };
    const int innerW = st.cardW - st.pad * 2;
    const int x0 = st.outer + st.pad;
    const int boxH = std::max(S(36), st.textH + S(14));
    const int padX = S(10);
    const int padY = std::max(2, (boxH - st.textH) / 2);
    const bool isVnc = (st.kind == ProfileKind::DirectVnc);

    int y = st.outer + st.pad;
    st.rcBadge = {x0, y, x0 + S(112), y + S(22)};
    y += S(28);
    st.rcTitle = {x0, y, x0 + innerW, y + S(26)};
    y += S(34);

    // Segmented switcher
    const int segGap = S(8);
    const int segW = (innerW - segGap) / 2;
    const int segH = S(32);
    if (st.btnKindGuac) MoveWindow(st.btnKindGuac, x0, y, segW, segH, TRUE);
    if (st.btnKindVnc) MoveWindow(st.btnKindVnc, x0 + segW + segGap, y, innerW - segW - segGap, segH, TRUE);
    y += segH + S(14);

    if (!st.errorBanner.empty()) {
        st.rcError = {x0, y, x0 + innerW, y + S(32)};
        y += S(40);
    } else {
        st.rcError = {};
    }

    // Label
    st.rcLblName = {x0, y, x0 + innerW, y + S(16)};
    y += S(20);
    st.rcBoxName = {x0, y, x0 + innerW, y + boxH};
    if (st.editName) MoveWindow(st.editName, x0 + padX, y + padY, innerW - padX * 2, st.textH, TRUE);
    y += boxH + S(12);

    // Address
    st.rcLblAddr = {x0, y, x0 + innerW, y + S(16)};
    y += S(20);
    st.rcBoxAddr = {x0, y, x0 + innerW, y + boxH};
    if (st.editAddr) {
        MoveWindow(st.editAddr, x0 + padX, y + padY, innerW - padX * 2, st.textH, TRUE);
        SendMessageW(
            st.editAddr, EM_SETCUEBANNER, FALSE,
            reinterpret_cast<LPARAM>(isVnc ? L"e.g. 192.168.1.50:5900" : L"e.g. home.example.ts.net:8459"));
    }
    y += boxH + S(12);

    // Username (hidden for Direct VNC)
    if (!isVnc) {
        st.rcLblUser = {x0, y, x0 + innerW, y + S(16)};
        y += S(20);
        st.rcBoxUser = {x0, y, x0 + innerW, y + boxH};
        if (st.editUser) {
            MoveWindow(st.editUser, x0 + padX, y + padY, innerW - padX * 2, st.textH, TRUE);
            ShowWindow(st.editUser, SW_SHOW);
        }
        y += boxH + S(12);
    } else {
        st.rcLblUser = {};
        st.rcBoxUser = {};
        if (st.editUser) ShowWindow(st.editUser, SW_HIDE);
    }

    // Password + Show/Hide toggle
    st.rcLblPass = {x0, y, x0 + innerW, y + S(16)};
    y += S(20);
    st.rcBoxPass = {x0, y, x0 + innerW, y + boxH};
    const int toggleW = S(52);
    const int toggleH = S(24);
    if (st.editPass) {
        MoveWindow(st.editPass, x0 + padX, y + padY, std::max(20, innerW - padX * 2 - toggleW - S(6)), st.textH, TRUE);
    }
    if (st.btnPassToggle) {
        MoveWindow(st.btnPassToggle, x0 + innerW - padX - toggleW + S(4), y + (boxH - toggleH) / 2, toggleW, toggleH, TRUE);
    }
    y += boxH + S(14);

    // Remember checkbox
    if (st.chkRemember) {
        MoveWindow(st.chkRemember, x0, y, innerW, S(26), TRUE);
    }
    y += S(36);

    // Bottom buttons
    const int btnH = S(34);
    const int saveW = S(132);
    const int canW = S(86);
    const int delW = S(86);
    if (st.btnDelete) {
        MoveWindow(st.btnDelete, x0, y, delW, btnH, TRUE);
        ShowWindow(st.btnDelete, st.isEditing ? SW_SHOW : SW_HIDE);
    }
    if (st.btnSave) {
        const wchar_t* saveText = isVnc
            ? (st.isEditing ? L"Save" : L"Save & Connect")
            : L"Save & Sign In";
        SetWindowTextW(st.btnSave, saveText);
        MoveWindow(st.btnSave, x0 + innerW - saveW, y, saveW, btnH, TRUE);
    }
    if (st.btnCancel) {
        MoveWindow(st.btnCancel, x0 + innerW - saveW - canW - S(8), y, canW, btnH, TRUE);
    }
    y += btnH + st.pad;

    st.rcCard = {st.outer, st.outer, st.outer + st.cardW, y};
    const int clientW = st.cardW + st.outer * 2;
    const int clientH = y + st.outer;

    if (hwnd) {
        RECT wr{0, 0, clientW, clientH};
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, st.dpi);
        SetWindowPos(hwnd, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (st.btnKindGuac) InvalidateRect(st.btnKindGuac, nullptr, FALSE);
        if (st.btnKindVnc) InvalidateRect(st.btnKindVnc, nullptr, FALSE);
        if (st.btnSave) InvalidateRect(st.btnSave, nullptr, FALSE);
    }
}

LRESULT CALLBACK serverEditorHoverProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
    auto* st = reinterpret_cast<ServerEditorModalState*>(dwRefData);
    if (msg == WM_MOUSEMOVE && st && st->hoveredCtrl != hwnd) {
        st->hoveredCtrl = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && st && st->hoveredCtrl == hwnd) {
        st->hoveredCtrl = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &serverEditorHoverProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK serverEditorModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<ServerEditorModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st = static_cast<ServerEditorModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const auto S = [&](int px) { return theme::scaleDpi(px, st->dpi); };

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cw = std::max(1, static_cast<int>(client.right - client.left));
        const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);

        FillRect(mem, &client, st->brWindow);
        theme::fillRoundRect(mem, st->rcCard, static_cast<float>(S(10)), theme::kBgCard, theme::kBorder, 1.0f);

        SetBkMode(mem, TRANSPARENT);
        theme::fillRoundRect(mem, st->rcBadge, static_cast<float>(S(5)), theme::kAccentSoft, theme::kAccent, 1.0f);
        HGDIOBJ oldF = SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, st->isEditing ? L"EDIT SERVER" : L"ADD SERVER", -1, &st->rcBadge,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontTitle);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, st->isEditing ? L"Edit Server Profile" : L"Add a New Server", -1, &st->rcTitle,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        if (!st->errorBanner.empty() && st->rcError.bottom > st->rcError.top) {
            theme::fillRoundRect(mem, st->rcError, static_cast<float>(S(7)), theme::kDangerBg, theme::kDangerBorder, 1.0f);
            RECT er = st->rcError;
            InflateRect(&er, -S(10), 0);
            SelectObject(mem, st->fontSmall);
            SetTextColor(mem, theme::kDangerText);
            DrawTextW(mem, toWide(st->errorBanner).c_str(), -1, &er, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }

        const bool isVnc = (st->kind == ProfileKind::DirectVnc);
        const float inRad = static_cast<float>(S(7));
        auto paintField = [&](const RECT& rcLbl, const RECT& rcBox, const wchar_t* lbl, HWND edit) {
            if (rcBox.bottom <= rcBox.top) return;
            SelectObject(mem, st->fontSmall);
            SetTextColor(mem, theme::kTextSecondary);
            RECT r = rcLbl;
            DrawTextW(mem, lbl, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            const bool focused = (st->focusedEdit != nullptr && st->focusedEdit == edit);
            theme::fillRoundRect(
                mem, rcBox, inRad, theme::kBgInput,
                focused ? theme::kFocusRing : theme::kBorderStrong,
                focused ? 1.5f : 1.0f);
        };

        paintField(st->rcLblName, st->rcBoxName, L"LABEL", st->editName);
        paintField(st->rcLblAddr, st->rcBoxAddr, isVnc ? L"VNC HOST & PORT" : L"SERVER URL", st->editAddr);
        if (!isVnc) {
            paintField(st->rcLblUser, st->rcBoxUser, L"USERNAME", st->editUser);
        }
        paintField(st->rcLblPass, st->rcBoxPass, isVnc ? L"VNC PASSWORD (OPTIONAL)" : L"PASSWORD", st->editPass);

        SelectObject(mem, oldF);
        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (PtInRect(&st->rcBoxName, pt) && st->editName) { SetFocus(st->editName); return 0; }
        if (PtInRect(&st->rcBoxAddr, pt) && st->editAddr) { SetFocus(st->editAddr); return 0; }
        if (st->kind == ProfileKind::Guacamole && PtInRect(&st->rcBoxUser, pt) && st->editUser) { SetFocus(st->editUser); return 0; }
        if (PtInRect(&st->rcBoxPass, pt) && st->editPass) { SetFocus(st->editPass); return 0; }
        break;
    }

    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, theme::kTextPrimary);
        SetBkColor(hdc, theme::kBgInput);
        return reinterpret_cast<LRESULT>(st->brInput);
    }

    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis || dis->CtlType != ODT_BUTTON) break;
        const int id = static_cast<int>(dis->CtlID);
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);

        if (id == IDC_SE_CHK_REMEMBER) {
            drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->rememberChecked, hovered);
            return TRUE;
        }
        if (id == IDC_SE_PASS_TOGGLE) {
            const bool focused = (dis->itemState & ODS_FOCUS) != 0;
            FillRect(dis->hDC, &dis->rcItem, st->brInput);
            RECT rc = dis->rcItem;
            const COLORREF fill = hovered ? theme::kBgButtonHover : theme::kBgCard;
            const COLORREF border = focused ? theme::kFocusRing : theme::kBorderStrong;
            theme::fillRoundRect(dis->hDC, rc, static_cast<float>(S(5)), fill, border, 1.0f);
            wchar_t cap[32]{};
            GetWindowTextW(dis->hwndItem, cap, static_cast<int>(std::size(cap)));
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, hovered ? theme::kTextPrimary : theme::kTextSecondary);
            HGDIOBJ oldF = SelectObject(dis->hDC, st->fontSmall);
            DrawTextW(dis->hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dis->hDC, oldF);
            return TRUE;
        }

        const bool isToggleActive =
            (id == IDC_SE_KIND_GUAC && st->kind == ProfileKind::Guacamole)
            || (id == IDC_SE_KIND_VNC && st->kind == ProfileKind::DirectVnc);
        drawModalButton(
            *dis, st->dpi, st->fontNormal, st->fontBold, st->brCard,
            id == IDOK,
            id == IDC_SE_BTN_DELETE,
            isToggleActive,
            hovered);
        return TRUE;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        if (id == IDC_SE_EDIT_NAME || id == IDC_SE_EDIT_ADDR || id == IDC_SE_EDIT_USER || id == IDC_SE_EDIT_PASS) {
            if (code == EN_SETFOCUS) {
                st->focusedEdit = reinterpret_cast<HWND>(lParam);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (code == EN_KILLFOCUS && st->focusedEdit == reinterpret_cast<HWND>(lParam)) {
                st->focusedEdit = nullptr;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        }

        if (id == IDC_SE_KIND_GUAC && code == BN_CLICKED) {
            st->kind = ProfileKind::Guacamole;
            layoutServerEditorModal(hwnd, *st);
            return 0;
        }
        if (id == IDC_SE_KIND_VNC && code == BN_CLICKED) {
            st->kind = ProfileKind::DirectVnc;
            layoutServerEditorModal(hwnd, *st);
            return 0;
        }
        if (id == IDC_SE_PASS_TOGGLE && code == BN_CLICKED) {
            st->passRevealed = !st->passRevealed;
            SendMessageW(st->editPass, EM_SETPASSWORDCHAR, st->passRevealed ? 0 : static_cast<WPARAM>(0x25CF), 0);
            SetWindowTextW(st->btnPassToggle, st->passRevealed ? L"Hide" : L"Show");
            InvalidateRect(st->editPass, nullptr, TRUE);
            InvalidateRect(st->btnPassToggle, nullptr, FALSE);
            SetFocus(st->editPass);
            return 0;
        }
        if (id == IDC_SE_CHK_REMEMBER && code == BN_CLICKED) {
            st->rememberChecked = !st->rememberChecked;
            InvalidateRect(st->chkRemember, nullptr, FALSE);
            return 0;
        }
        if (id == IDC_SE_BTN_DELETE && code == BN_CLICKED) {
            st->action = ServerEditorAction::Delete;
            st->done = true;
            return 0;
        }
        if (id == IDOK && (code == BN_CLICKED || code == 0)) {
            const std::string addr = trim(getEditUtf8(st->editAddr));
            if (addr.empty()) {
                st->errorBanner = (st->kind == ProfileKind::DirectVnc)
                    ? "Please enter a VNC host and port (e.g. 192.168.1.50:5900)."
                    : "Please enter your Guacamole server URL.";
                layoutServerEditorModal(hwnd, *st);
                SetFocus(st->editAddr);
                return 0;
            }
            ServerProfile p;
            p.id = st->profileId.empty() ? generateProfileId() : st->profileId;
            p.kind = st->kind;
            p.name = trim(getEditUtf8(st->editName));
            if (p.name.empty()) p.name = addr;
            p.address = addr;
            p.username = (st->kind == ProfileKind::DirectVnc) ? "" : trim(getEditUtf8(st->editUser));
            p.password = getEditUtf8(st->editPass);
            p.rememberPassword = st->rememberChecked;
            st->result = std::move(p);
            st->action = ServerEditorAction::Save;
            st->done = true;
            return 0;
        }
        if (id == IDCANCEL && (code == BN_CLICKED || code == 0)) {
            st->action = ServerEditorAction::Cancel;
            st->done = true;
            return 0;
        }
        break;
    }

    case WM_CLOSE:
        st->action = ServerEditorAction::Cancel;
        st->done = true;
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

ServerEditorAction runServerEditorModal(
    HINSTANCE hInst,
    HWND parent,
    UINT dpi,
    HFONT fontNormal,
    HFONT fontSmall,
    HFONT fontBold,
    HFONT fontTitle,
    HBRUSH brWindow,
    HBRUSH brCard,
    HBRUSH brInput,
    const ServerProfile* existing,
    ProfileKind initialKind,
    ServerProfile& outProfile)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &serverEditorModalProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow;
    wc.lpszClassName = kServerEditorDialogClass;
    RegisterClassExW(&wc);

    const auto S = [&](int px) { return theme::scaleDpi(px, dpi); };

    ServerEditorModalState st;
    st.dpi = dpi;
    st.fontNormal = fontNormal;
    st.fontSmall = fontSmall;
    st.fontBold = fontBold;
    st.fontTitle = fontTitle;
    st.brWindow = brWindow;
    st.brCard = brCard;
    st.brInput = brInput;
    st.isEditing = (existing != nullptr);
    st.profileId = existing ? existing->id : "";
    st.kind = existing ? existing->kind : initialKind;
    st.rememberChecked = existing ? existing->rememberPassword : true;
    st.outer = S(16);
    st.pad = S(18);
    st.cardW = S(468);
    st.textH = S(18);

    if (HDC hdc = GetDC(parent)) {
        HGDIOBJ old = SelectObject(hdc, fontNormal);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(hdc, &tm)) {
            st.textH = std::max(S(16), static_cast<int>(tm.tmHeight + 2));
        }
        SelectObject(hdc, old);
        ReleaseDC(parent, hdc);
    }

    // Compute initial size before creating window
    layoutServerEditorModal(nullptr, st);
    const int clientW = st.cardW + st.outer * 2;
    const int clientH = st.rcCard.bottom + st.outer;

    RECT wr{0, 0, clientW, clientH};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;

    RECT prc{};
    GetWindowRect(parent, &prc);
    const int dx = prc.left + ((prc.right - prc.left) - winW) / 2;
    const int dy = prc.top + ((prc.bottom - prc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle, kServerEditorDialogClass,
        existing ? L"Edit Server" : L"Add Server",
        style, dx, dy, winW, winH, parent, nullptr, hInst, &st);
    if (!dlg) return ServerEditorAction::Cancel;
    theme::applyDarkTitleBar(dlg);

    auto mkBtn = [&](const wchar_t* text, int id) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SetWindowSubclass(b, &serverEditorHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
        return b;
    };
    auto mkEdit = [&](int id, DWORD extra = 0) {
        HWND e = CreateWindowExW(
            0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra,
            0, 0, 10, 10, dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal), TRUE);
        return e;
    };

    st.btnKindGuac = mkBtn(L"Apache Guacamole", IDC_SE_KIND_GUAC);
    st.btnKindVnc = mkBtn(L"Direct VNC", IDC_SE_KIND_VNC);
    st.editName = mkEdit(IDC_SE_EDIT_NAME);
    SendMessageW(st.editName, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"e.g. Home Server"));
    st.editAddr = mkEdit(IDC_SE_EDIT_ADDR);
    st.editUser = mkEdit(IDC_SE_EDIT_USER);
    SendMessageW(st.editUser, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Username"));
    st.editPass = mkEdit(IDC_SE_EDIT_PASS, ES_PASSWORD);
    SendMessageW(st.editPass, EM_SETPASSWORDCHAR, static_cast<WPARAM>(0x25CF), 0);
    SendMessageW(st.editPass, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Password"));
    st.btnPassToggle = CreateWindowExW(
        0, L"BUTTON", L"Show", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
        0, 0, 10, 10, dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SE_PASS_TOGGLE)), hInst, nullptr);
    SetWindowSubclass(st.btnPassToggle, &serverEditorHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
    st.chkRemember = mkBtn(L"Remember password (encrypted vault)", IDC_SE_CHK_REMEMBER);
    st.btnDelete = mkBtn(L"Delete", IDC_SE_BTN_DELETE);
    st.btnCancel = mkBtn(L"Cancel", IDCANCEL);
    st.btnSave = mkBtn(L"Save & Sign In", IDOK);

    if (existing) {
        setEditUtf8(st.editName, existing->name);
        setEditUtf8(st.editAddr, existing->address);
        setEditUtf8(st.editUser, existing->username);
        setEditUtf8(st.editPass, existing->password);
    }

    layoutServerEditorModal(dlg, st);

    EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(existing ? st.editName : st.editAddr);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == st.btnCancel) {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
                } else if (focus == st.btnDelete) {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDC_SE_BTN_DELETE, BN_CLICKED), 0);
                } else {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                }
                continue;
            }
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    wipeEditControl(st.editPass);
    EnableWindow(parent, TRUE);
    DestroyWindow(dlg);
    SetForegroundWindow(parent);

    if (st.action == ServerEditorAction::Save) {
        outProfile = std::move(st.result);
    } else {
        secureWipeString(st.result.password);
    }
    return st.action;
}

// ============================================================================
// Flagship Dark GDI+ Modal: Settings
// ============================================================================

enum class SettingsModalAction {
    Close,
    AddServer,
    EditSelectedServer,
    DeleteSelectedServer,
    OpenDiagnostics,
    ClearAllSavedData,
};

struct SettingsModalState {
    UINT dpi = 96;
    HFONT fontNormal = nullptr;
    HFONT fontSmall = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    HBRUSH brWindow = nullptr;
    HBRUSH brCard = nullptr;

    AppPreferences* prefs = nullptr;
    std::function<void()> onPrefsChanged;
    size_t serverCount = 0;
    std::string selectedServerName;
    std::string storageLabel;

    RECT rcCard{};
    RECT rcBadge{};
    RECT rcTitle{};
    RECT rcSecServers{};
    RECT rcServersInfo{};
    RECT rcDiv1{};
    RECT rcSecDefaults{};
    RECT rcCasLabel{};
    RECT rcDiv2{};
    RECT rcSecTools{};
    RECT rcStorageInfo{};

    HWND btnAddServer = nullptr;
    HWND btnEditServer = nullptr;
    HWND btnDelServer = nullptr;
    HWND chkSpeed = nullptr;
    HWND btnCasOff = nullptr;
    HWND btnCasCrisp = nullptr;
    HWND btnCasMax = nullptr;
    HWND chkFit = nullptr;
    HWND chkClip = nullptr;
    HWND chkCapture = nullptr;
    HWND btnOpenLog = nullptr;
    HWND btnClearAll = nullptr;
    HWND btnDone = nullptr;
    HWND hoveredCtrl = nullptr;

    bool done = false;
    SettingsModalAction action = SettingsModalAction::Close;
};

LRESULT CALLBACK settingsModalHoverProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
    auto* st = reinterpret_cast<SettingsModalState*>(dwRefData);
    if (msg == WM_MOUSEMOVE && st && st->hoveredCtrl != hwnd) {
        st->hoveredCtrl = hwnd;
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE && st && st->hoveredCtrl == hwnd) {
        st->hoveredCtrl = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, &settingsModalHoverProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK settingsModalProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* st = reinterpret_cast<SettingsModalState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        st = static_cast<SettingsModalState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    const auto S = [&](int px) { return theme::scaleDpi(px, st->dpi); };

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int cw = std::max(1, static_cast<int>(client.right - client.left));
        const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);

        FillRect(mem, &client, st->brWindow);
        theme::fillRoundRect(mem, st->rcCard, static_cast<float>(S(10)), theme::kBgCard, theme::kBorder, 1.0f);

        SetBkMode(mem, TRANSPARENT);
        theme::fillRoundRect(mem, st->rcBadge, static_cast<float>(S(5)), theme::kAccentSoft, theme::kAccent, 1.0f);
        HGDIOBJ oldF = SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, L"SETTINGS", -1, &st->rcBadge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontTitle);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, L"Settings & Servers", -1, &st->rcTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Section 1: Servers
        SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, L"SERVERS", -1, &st->rcSecServers, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        std::string srvSummary;
        if (st->serverCount == 0) {
            srvSummary = "No servers saved yet.";
        } else {
            srvSummary = std::to_string(st->serverCount) + (st->serverCount == 1 ? " saved server" : " saved servers");
            if (!st->selectedServerName.empty()) {
                srvSummary += "   ·   Selected: " + st->selectedServerName;
            }
        }
        SelectObject(mem, st->fontNormal);
        SetTextColor(mem, theme::kTextSecondary);
        DrawTextW(mem, toWide(srvSummary).c_str(), -1, &st->rcServersInfo, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // Dividers
        HPEN pen = CreatePen(PS_SOLID, 1, theme::kBorder);
        HGDIOBJ oldPen = SelectObject(mem, pen);
        MoveToEx(mem, st->rcDiv1.left, st->rcDiv1.top, nullptr);
        LineTo(mem, st->rcDiv1.right, st->rcDiv1.top);
        MoveToEx(mem, st->rcDiv2.left, st->rcDiv2.top, nullptr);
        LineTo(mem, st->rcDiv2.right, st->rcDiv2.top);
        SelectObject(mem, oldPen);
        DeleteObject(pen);

        // Section 2: Session Defaults
        SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, L"SESSION DEFAULTS", -1, &st->rcSecDefaults, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontNormal);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, L"CAS Sharpening", -1, &st->rcCasLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Section 3: Tools & Security
        SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, L"TOOLS & SECURITY", -1, &st->rcSecTools, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kTextMuted);
        DrawTextW(mem, toWide("Storage: " + st->storageLabel).c_str(), -1, &st->rcStorageInfo,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        SelectObject(mem, oldF);
        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis || dis->CtlType != ODT_BUTTON) break;
        const int id = static_cast<int>(dis->CtlID);
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);

        if (st->prefs) {
            if (id == IDC_SET_CHK_SPEED) {
                drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->prefs->speedMode, hovered);
                return TRUE;
            }
            if (id == IDC_SET_CHK_FIT) {
                drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->prefs->scaleFit, hovered);
                return TRUE;
            }
            if (id == IDC_SET_CHK_CLIP) {
                drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->prefs->syncClipboard, hovered);
                return TRUE;
            }
            if (id == IDC_SET_CHK_CAPTURE) {
                drawModalCheckbox(*dis, st->dpi, st->fontNormal, st->brCard, st->prefs->captureKeyboard, hovered);
                return TRUE;
            }
        }

        const bool isPrimary = (id == IDOK || id == IDC_SET_ADD_SERVER);
        const bool isDanger = (id == IDC_SET_DEL_SERVER || id == IDC_SET_CLEAR_ALL);
        const bool isToggle = st->prefs && (
            (id == IDC_SET_CAS_OFF && st->prefs->casSharpness == 0)
            || (id == IDC_SET_CAS_CRISP && st->prefs->casSharpness == 1)
            || (id == IDC_SET_CAS_MAX && st->prefs->casSharpness == 2));

        drawModalButton(*dis, st->dpi, st->fontNormal, st->fontBold, st->brCard, isPrimary, isDanger, isToggle, hovered);
        return TRUE;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code != BN_CLICKED && code != 0) return 0;

        auto notifyPrefs = [&]() {
            if (st->onPrefsChanged) st->onPrefsChanged();
        };

        switch (id) {
        case IDC_SET_ADD_SERVER:
            st->action = SettingsModalAction::AddServer;
            st->done = true;
            return 0;
        case IDC_SET_EDIT_SERVER:
            st->action = SettingsModalAction::EditSelectedServer;
            st->done = true;
            return 0;
        case IDC_SET_DEL_SERVER:
            st->action = SettingsModalAction::DeleteSelectedServer;
            st->done = true;
            return 0;
        case IDC_SET_CHK_SPEED:
            if (st->prefs) {
                st->prefs->speedMode = !st->prefs->speedMode;
                notifyPrefs();
                InvalidateRect(st->chkSpeed, nullptr, FALSE);
            }
            return 0;
        case IDC_SET_CAS_OFF:
        case IDC_SET_CAS_CRISP:
        case IDC_SET_CAS_MAX:
            if (st->prefs) {
                st->prefs->casSharpness = (id == IDC_SET_CAS_OFF) ? 0 : (id == IDC_SET_CAS_CRISP ? 1 : 2);
                notifyPrefs();
                InvalidateRect(st->btnCasOff, nullptr, FALSE);
                InvalidateRect(st->btnCasCrisp, nullptr, FALSE);
                InvalidateRect(st->btnCasMax, nullptr, FALSE);
            }
            return 0;
        case IDC_SET_CHK_FIT:
            if (st->prefs) {
                st->prefs->scaleFit = !st->prefs->scaleFit;
                notifyPrefs();
                InvalidateRect(st->chkFit, nullptr, FALSE);
            }
            return 0;
        case IDC_SET_CHK_CLIP:
            if (st->prefs) {
                st->prefs->syncClipboard = !st->prefs->syncClipboard;
                notifyPrefs();
                InvalidateRect(st->chkClip, nullptr, FALSE);
            }
            return 0;
        case IDC_SET_CHK_CAPTURE:
            if (st->prefs) {
                st->prefs->captureKeyboard = !st->prefs->captureKeyboard;
                notifyPrefs();
                InvalidateRect(st->chkCapture, nullptr, FALSE);
            }
            return 0;
        case IDC_SET_OPEN_LOG:
            st->action = SettingsModalAction::OpenDiagnostics;
            st->done = true;
            return 0;
        case IDC_SET_CLEAR_ALL:
            st->action = SettingsModalAction::ClearAllSavedData;
            st->done = true;
            return 0;
        case IDOK:
        case IDCANCEL:
            st->action = SettingsModalAction::Close;
            st->done = true;
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_CLOSE:
        st->action = SettingsModalAction::Close;
        st->done = true;
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

SettingsModalAction runSettingsModal(
    HINSTANCE hInst,
    HWND parent,
    UINT dpi,
    HFONT fontNormal,
    HFONT fontSmall,
    HFONT fontBold,
    HFONT fontTitle,
    HBRUSH brWindow,
    HBRUSH brCard,
    AppPreferences& prefs,
    std::function<void()> onPrefsChanged,
    size_t serverCount,
    const std::string& selectedServerName,
    const std::string& storageLabel)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &settingsModalProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = brWindow;
    wc.lpszClassName = kSettingsDialogClass;
    RegisterClassExW(&wc);

    const auto S = [&](int px) { return theme::scaleDpi(px, dpi); };

    SettingsModalState st;
    st.dpi = dpi;
    st.fontNormal = fontNormal;
    st.fontSmall = fontSmall;
    st.fontBold = fontBold;
    st.fontTitle = fontTitle;
    st.brWindow = brWindow;
    st.brCard = brCard;
    st.prefs = &prefs;
    st.onPrefsChanged = std::move(onPrefsChanged);
    st.serverCount = serverCount;
    st.selectedServerName = selectedServerName;
    st.storageLabel = storageLabel;

    const int outer = S(16);
    const int pad = S(20);
    const int cardW = S(486);
    const int innerW = cardW - pad * 2;
    const int x0 = outer + pad;
    const int clientW = cardW + outer * 2;

    int y = outer + pad;
    st.rcBadge = {x0, y, x0 + S(84), y + S(22)};
    y += S(28);
    st.rcTitle = {x0, y, x0 + innerW, y + S(26)};
    y += S(36);

    // Section 1: Servers
    st.rcSecServers = {x0, y, x0 + innerW, y + S(16)};
    y += S(20);
    st.rcServersInfo = {x0, y, x0 + innerW, y + S(20)};
    y += S(26);
    const int srvBtnY = y;
    const int btnH = S(32);
    y += btnH + S(16);

    st.rcDiv1 = {x0, y, x0 + innerW, y + 1};
    y += S(14);

    // Section 2: Session Defaults
    st.rcSecDefaults = {x0, y, x0 + innerW, y + S(16)};
    y += S(22);
    const int chkH = S(26);
    const int speedY = y;
    y += chkH + S(6);
    const int casY = y;
    st.rcCasLabel = {x0, casY, x0 + S(148), casY + S(28)};
    y += S(36);
    const int fitY = y;
    y += chkH + S(4);
    const int clipY = y;
    y += chkH + S(4);
    const int capY = y;
    y += chkH + S(14);

    st.rcDiv2 = {x0, y, x0 + innerW, y + 1};
    y += S(14);

    // Section 3: Tools & Security
    st.rcSecTools = {x0, y, x0 + innerW, y + S(16)};
    y += S(20);
    st.rcStorageInfo = {x0, y, x0 + innerW, y + S(18)};
    y += S(24);
    const int toolBtnY = y;
    y += btnH + S(18);

    const int doneY = y;
    const int doneH = S(34);
    y += doneH + pad;

    st.rcCard = {outer, outer, outer + cardW, y};
    const int clientH = y + outer;

    RECT wr{0, 0, clientW, clientH};
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;

    RECT prc{};
    GetWindowRect(parent, &prc);
    const int dx = prc.left + ((prc.right - prc.left) - winW) / 2;
    const int dy = prc.top + ((prc.bottom - prc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle, kSettingsDialogClass, L"Settings", style,
        dx, dy, winW, winH, parent, nullptr, hInst, &st);
    if (!dlg) return SettingsModalAction::Close;
    theme::applyDarkTitleBar(dlg);

    auto mkBtn = [&](const wchar_t* text, int id, int bx, int by, int bw, int bh) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            bx, by, bw, bh, dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SetWindowSubclass(b, &settingsModalHoverProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(&st));
        return b;
    };

    const int gap = S(8);
    const int srvBtnW = (innerW - gap * 2) / 3;
    st.btnAddServer = mkBtn(L"+ Add Server", IDC_SET_ADD_SERVER, x0, srvBtnY, srvBtnW, btnH);
    st.btnEditServer = mkBtn(L"Edit Selected", IDC_SET_EDIT_SERVER, x0 + srvBtnW + gap, srvBtnY, srvBtnW, btnH);
    st.btnDelServer = mkBtn(L"Delete Selected", IDC_SET_DEL_SERVER, x0 + (srvBtnW + gap) * 2, srvBtnY,
                            innerW - (srvBtnW + gap) * 2, btnH);
    const bool hasSelection = !selectedServerName.empty();
    EnableWindow(st.btnEditServer, hasSelection);
    EnableWindow(st.btnDelServer, hasSelection);

    st.chkSpeed = mkBtn(L"Speed Mode (fast JPEG/PNG + Lossless Text Settle)", IDC_SET_CHK_SPEED, x0, speedY, innerW, chkH);

    const int casW = S(78);
    const int casGap = S(6);
    const int casStartX = x0 + innerW - casW * 3 - casGap * 2;
    st.btnCasOff = mkBtn(L"Off", IDC_SET_CAS_OFF, casStartX, casY, casW, S(28));
    st.btnCasCrisp = mkBtn(L"Crisp", IDC_SET_CAS_CRISP, casStartX + casW + casGap, casY, casW, S(28));
    st.btnCasMax = mkBtn(L"Max", IDC_SET_CAS_MAX, casStartX + (casW + casGap) * 2, casY, casW, S(28));

    st.chkFit = mkBtn(L"Fit to Window (aspect-preserving)", IDC_SET_CHK_FIT, x0, fitY, innerW, chkH);
    st.chkClip = mkBtn(L"Clipboard Sync (bidirectional text)", IDC_SET_CHK_CLIP, x0, clipY, innerW, chkH);
    st.chkCapture = mkBtn(L"Capture Keyboard (Alt+Tab, Win shortcuts)", IDC_SET_CHK_CAPTURE, x0, capY, innerW, chkH);

    const int toolW = (innerW - gap) / 2;
    st.btnOpenLog = mkBtn(L"Open Diagnostics Log", IDC_SET_OPEN_LOG, x0, toolBtnY, toolW, btnH);
    st.btnClearAll = mkBtn(L"Clear All Saved Data", IDC_SET_CLEAR_ALL, x0 + toolW + gap, toolBtnY, innerW - toolW - gap, btnH);

    const int doneW = S(104);
    st.btnDone = mkBtn(L"Done", IDOK, x0 + innerW - doneW, doneY, doneW, doneH);

    EnableWindow(parent, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(st.btnDone);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    DestroyWindow(dlg);
    SetForegroundWindow(parent);
    return st.action;
}

} // namespace

int64_t MainWindow::nowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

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

    http_.cancelPendingWebSockets();
    if (session_) {
        session_->disconnect();
        session_.reset();
    }
    if (authThread_.joinable()) {
        authThread_.join();
    }

    clearStagedRememberParams();
    secureWipeString(activeAuth_.authToken);
    secureWipeString(lastVncProfile_.password);

    if (diagHwnd_ && IsWindow(diagHwnd_)) {
        DestroyWindow(diagHwnd_);
        diagHwnd_ = nullptr;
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
    if (fontHero_) DeleteObject(fontHero_);
    if (fontMono_) DeleteObject(fontMono_);
    if (brWindow_) DeleteObject(brWindow_);
    if (brLog_) DeleteObject(brLog_);
    if (brCard_) DeleteObject(brCard_);
    if (brInput_) DeleteObject(brInput_);
    if (brToolbar_) DeleteObject(brToolbar_);
}

void MainWindow::clearStagedRememberParams() noexcept
{
    for (auto& kv : pendingRememberParams_) {
        secureWipeString(kv.second);
    }
    pendingRememberParams_.clear();
    pendingRememberProfileId_.clear();
    pendingRememberConnId_.clear();
    hasPendingRememberParams_ = false;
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
    config_.loadVault();
    http_.setConfigStore(&config_);
    http_.setTlsTrustPrompt([this](const std::string& hostKey, const std::string& fp, bool isMismatch) {
        return promptTlsTrustFromWorker(hostKey, fp, isMismatch);
    });
    diagLog().info("app", "OMG Desktop v" + std::string(OMG_DESKTOP_VERSION) + " initialized (" + config_.storageLabel() + ")");

    brWindow_ = CreateSolidBrush(theme::kBgWindow);
    brLog_ = CreateSolidBrush(theme::kBgLog);
    brCard_ = CreateSolidBrush(theme::kBgCard);
    brInput_ = CreateSolidBrush(theme::kBgInput);
    brToolbar_ = CreateSolidBrush(theme::kBgToolbar);

    iconLarge_ = theme::loadEmbeddedAppIcon(hInst_, 48);
    iconSmall_ = theme::loadEmbeddedAppIcon(hInst_, 16);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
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

    WNDCLASSEXW owc{};
    owc.cbSize = sizeof(owc);
    owc.lpfnWndProc = &MainWindow::overlayWndProc;
    owc.hInstance = hInst_;
    owc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    owc.hbrBackground = brWindow_;
    owc.lpszClassName = kOverlayClassName;
    if (!RegisterClassExW(&owc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    WNDCLASSEXW dwc{};
    dwc.cbSize = sizeof(dwc);
    dwc.lpfnWndProc = &MainWindow::diagWndProc;
    dwc.hInstance = hInst_;
    dwc.hIcon = iconLarge_;
    dwc.hIconSm = iconSmall_;
    dwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    dwc.hbrBackground = brWindow_;
    dwc.lpszClassName = kDiagWndClassName;
    if (!RegisterClassExW(&dwc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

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

    clipboard_.attach(hwnd_, [this](const std::string& text) {
        if (mode_ == ViewMode::Session && session_ && sessionState_ == SessionState::Connected
            && config_.prefs().syncClipboard) {
            session_->sendClipboard(text);
        }
    });
    clipboard_.setEnabled(config_.prefs().syncClipboard);

    if (!config_.profiles().empty()) {
        selectedProfileId_ = config_.profiles()[0].id;
    }
    refreshProfileList();
    syncLauncherViewMode();
    if (config_.profiles().empty()) {
        setOnboardingKind(ProfileKind::Guacamole);
    }

    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    SetTimer(hwnd_, kStatsTimerId, 500, nullptr);

    // Auto-load first server's connections on startup (State B) or focus URL in Onboarding (State A)
    if (!config_.profiles().empty()) {
        selectProfileById(config_.profiles()[0].id, /*autoLoad=*/true);
    } else {
        SetFocus(obEditAddr_);
    }
    return true;
}

int MainWindow::runMessageLoop()
{
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (diagHwnd_ && IsWindow(diagHwnd_) && IsDialogMessageW(diagHwnd_, &msg)) {
            continue;
        }
        if (mode_ == ViewMode::Onboarding) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == obEditName_ || focus == obEditAddr_ || focus == obEditUser_ || focus == obEditPass_) {
                    submitOnboarding();
                    continue;
                }
            }
            if (IsDialogMessageW(hwnd_, &msg)) {
                continue;
            }
        } else if (mode_ == ViewMode::Launcher) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == listConns_ || focus == editFilter_) {
                    launchSelectedGuacConnection();
                    continue;
                }
                if (focus == listProfiles_) {
                    if (const ServerProfile* p = config_.findProfile(selectedProfileId_)) {
                        if (p->kind == ProfileKind::DirectVnc) {
                            launchDirectVnc(*p);
                        } else {
                            signInOrConnectSelected({}, false, /*promptPasswordIfMissing=*/true);
                        }
                    }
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
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)
                    && self->shouldHideLocalCursorAt(pt.x, pt.y)) {
                    SetCursor(nullptr);
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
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

LRESULT CALLBACK MainWindow::overlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            self->paintOverlay(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            self->layoutOverlayButtons();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (dis && dis->CtlType == ODT_BUTTON) {
                self->drawOwnerButton(*dis);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == BN_CLICKED) {
                self->handleOverlayCommand(LOWORD(wParam));
                return 0;
            }
            break;
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWindow::diagWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self) {
        switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                mmi->ptMinTrackSize.x = theme::scaleDpi(460, self->dpi_);
                mmi->ptMinTrackSize.y = theme::scaleDpi(320, self->dpi_);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            self->paintDiagnosticsBackdrop(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            self->layoutDiagnosticsWindow();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, theme::kTextPrimary);
            SetBkColor(hdc, theme::kBgLog);
            return reinterpret_cast<LRESULT>(self->brLog_);
        }
        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (dis && dis->CtlType == ODT_BUTTON) {
                self->drawOwnerButton(*dis);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND:
            if (HIWORD(wParam) == BN_CLICKED) {
                self->handleDiagnosticsCommand(LOWORD(wParam));
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_NCDESTROY:
            self->diagHwnd_ = nullptr;
            self->diagEditLog_ = nullptr;
            self->diagChkHideHosts_ = nullptr;
            self->diagBtnCopy_ = nullptr;
            self->diagBtnClear_ = nullptr;
            break;
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::createControls()
{
    auto mkStatic = [&](const wchar_t* text, DWORD extra = SS_LEFT, int id = 0) {
        return CreateWindowExW(
            0, L"STATIC", text, WS_CHILD | SS_NOPREFIX | extra,
            0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };
    auto mkBtn = [&](HWND parent, const wchar_t* text, int id, bool tabStop = true) {
        DWORD style = WS_CHILD | BS_OWNERDRAW;
        if (tabStop) style |= WS_TABSTOP;
        HWND b = CreateWindowExW(
            0, L"BUTTON", text, style,
            0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SetWindowSubclass(b, &MainWindow::hoverButtonProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(this));
        return b;
    };
    auto mkEdit = [&](int id, DWORD extraStyle = 0) {
        return CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
            0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };

    // ---- State A: First-Run Onboarding controls ----
    obLblTitle_ = mkStatic(L"Welcome to OpenMobileGuac Desktop", SS_CENTER);
    obLblSub_ = mkStatic(L"Add your Apache Guacamole server or a Direct VNC host to get started.", SS_CENTER);
    obBtnKindGuac_ = mkBtn(hwnd_, L"Apache Guacamole", IDC_OB_KIND_GUAC);
    obBtnKindVnc_ = mkBtn(hwnd_, L"Direct VNC", IDC_OB_KIND_VNC);
    obLblName_ = mkStatic(L"LABEL");
    obEditName_ = mkEdit(IDC_OB_EDIT_NAME);
    SendMessageW(obEditName_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"e.g. Home Server"));
    obLblAddr_ = mkStatic(L"SERVER URL");
    obEditAddr_ = mkEdit(IDC_OB_EDIT_ADDR);
    SendMessageW(obEditAddr_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"e.g. home.example.ts.net:8459"));
    obLblUser_ = mkStatic(L"USERNAME");
    obEditUser_ = mkEdit(IDC_OB_EDIT_USER);
    SendMessageW(obEditUser_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Username"));
    obLblPass_ = mkStatic(L"PASSWORD");
    obEditPass_ = mkEdit(IDC_OB_EDIT_PASS, ES_PASSWORD);
    SendMessageW(obEditPass_, EM_SETPASSWORDCHAR, static_cast<WPARAM>(0x25CF), 0);
    SendMessageW(obEditPass_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Password"));
    obBtnPassToggle_ = mkBtn(hwnd_, L"Show", IDC_OB_PASS_TOGGLE, false);
    obChkRemember_ = mkBtn(hwnd_, L"Remember password (encrypted vault)", IDC_OB_CHK_REMEMBER);
    obBtnPrimary_ = mkBtn(hwnd_, L"Save & Sign In", IDC_OB_BTN_PRIMARY);

    // ---- State B: Everyday Launcher controls ----
    lblBrand_ = mkStatic(L"OpenMobileGuac");
    lblServersHeader_ = mkStatic(L"SERVERS");
    listProfiles_ = CreateWindowExW(
        0, L"LISTBOX", L"",
        WS_CHILD | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_PROFILES)), hInst_, nullptr);
    theme::applyDarkScrollbar(listProfiles_);

    btnAddServer_ = mkBtn(hwnd_, L"+ Add Server", IDC_BTN_ADD_SERVER);
    btnSettings_ = mkBtn(hwnd_, L"Settings", IDC_BTN_SETTINGS);

    // Right pane header
    lblRightTitle_ = mkStatic(L"Remote Connections");
    lblRightAddr_ = mkStatic(L"");
    editFilter_ = mkEdit(IDC_EDIT_FILTER);
    SendMessageW(editFilter_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Filter..."));
    btnRightRefresh_ = mkBtn(hwnd_, L"Refresh", IDC_BTN_RIGHT_REFRESH);
    btnRightEdit_ = mkBtn(hwnd_, L"Edit", IDC_BTN_RIGHT_EDIT);

    // Right pane Guac body
    listConns_ = CreateWindowExW(
        0, L"LISTBOX", L"",
        WS_CHILD | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_CONNS)), hInst_, nullptr);
    theme::applyDarkScrollbar(listConns_);

    lblConnsEmpty_ = mkStatic(L"Select a server on the left to view its remote connections.", SS_CENTER);
    btnLaunchConn_ = mkBtn(hwnd_, L"Open Selected Connection", IDC_BTN_LAUNCH_CONN);
    EnableWindow(btnLaunchConn_, FALSE);

    // Right pane Direct VNC body
    lblVncTitle_ = mkStatic(L"", SS_CENTER);
    lblVncAddr_ = mkStatic(L"", SS_CENTER);
    lblVncInfo_ = mkStatic(L"TCP Direct VNC  ·  AMD CAS  ·  Lossless Text Settle", SS_CENTER);
    lblVncNote_ = mkStatic(
        L"Direct VNC uses unencrypted TCP — recommended over Tailscale, WireGuard, or LAN.", SS_CENTER);
    btnVncConnect_ = mkBtn(hwnd_, L"Connect Now", IDC_BTN_VNC_CONNECT);
    btnVncEdit_ = mkBtn(hwnd_, L"Edit Host", IDC_BTN_VNC_EDIT);

    // Shared footer & status
    const std::wstring storageLbl = toWide(config_.storageLabel());
    lblPortable_ = mkStatic(storageLbl.c_str());
    btnLauncherLog_ = mkBtn(hwnd_, L"Log", IDC_BTN_LAUNCHER_LOG);
    lblStatus_ = mkStatic(L"");

    // ---- Session toolbar controls ----
    btnBack_ = mkBtn(hwnd_, L"← Servers", IDC_TB_BACK);
    btnReconnect_ = mkBtn(hwnd_, L"Reconnect", IDC_TB_RECONNECT);
    btnSpeedQuality_ = mkBtn(hwnd_, L"Speed", IDC_TB_SPEED);
    btnCas_ = mkBtn(hwnd_, L"CAS: Crisp", IDC_TB_CAS);
    btnCaptureKeys_ = mkBtn(hwnd_, L"Keys: Normal", IDC_TB_CAPTURE);
    btnScale_ = mkBtn(hwnd_, L"Fit", IDC_TB_SCALE);
    btnCad_ = mkBtn(hwnd_, L"Ctrl+Alt+Del", IDC_TB_CAD);
    btnLog_ = mkBtn(hwnd_, L"Log", IDC_TB_LOG);
    btnFullscreen_ = mkBtn(hwnd_, L"Fullscreen", IDC_TB_FULLSCREEN);
    lblSessionStats_ = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | SS_RIGHT | SS_CENTERIMAGE | SS_NOPREFIX | SS_NOTIFY,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TB_STATS)), hInst_, nullptr);
    canvasHwnd_ = CreateWindowExW(
        0, kCanvasClassName, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);

    // In-session dark overlay
    overlayHwnd_ = CreateWindowExW(
        0, kOverlayClassName, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);
    btnOverlayRetry_ = mkBtn(overlayHwnd_, L"Retry", IDC_OV_RETRY);
    btnOverlayLog_ = mkBtn(overlayHwnd_, L"View Log", IDC_OV_LOG);
    btnOverlayCancel_ = mkBtn(overlayHwnd_, L"Cancel", IDC_OV_CANCEL);
    btnOverlayBack_ = mkBtn(overlayHwnd_, L"← Servers", IDC_OV_BACK);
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

    addTip(btnAddServer_, L"Add a new Apache Guacamole server or Direct VNC host");
    addTip(btnSettings_, L"Open Settings to manage servers, session defaults, diagnostics, or clear vault");
    addTip(btnSpeedQuality_, L"Toggle Speed (low latency + Lossless Text Settle) vs Quality mode");
    addTip(btnCas_, L"Cycle GPU AMD FidelityFX CAS text sharpening: Crisp / Max / Off");
    addTip(btnCaptureKeys_, L"Capture Alt+Tab, Win & OS shortcuts for remote PC (Exit: Ctrl+Alt+Home or Ctrl+Alt+Shift+F11)");
    addTip(btnScale_, L"Toggle aspect-preserving Fit vs 1:1 native pixels");
    addTip(btnCad_, L"Send Ctrl+Alt+Delete to remote PC");
    addTip(btnLog_, L"Open live Diagnostics & Session Info log");
    addTip(lblSessionStats_, L"Click to open live Diagnostics & Session Info");
    addTip(btnFullscreen_, L"Toggle Fullscreen (F11 or Ctrl+Alt+Shift to restore toolbar)");
}

void MainWindow::applyFonts()
{
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontSmall_) DeleteObject(fontSmall_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontTitle_) DeleteObject(fontTitle_);
    if (fontHero_) DeleteObject(fontHero_);
    if (fontMono_) DeleteObject(fontMono_);

    fontNormal_ = theme::createUiFont(dpi_, 10, FW_NORMAL);
    fontSmall_ = theme::createUiFont(dpi_, 8, FW_SEMIBOLD);
    fontBold_ = theme::createUiFont(dpi_, 10, FW_SEMIBOLD);
    fontTitle_ = theme::createUiFont(dpi_, 13, FW_BOLD);
    fontHero_ = theme::createUiFont(dpi_, 16, FW_BOLD);
    fontMono_ = CreateFontW(
        -MulDiv(9, static_cast<int>(dpi_), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    HWND normalCtrls[] = {
        obLblSub_, obBtnKindGuac_, obBtnKindVnc_, obEditName_, obEditAddr_, obEditUser_, obEditPass_,
        obChkRemember_, obBtnPrimary_,
        btnAddServer_, btnSettings_, lblRightAddr_, editFilter_, btnRightRefresh_, btnRightEdit_,
        lblConnsEmpty_, btnLaunchConn_, lblVncInfo_, btnVncConnect_, btnVncEdit_,
        lblPortable_, btnLauncherLog_, lblStatus_,
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnLog_, btnFullscreen_,
        btnOverlayRetry_, btnOverlayLog_, btnOverlayCancel_, btnOverlayBack_,
    };
    for (HWND h : normalCtrls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    }

    HWND smallCtrls[] = {
        obLblName_, obLblAddr_, obLblUser_, obLblPass_, obBtnPassToggle_,
        lblServersHeader_, lblVncNote_,
    };
    for (HWND h : smallCtrls) {
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
    }

    if (obLblTitle_) SendMessageW(obLblTitle_, WM_SETFONT, reinterpret_cast<WPARAM>(fontHero_), TRUE);
    if (lblBrand_) SendMessageW(lblBrand_, WM_SETFONT, reinterpret_cast<WPARAM>(fontTitle_), TRUE);
    if (lblRightTitle_) SendMessageW(lblRightTitle_, WM_SETFONT, reinterpret_cast<WPARAM>(fontTitle_), TRUE);
    if (lblVncTitle_) SendMessageW(lblVncTitle_, WM_SETFONT, reinterpret_cast<WPARAM>(fontHero_), TRUE);
    if (lblVncAddr_) SendMessageW(lblVncAddr_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);
    if (lblSessionStats_) SendMessageW(lblSessionStats_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);

    if (listProfiles_) SendMessageW(listProfiles_, LB_SETITEMHEIGHT, 0, theme::scaleDpi(54, dpi_));
    if (listConns_) SendMessageW(listConns_, LB_SETITEMHEIGHT, 0, theme::scaleDpi(46, dpi_));

    if (diagEditLog_) SendMessageW(diagEditLog_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);
    if (diagChkHideHosts_) SendMessageW(diagChkHideHosts_, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    if (diagBtnCopy_) SendMessageW(diagBtnCopy_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);
    if (diagBtnClear_) SendMessageW(diagBtnClear_, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
}

void MainWindow::syncKeyboardHookState()
{
    if (mode_ == ViewMode::Session && sessionHasFirstFrame_ && sessionState_ == SessionState::Connected
        && config_.prefs().captureKeyboard) {
        kbHook_.install(
            hwnd_,
            [this](uint32_t sym, bool pressed) {
                if (mode_ == ViewMode::Session && session_ && sessionState_ == SessionState::Connected) {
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
    const uint32_t hadMask = mouseButtonMask_;
    mouseButtonMask_ = 0;
    // Strictly gate wire input on Connected so zero pointer/key instructions are sent
    // while Connecting, Waiting, or Prompting!
    if (mode_ != ViewMode::Session || !session_ || sessionState_ != SessionState::Connected) return;
    if (hadMask != 0) {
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

void MainWindow::syncLauncherViewMode()
{
    const ViewMode target = config_.profiles().empty() ? ViewMode::Onboarding : ViewMode::Launcher;
    switchMode(target);
}

void MainWindow::setOnboardingKind(ProfileKind kind)
{
    obKind_ = kind;
    const bool isVnc = (kind == ProfileKind::DirectVnc);
    SetWindowTextW(obLblAddr_, isVnc ? L"VNC HOST & PORT" : L"SERVER URL");
    SendMessageW(
        obEditAddr_, EM_SETCUEBANNER, FALSE,
        reinterpret_cast<LPARAM>(isVnc ? L"e.g. 192.168.1.50:5900" : L"e.g. home.example.ts.net:8459"));
    SetWindowTextW(obLblPass_, isVnc ? L"VNC PASSWORD (OPTIONAL)" : L"PASSWORD");
    SetWindowTextW(obBtnPrimary_, isVnc ? L"Save & Connect" : L"Save & Sign In");

    if (mode_ == ViewMode::Onboarding) {
        ShowWindow(obLblUser_, isVnc ? SW_HIDE : SW_SHOW);
        ShowWindow(obEditUser_, isVnc ? SW_HIDE : SW_SHOW);
    }
    InvalidateRect(obBtnKindGuac_, nullptr, FALSE);
    InvalidateRect(obBtnKindVnc_, nullptr, FALSE);
    InvalidateRect(obBtnPrimary_, nullptr, FALSE);
    layoutControls();
}

void MainWindow::submitOnboarding()
{
    const std::string addr = trim(getEditUtf8(obEditAddr_));
    if (addr.empty()) {
        setStatusText(obKind_ == ProfileKind::DirectVnc
                          ? "Please enter a VNC host and port (e.g. 192.168.1.50:5900)."
                          : "Please enter your Apache Guacamole server URL.",
                      true);
        SetFocus(obEditAddr_);
        return;
    }

    ServerProfile p;
    p.id = generateProfileId();
    p.kind = obKind_;
    p.name = trim(getEditUtf8(obEditName_));
    if (p.name.empty()) p.name = addr;
    p.address = addr;
    p.username = (obKind_ == ProfileKind::DirectVnc) ? "" : trim(getEditUtf8(obEditUser_));
    p.password = getEditUtf8(obEditPass_);
    p.rememberPassword = obRememberChecked_;

    const std::string newId = p.id;
    const ProfileKind newKind = p.kind;
    config_.upsertProfile(p);
    secureWipeString(p.password);
    config_.saveVault();

    // Clear onboarding inputs cleanly
    setEditUtf8(obEditName_, "");
    setEditUtf8(obEditAddr_, "");
    setEditUtf8(obEditUser_, "");
    wipeEditControl(obEditPass_);
    obPassRevealed_ = false;
    SendMessageW(obEditPass_, EM_SETPASSWORDCHAR, static_cast<WPARAM>(0x25CF), 0);
    SetWindowTextW(obBtnPassToggle_, L"Show");

    refreshProfileList();
    syncLauncherViewMode();
    selectProfileById(newId, /*autoLoad=*/false);

    if (newKind == ProfileKind::DirectVnc) {
        if (const ServerProfile* saved = config_.findProfile(newId)) {
            launchDirectVnc(*saved);
        }
    } else {
        signInOrConnectSelected();
    }
}

void MainWindow::switchMode(ViewMode mode)
{
    mode_ = mode;
    framePending_.store(false, std::memory_order_release);
    focusedEdit_ = nullptr;

    const bool isOb = (mode == ViewMode::Onboarding);
    const bool isLnch = (mode == ViewMode::Launcher);
    const bool isSess = (mode == ViewMode::Session);

    const int showOb = isOb ? SW_SHOW : SW_HIDE;
    const int showLnch = isLnch ? SW_SHOW : SW_HIDE;
    const int showSess = (isSess && !fullscreen_) ? SW_SHOW : SW_HIDE;
    const int showFooter = (isOb || isLnch) ? SW_SHOW : SW_HIDE;

    HWND onboardingCtrls[] = {
        obLblTitle_, obLblSub_, obBtnKindGuac_, obBtnKindVnc_,
        obLblName_, obEditName_, obLblAddr_, obEditAddr_,
        obLblUser_, obEditUser_, obLblPass_, obEditPass_, obBtnPassToggle_,
        obChkRemember_, obBtnPrimary_,
    };
    for (HWND h : onboardingCtrls) {
        if (h) ShowWindow(h, showOb);
    }

    HWND launcherCtrls[] = {
        lblBrand_, lblServersHeader_, listProfiles_, btnAddServer_, btnSettings_,
        lblRightTitle_, lblRightAddr_, editFilter_, btnRightRefresh_, btnRightEdit_,
        listConns_, lblConnsEmpty_, btnLaunchConn_,
        lblVncTitle_, lblVncAddr_, lblVncInfo_, lblVncNote_, btnVncConnect_, btnVncEdit_,
    };
    for (HWND h : launcherCtrls) {
        if (h) ShowWindow(h, showLnch);
    }

    HWND sharedFooterCtrls[] = {lblPortable_, btnLauncherLog_, lblStatus_};
    for (HWND h : sharedFooterCtrls) {
        if (h) ShowWindow(h, showFooter);
    }

    HWND sessionCtrls[] = {
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnLog_, btnFullscreen_, lblSessionStats_,
    };
    for (HWND h : sessionCtrls) {
        if (h) ShowWindow(h, showSess);
    }

    if (isSess) {
        layoutControls();
        RECT crc{};
        GetClientRect(canvasHwnd_, &crc);
        renderer_.setScaleFit(config_.prefs().scaleFit);
        renderer_.setCasLevel(config_.prefs().casSharpness);
        renderer_.initialize(
            canvasHwnd_,
            std::max(1, static_cast<int>(crc.right - crc.left)),
            std::max(1, static_cast<int>(crc.bottom - crc.top)));
        updateToolbarLabels();
        updateSessionStatsText();
        updateOverlayVisibility();
        syncKeyboardHookState();
    } else {
        if (overlayHwnd_) ShowWindow(overlayHwnd_, SW_HIDE);
        if (canvasHwnd_) ShowWindow(canvasHwnd_, SW_HIDE);
        updateOverlayAnimationTimer();
        syncKeyboardHookState();
        if (fullscreen_) toggleFullscreen();
        renderer_.shutdown();
        SetWindowTextW(hwnd_, L"OpenMobileGuac Desktop");

        if (isOb) {
            const bool isVnc = (obKind_ == ProfileKind::DirectVnc);
            ShowWindow(obLblUser_, isVnc ? SW_HIDE : SW_SHOW);
            ShowWindow(obEditUser_, isVnc ? SW_HIDE : SW_SHOW);
            setStatusText("");
        } else {
            updateRightPaneForSelection();
        }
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
        rcUnencryptedPill_ = {};
        if (!fullscreen_) {
            int x = S(10);
            const int y = S(6);
            const int bh = S(30);
            const int gap = S(5);
            auto place = [&](HWND ctrl, int bw) {
                MoveWindow(ctrl, x, y, bw, bh, TRUE);
                x += bw + gap;
            };
            place(btnBack_, S(76));
            place(btnReconnect_, S(76));
            place(btnSpeedQuality_, S(64));
            place(btnCas_, S(78));
            place(btnCaptureKeys_, S(94));
            place(btnScale_, S(44));
            place(btnCad_, S(84));
            place(btnLog_, S(44));
            place(btnFullscreen_, S(74));

            if (sessionUnencrypted_) {
                const int pillW = S(92);
                const int pillH = S(22);
                const int py = (barH - pillH) / 2;
                rcUnencryptedPill_ = {x + S(2), py, x + S(2) + pillW, py + pillH};
                x += pillW + S(8);
            }
            const int remW = std::max(S(60), w - x - S(10));
            MoveWindow(lblSessionStats_, x, y, remW, bh, TRUE);
        }
        const int canvasH = std::max(1, h - barH);
        if (canvasHwnd_) {
            MoveWindow(canvasHwnd_, 0, barH, w, canvasH, TRUE);
        }
        if (overlayHwnd_) {
            MoveWindow(overlayHwnd_, 0, barH, w, canvasH, TRUE);
            layoutOverlayButtons();
        }
        if (w > 1 && canvasH > 1) {
            renderer_.resizeSwapChain(w, canvasH);
            if (session_ && sessionState_ == SessionState::Connected) {
                SetTimer(hwnd_, kResizeDebounceTimerId, 250, nullptr);
            }
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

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

    const int boxH = std::max(S(36), textH + S(14));
    const int padX = S(10);
    const int padY = std::max(2, (boxH - textH) / 2);

    // ---- State A: Centered First-Run Onboarding Card ----
    if (mode_ == ViewMode::Onboarding) {
        const int outer = S(20);
        const int footerH = S(34);
        const int statusH = S(22);
        // Compute card height dynamically so it stays vertically centered with generous margin
        const int cardW = std::min(S(540), std::max(S(420), w - outer * 2));
        const int cardPad = S(24);
        const int innerW = cardW - cardPad * 2;
        const bool isVnc = (obKind_ == ProfileKind::DirectVnc);

        const int iconH = S(38);
        const int titleH = S(28);
        const int subH = S(34);
        const int segH = S(32);
        const int lblH = S(16);
        const int chkH = S(26);
        const int primH = S(38);
        const int rowGap = S(14);
        const int colGap = S(14);
        const int contentH = cardPad + iconH + S(10) + titleH + S(4) + subH + S(14) + segH + S(18)
            + (lblH + S(4) + boxH + rowGap) * 2
            + chkH + S(14) + primH + cardPad;

        const int availH = std::max(contentH, h - footerH - statusH - S(16));
        const int cardX = (w - cardW) / 2;
        const int cardY = std::max(S(14), (availH - contentH) / 2);
        rcObCard_ = {cardX, cardY, cardX + cardW, cardY + contentH};

        const int x0 = cardX + cardPad;
        int y = cardY + cardPad + iconH + S(10);
        MoveWindow(obLblTitle_, x0, y, innerW, titleH, TRUE);
        y += titleH + S(4);
        MoveWindow(obLblSub_, x0, y, innerW, subH, TRUE);
        y += subH + S(14);

        const int segGap = S(8);
        const int segW = (innerW - segGap) / 2;
        MoveWindow(obBtnKindGuac_, x0, y, segW, segH, TRUE);
        MoveWindow(obBtnKindVnc_, x0 + segW + segGap, y, innerW - segW - segGap, segH, TRUE);
        y += segH + S(18);

        // Row 1: Label (38%) + Server URL / Host:Port (62%)
        const int col1W = (innerW - colGap) * 38 / 100;
        const int col2X = x0 + col1W + colGap;
        const int col2W = innerW - col1W - colGap;
        MoveWindow(obLblName_, x0, y, col1W, lblH, TRUE);
        MoveWindow(obLblAddr_, col2X, y, col2W, lblH, TRUE);
        y += lblH + S(4);
        rcObInputBoxes_[0] = {x0, y, x0 + col1W, y + boxH};
        MoveWindow(obEditName_, x0 + padX, y + padY, std::max(20, col1W - padX * 2), textH, TRUE);
        rcObInputBoxes_[1] = {col2X, y, col2X + col2W, y + boxH};
        MoveWindow(obEditAddr_, col2X + padX, y + padY, std::max(20, col2W - padX * 2), textH, TRUE);
        y += boxH + rowGap;

        // Row 2: Username (42%) + Password (58%) for Guac; full-width Password for Direct VNC
        const int toggleW = S(50);
        const int toggleH = S(24);
        if (!isVnc) {
            const int uW = (innerW - colGap) * 42 / 100;
            const int pX = x0 + uW + colGap;
            const int pW = innerW - uW - colGap;
            MoveWindow(obLblUser_, x0, y, uW, lblH, TRUE);
            MoveWindow(obLblPass_, pX, y, pW, lblH, TRUE);
            y += lblH + S(4);
            rcObInputBoxes_[2] = {x0, y, x0 + uW, y + boxH};
            MoveWindow(obEditUser_, x0 + padX, y + padY, std::max(20, uW - padX * 2), textH, TRUE);
            rcObInputBoxes_[3] = {pX, y, pX + pW, y + boxH};
            MoveWindow(obEditPass_, pX + padX, y + padY, std::max(20, pW - padX * 2 - toggleW - S(6)), textH, TRUE);
            MoveWindow(obBtnPassToggle_, pX + pW - padX - toggleW + S(4), y + (boxH - toggleH) / 2, toggleW, toggleH, TRUE);
        } else {
            rcObInputBoxes_[2] = {};
            MoveWindow(obLblPass_, x0, y, innerW, lblH, TRUE);
            y += lblH + S(4);
            rcObInputBoxes_[3] = {x0, y, x0 + innerW, y + boxH};
            MoveWindow(obEditPass_, x0 + padX, y + padY, std::max(20, innerW - padX * 2 - toggleW - S(6)), textH, TRUE);
            MoveWindow(obBtnPassToggle_, x0 + innerW - padX - toggleW + S(4), y + (boxH - toggleH) / 2, toggleW, toggleH, TRUE);
        }
        y += boxH + rowGap;

        MoveWindow(obChkRemember_, x0, y, innerW, chkH, TRUE);
        y += chkH + S(14);
        MoveWindow(obBtnPrimary_, x0, y, innerW, primH, TRUE);

        // Compact footer at bottom
        const int footY = h - footerH - S(10);
        const int logW = S(68);
        MoveWindow(lblStatus_, cardX, rcObCard_.bottom + S(8), cardW, statusH, TRUE);
        MoveWindow(lblPortable_, outer, footY + S(7), std::max(S(120), w - outer * 2 - logW - S(12)), S(20), TRUE);
        MoveWindow(btnLauncherLog_, w - outer - logW, footY + S(2), logW, S(30), TRUE);

        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // ---- State B: Everyday Launcher (Left Sidebar + Full-Height Right Pane) ----
    const int outer = S(16);
    const int cardPad = S(16);
    const int gap = S(14);
    const int statusH = S(22);
    const int contentBottom = h - outer - statusH - S(6);
    const int leftW = std::min(S(284), std::max(S(246), S(270)));

    // Left Sidebar Card
    rcSidebarCard_ = {outer, outer, outer + leftW, contentBottom};
    const int sx = rcSidebarCard_.left + cardPad;
    const int sw = leftW - cardPad * 2;
    const int iconSz = S(28);
    const int brandY = rcSidebarCard_.top + cardPad;
    const int verW = S(52);
    const int verH = S(20);
    MoveWindow(lblBrand_, sx + iconSz + S(10), brandY + S(2), std::max(S(90), sw - iconSz - S(14) - verW), S(24), TRUE);
    rcVersionBadge_ = {sx + sw - verW, brandY + S(4), sx + sw, brandY + S(4) + verH};

    const int secY = brandY + iconSz + S(16);
    MoveWindow(lblServersHeader_, sx, secY, sw, S(16), TRUE);

    const int btnH = S(34);
    const int sideBtnY = rcSidebarCard_.bottom - cardPad - btnH;
    const int sideListTop = secY + S(22);
    const int sideListH = std::max(S(80), sideBtnY - sideListTop - S(12));
    MoveWindow(listProfiles_, sx, sideListTop, sw, sideListH, TRUE);

    const int sideGap = S(8);
    const int setW = S(86);
    const int addW = std::max(S(96), sw - setW - sideGap);
    MoveWindow(btnAddServer_, sx, sideBtnY, addW, btnH, TRUE);
    MoveWindow(btnSettings_, sx + addW + sideGap, sideBtnY, sw - addW - sideGap, btnH, TRUE);

    // Full-Height Right Card (NO top credential form!)
    const int rx = rcSidebarCard_.right + gap;
    const int rw = std::max(S(380), w - rx - outer);
    rcRightCard_ = {rx, outer, rx + rw, contentBottom};

    const int cx = rcRightCard_.left + cardPad;
    const int cw = rw - cardPad * 2;
    const int hdrTop = rcRightCard_.top + cardPad;

    const ServerProfile* selProf = config_.findProfile(selectedProfileId_);
    const bool isVnc = (selProf && selProf->kind == ProfileKind::DirectVnc);

    // Right-aligned header actions
    const int hdrBtnH = S(32);
    const int editW = S(64);
    const int refreshW = S(84);
    const int filterW = isVnc ? 0 : std::min(S(210), std::max(S(130), cw * 28 / 100));
    const int hdrGap = S(8);

    int rightEdge = cx + cw;
    MoveWindow(btnRightEdit_, rightEdge - editW, hdrTop + S(4), editW, hdrBtnH, TRUE);
    rightEdge -= (editW + hdrGap);
    MoveWindow(btnRightRefresh_, rightEdge - refreshW, hdrTop + S(4), refreshW, hdrBtnH, TRUE);
    rightEdge -= (refreshW + hdrGap);

    if (!isVnc) {
        const int fBoxH = std::max(S(32), textH + S(10));
        const int fPadY = std::max(2, (fBoxH - textH) / 2);
        rcFilterBox_ = {rightEdge - filterW, hdrTop + S(4), rightEdge, hdrTop + S(4) + fBoxH};
        MoveWindow(editFilter_, rcFilterBox_.left + padX, rcFilterBox_.top + fPadY,
                   std::max(20, filterW - padX * 2), textH, TRUE);
        rightEdge -= (filterW + S(12));
    } else {
        rcFilterBox_ = {};
    }

    // Left side of right header: Protocol pill + Server title + subtle address
    const int pillW = S(46);
    const int pillH = S(20);
    rcRightProtoPill_ = {cx, hdrTop + S(4), cx + pillW, hdrTop + S(4) + pillH};
    const int titleX = rcRightProtoPill_.right + S(10);
    const int titleW = std::max(S(80), rightEdge - titleX);
    MoveWindow(lblRightTitle_, titleX, hdrTop + S(1), titleW, S(24), TRUE);
    MoveWindow(lblRightAddr_, cx, hdrTop + S(28), std::max(S(120), rightEdge - cx), S(18), TRUE);

    const int divY = hdrTop + S(54);
    rcRightDivider_ = {cx, divY, cx + cw, divY + 1};

    // Bottom footer row inside Right Card
    const int footH = S(34);
    const int footY = rcRightCard_.bottom - cardPad - footH;
    const int logBtnW = S(64);
    MoveWindow(btnLauncherLog_, cx + cw - logBtnW, footY, logBtnW, footH, TRUE);

    const int bodyTop = divY + S(14);
    const int bodyBottom = footY - S(12);
    const int bodyH = std::max(S(80), bodyBottom - bodyTop);

    if (!isVnc) {
        rcVncHeroCard_ = {};
        rcVncHeroPill_ = {};
        MoveWindow(listConns_, cx, bodyTop, cw, bodyH, TRUE);
        MoveWindow(lblConnsEmpty_, cx + S(24), bodyTop + std::max(0, bodyH / 2 - S(36)),
                   cw - S(48), S(76), TRUE);

        const int openW = S(204);
        MoveWindow(btnLaunchConn_, cx, footY, openW, footH, TRUE);
        const int portX = cx + openW + S(14);
        const int portW = std::max(S(60), (cx + cw - logBtnW - S(10)) - portX);
        MoveWindow(lblPortable_, portX, footY + S(7), portW, S(20), TRUE);
    } else {
        // Centered Direct VNC hero card inside the right body
        const int heroW = std::min(S(460), cw - S(24));
        const int heroH = S(256);
        const int hx = cx + (cw - heroW) / 2;
        const int hy = bodyTop + std::max(0, (bodyH - heroH) / 2);
        rcVncHeroCard_ = {hx, hy, hx + heroW, hy + heroH};

        const int hp = S(24);
        const int hiw = heroW - hp * 2;
        const int pillVw = S(148);
        rcVncHeroPill_ = {hx + (heroW - pillVw) / 2, hy + S(24), hx + (heroW + pillVw) / 2, hy + S(46)};

        int vy = hy + S(58);
        MoveWindow(lblVncTitle_, hx + hp, vy, hiw, S(30), TRUE);
        vy += S(34);
        MoveWindow(lblVncAddr_, hx + hp, vy, hiw, S(20), TRUE);
        vy += S(28);
        MoveWindow(lblVncInfo_, hx + hp, vy, hiw, S(20), TRUE);
        vy += S(24);
        MoveWindow(lblVncNote_, hx + hp, vy, hiw, S(32), TRUE);
        vy += S(44);

        const int connW = S(156);
        const int edW = S(116);
        const int vGap = S(10);
        const int totalV = connW + vGap + edW;
        const int vx = hx + (heroW - totalV) / 2;
        MoveWindow(btnVncConnect_, vx, vy, connW, S(36), TRUE);
        MoveWindow(btnVncEdit_, vx + connW + vGap, vy, edW, S(36), TRUE);

        MoveWindow(lblPortable_, cx, footY + S(7), std::max(S(80), cw - logBtnW - S(12)), S(20), TRUE);
    }

    MoveWindow(lblStatus_, outer + S(2), h - statusH - S(6), w - outer * 2, statusH, TRUE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::paintOnboardingBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    FillRect(memDc, &client, brWindow_);
    theme::fillRoundRect(memDc, rcObCard_, static_cast<float>(S(12)), theme::kBgCard, theme::kBorder, 1.0f);

    if (iconLarge_) {
        const int sz = S(36);
        const int ix = (rcObCard_.left + rcObCard_.right - sz) / 2;
        const int iy = rcObCard_.top + S(24);
        DrawIconEx(memDc, ix, iy, iconLarge_, sz, sz, 0, nullptr, DI_NORMAL);
    }

    const HWND edits[4] = {obEditName_, obEditAddr_, obEditUser_, obEditPass_};
    const float inRad = static_cast<float>(S(7));
    for (int i = 0; i < 4; ++i) {
        if (rcObInputBoxes_[i].right <= rcObInputBoxes_[i].left) continue;
        const bool focused = (focusedEdit_ != nullptr && focusedEdit_ == edits[i]);
        theme::fillRoundRect(
            memDc, rcObInputBoxes_[i], inRad, theme::kBgInput,
            focused ? theme::kFocusRing : theme::kBorderStrong,
            focused ? 1.5f : 1.0f);
    }

    BitBlt(hdc, 0, 0, cw, ch, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
}

void MainWindow::paintLauncherBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    FillRect(memDc, &client, brWindow_);

    const float rad = static_cast<float>(S(10));
    theme::fillRoundRect(memDc, rcSidebarCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);
    theme::fillRoundRect(memDc, rcRightCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);

    if (iconLarge_) {
        const int sz = S(28);
        DrawIconEx(
            memDc,
            rcSidebarCard_.left + S(16),
            rcSidebarCard_.top + S(16),
            iconLarge_, sz, sz, 0, nullptr, DI_NORMAL);
    }

    SetBkMode(memDc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(memDc, fontSmall_);

    // Version pill badge in top-right of left column
    theme::fillRoundRect(memDc, rcVersionBadge_, static_cast<float>(S(5)), theme::kBgInput, theme::kBorder, 1.0f);
    SetTextColor(memDc, theme::kTextSecondary);
    const std::wstring verStr = toWide(std::string("v") + OMG_DESKTOP_VERSION);
    DrawTextW(memDc, verStr.c_str(), -1, &rcVersionBadge_, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Selected server protocol pill in right pane header
    const ServerProfile* selProf = config_.findProfile(selectedProfileId_);
    if (selProf && rcRightProtoPill_.right > rcRightProtoPill_.left) {
        const bool isVnc = (selProf->kind == ProfileKind::DirectVnc);
        theme::fillRoundRect(
            memDc, rcRightProtoPill_, static_cast<float>(S(5)),
            isVnc ? theme::kSkyBadgeBg : theme::kAccentSoft,
            isVnc ? theme::kSkyBadgeText : theme::kAccent, 1.0f);
        SetTextColor(memDc, isVnc ? theme::kSkyBadgeText : theme::kAccentText);
        DrawTextW(memDc, isVnc ? L"VNC" : L"GUAC", -1, &rcRightProtoPill_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // Subtle divider under right pane header
    if (rcRightDivider_.right > rcRightDivider_.left) {
        HPEN pen = CreatePen(PS_SOLID, 1, theme::kBorder);
        HGDIOBJ oldPen = SelectObject(memDc, pen);
        MoveToEx(memDc, rcRightDivider_.left, rcRightDivider_.top, nullptr);
        LineTo(memDc, rcRightDivider_.right, rcRightDivider_.top);
        SelectObject(memDc, oldPen);
        DeleteObject(pen);
    }

    // Filter rounded input box (Guac only)
    if (rcFilterBox_.right > rcFilterBox_.left) {
        const bool focused = (focusedEdit_ != nullptr && focusedEdit_ == editFilter_);
        theme::fillRoundRect(
            memDc, rcFilterBox_, static_cast<float>(S(7)), theme::kBgInput,
            focused ? theme::kFocusRing : theme::kBorderStrong,
            focused ? 1.5f : 1.0f);
    }

    // Direct VNC hero inner card (VNC only)
    if (rcVncHeroCard_.right > rcVncHeroCard_.left) {
        theme::fillRoundRect(
            memDc, rcVncHeroCard_, static_cast<float>(S(12)),
            theme::kBgWindow, theme::kBorder, 1.0f);
        theme::fillRoundRect(
            memDc, rcVncHeroPill_, static_cast<float>(S(5)),
            theme::kSkyBadgeBg, theme::kSkyBadgeText, 1.0f);
        SetTextColor(memDc, theme::kSkyBadgeText);
        DrawTextW(memDc, L"DIRECT VNC · RFB 3.8", -1, &rcVncHeroPill_, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    SelectObject(memDc, oldFont);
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

        if (sessionUnencrypted_ && rcUnencryptedPill_.right > rcUnencryptedPill_.left) {
            theme::fillRoundRect(
                hdc, rcUnencryptedPill_,
                static_cast<float>(theme::scaleDpi(5, dpi_)),
                theme::kAmberBadgeBg, theme::kAmberBadgeText, 1.0f);
            SetBkMode(hdc, TRANSPARENT);
            HGDIOBJ oldF = SelectObject(hdc, fontSmall_);
            SetTextColor(hdc, theme::kAmberBadgeText);
            DrawTextW(hdc, L"UNENCRYPTED", -1, &rcUnencryptedPill_, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }

        HPEN pen = CreatePen(PS_SOLID, 1, theme::kBorder);
        HGDIOBJ old = SelectObject(hdc, pen);
        MoveToEx(hdc, 0, bar.bottom - 1, nullptr);
        LineTo(hdc, bar.right, bar.bottom - 1);
        SelectObject(hdc, old);
        DeleteObject(pen);
    }
}

RECT MainWindow::computeOverlayCardRect(int cw, int ch) const noexcept
{
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };
    const int cardW = std::min(S(440), std::max(S(280), cw - S(32)));
    const int cardH = S(246);
    const int cx = (cw - cardW) / 2;
    const int cy = (ch - cardH) / 2;
    return {cx, cy, cx + cardW, cy + cardH};
}

void MainWindow::layoutOverlayButtons()
{
    if (!overlayHwnd_) return;
    RECT rc{};
    GetClientRect(overlayHwnd_, &rc);
    const int cw = std::max(1, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));
    const RECT card = computeOverlayCardRect(cw, ch);
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    const bool waitingFirstFrame = (sessionState_ == SessionState::Connected && !sessionHasFirstFrame_);
    const bool busy = (sessionState_ == SessionState::Connecting
                       || sessionState_ == SessionState::Waiting
                       || sessionState_ == SessionState::Prompting
                       || waitingFirstFrame);
    const int btnH = S(34);
    const int btnY = card.bottom - S(20) - btnH;
    const int gap = S(8);

    if (busy) {
        ShowWindow(btnOverlayRetry_, SW_HIDE);
        ShowWindow(btnOverlayBack_, SW_HIDE);
        ShowWindow(btnOverlayLog_, SW_SHOW);
        ShowWindow(btnOverlayCancel_, SW_SHOW);

        const int wLog = S(104);
        const int wCan = S(104);
        const int totalW = wLog + gap + wCan;
        const int startX = card.left + ((card.right - card.left) - totalW) / 2;
        MoveWindow(btnOverlayLog_, startX, btnY, wLog, btnH, TRUE);
        MoveWindow(btnOverlayCancel_, startX + wLog + gap, btnY, wCan, btnH, TRUE);
    } else {
        ShowWindow(btnOverlayCancel_, SW_HIDE);
        ShowWindow(btnOverlayRetry_, SW_SHOW);
        ShowWindow(btnOverlayLog_, SW_SHOW);
        ShowWindow(btnOverlayBack_, SW_SHOW);

        SetWindowTextW(btnOverlayRetry_, sessionIsTokenExpired_ ? L"Sign In Again" : L"Retry");
        const int wRetry = sessionIsTokenExpired_ ? S(124) : S(94);
        const int wLog = S(96);
        const int wBack = S(102);
        const int totalW = wRetry + gap + wLog + gap + wBack;
        const int startX = card.left + ((card.right - card.left) - totalW) / 2;
        MoveWindow(btnOverlayRetry_, startX, btnY, wRetry, btnH, TRUE);
        MoveWindow(btnOverlayLog_, startX + wRetry + gap, btnY, wLog, btnH, TRUE);
        MoveWindow(btnOverlayBack_, startX + wRetry + gap + wLog + gap, btnY, wBack, btnH, TRUE);
        InvalidateRect(btnOverlayRetry_, nullptr, FALSE);
    }
}

void MainWindow::updateOverlayAnimationTimer()
{
    if (!hwnd_) return;
    const bool waitingFirstFrame = (sessionState_ == SessionState::Connected && !sessionHasFirstFrame_);
    const bool needAnim = (mode_ == ViewMode::Session)
        && overlayHwnd_ && IsWindowVisible(overlayHwnd_)
        && (sessionState_ == SessionState::Connecting
            || sessionState_ == SessionState::Waiting
            || waitingFirstFrame);

    if (needAnim && !overlayAnimRunning_) {
        SetTimer(hwnd_, kOverlayAnimTimerId, 33, nullptr);
        overlayAnimRunning_ = true;
    } else if (!needAnim && overlayAnimRunning_) {
        KillTimer(hwnd_, kOverlayAnimTimerId);
        overlayAnimRunning_ = false;
    }
}

void MainWindow::updateOverlayVisibility()
{
    if (!overlayHwnd_ || !canvasHwnd_) return;
    if (mode_ != ViewMode::Session) {
        ShowWindow(overlayHwnd_, SW_HIDE);
        ShowWindow(canvasHwnd_, SW_HIDE);
        updateOverlayAnimationTimer();
        return;
    }

    const bool showOverlay = (!sessionHasFirstFrame_ || sessionState_ != SessionState::Connected);
    if (showOverlay) {
        ShowWindow(canvasHwnd_, SW_HIDE);
        layoutOverlayButtons();
        ShowWindow(overlayHwnd_, SW_SHOW);
        SetWindowPos(overlayHwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        InvalidateRect(overlayHwnd_, nullptr, FALSE);
    } else {
        ShowWindow(overlayHwnd_, SW_HIDE);
        ShowWindow(canvasHwnd_, SW_SHOW);
        SetFocus(canvasHwnd_);
    }
    updateOverlayAnimationTimer();
    syncKeyboardHookState();
}

void MainWindow::paintOverlay(HDC hdc)
{
    RECT client{};
    GetClientRect(overlayHwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    FillRect(mem, &client, brWindow_);

    const RECT card = computeOverlayCardRect(cw, ch);
    theme::fillRoundRect(mem, card, static_cast<float>(S(12)), theme::kBgCard, theme::kBorder, 1.0f);

    const int pad = S(22);
    const int cardMidX = (card.left + card.right) / 2;
    const bool waitingFirstFrame = (sessionState_ == SessionState::Connected && !sessionHasFirstFrame_);
    const bool spinning = (sessionState_ == SessionState::Connecting
                           || sessionState_ == SessionState::Waiting
                           || waitingFirstFrame);
    const int64_t elapsedMs = (sessionConnectStartMs_ > 0) ? std::max<int64_t>(0, nowMs() - sessionConnectStartMs_) : 0;
    const int elapsedSec = static_cast<int>(elapsedMs / 1000);
    const bool slowConnect = spinning && (elapsedMs >= 8000);

    SetBkMode(mem, TRANSPARENT);
    HGDIOBJ oldF = SelectObject(mem, fontNormal_);

    int y = card.top + S(22);
    if (spinning) {
        const float r = static_cast<float>(S(16));
        theme::drawSpinnerArc(
            mem,
            static_cast<float>(cardMidX),
            static_cast<float>(y) + r,
            r,
            overlaySpinnerAngle_,
            115.0f,
            theme::kBorder,
            slowConnect ? theme::kAmberBadgeText : theme::kAccent,
            static_cast<float>(S(3)));
        y += S(44);
    } else {
        const wchar_t* badgeText = L"DISCONNECTED";
        COLORREF bBg = theme::kBgInput;
        COLORREF bFg = theme::kTextSecondary;
        if (sessionState_ == SessionState::Prompting) {
            badgeText = L"AUTHENTICATION";
            bBg = theme::kAccentSoft;
            bFg = theme::kAccentText;
        } else if (sessionState_ == SessionState::Error) {
            badgeText = sessionIsTokenExpired_
                ? L"SIGN-IN EXPIRED"
                : (sessionIsAuthError_ ? L"AUTHENTICATION FAILED" : L"CONNECTION ERROR");
            bBg = theme::kDangerBg;
            bFg = theme::kDangerText;
        }
        const int bw = S(176);
        const int bh = S(24);
        RECT badgeRc{cardMidX - bw / 2, y + S(4), cardMidX + bw / 2, y + S(4) + bh};
        theme::fillRoundRect(mem, badgeRc, static_cast<float>(S(6)), bBg, bFg, 1.0f);
        SelectObject(mem, fontSmall_);
        SetTextColor(mem, bFg);
        DrawTextW(mem, badgeText, -1, &badgeRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        y += S(40);
    }

    std::string heading = sessionStatusHeading_;
    if (slowConnect) {
        heading = "Still connecting — waking the host?";
    } else if (waitingFirstFrame && (heading.empty() || heading == "Connected")) {
        heading = "Waiting for remote screen...";
    } else if (heading.empty()) {
        switch (sessionState_) {
        case SessionState::Connecting: heading = "Connecting..."; break;
        case SessionState::Waiting: heading = "Waiting for remote screen..."; break;
        case SessionState::Prompting: heading = "Waiting for credentials..."; break;
        case SessionState::Connected: heading = "Connected"; break;
        case SessionState::Error: heading = "Connection failed"; break;
        case SessionState::Disconnected: heading = "Disconnected"; break;
        }
    }

    RECT rHead{card.left + pad, y, card.right - pad, y + S(26)};
    SelectObject(mem, fontTitle_);
    SetTextColor(mem, slowConnect ? theme::kAmberBadgeText : theme::kTextPrimary);
    DrawTextW(mem, toWide(heading).c_str(), -1, &rHead, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    y += S(30);

    std::string detail = sessionStatusDetail_;
    if (spinning) {
        if (detail.empty()) {
            detail = (sessionState_ == SessionState::Connecting)
                ? "Establishing connection to " + sessionTitle_
                : "Negotiating display session...";
        }
        detail += "  (" + std::to_string(elapsedSec) + "s)";
    } else if (detail.empty()) {
        detail = (sessionState_ == SessionState::Prompting)
            ? "Complete the credential prompt to continue."
            : "The remote session is not active.";
    }

    RECT rDetail{card.left + pad, y, card.right - pad, y + S(48)};
    SelectObject(mem, fontNormal_);
    SetTextColor(mem, theme::kTextSecondary);
    DrawTextW(mem, toWide(detail).c_str(), -1, &rDetail, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);

    if (slowConnect) {
        RECT rSlow{card.left + pad, y + S(48), card.right - pad, y + S(70)};
        theme::fillRoundRect(mem, rSlow, static_cast<float>(S(6)), theme::kAmberBadgeBg, theme::kAmberBadgeText, 1.0f);
        SelectObject(mem, fontSmall_);
        SetTextColor(mem, theme::kAmberBadgeText);
        DrawTextW(mem, L"Taking longer than usual — check View Log for live handshake details.", -1, &rSlow,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    } else if (sessionUnencrypted_) {
        RECT rUnenc{cardMidX - S(104), y + S(50), cardMidX + S(104), y + S(70)};
        theme::fillRoundRect(mem, rUnenc, static_cast<float>(S(5)), theme::kAmberBadgeBg, theme::kAmberBadgeText, 1.0f);
        SelectObject(mem, fontSmall_);
        SetTextColor(mem, theme::kAmberBadgeText);
        DrawTextW(mem, L"UNENCRYPTED CONNECTION", -1, &rUnenc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    SelectObject(mem, oldF);
    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void MainWindow::handleOverlayCommand(int id)
{
    switch (id) {
    case IDC_OV_RETRY:
        if (sessionIsTokenExpired_) {
            disconnectToLauncher();
            secureWipeString(activeAuth_.authToken);
            activeAuth_ = {};
            activeAuthProfileId_.clear();
            setStatusText("Your Guacamole session token expired — signing in again...", true);
            signInOrConnectSelected({}, false, /*promptPasswordIfMissing=*/true);
        } else {
            reconnectCurrentSession();
        }
        break;
    case IDC_OV_LOG:
        openDiagnosticsWindow();
        break;
    case IDC_OV_CANCEL:
        stopActiveSession();
        sessionState_ = SessionState::Disconnected;
        sessionStatusHeading_ = "Connection cancelled";
        sessionStatusDetail_ = "You cancelled the connection attempt.";
        sessionIsAuthError_ = false;
        sessionIsTokenExpired_ = false;
        updateSessionStatsText();
        updateOverlayVisibility();
        break;
    case IDC_OV_BACK:
        disconnectToLauncher();
        break;
    default:
        break;
    }
}

void MainWindow::drawOwnerButton(const DRAWITEMSTRUCT& dis)
{
    const int id = static_cast<int>(dis.CtlID);
    if (id == IDC_OB_CHK_REMEMBER || id == IDC_DIAG_HIDE_HOSTS) {
        drawOwnerCheckbox(dis);
        return;
    }

    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis.itemState & ODS_DISABLED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const bool hovered = (hoveredControl_ == dis.hwndItem) && !disabled;

    if (id == IDC_OB_PASS_TOGGLE) {
        FillRect(dis.hDC, &dis.rcItem, brInput_);
        RECT rc = dis.rcItem;
        const COLORREF fill = hovered ? theme::kBgButtonHover : theme::kBgCard;
        const COLORREF border = focused ? theme::kFocusRing : theme::kBorderStrong;
        theme::fillRoundRect(dis.hDC, rc, static_cast<float>(theme::scaleDpi(5, dpi_)), fill, border, 1.0f);
        wchar_t cap[32]{};
        GetWindowTextW(dis.hwndItem, cap, static_cast<int>(std::size(cap)));
        SetBkMode(dis.hDC, TRANSPARENT);
        SetTextColor(dis.hDC, hovered ? theme::kTextPrimary : theme::kTextSecondary);
        HGDIOBJ oldF = SelectObject(dis.hDC, fontSmall_);
        DrawTextW(dis.hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dis.hDC, oldF);
        return;
    }

    const bool isPrimary = (id == IDC_OB_BTN_PRIMARY || id == IDC_BTN_LAUNCH_CONN
                            || id == IDC_BTN_VNC_CONNECT || id == IDC_OV_RETRY || id == IDC_DIAG_COPY);
    const bool isAccentSubtle = (id == IDC_BTN_ADD_SERVER);
    const bool isDanger = (id == IDC_OV_CANCEL);
    const bool isToggleActive =
        (id == IDC_OB_KIND_GUAC && obKind_ == ProfileKind::Guacamole)
        || (id == IDC_OB_KIND_VNC && obKind_ == ProfileKind::DirectVnc)
        || (id == IDC_TB_SPEED && config_.prefs().speedMode)
        || (id == IDC_TB_CAS && config_.prefs().casSharpness > 0)
        || (id == IDC_TB_CAPTURE && config_.prefs().captureKeyboard)
        || (id == IDC_TB_LOG && diagHwnd_ != nullptr && IsWindow(diagHwnd_))
        || isAccentSubtle;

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

    HWND parent = GetParent(dis.hwndItem);
    HBRUSH parentBg = brCard_;
    if (parent == overlayHwnd_) {
        parentBg = brCard_;
    } else if (parent == diagHwnd_) {
        parentBg = brWindow_;
    } else if (mode_ == ViewMode::Session) {
        parentBg = brToolbar_;
    } else if (mode_ == ViewMode::Onboarding && id == IDC_BTN_LAUNCHER_LOG) {
        parentBg = brWindow_;
    } else if (id == IDC_BTN_VNC_CONNECT || id == IDC_BTN_VNC_EDIT) {
        parentBg = brWindow_;
    }
    FillRect(dis.hDC, &dis.rcItem, parentBg);

    RECT rc = dis.rcItem;
    theme::fillRoundRect(
        dis.hDC, rc, static_cast<float>(theme::scaleDpi(7, dpi_)), fill, border, focused ? 1.5f : 1.0f);

    wchar_t caption[128]{};
    GetWindowTextW(dis.hwndItem, caption, static_cast<int>(std::size(caption)));
    SetBkMode(dis.hDC, TRANSPARENT);
    SetTextColor(dis.hDC, text);
    HFONT useFont = (isPrimary || isAccentSubtle) ? fontBold_ : fontNormal_;
    HGDIOBJ oldFont = SelectObject(dis.hDC, useFont);
    DrawTextW(dis.hDC, caption, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis.hDC, oldFont);
}

void MainWindow::drawOwnerCheckbox(const DRAWITEMSTRUCT& dis)
{
    const bool isDiag = (static_cast<int>(dis.CtlID) == IDC_DIAG_HIDE_HOSTS);
    const bool checked = isDiag ? diagHideHosts_ : obRememberChecked_;
    const bool hovered = (hoveredControl_ == dis.hwndItem);
    drawModalCheckbox(dis, dpi_, fontNormal_, isDiag ? brWindow_ : brCard_, checked, hovered);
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
    if (upperProto.empty() && c.targetType == "g") upperProto = "POOL";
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

// ============================================================================
// Live Diagnostics & Session Info Window
// ============================================================================

void MainWindow::openDiagnosticsWindow()
{
    if (diagHwnd_ && IsWindow(diagHwnd_)) {
        ShowWindow(diagHwnd_, SW_SHOW);
        SetForegroundWindow(diagHwnd_);
        refreshDiagnosticsWindow(true);
        return;
    }

    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };
    const int winW = S(580);
    const int winH = S(420);
    RECT prc{};
    GetWindowRect(hwnd_, &prc);
    const int dx = prc.left + ((prc.right - prc.left) - winW) / 2;
    const int dy = prc.top + ((prc.bottom - prc.top) - winH) / 2;

    diagHwnd_ = CreateWindowExW(
        0, kDiagWndClassName, L"OpenMobileGuac — Diagnostics & Session Info",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        dx, dy, winW, winH, hwnd_, nullptr, hInst_, this);
    if (!diagHwnd_) return;
    theme::applyDarkTitleBar(diagHwnd_);

    diagEditLog_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
        0, 0, 10, 10, diagHwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DIAG_EDIT)), hInst_, nullptr);
    SendMessageW(diagEditLog_, WM_SETFONT, reinterpret_cast<WPARAM>(fontMono_), TRUE);
    theme::applyDarkScrollbar(diagEditLog_);

    auto mkDiagBtn = [&](const wchar_t* text, int id) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 10, 10, diagHwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SetWindowSubclass(b, &MainWindow::hoverButtonProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(this));
        return b;
    };

    diagChkHideHosts_ = mkDiagBtn(L"Hide hostnames", IDC_DIAG_HIDE_HOSTS);
    diagBtnClear_ = mkDiagBtn(L"Clear", IDC_DIAG_CLEAR);
    diagBtnCopy_ = mkDiagBtn(L"Copy Report", IDC_DIAG_COPY);

    SendMessageW(diagChkHideHosts_, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    SendMessageW(diagBtnClear_, WM_SETFONT, reinterpret_cast<WPARAM>(fontNormal_), TRUE);
    SendMessageW(diagBtnCopy_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBold_), TRUE);

    layoutDiagnosticsWindow();
    refreshDiagnosticsWindow(true);
    ShowWindow(diagHwnd_, SW_SHOW);
    if (btnLog_) InvalidateRect(btnLog_, nullptr, FALSE);
}

void MainWindow::layoutDiagnosticsWindow()
{
    if (!diagHwnd_ || !IsWindow(diagHwnd_)) return;
    RECT rc{};
    GetClientRect(diagHwnd_, &rc);
    const int cw = std::max(1, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    const int pad = S(14);
    const int kpiH = S(78);
    const int footerH = S(34);

    rcDiagKpiCard_ = {pad, pad, cw - pad, pad + kpiH};
    const int logTop = rcDiagKpiCard_.bottom + S(10);
    const int logBottom = std::max(logTop + S(80), ch - pad - footerH - S(10));
    MoveWindow(diagEditLog_, pad, logTop, cw - pad * 2, logBottom - logTop, TRUE);

    const int footY = ch - pad - footerH;
    const int copyW = S(118);
    const int clearW = S(76);
    MoveWindow(diagChkHideHosts_, pad, footY, std::max(S(140), cw - pad * 2 - copyW - clearW - S(16)), footerH, TRUE);
    MoveWindow(diagBtnClear_, cw - pad - copyW - clearW - S(8), footY, clearW, footerH, TRUE);
    MoveWindow(diagBtnCopy_, cw - pad - copyW, footY, copyW, footerH, TRUE);
}

void MainWindow::paintDiagnosticsBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(diagHwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));
    const auto S = [&](int px) { return theme::scaleDpi(px, dpi_); };

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    FillRect(mem, &client, brWindow_);
    theme::fillRoundRect(mem, rcDiagKpiCard_, static_cast<float>(S(9)), theme::kBgCard, theme::kBorder, 1.0f);

    std::string stateStr = "Launcher (idle)";
    std::string codecStr = "—";
    std::string resStr = "—";
    std::string rttFpsStr = "—";
    std::string rxTxStr = "—";
    std::string encStr = "—";

    if (mode_ == ViewMode::Session) {
        switch (sessionState_) {
        case SessionState::Connecting: stateStr = "Connecting"; break;
        case SessionState::Waiting: stateStr = "Waiting"; break;
        case SessionState::Prompting: stateStr = "Prompting"; break;
        case SessionState::Connected: stateStr = "Connected"; break;
        case SessionState::Error: stateStr = "Error"; break;
        case SessionState::Disconnected: stateStr = "Disconnected"; break;
        }
        encStr = sessionUnencrypted_ ? "UNENCRYPTED" : "TLS Encrypted";
        if (session_) {
            const auto st = session_->stats();
            if (!st.codecLabel.empty()) codecStr = st.codecLabel;
            if (st.remoteWidth > 0 && st.remoteHeight > 0) {
                resStr = std::to_string(st.remoteWidth) + "x" + std::to_string(st.remoteHeight);
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.0f ms · %.0f fps", st.rttMs, st.fps);
            rttFpsStr = buf;
            std::snprintf(buf, sizeof(buf), "RX %llu / TX %llu",
                          static_cast<unsigned long long>(st.rxInstructions),
                          static_cast<unsigned long long>(st.txInstructions));
            rxTxStr = buf;
        }
    }

    const std::string line1 = "State: " + stateStr
        + "   |   Protocol: " + codecStr
        + "   |   Security: " + encStr;
    const std::string line2 = "Resolution: " + resStr
        + "   |   Latency/FPS: " + rttFpsStr
        + "   |   " + rxTxStr;
    const std::string line3 = "Renderer: "
        + std::string(renderer_.isHardwareAccelerated() ? "D3D11 Hardware (CAS)" : "GDI / Idle")
        + "   |   Storage: " + config_.storageLabel();

    SetBkMode(mem, TRANSPARENT);
    HGDIOBJ oldF = SelectObject(mem, fontBold_);
    SetTextColor(mem, theme::kTextPrimary);
    RECT r1{rcDiagKpiCard_.left + S(12), rcDiagKpiCard_.top + S(8), rcDiagKpiCard_.right - S(12), rcDiagKpiCard_.top + S(28)};
    DrawTextW(mem, toWide(line1).c_str(), -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    SelectObject(mem, fontMono_);
    SetTextColor(mem, theme::kAccentText);
    RECT r2{rcDiagKpiCard_.left + S(12), rcDiagKpiCard_.top + S(30), rcDiagKpiCard_.right - S(12), rcDiagKpiCard_.top + S(50)};
    DrawTextW(mem, toWide(line2).c_str(), -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    SelectObject(mem, fontSmall_);
    SetTextColor(mem, theme::kTextSecondary);
    RECT r3{rcDiagKpiCard_.left + S(12), rcDiagKpiCard_.top + S(52), rcDiagKpiCard_.right - S(12), rcDiagKpiCard_.top + S(70)};
    DrawTextW(mem, toWide(line3).c_str(), -1, &r3, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    SelectObject(mem, oldF);
    BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void MainWindow::refreshDiagnosticsWindow(bool force)
{
    if (!diagHwnd_ || !IsWindow(diagHwnd_) || !diagEditLog_) return;

    if (diagCopiedUntilMs_ > 0 && nowMs() >= diagCopiedUntilMs_) {
        diagCopiedUntilMs_ = 0;
        SetWindowTextW(diagBtnCopy_, L"Copy Report");
        InvalidateRect(diagBtnCopy_, nullptr, FALSE);
    }

    InvalidateRect(diagHwnd_, &rcDiagKpiCard_, FALSE);

    const auto entries = diagLog().entries();
    const int64_t lastTs = entries.empty() ? 0 : entries.back().timestampMs;
    if (!force && entries.size() == diagLastEntryCount_ && lastTs == diagLastEntryTs_) {
        return;
    }
    diagLastEntryCount_ = entries.size();
    diagLastEntryTs_ = lastTs;

    std::string text;
    text.reserve(entries.size() * 96 + 64);
    if (entries.empty()) {
        text = "(No diagnostic events recorded yet.)\r\n";
    } else {
        for (const auto& e : entries) {
            std::string msg = diagHideHosts_ ? DiagnosticLog::redactHostnames(e.message) : e.message;
            text += "[" + formatLogTimestamp(e.timestampMs) + "] ";
            text += logLevelTag(e.level);
            text += " [" + e.category + "] ";
            text += msg;
            text += "\r\n";
        }
    }

    const std::wstring w = toWide(text);
    SetWindowTextW(diagEditLog_, w.c_str());
    const int endPos = static_cast<int>(w.size());
    SendMessageW(diagEditLog_, EM_SETSEL, static_cast<WPARAM>(endPos), static_cast<LPARAM>(endPos));
    SendMessageW(diagEditLog_, EM_SCROLLCARET, 0, 0);
}

void MainWindow::handleDiagnosticsCommand(int id)
{
    switch (id) {
    case IDC_DIAG_HIDE_HOSTS:
        diagHideHosts_ = !diagHideHosts_;
        InvalidateRect(diagChkHideHosts_, nullptr, FALSE);
        refreshDiagnosticsWindow(true);
        break;
    case IDC_DIAG_CLEAR:
        diagLog().clear();
        refreshDiagnosticsWindow(true);
        break;
    case IDC_DIAG_COPY: {
        const std::string report = diagLog().formatReport(diagHideHosts_);
        if (copyUtf8ToClipboard(diagHwnd_, report)) {
            SetWindowTextW(diagBtnCopy_, L"Copied!");
            diagCopiedUntilMs_ = nowMs() + 1800;
            InvalidateRect(diagBtnCopy_, nullptr, FALSE);
        }
        break;
    }
    default:
        break;
    }
}

// ============================================================================
// Launcher Profile Management, Right-Pane Rendering & Modals
// ============================================================================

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
}

void MainWindow::selectProfileById(const std::string& id, bool autoLoad)
{
    const ServerProfile* p = config_.findProfile(id);
    if (!p) {
        selectedProfileId_.clear();
        updateRightPaneForSelection();
        return;
    }

    const bool changed = (selectedProfileId_ != p->id);
    selectedProfileId_ = p->id;

    // Keep listbox selection in sync
    const auto& profiles = config_.profiles();
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (profiles[i].id == selectedProfileId_) {
            SendMessageW(listProfiles_, LB_SETCURSEL, static_cast<WPARAM>(i), 0);
            break;
        }
    }

    if (p->kind == ProfileKind::DirectVnc) {
        queuedSignInProfileId_.clear();
        updateRightPaneForSelection();
        setStatusText("Direct VNC host selected — click Connect Now or double-click the server.");
        return;
    }

    // Guacamole profile selected
    const bool alreadySignedInHere = (activeAuthProfileId_ == p->id && !activeAuth_.authToken.empty());
    if (!alreadySignedInHere) {
        if (changed) {
            setEditUtf8(editFilter_, "");
        }
        allConnections_.clear();
        filteredConnections_.clear();
        SendMessageW(listConns_, LB_RESETCONTENT, 0, 0);
        EnableWindow(btnLaunchConn_, FALSE);
    } else {
        refreshConnectionList();
    }

    updateRightPaneForSelection();

    if (autoLoad && !alreadySignedInHere) {
        if (p->rememberPassword || !p->password.empty()) {
            signInOrConnectSelected();
        } else {
            setStatusText("Sign-in required for '" + p->name + "' — click Sign In or Edit.");
        }
    }
}

void MainWindow::updateRightPaneForSelection()
{
    if (mode_ != ViewMode::Launcher) return;

    const ServerProfile* p = config_.findProfile(selectedProfileId_);
    if (!p) {
        SetWindowTextW(lblRightTitle_, L"No Server Selected");
        SetWindowTextW(lblRightAddr_, L"");
        ShowWindow(editFilter_, SW_HIDE);
        ShowWindow(listConns_, SW_HIDE);
        ShowWindow(lblConnsEmpty_, SW_SHOW);
        ShowWindow(btnLaunchConn_, SW_HIDE);
        ShowWindow(lblVncTitle_, SW_HIDE);
        ShowWindow(lblVncAddr_, SW_HIDE);
        ShowWindow(lblVncInfo_, SW_HIDE);
        ShowWindow(lblVncNote_, SW_HIDE);
        ShowWindow(btnVncConnect_, SW_HIDE);
        ShowWindow(btnVncEdit_, SW_HIDE);
        layoutControls();
        return;
    }

    const std::string displayName = p->name.empty() ? p->address : p->name;
    SetWindowTextW(lblRightTitle_, toWide(displayName).c_str());
    std::string subLine = p->address;
    if (p->kind == ProfileKind::Guacamole && !p->username.empty()) {
        subLine += "   ·   " + p->username;
    }
    SetWindowTextW(lblRightAddr_, toWide(subLine).c_str());

    const bool isVnc = (p->kind == ProfileKind::DirectVnc);
    if (isVnc) {
        SetWindowTextW(btnRightRefresh_, L"Connect");
        EnableWindow(btnRightRefresh_, TRUE);
        ShowWindow(editFilter_, SW_HIDE);
        ShowWindow(listConns_, SW_HIDE);
        ShowWindow(lblConnsEmpty_, SW_HIDE);
        ShowWindow(btnLaunchConn_, SW_HIDE);

        SetWindowTextW(lblVncTitle_, toWide(displayName).c_str());
        SetWindowTextW(lblVncAddr_, toWide(p->address).c_str());
        ShowWindow(lblVncTitle_, SW_SHOW);
        ShowWindow(lblVncAddr_, SW_SHOW);
        ShowWindow(lblVncInfo_, SW_SHOW);
        ShowWindow(lblVncNote_, SW_SHOW);
        ShowWindow(btnVncConnect_, SW_SHOW);
        ShowWindow(btnVncEdit_, SW_SHOW);
    } else {
        const bool isSignedIn = (activeAuthProfileId_ == p->id && !activeAuth_.authToken.empty());
        const bool isSigningIn = (authInProgress_ && authInProgressProfileId_ == p->id)
            || (queuedSignInProfileId_ == p->id);
        SetWindowTextW(btnRightRefresh_, isSignedIn ? L"Refresh" : L"Sign In");
        EnableWindow(btnRightRefresh_, !isSigningIn);

        ShowWindow(lblVncTitle_, SW_HIDE);
        ShowWindow(lblVncAddr_, SW_HIDE);
        ShowWindow(lblVncInfo_, SW_HIDE);
        ShowWindow(lblVncNote_, SW_HIDE);
        ShowWindow(btnVncConnect_, SW_HIDE);
        ShowWindow(btnVncEdit_, SW_HIDE);

        ShowWindow(editFilter_, SW_SHOW);
        ShowWindow(btnLaunchConn_, SW_SHOW);

        const bool hasConns = isSignedIn && !filteredConnections_.empty();
        ShowWindow(listConns_, hasConns ? SW_SHOW : SW_HIDE);
        ShowWindow(lblConnsEmpty_, hasConns ? SW_HIDE : SW_SHOW);
        EnableWindow(btnLaunchConn_, hasConns);

        if (!hasConns) {
            std::string emptyMsg;
            if (isSigningIn) {
                emptyMsg = "Signing in to " + displayName + "...";
            } else if (!isSignedIn) {
                if (lastSignInErrorProfileId_ == p->id && !lastSignInError_.empty()) {
                    emptyMsg = "Could not load connections: " + lastSignInError_
                        + "\n\nClick Sign In to retry or Edit to check server settings.";
                } else if (!p->rememberPassword && p->password.empty()) {
                    emptyMsg = "Sign-in required — click Edit or Sign In";
                } else {
                    emptyMsg = "Click Sign In to load remote connections from " + displayName + ".";
                }
            } else if (allConnections_.empty()) {
                emptyMsg = "Signed in — no remote connections found on this Guacamole server.";
            } else {
                emptyMsg = "No connections match your filter.";
            }
            SetWindowTextW(lblConnsEmpty_, toWide(emptyMsg).c_str());
        }
    }

    InvalidateRect(btnRightRefresh_, nullptr, FALSE);
    InvalidateRect(btnLaunchConn_, nullptr, FALSE);
    layoutControls();
}

void MainWindow::openAddServerModal(ProfileKind initialKind)
{
    ServerProfile created;
    const ServerEditorAction act = runServerEditorModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_,
        brWindow_, brCard_, brInput_,
        nullptr, initialKind, created);
    if (act != ServerEditorAction::Save) return;

    const std::string newId = created.id;
    const ProfileKind newKind = created.kind;
    config_.upsertProfile(created);
    secureWipeString(created.password);
    config_.saveVault();

    refreshProfileList();
    syncLauncherViewMode();
    selectProfileById(newId, /*autoLoad=*/false);

    if (newKind == ProfileKind::DirectVnc) {
        if (const ServerProfile* saved = config_.findProfile(newId)) {
            launchDirectVnc(*saved);
        }
    } else {
        signInOrConnectSelected();
    }
}

void MainWindow::openEditServerModal(const std::string& profileId)
{
    const ServerProfile* existing = config_.findProfile(profileId);
    if (!existing) return;

    ServerProfile updated;
    const ServerEditorAction act = runServerEditorModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_,
        brWindow_, brCard_, brInput_,
        existing, existing->kind, updated);

    if (act == ServerEditorAction::Delete) {
        deleteProfileById(profileId);
        return;
    }
    if (act != ServerEditorAction::Save) return;

    const std::string id = updated.id;
    const ProfileKind kind = updated.kind;
    config_.upsertProfile(updated);
    secureWipeString(updated.password);
    config_.saveVault();

    // Invalidate cached Guac auth if we edited the signed-in server so it refreshes with new creds
    if (activeAuthProfileId_ == id) {
        activeAuthProfileId_.clear();
        allConnections_.clear();
        filteredConnections_.clear();
    }
    if (lastSignInErrorProfileId_ == id) {
        lastSignInErrorProfileId_.clear();
        lastSignInError_.clear();
    }

    refreshProfileList();
    selectProfileById(id, /*autoLoad=*/false);
    setStatusText("Saved changes to server profile.");

    if (kind == ProfileKind::Guacamole) {
        signInOrConnectSelected();
    }
}

void MainWindow::deleteProfileById(const std::string& profileId)
{
    if (profileId.empty()) return;
    const ServerProfile* p = config_.findProfile(profileId);
    const std::string label = p ? (p->name.empty() ? p->address : p->name) : profileId;

    const bool confirmed = runDarkConfirmModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_, fontMono_,
        brWindow_, brCard_, brLog_,
        "Delete Saved Server",
        "DELETE SERVER",
        theme::kDangerBg, theme::kDangerText,
        "Remove '" + label + "'?",
        "This removes the server profile and its saved credentials from your encrypted OS vault.",
        "",
        "Delete Server",
        "Cancel",
        /*dangerPrimary=*/true,
        /*defaultCancel=*/true);
    if (!confirmed) return;

    if (activeAuthProfileId_ == profileId) {
        logoutActiveAuthAsync(/*syncOnExit=*/false);
        activeAuthProfileId_.clear();
        allConnections_.clear();
        filteredConnections_.clear();
    }
    if (queuedSignInProfileId_ == profileId) {
        queuedSignInProfileId_.clear();
    }
    if (lastSignInErrorProfileId_ == profileId) {
        lastSignInErrorProfileId_.clear();
        lastSignInError_.clear();
    }

    config_.removeProfile(profileId);
    config_.saveVault();
    selectedProfileId_.clear();
    refreshProfileList();

    if (config_.profiles().empty()) {
        syncLauncherViewMode();
        setOnboardingKind(ProfileKind::Guacamole);
        setStatusText("Removed server '" + label + "'.");
        SetFocus(obEditAddr_);
    } else {
        selectProfileById(config_.profiles()[0].id, /*autoLoad=*/true);
        setStatusText("Removed server '" + label + "'.");
    }
}

void MainWindow::clearAllSavedData()
{
    const bool confirmed = runDarkConfirmModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_, fontMono_,
        brWindow_, brCard_, brLog_,
        "Clear All Saved Data",
        "RESET VAULT",
        theme::kDangerBg, theme::kDangerText,
        "Clear all saved servers and vault data?",
        "This permanently deletes all saved servers, encrypted passwords, remembered connection credentials, and pinned TLS certificates from your vault, and returns to first-run setup.",
        "",
        "Clear All Data",
        "Cancel",
        /*dangerPrimary=*/true,
        /*defaultCancel=*/true);
    if (!confirmed) return;

    stopActiveSession();
    logoutActiveAuthAsync(/*syncOnExit=*/false);
    activeAuthProfileId_.clear();
    queuedSignInProfileId_.clear();
    lastSignInErrorProfileId_.clear();
    lastSignInError_.clear();
    selectedProfileId_.clear();
    allConnections_.clear();
    filteredConnections_.clear();

    const int keepW = config_.prefs().windowWidth;
    const int keepH = config_.prefs().windowHeight;

    // Remove all profiles & remembered params
    std::vector<std::string> ids;
    ids.reserve(config_.profiles().size());
    for (const auto& p : config_.profiles()) ids.push_back(p.id);
    for (const auto& id : ids) config_.removeProfile(id);

    // Reset entire OS vault including TLS pins by sealing a clean empty vault and reloading
    if (config_.usingOsVault()) {
        if (auto emptySealed = sealVaultBlob("{\"version\":2,\"profiles\":[],\"tlsPins\":{}}")) {
            if (saveOsVaultBlob(emptySealed->data(), emptySealed->size())) {
                config_.loadVault();
            }
        }
    }
    config_.prefs() = AppPreferences{};
    config_.prefs().windowWidth = keepW;
    config_.prefs().windowHeight = keepH;
    config_.saveVault();

    clipboard_.setEnabled(config_.prefs().syncClipboard);
    diagLog().info("vault", "Cleared all saved servers, credentials, and TLS pins");

    refreshProfileList();
    syncLauncherViewMode();
    setOnboardingKind(ProfileKind::Guacamole);
    setStatusText("All saved data cleared.");
    SetFocus(obEditAddr_);
}

void MainWindow::openSettingsModal()
{
    const ServerProfile* sel = config_.findProfile(selectedProfileId_);
    const std::string selName = sel ? (sel->name.empty() ? sel->address : sel->name) : "";

    const SettingsModalAction act = runSettingsModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_,
        brWindow_, brCard_,
        config_.prefs(),
        [this]() {
            config_.saveVault();
            clipboard_.setEnabled(config_.prefs().syncClipboard);
            renderer_.setScaleFit(config_.prefs().scaleFit);
            renderer_.setCasLevel(config_.prefs().casSharpness);
        },
        config_.profiles().size(),
        selName,
        config_.storageLabel());

    switch (act) {
    case SettingsModalAction::AddServer:
        openAddServerModal();
        break;
    case SettingsModalAction::EditSelectedServer:
        if (!selectedProfileId_.empty()) openEditServerModal(selectedProfileId_);
        break;
    case SettingsModalAction::DeleteSelectedServer:
        if (!selectedProfileId_.empty()) deleteProfileById(selectedProfileId_);
        break;
    case SettingsModalAction::OpenDiagnostics:
        openDiagnosticsWindow();
        break;
    case SettingsModalAction::ClearAllSavedData:
        clearAllSavedData();
        break;
    case SettingsModalAction::Close:
        break;
    }
}

bool MainWindow::showMfaPromptDialog(
    const std::vector<GuacMfaField>& fields,
    std::vector<std::pair<std::string, std::string>>& outValues)
{
    std::vector<CredentialFieldSpec> specs;
    for (const auto& f : fields) {
        if (f.name == "username" || f.name == "password") continue;
        CredentialFieldSpec sp;
        sp.name = f.name;
        sp.label = humanizeParamName(f.name);
        sp.secret = (toLowerAscii(f.type) == "password") || isSecretParamName(f.name);
        sp.multiline = false;
        specs.push_back(std::move(sp));
    }
    if (specs.empty()) return false;

    bool dummyRemember = false;
    return runDarkCredentialModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_,
        brWindow_, brCard_, brInput_,
        "Two-Factor Verification",
        "TWO-FACTOR VERIFICATION",
        "Additional verification required",
        "Enter the verification code or factor requested by your Guacamole server.",
        "",
        "Verify",
        specs,
        /*showRemember=*/false,
        dummyRemember,
        outValues);
}

bool MainWindow::showRequiredCredentialDialog(
    const std::vector<std::string>& paramNames,
    const std::string& errorBanner,
    std::vector<std::pair<std::string, std::string>>& outValues,
    bool& outRemember)
{
    const auto specs = describeRequiredParams(paramNames);
    if (specs.empty()) return false;

    const std::string heading = lastGuacConn_.name.empty() ? "Remote Credentials" : lastGuacConn_.name;
    outRemember = false;
    return runDarkCredentialModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_,
        brWindow_, brCard_, brInput_,
        "Remote Authentication",
        "AUTHENTICATION",
        heading,
        "The remote host requires credentials before the session can start.",
        errorBanner,
        "Continue",
        specs,
        /*showRemember=*/true,
        outRemember,
        outValues);
}

void MainWindow::logoutActiveAuthAsync(bool syncOnExit)
{
    if (activeAuth_.authToken.empty() || activeAuth_.baseUrl.empty()) {
        secureWipeString(activeAuth_.authToken);
        activeAuth_ = {};
        return;
    }

    GuacAuthSession prev = std::move(activeAuth_);
    activeAuth_ = {};
    (void)syncOnExit;
    guacLogout(http_, prev);
    secureWipeString(prev.authToken);
}

void MainWindow::signInOrConnectSelected(
    const std::vector<std::pair<std::string, std::string>>& extraFields,
    bool allowHttpFallback,
    bool promptPasswordIfMissing)
{
    ServerProfile* profile = config_.findProfile(selectedProfileId_);
    if (!profile) return;

    if (profile->kind == ProfileKind::DirectVnc) {
        launchDirectVnc(*profile);
        return;
    }

    if (authInProgress_) {
        if (authInProgressProfileId_ != profile->id) {
            queuedSignInProfileId_ = profile->id;
            updateRightPaneForSelection();
        }
        return;
    }

    // If the user explicitly chose not to remember the password and none is cached in memory yet,
    // prompt cleanly via our dark credential modal when explicitly signing in.
    if (promptPasswordIfMissing && !profile->rememberPassword && profile->password.empty()) {
        CredentialFieldSpec pwSpec;
        pwSpec.name = "password";
        pwSpec.label = "Password";
        pwSpec.secret = true;
        pwSpec.multiline = false;
        std::vector<std::pair<std::string, std::string>> entered;
        bool rem = false;
        const std::string title = profile->name.empty() ? profile->address : profile->name;
        const bool ok = runDarkCredentialModal(
            hInst_, hwnd_, dpi_,
            fontNormal_, fontSmall_, fontBold_, fontTitle_,
            brWindow_, brCard_, brInput_,
            "Sign In",
            "SERVER SIGN-IN",
            title,
            "Enter the password for " + (profile->username.empty() ? profile->address : profile->username) + ".",
            "",
            "Sign In",
            {pwSpec},
            /*showRemember=*/true,
            rem,
            entered);
        if (!ok || entered.empty()) {
            for (auto& kv : entered) secureWipeString(kv.second);
            return;
        }
        profile->password = entered[0].second;
        if (rem) {
            profile->rememberPassword = true;
            config_.saveVault();
        }
        for (auto& kv : entered) secureWipeString(kv.second);
    }

    if (authThread_.joinable()) {
        authThread_.join();
    }

    authInProgress_ = true;
    authInProgressProfileId_ = profile->id;
    queuedSignInProfileId_.clear();
    if (lastSignInErrorProfileId_ == profile->id) {
        lastSignInErrorProfileId_.clear();
        lastSignInError_.clear();
    }

    GuacAuthSession prevAuth = std::move(activeAuth_);
    activeAuth_ = {};
    activeAuthProfileId_.clear();

    ServerProfile snapshot = *profile;
    auto extraCopy = extraFields;
    setStatusText("Signing in to " + snapshot.address + "...");
    updateRightPaneForSelection();

    authThread_ = std::thread([this, snapshot = std::move(snapshot), extraCopy = std::move(extraCopy), allowHttpFallback, prevAuth = std::move(prevAuth)]() mutable {
        if (!prevAuth.authToken.empty() && !prevAuth.baseUrl.empty()) {
            guacLogout(http_, prevAuth);
            secureWipeString(prevAuth.authToken);
        }

        AsyncSignInResult res;
        res.profileId = snapshot.id;
        res.allowHttpFallback = allowHttpFallback;
        res.submittedExtraFields = extraCopy;

        const auto resolveRes = resolveGuacServerUrlSecure(http_, snapshot.address, allowHttpFallback);
        if (resolveRes.baseUrl.empty()) {
            res.httpFallbackAvailable = resolveRes.httpFallbackAvailable;
            res.httpCandidateUrl = resolveRes.httpCandidateUrl;
            res.error = resolveRes.errorMessage.empty()
                ? "Could not reach Guacamole server."
                : ("Server probe failed: " + resolveRes.errorMessage);
        } else {
            std::vector<std::pair<std::string, std::string>> fields = {
                {"username", snapshot.username},
                {"password", snapshot.password},
            };
            for (const auto& kv : extraCopy) fields.push_back(kv);

            const auto loginRes = guacLogin(http_, resolveRes.baseUrl, fields);
            for (auto& kv : fields) secureWipeString(kv.second);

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

        secureWipeString(snapshot.password);
        for (auto& kv : extraCopy) secureWipeString(kv.second);

        if (!shuttingDown_.load()) {
            {
                std::lock_guard<std::mutex> lock(asyncMu_);
                pendingSignIn_ = std::move(res);
            }
            PostMessageW(hwnd_, WM_OMG_SIGNIN_DONE, 0, 0);
        } else {
            secureWipeString(res.auth.authToken);
        }
    });
}

void MainWindow::onAsyncSignInComplete()
{
    if (authThread_.joinable()) {
        authThread_.join();
    }
    authInProgress_ = false;
    authInProgressProfileId_.clear();

    AsyncSignInResult res;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        res = std::move(pendingSignIn_);
    }

    // If user clicked a different server while sign-in was in-flight, discard stale result
    if (res.profileId != selectedProfileId_) {
        secureWipeString(res.auth.authToken);
        for (auto& kv : res.submittedExtraFields) secureWipeString(kv.second);
        if (!queuedSignInProfileId_.empty() && queuedSignInProfileId_ == selectedProfileId_) {
            queuedSignInProfileId_.clear();
            signInOrConnectSelected();
        } else {
            updateRightPaneForSelection();
        }
        return;
    }

    if (!res.ok) {
        if (res.httpFallbackAvailable && !res.httpCandidateUrl.empty()) {
            const bool allowHttp = runDarkConfirmModal(
                hInst_, hwnd_, dpi_,
                fontNormal_, fontSmall_, fontBold_, fontTitle_, fontMono_,
                brWindow_, brCard_, brLog_,
                "Unencrypted HTTP Confirmation",
                "UNENCRYPTED HTTP",
                theme::kAmberBadgeBg, theme::kAmberBadgeText,
                "Connect Over Unencrypted HTTP?",
                "HTTPS is not available for this server. Continuing over http:// will send your Guacamole username, password, and remote session without TLS encryption.\n\nOnly continue on a trusted private network (Tailscale, WireGuard, or LAN).",
                res.httpCandidateUrl,
                "Connect over HTTP",
                "Cancel",
                /*dangerPrimary=*/true,
                /*defaultCancel=*/true);
            if (allowHttp) {
                diagLog().warn("auth", "User explicitly confirmed cleartext HTTP fallback for " + res.httpCandidateUrl);
                auto extra = std::move(res.submittedExtraFields);
                signInOrConnectSelected(extra, /*allowHttpFallback=*/true);
                for (auto& kv : extra) secureWipeString(kv.second);
                return;
            }
            for (auto& kv : res.submittedExtraFields) secureWipeString(kv.second);
            lastSignInErrorProfileId_ = res.profileId;
            lastSignInError_ = "Sign-in cancelled (HTTPS unavailable).";
            setStatusText(lastSignInError_, true);
            updateRightPaneForSelection();
            return;
        }

        for (auto& kv : res.submittedExtraFields) secureWipeString(kv.second);

        if (res.needsMoreInput && !res.expectedFields.empty()) {
            std::vector<std::pair<std::string, std::string>> mfaFields;
            if (showMfaPromptDialog(res.expectedFields, mfaFields)) {
                signInOrConnectSelected(mfaFields, res.allowHttpFallback);
                for (auto& kv : mfaFields) secureWipeString(kv.second);
                return;
            }
            lastSignInErrorProfileId_ = res.profileId;
            lastSignInError_ = "Two-factor verification cancelled.";
            setStatusText(lastSignInError_, true);
            updateRightPaneForSelection();
            return;
        }

        lastSignInErrorProfileId_ = res.profileId;
        lastSignInError_ = res.error;
        setStatusText("Sign-in error: " + res.error, true);
        updateRightPaneForSelection();
        return;
    }

    for (auto& kv : res.submittedExtraFields) secureWipeString(kv.second);

    secureWipeString(activeAuth_.authToken);
    activeAuth_ = std::move(res.auth);
    activeAuthProfileId_ = res.profileId;
    lastSignInErrorProfileId_.clear();
    lastSignInError_.clear();
    allConnections_ = std::move(res.connections);
    refreshConnectionList();
    updateRightPaneForSelection();

    char msg[180];
    std::snprintf(msg, sizeof(msg), "Signed in as %s — %zu connection(s). Double-click one or press Enter to open.",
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
    if (mode_ == ViewMode::Launcher) {
        const ServerProfile* p = config_.findProfile(selectedProfileId_);
        if (p && p->kind == ProfileKind::Guacamole) {
            ShowWindow(listConns_, hasItems ? SW_SHOW : SW_HIDE);
            ShowWindow(lblConnsEmpty_, hasItems ? SW_HIDE : SW_SHOW);
            if (!hasItems && activeAuthProfileId_ == p->id && !activeAuth_.authToken.empty()) {
                SetWindowTextW(
                    lblConnsEmpty_,
                    allConnections_.empty()
                        ? L"Signed in — no remote connections found on this Guacamole server."
                        : L"No connections match your filter.");
            }
        }
    }
}

// ============================================================================
// Session Lifecycle, Generation-Guarded Callbacks & `required` Handling
// ============================================================================

SessionCallbacks MainWindow::makeSessionCallbacks(uint64_t gen)
{
    SessionCallbacks cbs;
    cbs.onStateEvent = [this, gen](const SessionStateEvent& ev) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingStateQueue_.push_back(QueuedStateEvent{gen, ev});
        }
        PostMessageW(hwnd_, WM_OMG_SESSION_STATE, 0, 0);
    };
    cbs.onRequired = [this, gen](const std::vector<std::string>& paramNames) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingRequiredQueue_.push_back(QueuedRequiredPrompt{gen, paramNames});
        }
        PostMessageW(hwnd_, WM_OMG_REQUIRED_PROMPT, 0, 0);
    };
    cbs.onFrameReady = [this, gen]() {
        if (shuttingDown_.load()) return;
        if (gen != activeSessionGen_.load(std::memory_order_acquire)) return;
        requestSessionRender();
    };
    cbs.onClipboard = [this, gen](const std::string& text) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingClipGen_ = gen;
            pendingClipText_ = text;
        }
        PostMessageW(hwnd_, WM_OMG_CLIPBOARD_RX, 0, 0);
    };
    cbs.onDesktopName = [this, gen](const std::string& name) {
        if (shuttingDown_.load()) return;
        {
            std::lock_guard<std::mutex> lock(asyncMu_);
            pendingDesktopGen_ = gen;
            pendingDesktopName_ = name;
        }
        PostMessageW(hwnd_, WM_OMG_DESKTOP_NAME, 0, 0);
    };
    return cbs;
}

void MainWindow::resetSessionUiState(const std::string& title, bool unencrypted)
{
    sessionState_ = SessionState::Connecting;
    sessionStatusHeading_ = "Connecting...";
    sessionStatusDetail_ = "Opening connection to " + title + "...";
    sessionHasFirstFrame_ = false;
    sessionConnectStartMs_ = nowMs();
    sessionIsAuthError_ = false;
    sessionIsTokenExpired_ = false;
    sessionIsRetryable_ = true;
    sessionUnencrypted_ = unencrypted;
    sessionTitle_ = title;
    overlaySpinnerAngle_ = 0.0f;
    requiredGuard_.reset();
    clearStagedRememberParams();
}

void MainWindow::stopActiveSession()
{
    KillTimer(hwnd_, kResizeDebounceTimerId);
    ++sessionGen_;
    activeSessionGen_.store(sessionGen_, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        pendingStateQueue_.clear();
        pendingRequiredQueue_.clear();
    }
    clearStagedRememberParams();

    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        tlsAbort_ = true;
        ++tlsPromptSeq_;
        tlsAccepted_ = false;
        tlsResponseReady_ = true;
        tlsRequestActive_ = false;
    }
    tlsCv_.notify_all();

    http_.cancelPendingWebSockets();
    if (session_) {
        session_->disconnect();
        session_.reset();
    }

    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        tlsAbort_ = false;
    }

    renderer_.resetSessionState();
}

void MainWindow::launchSelectedGuacConnection()
{
    const LRESULT sel = SendMessageW(listConns_, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || static_cast<size_t>(sel) >= filteredConnections_.size()) {
        setStatusText("Select a connection from the list first.", true);
        return;
    }

    stopActiveSession();
    lastSessionKind_ = ProfileKind::Guacamole;
    lastGuacConn_ = filteredConnections_[static_cast<size_t>(sel)];
    lastRequiredError_.clear();

    const bool unencrypted = isHttpUrl(activeAuth_.baseUrl);
    resetSessionUiState(lastGuacConn_.name, unencrypted);

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + lastGuacConn_.name).c_str());

    RECT rc{};
    GetClientRect(canvasHwnd_, &rc);
    const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top));

    const uint64_t gen = sessionGen_;
    auto guac = std::make_unique<GuacSession>(http_, makeSessionCallbacks(gen));
    guac->connect(
        activeAuth_.baseUrl,
        activeAuth_.authToken,
        lastGuacConn_.id,
        lastGuacConn_.dataSource,
        cw,
        ch,
        static_cast<int>(dpi_),
        config_.prefs().speedMode,
        lastGuacConn_.targetType);
    sessionUnencrypted_ = unencrypted || guac->isUnencrypted();
    session_ = std::move(guac);
    layoutControls();
    updateSessionStatsText();
    updateOverlayVisibility();
}

void MainWindow::launchDirectVnc(const ServerProfile& profile)
{
    stopActiveSession();
    lastSessionKind_ = ProfileKind::DirectVnc;
    lastVncProfile_ = profile;
    lastRequiredError_.clear();

    resetSessionUiState(profile.name, /*unencrypted=*/true);

    switchMode(ViewMode::Session);
    SetWindowTextW(hwnd_, toWide("OMG Desktop — " + profile.name).c_str());

    const uint64_t gen = sessionGen_;
    auto vnc = std::make_unique<DirectVncSession>(makeSessionCallbacks(gen));
    vnc->connect(profile.address, profile.password, config_.prefs().speedMode);
    sessionUnencrypted_ = vnc->isUnencrypted();
    session_ = std::move(vnc);
    layoutControls();
    updateSessionStatsText();
    updateOverlayVisibility();
}

void MainWindow::reconnectCurrentSession()
{
    stopActiveSession();
    if (lastSessionKind_ == ProfileKind::DirectVnc) {
        launchDirectVnc(lastVncProfile_);
    } else if (!lastGuacConn_.id.empty() && !activeAuth_.authToken.empty()) {
        const bool unencrypted = isHttpUrl(activeAuth_.baseUrl);
        resetSessionUiState(lastGuacConn_.name, unencrypted);
        renderer_.resetSessionState();

        RECT rc{};
        GetClientRect(canvasHwnd_, &rc);
        const int cw = std::max(640, static_cast<int>(rc.right - rc.left));
        const int ch = std::max(480, static_cast<int>(rc.bottom - rc.top));

        const uint64_t gen = sessionGen_;
        auto guac = std::make_unique<GuacSession>(http_, makeSessionCallbacks(gen));
        guac->connect(
            activeAuth_.baseUrl,
            activeAuth_.authToken,
            lastGuacConn_.id,
            lastGuacConn_.dataSource,
            cw,
            ch,
            static_cast<int>(dpi_),
            config_.prefs().speedMode,
            lastGuacConn_.targetType);
        sessionUnencrypted_ = unencrypted || guac->isUnencrypted();
        session_ = std::move(guac);
        layoutControls();
        updateSessionStatsText();
        updateOverlayVisibility();
    }
}

void MainWindow::disconnectToLauncher()
{
    stopActiveSession();
    sessionState_ = SessionState::Disconnected;
    sessionHasFirstFrame_ = false;
    syncLauncherViewMode();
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
    HWND btns[] = {btnSpeedQuality_, btnCas_, btnCaptureKeys_, btnScale_, btnLog_};
    for (HWND b : btns) {
        if (b) InvalidateRect(b, nullptr, FALSE);
    }
}

void MainWindow::updateSessionStatsText()
{
    if (mode_ != ViewMode::Session || fullscreen_ || !lblSessionStats_) return;

    std::string codec = (lastSessionKind_ == ProfileKind::DirectVnc) ? "VNC" : "Guac";
    SessionStats st{};
    if (session_) {
        st = session_->stats();
        if (!st.codecLabel.empty()) codec = st.codecLabel;
        if (st.unencrypted) sessionUnencrypted_ = true;
    }

    char buf[192];
    if (sessionState_ == SessionState::Connected && sessionHasFirstFrame_ && st.remoteWidth > 0 && st.remoteHeight > 0) {
        std::snprintf(
            buf, sizeof(buf), "%s  |  %.0f ms · %.0f fps  |  %dx%d",
            codec.c_str(), st.rttMs, st.fps, st.remoteWidth, st.remoteHeight);
    } else {
        const char* phase = "Disconnected";
        switch (sessionState_) {
        case SessionState::Connecting: phase = "Connecting..."; break;
        case SessionState::Waiting: phase = "Waiting for display..."; break;
        case SessionState::Prompting: phase = "Waiting for credentials..."; break;
        case SessionState::Connected: phase = "Connected"; break;
        case SessionState::Error: phase = "Error"; break;
        case SessionState::Disconnected: phase = "Disconnected"; break;
        }
        std::snprintf(buf, sizeof(buf), "%s  |  %s", codec.c_str(), phase);
    }
    SetWindowTextW(lblSessionStats_, toWide(buf).c_str());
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
        btnScale_, btnCad_, btnLog_, btnFullscreen_, lblSessionStats_,
    };
    for (HWND h : tb) ShowWindow(h, showTb);
    layoutControls();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::sendCtrlAltDel()
{
    if (mode_ != ViewMode::Session || !session_ || sessionState_ != SessionState::Connected) return;
    session_->sendKey(keysym::ControlL, true);
    session_->sendKey(keysym::AltL, true);
    session_->sendKey(keysym::Delete, true);
    session_->sendKey(keysym::Delete, false);
    session_->sendKey(keysym::AltL, false);
    session_->sendKey(keysym::ControlL, false);
}

bool MainWindow::shouldHideLocalCursorAt(int clientX, int clientY) const noexcept
{
    if (mode_ != ViewMode::Session || !session_
        || sessionState_ != SessionState::Connected || !sessionHasFirstFrame_) {
        return false;
    }
    if (!session_->framebuffer().hasVisibleCursor()) {
        return false;
    }
    const ViewportRect vp = renderer_.currentViewport();
    return vp.w > 0.0f && vp.h > 0.0f
        && static_cast<float>(clientX) >= vp.x
        && static_cast<float>(clientX) < (vp.x + vp.w)
        && static_cast<float>(clientY) >= vp.y
        && static_cast<float>(clientY) < (vp.y + vp.h);
}

void MainWindow::handleMouseEvent(UINT msg, WPARAM, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_ || sessionState_ != SessionState::Connected || !canvasHwnd_) return;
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
    requestSessionRender();
}

void MainWindow::handleWheelEvent(UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (mode_ != ViewMode::Session || !session_ || sessionState_ != SessionState::Connected || !canvasHwnd_) return;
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
    if (mode_ != ViewMode::Session || !session_ || sessionState_ != SessionState::Connected) return;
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

    if (!sessionHasFirstFrame_) {
        const auto st = session_->stats();
        const bool hasFb = (st.remoteWidth > 0 && st.remoteHeight > 0)
            || (session_->framebuffer().width() > 0 && session_->framebuffer().height() > 0);
        if (hasFb) {
            sessionHasFirstFrame_ = true;
            if (sessionState_ == SessionState::Connecting
                || sessionState_ == SessionState::Waiting
                || sessionState_ == SessionState::Prompting) {
                sessionState_ = SessionState::Connected;
                sessionStatusHeading_ = "Connected";
            }
            lastRequiredError_.clear();

            if (hasPendingRememberParams_ && !pendingRememberProfileId_.empty() && !pendingRememberConnId_.empty()) {
                config_.setRememberedParams(pendingRememberProfileId_, pendingRememberConnId_, pendingRememberParams_);
                config_.saveVault();
                diagLog().info("auth", "Saved remembered connection credentials to encrypted vault");
                clearStagedRememberParams();
            }

            updateOverlayVisibility();
            updateSessionStatsText();
        }
    }

    if (sessionHasFirstFrame_ && sessionState_ == SessionState::Connected) {
        renderer_.render(session_->framebuffer(), canvasHwnd_, 0);
    }
}

void MainWindow::onAsyncSessionState()
{
    std::deque<QueuedStateEvent> events;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        events.swap(pendingStateQueue_);
    }

    for (const auto& q : events) {
        if (q.gen != sessionGen_) continue;
        if (mode_ != ViewMode::Session) continue;

        const auto& ev = q.ev;
        sessionState_ = ev.state;
        sessionStatusHeading_ = ev.message;
        sessionStatusDetail_ = ev.detail;
        sessionIsAuthError_ = ev.isAuthError;
        sessionIsTokenExpired_ = ev.isTokenExpired;
        sessionIsRetryable_ = ev.isRetryable;

        if (ev.state == SessionState::Error && ev.isAuthError) {
            clearStagedRememberParams();
            if (lastSessionKind_ == ProfileKind::Guacamole && !selectedProfileId_.empty() && !lastGuacConn_.id.empty()) {
                config_.clearRememberedParams(selectedProfileId_, lastGuacConn_.id);
                config_.saveVault();
                diagLog().warn("auth", "Cleared remembered credentials after remote authentication failure");
            }
            lastRequiredError_ = !ev.detail.empty() ? ev.detail : ev.message;
        }

        updateSessionStatsText();
        updateOverlayVisibility();
        if (overlayHwnd_ && IsWindowVisible(overlayHwnd_)) {
            InvalidateRect(overlayHwnd_, nullptr, FALSE);
        }
        refreshDiagnosticsWindow();
    }
}

void MainWindow::onAsyncRequiredPrompt()
{
    std::deque<QueuedRequiredPrompt> prompts;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        prompts.swap(pendingRequiredQueue_);
    }

    for (const auto& p : prompts) {
        if (p.gen != sessionGen_ || mode_ != ViewMode::Session || !session_) continue;
        if (p.paramNames.empty()) continue;

        sessionState_ = SessionState::Prompting;
        sessionStatusHeading_ = "Waiting for credentials...";
        sessionStatusDetail_ = "The remote host requested authentication parameters.";
        updateSessionStatsText();
        updateOverlayVisibility();

        if (!selectedProfileId_.empty() && !lastGuacConn_.id.empty()) {
            auto remembered = config_.getRememberedParams(selectedProfileId_, lastGuacConn_.id);
            bool allFound = !remembered.empty();
            for (const auto& name : p.paramNames) {
                if (remembered.find(name) == remembered.end()) {
                    allFound = false;
                    break;
                }
            }
            if (allFound && requiredGuard_.canAutoAnswer(p.paramNames)) {
                std::vector<std::pair<std::string, std::string>> autoVals;
                autoVals.reserve(p.paramNames.size());
                for (const auto& name : p.paramNames) {
                    autoVals.emplace_back(name, remembered[name]);
                }
                for (auto& kv : remembered) secureWipeString(kv.second);

                diagLog().info("auth", "Auto-submitting remembered credentials for connection");
                sessionState_ = SessionState::Waiting;
                sessionStatusHeading_ = "Authenticating...";
                sessionStatusDetail_ = "Submitting remembered credentials to remote host...";
                updateSessionStatsText();
                updateOverlayVisibility();
                session_->submitRequiredParams(autoVals);
                for (auto& kv : autoVals) secureWipeString(kv.second);
                continue;
            }
            for (auto& kv : remembered) secureWipeString(kv.second);
        }

        requiredGuard_.markManualPrompt();
        std::vector<std::pair<std::string, std::string>> entered;
        bool remember = false;
        const bool accepted = showRequiredCredentialDialog(p.paramNames, lastRequiredError_, entered, remember);

        if (p.gen != sessionGen_ || mode_ != ViewMode::Session || !session_
            || sessionState_ == SessionState::Error || sessionState_ == SessionState::Disconnected) {
            for (auto& kv : entered) secureWipeString(kv.second);
            continue;
        }

        if (accepted) {
            if (remember && !selectedProfileId_.empty() && !lastGuacConn_.id.empty()) {
                clearStagedRememberParams();
                pendingRememberProfileId_ = selectedProfileId_;
                pendingRememberConnId_ = lastGuacConn_.id;
                for (const auto& kv : entered) {
                    pendingRememberParams_[kv.first] = kv.second;
                }
                hasPendingRememberParams_ = true;
            } else {
                clearStagedRememberParams();
            }

            sessionState_ = SessionState::Waiting;
            sessionStatusHeading_ = "Authenticating...";
            sessionStatusDetail_ = "Submitting credentials to remote host...";
            updateSessionStatsText();
            updateOverlayVisibility();

            session_->submitRequiredParams(entered);
            for (auto& kv : entered) secureWipeString(kv.second);
        } else {
            for (auto& kv : entered) secureWipeString(kv.second);
            clearStagedRememberParams();
            session_->cancelRequiredParams();
            sessionState_ = SessionState::Disconnected;
            sessionStatusHeading_ = "Authentication cancelled";
            sessionStatusDetail_ = "You cancelled the credential prompt.";
            updateSessionStatsText();
            updateOverlayVisibility();
        }
    }
}

void MainWindow::onAsyncClipboardRemote()
{
    uint64_t gen = 0;
    std::string text;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        gen = pendingClipGen_;
        text = pendingClipText_;
    }
    if (gen != sessionGen_) return;
    if (!text.empty() && config_.prefs().syncClipboard) {
        clipboard_.applyRemoteText(text);
    }
}

void MainWindow::onAsyncDesktopName()
{
    uint64_t gen = 0;
    std::string name;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        gen = pendingDesktopGen_;
        name = pendingDesktopName_;
    }
    if (gen != sessionGen_) return;
    if (!name.empty() && mode_ == ViewMode::Session) {
        SetWindowTextW(hwnd_, toWide("OMG Desktop — " + name).c_str());
    }
}

bool MainWindow::promptTlsTrustFromWorker(
    const std::string& hostKey,
    const std::string& sha256Hex,
    bool isMismatch)
{
    std::lock_guard<std::mutex> orderLock(tlsOrderMu_);
    if (shuttingDown_.load()) return false;

    std::unique_lock<std::mutex> lock(tlsMu_);
    if (tlsAbort_ || shuttingDown_.load()) return false;
    ++tlsPromptSeq_;
    tlsHostKey_ = hostKey;
    tlsFingerprint_ = sha256Hex;
    tlsMismatch_ = isMismatch;
    tlsRequestActive_ = true;
    tlsResponseReady_ = false;
    tlsAccepted_ = false;

    PostMessageW(hwnd_, WM_OMG_TLS_PROMPT, 0, 0);
    tlsCv_.wait(lock, [&] { return tlsResponseReady_ || tlsAbort_ || shuttingDown_.load(); });
    const bool accepted = tlsAccepted_ && !tlsAbort_ && !shuttingDown_.load();
    tlsRequestActive_ = false;
    return accepted;
}

void MainWindow::handlePendingTlsPromptOnUi()
{
    std::string hostKey;
    std::string fp;
    bool mismatch = false;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        if (!tlsRequestActive_ || tlsResponseReady_ || tlsAbort_ || shuttingDown_.load()) return;
        hostKey = tlsHostKey_;
        fp = tlsFingerprint_;
        mismatch = tlsMismatch_;
        seq = tlsPromptSeq_;
    }

    const std::string body = mismatch
        ? ("WARNING: The TLS certificate presented by " + hostKey
           + " has CHANGED from your previously pinned fingerprint! This could indicate a man-in-the-middle attack or a server certificate rotation.\n\nTrust and update the pinned SHA-256 fingerprint in your encrypted OS vault?")
        : ("The TLS certificate presented by " + hostKey
           + " is self-signed or not trusted by Windows.\n\nVerify the SHA-256 fingerprint below before trusting and pinning it in your encrypted OS vault:");

    const bool accepted = runDarkConfirmModal(
        hInst_, hwnd_, dpi_,
        fontNormal_, fontSmall_, fontBold_, fontTitle_, fontMono_,
        brWindow_, brCard_, brLog_,
        mismatch ? "TLS Certificate Mismatch" : "Trust Server Certificate",
        mismatch ? "CERTIFICATE MISMATCH" : "UNTRUSTED CERTIFICATE",
        mismatch ? theme::kDangerBg : theme::kAmberBadgeBg,
        mismatch ? theme::kDangerText : theme::kAmberBadgeText,
        mismatch ? "TLS Certificate Changed!" : "Trust Server Certificate?",
        body,
        "Host: " + hostKey + "\r\nSHA-256: " + fp,
        "Trust & Pin",
        "Cancel",
        /*dangerPrimary=*/mismatch,
        /*defaultCancel=*/true);

    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        if (tlsPromptSeq_ == seq) {
            tlsAccepted_ = accepted;
            tlsResponseReady_ = true;
            tlsRequestActive_ = false;
        }
    }
    tlsCv_.notify_all();
}

// ============================================================================
// Main Window Message Loop Dispatch
// ============================================================================

LRESULT MainWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi) {
            mmi->ptMinTrackSize.x = theme::scaleDpi(820, dpi_);
            mmi->ptMinTrackSize.y = theme::scaleDpi(560, dpi_);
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
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd_, &ps);
        if (mode_ == ViewMode::Onboarding) {
            paintOnboardingBackdrop(hdc);
        } else if (mode_ == ViewMode::Launcher) {
            paintLauncherBackdrop(hdc);
        } else {
            paintSessionBackdrop(hdc);
        }
        EndPaint(hwnd_, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (mode_ == ViewMode::Onboarding) {
            const HWND edits[4] = {obEditName_, obEditAddr_, obEditUser_, obEditPass_};
            for (int i = 0; i < 4; ++i) {
                if (PtInRect(&rcObInputBoxes_[i], pt) && IsWindowVisible(edits[i])) {
                    SetFocus(edits[i]);
                    return 0;
                }
            }
        } else if (mode_ == ViewMode::Launcher) {
            if (PtInRect(&rcFilterBox_, pt) && IsWindowVisible(editFilter_)) {
                SetFocus(editFilter_);
                return 0;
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
            SetTextColor(hdc, (sessionState_ == SessionState::Error) ? theme::kDangerText : theme::kTextSecondary);
            SetBkColor(hdc, theme::kBgToolbar);
            return reinterpret_cast<LRESULT>(brToolbar_);
        }
        if (mode_ == ViewMode::Onboarding && ctrl == lblPortable_) {
            SetTextColor(hdc, theme::kTextMuted);
            SetBkColor(hdc, theme::kBgWindow);
            return reinterpret_cast<LRESULT>(brWindow_);
        }
        if (ctrl == lblVncTitle_ || ctrl == lblVncAddr_ || ctrl == lblVncInfo_ || ctrl == lblVncNote_) {
            COLORREF col = theme::kTextPrimary;
            if (ctrl == lblVncAddr_) col = theme::kAccentText;
            else if (ctrl == lblVncInfo_) col = theme::kTextSecondary;
            else if (ctrl == lblVncNote_) col = theme::kTextMuted;
            SetTextColor(hdc, col);
            SetBkColor(hdc, theme::kBgWindow);
            return reinterpret_cast<LRESULT>(brWindow_);
        }
        const bool isMuted = (ctrl == lblConnsEmpty_ || ctrl == lblPortable_ || ctrl == lblServersHeader_);
        const bool isSecondary = (ctrl == obLblSub_ || ctrl == obLblName_ || ctrl == obLblAddr_
                                  || ctrl == obLblUser_ || ctrl == obLblPass_ || ctrl == lblRightAddr_);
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

        if (id == IDC_OB_EDIT_NAME || id == IDC_OB_EDIT_ADDR || id == IDC_OB_EDIT_USER
            || id == IDC_OB_EDIT_PASS || id == IDC_EDIT_FILTER) {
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
                    selectProfileById(p.id, /*autoLoad=*/true);
                }
            } else if (code == LBN_DBLCLK) {
                const LRESULT sel = SendMessageW(listProfiles_, LB_GETCURSEL, 0, 0);
                if (sel != LB_ERR && static_cast<size_t>(sel) < config_.profiles().size()) {
                    const auto& p = config_.profiles()[static_cast<size_t>(sel)];
                    selectedProfileId_ = p.id;
                    if (p.kind == ProfileKind::DirectVnc) {
                        launchDirectVnc(p);
                    } else {
                        signInOrConnectSelected({}, false, /*promptPasswordIfMissing=*/true);
                    }
                }
            }
            return 0;
        }

        if (id == IDC_LIST_CONNS) {
            if (code == LBN_DBLCLK) launchSelectedGuacConnection();
            return 0;
        }

        if (id == IDC_TB_STATS && code == STN_CLICKED) {
            openDiagnosticsWindow();
            return 0;
        }

        if (code != BN_CLICKED) {
            return 0;
        }

        switch (id) {
        // State A — Onboarding actions
        case IDC_OB_KIND_GUAC:
            setOnboardingKind(ProfileKind::Guacamole);
            return 0;
        case IDC_OB_KIND_VNC:
            setOnboardingKind(ProfileKind::DirectVnc);
            return 0;
        case IDC_OB_PASS_TOGGLE:
            obPassRevealed_ = !obPassRevealed_;
            SendMessageW(obEditPass_, EM_SETPASSWORDCHAR, obPassRevealed_ ? 0 : static_cast<WPARAM>(0x25CF), 0);
            SetWindowTextW(obBtnPassToggle_, obPassRevealed_ ? L"Hide" : L"Show");
            InvalidateRect(obEditPass_, nullptr, TRUE);
            InvalidateRect(obBtnPassToggle_, nullptr, FALSE);
            SetFocus(obEditPass_);
            return 0;
        case IDC_OB_CHK_REMEMBER:
            obRememberChecked_ = !obRememberChecked_;
            InvalidateRect(obChkRemember_, nullptr, FALSE);
            return 0;
        case IDC_OB_BTN_PRIMARY:
            submitOnboarding();
            return 0;

        // State B — Everyday Launcher actions
        case IDC_BTN_ADD_SERVER:
            openAddServerModal();
            return 0;
        case IDC_BTN_SETTINGS:
            openSettingsModal();
            return 0;
        case IDC_BTN_RIGHT_EDIT:
        case IDC_BTN_VNC_EDIT:
            if (!selectedProfileId_.empty()) openEditServerModal(selectedProfileId_);
            return 0;
        case IDC_BTN_RIGHT_REFRESH:
            if (const ServerProfile* p = config_.findProfile(selectedProfileId_)) {
                if (p->kind == ProfileKind::DirectVnc) {
                    launchDirectVnc(*p);
                } else {
                    signInOrConnectSelected({}, false, /*promptPasswordIfMissing=*/true);
                }
            }
            return 0;
        case IDC_BTN_VNC_CONNECT:
            if (const ServerProfile* p = config_.findProfile(selectedProfileId_)) {
                if (p->kind == ProfileKind::DirectVnc) {
                    launchDirectVnc(*p);
                }
            }
            return 0;
        case IDC_BTN_LAUNCH_CONN:
            launchSelectedGuacConnection();
            return 0;
        case IDC_BTN_LAUNCHER_LOG:
            openDiagnosticsWindow();
            return 0;

        // Session toolbar commands
        case IDC_TB_BACK:
            disconnectToLauncher();
            return 0;
        case IDC_TB_RECONNECT:
            reconnectCurrentSession();
            return 0;
        case IDC_TB_SPEED:
            config_.prefs().speedMode = !config_.prefs().speedMode;
            config_.saveVault();
            if (session_) session_->setSpeedMode(config_.prefs().speedMode);
            updateToolbarLabels();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAS:
            config_.prefs().casSharpness = (config_.prefs().casSharpness + 1) % 3;
            config_.saveVault();
            renderer_.setCasLevel(config_.prefs().casSharpness);
            updateToolbarLabels();
            requestSessionRender();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAPTURE:
            config_.prefs().captureKeyboard = !config_.prefs().captureKeyboard;
            config_.saveVault();
            syncKeyboardHookState();
            updateToolbarLabels();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_SCALE:
            config_.prefs().scaleFit = !config_.prefs().scaleFit;
            config_.saveVault();
            renderer_.setScaleFit(config_.prefs().scaleFit);
            updateToolbarLabels();
            requestSessionRender();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_CAD:
            sendCtrlAltDel();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
            return 0;
        case IDC_TB_LOG:
            openDiagnosticsWindow();
            return 0;
        case IDC_TB_FULLSCREEN:
            toggleFullscreen();
            if (sessionHasFirstFrame_) SetFocus(canvasHwnd_);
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
        if (wParam == kOverlayAnimTimerId) {
            overlaySpinnerAngle_ = std::fmod(overlaySpinnerAngle_ + 10.0f, 360.0f);
            if (overlayHwnd_ && IsWindowVisible(overlayHwnd_)) {
                InvalidateRect(overlayHwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (wParam == kStatsTimerId) {
            if (mode_ == ViewMode::Session) {
                updateSessionStatsText();
                if (overlayHwnd_ && IsWindowVisible(overlayHwnd_)) {
                    InvalidateRect(overlayHwnd_, nullptr, FALSE);
                }
            }
            if (diagHwnd_ && IsWindow(diagHwnd_)) {
                refreshDiagnosticsWindow(false);
            }
            return 0;
        }
        if (wParam == kResizeDebounceTimerId) {
            KillTimer(hwnd_, kResizeDebounceTimerId);
            if (mode_ == ViewMode::Session && session_ && sessionState_ == SessionState::Connected && canvasHwnd_) {
                RECT crc{};
                GetClientRect(canvasHwnd_, &crc);
                const int cw = static_cast<int>(crc.right - crc.left);
                const int ch = static_cast<int>(crc.bottom - crc.top);
                if (cw >= 320 && ch >= 240) {
                    session_->sendResize(cw, ch, static_cast<int>(dpi_));
                }
            }
            return 0;
        }
        return 0;

    case WM_OMG_SIGNIN_DONE:
        onAsyncSignInComplete();
        return 0;

    case WM_OMG_SESSION_STATE:
        onAsyncSessionState();
        return 0;

    case WM_OMG_REQUIRED_PROMPT:
        onAsyncRequiredPrompt();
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
        KillTimer(hwnd_, kOverlayAnimTimerId);
        overlayAnimRunning_ = false;

        if (!fullscreen_) {
            RECT rc{};
            if (GetWindowRect(hwnd_, &rc) && dpi_ > 0) {
                config_.prefs().windowWidth = std::max(640, MulDiv(rc.right - rc.left, 96, static_cast<int>(dpi_)));
                config_.prefs().windowHeight = std::max(480, MulDiv(rc.bottom - rc.top, 96, static_cast<int>(dpi_)));
            }
        }
        config_.saveVault();

        wipeEditControl(obEditPass_);
        stopActiveSession();
        if (authThread_.joinable()) {
            authThread_.join();
        }
        logoutActiveAuthAsync(/*syncOnExit=*/true);
        secureWipeString(lastVncProfile_.password);

        if (diagHwnd_ && IsWindow(diagHwnd_)) {
            DestroyWindow(diagHwnd_);
            diagHwnd_ = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace omg
