#include "session/GuacAudioPlayer.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QIODevice>
#include <QMediaDevices>

#include <algorithm>

namespace duoguac {

namespace {

constexpr qint64 kMaxAudioLatencyUs = 300000; // 300 ms cap matching AudioPlayer.js

} // namespace

GuacAudioPlayer::GuacAudioPlayer(const QString& mimetype, QObject* parent)
    : QObject(parent)
    , format_(parseRawAudioMimetype(mimetype))
{
    if (!format_.has_value()) {
        return;
    }

    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    if (device.isNull()) {
        return;
    }

    QAudioFormat qtFormat;
    qtFormat.setSampleRate(format_->rate);
    qtFormat.setChannelCount(format_->channels);
    qtFormat.setSampleFormat(
        format_->bytesPerSample == 1 ? QAudioFormat::UInt8 : QAudioFormat::Int16);

    if (!device.isFormatSupported(qtFormat)) {
        return;
    }

    sink_ = std::make_unique<QAudioSink>(device, qtFormat);
    const qint64 bufSize = qtFormat.bytesForDuration(kMaxAudioLatencyUs);
    if (bufSize > 0) {
        sink_->setBufferSize(static_cast<qsizetype>(bufSize));
    }
    ioDevice_ = sink_->start();
}

GuacAudioPlayer::~GuacAudioPlayer()
{
    if (sink_) {
        sink_->stop();
        sink_.reset();
    }
    ioDevice_ = nullptr;
}

void GuacAudioPlayer::setMuted(bool muted)
{
    muted_ = muted;
}

void GuacAudioPlayer::writePcm(const QByteArray& rawBytes)
{
    if (muted_ || !format_.has_value() || !sink_ || !ioDevice_ || rawBytes.isEmpty()) {
        return;
    }

    const QByteArray payload =
        (format_->bytesPerSample == 1) ? convertSignedL8ToUnsignedU8(rawBytes) : rawBytes;

    const qint64 freeBytes = sink_->bytesFree();
    if (freeBytes <= 0) {
        return;
    }

    const qint64 toWrite = std::min<qint64>(payload.size(), freeBytes);
    if (toWrite > 0) {
        ioDevice_->write(payload.constData(), toWrite);
    }
}

void GuacAudioPlayer::sync()
{
    // Buffer size is bounded at creation (~300 ms), and excess packets are
    // dropped on writePcm when the sink buffer is full.
}

bool GuacAudioPlayer::isSupportedMimetype(const QString& mimetype)
{
    return parseRawAudioMimetype(mimetype).has_value();
}

QStringList GuacAudioPlayer::supportedBaseMimetypes()
{
    return {
        QStringLiteral("audio/L16"),
        QStringLiteral("audio/L8"),
    };
}

} // namespace duoguac
