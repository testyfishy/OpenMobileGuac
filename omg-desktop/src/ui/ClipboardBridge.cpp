#include "ui/ClipboardBridge.h"

#include "core/Utf8.h"

#include <cstring>

namespace omg {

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
    lastSeqNum_ = seq;

    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return;
    if (!OpenClipboard(hwnd_)) return;

    std::string text;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(hData))) {
            text = toUtf8(wptr);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();

    if (text.empty() || text == lastAppliedFromRemote_) {
        return;
    }
    lastAppliedFromRemote_.clear();
    onLocalChange_(text);
}

void ClipboardBridge::applyRemoteText(const std::string& utf8Text)
{
    if (!enabled_ || !hwnd_) return;
    const std::wstring wide = toWide(utf8Text);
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

    if (!OpenClipboard(hwnd_)) {
        GlobalFree(hMem);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
    } else {
        lastAppliedFromRemote_ = utf8Text;
    }
    CloseClipboard();
    lastSeqNum_ = GetClipboardSequenceNumber();
}

} // namespace omg
