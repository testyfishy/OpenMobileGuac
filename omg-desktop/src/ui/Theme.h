#pragma once

#include <algorithm>
#include <cstdint>

#include <windows.h>
#include <dwmapi.h>
#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>
#include <uxtheme.h>

namespace omg::theme {

constexpr int kAppIconResourceId = 101;

// Exact OpenMobileGuac flagship dark palette (calibrated above pure black for IPS & OLED clarity)
constexpr COLORREF kBgWindow = RGB(18, 21, 27);        // #12151B (--omg-bg)
constexpr COLORREF kBgLog = RGB(14, 17, 22);           // #0E1116 (monospace log surface)
constexpr COLORREF kBgCard = RGB(26, 31, 40);          // #1A1F28 (--omg-surface)
constexpr COLORREF kBgToolbar = RGB(22, 26, 34);       // #161A22
constexpr COLORREF kBgInput = RGB(37, 44, 56);         // #252C38 (--omg-surface-2)
constexpr COLORREF kBgButton = RGB(37, 44, 56);        // #252C38
constexpr COLORREF kBgButtonHover = RGB(48, 57, 73);   // #303949
constexpr COLORREF kBgButtonDown = RGB(30, 36, 46);    // #1E242E
constexpr COLORREF kBgSelected = RGB(22, 46, 43);      // #162E2B

constexpr COLORREF kAccent = RGB(92, 200, 168);        // #5CC8A8 (--omg-accent mint-teal)
constexpr COLORREF kAccentHover = RGB(112, 214, 184);  // #70D6B8
constexpr COLORREF kAccentDown = RGB(72, 176, 145);    // #48B091
constexpr COLORREF kAccentSoft = RGB(20, 54, 48);      // #143630
constexpr COLORREF kAccentText = RGB(134, 232, 204);   // #86E8CC
constexpr COLORREF kAccentInk = RGB(6, 35, 27);        // #06231B (--omg-accent-ink)

constexpr COLORREF kFocusRing = RGB(127, 180, 255);    // #7FB4FF (--omg-focus)

constexpr COLORREF kSkyBadgeBg = RGB(18, 48, 68);      // #123044
constexpr COLORREF kSkyBadgeText = RGB(100, 200, 255); // #64C8FF
constexpr COLORREF kAmberBadgeBg = RGB(62, 44, 18);    // #3E2C12
constexpr COLORREF kAmberBadgeText = RGB(251, 191, 36);// #FBBF24

constexpr COLORREF kDangerBg = RGB(52, 24, 29);        // #34181D
constexpr COLORREF kDangerHover = RGB(74, 30, 38);     // #4A1E26
constexpr COLORREF kDangerBorder = RGB(153, 44, 52);   // #992C34
constexpr COLORREF kDangerText = RGB(248, 113, 113);   // #F87171

constexpr COLORREF kTextPrimary = RGB(240, 243, 248);  // #F0F3F8 (--omg-text)
constexpr COLORREF kTextSecondary = RGB(168, 178, 196);// #A8B2C4 (--omg-text-muted)
constexpr COLORREF kTextMuted = RGB(118, 130, 150);    // #768296
constexpr COLORREF kBorder = RGB(52, 61, 77);          // #343D4D (--omg-border)
constexpr COLORREF kBorderStrong = RGB(68, 80, 100);   // #445064

inline Gdiplus::Color toGdip(COLORREF c, BYTE alpha = 255) noexcept
{
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

inline void applyDarkTitleBar(HWND hwnd) noexcept
{
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    BOOL enabled = TRUE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &enabled, sizeof(enabled));
    constexpr DWORD kDwmwaCaptionColor = 35;
    COLORREF caption = kBgWindow;
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &caption, sizeof(caption));
}

inline void applyDarkScrollbar(HWND hwnd) noexcept
{
    if (hwnd) {
        SetWindowTheme(hwnd, L"DarkMode_Explorer", nullptr);
    }
}

inline int scaleDpi(int px, UINT dpi) noexcept
{
    return MulDiv(px, static_cast<int>(dpi), 96);
}

inline HFONT createUiFont(UINT dpi, int pointSize = 10, int weight = FW_NORMAL) noexcept
{
    const int height = -MulDiv(pointSize, static_cast<int>(dpi), 72);
    return CreateFontW(
        height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

// Silky-smooth anti-aliased rounded rectangle using inbox GDI+ (zero jagged corners on HiDPI!)
inline void fillRoundRect(
    HDC hdc,
    const RECT& rc,
    float radius,
    COLORREF fill,
    COLORREF border,
    float borderWidth = 1.0f) noexcept
{
    const float x = static_cast<float>(rc.left) + 0.5f;
    const float y = static_cast<float>(rc.top) + 0.5f;
    const float w = std::max(1.0f, static_cast<float>(rc.right - rc.left) - 1.0f);
    const float h = std::max(1.0f, static_cast<float>(rc.bottom - rc.top) - 1.0f);
    const float r = std::min({radius, w * 0.5f, h * 0.5f});
    const float d = r * 2.0f;

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

    Gdiplus::GraphicsPath path;
    if (r <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
    } else {
        path.AddArc(x, y, d, d, 180.0f, 90.0f);
        path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
        path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
        path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
        path.CloseFigure();
    }

    Gdiplus::SolidBrush brush(toGdip(fill));
    g.FillPath(&brush, &path);

    if (borderWidth > 0.0f) {
        Gdiplus::Pen pen(toGdip(border), borderWidth);
        g.DrawPath(&pen, &path);
    }
}

inline void drawCheckmark(HDC hdc, const RECT& box, COLORREF color, float strokeWidth) noexcept
{
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::Pen pen(toGdip(color), strokeWidth);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    const float bx = static_cast<float>(box.left);
    const float by = static_cast<float>(box.top);
    const float bw = static_cast<float>(box.right - box.left);
    const float bh = static_cast<float>(box.bottom - box.top);

    Gdiplus::PointF pts[3] = {
        {bx + bw * 0.22f, by + bh * 0.52f},
        {bx + bw * 0.43f, by + bh * 0.74f},
        {bx + bw * 0.78f, by + bh * 0.28f},
    };
    g.DrawLines(&pen, pts, 3);
}

inline void drawSpinnerArc(
    HDC hdc,
    float cx,
    float cy,
    float radius,
    float startAngleDeg,
    float sweepDeg,
    COLORREF trackColor,
    COLORREF arcColor,
    float strokeWidth) noexcept
{
    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

    const float d = radius * 2.0f;
    const float x = cx - radius;
    const float y = cy - radius;

    Gdiplus::Pen trackPen(toGdip(trackColor), strokeWidth);
    g.DrawEllipse(&trackPen, x, y, d, d);

    Gdiplus::Pen arcPen(toGdip(arcColor), strokeWidth);
    arcPen.SetStartCap(Gdiplus::LineCapRound);
    arcPen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&arcPen, x, y, d, d, startAngleDeg, sweepDeg);
}

inline HICON loadEmbeddedAppIcon(HINSTANCE hInst, int size) noexcept
{
    return static_cast<HICON>(LoadImageW(
        hInst,
        MAKEINTRESOURCEW(kAppIconResourceId),
        IMAGE_ICON,
        size,
        size,
        LR_DEFAULTCOLOR));
}

} // namespace omg::theme
