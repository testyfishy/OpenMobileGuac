#include "core/GuacTunnel.h"

#include <QDateTime>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QSslError>
#include <QWebSocketProtocol>

#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
#include <QWebSocketHandshakeOptions>
#endif

#include <algorithm>

namespace duoguac {

namespace {

constexpr int kWatchdogIntervalMs = 250;
constexpr int64_t kPingIntervalMs = 500;
constexpr int64_t kKeepAliveIntervalMs = 5000;
constexpr int kMaxBulkFramesPerDrain = 2;

GuacTunnel::OutboundPriority classifyPriority(const QString& opcode, GuacTunnel::OutboundPriority requested)
{
    if (requested != GuacTunnel::OutboundPriority::Normal) {
        return requested;
    }
    if (opcode == QLatin1String("key")
        || opcode == QLatin1String("mouse")
        || opcode == QLatin1String("sync")
        || opcode == QLatin1String("ack")
        || opcode == QLatin1String("disconnect")) {
        return GuacTunnel::OutboundPriority::HighInput;
    }
    if (opcode == QLatin1String("blob") || opcode == QLatin1String("end")) {
        return GuacTunnel::OutboundPriority::BulkBlob;
    }
    return GuacTunnel::OutboundPriority::Normal;
}

} // namespace

GuacTunnel::GuacTunnel(GuacTlsPinStore* pinStore, QObject* parent)
    : QObject(parent)
    , pinStore_(pinStore)
{
    monoClock_.start();

    watchdogTimer_.setSingleShot(false);
    watchdogTimer_.setInterval(kWatchdogIntervalMs);
    connect(&watchdogTimer_, &QTimer::timeout, this, &GuacTunnel::onWatchdogTick);

    outboundDrainTimer_.setSingleShot(true);
    outboundDrainTimer_.setInterval(0);
    connect(&outboundDrainTimer_, &QTimer::timeout, this, &GuacTunnel::drainOutboundQueue);

    parser_.onInstruction = [this](GuacInstruction instr) {
        handleInstruction(std::move(instr));
    };
    parser_.onError = [this](const QString& errMsg) {
        disposeSocket(false);
        finalizeClose(GuacStatusCode::ServerError, errMsg);
    };
}

GuacTunnel::~GuacTunnel()
{
    stopWatchdog();
    if (socket_) {
        socket_->disconnect(this);
        socket_->abort();
        socket_.reset();
    }
}

int64_t GuacTunnel::monotonicNowMs() const noexcept
{
    return static_cast<int64_t>(monoClock_.elapsed());
}

void GuacTunnel::createFreshSocket()
{
    disposeSocket(false);
    socket_ = std::make_unique<QWebSocket>();
    QWebSocket* raw = socket_.get();

    connect(raw, &QWebSocket::connected, this, &GuacTunnel::onSocketConnected);
    connect(raw, &QWebSocket::disconnected, this, &GuacTunnel::onSocketDisconnected);
    connect(raw, &QWebSocket::textMessageReceived, this, &GuacTunnel::onTextMessageReceived);
    connect(raw, &QWebSocket::binaryMessageReceived, this, &GuacTunnel::onBinaryMessageReceived);

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    connect(raw, &QWebSocket::errorOccurred, this, &GuacTunnel::onSocketError);
#else
    connect(
        raw,
        QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error),
        this,
        &GuacTunnel::onSocketError);
#endif

    connect(
        raw,
        &QWebSocket::sslErrors,
        this,
        [this, raw](const QList<QSslError>& errors) {
            Q_UNUSED(errors);
            if (socket_.get() != raw) {
                return;
            }
            QSslCertificate leaf = raw->sslConfiguration().peerCertificate();
            if (leaf.isNull()) {
                const QList<QSslCertificate> chain = raw->sslConfiguration().peerCertificateChain();
                if (!chain.isEmpty()) {
                    leaf = chain.constFirst();
                }
            }

            const QString key = GuacTlsPinStore::hostKey(currentUrl_);
            const QString fp = GuacTlsPinStore::sha256Fingerprint(leaf);
            if (pinStore_ && !leaf.isNull()
                && pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::TrustedMatch) {
                raw->ignoreSslErrors();
                return;
            }

            const bool isMismatch = pinStore_
                && !fp.isEmpty()
                && pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::Mismatch;
            emit tlsUntrusted(key, fp, leaf, isMismatch);
        });
}

void GuacTunnel::disposeSocket(bool gracefulClose)
{
    if (!socket_) {
        return;
    }
    QWebSocket* raw = socket_.release();
    raw->disconnect(this);
    if (gracefulClose) {
        raw->close(QWebSocketProtocol::CloseCodeNormal);
    } else {
        raw->abort();
    }
    raw->deleteLater();
}

void GuacTunnel::setReceiveTimeoutMs(int ms)
{
    receiveTimeoutMs_ = std::max(1000, ms);
}

void GuacTunnel::setUnstableThresholdMs(int ms)
{
    unstableThresholdMs_ = std::max(250, ms);
}

void GuacTunnel::setProbeThresholdsMs(int idleThresholdMs, int responseTimeoutMs)
{
    SyncGovernor::Config cfg = syncGovernor_.config();
    cfg.probeIdleThresholdMs = std::max(250, idleThresholdMs);
    cfg.probeResponseTimeoutMs = std::max(250, responseTimeoutMs);
    syncGovernor_ = SyncGovernor(cfg);
}

void GuacTunnel::connectToServer(const QString& baseUrl, const ConnectParams& params)
{
    stopWatchdog();
    disposeSocket(false);
    setState(State::Closed);

    QUrl wsUrl = buildWebSocketTunnelUrl(baseUrl);
    if (!wsUrl.isValid()) {
        emit errorOccurred(
            GuacStatusCode::UpstreamNotFound,
            QStringLiteral("Invalid Guacamole server URL"));
        return;
    }

    wsUrl.setQuery(buildConnectQuery(params), QUrl::TolerantMode);
    currentUrl_ = wsUrl;
    uuid_.clear();
    lastSentPingEpochMs_ = 0;
    lastSentPingMonoMs_ = 0;
    lastKeepAliveMonoMs_ = 0;
    zombieEmitted_ = false;
    highOutboundQueue_.clear();
    normalOutboundQueue_.clear();
    bulkOutboundQueue_.clear();
    parser_.reset();
    syncGovernor_.reset();

    createFreshSocket();
    setState(State::Connecting);
    const int64_t now = monotonicNowMs();
    lastInboundMonoMs_ = now;
    lastKeepAliveMonoMs_ = now;
    watchdogTimer_.start();

    QNetworkRequest request(wsUrl);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("DuoGuac/0.3"));

#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
    QWebSocketHandshakeOptions options;
    options.setSubprotocols({QStringLiteral("guacamole")});
    socket_->open(request, options);
#else
    request.setRawHeader("Sec-WebSocket-Protocol", "guacamole");
    socket_->open(request);
#endif
}

void GuacTunnel::disconnectFromServer()
{
    stopWatchdog();
    if (state_ == State::Closed) {
        disposeSocket(false);
        return;
    }

    if (socket_ && isConnected()) {
        socket_->sendTextMessage(serializeInstruction(QStringLiteral("disconnect")));
    }

    setState(State::Closed);
    disposeSocket(true);
    emit closedCleanly();
}

void GuacTunnel::closeSilently()
{
    stopWatchdog();
    if (state_ == State::Closed) {
        disposeSocket(false);
        return;
    }

    setState(State::Closed);
    disposeSocket(true);
}

void GuacTunnel::sendInstruction(
    const QString& opcode,
    const QStringList& args,
    OutboundPriority priority)
{
    if (!socket_ || !isConnected()) {
        return;
    }

    const OutboundPriority effective = classifyPriority(opcode, priority);
    QString wire = serializeInstruction(opcode, args);

    if (effective == OutboundPriority::HighInput && highOutboundQueue_.empty()) {
        socket_->sendTextMessage(wire);
        return;
    }

    enqueueWireFrame(std::move(wire), effective);
}

void GuacTunnel::enqueueWireFrame(QString wire, OutboundPriority priority)
{
    switch (priority) {
    case OutboundPriority::HighInput:
        highOutboundQueue_.push_back(std::move(wire));
        break;
    case OutboundPriority::Normal:
        normalOutboundQueue_.push_back(std::move(wire));
        break;
    case OutboundPriority::BulkBlob:
        bulkOutboundQueue_.push_back(std::move(wire));
        break;
    }

    drainOutboundQueue();
}

void GuacTunnel::drainOutboundQueue()
{
    if (!socket_ || !isConnected()) {
        highOutboundQueue_.clear();
        normalOutboundQueue_.clear();
        bulkOutboundQueue_.clear();
        return;
    }

    while (!highOutboundQueue_.empty()) {
        socket_->sendTextMessage(highOutboundQueue_.front());
        highOutboundQueue_.pop_front();
    }

    while (!normalOutboundQueue_.empty()) {
        socket_->sendTextMessage(normalOutboundQueue_.front());
        normalOutboundQueue_.pop_front();
    }

    int bulkSent = 0;
    while (!bulkOutboundQueue_.empty() && bulkSent < kMaxBulkFramesPerDrain) {
        socket_->sendTextMessage(bulkOutboundQueue_.front());
        bulkOutboundQueue_.pop_front();
        ++bulkSent;
    }

    if (!highOutboundQueue_.empty() || !normalOutboundQueue_.empty() || !bulkOutboundQueue_.empty()) {
        if (!outboundDrainTimer_.isActive()) {
            outboundDrainTimer_.start();
        }
    }
}

void GuacTunnel::setState(State next)
{
    if (state_ != next) {
        state_ = next;
        emit stateChanged(state_);
    }
}

void GuacTunnel::stopWatchdog()
{
    watchdogTimer_.stop();
    outboundDrainTimer_.stop();
    highOutboundQueue_.clear();
    normalOutboundQueue_.clear();
    bulkOutboundQueue_.clear();
}

void GuacTunnel::recordInboundActivity()
{
    if (state_ == State::Closed) {
        return;
    }
    const int64_t now = monotonicNowMs();
    lastInboundMonoMs_ = now;
    zombieEmitted_ = false;
    syncGovernor_.onInboundActivity(now);

    if (state_ == State::Unstable) {
        setState(State::Open);
    }

    if (isConnected() && (now - lastSentPingMonoMs_) >= kPingIntervalMs) {
        sendInternalPing();
    }
}

void GuacTunnel::onWatchdogTick()
{
    if (state_ == State::Closed) {
        watchdogTimer_.stop();
        return;
    }

    const int64_t now = monotonicNowMs();
    const int64_t idleMs = now - lastInboundMonoMs_;

    if (idleMs >= receiveTimeoutMs_) {
        disposeSocket(false);
        finalizeClose(
            GuacStatusCode::UpstreamTimeout,
            guacStatusMessage(GuacStatusCode::UpstreamTimeout));
        return;
    }

    if (state_ == State::Open && idleMs >= unstableThresholdMs_) {
        setState(State::Unstable);
    }

    const SyncGovernor::PollResult poll = syncGovernor_.poll(now);
    if (poll.ackTimestamp.has_value()) {
        emit syncAckReady(static_cast<qint64>(*poll.ackTimestamp));
    }

    if (isConnected()) {
        if (poll.shouldProbe) {
            sendKeepAliveNop();
        }
        if (poll.liveness == SyncGovernor::Liveness::Zombie && !zombieEmitted_) {
            zombieEmitted_ = true;
            emit zombieDetected();
        }
        if ((now - lastSentPingMonoMs_) >= kPingIntervalMs) {
            sendInternalPing();
        }
        if ((now - lastKeepAliveMonoMs_) >= kKeepAliveIntervalMs) {
            sendKeepAliveNop();
        }
    }
}

void GuacTunnel::sendInternalPing()
{
    if (!socket_ || !isConnected()) {
        return;
    }
    lastSentPingMonoMs_ = monotonicNowMs();
    lastSentPingEpochMs_ = QDateTime::currentMSecsSinceEpoch();
    socket_->sendTextMessage(serializeInstruction(
        QString(),
        {QStringLiteral("ping"), QString::number(lastSentPingEpochMs_)}));
}

void GuacTunnel::sendKeepAliveNop()
{
    if (!socket_ || !isConnected()) {
        return;
    }
    lastKeepAliveMonoMs_ = monotonicNowMs();
    socket_->sendTextMessage(serializeInstruction(QStringLiteral("nop")));
}

void GuacTunnel::handleInstruction(GuacInstruction instruction)
{
    if (uuid_.isEmpty() && state_ == State::Connecting) {
        if (instruction.opcode.isEmpty() && instruction.args.size() == 1) {
            uuid_ = instruction.args.constFirst();
            emit uuidReceived(uuid_);
        }
        setState(State::Open);
        lastKeepAliveMonoMs_ = monotonicNowMs();
        sendInternalPing();
    }

    // Parse echoed internal ping ("", ["ping", "<epochMs>"]) for live EWMA RTT & jitter
    if (instruction.opcode.isEmpty()
        && instruction.args.size() >= 2
        && instruction.args.at(0) == QLatin1String("ping")) {
        bool ok = false;
        const qint64 echoedEpochMs = instruction.args.at(1).toLongLong(&ok);
        if (ok && echoedEpochMs > 0) {
            const qint64 nowEpochMs = QDateTime::currentMSecsSinceEpoch();
            const double rttMs = static_cast<double>(std::max<qint64>(0, nowEpochMs - echoedEpochMs));
            const SyncGovernor::LinkQuality q = syncGovernor_.onRttSample(rttMs);
            emit linkQualityChanged(q);
        }
        return;
    }

    if (!instruction.opcode.isEmpty()) {
        lastKeepAliveMonoMs_ = monotonicNowMs();
        emit instructionReceived(instruction);
    }
}

void GuacTunnel::finalizeClose(GuacStatusCode code, const QString& message)
{
    stopWatchdog();
    if (state_ == State::Closed) {
        return;
    }

    setState(State::Closed);
    if (code == GuacStatusCode::Success) {
        emit closedCleanly();
    } else {
        emit errorOccurred(code, message.isEmpty() ? guacStatusMessage(code) : message);
    }
}

void GuacTunnel::onSocketConnected()
{
    if (!socket_ || (sender() != nullptr && sender() != socket_.get())) {
        return;
    }
    recordInboundActivity();
}

void GuacTunnel::onSocketDisconnected()
{
    if (!socket_ || (sender() != nullptr && sender() != socket_.get()) || state_ == State::Closed) {
        return;
    }

    const QString reason = socket_->closeReason();
    GuacStatusCode code = GuacStatusCode::UpstreamNotFound;
    bool parsedReasonCode = false;

    if (!reason.isEmpty()) {
        const int parsed = reason.toInt(&parsedReasonCode);
        if (parsedReasonCode) {
            code = static_cast<GuacStatusCode>(parsed);
        }
    }
    if (!parsedReasonCode && static_cast<int>(socket_->closeCode()) != 0) {
        code = guacStatusFromWebSocketCode(static_cast<int>(socket_->closeCode()));
    }

    disposeSocket(false);
    finalizeClose(code, reason);
}

void GuacTunnel::onTextMessageReceived(const QString& message)
{
    if (!socket_ || (sender() != nullptr && sender() != socket_.get())) {
        return;
    }
    recordInboundActivity();
    parser_.receive(message);
}

void GuacTunnel::onBinaryMessageReceived(const QByteArray& message)
{
    if (!socket_ || (sender() != nullptr && sender() != socket_.get())) {
        return;
    }
    recordInboundActivity();
    parser_.receiveUtf8(message);
}

void GuacTunnel::onSocketError(QAbstractSocket::SocketError socketError)
{
    if (!socket_ || (sender() != nullptr && sender() != socket_.get()) || state_ == State::Closed) {
        return;
    }

    GuacStatusCode code = GuacStatusCode::UpstreamError;
    switch (socketError) {
    case QAbstractSocket::SocketTimeoutError:
        code = GuacStatusCode::UpstreamTimeout;
        break;
    case QAbstractSocket::ConnectionRefusedError:
    case QAbstractSocket::HostNotFoundError:
    case QAbstractSocket::SslHandshakeFailedError:
    case QAbstractSocket::NetworkError:
        code = GuacStatusCode::UpstreamNotFound;
        break;
    default:
        break;
    }

    const QString errStr = socket_->errorString();
    disposeSocket(false);
    finalizeClose(code, errStr);
}

} // namespace duoguac
