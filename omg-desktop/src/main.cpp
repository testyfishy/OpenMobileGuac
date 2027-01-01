#include "ui/MainWindow.h"

#include <algorithm>
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>
#include <winsock2.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Gdiplus::GdiplusStartupInput gdipIn{};
    ULONG_PTR gdipToken = 0;
    Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr);

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    int exitCode = 1;
    {
        omg::MainWindow window;
        if (window.create(hInstance, nCmdShow)) {
            exitCode = window.runMessageLoop();
        }
    }

    WSACleanup();
    if (gdipToken != 0) {
        Gdiplus::GdiplusShutdown(gdipToken);
    }
    CoUninitialize();
    return exitCode;
}
