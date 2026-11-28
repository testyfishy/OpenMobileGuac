#pragma once

#include <QString>
#include <QVector>

#include <cstdint>

namespace duoguac {

namespace keysym {

inline constexpr uint32_t BackSpace = 0xFF08;
inline constexpr uint32_t Tab = 0xFF09;
inline constexpr uint32_t Return = 0xFF0D;
inline constexpr uint32_t Pause = 0xFF13;
inline constexpr uint32_t ScrollLock = 0xFF14;
inline constexpr uint32_t SysReq = 0xFF15;
inline constexpr uint32_t Escape = 0xFF1B;

inline constexpr uint32_t Home = 0xFF50;
inline constexpr uint32_t Left = 0xFF51;
inline constexpr uint32_t Up = 0xFF52;
inline constexpr uint32_t Right = 0xFF53;
inline constexpr uint32_t Down = 0xFF54;
inline constexpr uint32_t PageUp = 0xFF55;
inline constexpr uint32_t PageDown = 0xFF56;
inline constexpr uint32_t End = 0xFF57;
inline constexpr uint32_t Print = 0xFF61;
inline constexpr uint32_t Insert = 0xFF63;
inline constexpr uint32_t Menu = 0xFF67;
inline constexpr uint32_t NumLock = 0xFF7F;

inline constexpr uint32_t F1 = 0xFFBE;
inline constexpr uint32_t F12 = 0xFFC9;
inline constexpr uint32_t F24 = 0xFFD5;

inline constexpr uint32_t ShiftL = 0xFFE1;
inline constexpr uint32_t ShiftR = 0xFFE2;
inline constexpr uint32_t ControlL = 0xFFE3;
inline constexpr uint32_t ControlR = 0xFFE4;
inline constexpr uint32_t CapsLock = 0xFFE5;
inline constexpr uint32_t MetaL = 0xFFE7;
inline constexpr uint32_t MetaR = 0xFFE8;
inline constexpr uint32_t AltL = 0xFFE9;
inline constexpr uint32_t AltR = 0xFFEA;
inline constexpr uint32_t SuperL = 0xFFEB;
inline constexpr uint32_t SuperR = 0xFFEC;
inline constexpr uint32_t IsoLevel3Shift = 0xFE03;
inline constexpr uint32_t Delete = 0xFFFF;

} // namespace keysym

struct KeyEvent {
    bool pressed = false;
    uint32_t keysym = 0;

    bool operator==(const KeyEvent& other) const = default;
};

/** Maps a Unicode codepoint to an X11 keysym, or 0 for unsupported control characters. */
[[nodiscard]] uint32_t unicodeToKeysym(char32_t cp);

/** Maps a Qt::Key (and optional text) to an X11 keysym, or 0 if unmapped. */
[[nodiscard]] uint32_t qtKeyToKeysym(int qtKey, const QString& text = {});

/** Returns the US-layout shifted character for ASCII letters, digits, and punctuation. */
[[nodiscard]] char32_t shiftUsChar(char32_t ch);

/** Returns true for US-layout shifted characters (uppercase A-Z and shifted symbols). */
[[nodiscard]] bool isShiftedUsChar(char32_t ch);

/**
 * Builds a complete press+release chord following guacd's RDP Shift-state rules
 * (docs/protocol-notes.md §5.1).
 *
 * Modifiers are pressed in order Ctrl, Alt, Super, Shift, followed by the key
 * press/release, and modifiers are released in reverse order.
 */
[[nodiscard]] QVector<KeyEvent> buildChordEvents(
    bool ctrl,
    bool alt,
    bool shift,
    bool super,
    uint32_t baseKeysym,
    char32_t printableChar = 0);

/** Converts plain Unicode text into press/release KeyEvents (collapsing CRLF). */
[[nodiscard]] QVector<KeyEvent> buildTextEvents(const QString& text);

} // namespace duoguac
