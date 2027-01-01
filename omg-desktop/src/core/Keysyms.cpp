#include "core/Keysyms.h"

namespace omg {

uint32_t unicodeToKeysym(uint32_t cp) noexcept
{
    if (cp > 0x10FFFFu) return 0;
    switch (cp) {
    case 0x08: return keysym::BackSpace;
    case 0x09: return keysym::Tab;
    case 0x0A:
    case 0x0D: return keysym::Return;
    case 0x1B: return keysym::Escape;
    case 0x7F: return keysym::Delete;
    default: break;
    }
    if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) return 0;
    if (cp >= 0xD800u && cp <= 0xDFFFu) return 0;
    if (cp <= 0xFFu) return cp;
    return 0x01000000u | cp;
}

#ifdef _WIN32
uint32_t winVkToKeysym(UINT vk, UINT scanCode, bool extended, bool shiftDown, bool capsLock) noexcept
{
    if (vk >= VK_F1 && vk <= VK_F24) {
        return keysym::F1 + (vk - VK_F1);
    }

    switch (vk) {
    case VK_BACK: return keysym::BackSpace;
    case VK_TAB: return keysym::Tab;
    case VK_RETURN: return extended ? keysym::KpEnter : keysym::Return;
    case VK_PAUSE: return keysym::Pause;
    case VK_SCROLL: return keysym::ScrollLock;
    case VK_ESCAPE: return keysym::Escape;
    case VK_SPACE: return 0x20u;
    case VK_PRIOR: return keysym::PageUp;
    case VK_NEXT: return keysym::PageDown;
    case VK_END: return keysym::End;
    case VK_HOME: return keysym::Home;
    case VK_LEFT: return keysym::Left;
    case VK_UP: return keysym::Up;
    case VK_RIGHT: return keysym::Right;
    case VK_DOWN: return keysym::Down;
    case VK_SNAPSHOT: return keysym::Print;
    case VK_INSERT: return keysym::Insert;
    case VK_DELETE: return keysym::Delete;
    case VK_APPS: return keysym::Menu;
    case VK_NUMLOCK: return keysym::NumLock;
    case VK_CAPITAL: return keysym::CapsLock;
    case VK_LWIN: return keysym::SuperL;
    case VK_RWIN: return keysym::SuperR;
    case VK_SHIFT:
        return (MapVirtualKeyW(scanCode, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT)
            ? keysym::ShiftR
            : keysym::ShiftL;
    case VK_LSHIFT: return keysym::ShiftL;
    case VK_RSHIFT: return keysym::ShiftR;
    case VK_CONTROL: return extended ? keysym::ControlR : keysym::ControlL;
    case VK_LCONTROL: return keysym::ControlL;
    case VK_RCONTROL: return keysym::ControlR;
    case VK_MENU: return extended ? keysym::AltR : keysym::AltL;
    case VK_LMENU: return keysym::AltL;
    case VK_RMENU: return keysym::AltR;
    case VK_MULTIPLY: return keysym::KpMultiply;
    case VK_ADD: return keysym::KpAdd;
    case VK_SUBTRACT: return keysym::KpSubtract;
    case VK_DECIMAL: return keysym::KpDecimal;
    case VK_DIVIDE: return keysym::KpDivide;
    default: break;
    }

    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return keysym::Kp0 + (vk - VK_NUMPAD0);
    }

    if (vk >= 'A' && vk <= 'Z') {
        const bool upper = shiftDown ^ capsLock;
        return upper ? static_cast<uint32_t>(vk) : static_cast<uint32_t>(vk - 'A' + 'a');
    }

    BYTE kbState[256]{};
    if (shiftDown) kbState[VK_SHIFT] = 0x80;
    if (capsLock) kbState[VK_CAPITAL] = 0x01;
    wchar_t out[4]{};
    const int n = ToUnicode(vk, scanCode, kbState, out, 4, 0x4);
    if (n == 1 && out[0] >= 0x20) {
        return unicodeToKeysym(static_cast<uint32_t>(out[0]));
    }
    if (n == 2 && out[0] >= 0xD800 && out[0] <= 0xDBFF && out[1] >= 0xDC00 && out[1] <= 0xDFFF) {
        const uint32_t cp = 0x10000u
            + ((static_cast<uint32_t>(out[0] - 0xD800) << 10) | static_cast<uint32_t>(out[1] - 0xDC00));
        return unicodeToKeysym(cp);
    }

    if (vk >= '0' && vk <= '9') {
        return static_cast<uint32_t>(vk);
    }
    return 0;
}
#endif

uint32_t macKeyCodeToKeysym(uint16_t keyCode, uint32_t unicodeChar, bool swapCmdCtrl) noexcept
{
    // macOS Carbon virtual keycodes (HIToolbox/Events.h)
    switch (keyCode) {
    case 0x24: return keysym::Return;
    case 0x4C: return keysym::KpEnter;
    case 0x30: return keysym::Tab;
    case 0x31: return 0x20u;
    case 0x33: return keysym::BackSpace;
    case 0x35: return keysym::Escape;
    case 0x75: return keysym::Delete;
    case 0x72: return keysym::Insert;
    case 0x73: return keysym::Home;
    case 0x77: return keysym::End;
    case 0x74: return keysym::PageUp;
    case 0x79: return keysym::PageDown;
    case 0x7B: return keysym::Left;
    case 0x7C: return keysym::Right;
    case 0x7D: return keysym::Down;
    case 0x7E: return keysym::Up;
    case 0x38: return keysym::ShiftL;
    case 0x3C: return keysym::ShiftR;
    case 0x3A: return keysym::AltL;
    case 0x3D: return keysym::AltR;
    case 0x39: return keysym::CapsLock;
    case 0x37: return swapCmdCtrl ? keysym::ControlL : keysym::SuperL; // Command Left
    case 0x36: return swapCmdCtrl ? keysym::ControlR : keysym::SuperR; // Command Right
    case 0x3B: return swapCmdCtrl ? keysym::SuperL : keysym::ControlL; // Control Left
    case 0x3E: return swapCmdCtrl ? keysym::SuperR : keysym::ControlR; // Control Right
    case 0x7A: return keysym::F1;
    case 0x78: return keysym::F1 + 1;
    case 0x63: return keysym::F1 + 2;
    case 0x76: return keysym::F1 + 3;
    case 0x60: return keysym::F1 + 4;
    case 0x61: return keysym::F1 + 5;
    case 0x62: return keysym::F1 + 6;
    case 0x64: return keysym::F1 + 7;
    case 0x65: return keysym::F1 + 8;
    case 0x6D: return keysym::F1 + 9;
    case 0x67: return keysym::F1 + 10;
    case 0x6F: return keysym::F1 + 11;
    default: break;
    }

    if (unicodeChar != 0) {
        return unicodeToKeysym(unicodeChar);
    }
    return 0;
}

} // namespace omg
