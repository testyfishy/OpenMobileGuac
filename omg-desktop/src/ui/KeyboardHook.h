#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>

namespace omg {

// Optional low-level keyboard capture (WH_KEYBOARD_LL) active ONLY when enabled and our
// session window has focus. Lets Alt+Tab, Win+..., Ctrl+W, Ctrl+T reach the remote machine.
// Pressing Ctrl+Alt+Pause or Ctrl+Alt+ScrollLock immediately releases capture as an escape hatch.
class KeyboardHook {
public:
    using KeyHandler = std::function<void(uint32_t keysym, bool pressed)>;
    using EscapeHandler = std::function<void()>;

    KeyboardHook() = default;
    ~KeyboardHook();

    void install(HWND targetWindow, KeyHandler onKey, EscapeHandler onEscape);
    void uninstall();
    void setEnabled(bool enabled) noexcept { enabled_ = enabled; }
    bool isEnabled() const noexcept { return enabled_; }

private:
    static LRESULT CALLBACK lowLevelProc(int code, WPARAM wParam, LPARAM lParam);
    LRESULT handleEvent(WPARAM wParam, const KBDLLHOOKSTRUCT& kb);

    static KeyboardHook* instance_;

    HHOOK hook_ = nullptr;
    HWND targetHwnd_ = nullptr;
    bool enabled_ = false;
    KeyHandler onKey_;
    EscapeHandler onEscape_;
};

} // namespace omg
