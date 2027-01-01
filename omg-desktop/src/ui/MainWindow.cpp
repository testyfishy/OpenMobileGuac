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

namespace omg {

namespace {

constexpr wchar_t kWndClassName[] = L"OMGDesktopMainWindowClass";
constexpr wchar_t kCanvasClassName[] = L"OMGDesktopCanvasClass";
constexpr wchar_t kOverlayClassName[] = L"OMGDesktopOverlayClass";
constexpr wchar_t kDiagWndClassName[] = L"OMGDesktopDiagWindowClass";
constexpr wchar_t kCredDialogClass[] = L"OMGDesktopCredDialogClass";
constexpr wchar_t kConfirmDialogClass[] = L"OMGDesktopConfirmDialogClass";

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

// Launcher control IDs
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
constexpr int IDC_BTN_LAUNCHER_LOG = 217;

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

// Dark modal dialog dynamic IDs
constexpr int IDC_DLG_REMEMBER = 601;
constexpr int IDC_DLG_FIELD_BASE = 700;
constexpr int IDC_DLG_TOGGLE_BASE = 800;

std::string getEditUtf8(HWND edit)
{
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
        // Pill badge
        theme::fillRoundRect(
            mem, st->rcBadge, static_cast<float>(S(5)),
            theme::kAccentSoft, theme::kAccent, 1.0f);
        HGDIOBJ oldFont = SelectObject(mem, st->fontSmall);
        SetTextColor(mem, theme::kAccentText);
        DrawTextW(mem, toWide(st->badgeText).c_str(), -1, &st->rcBadge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Title & Subtitle
        SelectObject(mem, st->fontTitle);
        SetTextColor(mem, theme::kTextPrimary);
        DrawTextW(mem, toWide(st->title).c_str(), -1, &st->rcTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        SelectObject(mem, st->fontNormal);
        SetTextColor(mem, theme::kTextSecondary);
        DrawTextW(mem, toWide(st->subtitle).c_str(), -1, &st->rcSubtitle, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

        // Optional error banner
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

        // Field labels, hints, and rounded input containers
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

        if (id == IDC_DLG_REMEMBER) {
            FillRect(dis->hDC, &dis->rcItem, st->brCard);
            const int boxSz = S(18);
            const int cy = (dis->rcItem.top + dis->rcItem.bottom) / 2;
            RECT box{dis->rcItem.left + 1, cy - boxSz / 2, dis->rcItem.left + 1 + boxSz, cy - boxSz / 2 + boxSz};
            const bool hovered = (st->hoveredCtrl == dis->hwndItem);
            const bool focused = (dis->itemState & ODS_FOCUS) != 0;
            const COLORREF fill = st->rememberChecked ? theme::kAccent : theme::kBgInput;
            const COLORREF border = focused ? theme::kFocusRing
                : (st->rememberChecked ? theme::kAccent : (hovered ? theme::kTextSecondary : theme::kBorderStrong));
            theme::fillRoundRect(dis->hDC, box, static_cast<float>(S(4)), fill, border, focused ? 1.5f : 1.0f);
            if (st->rememberChecked) {
                theme::drawCheckmark(dis->hDC, box, theme::kAccentInk, std::max(1.8f, static_cast<float>(S(2))));
            }
            RECT tr = dis->rcItem;
            tr.left = box.right + S(9);
            wchar_t cap[128]{};
            GetWindowTextW(dis->hwndItem, cap, static_cast<int>(std::size(cap)));
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, theme::kTextPrimary);
            HGDIOBJ oldF = SelectObject(dis->hDC, st->fontNormal);
            DrawTextW(dis->hDC, cap, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dis->hDC, oldF);
            return TRUE;
        }

        const bool isToggle = (id >= IDC_DLG_TOGGLE_BASE && id < IDC_DLG_TOGGLE_BASE + 64);
        const bool isPrimary = (id == IDOK);
        const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        const bool focused = (dis->itemState & ODS_FOCUS) != 0;
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);

        if (isToggle) {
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

        FillRect(dis->hDC, &dis->rcItem, st->brCard);
        COLORREF fill = theme::kBgButton;
        COLORREF border = theme::kBorderStrong;
        COLORREF text = theme::kTextPrimary;
        if (isPrimary) {
            fill = pressed ? theme::kAccentDown : (hovered ? theme::kAccentHover : theme::kAccent);
            border = focused ? theme::kFocusRing : fill;
            text = theme::kAccentInk;
        } else {
            fill = pressed ? theme::kBgButtonDown : (hovered ? theme::kBgButtonHover : theme::kBgButton);
            border = focused ? theme::kFocusRing : (hovered ? theme::kTextMuted : theme::kBorderStrong);
        }
        RECT rc = dis->rcItem;
        theme::fillRoundRect(dis->hDC, rc, static_cast<float>(S(7)), fill, border, focused ? 1.5f : 1.0f);
        wchar_t cap[64]{};
        GetWindowTextW(dis->hwndItem, cap, static_cast<int>(std::size(cap)));
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, text);
        HGDIOBJ oldF = SelectObject(dis->hDC, isPrimary ? st->fontBold : st->fontNormal);
        DrawTextW(dis->hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dis->hDC, oldF);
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

        if (id == IDOK) {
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

    // Measure exact badge width
    if (HDC hdc = GetDC(dlg)) {
        HGDIOBJ oldF = SelectObject(hdc, fontSmall);
        RECT mrc{0, 0, S(300), S(22)};
        DrawTextW(hdc, toWide(badgeText).c_str(), -1, &mrc, DT_CALCRECT | DT_SINGLELINE);
        SelectObject(hdc, oldF);
        ReleaseDC(dlg, hdc);
        st.rcBadge.right = st.rcBadge.left + std::max(S(80), static_cast<int>(mrc.right - mrc.left) + S(20));
    }

    // Create dynamic input controls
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
                SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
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
                        SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
                    } else {
                        SendMessageW(dlg, WM_COMMAND, IDOK, 0);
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

    // Wipe every edit control BEFORE destroying the window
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
// Flagship Dark GDI+ Modal: Confirmation (TLS Trust / HTTP Fallback / Delete)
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
        const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
        const bool focused = (dis->itemState & ODS_FOCUS) != 0;
        const bool hovered = (st->hoveredCtrl == dis->hwndItem);

        FillRect(dis->hDC, &dis->rcItem, st->brCard);
        COLORREF fill = theme::kBgButton;
        COLORREF border = theme::kBorderStrong;
        COLORREF text = theme::kTextPrimary;

        if (isAccept && st->dangerPrimary) {
            fill = hovered ? theme::kDangerHover : theme::kDangerBg;
            border = focused ? theme::kFocusRing : theme::kDangerBorder;
            text = theme::kDangerText;
        } else if (isAccept) {
            fill = pressed ? theme::kAccentDown : (hovered ? theme::kAccentHover : theme::kAccent);
            border = focused ? theme::kFocusRing : fill;
            text = theme::kAccentInk;
        } else {
            fill = pressed ? theme::kBgButtonDown : (hovered ? theme::kBgButtonHover : theme::kBgButton);
            border = focused ? theme::kFocusRing : (hovered ? theme::kTextMuted : theme::kBorderStrong);
        }

        RECT rc = dis->rcItem;
        theme::fillRoundRect(dis->hDC, rc, static_cast<float>(S(7)), fill, border, focused ? 1.5f : 1.0f);
        wchar_t cap[64]{};
        GetWindowTextW(dis->hwndItem, cap, static_cast<int>(std::size(cap)));
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, text);
        HGDIOBJ oldF = SelectObject(dis->hDC, isAccept ? st->fontBold : st->fontNormal);
        DrawTextW(dis->hDC, cap, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dis->hDC, oldF);
        return TRUE;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        if (id == IDOK) {
            st->accepted = true;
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

    const int accW = S(142);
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
                SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                HWND focus = GetFocus();
                if (focus == st.btnAccept) {
                    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
                } else if (focus == st.btnCancel) {
                    SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
                } else {
                    SendMessageW(dlg, WM_COMMAND, defaultCancel ? IDCANCEL : IDOK, 0);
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
    refreshProfileList();
    if (!config_.profiles().empty()) {
        SendMessageW(listProfiles_, LB_SETCURSEL, 0, 0);
        selectedProfileId_ = config_.profiles()[0].id;
        loadProfileIntoEditor(&config_.profiles()[0]);
    } else {
        loadProfileIntoEditor(nullptr);
    }

    clipboard_.attach(hwnd_, [this](const std::string& text) {
        if (mode_ == ViewMode::Session && session_ && sessionState_ == SessionState::Connected
            && config_.prefs().syncClipboard) {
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
        if (diagHwnd_ && IsWindow(diagHwnd_) && IsDialogMessageW(diagHwnd_, &msg)) {
            continue;
        }
        if (mode_ == ViewMode::Launcher) {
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
            0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX | extra,
            0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };
    auto mkBtn = [&](HWND parent, const wchar_t* text, int id, bool initiallyVisible = true) {
        DWORD style = WS_CHILD | WS_TABSTOP | BS_OWNERDRAW;
        if (initiallyVisible) style |= WS_VISIBLE;
        HWND b = CreateWindowExW(
            0, L"BUTTON", text, style,
            0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SetWindowSubclass(b, &MainWindow::hoverButtonProc, kHoverSubclassId, reinterpret_cast<DWORD_PTR>(this));
        return b;
    };
    auto mkEdit = [&](int id, DWORD extraStyle = 0) {
        return CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
            0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
    };

    lblBrand_ = mkStatic(L"OpenMobileGuac");
    const std::wstring sub = toWide(std::string("Desktop v") + OMG_DESKTOP_VERSION);
    lblBrandSub_ = mkStatic(sub.c_str());

    const std::wstring storageLbl = toWide(config_.storageLabel());
    lblPortable_ = mkStatic(storageLbl.c_str());
    btnLauncherLog_ = mkBtn(hwnd_, L"View Log", IDC_BTN_LAUNCHER_LOG);

    listProfiles_ = CreateWindowExW(
        0, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_PROFILES)), hInst_, nullptr);
    theme::applyDarkScrollbar(listProfiles_);

    lblSidebarEmpty_ = mkStatic(L"No saved servers yet.\nAdd a Guacamole server or\nDirect VNC host to start.", SS_CENTER);

    btnAddGuac_ = mkBtn(hwnd_, L"+ Guacamole", IDC_BTN_ADD_GUAC);
    btnAddVnc_ = mkBtn(hwnd_, L"+ Direct VNC", IDC_BTN_ADD_VNC);
    btnDeleteProfile_ = mkBtn(hwnd_, L"Delete", IDC_BTN_DEL_PROFILE);

    lblEditHeader_ = mkStatic(L"Server Connection");
    btnKindGuac_ = mkBtn(hwnd_, L"Apache Guacamole", IDC_BTN_KIND_GUAC);
    btnKindVnc_ = mkBtn(hwnd_, L"Direct VNC", IDC_BTN_KIND_VNC);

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

    chkRemember_ = mkBtn(hwnd_, L"Remember password (encrypted vault)", IDC_CHK_REMEMBER);
    btnSaveProfile_ = mkBtn(hwnd_, L"Save", IDC_BTN_SAVE_PROFILE);
    btnConnectProfile_ = mkBtn(hwnd_, L"Sign In", IDC_BTN_CONNECT_PROFILE);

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

    btnLaunchConn_ = mkBtn(hwnd_, L"Connect Selected", IDC_BTN_LAUNCH_CONN);
    EnableWindow(btnLaunchConn_, FALSE);
    lblStatus_ = mkStatic(L"Ready — enter your Guacamole server or Direct VNC host and press Enter.");

    // Session toolbar controls
    btnBack_ = mkBtn(hwnd_, L"← Servers", IDC_TB_BACK, false);
    btnReconnect_ = mkBtn(hwnd_, L"Reconnect", IDC_TB_RECONNECT, false);
    btnSpeedQuality_ = mkBtn(hwnd_, L"Speed", IDC_TB_SPEED, false);
    btnCas_ = mkBtn(hwnd_, L"CAS: Crisp", IDC_TB_CAS, false);
    btnCaptureKeys_ = mkBtn(hwnd_, L"Keys: Normal", IDC_TB_CAPTURE, false);
    btnScale_ = mkBtn(hwnd_, L"Fit", IDC_TB_SCALE, false);
    btnCad_ = mkBtn(hwnd_, L"Ctrl+Alt+Del", IDC_TB_CAD, false);
    btnLog_ = mkBtn(hwnd_, L"Log", IDC_TB_LOG, false);
    btnFullscreen_ = mkBtn(hwnd_, L"Fullscreen", IDC_TB_FULLSCREEN, false);
    lblSessionStats_ = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | SS_RIGHT | SS_CENTERIMAGE | SS_NOPREFIX | SS_NOTIFY,
        0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TB_STATS)), hInst_, nullptr);
    canvasHwnd_ = CreateWindowExW(
        0, kCanvasClassName, L"", WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);

    // Double-buffered GDI+ in-session status/error overlay child window
    overlayHwnd_ = CreateWindowExW(
        0, kOverlayClassName, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, 10, 10, hwnd_, nullptr, hInst_, this);
    btnOverlayRetry_ = mkBtn(overlayHwnd_, L"Retry", IDC_OV_RETRY, false);
    btnOverlayLog_ = mkBtn(overlayHwnd_, L"View Log", IDC_OV_LOG, false);
    btnOverlayCancel_ = mkBtn(overlayHwnd_, L"Cancel", IDC_OV_CANCEL, false);
    btnOverlayBack_ = mkBtn(overlayHwnd_, L"← Servers", IDC_OV_BACK, false);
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
        lblBrandSub_, lblSidebarEmpty_, lblConnsEmpty_, lblPortable_, btnLauncherLog_,
        editName_, editAddr_, editUser_, editPass_, editFilter_, lblStatus_,
        btnAddGuac_, btnAddVnc_, btnDeleteProfile_, btnKindGuac_, btnKindVnc_,
        chkRemember_, btnSaveProfile_, btnConnectProfile_, btnLaunchConn_,
        btnBack_, btnReconnect_, btnSpeedQuality_, btnCas_, btnCaptureKeys_,
        btnScale_, btnCad_, btnLog_, btnFullscreen_,
        btnOverlayRetry_, btnOverlayLog_, btnOverlayCancel_, btnOverlayBack_,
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
                ? L"Direct VNC connects straight to your host over TCP (TCP_NODELAY) with Tight/ZRLE,\nLossless Text Settle, and GPU CAS sharpening.\n\nNote: Direct VNC is unencrypted TCP — use over Tailscale, WireGuard, or LAN."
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
        lblBrand_, lblBrandSub_, lblPortable_, btnLauncherLog_, btnAddGuac_, btnAddVnc_, btnDeleteProfile_,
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
        btnScale_, btnCad_, btnLog_, btnFullscreen_, lblSessionStats_,
    };
    for (HWND h : sessionCtrls) {
        if (h) ShowWindow(h, showSession);
    }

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
            if (session_) {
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
    const int logBtnW = S(78);
    MoveWindow(btnLauncherLog_, cx + cw - logBtnW, connBtnY, logBtnW, S(32), TRUE);
    const int portX = isVnc ? cx : (cx + S(176));
    const int portW = std::max(S(80), (cx + cw - logBtnW - S(10)) - portX);
    MoveWindow(lblPortable_, portX, connBtnY + S(6), portW, S(20), TRUE);

    MoveWindow(lblStatus_, outer + S(2), h - statusH - S(6), w - outer * 2, statusH, TRUE);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::paintLauncherBackdrop(HDC hdc)
{
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = std::max(1, static_cast<int>(client.right - client.left));
    const int ch = std::max(1, static_cast<int>(client.bottom - client.top));

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    FillRect(memDc, &client, brWindow_);

    const float rad = static_cast<float>(theme::scaleDpi(10, dpi_));
    theme::fillRoundRect(memDc, rcSidebarCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);
    theme::fillRoundRect(memDc, rcEditorCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);
    theme::fillRoundRect(memDc, rcConnsCard_, rad, theme::kBgCard, theme::kBorder, 1.0f);

    if (iconLarge_) {
        const int sz = theme::scaleDpi(30, dpi_);
        DrawIconEx(
            memDc,
            rcSidebarCard_.left + theme::scaleDpi(16, dpi_),
            rcSidebarCard_.top + theme::scaleDpi(18, dpi_),
            iconLarge_, sz, sz, 0, nullptr, DI_NORMAL);
    }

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

    // Heading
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

    // Detail + elapsed timer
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

    // Optional amber slow-connect hint or unencrypted notice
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
            setStatusText("Your Guacamole session token expired — please sign in again.", true);
            SetFocus(editPass_);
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
    if (id == IDC_CHK_REMEMBER || id == IDC_DIAG_HIDE_HOSTS) {
        drawOwnerCheckbox(dis);
        return;
    }

    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis.itemState & ODS_DISABLED) != 0;
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const bool hovered = (hoveredControl_ == dis.hwndItem) && !disabled;

    const bool isPrimary = (id == IDC_BTN_CONNECT_PROFILE || id == IDC_BTN_LAUNCH_CONN
                            || id == IDC_OV_RETRY || id == IDC_DIAG_COPY);
    const bool isDanger = (id == IDC_BTN_DEL_PROFILE || id == IDC_OV_CANCEL);
    const bool isToggleActive =
        (id == IDC_BTN_KIND_GUAC && editingKind_ == ProfileKind::Guacamole)
        || (id == IDC_BTN_KIND_VNC && editingKind_ == ProfileKind::DirectVnc)
        || (id == IDC_TB_SPEED && config_.prefs().speedMode)
        || (id == IDC_TB_CAS && config_.prefs().casSharpness > 0)
        || (id == IDC_TB_CAPTURE && config_.prefs().captureKeyboard)
        || (id == IDC_TB_LOG && diagHwnd_ != nullptr && IsWindow(diagHwnd_));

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
    }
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
    const bool isDiag = (static_cast<int>(dis.CtlID) == IDC_DIAG_HIDE_HOSTS);
    const bool checked = isDiag ? diagHideHosts_ : rememberChecked_;
    FillRect(dis.hDC, &dis.rcItem, isDiag ? brWindow_ : brCard_);

    const int boxSz = theme::scaleDpi(18, dpi_);
    const int cy = (dis.rcItem.top + dis.rcItem.bottom) / 2;
    RECT box{dis.rcItem.left + 1, cy - boxSz / 2, dis.rcItem.left + 1 + boxSz, cy - boxSz / 2 + boxSz};

    const bool hovered = (hoveredControl_ == dis.hwndItem);
    const bool focused = (dis.itemState & ODS_FOCUS) != 0;
    const COLORREF fill = checked ? theme::kAccent : theme::kBgInput;
    const COLORREF border = focused ? theme::kFocusRing
        : (checked ? theme::kAccent : (hovered ? theme::kTextSecondary : theme::kBorderStrong));
    theme::fillRoundRect(dis.hDC, box, static_cast<float>(theme::scaleDpi(4, dpi_)), fill, border, focused ? 1.5f : 1.0f);

    if (checked) {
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

    // Populate live Session Info KPIs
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
// Launcher Profile Management & Sign-In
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
        wipeEditControl(editPass_);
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
    secureWipeString(p.password);
    selectedProfileId_ = p.id;
    config_.saveVault();
    refreshProfileList();
    setStatusText("Saved server '" + p.name + "' to encrypted vault.");
}

void MainWindow::deleteSelectedProfile()
{
    if (selectedProfileId_.empty()) return;
    const ServerProfile* p = config_.findProfile(selectedProfileId_);
    const std::string label = p ? p->name : selectedProfileId_;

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

    config_.removeProfile(selectedProfileId_);
    config_.saveVault();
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
    if (syncOnExit) {
        guacLogout(http_, prev);
        secureWipeString(prev.authToken);
    } else {
        // Best-effort logout before wiping token
        guacLogout(http_, prev);
        secureWipeString(prev.authToken);
    }
}

void MainWindow::signInOrConnectSelected(
    const std::vector<std::pair<std::string, std::string>>& extraFields,
    bool allowHttpFallback)
{
    if (authInProgress_) return;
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

    authInProgress_ = true;

    // Grab previous auth session so worker can call guacLogout() cleanly when switching servers
    GuacAuthSession prevAuth = std::move(activeAuth_);
    activeAuth_ = {};

    ServerProfile snapshot = *profile;
    auto extraCopy = extraFields;
    setStatusText("Signing in to " + snapshot.address + "...");
    EnableWindow(btnConnectProfile_, FALSE);
    InvalidateRect(btnConnectProfile_, nullptr, FALSE);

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
    EnableWindow(btnConnectProfile_, TRUE);
    InvalidateRect(btnConnectProfile_, nullptr, FALSE);

    AsyncSignInResult res;
    {
        std::lock_guard<std::mutex> lock(asyncMu_);
        res = std::move(pendingSignIn_);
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
            setStatusText("Sign-in cancelled (HTTPS unavailable).", true);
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
            setStatusText("Verification cancelled.", true);
            return;
        }
        setStatusText("Sign-in error: " + res.error, true);
        return;
    }

    for (auto& kv : res.submittedExtraFields) secureWipeString(kv.second);

    secureWipeString(activeAuth_.authToken);
    activeAuth_ = std::move(res.auth);
    allConnections_ = std::move(res.connections);
    refreshConnectionList();

    char msg[180];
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

    // Wake/abort any pending TLS trust prompt BEFORE disconnect() so readerThread_
    // cannot deadlock on tlsCv_.wait() while the UI thread joins it.
    {
        std::lock_guard<std::mutex> lock(tlsMu_);
        tlsAbort_ = true;
        ++tlsPromptSeq_;
        tlsAccepted_ = false;
        tlsResponseReady_ = true;
        tlsRequestActive_ = false;
    }
    tlsCv_.notify_all();

    // Abort any in-flight openWebSocket() BEFORE disconnect() so UI thread NEVER freezes!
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

            // Persist remembered Guacamole `required` parameters ONLY after first frame succeeds!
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
        if (q.gen != sessionGen_) continue; // Drop stale events from previous sessions
        if (mode_ != ViewMode::Session) continue;

        const auto& ev = q.ev;
        sessionState_ = ev.state;
        sessionStatusHeading_ = ev.message;
        sessionStatusDetail_ = ev.detail;
        sessionIsAuthError_ = ev.isAuthError;
        sessionIsTokenExpired_ = ev.isTokenExpired;
        sessionIsRetryable_ = ev.isRetryable;

        if (ev.state == SessionState::Error && ev.isAuthError) {
            // Clear cached bad credentials so next attempt prompts fresh!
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

        // Check remembered params + RequiredAnswerGuard first (auto-answer at most once per attempt)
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

        // Session could have closed, errored, or changed while modal was open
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
    // Serialize concurrent TLS prompts from authThread_ and readerThread_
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
        return 1;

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
            SetTextColor(hdc, (sessionState_ == SessionState::Error) ? theme::kDangerText : theme::kTextSecondary);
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

        if (id == IDC_TB_STATS && code == STN_CLICKED) {
            openDiagnosticsWindow();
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
            if (mode_ == ViewMode::Session && session_ && canvasHwnd_) {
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

        wipeEditControl(editPass_);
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
