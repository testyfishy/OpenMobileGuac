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
    // Harden DLL search path and process mitigations BEFORE loading COM, GDI+, Common Controls, or WinSock.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetDllDirectoryW(L"");

    {
        PROCESS_MITIGATION_DEP_POLICY dep{};
        dep.Enable = 1;
        dep.Permanent = 1;
        SetProcessMitigationPolicy(ProcessDEPPolicy, &dep, sizeof(dep));

        PROCESS_MITIGATION_ASLR_POLICY aslr{};
        aslr.EnableBottomUpRandomization = 1;
        aslr.EnableHighEntropy = 1;
        SetProcessMitigationPolicy(ProcessASLRPolicy, &aslr, sizeof(aslr));

        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strictHandle{};
        strictHandle.RaiseExceptionOnInvalidHandleReference = 1;
        strictHandle.HandleExceptionsPermanentlyEnabled = 1;
        SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy, &strictHandle, sizeof(strictHandle));

        PROCESS_MITIGATION_IMAGE_LOAD_POLICY imgLoad{};
        imgLoad.NoRemoteImages = 1;
        imgLoad.PreferSystem32Images = 1;
        SetProcessMitigationPolicy(ProcessImageLoadPolicy, &imgLoad, sizeof(imgLoad));

        PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY extPt{};
        extPt.DisableExtensionPoints = 1;
        SetProcessMitigationPolicy(ProcessExtensionPointDisablePolicy, &extPt, sizeof(extPt));
    }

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
