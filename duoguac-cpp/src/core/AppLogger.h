#pragma once

#include <QString>

namespace duoguac {

/**
 * Rolling file diagnostic logger and async-signal-safe POSIX crash handler.
 * Writes timestamped logs to AppDataLocation/duoguac.log (rotated at 512 KB).
 */
class AppLogger {
public:
    static void install();
    [[nodiscard]] static QString logFilePath();
};

} // namespace duoguac
