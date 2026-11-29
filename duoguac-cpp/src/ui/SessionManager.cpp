#include "ui/SessionManager.h"

#include "core/GuacUrl.h"
#include "core/ProfileStore.h"
#include "session/GuacAudioPlayer.h"

#include <QClipboard>
#include <QDateTime>
#include <QDir>
#include <QGuiApplication>
#include <QPointer>
#include <QStandardPaths>
#include <QTimeZone>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <cmath>

namespace duoguac {

namespace {

constexpr int kMaxReconnectAttempts = 5;

QString hostPortKey(const QString& urlOrAddress)
{
    const QString norm = normalizeBaseUrl(urlOrAddress);
    if (!norm.isEmpty()) {
        const QUrl url(norm);
        const QString host = url.host().toLower();
        const int port = url.port(-1);
        if (!host.isEmpty()) {
            return (port > 0)
                ? QStringLiteral("%1:%2").arg(host).arg(port)
                : host;
        }
    }
    return urlOrAddress.trimmed().toLower();
}

} // namespace

SessionManager::SessionManager(QObject* parent)
    : QObject(parent)
    , authClient_(&pinStore_)
    , tunnel_(&pinStore_)
{
    pinStore_.load(tlsPinsFilePath());
    credentialStore_.load(CredentialStore::defaultFilePath());
    ProfileStore::load(ProfileStore::defaultFilePath(), profiles_);

    client_.attachTunnel(&tunnel_);

    reconnectTimer_.setSingleShot(true);
    connect(&reconnectTimer_, &QTimer::timeout, this, &SessionManager::reconnectSession);

    connect(&authClient_, &GuacAuthClient::tlsUntrusted, this, &SessionManager::tlsCertificateUntrusted);
    connect(&tunnel_, &GuacTunnel::tlsUntrusted, this, &SessionManager::tlsCertificateUntrusted);

    connect(&tunnel_, &GuacTunnel::stateChanged, this, [this](GuacTunnel::State st) {
        if (st == GuacTunnel::State::Connecting) {
            setState(ConnectionState::Connecting, QStringLiteral("Connecting to %1...").arg(activeConnection_.name));
        } else if (st == GuacTunnel::State::Unstable) {
            setState(ConnectionState::Connected, QStringLiteral("Connection unstable..."));
        } else if (st == GuacTunnel::State::Open && state_ == ConnectionState::Connected) {
            setState(ConnectionState::Connected, QStringLiteral("Connected: %1").arg(activeConnection_.name));
        }
    });

    connect(&tunnel_, &GuacTunnel::closedCleanly, this, [this]() {
        reconnectTimer_.stop();
        buttonMask_ = 0;
        if (destroying_) {
            return;
        }
        const QString msg = userInitiatedDisconnect_
            ? QStringLiteral("Disconnected")
            : QStringLiteral("Session ended by server");
        qInfo("Tunnel closed cleanly (userInitiated=%d)", userInitiatedDisconnect_ ? 1 : 0);
        setState(ConnectionState::Disconnected, msg);
    });

    connect(&tunnel_, &GuacTunnel::errorOccurred, this, [this](GuacStatusCode code, const QString& msg) {
        buttonMask_ = 0;
        if (destroying_) {
            return;
        }
        qWarning("Tunnel error code=%d msg=%s", static_cast<int>(code), qPrintable(msg));
        if (!userInitiatedDisconnect_ && isAutoReconnectable(code) && reconnectAttempts_ < kMaxReconnectAttempts) {
            scheduleReconnect(msg);
        } else {
            reconnectTimer_.stop();
            setState(ConnectionState::Error, msg);
        }
    });

    connect(&client_, &GuacClient::synced, this, [this](qint64) {
        if (!destroying_ && state_ != ConnectionState::Connected) {
            reconnectAttempts_ = 0;
            qInfo("Session connected: %s", qPrintable(activeConnection_.name));
            setState(ConnectionState::Connected, QStringLiteral("Connected: %1").arg(activeConnection_.name));
        }
    });

    connect(&client_, &GuacClient::parametersRequired, this, [this](const QStringList& names) {
        if (destroying_) {
            return;
        }
        qInfo("Device parameters required: %s", qPrintable(names.join(QStringLiteral(", "))));
        emit connectionParametersRequired(names);
    });

    connect(&client_, &GuacClient::clipboardTextReceived, this, [this](const QString& text) {
        if (destroying_) {
            return;
        }
        lastRemoteClipboard_ = text;
        if (QClipboard* cb = QGuiApplication::clipboard()) {
            cb->setText(text);
        }
        emit remoteClipboardChanged(text);
    });

    connect(&client_, &GuacClient::protocolError, this, [this](GuacStatusCode code, const QString& msg) {
        if (destroying_) {
            return;
        }
        if (!userInitiatedDisconnect_ && isAutoReconnectable(code) && reconnectAttempts_ < kMaxReconnectAttempts) {
            scheduleReconnect(msg);
        } else {
            setState(ConnectionState::Error, msg);
        }
    });
}

SessionManager::~SessionManager()
{
    destroying_ = true;
    ++authOpGen_;
    authClient_.abortAllRequests();
    reconnectTimer_.stop();
    userInitiatedDisconnect_ = true;
    tunnel_.disconnectFromServer();
}

QString SessionManager::tlsPinsFilePath()
{
    const QString baseDir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(baseDir).filePath(QStringLiteral("tls-pins.json"));
}

void SessionManager::setState(ConnectionState state, const QString& statusText)
{
    state_ = state;
    if (!destroying_) {
        emit connectionStateChanged(state_, statusText);
    }
}

void SessionManager::addOrUpdateProfile(const ServerProfile& profile)
{
    bool updated = false;
    for (ServerProfile& existing : profiles_) {
        if (existing.id == profile.id) {
            existing = profile;
            updated = true;
            break;
        }
    }
    if (!updated) {
        profiles_.append(profile);
    }
    ProfileStore::save(ProfileStore::defaultFilePath(), profiles_);
    emit profilesChanged();
}

void SessionManager::removeProfile(const QString& profileId)
{
    if (profileId == activeProfileId_) {
        ++authOpGen_;
        authClient_.abortAllRequests();
        if (state_ != ConnectionState::Disconnected || reconnectTimer_.isActive()) {
            disconnectSession();
        }
        activeProfileId_.clear();
        currentSession_ = {};
        activeConnection_ = {};
        pendingFlow_ = PendingFlow::None;
        pendingProfile_ = {};
        pendingPassword_.clear();
        pendingSaveOnAuthSuccess_ = false;
        pendingAuthUsername_.clear();
        pendingAuthPassword_.clear();
    }
    for (qsizetype i = 0; i < profiles_.size(); ++i) {
        if (profiles_.at(i).id == profileId) {
            profiles_.removeAt(i);
            break;
        }
    }
    credentialStore_.remove(profileId);
    credentialStore_.save(CredentialStore::defaultFilePath());
    ProfileStore::save(ProfileStore::defaultFilePath(), profiles_);
    emit profilesChanged();
}

std::optional<ServerProfile> SessionManager::findProfileById(const QString& profileId) const
{
    for (const ServerProfile& p : profiles_) {
        if (p.id == profileId) {
            return p;
        }
    }
    return std::nullopt;
}

ServerProfile SessionManager::findOrCreateProfileForAddress(const QString& rawAddress)
{
    const QString trimmed = rawAddress.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    const QString targetKey = hostPortKey(trimmed);
    const QUrl typedUrl(normalizeBaseUrl(trimmed));
    const QString typedPath = typedUrl.isValid() ? typedUrl.path() : QString();

    for (ServerProfile& existing : profiles_) {
        if (hostPortKey(existing.baseUrl) == targetKey) {
            // Update stored address only when the user specified a concrete custom non-root path
            // (or explicit scheme) that differs from an unprobed entry.
            if (!typedPath.isEmpty() && typedPath != QLatin1String("/") && !existing.baseUrl.contains(typedPath)) {
                existing.baseUrl = trimmed;
                ProfileStore::save(ProfileStore::defaultFilePath(), profiles_);
                emit profilesChanged();
            }
            return existing;
        }
    }

    ServerProfile created;
    created.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    created.name = targetKey;
    created.baseUrl = trimmed;
    created.rememberPassword = false;
    created.createdAtMs = QDateTime::currentMSecsSinceEpoch();
    addOrUpdateProfile(created);
    return created;
}

bool SessionManager::hasSavedCredentials(const QString& profileId) const
{
    return credentialStore_.contains(profileId);
}

std::optional<SavedCredential> SessionManager::savedCredentials(const QString& profileId) const
{
    return credentialStore_.get(profileId);
}

void SessionManager::saveCredentials(
    const QString& profileId,
    const QString& username,
    const QString& password)
{
    if (profileId.isEmpty()) {
        return;
    }
    credentialStore_.set(profileId, SavedCredential{username, password});
    credentialStore_.save(CredentialStore::defaultFilePath());

    for (ServerProfile& p : profiles_) {
        if (p.id == profileId) {
            p.username = username;
            p.rememberPassword = true;
            ProfileStore::save(ProfileStore::defaultFilePath(), profiles_);
            emit profilesChanged();
            break;
        }
    }
}

void SessionManager::clearCredentials(const QString& profileId)
{
    if (profileId.isEmpty()) {
        return;
    }
    credentialStore_.remove(profileId);
    credentialStore_.save(CredentialStore::defaultFilePath());

    for (ServerProfile& p : profiles_) {
        if (p.id == profileId) {
            p.rememberPassword = false;
            ProfileStore::save(ProfileStore::defaultFilePath(), profiles_);
            emit profilesChanged();
            break;
        }
    }
}

void SessionManager::connectToServer(const ServerProfile& profile, bool forcePromptCredentials)
{
    ++authOpGen_;
    authClient_.abortAllRequests();

    const QStringList candidates = autoProbeCandidates(profile.baseUrl);
    if (candidates.isEmpty()) {
        emit authFailed(QStringLiteral("Invalid server address: %1").arg(profile.baseUrl));
        return;
    }

    if (!activeProfileId_.isEmpty() && profile.id != activeProfileId_) {
        if (state_ != ConnectionState::Disconnected || reconnectTimer_.isActive()) {
            disconnectSession();
        }
        currentSession_ = {};
        activeConnection_ = {};
    }

    activeProfileId_ = profile.id;
    pendingFlow_ = PendingFlow::ConnectToServer;
    pendingProfile_ = profile;
    pendingPassword_.clear();
    pendingForcePrompt_ = forcePromptCredentials;
    pendingSaveOnAuthSuccess_ = false;
    pendingAuthUsername_.clear();
    pendingAuthPassword_.clear();

    const QString displayHost = profile.name.isEmpty() ? profile.baseUrl : profile.name;
    qInfo("Probing server: %s", qPrintable(displayHost));
    emit serverProbing(QStringLiteral("Connecting to %1...").arg(displayHost));

    probeNextCandidate(
        authOpGen_,
        profile.id,
        candidates,
        0,
        true,
        forcePromptCredentials,
        {},
        {},
        {});
}

void SessionManager::loginWithCredentials(
    const ServerProfile& profile,
    const QString& resolvedBaseUrl,
    const QString& username,
    const QString& password,
    bool saveCreds)
{
    ++authOpGen_;
    authClient_.abortAllRequests();

    activeProfileId_ = profile.id;
    pendingSaveOnAuthSuccess_ = saveCreds;
    pendingAuthUsername_ = username;
    pendingAuthPassword_ = password;

    performLogin(
        authOpGen_,
        profile.id,
        resolvedBaseUrl,
        {
            {QStringLiteral("username"), username},
            {QStringLiteral("password"), password},
        },
        false);
}

void SessionManager::retryAfterTlsTrust()
{
    if (pendingFlow_ == PendingFlow::ConnectToServer && !pendingProfile_.baseUrl.isEmpty()) {
        connectToServer(pendingProfile_, pendingForcePrompt_);
    } else if (pendingFlow_ == PendingFlow::LegacyProbeAndLogin && !pendingProfile_.baseUrl.isEmpty()) {
        probeAndLogin(pendingProfile_, pendingPassword_);
    }
}

void SessionManager::probeAndLogin(const ServerProfile& profile, const QString& password)
{
    ++authOpGen_;
    authClient_.abortAllRequests();

    const QStringList candidates = autoProbeCandidates(profile.baseUrl);
    if (candidates.isEmpty()) {
        emit authFailed(QStringLiteral("Invalid server URL: %1").arg(profile.baseUrl));
        return;
    }

    if (!activeProfileId_.isEmpty() && profile.id != activeProfileId_) {
        if (state_ != ConnectionState::Disconnected || reconnectTimer_.isActive()) {
            disconnectSession();
        }
        currentSession_ = {};
        activeConnection_ = {};
    }

    activeProfileId_ = profile.id;
    pendingFlow_ = PendingFlow::LegacyProbeAndLogin;
    pendingProfile_ = profile;
    pendingPassword_ = password;
    pendingForcePrompt_ = false;
    pendingSaveOnAuthSuccess_ = false;
    pendingAuthUsername_.clear();
    pendingAuthPassword_.clear();

    probeNextCandidate(
        authOpGen_,
        profile.id,
        candidates,
        0,
        false,
        false,
        profile.username,
        password,
        {});
}

void SessionManager::probeNextCandidate(
    uint64_t opGen,
    const QString& profileId,
    const QStringList& candidates,
    int index,
    bool promptCredsFlow,
    bool forcePromptCreds,
    const QString& username,
    const QString& password,
    const QString& bestFailure)
{
    if (destroying_ || opGen != authOpGen_) {
        return;
    }
    if (index >= candidates.size()) {
        emit authFailed(bestFailure.isEmpty() ? QStringLiteral("Server unreachable") : bestFailure);
        return;
    }

    const QString candidate = candidates.at(index);
    QPointer<SessionManager> self(this);
    authClient_.probeServer(
        candidate,
        [self, opGen, profileId, candidates, index, promptCredsFlow, forcePromptCreds, username, password, bestFailure](
            const GuacAuthClient::ProbeResult& res) {
            if (!self || self->destroying_ || opGen != self->authOpGen_) {
                return;
            }
            if (res.ok) {
                ServerProfile updatedProfile = self->findProfileById(profileId).value_or(self->pendingProfile_);
                for (ServerProfile& p : self->profiles_) {
                    if (p.id == profileId && p.baseUrl != res.baseUrl) {
                        p.baseUrl = res.baseUrl;
                        ProfileStore::save(ProfileStore::defaultFilePath(), self->profiles_);
                        emit self->profilesChanged();
                        updatedProfile = p;
                        break;
                    }
                }
                if (updatedProfile.id == profileId) {
                    updatedProfile.baseUrl = res.baseUrl;
                    self->pendingProfile_ = updatedProfile;
                }

                if (promptCredsFlow) {
                    const auto saved = self->credentialStore_.get(profileId);
                    if (!forcePromptCreds && saved.has_value()) {
                        self->pendingSaveOnAuthSuccess_ = false;
                        self->pendingAuthUsername_ = saved->username;
                        self->pendingAuthPassword_ = saved->password;
                        self->performLogin(
                            opGen,
                            profileId,
                            res.baseUrl,
                            {
                                {QStringLiteral("username"), saved->username},
                                {QStringLiteral("password"), saved->password},
                            },
                            true);
                    } else {
                        emit self->serverCredentialsRequired(updatedProfile, res.baseUrl, {});
                    }
                    return;
                }

                self->performLogin(
                    opGen,
                    profileId,
                    res.baseUrl,
                    {
                        {QStringLiteral("username"), username},
                        {QStringLiteral("password"), password},
                    },
                    false);
                return;
            }

            if (res.tlsFailed) {
                self->setState(
                    ConnectionState::Disconnected,
                    QStringLiteral("TLS verification required for %1").arg(res.baseUrl));
                return;
            }

            int nextIndex = index + 1;
            if (res.httpStatus == 0) {
                const QUrl failedUrl(candidates.at(index));
                while (nextIndex < candidates.size()) {
                    const QUrl nextUrl(candidates.at(nextIndex));
                    if (nextUrl.scheme() == failedUrl.scheme()
                        && nextUrl.host().compare(failedUrl.host(), Qt::CaseInsensitive) == 0
                        && nextUrl.port(nextUrl.scheme() == QLatin1String("https") ? 443 : 80)
                            == failedUrl.port(failedUrl.scheme() == QLatin1String("https") ? 443 : 80)) {
                        ++nextIndex;
                        continue;
                    }
                    break;
                }
            }

            const QString nextFailure = bestFailure.isEmpty() ? res.errorMessage : bestFailure;
            self->probeNextCandidate(
                opGen,
                profileId,
                candidates,
                nextIndex,
                promptCredsFlow,
                forcePromptCreds,
                username,
                password,
                nextFailure);
        });
}

void SessionManager::performLogin(
    uint64_t opGen,
    const QString& profileId,
    const QString& baseUrl,
    const QMap<QString, QString>& fields,
    bool usedSavedCreds)
{
    if (destroying_ || opGen != authOpGen_) {
        return;
    }
    QPointer<SessionManager> self(this);
    authClient_.login(
        baseUrl,
        fields,
        [self, opGen, profileId, baseUrl, usedSavedCreds](const GuacAuthClient::LoginResult& res) {
            if (!self || self->destroying_ || opGen != self->authOpGen_) {
                return;
            }
            if (res.ok) {
                qInfo("Resolved auth base URL: %s (authSucceeded follows login)", qPrintable(res.session.baseUrl));
                self->activeProfileId_ = profileId;
                self->currentSession_ = res.session;
                if (self->pendingSaveOnAuthSuccess_) {
                    self->saveCredentials(profileId, self->pendingAuthUsername_, self->pendingAuthPassword_);
                }
                self->pendingSaveOnAuthSuccess_ = false;
                self->pendingAuthPassword_.clear();
                emit self->authSucceeded(self->currentSession_);
                if (!self || self->destroying_ || opGen != self->authOpGen_) {
                    return;
                }
                self->refreshConnectionTrees();
                return;
            }

            if (res.apiError && res.apiError->type == QLatin1String("INSUFFICIENT_CREDENTIALS")) {
                emit self->additionalCredentialsRequired(
                    baseUrl,
                    res.apiError->expected,
                    res.apiError->message);
                return;
            }

            const bool rejectedCreds = (res.httpStatus == 401 || res.httpStatus == 403)
                || (res.apiError
                    && (res.apiError->type == QLatin1String("INVALID_CREDENTIALS")
                        || res.apiError->type == QLatin1String("PERMISSION_DENIED")));
            if (usedSavedCreds && rejectedCreds) {
                self->pendingSaveOnAuthSuccess_ = false;
                self->pendingAuthPassword_.clear();
                const ServerProfile profile = self->findProfileById(profileId).value_or(self->pendingProfile_);
                emit self->serverCredentialsRequired(
                    profile,
                    baseUrl,
                    QStringLiteral("Saved credentials were rejected. Please sign in again."));
                return;
            }

            self->pendingSaveOnAuthSuccess_ = false;
            self->pendingAuthPassword_.clear();
            const QString failMsg = res.errorMessage.isEmpty() ? QStringLiteral("Sign-in failed") : res.errorMessage;
            qWarning("Auth failed on %s: %s", qPrintable(baseUrl), qPrintable(failMsg));
            emit self->authFailed(failMsg);
        });
}

void SessionManager::submitExtraAuthFields(const QString& baseUrl, const QMap<QString, QString>& fields)
{
    ++authOpGen_;
    authClient_.abortAllRequests();
    performLogin(authOpGen_, activeProfileId_, baseUrl, fields, false);
}

void SessionManager::trustCertificate(const QString& hostKey, const QString& sha256Fingerprint)
{
    pinStore_.trust(hostKey, sha256Fingerprint);
    pinStore_.save(tlsPinsFilePath());
}

void SessionManager::refreshConnectionTrees()
{
    if (destroying_ || currentSession_.token.isEmpty()) {
        return;
    }
    QPointer<SessionManager> self(this);
    const uint64_t opGen = authOpGen_;
    authClient_.fetchConnectionTrees(
        currentSession_,
        [self, opGen](const GuacAuthClient::TreesResult& res) {
            if (!self || self->destroying_ || opGen != self->authOpGen_) {
                return;
            }
            if (res.sessionExpired) {
                emit self->authFailed(QStringLiteral("Server sign-in expired. Please sign in again."));
                return;
            }
            if (!res.ok && res.trees.isEmpty()) {
                emit self->authFailed(res.errorMessage);
                return;
            }
            emit self->connectionTreesReady(res.trees, res.unavailableDataSources);
        });
}

void SessionManager::connectToConnection(
    const ConnectionNode& node,
    const QSize& displayPixelSize,
    int displayDpi)
{
    if (currentSession_.token.isEmpty()) {
        qWarning("connectToConnection ignored: not signed in");
        setState(ConnectionState::Error, QStringLiteral("Sign in to a server first"));
        return;
    }

    qInfo("Connecting to device '%s' (protocol=%s, id=%s)",
        qPrintable(node.name),
        qPrintable(node.protocol),
        qPrintable(node.identifier));
    activeConnection_ = node;
    targetSize_ = displayPixelSize.isEmpty() ? QSize(1280, 720) : displayPixelSize;
    targetDpi_ = std::max(72, displayDpi);
    reconnectAttempts_ = 0;
    userInitiatedDisconnect_ = false;
    reconnectTimer_.stop();

    startTunnelConnect();
}

void SessionManager::startTunnelConnect()
{
    buttonMask_ = 0;
    remoteCursor_ = QPointF(0.0, 0.0);
    client_.reset();

    ConnectParams params;
    params.authToken = currentSession_.token;
    params.dataSource = activeConnection_.dataSource;
    params.identifier = activeConnection_.identifier;
    params.type = QStringLiteral("c");
    params.width = targetSize_.width();
    params.height = targetSize_.height();
    params.dpi = targetDpi_;
    params.timezone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    params.audioMimetypes = GuacAudioPlayer::supportedBaseMimetypes();
    params.imageMimetypes = GuacClient::supportedImageMimetypes();

    setState(ConnectionState::Connecting, QStringLiteral("Connecting to %1...").arg(activeConnection_.name));
    tunnel_.connectToServer(currentSession_.baseUrl, params);
}

void SessionManager::disconnectSession()
{
    qInfo("Disconnecting active session (%s)", qPrintable(activeConnection_.name));
    reconnectTimer_.stop();
    userInitiatedDisconnect_ = true;
    buttonMask_ = 0;
    tunnel_.disconnectFromServer();
    client_.reset();
    setState(ConnectionState::Disconnected, QStringLiteral("Disconnected"));
}

void SessionManager::reconnectSession()
{
    if (currentSession_.token.isEmpty() || activeConnection_.identifier.isEmpty()) {
        return;
    }
    userInitiatedDisconnect_ = false;
    startTunnelConnect();
}

void SessionManager::resizeRemoteDisplay(const QSize& displayPixelSize)
{
    if (displayPixelSize.isEmpty()) {
        return;
    }
    targetSize_ = displayPixelSize;
    if (!destroying_ && state_ == ConnectionState::Connected) {
        client_.sendSize(targetSize_.width(), targetSize_.height());
    }
}

void SessionManager::scheduleReconnect(const QString& reason)
{
    ++reconnectAttempts_;
    const int delaySec = std::min(15, 1 << std::min(4, reconnectAttempts_ - 1));
    setState(
        ConnectionState::Reconnecting,
        QStringLiteral("%1 — reconnecting in %2 s (%3/%4)")
            .arg(reason)
            .arg(delaySec)
            .arg(reconnectAttempts_)
            .arg(kMaxReconnectAttempts));
    reconnectTimer_.start(delaySec * 1000);
}

void SessionManager::sendPointerDelta(qreal dx, qreal dy)
{
    const QSize dispSize = client_.display().size();
    const qreal maxX = dispSize.width() > 0 ? static_cast<qreal>(dispSize.width() - 1) : 4096.0;
    const qreal maxY = dispSize.height() > 0 ? static_cast<qreal>(dispSize.height() - 1) : 4096.0;

    remoteCursor_.setX(std::clamp(remoteCursor_.x() + dx, 0.0, maxX));
    remoteCursor_.setY(std::clamp(remoteCursor_.y() + dy, 0.0, maxY));

    const int rx = static_cast<int>(std::round(remoteCursor_.x()));
    const int ry = static_cast<int>(std::round(remoteCursor_.y()));
    client_.display().showCursor(true);
    client_.display().moveCursor(rx, ry);
    client_.sendMouseState(rx, ry, buttonMask_);
    emit pointerPositionChanged(remoteCursor_);
}

void SessionManager::sendPointerAbsolute(int remoteX, int remoteY, int buttonMask)
{
    remoteCursor_ = QPointF(remoteX, remoteY);
    buttonMask_ = buttonMask;
    client_.display().showCursor(true);
    client_.display().moveCursor(remoteX, remoteY);
    client_.sendMouseState(remoteX, remoteY, buttonMask_);
    emit pointerPositionChanged(remoteCursor_);
}

void SessionManager::sendMouseButton(int buttonBit, bool pressed)
{
    if (pressed) {
        buttonMask_ |= buttonBit;
    } else {
        buttonMask_ &= ~buttonBit;
    }
    const int rx = static_cast<int>(std::round(remoteCursor_.x()));
    const int ry = static_cast<int>(std::round(remoteCursor_.y()));
    client_.sendMouseState(rx, ry, buttonMask_);
}

void SessionManager::sendMouseClick(int buttonBit)
{
    sendMouseButton(buttonBit, true);
    sendMouseButton(buttonBit, false);
}

void SessionManager::sendWheel(int steps)
{
    if (steps == 0) {
        return;
    }
    const int bit = (steps > 0) ? 8 : 16;
    const int count = std::abs(steps);
    const int rx = static_cast<int>(std::round(remoteCursor_.x()));
    const int ry = static_cast<int>(std::round(remoteCursor_.y()));

    for (int i = 0; i < count; ++i) {
        client_.sendMouseState(rx, ry, buttonMask_ | bit);
        client_.sendMouseState(rx, ry, buttonMask_);
    }
}

void SessionManager::sendKeyEvent(bool pressed, uint32_t keysym)
{
    client_.sendKeyEvent(pressed, keysym);
}

void SessionManager::sendKeyEvents(const QVector<KeyEvent>& events)
{
    client_.sendKeyEvents(events);
}

void SessionManager::sendClipboardText(const QString& text, bool alsoPaste)
{
    if (text == lastRemoteClipboard_ && !alsoPaste) {
        return;
    }
    client_.sendClipboardText(text);
    if (alsoPaste) {
        const QString proto = activeConnection_.protocol.toLower();
        const bool isTerminal = (proto == QLatin1String("ssh")
            || proto == QLatin1String("telnet")
            || proto == QLatin1String("kubernetes"));
        const QVector<KeyEvent> pasteEvents = buildChordEvents(true, false, isTerminal, false, 0, U'v');
        QPointer<SessionManager> self(this);
        QTimer::singleShot(150, this, [self, pasteEvents]() {
            if (self && !self->destroying_ && self->state_ == ConnectionState::Connected) {
                self->client_.sendKeyEvents(pasteEvents);
            }
        });
    }
}

void SessionManager::typeClipboardAsKeys(const QString& text)
{
    client_.sendKeyEvents(buildTextEvents(text));
}

void SessionManager::sendRequiredParameters(const QMap<QString, QString>& values)
{
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        client_.sendArgumentValue(it.key(), it.value());
    }
}

void SessionManager::setAudioMuted(bool muted)
{
    client_.setAudioMuted(muted);
}

} // namespace duoguac
