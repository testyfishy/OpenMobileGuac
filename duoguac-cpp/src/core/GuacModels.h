#pragma once

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <QVector>

#include <optional>

namespace duoguac {

struct ServerProfile {
    QString id;
    QString name;
    QString baseUrl;
    QString username;
    bool rememberPassword = false;
    qint64 createdAtMs = 0;

    bool operator==(const ServerProfile& other) const = default;
};

struct AuthField {
    QString name;
    QString type;
    QStringList options;
    QVariantMap extra;
};

struct AuthSession {
    QString baseUrl;
    QString token;
    QString username;
    QString primaryDataSource;
    QStringList dataSources;
};

struct ApiError {
    QString type;
    QString message;
    QString translatableKey;
    QVariantMap translatableVariables;
    int statusCode = -1;
    QVector<AuthField> expected;
    int httpStatus = 0;
};

struct SharingProfile {
    QString identifier;
    QString name;
};

struct ConnectionNode {
    QString dataSource;
    QString identifier;
    QString parentIdentifier;
    QString name;
    QString protocol;
    int activeConnections = 0;
    qint64 lastActiveMs = -1;
    QMap<QString, QString> attributes;
    QVector<SharingProfile> sharingProfiles;
};

struct ConnectionGroupNode {
    QString dataSource;
    QString identifier;
    QString parentIdentifier;
    QString name;
    QString type = QStringLiteral("ORGANIZATIONAL");
    int activeConnections = 0;
    QVector<ConnectionNode> childConnections;
    QVector<ConnectionGroupNode> childGroups;
    QMap<QString, QString> attributes;
};

[[nodiscard]] std::optional<ApiError> parseApiError(const QByteArray& jsonBytes, int httpStatus = 0);

[[nodiscard]] std::optional<AuthSession> parseAuthSession(
    const QByteArray& jsonBytes,
    const QString& baseUrl);

[[nodiscard]] std::optional<ConnectionGroupNode> parseConnectionGroupTree(
    const QByteArray& jsonBytes,
    const QString& dataSource);

[[nodiscard]] QVector<ConnectionNode> flattenConnections(const ConnectionGroupNode& root);

} // namespace duoguac
