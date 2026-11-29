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

constexpr int kPingIntervalMs = 500;
constexpr int kKeepAliveIntervalMs = 5000;

} // namespace

GuacTunnel::GuacTunnel(GuacTlsPinStore* pinStore, QObject* parent)
    : QObject(parent)
    , pinStore_(pinStore)
{
    receiveTimeoutTimer_.setSingleShot(true);
    unstableTimer_.setSingleShot(true);
    pingTimer_.setSingleShot(true);
    keepAliveTimer_.setSingleShot(true);

    parser_.onInstruction = [this](GuacInstruction instr) {
        handleInstruction(std::move(instr));
    };
    parser_.onError = [this](const QString& errMsg) {
        finalizeClose(GuacStatusCode::ServerError, errMsg);
        socket_.abort();
    };

    connect(&socket_, &QWebSocket::connected, this, &GuacTunnel::onSocketConnected);
    connect(&socket_, &QWebSocket::disconnected, this, &GuacTunnel::onSocketDisconnected);
    connect(
        &socket_,
        &QWebSocket::textMessageReceived,
        this,
        &GuacTunnel::onTextMessageReceived);
    connect(
        &socket_,
        &QWebSocket::binaryMessageReceived,
        this,
        &GuacTunnel::onBinaryMessageReceived);

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    connect(&socket_, &QWebSocket::errorOccurred, this, &GuacTunnel::onSocketError);
#else
    connect(
        &socket_,
        QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error),
        this,
        &GuacTunnel::onSocketError);
#endif

    connect(
        &socket_,
        &QWebSocket::sslErrors,
        this,
        [this](const QList<QSslError>& errors) {
            Q_UNUSED(errors);
            QSslCertificate leaf = socket_.sslConfiguration().peerCertificate();
            if (leaf.isNull()) {
                const QList<QSslCertificate> chain = socket_.sslConfiguration().peerCertificateChain();
                if (!chain.isEmpty()) {
                    leaf = chain.constFirst();
                }
            }

            const QString key = GuacTlsPinStore::hostKey(currentUrl_);
            const QString fp = GuacTlsPinStore::sha256Fingerprint(leaf);
            if (pinStore_ && !leaf.isNull()
                && pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::TrustedMatch) {
                socket_.ignoreSslErrors();
                return;
            }

            const bool isMismatch = pinStore_
                && !fp.isEmpty()
                && pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::Mismatch;
            emit tlsUntrusted(key, fp, leaf, isMismatch);
        });

    connect(&receiveTimeoutTimer_, &QTimer::timeout, this, [this]() {
        finalizeClose(
            GuacStatusCode::UpstreamTimeout,
            guacStatusMessage(GuacStatusCode::UpstreamTimeout));
        socket_.abort();
    });

    connect(&unstableTimer_, &QTimer::timeout, this, [this]() {
        if (state_ == State::Open) {
            setState(State::Unstable);
        }
    });

    connect(&pingTimer_, &QTimer::timeout, this, &GuacTunnel::sendInternalPing);
    connect(&keepAliveTimer_, &QTimer::timeout, this, &GuacTunnel::sendKeepAliveNop);
}

GuacTunnel::~GuacTunnel()
{
    stopAllTimers();
    socket_.disconnect(this);
    socket_.abort();
}

void GuacTunnel::setReceiveTimeoutMs(int ms)
{
    receiveTimeoutMs_ = std::max(1000, ms);
}

void GuacTunnel::setUnstableThresholdMs(int ms)
{
    unstableThresholdMs_ = std::max(250, ms);
}

void GuacTunnel::connectToServer(const QString& baseUrl, const ConnectParams& params)
{
    if (state_ != State::Closed) {
        stopAllTimers();
        socket_.abort();
        setState(State::Closed);
    }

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
    lastSentPingMs_ = 0;
    parser_.reset();

    setState(State::Connecting);
    resetReceiveTimers();

    QNetworkRequest request(wsUrl);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("DuoGuac/0.1"));

#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
    QWebSocketHandshakeOptions options;
    options.setSubprotocols({QStringLiteral("guacamole")});
    socket_.open(request, options);
#else
    request.setRawHeader("Sec-WebSocket-Protocol", "guacamole");
    socket_.open(request);
#endif
}

void GuacTunnel::disconnectFromServer()
{
    stopAllTimers();
    if (state_ == State::Closed) {
        return;
    }

    if (isConnected()) {
        socket_.sendTextMessage(serializeInstruction(QStringLiteral("disconnect")));
    }

    setState(State::Closed);
    socket_.close(QWebSocketProtocol::CloseCodeNormal);
    emit closedCleanly();
}

void GuacTunnel::closeSilently()
{
    stopAllTimers();
    if (state_ == State::Closed) {
        return;
    }

    setState(State::Closed);
    socket_.close(QWebSocketProtocol::CloseCodeNormal);
}

void GuacTunnel::sendInstruction(const QString& opcode, const QStringList& args)
{
    if (!isConnected()) {
        return;
    }
    socket_.sendTextMessage(serializeInstruction(opcode, args));
}

void GuacTunnel::setState(State next)
{
    if (state_ != next) {
        state_ = next;
        emit stateChanged(state_);
    }
}

void GuacTunnel::stopAllTimers()
{
    receiveTimeoutTimer_.stop();
    unstableTimer_.stop();
    pingTimer_.stop();
    keepAliveTimer_.stop();
}

void GuacTunnel::resetReceiveTimers()
{
    if (state_ == State::Closed) {
        return;
    }
    if (state_ == State::Unstable) {
        setState(State::Open);
    }

    receiveTimeoutTimer_.start(receiveTimeoutMs_);
    unstableTimer_.start(unstableThresholdMs_);

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 delayMs = std::max<qint64>(lastSentPingMs_ + kPingIntervalMs - nowMs, 0);
    if (delayMs > 0) {
        pingTimer_.start(static_cast<int>(delayMs));
    } else {
        sendInternalPing();
    }
}

void GuacTunnel::resetKeepAliveTimer()
{
    if (isConnected()) {
        keepAliveTimer_.start(kKeepAliveIntervalMs);
    }
}

void GuacTunnel::sendInternalPing()
{
    if (!isConnected()) {
        return;
    }
    lastSentPingMs_ = QDateTime::currentMSecsSinceEpoch();
    socket_.sendTextMessage(serializeInstruction(
        QString(),
        {QStringLiteral("ping"), QString::number(lastSentPingMs_)}));
    pingTimer_.start(kPingIntervalMs);
}

void GuacTunnel::sendKeepAliveNop()
{
    if (!isConnected()) {
        return;
    }
    socket_.sendTextMessage(serializeInstruction(QStringLiteral("nop")));
    keepAliveTimer_.start(kKeepAliveIntervalMs);
}

void GuacTunnel::handleInstruction(GuacInstruction instruction)
{
    if (uuid_.isEmpty() && state_ == State::Connecting) {
        if (instruction.opcode.isEmpty() && instruction.args.size() == 1) {
            uuid_ = instruction.args.constFirst();
            emit uuidReceived(uuid_);
        }
        setState(State::Open);
        resetKeepAliveTimer();
        sendInternalPing();
    }

    if (!instruction.opcode.isEmpty()) {
        resetKeepAliveTimer();
        emit instructionReceived(instruction);
    }
}

void GuacTunnel::finalizeClose(GuacStatusCode code, const QString& message)
{
    stopAllTimers();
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
    resetReceiveTimers();
}

void GuacTunnel::onSocketDisconnected()
{
    if (state_ == State::Closed) {
        return;
    }

    const QString reason = socket_.closeReason();
    GuacStatusCode code = GuacStatusCode::UpstreamNotFound;
    bool parsedReasonCode = false;

    if (!reason.isEmpty()) {
        const int parsed = reason.toInt(&parsedReasonCode);
        if (parsedReasonCode) {
            code = static_cast<GuacStatusCode>(parsed);
        }
    }
    if (!parsedReasonCode && static_cast<int>(socket_.closeCode()) != 0) {
        code = guacStatusFromWebSocketCode(static_cast<int>(socket_.closeCode()));
    }

    finalizeClose(code, reason);
}

void GuacTunnel::onTextMessageReceived(const QString& message)
{
    resetReceiveTimers();
    parser_.receive(message);
}

void GuacTunnel::onBinaryMessageReceived(const QByteArray& message)
{
    resetReceiveTimers();
    parser_.receive(QString::fromUtf8(message));
}

void GuacTunnel::onSocketError(QAbstractSocket::SocketError socketError)
{
    if (state_ == State::Closed) {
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

    finalizeClose(code, socket_.errorString());
    socket_.abort();
}

} // namespace duoguac
