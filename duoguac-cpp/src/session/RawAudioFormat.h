#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>

namespace duoguac {

struct RawAudioFormat {
    int bytesPerSample = 2; // 1 for audio/L8, 2 for audio/L16
    int channels = 1;
    int rate = 44100;

    bool operator==(const RawAudioFormat& other) const = default;
};

/**
 * Parses Guacamole raw PCM mimetypes ("audio/L8;..." and "audio/L16;..."),
 * matching Guacamole.RawAudioFormat.parse in guacamole-common-js 1.6.0.
 */
[[nodiscard]] inline std::optional<RawAudioFormat> parseRawAudioMimetype(const QString& mimetype)
{
    RawAudioFormat fmt;
    QString paramsPart;

    if (mimetype.startsWith(QLatin1String("audio/L8;"))) {
        fmt.bytesPerSample = 1;
        paramsPart = mimetype.mid(9);
    } else if (mimetype.startsWith(QLatin1String("audio/L16;"))) {
        fmt.bytesPerSample = 2;
        paramsPart = mimetype.mid(10);
    } else {
        return std::nullopt;
    }

    int rate = 0;
    const QStringList params = paramsPart.split(QLatin1Char(','));
    for (const QString& param : params) {
        const qsizetype eq = param.indexOf(QLatin1Char('='));
        if (eq <= 0) {
            return std::nullopt;
        }
        const QString name = param.left(eq).trimmed();
        const QString value = param.mid(eq + 1).trimmed();

        bool ok = false;
        const int parsed = value.toInt(&ok);
        if (!ok || parsed <= 0) {
            return std::nullopt;
        }

        if (name == QLatin1String("channels")) {
            fmt.channels = parsed;
        } else if (name == QLatin1String("rate")) {
            rate = parsed;
        } else {
            return std::nullopt;
        }
    }

    if (rate <= 0) {
        return std::nullopt;
    }

    fmt.rate = rate;
    return fmt;
}

/**
 * Converts Guacamole's signed 8-bit PCM (audio/L8, int8_t) into unsigned 8-bit PCM
 * (QAudioFormat::UInt8) by adding 128 to each sample.
 */
[[nodiscard]] inline QByteArray convertSignedL8ToUnsignedU8(const QByteArray& signedPcm)
{
    QByteArray out;
    out.resize(signedPcm.size());
    for (qsizetype i = 0; i < signedPcm.size(); ++i) {
        const auto s = static_cast<int8_t>(signedPcm.at(i));
        out[i] = static_cast<char>(static_cast<uint8_t>(static_cast<int>(s) + 128));
    }
    return out;
}

} // namespace duoguac
