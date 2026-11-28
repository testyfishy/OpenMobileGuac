#pragma once

#include <QMap>
#include <QSslCertificate>
#include <QString>
#include <QUrl>

namespace duoguac {

/**
 * Per-host SHA-256 leaf certificate pin store (no global TLS ignore).
 *
 * Host keys use "<lowercase-host>:<port>" (or "[<ipv6>]:<port>").
 */
class GuacTlsPinStore {
public:
    enum class PinDecision {
        UntrustedNoPin,
        TrustedMatch,
        Mismatch,
    };

    [[nodiscard]] static QString sha256Fingerprint(const QSslCertificate& cert);
    [[nodiscard]] static QString hostKey(const QUrl& url);
    [[nodiscard]] static QString normalizeFingerprint(const QString& fingerprint);

    [[nodiscard]] PinDecision evaluate(const QString& hostKey, const QString& fingerprint) const;
    [[nodiscard]] PinDecision evaluate(const QString& hostKey, const QSslCertificate& cert) const;

    void trust(const QString& hostKey, const QString& fingerprint);
    void trust(const QString& hostKey, const QSslCertificate& cert);
    void remove(const QString& hostKey);
    void clear();

    [[nodiscard]] QString pinnedFingerprint(const QString& hostKey) const;
    [[nodiscard]] bool contains(const QString& hostKey) const;

    bool load(const QString& filePath);
    bool save(const QString& filePath) const;

private:
    QMap<QString, QString> pins_;
};

} // namespace duoguac
