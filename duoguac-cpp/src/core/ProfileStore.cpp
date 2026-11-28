#include "core/ProfileStore.h"

#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>

namespace duoguac {

QString ProfileStore::defaultFilePath()
{
    const QString baseDir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(baseDir).filePath(QStringLiteral("profiles.json"));
}

bool ProfileStore::load(const QString& filePath, QVector<ServerProfile>& outProfiles)
{
    outProfiles.clear();
    QFile file(filePath);
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        return false;
    }

    const QJsonArray arr = doc.array();
    outProfiles.reserve(arr.size());
    for (const QJsonValue& val : arr) {
        if (!val.isObject()) {
            continue;
        }
        const QJsonObject obj = val.toObject();
        const QString id = obj.value(QStringLiteral("id")).toString();
        const QString baseUrl = obj.value(QStringLiteral("baseUrl")).toString();
        if (id.isEmpty() || baseUrl.isEmpty()) {
            continue;
        }

        ServerProfile profile;
        profile.id = id;
        profile.name = obj.value(QStringLiteral("name")).toString();
        profile.baseUrl = baseUrl;
        profile.username = obj.value(QStringLiteral("username")).toString();
        profile.rememberPassword = obj.value(QStringLiteral("rememberPassword")).toBool(false);
        profile.createdAtMs = obj.value(QStringLiteral("createdAtMs")).toInteger(0);
        outProfiles.append(std::move(profile));
    }
    return true;
}

bool ProfileStore::save(const QString& filePath, const QVector<ServerProfile>& profiles)
{
    const QFileInfo info(filePath);
    if (!info.dir().mkpath(QStringLiteral("."))) {
        return false;
    }

    QJsonArray arr;
    for (const ServerProfile& p : profiles) {
        QJsonObject obj;
        obj.insert(QStringLiteral("id"), p.id);
        obj.insert(QStringLiteral("name"), p.name);
        obj.insert(QStringLiteral("baseUrl"), p.baseUrl);
        obj.insert(QStringLiteral("username"), p.username);
        obj.insert(QStringLiteral("rememberPassword"), p.rememberPassword);
        obj.insert(QStringLiteral("createdAtMs"), p.createdAtMs);
        arr.append(obj);
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }

    const QByteArray json = QJsonDocument(arr).toJson(QJsonDocument::Indented);
    if (file.write(json) != json.size() || !file.commit()) {
        return false;
    }

    QFile::setPermissions(filePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

} // namespace duoguac
