#pragma once

#include <windows.h>

#include <functional>
#include <string>

namespace omg {

// Bidirectional Win32 clipboard bridge with echo suppression.
class ClipboardBridge {
public:
    using LocalChangeHandler = std::function<void(const std::string& utf8Text)>;

    ClipboardBridge() = default;
    ~ClipboardBridge();

    void attach(HWND hwnd, LocalChangeHandler onLocalChange);
    void detach();
    void setEnabled(bool enabled) noexcept { enabled_ = enabled; }

    // Called by MainWindow upon receiving WM_CLIPBOARDUPDATE
    void onClipboardUpdate();

    // Applies text received from the remote host into the local Windows clipboard
    void applyRemoteText(const std::string& utf8Text);

private:
    HWND hwnd_ = nullptr;
    bool enabled_ = true;
    LocalChangeHandler onLocalChange_;
    DWORD lastSeqNum_ = 0;
    std::string lastAppliedFromRemote_;
};

} // namespace omg
