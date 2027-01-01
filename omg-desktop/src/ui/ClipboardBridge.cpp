#include "ui/ClipboardBridge.h"

#include "core/Utf8.h"

#include <algorithm>
#include <cstring>

namespace omg {

namespace {

constexpr size_t kMaxClipboardBytes = 512u * 1024u;

bool isClipboardConcealed() noexcept
{
    static const UINT kExcludeMonitorFmt =
        RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    static const UINT kViewerIgnoreFmt =
        RegisterClipboardFormatW(L"Clipboard Viewer Ignore");

    if (kExcludeMonitorFmt != 0 && IsClipboardFormatAvailable(kExcludeMonitorFmt)) {
        return true;
    }
    if (kViewerIgnoreFmt != 0 && IsClipboardFormatAvailable(kViewerIgnoreFmt)) {
        return true;
    }
    return false;
}

void setClipboardDwordFormat(UINT format, DWORD value) noexcept
{
    if (format == 0) return;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (!hMem) return;
    void* dst = GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        return;
    }
    std::memcpy(dst, &value, sizeof(DWORD));
    GlobalUnlock(hMem);
    if (!SetClipboardData(format, hMem)) {
        GlobalFree(hMem);
    }
}

} // namespace

ClipboardBridge::~ClipboardBridge()
{
    detach();
}

void ClipboardBridge::attach(HWND hwnd, LocalChangeHandler onLocalChange)
{
    detach();
    hwnd_ = hwnd;
    onLocalChange_ = std::move(onLocalChange);
    if (hwnd_) {
        AddClipboardFormatListener(hwnd_);
        lastSeqNum_ = GetClipboardSequenceNumber();
    }
}

void ClipboardBridge::detach()
{
    if (hwnd_) {
        RemoveClipboardFormatListener(hwnd_);
        hwnd_ = nullptr;
    }
}

void ClipboardBridge::onClipboardUpdate()
{
    if (!enabled_ || !hwnd_ || !onLocalChange_) return;

    const DWORD seq = GetClipboardSequenceNumber();
    if (seq == lastSeqNum_) return;

    // Never transmit password-manager concealed clipboard entries to the remote host.
    if (isClipboardConcealed()) {
        lastSeqNum_ = seq;
        return;
    }

    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        lastSeqNum_ = seq;
        return;
    }
    if (!OpenClipboard(hwnd_)) {
        return; // Leave lastSeqNum_ unchanged so next notification retries
    }
    lastSeqNum_ = seq;

    // Re-check inside OpenClipboard to eliminate any TOCTOU race.
    if (isClipboardConcealed()) {
        CloseClipboard();
        return;
    }

    std::string text;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const size_t hBytes = GlobalSize(hData);
        if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(hData))) {
            const size_t maxChars = std::min(hBytes / sizeof(wchar_t), kMaxClipboardBytes);
            size_t len = 0;
            while (len < maxChars && wptr[len] != L'\0') ++len;
            text = toUtf8(std::wstring_view(wptr, len));
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();

    if (text.empty()) return;
    if (text == lastAppliedFromRemote_) {
        lastAppliedFromRemote_.clear();
        return;
    }
    lastAppliedFromRemote_.clear();
    onLocalChange_(text);
}

void ClipboardBridge::applyRemoteText(const std::string& utf8Text)
{
    if (!enabled_ || !hwnd_) return;
    const std::string capped = (utf8Text.size() > kMaxClipboardBytes)
        ? utf8Text.substr(0, kMaxClipboardBytes)
        : utf8Text;
    const std::wstring wide = toWide(capped);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) return;
    void* dst = GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        return;
    }
    std::memcpy(dst, wide.c_str(), bytes);
    GlobalUnlock(hMem);

    static const UINT kCanIncludeHistoryFmt =
        RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    static const UINT kCanUploadCloudFmt =
        RegisterClipboardFormatW(L"CanUploadToCloudClipboard");

    if (!OpenClipboard(hwnd_)) {
        GlobalFree(hMem);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
    } else {
        // Prevent Windows Clipboard History and Cloud Clipboard from storing remote text.
        setClipboardDwordFormat(kCanIncludeHistoryFmt, 0);
        setClipboardDwordFormat(kCanUploadCloudFmt, 0);
        lastAppliedFromRemote_ = capped;
    }
    CloseClipboard();
    lastSeqNum_ = GetClipboardSequenceNumber();
}

} // namespace omg
