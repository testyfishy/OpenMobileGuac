#include "session/GuacClient.h"

#include "core/GuacTunnel.h"

#include <QImageReader>
#include <QPointer>

#include <algorithm>

namespace duoguac {

namespace {

constexpr qsizetype kMaxBlobBytes = 6048; // ArrayBufferWriter.DEFAULT_BLOB_LENGTH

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

QImage decodeImageBytes(const QByteArray& bytes, const QString& mimetype)
{
    if (bytes.isEmpty()) {
        return {};
    }
    QImage img;
    if (const char* hint = imageFormatHintForMime(mimetype)) {
        if (img.loadFromData(bytes, hint)) {
            return img;
        }
    }
    img.loadFromData(bytes);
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

} // namespace

GuacClient::GuacClient(QObject* parent)
    : QObject(parent)
{
}

GuacClient::~GuacClient()
{
    reset();
}

void GuacClient::attachTunnel(GuacTunnel* tunnel)
{
    if (tunnel_ != nullptr) {
        disconnect(tunnel_, nullptr, this, nullptr);
    }
    tunnel_ = tunnel;
    if (tunnel_ != nullptr) {
        connect(
            tunnel_,
            &GuacTunnel::instructionReceived,
            this,
            &GuacClient::processInstruction);
    }
}

void GuacClient::setSendCallback(SendCallback callback)
{
    sendCallback_ = std::move(callback);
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

void GuacClient::reset()
{
    ++resetGen_;
    for (auto it = incomingStreams_.begin(); it != incomingStreams_.end(); ++it) {
        if (it->blockedFlag) {
            it->blockedFlag->store(false);
        }
    }
    incomingStreams_.clear();
    audioPlayers_.clear();
    for (auto& [id, parser] : nestedParsers_) {
        Q_UNUSED(id);
        if (parser) {
            parser->reset();
        }
    }
    nestedParsers_.clear();
    activeOutputStreams_.clear();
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
        tunnel_->sendInstruction(opcode, args);
    }
}

int GuacClient::allocateStreamIndex()
{
    int idx = 0;
    while (activeOutputStreams_.contains(idx)) {
        ++idx;
    }
    activeOutputStreams_.insert(idx);
    return idx;
}

void GuacClient::releaseStreamIndex(int index)
{
    activeOutputStreams_.remove(index);
}

void GuacClient::sendBlobEncodedText(int streamIndex, const QString& text)
{
    const QByteArray utf8 = text.toUtf8();
    const QString idxStr = QString::number(streamIndex);
    for (qsizetype offset = 0; offset < utf8.size(); offset += kMaxBlobBytes) {
        const qsizetype len = std::min(kMaxBlobBytes, utf8.size() - offset);
        const QByteArray chunk = utf8.mid(offset, len);
        sendInstruction(
            QStringLiteral("blob"),
            {idxStr, QString::fromLatin1(chunk.toBase64())});
    }
    sendInstruction(QStringLiteral("end"), {idxStr});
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

void GuacClient::sendClipboardText(const QString& text, const QString& mimetype)
{
    const int streamIdx = allocateStreamIndex();
    sendInstruction(
        QStringLiteral("clipboard"),
        {QString::number(streamIdx), mimetype});
    sendBlobEncodedText(streamIdx, text);
}

void GuacClient::sendArgumentValue(const QString& name, const QString& value)
{
    const int streamIdx = allocateStreamIndex();
    sendInstruction(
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
    const QStringList& args = instruction.args;

    if (op == QLatin1String("nop") || op.isEmpty()) {
        return;
    }

    if (op == QLatin1String("size")) {
        display_.resizeLayer(argInt(args, 0), argInt(args, 1), argInt(args, 2));
        return;
    }

    if (op == QLatin1String("img")) {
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
        stream.decodedImage = decoded;
        stream.blockedFlag = blocked;
        incomingStreams_.insert(streamIdx, std::move(stream));

        display_.setChannelMask(layerIdx, channelMask);
        display_.drawImageAsync(layerIdx, x, y, decoded, blocked);
        return;
    }

    if (op == QLatin1String("png") || op == QLatin1String("jpeg")) {
        const int channelMask = argInt(args, 0);
        const int layerIdx = argInt(args, 1);
        const int x = argInt(args, 2);
        const int y = argInt(args, 3);
        const QByteArray raw = QByteArray::fromBase64(argAt(args, 4).toLatin1());
        const QString mime = (op == QLatin1String("png"))
            ? QStringLiteral("image/png")
            : QStringLiteral("image/jpeg");
        const QImage img = decodeImageBytes(raw, mime);
        display_.setChannelMask(layerIdx, channelMask);
        display_.drawImage(layerIdx, x, y, img);
        return;
    }

    if (op == QLatin1String("blob")) {
        const int streamIdx = argInt(args, 0);
        auto it = incomingStreams_.find(streamIdx);
        if (it == incomingStreams_.end()) {
            return;
        }
        const QByteArray decoded = QByteArray::fromBase64(argAt(args, 1).toLatin1());
        if (it->kind == IncomingStream::Kind::Audio) {
            auto playerIt = audioPlayers_.find(streamIdx);
            if (playerIt != audioPlayers_.end() && playerIt->second) {
                playerIt->second->writePcm(decoded);
            }
            sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        } else {
            it->buffer.append(decoded);
            if (it->kind == IncomingStream::Kind::Clipboard
                || it->kind == IncomingStream::Kind::Argv) {
                sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
            }
        }
        return;
    }

    if (op == QLatin1String("end")) {
        const int streamIdx = argInt(args, 0);
        auto it = incomingStreams_.find(streamIdx);
        if (it == incomingStreams_.end()) {
            return;
        }

        IncomingStream finished = std::move(it.value());
        incomingStreams_.erase(it);

        switch (finished.kind) {
        case IncomingStream::Kind::Image:
            if (finished.decodedImage) {
                *finished.decodedImage = decodeImageBytes(finished.buffer, finished.mimetype);
            }
            if (finished.blockedFlag) {
                finished.blockedFlag->store(false);
            }
            display_.notifyTaskUnblocked();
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

    if (op == QLatin1String("sync")) {
        const qint64 timestamp = argAt(args, 0).toLongLong();
        const int frames = argInt(args, 1, 0);
        QPointer<GuacClient> self(this);
        const uint64_t gen = resetGen_;
        display_.flush(timestamp, frames, [self, gen, timestamp]() {
            if (!self || self->resetGen_ != gen) {
                return;
            }
            for (auto& [streamId, player] : self->audioPlayers_) {
                Q_UNUSED(streamId);
                if (player) {
                    player->sync();
                }
            }
            if (timestamp != self->lastSyncedTimestamp_) {
                self->sendInstruction(QStringLiteral("sync"), {QString::number(timestamp)});
                self->lastSyncedTimestamp_ = timestamp;
            }
            emit self->synced(timestamp);
        });
        return;
    }

    if (op == QLatin1String("copy")) {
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

    if (op == QLatin1String("transfer")) {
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

    if (op == QLatin1String("rect")) {
        display_.rect(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4));
        return;
    }

    if (op == QLatin1String("cfill")) {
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

    if (op == QLatin1String("cstroke")) {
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

    if (op == QLatin1String("lfill")) {
        const int mask = argInt(args, 0);
        const int layer = argInt(args, 1);
        display_.setChannelMask(layer, mask);
        display_.fillLayer(layer, argInt(args, 2));
        return;
    }

    if (op == QLatin1String("lstroke")) {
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

    if (op == QLatin1String("start")) {
        display_.moveTo(argInt(args, 0), argDouble(args, 1), argDouble(args, 2));
        return;
    }

    if (op == QLatin1String("line")) {
        display_.lineTo(argInt(args, 0), argDouble(args, 1), argDouble(args, 2));
        return;
    }

    if (op == QLatin1String("curve")) {
        display_.curveTo(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4),
            argDouble(args, 5),
            argDouble(args, 6));
        return;
    }

    if (op == QLatin1String("arc")) {
        display_.arc(
            argInt(args, 0),
            argDouble(args, 1),
            argDouble(args, 2),
            argDouble(args, 3),
            argDouble(args, 4),
            argDouble(args, 5),
            argInt(args, 6) != 0);
        return;
    }

    if (op == QLatin1String("close")) {
        display_.closePath(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("clip")) {
        display_.clip(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("push")) {
        display_.push(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("pop")) {
        display_.pop(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("reset")) {
        display_.resetLayer(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("identity")) {
        display_.setTransform(argInt(args, 0), 1.0, 0.0, 0.0, 1.0, 0.0, 0.0);
        return;
    }

    if (op == QLatin1String("transform")) {
        display_.transform(
            argInt(args, 0),
            argDouble(args, 1, 1.0),
            argDouble(args, 2, 0.0),
            argDouble(args, 3, 0.0),
            argDouble(args, 4, 1.0),
            argDouble(args, 5, 0.0),
            argDouble(args, 6, 0.0));
        return;
    }

    if (op == QLatin1String("move")) {
        display_.moveLayer(
            argInt(args, 0),
            argInt(args, 1),
            argInt(args, 2),
            argInt(args, 3),
            argInt(args, 4));
        return;
    }

    if (op == QLatin1String("shade")) {
        display_.shadeLayer(argInt(args, 0), argInt(args, 1));
        return;
    }

    if (op == QLatin1String("distort")) {
        display_.distortLayer(
            argInt(args, 0),
            argDouble(args, 1, 1.0),
            argDouble(args, 2, 0.0),
            argDouble(args, 3, 0.0),
            argDouble(args, 4, 1.0),
            argDouble(args, 5, 0.0),
            argDouble(args, 6, 0.0));
        return;
    }

    if (op == QLatin1String("dispose")) {
        display_.disposeLayer(argInt(args, 0));
        return;
    }

    if (op == QLatin1String("cursor")) {
        display_.setCursor(
            argInt(args, 0),
            argInt(args, 1),
            argInt(args, 2),
            argInt(args, 3),
            argInt(args, 4),
            argInt(args, 5),
            argInt(args, 6));
        return;
    }

    if (op == QLatin1String("mouse")) {
        display_.showCursor(true);
        display_.moveCursor(argInt(args, 0), argInt(args, 1));
        return;
    }

    if (op == QLatin1String("set")) {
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

    if (op == QLatin1String("nest")) {
        const int parserIdx = argInt(args, 0);
        const QString packet = argAt(args, 1);
        auto& parser = nestedParsers_[parserIdx];
        if (!parser) {
            parser = std::make_shared<GuacParser>();
            QPointer<GuacClient> self(this);
            const uint64_t gen = resetGen_;
            parser->onInstruction = [self, gen](GuacInstruction nested) {
                if (!self || self->resetGen_ != gen) {
                    return;
                }
                self->processInstruction(nested);
            };
        }
        std::shared_ptr<GuacParser> keepAlive = parser;
        keepAlive->receive(packet);
        return;
    }

    if (op == QLatin1String("clipboard")) {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Clipboard;
        stream.mimetype = mime;
        incomingStreams_.insert(streamIdx, std::move(stream));
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    if (op == QLatin1String("audio")) {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        auto player = std::make_unique<GuacAudioPlayer>(mime);
        if (!player->isSupported()) {
            sendAck(streamIdx, QStringLiteral("BAD TYPE"), GuacStatusCode::ClientBadType);
            return;
        }
        player->setMuted(audioMuted_);
        audioPlayers_[streamIdx] = std::move(player);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Audio;
        stream.mimetype = mime;
        incomingStreams_.insert(streamIdx, std::move(stream));
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    if (op == QLatin1String("required")) {
        emit parametersRequired(args);
        return;
    }

    if (op == QLatin1String("argv")) {
        const int streamIdx = argInt(args, 0);
        const QString mime = argAt(args, 1);
        const QString name = argAt(args, 2);
        IncomingStream stream;
        stream.kind = IncomingStream::Kind::Argv;
        stream.mimetype = mime;
        stream.name = name;
        incomingStreams_.insert(streamIdx, std::move(stream));
        sendAck(streamIdx, QStringLiteral("OK"), GuacStatusCode::Success);
        return;
    }

    if (op == QLatin1String("ack")) {
        const int streamIdx = argInt(args, 0);
        const QString reason = argAt(args, 1);
        const int codeInt = argInt(args, 2);
        if (codeInt >= 0x0100) {
            releaseStreamIndex(streamIdx);
        }
        emit streamAckReceived(streamIdx, static_cast<GuacStatusCode>(codeInt), reason);
        return;
    }

    if (op == QLatin1String("name")) {
        connectionName_ = argAt(args, 0);
        emit connectionNameChanged(connectionName_);
        return;
    }

    if (op == QLatin1String("error")) {
        const QString reason = argAt(args, 0);
        const auto code = static_cast<GuacStatusCode>(argInt(args, 1));
        if (tunnel_ != nullptr) {
            tunnel_->closeSilently();
        }
        emit protocolError(code, reason);
        return;
    }

    if (op == QLatin1String("disconnect")) {
        emit disconnectedByServer();
        if (tunnel_ != nullptr) {
            tunnel_->disconnectFromServer();
        }
        return;
    }

    if (op == QLatin1String("file")) {
        sendAck(argInt(args, 0), QStringLiteral("File transfer unsupported"), GuacStatusCode::Unsupported);
        return;
    }

    if (op == QLatin1String("pipe")) {
        sendAck(argInt(args, 0), QStringLiteral("Named pipes unsupported"), GuacStatusCode::Unsupported);
        return;
    }

    if (op == QLatin1String("body")) {
        sendAck(argInt(args, 1), QStringLiteral("Receipt of body unsupported"), GuacStatusCode::Unsupported);
        return;
    }

    if (op == QLatin1String("video")) {
        sendAck(argInt(args, 0), QStringLiteral("BAD TYPE"), GuacStatusCode::ClientBadType);
        return;
    }
}

} // namespace duoguac
