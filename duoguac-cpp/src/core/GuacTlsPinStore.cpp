#include "core/GuacTlsPinStore.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace duoguac {

QString GuacTlsPinStore::sha256Fingerprint(const QSslCertificate& cert)
{
    if (cert.isNull()) {
        return {};
    }
    const QByteArray digest = cert.digest(QCryptographicHash::Sha256);
    if (digest.isEmpty()) {
        return {};
    }
    return QString::fromLatin1(digest.toHex(':')).toUpper();
}

QString GuacTlsPinStore::hostKey(const QUrl& url)
{
    if (!url.isValid() || url.host().isEmpty()) {
        return {};
    }

    const QString scheme = url.scheme().toLower();
    int defaultPort = -1;
    if (scheme == QLatin1String("https") || scheme == QLatin1String("wss")) {
        defaultPort = 443;
    } else if (scheme == QLatin1String("http") || scheme == QLatin1String("ws")) {
        defaultPort = 80;
    }

    const int port = url.port(defaultPort);
    QString host = url.host().toLower();
    if (host.contains(QLatin1Char(':')) && !host.startsWith(QLatin1Char('['))) {
        host = QStringLiteral("[%1]").arg(host);
    }
    if (port > 0) {
        return QStringLiteral("%1:%2").arg(host).arg(port);
    }
    return host;
}

QString GuacTlsPinStore::normalizeFingerprint(const QString& fingerprint)
{
    QString hex;
    hex.reserve(fingerprint.size());
    for (QChar ch : fingerprint) {
        if (ch == QLatin1Char(':') || ch.isSpace()) {
            continue;
        }
        const QChar upper = ch.toUpper();
        const ushort u = upper.unicode();
        const bool isHex = (u >= u'0' && u <= u'9') || (u >= u'A' && u <= u'F');
        if (!isHex) {
            return {};
        }
        hex.append(upper);
    }

    if (hex.isEmpty() || (hex.size() % 2) != 0) {
        return {};
    }

    QString formatted;
    formatted.reserve(hex.size() + hex.size() / 2);
    for (qsizetype i = 0; i < hex.size(); i += 2) {
        if (i > 0) {
            formatted.append(QLatin1Char(':'));
        }
        formatted.append(hex.at(i));
        formatted.append(hex.at(i + 1));
    }
    return formatted;
}

GuacTlsPinStore::PinDecision GuacTlsPinStore::evaluate(
    const QString& hostKey,
    const QString& fingerprint) const
{
    const auto it = pins_.constFind(hostKey.trimmed().toLower());
    if (it == pins_.constEnd()) {
        return PinDecision::UntrustedNoPin;
    }

    const QString normPresented = normalizeFingerprint(fingerprint);
    if (normPresented.isEmpty()) {
        return PinDecision::Mismatch;
    }
    return (it.value() == normPresented) ? PinDecision::TrustedMatch : PinDecision::Mismatch;
}

GuacTlsPinStore::PinDecision GuacTlsPinStore::evaluate(
    const QString& hostKey,
    const QSslCertificate& cert) const
{
    return evaluate(hostKey, sha256Fingerprint(cert));
}

void GuacTlsPinStore::trust(const QString& hostKey, const QString& fingerprint)
{
    const QString key = hostKey.trimmed().toLower();
    const QString norm = normalizeFingerprint(fingerprint);
    if (!key.isEmpty() && !norm.isEmpty()) {
        pins_.insert(key, norm);
    }
}

void GuacTlsPinStore::trust(const QString& hostKey, const QSslCertificate& cert)
{
    trust(hostKey, sha256Fingerprint(cert));
}

void GuacTlsPinStore::remove(const QString& hostKey)
{
    pins_.remove(hostKey.trimmed().toLower());
}

void GuacTlsPinStore::clear()
{
    pins_.clear();
}

QString GuacTlsPinStore::pinnedFingerprint(const QString& hostKey) const
{
    return pins_.value(hostKey.trimmed().toLower());
}

bool GuacTlsPinStore::contains(const QString& hostKey) const
{
    return pins_.contains(hostKey.trimmed().toLower());
}

bool GuacTlsPinStore::load(const QString& filePath)
{
    QFile file(filePath);
    if (!file.exists()) {
        pins_.clear();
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

    QMap<QString, QString> loaded;
    const QJsonObject obj = doc.object();
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (!it.value().isString()) {
            continue;
        }
        const QString key = it.key().trimmed().toLower();
        const QString norm = normalizeFingerprint(it.value().toString());
        if (!key.isEmpty() && !norm.isEmpty()) {
            loaded.insert(key, norm);
        }
    }

    pins_ = std::move(loaded);
    return true;
}

bool GuacTlsPinStore::save(const QString& filePath) const
{
    const QFileInfo info(filePath);
    if (!info.dir().mkpath(QStringLiteral("."))) {
        return false;
    }

    QJsonObject obj;
    for (auto it = pins_.cbegin(); it != pins_.cend(); ++it) {
        obj.insert(it.key(), it.value());
    }

    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }

    const QByteArray json = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    if (file.write(json) != json.size() || !file.commit()) {
        return false;
    }

    QFile::setPermissions(filePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

} // namespace duoguac
