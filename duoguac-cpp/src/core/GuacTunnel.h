#pragma once

#include "core/GuacInstruction.h"
#include "core/GuacParser.h"
#include "core/GuacStatus.h"
#include "core/GuacTlsPinStore.h"
#include "core/GuacUrl.h"
#include "session/SyncGovernor.h"

#include <QAbstractSocket>
#include <QElapsedTimer>
#include <QObject>
#include <QSslCertificate>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>

#include <deque>
#include <memory>

namespace duoguac {

/**
 * WebSocket tunnel implementing the Guacamole 1.6.0 tunnel protocol:
 * - "guacamole" subprotocol
 * - internal "" opcode handling (tunnel UUID assignment + 500 ms ping echo -> EWMA RTT/jitter)
 * - single 250 ms monotonic watchdog replacing per-message timer restarts
 * - <3 s (2500 ms) proactive `nop;` zombie-tunnel liveness probe & zombie detection
 * - input-first outbound priority queue (key/mouse/sync ahead of bulk blobs)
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

    enum class OutboundPriority {
        HighInput,
        Normal,
        BulkBlob,
    };

    explicit GuacTunnel(GuacTlsPinStore* pinStore = nullptr, QObject* parent = nullptr);
    ~GuacTunnel() override;

    void connectToServer(const QString& baseUrl, const ConnectParams& params);
    void disconnectFromServer();
    void closeSilently();
    void sendInstruction(
        const QString& opcode,
        const QStringList& args = {},
        OutboundPriority priority = OutboundPriority::Normal);

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool isConnected() const noexcept
    {
        return state_ == State::Open || state_ == State::Unstable;
    }
    [[nodiscard]] const QString& uuid() const noexcept { return uuid_; }
    [[nodiscard]] SyncGovernor& syncGovernor() noexcept { return syncGovernor_; }
    [[nodiscard]] const SyncGovernor& syncGovernor() const noexcept { return syncGovernor_; }
    [[nodiscard]] SyncGovernor::LinkQuality linkQuality() const noexcept { return syncGovernor_.linkQuality(); }

    void setReceiveTimeoutMs(int ms);
    void setUnstableThresholdMs(int ms);
    void setProbeThresholdsMs(int idleThresholdMs, int responseTimeoutMs);

    // Monotonic timestamp helper shared with SyncGovernor callers
    [[nodiscard]] int64_t monotonicNowMs() const noexcept;

signals:
    void stateChanged(duoguac::GuacTunnel::State state);
    void uuidReceived(const QString& uuid);
    void instructionReceived(const duoguac::GuacInstruction& instruction);
    void linkQualityChanged(duoguac::SyncGovernor::LinkQuality quality);
    void syncAckReady(qint64 timestamp);
    void zombieDetected();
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
    void recordInboundActivity();
    void stopWatchdog();
    void onWatchdogTick();
    void sendInternalPing();
    void sendKeepAliveNop();
    void enqueueWireFrame(QString wire, OutboundPriority priority);
    void drainOutboundQueue();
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
    SyncGovernor syncGovernor_;
    QUrl currentUrl_;
    QString uuid_;
    State state_ = State::Closed;

    QTimer watchdogTimer_;
    QTimer outboundDrainTimer_;
    QElapsedTimer monoClock_;

    int receiveTimeoutMs_ = 15000;
    int unstableThresholdMs_ = 1500;
    int64_t lastInboundMonoMs_ = 0;
    int64_t lastSentPingMonoMs_ = 0;
    int64_t lastKeepAliveMonoMs_ = 0;
    qint64 lastSentPingEpochMs_ = 0;
    bool zombieEmitted_ = false;

    std::deque<QString> highOutboundQueue_;
    std::deque<QString> normalOutboundQueue_;
    std::deque<QString> bulkOutboundQueue_;
};

} // namespace duoguac
