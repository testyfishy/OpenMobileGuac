#include "ui/MainWindow.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <winsock2.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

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
    CoUninitialize();
    return exitCode;
}
