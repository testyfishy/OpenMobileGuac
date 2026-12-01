#include "session/GuacAudioPlayer.h"

#include <QAudioDevice>
#include <QAudioFormat>
#include <QIODevice>
#include <QMediaDevices>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace duoguac {

namespace {

constexpr qint64 kMaxAudioLatencyUs = 300000; // 300 ms cap matching AudioPlayer.js
constexpr double kMinJitterBufferMs = 30.0;
constexpr double kMaxJitterBufferMs = 180.0;

qsizetype alignDownFrame(qsizetype bytes, int frameSize) noexcept
{
    if (frameSize <= 1 || bytes <= 0) {
        return std::max<qsizetype>(0, bytes);
    }
    return (bytes / frameSize) * frameSize;
}

} // namespace

GuacAudioPlayer::GuacAudioPlayer(const QString& mimetype, QObject* parent)
    : QObject(parent)
    , format_(parseRawAudioMimetype(mimetype))
{
    if (!format_.has_value()) {
        return;
    }

    frameSize_ = std::max(1, format_->channels * format_->bytesPerSample);
    initRingBuffer();
    setNetworkJitterMs(10.0);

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
        sink_->setBufferSize(alignDownFrame(static_cast<qsizetype>(bufSize), frameSize_));
    }
    connect(sink_.get(), &QAudioSink::stateChanged, this, [this](QAudio::State st) {
        if (st == QAudio::IdleState && ringSize_ == 0) {
            ++underrunCount_;
            preRollSatisfied_ = false;
        }
    });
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

void GuacAudioPlayer::initRingBuffer()
{
    if (!format_.has_value() || frameSize_ <= 0) {
        return;
    }
    const qint64 bytesPerSec = static_cast<qint64>(format_->rate) * frameSize_;
    const qsizetype maxBytes = std::max<qsizetype>(
        frameSize_ * 64,
        alignDownFrame(static_cast<qsizetype>((bytesPerSec * kMaxAudioLatencyUs) / 1000000), frameSize_));
    ring_.resize(maxBytes);
    ringHead_ = 0;
    ringSize_ = 0;
    partialFrameRemainder_.clear();
}

void GuacAudioPlayer::setNetworkJitterMs(double jitterMs) noexcept
{
    targetBufferMs_ = std::clamp(2.0 * std::max(0.0, jitterMs) + 20.0, kMinJitterBufferMs, kMaxJitterBufferMs);
    if (!format_.has_value() || frameSize_ <= 0) {
        targetPreRollBytes_ = 0;
        return;
    }
    const double bytesPerMs = static_cast<double>(format_->rate * frameSize_) / 1000.0;
    const qsizetype rawTarget = static_cast<qsizetype>(std::floor(bytesPerMs * targetBufferMs_));
    const qsizetype cap = std::max<qsizetype>(frameSize_, ring_.size() - frameSize_);
    targetPreRollBytes_ = std::clamp(alignDownFrame(rawTarget, frameSize_), static_cast<qsizetype>(frameSize_), cap);
}

void GuacAudioPlayer::setTestSink(BytesFreeProvider bytesFree, SinkWriter writer)
{
    testBytesFree_ = std::move(bytesFree);
    testWriter_ = std::move(writer);
}

void GuacAudioPlayer::setMuted(bool muted)
{
    muted_ = muted;
    if (muted_) {
        ringHead_ = 0;
        ringSize_ = 0;
        partialFrameRemainder_.clear();
        preRollSatisfied_ = false;
    }
}

void GuacAudioPlayer::appendAlignedToRing(const char* data, qsizetype alignedLen)
{
    const qsizetype cap = ring_.size();
    if (cap <= 0 || alignedLen <= 0) {
        return;
    }

    if (alignedLen >= cap) {
        const qsizetype keep = alignDownFrame(cap, frameSize_);
        const qsizetype skip = alignedLen - keep;
        std::memcpy(ring_.data(), data + skip, static_cast<size_t>(keep));
        ringHead_ = 0;
        ringSize_ = keep;
        return;
    }

    // Drop oldest complete frames on overflow so frame boundaries stay 100% aligned.
    if (ringSize_ + alignedLen > cap) {
        const qsizetype needDrop = alignDownFrame(
            (ringSize_ + alignedLen - cap) + frameSize_ - 1,
            frameSize_);
        const qsizetype actualDrop = std::min(needDrop, ringSize_);
        ringHead_ = (ringHead_ + actualDrop) % cap;
        ringSize_ -= actualDrop;
    }

    const qsizetype tail = (ringHead_ + ringSize_) % cap;
    const qsizetype firstPart = std::min(alignedLen, cap - tail);
    std::memcpy(ring_.data() + tail, data, static_cast<size_t>(firstPart));
    if (alignedLen > firstPart) {
        std::memcpy(ring_.data(), data + firstPart, static_cast<size_t>(alignedLen - firstPart));
    }
    ringSize_ += alignedLen;
}

qint64 GuacAudioPlayer::querySinkBytesFree() const
{
    if (testBytesFree_) {
        return testBytesFree_();
    }
    if (sink_) {
        return sink_->bytesFree();
    }
    return 0;
}

qint64 GuacAudioPlayer::writeToActiveSink(const char* data, qint64 alignedLen)
{
    if (alignedLen <= 0) {
        return 0;
    }
    if (testWriter_) {
        return testWriter_(data, alignedLen);
    }
    if (ioDevice_) {
        return ioDevice_->write(data, alignedLen);
    }
    return 0;
}

void GuacAudioPlayer::writePcm(const QByteArray& rawBytes)
{
    if (muted_ || !format_.has_value() || !hasAudioDevice() || rawBytes.isEmpty()) {
        return;
    }

    const QByteArray converted =
        (format_->bytesPerSample == 1) ? convertSignedL8ToUnsignedU8(rawBytes) : rawBytes;

    if (frameSize_ <= 1) {
        appendAlignedToRing(converted.constData(), converted.size());
    } else if (partialFrameRemainder_.isEmpty()) {
        const qsizetype aligned = alignDownFrame(converted.size(), frameSize_);
        if (aligned > 0) {
            appendAlignedToRing(converted.constData(), aligned);
        }
        const qsizetype rem = converted.size() - aligned;
        if (rem > 0) {
            partialFrameRemainder_.append(converted.constData() + aligned, rem);
        }
    } else {
        QByteArray combined;
        combined.reserve(partialFrameRemainder_.size() + converted.size());
        combined.append(partialFrameRemainder_);
        combined.append(converted);
        partialFrameRemainder_.clear();

        const qsizetype aligned = alignDownFrame(combined.size(), frameSize_);
        if (aligned > 0) {
            appendAlignedToRing(combined.constData(), aligned);
        }
        const qsizetype rem = combined.size() - aligned;
        if (rem > 0) {
            partialFrameRemainder_.append(combined.constData() + aligned, rem);
        }
    }

    drainToSink(false);
}

void GuacAudioPlayer::drainToSink(bool forceFlush)
{
    if (muted_ || !hasAudioDevice() || frameSize_ <= 0) {
        return;
    }

    if (ringSize_ < frameSize_) {
        if (sink_ && sink_->state() == QAudio::IdleState) {
            preRollSatisfied_ = false;
        }
        return;
    }

    if (!preRollSatisfied_) {
        if (!forceFlush && ringSize_ < targetPreRollBytes_) {
            return;
        }
        preRollSatisfied_ = true;
    }

    const qint64 freeBytes = querySinkBytesFree();
    const qsizetype alignedFree = alignDownFrame(static_cast<qsizetype>(std::max<qint64>(0, freeBytes)), frameSize_);
    const qsizetype alignedAvail = alignDownFrame(ringSize_, frameSize_);
    qsizetype remainingToWrite = std::min(alignedFree, alignedAvail);

    const qsizetype cap = ring_.size();
    while (remainingToWrite >= frameSize_ && ringSize_ >= frameSize_) {
        const qsizetype contiguous = std::min(remainingToWrite, cap - ringHead_);
        const qsizetype chunk = alignDownFrame(contiguous, frameSize_);
        if (chunk <= 0) {
            // Wrap-around single frame straddling end of ring (impossible when cap is frame-aligned,
            // guarded defensively anyway).
            QByteArray temp(frameSize_, Qt::Uninitialized);
            for (int i = 0; i < frameSize_; ++i) {
                temp[i] = ring_.at((ringHead_ + i) % cap);
            }
            const qint64 written = writeToActiveSink(temp.constData(), frameSize_);
            if (written < frameSize_) {
                break;
            }
            ringHead_ = (ringHead_ + frameSize_) % cap;
            ringSize_ -= frameSize_;
            remainingToWrite -= frameSize_;
            continue;
        }

        const qint64 written = writeToActiveSink(ring_.constData() + ringHead_, chunk);
        if (written <= 0) {
            break;
        }
        const qsizetype consumed = std::min(chunk, static_cast<qsizetype>(written));
        ringHead_ = (ringHead_ + consumed) % cap;
        ringSize_ -= consumed;
        remainingToWrite -= consumed;
        if (consumed < chunk) {
            break;
        }
    }
}

void GuacAudioPlayer::sync()
{
    if (sink_ && sink_->state() == QAudio::StoppedState && !muted_) {
        ioDevice_ = sink_->start();
        preRollSatisfied_ = false;
    }
    drainToSink(true);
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
