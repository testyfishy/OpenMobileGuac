#pragma once

#include <QChar>
#include <QLatin1Char>
#include <QString>
#include <QStringList>
#include <QStringView>

namespace duoguac {

struct GuacInstruction {
    QString opcode;
    QStringList args;

    bool operator==(const GuacInstruction& other) const = default;
};

/**
 * Counts Unicode codepoints in a UTF-16 QStringView, matching Guacamole's
 * wire framing (a valid high+low surrogate pair counts as 1 codepoint).
 */
inline qsizetype unicodeCodePointCount(QStringView s)
{
    qsizetype count = 0;
    const qsizetype n = s.size();
    for (qsizetype i = 0; i < n; ++i) {
        const char16_t u = s[i].unicode();
        if (u >= 0xD800 && u <= 0xDBFF && (i + 1) < n) {
            const char16_t low = s[i + 1].unicode();
            if (low >= 0xDC00 && low <= 0xDFFF) {
                ++i;
            }
        }
        ++count;
    }
    return count;
}

/** Formats one length-prefixed Guacamole instruction element: "<codepoints>.<value>". */
inline QString formatElement(QStringView s)
{
    const QString len = QString::number(unicodeCodePointCount(s));
    QString out;
    out.reserve(len.size() + 1 + s.size());
    out.append(len);
    out.append(QLatin1Char('.'));
    out.append(s);
    return out;
}

/** Serializes an opcode and arguments into "<len>.<opcode>,<len>.<arg>,...;". */
inline QString serializeInstruction(QStringView opcode, const QStringList& args = {})
{
    QString out = formatElement(opcode);
    for (const QString& arg : args) {
        out.append(QLatin1Char(','));
        out.append(formatElement(arg));
    }
    out.append(QLatin1Char(';'));
    return out;
}

} // namespace duoguac
