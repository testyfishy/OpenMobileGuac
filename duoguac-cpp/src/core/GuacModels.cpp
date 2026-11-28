#include "core/GuacModels.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

namespace duoguac {

namespace {

constexpr int kMaxTreeDepth = 64;

QMap<QString, QString> parseStringMap(const QJsonValue& value)
{
    QMap<QString, QString> out;
    if (!value.isObject()) {
        return out;
    }
    const QJsonObject obj = value.toObject();
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (it.value().isString()) {
            out.insert(it.key(), it.value().toString());
        }
    }
    return out;
}

qint64 parseLastActiveMs(const QJsonValue& value)
{
    if (value.isDouble()) {
        return static_cast<qint64>(value.toDouble(-1.0));
    }
    if (value.isString()) {
        QDateTime dt = QDateTime::fromString(value.toString(), Qt::ISODateWithMs);
        if (!dt.isValid()) {
            dt = QDateTime::fromString(value.toString(), Qt::ISODate);
        }
        if (dt.isValid()) {
            return dt.toMSecsSinceEpoch();
        }
    }
    return -1;
}

std::optional<ConnectionNode> parseConnectionObject(
    const QJsonObject& obj,
    const QString& dataSource)
{
    const QString id = obj.value(QStringLiteral("identifier")).toString();
    if (id.isEmpty()) {
        return std::nullopt;
    }

    ConnectionNode node;
    node.dataSource = dataSource;
    node.identifier = id;
    node.parentIdentifier = obj.value(QStringLiteral("parentIdentifier")).toString();
    node.name = obj.value(QStringLiteral("name")).toString();
    node.protocol = obj.value(QStringLiteral("protocol")).toString();
    node.activeConnections = obj.value(QStringLiteral("activeConnections")).toInt(0);
    node.lastActiveMs = parseLastActiveMs(obj.value(QStringLiteral("lastActive")));
    node.attributes = parseStringMap(obj.value(QStringLiteral("attributes")));

    const QJsonArray profiles = obj.value(QStringLiteral("sharingProfiles")).toArray();
    node.sharingProfiles.reserve(profiles.size());
    for (const QJsonValue& val : profiles) {
        if (!val.isObject()) {
            continue;
        }
        const QJsonObject spObj = val.toObject();
        const QString spId = spObj.value(QStringLiteral("identifier")).toString();
        if (spId.isEmpty()) {
            continue;
        }
        SharingProfile sp;
        sp.identifier = spId;
        sp.name = spObj.value(QStringLiteral("name")).toString();
        node.sharingProfiles.append(std::move(sp));
    }

    return node;
}

std::optional<ConnectionGroupNode> parseGroupObject(
    const QJsonObject& obj,
    const QString& dataSource,
    int depth)
{
    if (depth > kMaxTreeDepth) {
        return std::nullopt;
    }

    const QString id = obj.value(QStringLiteral("identifier")).toString();
    if (id.isEmpty()) {
        return std::nullopt;
    }

    ConnectionGroupNode group;
    group.dataSource = dataSource;
    group.identifier = id;
    group.parentIdentifier = obj.value(QStringLiteral("parentIdentifier")).toString();
    group.name = obj.value(QStringLiteral("name")).toString();
    const QString typeStr = obj.value(QStringLiteral("type")).toString();
    if (!typeStr.isEmpty()) {
        group.type = typeStr;
    }
    group.activeConnections = obj.value(QStringLiteral("activeConnections")).toInt(0);
    group.attributes = parseStringMap(obj.value(QStringLiteral("attributes")));

    const QJsonArray children = obj.value(QStringLiteral("childConnections")).toArray();
    group.childConnections.reserve(children.size());
    for (const QJsonValue& val : children) {
        if (!val.isObject()) {
            continue;
        }
        if (auto conn = parseConnectionObject(val.toObject(), dataSource)) {
            group.childConnections.append(std::move(*conn));
        }
    }

    const QJsonArray subGroups = obj.value(QStringLiteral("childConnectionGroups")).toArray();
    group.childGroups.reserve(subGroups.size());
    for (const QJsonValue& val : subGroups) {
        if (!val.isObject()) {
            continue;
        }
        auto childGroup = parseGroupObject(val.toObject(), dataSource, depth + 1);
        if (!childGroup) {
            return std::nullopt;
        }
        group.childGroups.append(std::move(*childGroup));
    }

    return group;
}

void collectConnections(const ConnectionGroupNode& group, QVector<ConnectionNode>& out)
{
    for (const ConnectionNode& conn : group.childConnections) {
        out.append(conn);
    }
    for (const ConnectionGroupNode& sub : group.childGroups) {
        collectConnections(sub, out);
    }
}

} // namespace

std::optional<ApiError> parseApiError(const QByteArray& jsonBytes, int httpStatus)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::nullopt;
    }

    const QJsonObject obj = doc.object();
    const QString type = obj.value(QStringLiteral("type")).toString();
    if (type.isEmpty()) {
        return std::nullopt;
    }

    ApiError err;
    err.type = type;
    err.message = obj.value(QStringLiteral("message")).toString();
    err.httpStatus = httpStatus;

    const QJsonValue statusVal = obj.value(QStringLiteral("statusCode"));
    if (statusVal.isDouble()) {
        err.statusCode = statusVal.toInt(-1);
    }

    const QJsonValue tmVal = obj.value(QStringLiteral("translatableMessage"));
    if (tmVal.isObject()) {
        const QJsonObject tmObj = tmVal.toObject();
        err.translatableKey = tmObj.value(QStringLiteral("key")).toString();
        const QJsonValue varsVal = tmObj.value(QStringLiteral("variables"));
        if (varsVal.isObject()) {
            err.translatableVariables = varsVal.toObject().toVariantMap();
        }
    }

    const QJsonArray expectedArr = obj.value(QStringLiteral("expected")).toArray();
    err.expected.reserve(expectedArr.size());
    for (const QJsonValue& item : expectedArr) {
        if (!item.isObject()) {
            continue;
        }
        const QJsonObject fObj = item.toObject();
        const QString fName = fObj.value(QStringLiteral("name")).toString();
        const QString fType = fObj.value(QStringLiteral("type")).toString();
        if (fName.isEmpty() || fType.isEmpty()) {
            continue;
        }

        AuthField field;
        field.name = fName;
        field.type = fType;

        const QJsonValue optsVal = fObj.value(QStringLiteral("options"));
        if (optsVal.isArray()) {
            const QJsonArray optsArr = optsVal.toArray();
            for (const QJsonValue& opt : optsArr) {
                if (opt.isString()) {
                    field.options.append(opt.toString());
                }
            }
        }

        for (auto it = fObj.begin(); it != fObj.end(); ++it) {
            if (it.key() == QLatin1String("name") || it.key() == QLatin1String("type")
                || it.key() == QLatin1String("options") || it.value().isNull()
                || it.value().isUndefined()) {
                continue;
            }
            field.extra.insert(it.key(), it.value().toVariant());
        }

        err.expected.append(std::move(field));
    }

    return err;
}

std::optional<AuthSession> parseAuthSession(const QByteArray& jsonBytes, const QString& baseUrl)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::nullopt;
    }

    const QJsonObject obj = doc.object();
    const QString token = obj.value(QStringLiteral("authToken")).toString();
    const QString dataSource = obj.value(QStringLiteral("dataSource")).toString();
    if (token.isEmpty() || dataSource.isEmpty()) {
        return std::nullopt;
    }

    AuthSession session;
    session.baseUrl = baseUrl;
    session.token = token;
    session.username = obj.value(QStringLiteral("username")).toString();
    session.primaryDataSource = dataSource;

    const QJsonArray dsArr = obj.value(QStringLiteral("availableDataSources")).toArray();
    for (const QJsonValue& val : dsArr) {
        const QString ds = val.toString();
        if (!ds.isEmpty() && !session.dataSources.contains(ds)) {
            session.dataSources.append(ds);
        }
    }
    if (session.dataSources.isEmpty()) {
        session.dataSources.append(dataSource);
    }

    return session;
}

std::optional<ConnectionGroupNode> parseConnectionGroupTree(
    const QByteArray& jsonBytes,
    const QString& dataSource)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::nullopt;
    }

    return parseGroupObject(doc.object(), dataSource, 0);
}

QVector<ConnectionNode> flattenConnections(const ConnectionGroupNode& root)
{
    QVector<ConnectionNode> out;
    collectConnections(root, out);
    return out;
}

} // namespace duoguac
