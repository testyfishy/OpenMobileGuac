#include "core/GuacKeysyms.h"

#include <QtCore/qnamespace.h>

#include <algorithm>

namespace duoguac {

namespace {

struct ShiftPair {
    char32_t unshifted;
    char32_t shifted;
};

constexpr ShiftPair kUsShiftPairs[] = {
    {U'`', U'~'},
    {U'1', U'!'},
    {U'2', U'@'},
    {U'3', U'#'},
    {U'4', U'$'},
    {U'5', U'%'},
    {U'6', U'^'},
    {U'7', U'&'},
    {U'8', U'*'},
    {U'9', U'('},
    {U'0', U')'},
    {U'-', U'_'},
    {U'=', U'+'},
    {U'[', U'{'},
    {U']', U'}'},
    {U'\\', U'|'},
    {U';', U':'},
    {U'\'', U'"'},
    {U',', U'<'},
    {U'.', U'>'},
    {U'/', U'?'},
};

constexpr bool isAsciiUpper(char32_t ch) noexcept
{
    return ch >= U'A' && ch <= U'Z';
}

constexpr bool isAsciiLower(char32_t ch) noexcept
{
    return ch >= U'a' && ch <= U'z';
}

constexpr bool isAsciiLetter(char32_t ch) noexcept
{
    return isAsciiUpper(ch) || isAsciiLower(ch);
}

bool isShiftedUsSymbol(char32_t ch) noexcept
{
    for (const auto& pair : kUsShiftPairs) {
        if (pair.shifted == ch) {
            return true;
        }
    }
    return false;
}

} // namespace

uint32_t unicodeToKeysym(char32_t cp)
{
    if (cp > 0x10FFFFu) {
        return 0;
    }

    switch (cp) {
    case 0x08:
        return keysym::BackSpace;
    case 0x09:
        return keysym::Tab;
    case 0x0A:
    case 0x0D:
        return keysym::Return;
    case 0x1B:
        return keysym::Escape;
    case 0x7F:
        return keysym::Delete;
    default:
        break;
    }

    if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) {
        return 0;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return 0;
    }
    if (cp <= 0xFFu) {
        return static_cast<uint32_t>(cp);
    }
    return 0x01000000u | static_cast<uint32_t>(cp);
}

uint32_t qtKeyToKeysym(int qtKey, const QString& text)
{
    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F24) {
        return keysym::F1 + static_cast<uint32_t>(qtKey - Qt::Key_F1);
    }

    switch (qtKey) {
    case Qt::Key_Escape:
        return keysym::Escape;
    case Qt::Key_Tab:
    case Qt::Key_Backtab:
        return keysym::Tab;
    case Qt::Key_Backspace:
        return keysym::BackSpace;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        return keysym::Return;
    case Qt::Key_Insert:
        return keysym::Insert;
    case Qt::Key_Delete:
        return keysym::Delete;
    case Qt::Key_Pause:
        return keysym::Pause;
    case Qt::Key_Print:
        return keysym::Print;
    case Qt::Key_SysReq:
        return keysym::SysReq;
    case Qt::Key_Home:
        return keysym::Home;
    case Qt::Key_End:
        return keysym::End;
    case Qt::Key_Left:
        return keysym::Left;
    case Qt::Key_Up:
        return keysym::Up;
    case Qt::Key_Right:
        return keysym::Right;
    case Qt::Key_Down:
        return keysym::Down;
    case Qt::Key_PageUp:
        return keysym::PageUp;
    case Qt::Key_PageDown:
        return keysym::PageDown;
    case Qt::Key_Shift:
        return keysym::ShiftL;
    case Qt::Key_Control:
        return keysym::ControlL;
    case Qt::Key_Meta:
        return keysym::SuperL;
    case Qt::Key_Alt:
        return keysym::AltL;
    case Qt::Key_AltGr:
        return keysym::IsoLevel3Shift;
    case Qt::Key_CapsLock:
        return keysym::CapsLock;
    case Qt::Key_NumLock:
        return keysym::NumLock;
    case Qt::Key_ScrollLock:
        return keysym::ScrollLock;
    case Qt::Key_Menu:
        return keysym::Menu;
    case Qt::Key_Space:
        return 0x20u;
    default:
        break;
    }

    if (!text.isEmpty()) {
        const QList<uint> ucs4 = text.toUcs4();
        if (!ucs4.isEmpty()) {
            const uint32_t mapped = unicodeToKeysym(static_cast<char32_t>(ucs4.constFirst()));
            if (mapped != 0) {
                return mapped;
            }
        }
    }

    if (qtKey >= 0x20 && qtKey <= 0xFF) {
        return static_cast<uint32_t>(qtKey);
    }
    return 0;
}

char32_t shiftUsChar(char32_t ch)
{
    if (isAsciiLower(ch)) {
        return ch - (U'a' - U'A');
    }
    for (const auto& pair : kUsShiftPairs) {
        if (pair.unshifted == ch) {
            return pair.shifted;
        }
    }
    return ch;
}

bool isShiftedUsChar(char32_t ch)
{
    return isAsciiUpper(ch) || isShiftedUsSymbol(ch);
}

QVector<KeyEvent> buildChordEvents(
    bool ctrl,
    bool alt,
    bool shift,
    bool super,
    uint32_t baseKeysym,
    char32_t printableChar)
{
    bool effectiveShift = shift;
    uint32_t targetKeysym = baseKeysym;

    if (printableChar != 0) {
        char32_t effectiveChar = printableChar;
        if (isAsciiLetter(printableChar)) {
            effectiveChar = effectiveShift
                ? static_cast<char32_t>(printableChar & ~0x20u)
                : static_cast<char32_t>(printableChar | 0x20u);
        } else if (isShiftedUsSymbol(printableChar)) {
            effectiveShift = true;
            effectiveChar = printableChar;
        } else if (effectiveShift) {
            effectiveChar = shiftUsChar(printableChar);
        }

        const uint32_t mapped = unicodeToKeysym(effectiveChar);
        if (mapped != 0) {
            targetKeysym = mapped;
        }
    }

    QVector<uint32_t> modifiers;
    if (ctrl) {
        modifiers.append(keysym::ControlL);
    }
    if (alt) {
        modifiers.append(keysym::AltL);
    }
    if (super) {
        modifiers.append(keysym::SuperL);
    }
    if (effectiveShift) {
        modifiers.append(keysym::ShiftL);
    }

    QVector<KeyEvent> events;
    events.reserve(modifiers.size() * 2 + 2);

    QVector<uint32_t> pressed;
    pressed.reserve(modifiers.size() + 1);

    for (uint32_t mod : modifiers) {
        if (!pressed.contains(mod)) {
            events.append({true, mod});
            pressed.append(mod);
        }
    }

    if (targetKeysym != 0 && !pressed.contains(targetKeysym)) {
        events.append({true, targetKeysym});
        pressed.append(targetKeysym);
    }

    for (qsizetype i = pressed.size() - 1; i >= 0; --i) {
        events.append({false, pressed[i]});
    }

    return events;
}

QVector<KeyEvent> buildTextEvents(const QString& text)
{
    const QList<uint> ucs4 = text.toUcs4();
    QVector<KeyEvent> events;
    events.reserve(ucs4.size() * 2);

    for (qsizetype i = 0; i < ucs4.size(); ++i) {
        char32_t cp = static_cast<char32_t>(ucs4[i]);
        if (cp == U'\r' && (i + 1) < ucs4.size() && static_cast<char32_t>(ucs4[i + 1]) == U'\n') {
            cp = U'\n';
            ++i;
        }
        const uint32_t ks = unicodeToKeysym(cp);
        if (ks == 0) {
            continue;
        }
        events.append({true, ks});
        events.append({false, ks});
    }

    return events;
}

} // namespace duoguac
