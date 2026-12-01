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
constexpr int kInputCoalesceIntervalMs = 16;
constexpr int kEchoTickIntervalMs = 250;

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

bool hasSensitiveParam(const QStringList& names)
{
    for (const QString& name : names) {
        if (name.contains(QLatin1String("password"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("passphrase"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("passcode"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("pin"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("secret"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("token"), Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

QString keysymToEchoKeyName(uint32_t keysym)
{
    switch (keysym) {
    case keysym::BackSpace:
        return QStringLiteral("Backspace");
    case keysym::Tab:
        return QStringLiteral("Tab");
    case keysym::Return:
        return QStringLiteral("Enter");
    case keysym::Escape:
        return QStringLiteral("Escape");
    case keysym::ControlL:
    case keysym::ControlR:
        return QStringLiteral("Control");
    case keysym::AltL:
    case keysym::AltR:
    case keysym::IsoLevel3Shift:
        return QStringLiteral("Alt");
    case keysym::SuperL:
    case keysym::SuperR:
    case keysym::MetaL:
    case keysym::MetaR:
        return QStringLiteral("Meta");
    default:
        break;
    }

    if (keysym >= 0x20u && keysym <= 0x7Eu) {
        return QString(QChar(static_cast<char16_t>(keysym)));
    }
    if (keysym >= 0xA0u && keysym <= 0xFFu) {
        return QString(QChar(static_cast<char16_t>(keysym)));
    }
    if ((keysym & 0xFF000000u) == 0x01000000u) {
        const uint32_t cp = keysym & 0x00FFFFFFu;
        if (cp >= 0x20u && cp != 0x7Fu && cp <= 0x10FFFFu) {
            return QString::fromUcs4(reinterpret_cast<const char32_t*>(&cp), 1);
        }
    }
    return {};
}

} // namespace

SessionManager::SessionManager(QObject* parent)
    : QObject(parent)
    , authClient_(&pinStore_)
    , tunnel_(&pinStore_)
{
    monoClock_.start();

    pinStore_.load(tlsPinsFilePath());
    credentialStore_.load(CredentialStore::defaultFilePath());
    ProfileStore::load(ProfileStore::defaultFilePath(), profiles_);

    client_.attachTunnel(&tunnel_);

    reconnectTimer_.setSingleShot(true);
    connect(&reconnectTimer_, &QTimer::timeout, this, &SessionManager::reconnectSession);

    inputTickTimer_.setSingleShot(true);
    inputTickTimer_.setInterval(kInputCoalesceIntervalMs);
    connect(&inputTickTimer_, &QTimer::timeout, this, &SessionManager::flushPendingInput);

    echoTickTimer_.setSingleShot(false);
    echoTickTimer_.setInterval(kEchoTickIntervalMs);
    connect(&echoTickTimer_, &QTimer::timeout, this, [this]() {
        predictiveEcho_.tick(nowMonotonicMs());
        emitPredictiveEchoIfChanged();
    });

    connect(&authClient_, &GuacAuthClient::tlsUntrusted, this, &SessionManager::tlsCertificateUntrusted);
    connect(&tunnel_, &GuacTunnel::tlsUntrusted, this, &SessionManager::tlsCertificateUntrusted);

    connect(&tunnel_, &GuacTunnel::linkQualityChanged, this, [this](SyncGovernor::LinkQuality quality) {
        if (destroying_) {
            return;
        }
        predictiveEcho_.setRtt(quality.srttMs);
        emit linkQualityChanged(quality);
    });

    connect(&tunnel_, &GuacTunnel::zombieDetected, this, [this]() {
        if (destroying_ || userInitiatedDisconnect_) {
            return;
        }
        qWarning("Zombie tunnel detected (<3s liveness probe timed out) — proactively recovering");
        buttonMask_ = 0;
        inputCoalescer_.reset();
        tunnel_.closeSilently();
        if (reconnectAttempts_ < kMaxReconnectAttempts) {
            scheduleReconnect(QStringLiteral("Connection stalled"));
        } else {
            setState(ConnectionState::Error, QStringLiteral("Connection timed out"));
        }
    });

    connect(&tunnel_, &GuacTunnel::stateChanged, this, [this](GuacTunnel::State st) {
        if (st == GuacTunnel::State::Connecting) {
            if (state_ != ConnectionState::Reconnecting) {
                setState(ConnectionState::Connecting, QStringLiteral("Connecting to %1...").arg(activeConnection_.name));
            }
        } else if (st == GuacTunnel::State::Unstable) {
            setState(ConnectionState::Connected, QStringLiteral("Connection unstable..."));
        } else if (st == GuacTunnel::State::Open && state_ == ConnectionState::Connected) {
            setState(ConnectionState::Connected, QStringLiteral("Connected: %1").arg(activeConnection_.name));
        }
    });

    connect(&tunnel_, &GuacTunnel::closedCleanly, this, [this]() {
        reconnectTimer_.stop();
        buttonMask_ = 0;
        inputCoalescer_.reset();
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
        inputCoalescer_.reset();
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

    connect(
        &client_.display(),
        &GuacDisplay::cursorClassified,
        this,
        [this](CursorClassifier::CursorClass cls, double) {
            if (destroying_) {
                return;
            }
            if (cursorClass_ != cls) {
                cursorClass_ = cls;
                emit cursorClassChanged(cursorClass_);
            }
        });

    connect(
        &client_.display(),
        &GuacDisplay::frameReadyWithDamage,
        this,
        [this](qint64, const QVector<QRect>& rects) {
            if (destroying_) {
                return;
            }
            const int64_t now = nowMonotonicMs();
            const DamageTracker::FollowResult follow = damageTracker_.onFrameDamage(now, rects);
            const bool localized = follow.shouldFollow
                || follow.reason == DamageTracker::Reason::UserPanCooldown;

            if (predictiveEchoEnabled_) {
                predictiveEcho_.onSync(now, localized);
                emitPredictiveEchoIfChanged();
            }

            if (smartFollowEnabled_ && follow.shouldFollow
                && follow.targetX.has_value() && follow.targetY.has_value()) {
                emit smartFollowTarget(QPointF(*follow.targetX, *follow.targetY));
            }
        });

    connect(
        &client_,
        &GuacClient::clipboardStreamFinished,
        this,
        [this](int streamIndex, bool) {
            const auto it = pendingPasteStreams_.find(streamIndex);
            if (it == pendingPasteStreams_.end()) {
                return;
            }
            const QVector<KeyEvent> pasteEvents = it.value();
            pendingPasteStreams_.erase(it);
            if (!destroying_ && state_ == ConnectionState::Connected) {
                client_.sendKeyEvents(pasteEvents);
            }
        });

    connect(&client_, &GuacClient::parametersRequired, this, [this](const QStringList& names) {
        if (destroying_) {
            return;
        }
        if (hasSensitiveParam(names)) {
            setEchoPasswordMode(true);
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
    inputTickTimer_.stop();
    echoTickTimer_.stop();
    userInitiatedDisconnect_ = true;
    tunnel_.disconnectFromServer();
}

int64_t SessionManager::nowMonotonicMs() const noexcept
{
    return static_cast<int64_t>(monoClock_.elapsed());
}

void SessionManager::setSmartFollowEnabled(bool enabled)
{
    smartFollowEnabled_ = enabled;
}

void SessionManager::setPredictiveEchoEnabled(bool enabled)
{
    predictiveEchoEnabled_ = enabled;
    if (!enabled) {
        predictiveEcho_.reset();
        predictiveEcho_.setRtt(tunnel_.linkQuality().srttMs);
        echoTickTimer_.stop();
        emitPredictiveEchoIfChanged();
    }
}

void SessionManager::setEchoPasswordMode(bool enabled)
{
    predictiveEcho_.setPasswordMode(enabled);
    emitPredictiveEchoIfChanged();
}

QString SessionManager::predictiveEchoText() const
{
    return predictiveEchoEnabled_ ? predictiveEcho_.predictedText() : QString();
}

void SessionManager::notifyUserPan()
{
    damageTracker_.onUserPan(nowMonotonicMs());
}

void SessionManager::notifyFramePresented(qint64 timestamp)
{
    client_.notifyFramePresented(timestamp);
}

void SessionManager::setGestureActive(bool active)
{
    client_.setGestureActive(active);
}

void SessionManager::emitPredictiveEchoIfChanged()
{
    const QString next = predictiveEchoEnabled_ ? predictiveEcho_.predictedText() : QString();
    if (next.isEmpty()) {
        echoTickTimer_.stop();
    } else if (!echoTickTimer_.isActive()) {
        echoTickTimer_.start();
    }
    if (next != lastEmittedEchoText_) {
        lastEmittedEchoText_ = next;
        if (!destroying_) {
            emit predictiveEchoChanged(next);
        }
    }
}

void SessionManager::feedPredictiveEchoForKeysym(bool pressed, uint32_t keysym)
{
    if (keysym == keysym::ControlL || keysym == keysym::ControlR) {
        ctrlDown_ = pressed;
    } else if (keysym == keysym::AltL || keysym == keysym::AltR || keysym == keysym::IsoLevel3Shift) {
        altDown_ = pressed;
    } else if (keysym == keysym::SuperL || keysym == keysym::SuperR
        || keysym == keysym::MetaL || keysym == keysym::MetaR) {
        metaDown_ = pressed;
    }

    if (!pressed || !predictiveEchoEnabled_) {
        return;
    }

    const QString keyName = keysymToEchoKeyName(keysym);
    if (keyName.isEmpty()) {
        return;
    }

    predictiveEcho_.onKey(
        nowMonotonicMs(),
        keyName,
        PredictiveEcho::Modifiers{ctrlDown_, altDown_, metaDown_});
    emitPredictiveEchoIfChanged();
}

void SessionManager::dispatchCoalescedEvents(const QVector<InputCoalescer::EmittedEvent>& events)
{
    for (const InputCoalescer::EmittedEvent& ev : events) {
        if (ev.kind == InputCoalescer::EmittedEvent::Kind::Mouse) {
            client_.sendMouseState(ev.x, ev.y, ev.buttonMask);
        } else {
            client_.sendKeyEvent(ev.pressed, ev.keysym);
        }
    }
}

void SessionManager::flushPendingInput()
{
    QVector<InputCoalescer::EmittedEvent> emitted;
    inputCoalescer_.flushTick(emitted);
    if (!emitted.isEmpty()) {
        dispatchCoalescedEvents(emitted);
    }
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

    startTunnelConnect(false);
}

void SessionManager::startTunnelConnect(bool preserveDisplayFrame)
{
    buttonMask_ = 0;
    remoteCursor_ = QPointF(0.0, 0.0);
    inputCoalescer_.reset();
    damageTracker_.reset();
    predictiveEcho_.reset();
    pendingPasteStreams_.clear();
    ctrlDown_ = false;
    altDown_ = false;
    metaDown_ = false;
    emitPredictiveEchoIfChanged();

    if (!preserveDisplayFrame) {
        client_.reset();
    } else {
        client_.display().cancelPending();
    }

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

    if (!preserveDisplayFrame) {
        setState(ConnectionState::Connecting, QStringLiteral("Connecting to %1...").arg(activeConnection_.name));
    }
    tunnel_.connectToServer(currentSession_.baseUrl, params);
}

void SessionManager::disconnectSession()
{
    qInfo("Disconnecting active session (%s)", qPrintable(activeConnection_.name));
    reconnectTimer_.stop();
    inputTickTimer_.stop();
    echoTickTimer_.stop();
    userInitiatedDisconnect_ = true;
    buttonMask_ = 0;
    inputCoalescer_.reset();
    damageTracker_.reset();
    predictiveEcho_.reset();
    pendingPasteStreams_.clear();
    ctrlDown_ = false;
    altDown_ = false;
    metaDown_ = false;
    emitPredictiveEchoIfChanged();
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
    startTunnelConnect(true);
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

    QVector<InputCoalescer::EmittedEvent> emitted;
    inputCoalescer_.enqueueMouse(rx, ry, buttonMask_, emitted);
    if (!emitted.isEmpty()) {
        dispatchCoalescedEvents(emitted);
    } else if (inputCoalescer_.hasPendingMove() && !inputTickTimer_.isActive()) {
        inputTickTimer_.start();
    }
    emit pointerPositionChanged(remoteCursor_);
}

void SessionManager::sendPointerAbsolute(int remoteX, int remoteY, int buttonMask)
{
    const bool leftPressedEdge = ((buttonMask & 1) != 0) && ((buttonMask_ & 1) == 0);
    const bool anyPressedEdge = (buttonMask != buttonMask_) && (buttonMask != 0);

    remoteCursor_ = QPointF(remoteX, remoteY);
    buttonMask_ = buttonMask;
    client_.display().showCursor(true);
    client_.display().moveCursor(remoteX, remoteY);

    if (anyPressedEdge && predictiveEchoEnabled_) {
        predictiveEcho_.onClick(nowMonotonicMs());
        emitPredictiveEchoIfChanged();
    }
    if (leftPressedEdge && cursorClass_ == CursorClassifier::CursorClass::IBeam) {
        emit ibeamClicked();
    }

    QVector<InputCoalescer::EmittedEvent> emitted;
    inputCoalescer_.enqueueMouse(remoteX, remoteY, buttonMask_, emitted);
    if (!emitted.isEmpty()) {
        dispatchCoalescedEvents(emitted);
    } else if (inputCoalescer_.hasPendingMove() && !inputTickTimer_.isActive()) {
        inputTickTimer_.start();
    }
    emit pointerPositionChanged(remoteCursor_);
}

void SessionManager::sendMouseButton(int buttonBit, bool pressed)
{
    const bool leftPressedEdge = pressed && ((buttonBit & 1) != 0) && ((buttonMask_ & 1) == 0);
    if (pressed) {
        buttonMask_ |= buttonBit;
        if (predictiveEchoEnabled_) {
            predictiveEcho_.onClick(nowMonotonicMs());
            emitPredictiveEchoIfChanged();
        }
    } else {
        buttonMask_ &= ~buttonBit;
    }

    if (leftPressedEdge && cursorClass_ == CursorClassifier::CursorClass::IBeam) {
        emit ibeamClicked();
    }

    const int rx = static_cast<int>(std::round(remoteCursor_.x()));
    const int ry = static_cast<int>(std::round(remoteCursor_.y()));
    QVector<InputCoalescer::EmittedEvent> emitted;
    inputCoalescer_.enqueueMouse(rx, ry, buttonMask_, emitted);
    dispatchCoalescedEvents(emitted);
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

    QVector<InputCoalescer::EmittedEvent> emitted;
    for (int i = 0; i < count; ++i) {
        inputCoalescer_.enqueueMouse(rx, ry, buttonMask_ | bit, emitted);
        inputCoalescer_.enqueueMouse(rx, ry, buttonMask_, emitted);
    }
    dispatchCoalescedEvents(emitted);
}

void SessionManager::sendKeyEvent(bool pressed, uint32_t keysym)
{
    if (pressed) {
        damageTracker_.onKeyInput(nowMonotonicMs());
    }
    feedPredictiveEchoForKeysym(pressed, keysym);

    QVector<InputCoalescer::EmittedEvent> emitted;
    inputCoalescer_.enqueueKey(keysym, pressed, emitted);
    dispatchCoalescedEvents(emitted);
}

void SessionManager::sendKeyEvents(const QVector<KeyEvent>& events)
{
    QVector<InputCoalescer::EmittedEvent> emitted;
    emitted.reserve(events.size() + 1);
    const int64_t now = nowMonotonicMs();
    for (const KeyEvent& ev : events) {
        if (ev.pressed) {
            damageTracker_.onKeyInput(now);
        }
        feedPredictiveEchoForKeysym(ev.pressed, ev.keysym);
        inputCoalescer_.enqueueKey(ev.keysym, ev.pressed, emitted);
    }
    dispatchCoalescedEvents(emitted);
}

void SessionManager::sendClipboardText(const QString& text, bool alsoPaste)
{
    if (text == lastRemoteClipboard_ && !alsoPaste) {
        return;
    }

    QVector<KeyEvent> pasteEvents;
    if (alsoPaste) {
        const QString proto = activeConnection_.protocol.toLower();
        const bool isTerminal = (proto == QLatin1String("ssh")
            || proto == QLatin1String("telnet")
            || proto == QLatin1String("kubernetes"));
        pasteEvents = buildChordEvents(true, false, isTerminal, false, 0, U'v');
    }

    const int streamIdx = client_.sendClipboardText(text);
    if (alsoPaste) {
        if (client_.isOutboundAckPacingEnabled()) {
            // Trigger Ctrl+V on final clipboard stream ACK (or watchdog completion) instead of blind 150 ms timer.
            pendingPasteStreams_.insert(streamIdx, pasteEvents);
        } else if (!destroying_ && state_ == ConnectionState::Connected) {
            client_.sendKeyEvents(pasteEvents);
        }
    }
}

void SessionManager::typeClipboardAsKeys(const QString& text)
{
    sendKeyEvents(buildTextEvents(text));
}

void SessionManager::sendRequiredParameters(const QMap<QString, QString>& values)
{
    setEchoPasswordMode(false);
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        client_.sendArgumentValue(it.key(), it.value());
    }
}

void SessionManager::setAudioMuted(bool muted)
{
    client_.setAudioMuted(muted);
}

} // namespace duoguac
