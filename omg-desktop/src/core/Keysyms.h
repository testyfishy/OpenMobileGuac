#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdint>

namespace omg {

namespace keysym {
constexpr uint32_t BackSpace = 0xFF08;
constexpr uint32_t Tab = 0xFF09;
constexpr uint32_t Return = 0xFF0D;
constexpr uint32_t Pause = 0xFF13;
constexpr uint32_t ScrollLock = 0xFF14;
constexpr uint32_t Escape = 0xFF1B;
constexpr uint32_t Home = 0xFF50;
constexpr uint32_t Left = 0xFF51;
constexpr uint32_t Up = 0xFF52;
constexpr uint32_t Right = 0xFF53;
constexpr uint32_t Down = 0xFF54;
constexpr uint32_t PageUp = 0xFF55;
constexpr uint32_t PageDown = 0xFF56;
constexpr uint32_t End = 0xFF57;
constexpr uint32_t Print = 0xFF61;
constexpr uint32_t Insert = 0xFF63;
constexpr uint32_t Menu = 0xFF67;
constexpr uint32_t NumLock = 0xFF7F;
constexpr uint32_t KpEnter = 0xFF8D;
constexpr uint32_t KpMultiply = 0xFFAA;
constexpr uint32_t KpAdd = 0xFFAB;
constexpr uint32_t KpSubtract = 0xFFAD;
constexpr uint32_t KpDecimal = 0xFFAE;
constexpr uint32_t KpDivide = 0xFFAF;
constexpr uint32_t Kp0 = 0xFFB0;
constexpr uint32_t F1 = 0xFFBE;
constexpr uint32_t ShiftL = 0xFFE1;
constexpr uint32_t ShiftR = 0xFFE2;
constexpr uint32_t ControlL = 0xFFE3;
constexpr uint32_t ControlR = 0xFFE4;
constexpr uint32_t CapsLock = 0xFFE5;
constexpr uint32_t AltL = 0xFFE9;
constexpr uint32_t AltR = 0xFFEA;
constexpr uint32_t SuperL = 0xFFEB;
constexpr uint32_t SuperR = 0xFFEC;
constexpr uint32_t Delete = 0xFFFF;
} // namespace keysym

uint32_t unicodeToKeysym(uint32_t cp) noexcept;

#ifdef _WIN32
uint32_t winVkToKeysym(UINT vk, UINT scanCode, bool extended, bool shiftDown, bool capsLock) noexcept;
#endif

uint32_t macKeyCodeToKeysym(uint16_t keyCode, uint32_t unicodeChar, bool swapCmdCtrl) noexcept;

} // namespace omg
