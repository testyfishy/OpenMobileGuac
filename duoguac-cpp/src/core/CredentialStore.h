#pragma once

#include <QMap>
#include <QString>

#include <optional>

namespace duoguac {

struct SavedCredential {
    QString username;
    QString password;

    bool operator==(const SavedCredential& other) const = default;
};

/**
 * JSON-backed backend credential store for ServerProfile entries.
 * Persists credentials in owner-only (0600) AppConfigLocation storage.
 */
class CredentialStore {
public:
    [[nodiscard]] static QString defaultFilePath();

    bool load(const QString& filePath);
    bool save(const QString& filePath) const;

    [[nodiscard]] std::optional<SavedCredential> get(const QString& profileId) const;
    [[nodiscard]] bool contains(const QString& profileId) const;

    void set(const QString& profileId, const SavedCredential& cred);
    void remove(const QString& profileId);

private:
    QMap<QString, SavedCredential> credentials_;
};

} // namespace duoguac
