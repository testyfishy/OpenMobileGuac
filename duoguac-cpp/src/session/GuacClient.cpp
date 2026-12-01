#include "session/GuacClient.h"

#include "core/GuacTunnel.h"

#include <QImageReader>
#include <QMetaObject>
#include <QPointer>
#include <QRunnable>
#include <QThread>

#include <algorithm>
#include <array>

namespace duoguac {

namespace {

constexpr qsizetype kMaxBlobBytes = 6048; // ArrayBufferWriter.DEFAULT_BLOB_LENGTH
constexpr int kPresentationFallbackMs = 60;

enum class GuacOpcode {
    Unknown = 0,
    Nop,
    Size,
    Img,
    Png,
    Jpeg,
    Blob,
    End,
    Sync,
    Copy,
    Transfer,
    Rect,
    CFill,
    CStroke,
    LFill,
    LStroke,
    Start,
    Line,
    Curve,
    Arc,
    Close,
    Clip,
    Push,
    Pop,
    Reset,
    Identity,
    Transform,
    Move,
    Shade,
    Distort,
    Dispose,
    Cursor,
    Mouse,
    Set,
    Nest,
    Clipboard,
    Audio,
    Required,
    Argv,
    Ack,
    Name,
    Error,
    Disconnect,
    File,
    Pipe,
    Body,
    Video,
};

GuacOpcode lookupOpcode(const QString& op)
{
    static const QHash<QString, GuacOpcode> kTable = {
        {QStringLiteral("nop"), GuacOpcode::Nop},
        {QStringLiteral("size"), GuacOpcode::Size},
        {QStringLiteral("img"), GuacOpcode::Img},
        {QStringLiteral("png"), GuacOpcode::Png},
        {QStringLiteral("jpeg"), GuacOpcode::Jpeg},
        {QStringLiteral("blob"), GuacOpcode::Blob},
        {QStringLiteral("end"), GuacOpcode::End},
        {QStringLiteral("sync"), GuacOpcode::Sync},
        {QStringLiteral("copy"), GuacOpcode::Copy},
        {QStringLiteral("transfer"), GuacOpcode::Transfer},
        {QStringLiteral("rect"), GuacOpcode::Rect},
        {QStringLiteral("cfill"), GuacOpcode::CFill},
        {QStringLiteral("cstroke"), GuacOpcode::CStroke},
        {QStringLiteral("lfill"), GuacOpcode::LFill},
        {QStringLiteral("lstroke"), GuacOpcode::LStroke},
        {QStringLiteral("start"), GuacOpcode::Start},
        {QStringLiteral("line"), GuacOpcode::Line},
        {QStringLiteral("curve"), GuacOpcode::Curve},
        {QStringLiteral("arc"), GuacOpcode::Arc},
        {QStringLiteral("close"), GuacOpcode::Close},
        {QStringLiteral("clip"), GuacOpcode::Clip},
        {QStringLiteral("push"), GuacOpcode::Push},
        {QStringLiteral("pop"), GuacOpcode::Pop},
        {QStringLiteral("reset"), GuacOpcode::Reset},
        {QStringLiteral("identity"), GuacOpcode::Identity},
        {QStringLiteral("transform"), GuacOpcode::Transform},
        {QStringLiteral("move"), GuacOpcode::Move},
        {QStringLiteral("shade"), GuacOpcode::Shade},
        {QStringLiteral("distort"), GuacOpcode::Distort},
        {QStringLiteral("dispose"), GuacOpcode::Dispose},
        {QStringLiteral("cursor"), GuacOpcode::Cursor},
        {QStringLiteral("mouse"), GuacOpcode::Mouse},
        {QStringLiteral("set"), GuacOpcode::Set},
        {QStringLiteral("nest"), GuacOpcode::Nest},
        {QStringLiteral("clipboard"), GuacOpcode::Clipboard},
        {QStringLiteral("audio"), GuacOpcode::Audio},
        {QStringLiteral("required"), GuacOpcode::Required},
        {QStringLiteral("argv"), GuacOpcode::Argv},
        {QStringLiteral("ack"), GuacOpcode::Ack},
        {QStringLiteral("name"), GuacOpcode::Name},
        {QStringLiteral("error"), GuacOpcode::Error},
        {QStringLiteral("disconnect"), GuacOpcode::Disconnect},
        {QStringLiteral("file"), GuacOpcode::File},
        {QStringLiteral("pipe"), GuacOpcode::Pipe},
        {QStringLiteral("body"), GuacOpcode::Body},
        {QStringLiteral("video"), GuacOpcode::Video},
    };
    return kTable.value(op, GuacOpcode::Unknown);
}

constexpr std::array<int8_t, 128> makeBase64Lut()
{
    std::array<int8_t, 128> lut{};
    for (int i = 0; i < 128; ++i) {
        lut[static_cast<size_t>(i)] = -1;
    }
    for (int i = 'A'; i <= 'Z'; ++i) {
        lut[static_cast<size_t>(i)] = static_cast<int8_t>(i - 'A');
    }
    for (int i = 'a'; i <= 'z'; ++i) {
        lut[static_cast<size_t>(i)] = static_cast<int8_t>(26 + (i - 'a'));
    }
    for (int i = '0'; i <= '9'; ++i) {
        lut[static_cast<size_t>(i)] = static_cast<int8_t>(52 + (i - '0'));
    }
    lut[static_cast<size_t>('+')] = 62;
    lut[static_cast<size_t>('/')] = 63;
    return lut;
}

constexpr auto kBase64Lut = makeBase64Lut();

/**
 * Decodes Base64 directly from UTF-16 QStringView into a pre-reserved QByteArray
 * without intermediate toLatin1() or temporary QByteArray allocations.
 */
void appendDecodedBase64(QStringView b64, QByteArray& out)
{
    const qsizetype n = b64.size();
    if (n <= 0) {
        return;
    }
    const qsizetype estBytes = (n * 3) / 4 + 3;
    if (out.capacity() < out.size() + estBytes) {
        out.reserve(std::max<qsizetype>(out.size() + estBytes, out.capacity() * 2));
    }

    const QChar* chars = b64.data();
    uint32_t acc = 0;
    int bits = 0;
    for (qsizetype i = 0; i < n; ++i) {
        const char16_t u = chars[i].unicode();
        if (u >= 128) {
            continue;
        }
        if (u == u'=') {
            break;
        }
        const int8_t val = kBase64Lut[static_cast<size_t>(u)];
        if (val < 0) {
            continue;
        }
        acc = (acc << 6) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.append(static_cast<char>((acc >> bits) & 0xFFu));
        }
    }
}

const char* imageFormatHintForMime(const QString& mimetype)
{
    const QString lower = mimetype.toLower();
    if (lower == QLatin1String("image/png")) {
        return "PNG";
    }
    if (lower == QLatin1String("image/jpeg") || lower == QLatin1String("image/jpg")) {
        return "JPEG";
    }
    if (lower == QLatin1String("image/webp")) {
        return "WEBP";
    }
    return nullptr;
}

QImage decodeImageBytesPremultiplied(const QByteArray& bytes, const QString& mimetype)
{
    if (bytes.isEmpty()) {
        return {};
    }
    QImage img;
    if (const char* hint = imageFormatHintForMime(mimetype)) {
        if (!img.loadFromData(bytes, hint)) {
            img.loadFromData(bytes);
        }
    } else {
        img.loadFromData(bytes);
    }
    if (img.isNull()) {
        return {};
    }
    if (img.format() != QImage::Format_ARGB32_Premultiplied) {
        img.convertTo(QImage::Format_ARGB32_Premultiplied);
    }
    return img;
}

QString argAt(const QStringList& args, qsizetype index)
{
    return (index >= 0 && index < args.size()) ? args.at(index) : QString();
}

int argInt(const QStringList& args, qsizetype index, int fallback = 0)
{
    if (index < 0 || index >= args.size()) {
        return fallback;
    }
    bool ok = false;
    const int val = args.at(index).toInt(&ok);
    return ok ? val : fallback;
}

qreal argDouble(const QStringList& args, qsizetype index, qreal fallback = 0.0)
{
    if (index < 0 || index >= args.size()) {
        return fallback;
    }
    bool ok = false;
    const qreal val = args.at(index).toDouble(&ok);
    return ok ? val : fallback;
}

class ImageDecodeTask final : public QRunnable {
public:
    ImageDecodeTask(
        GuacClient* client,
        std::atomic<uint64_t>* generationCounter,
        uint64_t expectedGen,
        QByteArray encodedBytes,
        QString mimetype,
        std::shared_ptr<QImage> decodedSlot,
        std::shared_ptr<std::atomic<bool>> blockedFlag)
        : client_(client)
        , generationCounter_(generationCounter)
        , expectedGen_(expectedGen)
        , encodedBytes_(std::move(encodedBytes))
        , mimetype_(std::move(mimetype))
        , decodedSlot_(std::move(decodedSlot))
        , blockedFlag_(std::move(blockedFlag))
    {
        setAutoDelete(true);
    }

    void run() override
    {
        QImage decoded;
        if (generationCounter_->load(std::memory_order_acquire) == expectedGen_) {
            decoded = decodeImageBytesPremultiplied(encodedBytes_, mimetype_);
        }
        if (decodedSlot_) {
            *decodedSlot_ = std::move(decoded);
        }
        // Always unblock even on corrupt/truncated data or stale generation so frame queue never deadlocks.
        if (blockedFlag_) {
            blockedFlag_->store(false, std::memory_order_release);
        }
        if (generationCounter_->load(std::memory_order_acquire) == expectedGen_) {
            GuacClient* client = client_;
            std::atomic<uint64_t>* genPtr = generationCounter_;
            const uint64_t gen = expectedGen_;
            QMetaObject::invokeMethod(
                client,
                [client, genPtr, gen]() {
                    if (genPtr->load(std::memory_order_acquire) == gen) {
                        client->display().notifyTaskUnblocked();
                    }
                },
                Qt::QueuedConnection);
        }
    }

private:
    GuacClient* client_ = nullptr;
    std::atomic<uint64_t>* generationCounter_ = nullptr;
    uint64_t expectedGen_ = 0;
    QByteArray encodedBytes_;
    QString mimetype_;
    std::shared_ptr<QImage> decodedSlot_;
    std::shared_ptr<std::atomic<bool>> blockedFlag_;
};

} // namespace

GuacClient::GuacClient(QObject* parent)
    : QObject(parent)
{
    monoClock_.start();

    const int ideal = QThread::idealThreadCount();
    decodePool_.setMaxThreadCount(std::clamp(ideal > 0 ? ideal / 2 : 2, 2, 4));

    deferredSyncTimer_.setSingleShot(true);
    deferredSyncTimer_.setTimerType(Qt::PreciseTimer);
    connect(&deferredSyncTimer_, &QTimer::timeout, this, &GuacClient::onDeferredSyncTimeout);

    presentationFallbackTimer_.setSingleShot(true);
    connect(&presentationFallbackTimer_, &QTimer::timeout, this, &GuacClient::onPresentationFallbackTimeout);

    ackWatchdogTimer_.setSingleShot(false);
    ackWatchdogTimer_.setInterval(50);
    connect(&ackWatchdogTimer_, &QTimer::timeout, this, &GuacClient::onAckWatchdogTick);
}

GuacClient::~GuacClient()
{
    generation_.fetch_add(1, std::memory_order_acq_rel);
    decodePool_.clear();
    decodePool_.waitForDone();
    reset();
}

void GuacClient::attachTunnel(GuacTunnel* tunnel)
{
    if (tunnel_ != nullptr) {
        disconnect(tunnel_, nullptr, this, nullptr);
    }
    tunnel_ = tunnel;
    if (tunnel_ != nullptr) {
        asyncImageDecode_ = true;
        outboundAckPacing_ = true;
        connect(
            tunnel_,
            &GuacTunnel::instructionReceived,
            this,
            &GuacClient::processInstruction);
        connect(
            tunnel_,
            &GuacTunnel::syncAckReady,
            this,
            &GuacClient::emitSyncAckNow);
        connect(
            tunnel_,
            &GuacTunnel::linkQualityChanged,
            this,
            [this](SyncGovernor::LinkQuality q) {
                lastNetworkJitterMs_ = q.jitterMs;
                for (auto& [streamId, player] : audioPlayers_) {
                    Q_UNUSED(streamId);
                    if (player) {
                        player->setNetworkJitterMs(q.jitterMs);
                    }
                }
            });
    }
}

void GuacClient::setSendCallback(SendCallback callback)
{
    sendCallback_ = std::move(callback);
}

void GuacClient::setAsyncImageDecode(bool enabled)
{
    asyncImageDecode_ = enabled;
}

void GuacClient::setPresentationGatedSync(bool enabled)
{
    presentationGatedSync_ = enabled;
    if (!enabled && pendingPresentationSyncTs_.has_value()) {
        const qint64 ts = *pendingPresentationSyncTs_;
        pendingPresentationSyncTs_.reset();
        presentationFallbackTimer_.stop();
        emitSyncAckNow(ts);
    }
}

void GuacClient::setOutboundAckPacing(bool enabled)
{
    outboundAckPacing_ = enabled;
}

void GuacClient::setAckWatchdogMs(int ms)
{
    ackWatchdogMs_ = std::max(20, ms);
}

void GuacClient::setAudioMuted(bool muted)
{
    audioMuted_ = muted;
    for (auto& [streamId, player] : audioPlayers_) {
        Q_UNUSED(streamId);
        if (player) {
            player->setMuted(muted);
        }
    }
}

SyncGovernor& GuacClient::activeSyncGovernor() noexcept
{
    return (tunnel_ != nullptr) ? tunnel_->syncGovernor() : localSyncGovernor_;
}

int64_t GuacClient::nowMonotonicMs() const noexcept
{
    return (tunnel_ != nullptr)
        ? tunnel_->monotonicNowMs()
        : static_cast<int64_t>(monoClock_.elapsed());
}

void GuacClient::emitSyncAckNow(qint64 timestamp)
{
    if (timestamp != lastSyncedTimestamp_) {
        sendInstruction(QStringLiteral("sync"), {QString::number(timestamp)});
        lastSyncedTimestamp_ = timestamp;
    }
}

void GuacClient::handleSyncDecision(const SyncGovernor::SyncDecision& decision)
{
    if (decision.action == SyncGovernor::SyncAction::AckNow) {
        deferredSyncTimer_.stop();
        emitSyncAckNow(static_cast<qint64>(decision.timestamp));
    } else if (decision.action == SyncGovernor::SyncAction::Defer) {
        const int delay = std::max(1, static_cast<int>(decision.delayMs));
        deferredSyncTimer_.start(delay);
    }
}

void GuacClient::notifyFramePresented(qint64 timestamp)
{
    if (pendingPresentationSyncTs_.has_value() && timestamp >= *pendingPresentationSyncTs_) {
        pendingPresentationSyncTs_.reset();
        presentationFallbackTimer_.stop();
    }
    const SyncGovernor::SyncDecision decision =
        activeSyncGovernor().onSyncPresented(static_cast<int64_t>(timestamp), nowMonotonicMs());
    handleSyncDecision(decision);
}

void GuacClient::setGestureActive(bool active)
{
    const SyncGovernor::SyncDecision decision =
        activeSyncGovernor().setGestureActive(active, nowMonotonicMs());
    handleSyncDecision(decision);
}

void GuacClient::onDeferredSyncTimeout()
{
    const int64_t now = nowMonotonicMs();
    SyncGovernor& gov = activeSyncGovernor();
    if (const auto ackTs = gov.pollDeferredAck(now); ackTs.has_value()) {
        emitSyncAckNow(static_cast<qint64>(*ackTs));
    } else if (gov.hasPendingAck()) {
        const int remaining = std::max<int>(1, static_cast<int>(gov.scheduledAckAtMs() - now));
        deferredSyncTimer_.start(remaining);
    }
}

void GuacClient::onPresentationFallbackTimeout()
{
    if (pendingPresentationSyncTs_.has_value()) {
        const qint64 ts = *pendingPresentationSyncTs_;
        pendingPresentationSyncTs_.reset();
        notifyFramePresented(ts);
    }
}

void GuacClient::reset()
{
    generation_.fetch_add(1, std::memory_order_acq_rel);
    decodePool_.clear();

    deferredSyncTimer_.stop();
    presentationFallbackTimer_.stop();
    ackWatchdogTimer_.stop();
    pendingPresentationSyncTs_.reset();
    localSyncGovernor_.reset();

    for (auto it = incomingStreams_.begin(); it != incomingStreams_.end(); ++it) {
        if (it->blockedFlag) {
            it->blockedFlag->store(false, std::memory_order_release);
        }
    }
    incomingStreams_.clear();
    outboundStreams_.clear();
    audioPlayers_.clear();
    for (auto& [id, parser] : nestedParsers_) {
        Q_UNUSED(id);
        if (parser) {
            parser->reset();
        }
    }
    nestedParsers_.clear();
    activeOutputStreams_.clear();
    nextStreamIndex_ = 0;
    connectionName_.clear();
    lastSyncedTimestamp_ = -1;
    display_.reset();
}

void GuacClient::sendInstruction(const QString& opcode, const QStringList& args)
{
    const SendCallback cb = sendCallback_;
    if (cb) {
        cb(opcode, args);
    }
    if (tunnel_ != nullptr) {
        tunnel_->sendInstruction(opcode, args, GuacTunnel::OutboundPriority::HighInput);
    }
}

void GuacClient::sendBulkInstruction(const QString& opcode, const QStringList& args)
{
    const SendCallback cb = sendCallback_;
    if (cb) {
        cb(opcode, args);
    }
    if (tunnel_ != nullptr) {
        tunnel_->sendInstruction(opcode, args, GuacTunnel::OutboundPriority::BulkBlob);
    }
}

int GuacClient::allocateStreamIndex()
{
    int idx = nextStreamIndex_;
    while (activeOutputStreams_.contains(idx)) {
        idx = (idx + 1) & 0x3FFFFFFF;
    }
    activeOutputStreams_.insert(idx);
    nextStreamIndex_ = (idx + 1) & 0x3FFFFFFF;
    return idx;
}

void GuacClient::releaseStreamIndex(int index)
{
    activeOutputStreams_.remove(index);
}

void GuacClient::insertIncomingStream(int streamIdx, IncomingStream stream)
{
    bool needUnblock = false;
    auto existing = incomingStreams_.find(streamIdx);
    if (existing != incomingStreams_.end()) {
        if (existing->blockedFlag) {
            existing->blockedFlag->store(false, std::memory_order_release);
            needUnblock = true;
        }
        if (existing->kind == IncomingStream::Kind::Audio) {
            audioPlayers_.erase(streamIdx);
        }
    }
    incomingStreams_.insert(streamIdx, std::move(stream));
    if (needUnblock) {
        display_.notifyTaskUnblocked();
    }
}

void GuacClient::sendBlobEncodedText(int streamIndex, const QString& text)
{
    const QByteArray utf8 = text.toUtf8();
    const QString idxStr = QString::number(streamIndex);
    for (qsizetype offset = 0; offset < utf8.size(); offset += kMaxBlobBytes) {
        const qsizetype len = std::min(kMaxBlobBytes, utf8.size() - offset);
        const QByteArray chunk = utf8.mid(offset, len);
        sendBulkInstruction(
            QStringLiteral("blob"),
            {idxStr, QString::fromLatin1(chunk.toBase64())});
    }
    sendBulkInstruction(QStringLiteral("end"), {idxStr});
    releaseStreamIndex(streamIndex);
}

void GuacClient::sendSize(int width, int height)
{
    sendInstruction(
        QStringLiteral("size"),
        {QString::number(width), QString::number(height)});
}

void GuacClient::sendMouseState(int x, int y, int buttonMask)
{
    sendInstruction(
        QStringLiteral("mouse"),
        {QString::number(x), QString::number(y), QString::number(buttonMask)});
}

void GuacClient::sendKeyEvent(bool pressed, uint32_t keysym)
{
    sendInstruction(
        QStringLiteral("key"),
        {QString::number(keysym), QStringLiteral("%1").arg(pressed ? 1 : 0)});
}

void GuacClient::sendKeyEvents(const QVector<KeyEvent>& events)
{
    for (const KeyEvent& ev : events) {
        sendKeyEvent(ev.pressed, ev.keysym);
    }
}

int GuacClient::sendClipboardText(const QString& text, const QString& mimetype)
{
    const int streamIdx = allocateStreamIndex();

    if (!outboundAckPacing_) {
        sendBulkInstruction(
            QStringLiteral("clipboard"),
            {QString::number(streamIdx), mimetype});
        sendBlobEncodedText(streamIdx, text);
        emit clipboardStreamFinished(streamIdx, true);
        return streamIdx;
    }

    sendInstruction(
        QStringLiteral("clipboard"),
        {QString::number(streamIdx), mimetype});

    OutboundPacedStream paced;
    paced.streamIndex = streamIdx;
    paced.lastActivityMonoMs = nowMonotonicMs();

    const QByteArray utf8 = text.toUtf8();
    for (qsizetype offset = 0; offset < utf8.size(); offset += kMaxBlobBytes) {
        const qsizetype len = std::min(kMaxBlobBytes, utf8.size() - offset);
        paced.pendingBase64Blobs.push_back(
            QString::fromLatin1(utf8.mid(offset, len).toBase64()));
    }

    outboundStreams_[streamIdx] = std::move(paced);
    if (!ackWatchdogTimer_.isActive()) {
        ackWatchdogTimer_.start();
    }
    return streamIdx;
}

void GuacClient::advanceOutboundStreamOnAck(int streamIndex, GuacStatusCode code)
{
    auto it = outboundStreams_.find(streamIndex);
    if (it == outboundStreams_.end()) {
        return;
    }

    if (isGuacError(code)) {
        outboundStreams_.erase(it);
        releaseStreamIndex(streamIndex);
        if (outboundStreams_.empty()) {
            ackWatchdogTimer_.stop();
        }
        emit clipboardStreamFinished(streamIndex, false);
        return;
    }

    OutboundPacedStream& stream = it->second;
    stream.lastActivityMonoMs = nowMonotonicMs();
    const QString idxStr = QString::number(streamIndex);

    if (!stream.pendingBase64Blobs.empty()) {
        const QString chunk = std::move(stream.pendingBase64Blobs.front());
        stream.pendingBase64Blobs.pop_front();
        sendBulkInstruction(QStringLiteral("blob"), {idxStr, chunk});
        return;
    }

    if (!stream.endSent) {
        stream.endSent = true;
        sendBulkInstruction(QStringLiteral("end"), {idxStr});
        outboundStreams_.erase(it);
        releaseStreamIndex(streamIndex);
        if (outboundStreams_.empty()) {
            ackWatchdogTimer_.stop();
        }
        emit clipboardStreamFinished(streamIndex, true);
    }
}

void GuacClient::flushUnackedStream(int streamIndex)
{
    auto it = outboundStreams_.find(streamIndex);
    if (it == outboundStreams_.end()) {
        return;
    }

    OutboundPacedStream stream = std::move(it->second);
    outboundStreams_.erase(it);

    const QString idxStr = QString::number(streamIndex);
    while (!stream.pendingBase64Blobs.empty()) {
        sendBulkInstruction(QStringLiteral("blob"), {idxStr, stream.pendingBase64Blobs.front()});
        stream.pendingBase64Blobs.pop_front();
    }
    if (!stream.endSent) {
        sendBulkInstruction(QStringLiteral("end"), {idxStr});
    }
    releaseStreamIndex(streamIndex);
    if (outboundStreams_.empty()) {
        ackWatchdogTimer_.stop();
    }
    emit clipboardStreamFinished(streamIndex, false);
}

void GuacClient::onAckWatchdogTick()
{
    if (outboundStreams_.empty()) {
        ackWatchdogTimer_.stop();
        return;
    }

    const int64_t now = nowMonotonicMs();
    QVector<int> timedOut;
    for (const auto& [streamIdx, stream] : outboundStreams_) {
        if ((now - stream.lastActivityMonoMs) >= ackWatchdogMs_) {
            timedOut.append(streamIdx);
        }
    }
    for (int streamIdx : timedOut) {
        flushUnackedStream(streamIdx);
    }
}

void GuacClient::sendArgumentValue(const QString& name, const QString& value)
{
    const int streamIdx = allocateStreamIndex();
    sendBulkInstruction(
        QStringLiteral("argv"),
        {QString::number(streamIdx), QStringLiteral("text/plain"), name});
    sendBlobEncodedText(streamIdx, value);
}

void GuacClient::sendAck(int streamIndex, const QString& message, GuacStatusCode code)
{
    sendInstruction(
        QStringLiteral("ack"),
        {QString::number(streamIndex), message, QString::number(static_cast<int>(code))});
}

QStringList GuacClient::supportedImageMimetypes()
{
    const QList<QByteArray> available = QImageReader::supportedMimeTypes();
    const QStringList preferred = {
        QStringLiteral("image/png"),
        QStringLiteral("image/jpeg"),
        QStringLiteral("image/webp"),
    };

    QStringList supported;
    for (const QString& candidate : preferred) {
        if (available.contains(candidate.toUtf8())) {
            supported.append(candidate);
        }
    }
    if (!supported.contains(QStringLiteral("image/png"))) {
        supported.prepend(QStringLiteral("image/png"));
    }
    return supported;
}

void GuacClient::processInstruction(const GuacInstruction& instruction)
{
    const QString& op = instruction.opcode;
    if (op.isEmpty()) {
        return;
    }

    const QStringList& args = instruction.args;
    switch (lookupOpcode(op)) {
    case GuacOpcode::Nop:
    case GuacOpcode::Unknown:
        return;

    case GuacOpcode::Size:
        display_.resizeLayer(argInt(args, 0), argInt(args, 1), argInt(args, 2));
        return;

    case GuacOpcode::Img: {
        const int streamIdx = argInt(args, 0);
        const int channelMask = argInt(args, 1);
        const int layerIdx = argInt(args, 2);
        const QString mime = argAt(args, 3);
        const int x = argInt(args, 4);
        const int y = argInt(args, 5);

        auto decoded = std::make_shared<QImage>();
        auto blocked = std::make_shared<std::atomic<bool>>(true);

        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Image;
        stream.mimetype = mime;
        stream.buffer.reserve(kMaxBlobBytes);
        stream.decodedImage = decoded;
        stream.blockedFlag = blocked;
        insertIncomingStream(streamIdx, std::move(stream));

        display_.setChannelMask(layerIdx, channelMask);
        display_.drawImageAsync(layerIdx, x, y, decoded, blocked);
        return;
    }

    case GuacOpcode::Png:
    case GuacOpcode::Jpeg: {
        const int channelMask = argInt(args, 0);
        const int layerIdx = argInt(args, 1);
        const int x = argInt(args, 2);
        const int y = argInt(args, 3);
        QByteArray raw;
        if (args.size() > 4) {
            appendDecodedBase64(args.at(4), raw);
        }
        const QString mime = (op == QLatin1String("png"))
            ? QStringLiteral("image/png")
            : QStringLiteral("image/jpeg");
        const QImage img = decodeImageBytesPremultiplied(raw, mime);
        display_.setChannelMask(layerIdx, channelMask);
        display_.drawImage(layerIdx, x, y, img);
        return;
    }

    case GuacOpcode::Blob: {
        const int streamIdx = argInt(args, 0);
        auto it = incomingStreams_.find(streamIdx);
        if (it == incomingStreams_.end()) {
            return;
        }
        if (it->kind == IncomingStream::Kind::Audio) {
            QByteArray decoded;
            if (args.size() > 1) {
                appendDecodedBase64(args.at(1), decoded);
            }
            auto playerIt = audioPlayers_.find(streamIdx);
            if (playerIt != audioPlayers_.end() && playerIt->second) {
                playerIt->second->writePcm(decoded);
            }
            sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        } else {
            if (args.size() > 1) {
                appendDecodedBase64(args.at(1), it->buffer);
            }
            if (it->kind == IncomingStream::Kind::Clipboard
                || it->kind == IncomingStream::Kind::Argv) {
                sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
            }
        }
        return;
    }

    case GuacOpcode::End: {
        const int streamIdx = argInt(args, 0);
        auto it = incomingStreams_.find(streamIdx);
        if (it == incomingStreams_.end()) {
            return;
        }

        IncomingStream finished = std::move(it.value());
        incomingStreams_.erase(it);

        switch (finished.kind) {
        case IncomingStream::Kind::Image:
            if (asyncImageDecode_) {
                const uint64_t gen = generation_.load(std::memory_order_acquire);
                decodePool_.start(new ImageDecodeTask(
                    this,
                    &generation_,
                    gen,
                    std::move(finished.buffer),
                    std::move(finished.mimetype),
                    std::move(finished.decodedImage),
                    std::move(finished.blockedFlag)));
            } else {
                if (finished.decodedImage) {
                    *finished.decodedImage = decodeImageBytesPremultiplied(finished.buffer, finished.mimetype);
                }
                if (finished.blockedFlag) {
                    finished.blockedFlag->store(false, std::memory_order_release);
                }
                display_.notifyTaskUnblocked();
            }
            break;
        case IncomingStream::Kind::Clipboard:
            emit clipboardReceived(finished.mimetype, finished.buffer);
            if (finished.mimetype.startsWith(QLatin1String("text/"), Qt::CaseInsensitive)) {
                emit clipboardTextReceived(QString::fromUtf8(finished.buffer));
            }
            break;
        case IncomingStream::Kind::Argv:
            emit argumentValueReceived(finished.name, QString::fromUtf8(finished.buffer));
            break;
        case IncomingStream::Kind::Audio:
            audioPlayers_.erase(streamIdx);
            break;
        }
        return;
    }

    case GuacOpcode::Sync: {
        const qint64 timestamp = argAt(args, 0).toLongLong();
        const int frames = argInt(args, 1, 0);
        QPointer<GuacClient> self(this);
        const uint64_t gen = generation_.load(std::memory_order_acquire);
        display_.flush(timestamp, frames, [self, gen, timestamp]() {
            if (!self || self->generation_.load(std::memory_order_acquire) != gen) {
                return;
            }
            for (auto& [streamId, player] : self->audioPlayers_) {
                Q_UNUSED(streamId);
                if (player) {
                    player->sync();
                }
            }
            if (self->presentationGatedSync_) {
                self->pendingPresentationSyncTs_ = timestamp;
                if (!self->presentationFallbackTimer_.isActive()) {
                    self->presentationFallbackTimer_.start(kPresentationFallbackMs);
                }
            } else {
                const SyncGovernor::SyncDecision decision =
                    self->activeSyncGovernor().onSyncPresented(
                        static_cast<int64_t>(timestamp),
                        self->nowMonotonicMs());
                self->handleSyncDecision(decision);
            }
            emit self->synced(timestamp);
        });
        return;
    }

    case GuacOpcode::Copy: {
        const int srcL = argInt(args, 0);
        const int srcX = argInt(args, 1);
        const int srcY = argInt(args, 2);
        const int srcW = argInt(args, 3);
        const int srcH = argInt(args, 4);
        const int channelMask = argInt(args, 5);
        const int dstL = argInt(args, 6);
        const int dstX = argInt(args, 7);
        const int dstY = argInt(args, 8);
        display_.setChannelMask(dstL, channelMask);
        display_.copy(srcL, srcX, srcY, srcW, srcH, dstL, dstX, dstY);
        return;
    }

    case GuacOpcode::Transfer: {
        const int srcL = argInt(args, 0);
        const int srcX = argInt(args, 1);
        const int srcY = argInt(args, 2);
        const int srcW = argInt(args, 3);
        const int srcH = argInt(args, 4);
        const int fn = argInt(args, 5);
        const int dstL = argInt(args, 6);
        const int dstX = argInt(args, 7);
        const int dstY = argInt(args, 8);
        display_.transfer(srcL, srcX, srcY, srcW, srcH, dstL, dstX, dstY, fn);
        return;
    }

    case GuacOpcode::Rect:
        display_.rect(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4));
        return;

    case GuacOpcode::CFill: {
        const int mask = argInt(args, 0);
        const int layer = argInt(args, 1);
        display_.setChannelMask(layer, mask);
        display_.fillColor(
            layer,
            argInt(args, 2),
            argInt(args, 3),
            argInt(args, 4),
            argInt(args, 5));
        return;
    }

    case GuacOpcode::CStroke: {
        const int mask = argInt(args, 0);
        const int layer = argInt(args, 1);
        display_.setChannelMask(layer, mask);
        display_.strokeColor(
            layer,
            argInt(args, 2),
            argInt(args, 3),
            argDouble(args, 4),
            argInt(args, 5),
            argInt(args, 6),
            argInt(args, 7),
            argInt(args, 8));
        return;
    }

    case GuacOpcode::LFill: {
        const int mask = argInt(args, 0);
        const int layer = argInt(args, 1);
        display_.setChannelMask(layer, mask);
        display_.fillLayer(layer, argInt(args, 2));
        return;
    }

    case GuacOpcode::LStroke: {
        const int mask = argInt(args, 0);
        const int layer = argInt(args, 1);
        display_.setChannelMask(layer, mask);
        display_.strokeLayer(
            layer,
            argInt(args, 2),
            argInt(args, 3),
            argDouble(args, 4),
            argInt(args, 5));
        return;
    }

    case GuacOpcode::Start:
        display_.moveTo(argInt(args, 0), argDouble(args, 1), argDouble(args, 2));
        return;

    case GuacOpcode::Line:
        display_.lineTo(argInt(args, 0), argDouble(args, 1), argDouble(args, 2));
        return;

    case GuacOpcode::Curve:
        display_.curveTo(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4),
            argDouble(args, 5),
            argDouble(args, 6));
        return;

    case GuacOpcode::Arc:
        display_.arc(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4),
            argDouble(args, 5),
            argInt(args, 6) != 0);
        return;

    case GuacOpcode::Close:
        display_.closePath(argInt(args, 0));
        return;

    case GuacOpcode::Clip:
        display_.clip(argInt(args, 0));
        return;

    case GuacOpcode::Push:
        display_.push(argInt(args, 0));
        return;

    case GuacOpcode::Pop:
        display_.pop(argInt(args, 0));
        return;

    case GuacOpcode::Reset:
        display_.resetLayer(argInt(args, 0));
        return;

    case GuacOpcode::Identity:
        display_.setTransform(argInt(args, 0), 1.0, 0.0, 0.0, 1.0, 0.0, 0.0);
        return;

    case GuacOpcode::Transform:
        display_.transform(
            argInt(args, 0),
            argDouble(args, 1, 1.0),
            argDouble(args, 2, 0.0),
            argDouble(args, 3, 0.0),
            argDouble(args, 4, 1.0),
            argDouble(args, 5, 0.0),
            argDouble(args, 6, 0.0));
        return;

    case GuacOpcode::Move:
        display_.moveLayer(
            argInt(args, 0),
            argInt(args, 1),
            argInt(args, 2),
            argInt(args, 3),
            argInt(args, 4));
        return;

    case GuacOpcode::Shade:
        display_.shadeLayer(argInt(args, 0), argInt(args, 1));
        return;

    case GuacOpcode::Distort:
        display_.distortLayer(
            argInt(args, 0),
            argDouble(args, 1, 1.0),
            argDouble(args, 2, 0.0),
            argDouble(args, 3, 0.0),
            argDouble(args, 4, 1.0),
            argDouble(args, 5, 0.0),
            argDouble(args, 6, 0.0));
        return;

    case GuacOpcode::Dispose:
        display_.disposeLayer(argInt(args, 0));
        return;

    case GuacOpcode::Cursor:
        display_.setCursor(
            argInt(args, 0),
            argInt(args, 1),
            argInt(args, 2),
            argInt(args, 3),
            argInt(args, 4),
            argInt(args, 5),
            argInt(args, 6));
        return;

    case GuacOpcode::Mouse:
        display_.showCursor(true);
        display_.moveCursor(argInt(args, 0), argInt(args, 1));
        return;

    case GuacOpcode::Set: {
        const int layerIdx = argInt(args, 0);
        const QString propName = argAt(args, 1);
        const QString propVal = argAt(args, 2);
        if (propName == QLatin1String("miter-limit")) {
            display_.setMiterLimit(layerIdx, propVal.toDouble());
        } else if (propName == QLatin1String("multi-touch") && layerIdx >= 0) {
            emit multiTouchSupported(layerIdx, propVal.toInt());
        }
        return;
    }

    case GuacOpcode::Nest: {
        const int parserIdx = argInt(args, 0);
        const QString packet = argAt(args, 1);
        auto& parser = nestedParsers_[parserIdx];
        if (!parser) {
            parser = std::make_shared<GuacParser>();
            QPointer<GuacClient> self(this);
            const uint64_t gen = generation_.load(std::memory_order_acquire);
            parser->onInstruction = [self, gen](GuacInstruction nested) {
                if (!self || self->generation_.load(std::memory_order_acquire) != gen) {
                    return;
                }
                self->processInstruction(nested);
            };
        }
        std::shared_ptr<GuacParser> keepAlive = parser;
        keepAlive->receive(packet);
        return;
    }

    case GuacOpcode::Clipboard: {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Clipboard;
        stream.mimetype = mime;
        insertIncomingStream(streamIdx, std::move(stream));
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    case GuacOpcode::Audio: {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        auto player = std::make_unique<GuacAudioPlayer>(mime);
        if (!player->isSupported()) {
            sendAck(streamIdx, QStringLiteral("BAD TYPE"), GuacStatusCode::ClientBadType);
            return;
        }
        player->setMuted(audioMuted_);
        player->setNetworkJitterMs(lastNetworkJitterMs_);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Audio;
        stream.mimetype = mime;
        insertIncomingStream(streamIdx, std::move(stream));
        audioPlayers_[streamIdx] = std::move(player);
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    case GuacOpcode::Required:
        emit parametersRequired(args);
        return;

    case GuacOpcode::Argv: {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        const QString name = argAt(args, 2);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Argv;
        stream.mimetype = mime;
        stream.name = name;
        insertIncomingStream(streamIdx, std::move(stream));
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    case GuacOpcode::Ack: {
        const int streamIdx = argInt(args, 0);
        const QString reason = argAt(args, 1);
        const auto code = static_cast<GuacStatusCode>(argInt(args, 2));
        if (outboundStreams_.find(streamIdx) != outboundStreams_.end()) {
            advanceOutboundStreamOnAck(streamIdx, code);
        } else if (static_cast<int>(code) >= 0x0100) {
            releaseStreamIndex(streamIdx);
        }
        emit streamAckReceived(streamIdx, code, reason);
        return;
    }

    case GuacOpcode::Name:
        connectionName_ = argAt(args, 0);
        emit connectionNameChanged(connectionName_);
        return;

    case GuacOpcode::Error: {
        const QString reason = argAt(args, 0);
        const auto code = static_cast<GuacStatusCode>(argInt(args, 1));
        if (tunnel_ != nullptr) {
            tunnel_->closeSilently();
        }
        emit protocolError(code, reason);
        return;
    }

    case GuacOpcode::Disconnect:
        emit disconnectedByServer();
        if (tunnel_ != nullptr) {
            tunnel_->disconnectFromServer();
        }
        return;

    case GuacOpcode::File:
        sendAck(argInt(args, 0), QStringLiteral("File transfer unsupported"), GuacStatusCode::Unsupported);
        return;

    case GuacOpcode::Pipe:
        sendAck(argInt(args, 0), QStringLiteral("Named pipes unsupported"), GuacStatusCode::Unsupported);
        return;

    case GuacOpcode::Body:
        sendAck(argInt(args, 1), QStringLiteral("Receipt of body unsupported"), GuacStatusCode::Unsupported);
        return;

    case GuacOpcode::Video:
        sendAck(argInt(args, 0), QStringLiteral("BAD TYPE"), GuacStatusCode::ClientBadType);
        return;
    }
}

} // namespace duoguac
