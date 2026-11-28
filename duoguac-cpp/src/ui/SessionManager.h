#pragma once

#include "core/GuacAuthClient.h"
#include "core/GuacKeysyms.h"
#include "core/GuacModels.h"
#include "core/GuacStatus.h"
#include "core/GuacTlsPinStore.h"
#include "core/GuacTunnel.h"
#include "session/GuacClient.h"

#include <QMap>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QSslCertificate>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

namespace duoguac {

/**
 * Coordinates saved profiles, TLS certificate pins, REST auth, WebSocket tunnel,
 * GuacClient protocol state, OS clipboard bridging, and reconnect backoff.
 */
class SessionManager : public QObject {
    Q_OBJECT

public:
    enum class ConnectionState {
        Disconnected,
        Connecting,
        Connected,
        Reconnecting,
        Error,
    };
    Q_ENUM(ConnectionState)

    explicit SessionManager(QObject* parent = nullptr);
    ~SessionManager() override;

    [[nodiscard]] GuacClient& client() noexcept { return client_; }
    [[nodiscard]] const GuacClient& client() const noexcept { return client_; }
    [[nodiscard]] GuacDisplay* display() noexcept { return &client_.display(); }

    [[nodiscard]] const QVector<ServerProfile>& profiles() const noexcept { return profiles_; }
    [[nodiscard]] const AuthSession& currentSession() const noexcept { return currentSession_; }
    [[nodiscard]] bool isLoggedIn() const noexcept { return !currentSession_.token.isEmpty(); }
    [[nodiscard]] ConnectionState connectionState() const noexcept { return state_; }
    [[nodiscard]] const QString& activeProfileId() const noexcept { return activeProfileId_; }
    [[nodiscard]] QPointF remoteCursorPos() const noexcept { return remoteCursor_; }

    void addOrUpdateProfile(const ServerProfile& profile);
    void removeProfile(const QString& profileId);

    void probeAndLogin(const ServerProfile& profile, const QString& password);
    void submitExtraAuthFields(const QString& baseUrl, const QMap<QString, QString>& fields);
    void trustCertificate(const QString& hostKey, const QString& sha256Fingerprint);
    void refreshConnectionTrees();

    void connectToConnection(
        const ConnectionNode& node,
        const QSize& displayPixelSize,
        int displayDpi);
    void disconnectSession();
    void reconnectSession();

    void sendPointerDelta(qreal dx, qreal dy);
    void sendPointerAbsolute(int remoteX, int remoteY, int buttonMask);
    void sendMouseButton(int buttonBit, bool pressed);
    void sendMouseClick(int buttonBit);
    void sendWheel(int steps);
    void sendKeyEvent(bool pressed, uint32_t keysym);
    void sendKeyEvents(const QVector<KeyEvent>& events);
    void sendClipboardText(const QString& text, bool alsoPaste);
    void typeClipboardAsKeys(const QString& text);
    void sendRequiredParameters(const QMap<QString, QString>& values);
    void setAudioMuted(bool muted);

signals:
    void profilesChanged();
    void authSucceeded(const duoguac::AuthSession& session);
    void authFailed(const QString& message);
    void additionalCredentialsRequired(
        const QString& baseUrl,
        const QVector<duoguac::AuthField>& fields,
        const QString& message);
    void connectionTreesReady(
        const QVector<duoguac::ConnectionGroupNode>& trees,
        const QStringList& unavailableDataSources);
    void tlsCertificateUntrusted(
        const QString& hostKey,
        const QString& sha256Fingerprint,
        const QSslCertificate& certificate,
        bool isMismatch);

    void connectionStateChanged(duoguac::SessionManager::ConnectionState state, const QString& statusText);
    void pointerPositionChanged(const QPointF& remotePos);
    void remoteClipboardChanged(const QString& text);
    void connectionParametersRequired(const QStringList& names);

private:
    static QString tlsPinsFilePath();

    void setState(ConnectionState state, const QString& statusText = {});
    void probeNextCandidate(
        const QString& profileId,
        const QStringList& candidates,
        int index,
        const QString& username,
        const QString& password,
        const QString& bestFailure);
    void performLogin(
        const QString& profileId,
        const QString& baseUrl,
        const QMap<QString, QString>& fields);
    void startTunnelConnect();
    void scheduleReconnect(const QString& reason);

    GuacTlsPinStore pinStore_;
    GuacAuthClient authClient_;
    GuacTunnel tunnel_;
    GuacClient client_;

    QVector<ServerProfile> profiles_;
    QString activeProfileId_;
    AuthSession currentSession_;
    ConnectionNode activeConnection_;
    QSize targetSize_{1280, 720};
    int targetDpi_ = 96;

    ConnectionState state_ = ConnectionState::Disconnected;
    bool userInitiatedDisconnect_ = false;
    int reconnectAttempts_ = 0;
    QTimer reconnectTimer_;

    QPointF remoteCursor_{0.0, 0.0};
    int buttonMask_ = 0;
    QString lastRemoteClipboard_;
};

} // namespace duoguac
