#pragma once

#include "core/GuacInstruction.h"
#include "core/GuacParser.h"
#include "core/GuacStatus.h"
#include "core/GuacTlsPinStore.h"
#include "core/GuacUrl.h"

#include <QAbstractSocket>
#include <QObject>
#include <QSslCertificate>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

#include <memory>

namespace duoguac {

/**
 * WebSocket tunnel implementing the Guacamole 1.6.0 tunnel protocol:
 * - "guacamole" subprotocol
 * - internal "" opcode handling (tunnel UUID assignment and 500 ms ping echo)
 * - 5 s keep-alive "nop" instruction
 * - 1.5 s unstable threshold and 15 s receive timeout
 * - explicit per-host TLS certificate pinning via GuacTlsPinStore
 */
class GuacTunnel : public QObject {
    Q_OBJECT

public:
    enum class State {
        Closed,
        Connecting,
        Open,
        Unstable,
    };
    Q_ENUM(State)

    explicit GuacTunnel(GuacTlsPinStore* pinStore = nullptr, QObject* parent = nullptr);
    ~GuacTunnel() override;

    void connectToServer(const QString& baseUrl, const ConnectParams& params);
    void disconnectFromServer();
    void closeSilently();
    void sendInstruction(const QString& opcode, const QStringList& args = {});

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool isConnected() const noexcept
    {
        return state_ == State::Open || state_ == State::Unstable;
    }
    [[nodiscard]] const QString& uuid() const noexcept { return uuid_; }

    void setReceiveTimeoutMs(int ms);
    void setUnstableThresholdMs(int ms);

signals:
    void stateChanged(duoguac::GuacTunnel::State state);
    void uuidReceived(const QString& uuid);
    void instructionReceived(const duoguac::GuacInstruction& instruction);
    void closedCleanly();
    void errorOccurred(duoguac::GuacStatusCode code, const QString& message);
    void tlsUntrusted(
        const QString& hostKey,
        const QString& sha256Fingerprint,
        const QSslCertificate& certificate,
        bool isMismatch);

private:
    void createFreshSocket();
    void disposeSocket(bool gracefulClose);
    void setState(State next);
    void resetReceiveTimers();
    void resetKeepAliveTimer();
    void stopAllTimers();
    void sendInternalPing();
    void sendKeepAliveNop();
    void handleInstruction(GuacInstruction instruction);
    void finalizeClose(GuacStatusCode code, const QString& message);

    void onSocketConnected();
    void onSocketDisconnected();
    void onTextMessageReceived(const QString& message);
    void onBinaryMessageReceived(const QByteArray& message);
    void onSocketError(QAbstractSocket::SocketError socketError);

    GuacTlsPinStore* pinStore_ = nullptr;
    std::unique_ptr<QWebSocket> socket_;
    GuacParser parser_;
    QUrl currentUrl_;
    QString uuid_;
    State state_ = State::Closed;

    QTimer receiveTimeoutTimer_;
    QTimer unstableTimer_;
    QTimer pingTimer_;
    QTimer keepAliveTimer_;

    int receiveTimeoutMs_ = 15000;
    int unstableThresholdMs_ = 1500;
    qint64 lastSentPingMs_ = 0;
};

} // namespace duoguac
