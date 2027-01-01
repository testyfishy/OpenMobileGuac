#include "ui/ClipboardBridge.h"

#include "core/Utf8.h"

#include <cstring>

namespace omg {

namespace {
constexpr size_t kMaxClipboardBytes = 512u * 1024u;
}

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

    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        lastSeqNum_ = seq;
        return;
    }
    if (!OpenClipboard(hwnd_)) {
        return; // Leave lastSeqNum_ unchanged so next notification retries
    }
    lastSeqNum_ = seq;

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

    if (!OpenClipboard(hwnd_)) {
        GlobalFree(hMem);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
    } else {
        lastAppliedFromRemote_ = capped;
    }
    CloseClipboard();
    lastSeqNum_ = GetClipboardSequenceNumber();
}

} // namespace omg
