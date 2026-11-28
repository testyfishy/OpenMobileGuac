#pragma once

#include "core/GuacModels.h"

#include <QString>
#include <QVector>

namespace duoguac {

/** JSON-backed persistence for saved ServerProfile entries (no secrets stored). */
class ProfileStore {
public:
    [[nodiscard]] static QString defaultFilePath();

    static bool load(const QString& filePath, QVector<ServerProfile>& outProfiles);
    static bool save(const QString& filePath, const QVector<ServerProfile>& profiles);
};

} // namespace duoguac
