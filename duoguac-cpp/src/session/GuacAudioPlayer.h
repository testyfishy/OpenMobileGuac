#pragma once

#include "session/RawAudioFormat.h"

#include <QAudio>
#include <QAudioSink>
#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class QIODevice;

namespace duoguac {

/**
 * Real-time raw PCM audio playback for Guacamole "audio" streams
 * ("audio/L16;rate=...,channels=..." and "audio/L8;rate=...,channels=...").
 *
 * Uses a strictly frame-aligned (`channels * bytesPerSample`) circular ring
 * buffer with adaptive jitter pre-roll target `clamp(2*jitter + 20ms, 30ms, 180ms)`
 * and underrun recovery so odd `bytesFree()` sink reads can never misalign
 * multi-byte stereo PCM frames.
 */
class GuacAudioPlayer : public QObject {
    Q_OBJECT

public:
    using BytesFreeProvider = std::function<qint64()>;
    using SinkWriter = std::function<qint64(const char* data, qint64 maxBytes)>;

    explicit GuacAudioPlayer(const QString& mimetype, QObject* parent = nullptr);
    ~GuacAudioPlayer() override;

    [[nodiscard]] bool isSupported() const noexcept { return format_.has_value(); }
    [[nodiscard]] bool hasAudioDevice() const noexcept
    {
        return (sink_ != nullptr && ioDevice_ != nullptr) || (testBytesFree_ && testWriter_);
    }
    [[nodiscard]] std::optional<RawAudioFormat> format() const noexcept { return format_; }
    [[nodiscard]] int frameSize() const noexcept { return frameSize_; }
    [[nodiscard]] double targetJitterBufferMs() const noexcept { return targetBufferMs_; }
    [[nodiscard]] qsizetype bufferedBytes() const noexcept { return ringSize_; }
    [[nodiscard]] int underrunCount() const noexcept { return underrunCount_; }

    void setMuted(bool muted);
    [[nodiscard]] bool isMuted() const noexcept { return muted_; }
    void setNetworkJitterMs(double jitterMs) noexcept;

    /** Injectable test sink hook for deterministic alignment/jitter unit tests. */
    void setTestSink(BytesFreeProvider bytesFree, SinkWriter writer);

    void writePcm(const QByteArray& rawBytes);
    void drainToSink(bool forceFlush = false);
    void sync();

    [[nodiscard]] static bool isSupportedMimetype(const QString& mimetype);
    [[nodiscard]] static QStringList supportedBaseMimetypes();

private:
    void initRingBuffer();
    void appendAlignedToRing(const char* data, qsizetype alignedLen);
    [[nodiscard]] qint64 querySinkBytesFree() const;
    [[nodiscard]] qint64 writeToActiveSink(const char* data, qint64 alignedLen);

    std::optional<RawAudioFormat> format_;
    int frameSize_ = 0;
    std::unique_ptr<QAudioSink> sink_;
    QIODevice* ioDevice_ = nullptr;
    BytesFreeProvider testBytesFree_;
    SinkWriter testWriter_;

    QByteArray ring_;
    qsizetype ringHead_ = 0;
    qsizetype ringSize_ = 0;
    QByteArray partialFrameRemainder_;

    double targetBufferMs_ = 40.0;
    qsizetype targetPreRollBytes_ = 0;
    bool preRollSatisfied_ = false;
    int underrunCount_ = 0;
    bool muted_ = false;
};

} // namespace duoguac
