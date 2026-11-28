#pragma once

#include "session/RawAudioFormat.h"

#include <QAudioSink>
#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>

#include <memory>

class QIODevice;

namespace duoguac {

/**
 * Real-time raw PCM audio playback for Guacamole "audio" streams
 * ("audio/L16;rate=...,channels=..." and "audio/L8;rate=...,channels=...").
 *
 * Degrades cleanly to a silent no-op if no audio output device exists
 * (such as headless CI runners).
 */
class GuacAudioPlayer : public QObject {
    Q_OBJECT

public:
    explicit GuacAudioPlayer(const QString& mimetype, QObject* parent = nullptr);
    ~GuacAudioPlayer() override;

    [[nodiscard]] bool isSupported() const noexcept { return format_.has_value(); }
    [[nodiscard]] bool hasAudioDevice() const noexcept { return sink_ != nullptr && ioDevice_ != nullptr; }
    [[nodiscard]] std::optional<RawAudioFormat> format() const noexcept { return format_; }

    void setMuted(bool muted);
    [[nodiscard]] bool isMuted() const noexcept { return muted_; }

    void writePcm(const QByteArray& rawBytes);
    void sync();

    [[nodiscard]] static bool isSupportedMimetype(const QString& mimetype);
    [[nodiscard]] static QStringList supportedBaseMimetypes();

private:
    std::optional<RawAudioFormat> format_;
    std::unique_ptr<QAudioSink> sink_;
    QIODevice* ioDevice_ = nullptr;
    bool muted_ = false;
};

} // namespace duoguac
