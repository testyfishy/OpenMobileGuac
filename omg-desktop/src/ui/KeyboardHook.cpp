#include "ui/KeyboardHook.h"

#include "core/Keysyms.h"

namespace omg {

KeyboardHook* KeyboardHook::instance_ = nullptr;

KeyboardHook::~KeyboardHook()
{
    uninstall();
}

void KeyboardHook::install(HWND targetWindow, KeyHandler onKey, EscapeHandler onEscape)
{
    uninstall();
    targetHwnd_ = targetWindow;
    onKey_ = std::move(onKey);
    onEscape_ = std::move(onEscape);
    instance_ = this;
    hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &KeyboardHook::lowLevelProc, GetModuleHandleW(nullptr), 0);
}

void KeyboardHook::uninstall()
{
    enabled_ = false;
    if (hook_) {
        UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
    }
    if (instance_ == this) {
        instance_ = nullptr;
    }
    targetHwnd_ = nullptr;
}

LRESULT CALLBACK KeyboardHook::lowLevelProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && instance_ && lParam) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const LRESULT res = instance_->handleEvent(wParam, *kb);
        if (res != 0) {
            return res;
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT KeyboardHook::handleEvent(WPARAM wParam, const KBDLLHOOKSTRUCT& kb)
{
    if (!enabled_ || !targetHwnd_ || GetForegroundWindow() != targetHwnd_) {
        return 0;
    }

    const bool pressed = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
    const bool released = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
    if (!pressed && !released) {
        return 0;
    }

    const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool capsLock = (GetKeyState(VK_CAPITAL) & 0x0001) != 0;

    // Built-in escape hatch: Ctrl+Alt+Pause or Ctrl+Alt+ScrollLock releases keyboard capture
    if (pressed && ctrlDown && altDown && (kb.vkCode == VK_PAUSE || kb.vkCode == VK_SCROLL)) {
        enabled_ = false;
        if (onEscape_) onEscape_();
        return 1;
    }

    // Intercept OS-reserved keys when capture is active so they go straight to the remote PC
    const bool shouldIntercept =
        kb.vkCode == VK_LWIN || kb.vkCode == VK_RWIN || kb.vkCode == VK_APPS
        || (altDown && (kb.vkCode == VK_TAB || kb.vkCode == VK_ESCAPE || kb.vkCode == VK_SPACE || kb.vkCode == VK_F4))
        || (ctrlDown && kb.vkCode == VK_ESCAPE)
        || kb.vkCode == VK_SNAPSHOT;

    if (!shouldIntercept) {
        return 0; // Let normal WM_KEYDOWN/WM_KEYUP flow cleanly through the window proc
    }

    const bool extended = (kb.flags & LLKHF_EXTENDED) != 0;
    const uint32_t sym = winVkToKeysym(kb.vkCode, kb.scanCode, extended, shiftDown, capsLock);
    if (sym != 0 && onKey_) {
        onKey_(sym, pressed);
    }
    return 1; // Swallow locally so Surface Windows doesn't steal Alt+Tab / Win
}

} // namespace omg
