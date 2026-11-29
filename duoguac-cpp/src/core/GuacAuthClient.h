#pragma once

#include "core/GuacModels.h"
#include "core/GuacTlsPinStore.h"

#include <QMap>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QSslCertificate>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>

class QNetworkReply;

namespace duoguac {

/**
 * Asynchronous client for the Apache Guacamole 1.6.0 REST API.
 * Handles server probing, login/TOTP/extra credentials, session validation,
 * logout, and multi-datasource connection tree fetching.
 */
class GuacAuthClient : public QObject {
    Q_OBJECT

public:
    struct ProbeResult {
        bool ok = false;
        QString baseUrl;
        int httpStatus = 0;
        QString redirectLocation;
        QString errorMessage;
        bool tlsFailed = false;
    };

    struct LoginResult {
        bool ok = false;
        AuthSession session;
        std::optional<ApiError> apiError;
        int httpStatus = 0;
        QString errorMessage;
        bool tlsFailed = false;
    };

    struct ValidityResult {
        bool ok = false;
        bool valid = false;
        int httpStatus = 0;
        QString errorMessage;
        bool tlsFailed = false;
    };

    struct LogoutResult {
        bool ok = false;
        int httpStatus = 0;
        QString errorMessage;
    };

    struct TreesResult {
        bool ok = false;
        bool sessionExpired = false;
        QVector<ConnectionGroupNode> trees;
        QStringList unavailableDataSources;
        QString errorMessage;
    };

    explicit GuacAuthClient(GuacTlsPinStore* pinStore = nullptr, QObject* parent = nullptr);
    ~GuacAuthClient() override;

    void abortAllRequests();
    void setTimeoutMs(int timeoutMs) { timeoutMs_ = timeoutMs; }
    [[nodiscard]] int timeoutMs() const noexcept { return timeoutMs_; }

    void probeServer(
        const QString& baseUrl,
        std::function<void(const ProbeResult&)> callback);

    void login(
        const QString& baseUrl,
        const QMap<QString, QString>& formFields,
        std::function<void(const LoginResult&)> callback);

    void checkSessionValidity(
        const AuthSession& session,
        std::function<void(const ValidityResult&)> callback);

    void logout(
        const AuthSession& session,
        std::function<void(const LogoutResult&)> callback);

    void fetchConnectionTrees(
        const AuthSession& session,
        std::function<void(const TreesResult&)> callback);

signals:
    void tlsUntrusted(
        const QString& hostKey,
        const QString& sha256Fingerprint,
        const QSslCertificate& certificate,
        bool isMismatch);

private:
    void trackReply(QNetworkReply* reply);
    QNetworkRequest makeRequest(const QUrl& url, const QString& authToken = {}) const;
    void attachSslHandler(
        QNetworkReply* reply,
        const QUrl& url,
        const std::shared_ptr<bool>& tlsFailedFlag);

    GuacTlsPinStore* pinStore_ = nullptr;
    QNetworkAccessManager nam_;
    QVector<QPointer<QNetworkReply>> activeReplies_;
    int timeoutMs_ = 15000;
};

} // namespace duoguac
