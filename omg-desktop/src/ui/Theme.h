#pragma once

#include <windows.h>
#include <dwmapi.h>

namespace omg::theme {

constexpr COLORREF kBgWindow = RGB(11, 14, 19);        // #0B0E13
constexpr COLORREF kBgPanel = RGB(20, 25, 34);         // #141922
constexpr COLORREF kBgSurface = RGB(28, 35, 48);       // #1C2330
constexpr COLORREF kBgHover = RGB(38, 48, 66);         // #263042
constexpr COLORREF kAccent = RGB(16, 185, 129);        // #10B981 OMG Emerald
constexpr COLORREF kAccentDim = RGB(12, 92, 68);       // #0C5C44
constexpr COLORREF kDanger = RGB(220, 38, 38);         // #DC2626
constexpr COLORREF kTextPrimary = RGB(241, 245, 249);  // #F1F5F9
constexpr COLORREF kTextMuted = RGB(148, 163, 184);    // #94A3B8
constexpr COLORREF kBorder = RGB(45, 55, 72);          // #2D3748

inline void applyDarkTitleBar(HWND hwnd) noexcept
{
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    BOOL enabled = TRUE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &enabled, sizeof(enabled));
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

} // namespace omg::theme
