#include "core/CredentialStore.h"

#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>

namespace duoguac {

QString CredentialStore::defaultFilePath()
{
    const QString baseDir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(baseDir).filePath(QStringLiteral("credentials.json"));
}

bool CredentialStore::load(const QString& filePath)
{
    credentials_.clear();
    QFile file(filePath);
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }

    const QJsonObject root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.value().isObject() || it.key().isEmpty()) {
            continue;
        }
        const QJsonObject entry = it.value().toObject();
        SavedCredential cred;
        cred.username = entry.value(QStringLiteral("username")).toString();
        cred.password = entry.value(QStringLiteral("password")).toString();
        credentials_.insert(it.key(), std::move(cred));
    }
    return true;
}

bool CredentialStore::save(const QString& filePath) const
{
    const QFileInfo info(filePath);
    if (!info.dir().mkpath(QStringLiteral("."))) {
        return false;
    }

    QJsonObject root;
    for (auto it = credentials_.cbegin(); it != credentials_.cend(); ++it) {
        if (it.key().isEmpty()) {
            continue;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("username"), it.value().username);
        entry.insert(QStringLiteral("password"), it.value().password);
        root.insert(it.key(), entry);
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }

    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (file.write(json) != json.size() || !file.commit()) {
        return false;
    }

    QFile::setPermissions(filePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

std::optional<SavedCredential> CredentialStore::get(const QString& profileId) const
{
    const auto it = credentials_.constFind(profileId);
    if (it == credentials_.cend()) {
        return std::nullopt;
    }
    return it.value();
}

bool CredentialStore::contains(const QString& profileId) const
{
    return credentials_.contains(profileId);
}

void CredentialStore::set(const QString& profileId, const SavedCredential& cred)
{
    if (profileId.isEmpty()) {
        return;
    }
    credentials_.insert(profileId, cred);
}

void CredentialStore::remove(const QString& profileId)
{
    credentials_.remove(profileId);
}

} // namespace duoguac
