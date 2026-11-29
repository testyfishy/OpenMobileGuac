#include "core/GuacAuthClient.h"

#include "core/GuacUrl.h"

#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QSslConfiguration>
#include <QSslError>

#include <algorithm>

namespace duoguac {

namespace {

constexpr auto kTokenHeader = "Guacamole-Token";

QByteArray encodeFormFields(const QMap<QString, QString>& fields)
{
    QByteArray body;
    for (auto it = fields.cbegin(); it != fields.cend(); ++it) {
        if (!body.isEmpty()) {
            body.append('&');
        }
        body.append(QUrl::toPercentEncoding(it.key()));
        body.append('=');
        body.append(QUrl::toPercentEncoding(it.value()));
    }
    return body;
}

int replyHttpStatus(const QNetworkReply* reply)
{
    return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
}

} // namespace

GuacAuthClient::GuacAuthClient(GuacTlsPinStore* pinStore, QObject* parent)
    : QObject(parent)
    , pinStore_(pinStore)
{
}

GuacAuthClient::~GuacAuthClient()
{
    abortAllRequests();
}

void GuacAuthClient::trackReply(QNetworkReply* reply)
{
    if (reply == nullptr) {
        return;
    }
    activeReplies_.erase(
        std::remove_if(
            activeReplies_.begin(),
            activeReplies_.end(),
            [](const QPointer<QNetworkReply>& p) { return p.isNull(); }),
        activeReplies_.end());
    activeReplies_.append(reply);
}

void GuacAuthClient::abortAllRequests()
{
    const QVector<QPointer<QNetworkReply>> pending = std::move(activeReplies_);
    activeReplies_.clear();
    for (const QPointer<QNetworkReply>& reply : pending) {
        if (reply.isNull()) {
            continue;
        }
        reply->disconnect(this);
        reply->abort();
        reply->deleteLater();
    }
}

QNetworkRequest GuacAuthClient::makeRequest(const QUrl& url, const QString& authToken) const
{
    QNetworkRequest req(url);
    req.setTransferTimeout(timeoutMs_);
    req.setAttribute(
        QNetworkRequest::RedirectPolicyAttribute,
        QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("DuoGuac/0.1"));
    if (!authToken.isEmpty()) {
        req.setRawHeader(kTokenHeader, authToken.toUtf8());
    }
    return req;
}

void GuacAuthClient::attachSslHandler(
    QNetworkReply* reply,
    const QUrl& url,
    const std::shared_ptr<bool>& tlsFailedFlag)
{
    QPointer<GuacAuthClient> self(this);
    connect(
        reply,
        &QNetworkReply::sslErrors,
        this,
        [self, reply, url, tlsFailedFlag](const QList<QSslError>& errors) {
            Q_UNUSED(errors);
            if (!self) {
                return;
            }
            QSslCertificate leaf = reply->sslConfiguration().peerCertificate();
            if (leaf.isNull()) {
                const QList<QSslCertificate> chain = reply->sslConfiguration().peerCertificateChain();
                if (!chain.isEmpty()) {
                    leaf = chain.constFirst();
                }
            }
            if (leaf.isNull()) {
                return;
            }

            const QUrl activeUrl = reply->url().isValid() ? reply->url() : url;
            const QString key = GuacTlsPinStore::hostKey(activeUrl);
            const QString fp = GuacTlsPinStore::sha256Fingerprint(leaf);
            if (self->pinStore_ && !leaf.isNull()
                && self->pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::TrustedMatch) {
                reply->ignoreSslErrors();
                return;
            }

            *tlsFailedFlag = true;
            const bool isMismatch = self->pinStore_
                && !fp.isEmpty()
                && self->pinStore_->evaluate(key, fp) == GuacTlsPinStore::PinDecision::Mismatch;
            emit self->tlsUntrusted(key, fp, leaf, isMismatch);
        });
}

void GuacAuthClient::probeServer(
    const QString& baseUrl,
    std::function<void(const ProbeResult&)> callback)
{
    const QUrl url = buildRestUrl(baseUrl, QStringLiteral("api/languages"));
    QNetworkRequest req = makeRequest(url);
    req.setTransferTimeout(std::min(timeoutMs_, 2500));
    req.setAttribute(
        QNetworkRequest::RedirectPolicyAttribute,
        QNetworkRequest::NoLessSafeRedirectPolicy);
    auto tlsFailed = std::make_shared<bool>(false);
    QNetworkReply* reply = nam_.get(req);
    trackReply(reply);
    attachSslHandler(reply, url, tlsFailed);

    QPointer<GuacAuthClient> self(this);
    connect(
        reply,
        &QNetworkReply::finished,
        this,
        [self, reply, baseUrl, tlsFailed, cb = std::move(callback)]() {
            reply->deleteLater();
            if (!self) {
                return;
            }
            ProbeResult res;
            res.baseUrl = baseUrl;
            res.httpStatus = replyHttpStatus(reply);
            res.tlsFailed = *tlsFailed;
            res.redirectLocation = reply->header(QNetworkRequest::LocationHeader).toString();

            const QByteArray payload = reply->isOpen() ? reply->readAll() : QByteArray();
            if (res.httpStatus == 200) {
                QJsonParseError jsonErr;
                const QJsonDocument doc = QJsonDocument::fromJson(payload, &jsonErr);
                if (jsonErr.error == QJsonParseError::NoError && doc.isObject()) {
                    res.ok = true;
                    const QUrl finalUrl = reply->url();
                    const QString suffix = QStringLiteral("/api/languages");
                    if (finalUrl.isValid() && finalUrl.path().endsWith(suffix)) {
                        QUrl resolvedBase = finalUrl;
                        const QString path = finalUrl.path();
                        resolvedBase.setPath(path.left(path.size() - suffix.size()));
                        resolvedBase.setQuery({});
                        resolvedBase.setFragment({});
                        res.baseUrl = resolvedBase.toString(QUrl::RemoveQuery | QUrl::RemoveFragment);
                    }
                } else {
                    res.errorMessage = QStringLiteral("Server did not return Guacamole languages JSON");
                }
            } else if (reply->error() != QNetworkReply::NoError && res.httpStatus == 0) {
                res.errorMessage = reply->errorString();
            } else if (res.httpStatus >= 300 && res.httpStatus < 400) {
                res.errorMessage = QStringLiteral("Server redirected (%1)").arg(res.httpStatus);
            } else {
                res.errorMessage = QStringLiteral("Unexpected HTTP status %1").arg(res.httpStatus);
            }

            if (cb) {
                cb(res);
            }
        });
}

void GuacAuthClient::login(
    const QString& baseUrl,
    const QMap<QString, QString>& formFields,
    std::function<void(const LoginResult&)> callback)
{
    const QUrl url = buildRestUrl(baseUrl, QStringLiteral("api/tokens"));
    QNetworkRequest req = makeRequest(url);
    req.setHeader(
        QNetworkRequest::ContentTypeHeader,
        QStringLiteral("application/x-www-form-urlencoded; charset=utf-8"));

    auto tlsFailed = std::make_shared<bool>(false);
    QNetworkReply* reply = nam_.post(req, encodeFormFields(formFields));
    trackReply(reply);
    attachSslHandler(reply, url, tlsFailed);

    QPointer<GuacAuthClient> self(this);
    connect(
        reply,
        &QNetworkReply::finished,
        this,
        [self, reply, baseUrl, tlsFailed, cb = std::move(callback)]() {
            reply->deleteLater();
            if (!self) {
                return;
            }
            LoginResult res;
            res.httpStatus = replyHttpStatus(reply);
            res.tlsFailed = *tlsFailed;

            const QByteArray payload = reply->readAll();
            if (res.httpStatus == 200) {
                if (auto session = parseAuthSession(payload, baseUrl)) {
                    res.ok = true;
                    res.session = std::move(*session);
                } else {
                    res.errorMessage = QStringLiteral("Invalid auth session response from server");
                }
            } else {
                res.apiError = parseApiError(payload, res.httpStatus);
                if (res.apiError && !res.apiError->message.isEmpty()) {
                    res.errorMessage = res.apiError->message;
                } else if (reply->error() != QNetworkReply::NoError) {
                    res.errorMessage = reply->errorString();
                } else {
                    res.errorMessage = QStringLiteral("Authentication failed (HTTP %1)").arg(res.httpStatus);
                }
            }

            if (cb) {
                cb(res);
            }
        });
}

void GuacAuthClient::checkSessionValidity(
    const AuthSession& session,
    std::function<void(const ValidityResult&)> callback)
{
    const QUrl url = buildRestUrl(session.baseUrl, QStringLiteral("api/session"));
    QNetworkRequest req = makeRequest(url, session.token);
    auto tlsFailed = std::make_shared<bool>(false);
    QNetworkReply* reply = nam_.head(req);
    trackReply(reply);
    attachSslHandler(reply, url, tlsFailed);

    QPointer<GuacAuthClient> self(this);
    connect(
        reply,
        &QNetworkReply::finished,
        this,
        [self, reply, session, tlsFailed, cb = std::move(callback)]() mutable {
            reply->deleteLater();
            if (!self) {
                return;
            }
            const int status = replyHttpStatus(reply);
            if (status >= 200 && status < 300) {
                if (cb) {
                    cb(ValidityResult{true, true, status, {}, *tlsFailed});
                }
                return;
            }
            if (status == 401 || status == 403) {
                if (cb) {
                    cb(ValidityResult{true, false, status, {}, *tlsFailed});
                }
                return;
            }
            if (status == 0) {
                if (cb) {
                    cb(ValidityResult{false, false, 0, reply->errorString(), *tlsFailed});
                }
                return;
            }

            // Guacamole 1.4-1.5 lacks HEAD api/session (returns 405). Fall back to
            // POST api/tokens with token=<authToken>, matching GuacApi.isSessionValid.
            if (!self) {
                return;
            }
            self->login(
                session.baseUrl,
                {{QStringLiteral("token"), session.token}},
                [self, session, cb = std::move(cb)](const LoginResult& loginRes) {
                    if (loginRes.ok) {
                        if (loginRes.session.token == session.token) {
                            if (cb) {
                                cb(ValidityResult{true, true, loginRes.httpStatus, {}, loginRes.tlsFailed});
                            }
                            return;
                        }
                        if (self) {
                            self->logout(loginRes.session, [](const LogoutResult&) {});
                        }
                        if (cb) {
                            cb(ValidityResult{true, false, 200, {}, loginRes.tlsFailed});
                        }
                        return;
                    }

                    if (loginRes.apiError) {
                        const QString& type = loginRes.apiError->type;
                        if (type == QLatin1String("INVALID_CREDENTIALS")
                            || type == QLatin1String("INSUFFICIENT_CREDENTIALS")
                            || type == QLatin1String("PERMISSION_DENIED")) {
                            if (cb) {
                                cb(ValidityResult{true, false, loginRes.httpStatus, {}, loginRes.tlsFailed});
                            }
                            return;
                        }
                    }

                    if (cb) {
                        cb(ValidityResult{
                            false,
                            false,
                            loginRes.httpStatus,
                            loginRes.errorMessage,
                            loginRes.tlsFailed});
                    }
                });
        });
}

void GuacAuthClient::logout(
    const AuthSession& session,
    std::function<void(const LogoutResult&)> callback)
{
    const QUrl url = buildRestUrl(session.baseUrl, QStringLiteral("api/session"));
    QNetworkRequest req = makeRequest(url, session.token);
    auto tlsFailed = std::make_shared<bool>(false);
    QNetworkReply* reply = nam_.deleteResource(req);
    trackReply(reply);
    attachSslHandler(reply, url, tlsFailed);

    QPointer<GuacAuthClient> self(this);
    connect(
        reply,
        &QNetworkReply::finished,
        this,
        [self, reply, cb = std::move(callback)]() {
            reply->deleteLater();
            if (!self) {
                return;
            }
            LogoutResult res;
            res.httpStatus = replyHttpStatus(reply);
            if ((res.httpStatus >= 200 && res.httpStatus < 300)
                || res.httpStatus == 403
                || res.httpStatus == 404) {
                res.ok = true;
            } else {
                res.errorMessage = (res.httpStatus == 0)
                    ? reply->errorString()
                    : QStringLiteral("Logout failed (HTTP %1)").arg(res.httpStatus);
            }
            if (cb) {
                cb(res);
            }
        });
}

void GuacAuthClient::fetchConnectionTrees(
    const AuthSession& session,
    std::function<void(const TreesResult&)> callback)
{
    if (session.dataSources.isEmpty()) {
        if (callback) {
            callback(TreesResult{true, false, {}, {}, {}});
        }
        return;
    }

    struct FetchState {
        QVector<std::optional<ConnectionGroupNode>> slotsByIndex;
        QStringList unavailable;
        int remaining = 0;
        bool sessionExpired = false;
        QString firstError;
    };

    const qsizetype count = session.dataSources.size();
    auto state = std::make_shared<FetchState>();
    state->slotsByIndex.resize(count);
    state->remaining = static_cast<int>(count);

    QPointer<GuacAuthClient> self(this);
    for (qsizetype i = 0; i < count; ++i) {
        const QString ds = session.dataSources.at(i);
        const QString encodedDs = QString::fromUtf8(QUrl::toPercentEncoding(ds));
        const QUrl url = buildRestUrl(
            session.baseUrl,
            QStringLiteral("api/session/data/%1/connectionGroups/ROOT/tree").arg(encodedDs));

        QNetworkRequest req = makeRequest(url, session.token);
        auto tlsFailed = std::make_shared<bool>(false);
        QNetworkReply* reply = nam_.get(req);
        trackReply(reply);
        attachSslHandler(reply, url, tlsFailed);

        connect(
            reply,
            &QNetworkReply::finished,
            this,
            [self, reply, state, i, ds, callback]() {
                reply->deleteLater();
                if (!self) {
                    return;
                }
                const int status = replyHttpStatus(reply);
                const QByteArray payload = reply->readAll();

                if (status == 200) {
                    if (auto tree = parseConnectionGroupTree(payload, ds)) {
                        state->slotsByIndex[i] = std::move(*tree);
                    } else {
                        state->unavailable.append(ds);
                        if (state->firstError.isEmpty()) {
                            state->firstError = QStringLiteral("Malformed connection tree JSON for %1").arg(ds);
                        }
                    }
                } else {
                    const auto apiErr = parseApiError(payload, status);
                    if (apiErr && apiErr->type == QLatin1String("NOT_FOUND")) {
                        // Data sources without a connection directory (e.g. auth-only extensions)
                        // answer NOT_FOUND and are skipped per Guacamole web client behavior.
                    } else {
                        if (status == 401 || status == 403
                            || (apiErr && apiErr->type == QLatin1String("PERMISSION_DENIED"))) {
                            state->sessionExpired = true;
                        }
                        state->unavailable.append(ds);
                        if (state->firstError.isEmpty()) {
                            state->firstError = (apiErr && !apiErr->message.isEmpty())
                                ? apiErr->message
                                : (status == 0 ? reply->errorString()
                                               : QStringLiteral("HTTP %1 fetching %2").arg(status).arg(ds));
                        }
                    }
                }

                --state->remaining;
                if (state->remaining == 0 && callback) {
                    TreesResult out;
                    out.sessionExpired = state->sessionExpired;
                    out.unavailableDataSources = state->unavailable;
                    out.errorMessage = state->firstError;
                    for (auto& slot : state->slotsByIndex) {
                        if (slot.has_value()) {
                            out.trees.append(std::move(*slot));
                        }
                    }
                    out.ok = !out.sessionExpired && (!out.trees.isEmpty() || out.unavailableDataSources.isEmpty());
                    callback(out);
                }
            });
    }
}

} // namespace duoguac
