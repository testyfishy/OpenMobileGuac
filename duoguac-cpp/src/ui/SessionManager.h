#pragma once

#include "core/CredentialStore.h"
#include "core/GuacAuthClient.h"
#include "core/GuacKeysyms.h"
#include "core/GuacModels.h"
#include "core/GuacStatus.h"
#include "core/GuacTlsPinStore.h"
#include "core/GuacTunnel.h"
#include "session/CursorClassifier.h"
#include "session/DamageTracker.h"
#include "session/GuacClient.h"
#include "session/InputCoalescer.h"
#include "session/PredictiveEcho.h"
#include "session/SyncGovernor.h"

#include <QElapsedTimer>
#include <QHash>
#include <QMap>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QSslCertificate>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <cstdint>
#include <optional>

namespace duoguac {

/**
 * Coordinates saved profiles, TLS certificate pins, REST auth, WebSocket tunnel,
 * GuacClient protocol state, InputCoalescer, SyncGovernor telemetry,
 * CursorClassifier, DamageTracker, PredictiveEcho, OS clipboard bridging,
 * and reconnect backoff.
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
    [[nodiscard]] GuacTunnel& tunnel() noexcept { return tunnel_; }
    [[nodiscard]] const GuacTunnel& tunnel() const noexcept { return tunnel_; }
    [[nodiscard]] GuacDisplay* display() noexcept { return &client_.display(); }

    [[nodiscard]] const QVector<ServerProfile>& profiles() const noexcept { return profiles_; }
    [[nodiscard]] const AuthSession& currentSession() const noexcept { return currentSession_; }
    [[nodiscard]] bool isLoggedIn() const noexcept { return !currentSession_.token.isEmpty(); }
    [[nodiscard]] ConnectionState connectionState() const noexcept { return state_; }
    [[nodiscard]] const QString& activeProfileId() const noexcept { return activeProfileId_; }
    [[nodiscard]] const ConnectionNode& activeConnection() const noexcept { return activeConnection_; }
    [[nodiscard]] QPointF remoteCursorPos() const noexcept { return remoteCursor_; }
    [[nodiscard]] SyncGovernor::LinkQuality linkQuality() const noexcept { return tunnel_.linkQuality(); }
    [[nodiscard]] CursorClassifier::CursorClass cursorClass() const noexcept { return cursorClass_; }

    // Smart-safe defaults (all ON by default, toggleable in Settings)
    void setSmartFollowEnabled(bool enabled);
    [[nodiscard]] bool isSmartFollowEnabled() const noexcept { return smartFollowEnabled_; }

    void setPredictiveEchoEnabled(bool enabled);
    [[nodiscard]] bool isPredictiveEchoEnabled() const noexcept { return predictiveEchoEnabled_; }
    void setEchoPasswordMode(bool enabled);
    [[nodiscard]] QString predictiveEchoText() const;

    void notifyUserPan();
    void notifyFramePresented(qint64 timestamp);
    void setGestureActive(bool active);
    void flushPendingInput();

    void addOrUpdateProfile(const ServerProfile& profile);
    void removeProfile(const QString& profileId);
    ServerProfile findOrCreateProfileForAddress(const QString& rawAddress);

    [[nodiscard]] bool hasSavedCredentials(const QString& profileId) const;
    [[nodiscard]] std::optional<SavedCredential> savedCredentials(const QString& profileId) const;
    void saveCredentials(const QString& profileId, const QString& username, const QString& password);
    void clearCredentials(const QString& profileId);

    void connectToServer(const ServerProfile& profile, bool forcePromptCredentials = false);
    void loginWithCredentials(
        const ServerProfile& profile,
        const QString& resolvedBaseUrl,
        const QString& username,
        const QString& password,
        bool saveCreds);
    void retryAfterTlsTrust();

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
    void resizeRemoteDisplay(const QSize& displayPixelSize);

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
    void serverProbing(const QString& message);
    void serverCredentialsRequired(
        const duoguac::ServerProfile& profile,
        const QString& resolvedBaseUrl,
        const QString& message);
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
    void linkQualityChanged(duoguac::SyncGovernor::LinkQuality quality);
    void cursorClassChanged(duoguac::CursorClassifier::CursorClass cursorClass);
    void ibeamClicked();
    void smartFollowTarget(const QPointF& remotePos);
    void predictiveEchoChanged(const QString& text);
    void pointerPositionChanged(const QPointF& remotePos);
    void remoteClipboardChanged(const QString& text);
    void connectionParametersRequired(const QStringList& names);

private:
    enum class PendingFlow {
        None,
        LegacyProbeAndLogin,
        ConnectToServer,
    };

    static QString tlsPinsFilePath();
    std::optional<ServerProfile> findProfileById(const QString& profileId) const;

    void setState(ConnectionState state, const QString& statusText = {});
    void dispatchCoalescedEvents(const QVector<InputCoalescer::EmittedEvent>& events);
    void emitPredictiveEchoIfChanged();
    void feedPredictiveEchoForKeysym(bool pressed, uint32_t keysym);
    [[nodiscard]] int64_t nowMonotonicMs() const noexcept;

    void probeNextCandidate(
        uint64_t opGen,
        const QString& profileId,
        const QStringList& candidates,
        int index,
        bool promptCredsFlow,
        bool forcePromptCreds,
        const QString& username,
        const QString& password,
        const QString& bestFailure);
    void performLogin(
        uint64_t opGen,
        const QString& profileId,
        const QString& baseUrl,
        const QMap<QString, QString>& fields,
        bool usedSavedCreds);
    void startTunnelConnect(bool preserveDisplayFrame = false);
    void scheduleReconnect(const QString& reason);

    GuacTlsPinStore pinStore_;
    CredentialStore credentialStore_;
    GuacAuthClient authClient_;
    GuacTunnel tunnel_;
    GuacClient client_;

    InputCoalescer inputCoalescer_;
    DamageTracker damageTracker_;
    PredictiveEcho predictiveEcho_;
    QElapsedTimer monoClock_;
    QTimer inputTickTimer_;
    QTimer echoTickTimer_;

    QVector<ServerProfile> profiles_;
    QString activeProfileId_;
    AuthSession currentSession_;
    ConnectionNode activeConnection_;
    QSize targetSize_{1280, 720};
    int targetDpi_ = 96;

    PendingFlow pendingFlow_ = PendingFlow::None;
    ServerProfile pendingProfile_;
    QString pendingPassword_;
    bool pendingForcePrompt_ = false;
    bool pendingSaveOnAuthSuccess_ = false;
    QString pendingAuthUsername_;
    QString pendingAuthPassword_;

    ConnectionState state_ = ConnectionState::Disconnected;
    bool userInitiatedDisconnect_ = false;
    int reconnectAttempts_ = 0;
    QTimer reconnectTimer_;

    QPointF remoteCursor_{0.0, 0.0};
    int buttonMask_ = 0;
    QString lastRemoteClipboard_;
    QHash<int, QVector<KeyEvent>> pendingPasteStreams_;

    CursorClassifier::CursorClass cursorClass_ = CursorClassifier::CursorClass::Unknown;
    bool smartFollowEnabled_ = true;
    bool predictiveEchoEnabled_ = true;
    QString lastEmittedEchoText_;
    bool ctrlDown_ = false;
    bool altDown_ = false;
    bool metaDown_ = false;

    uint64_t authOpGen_ = 0;
    bool destroying_ = false;
};

} // namespace duoguac
