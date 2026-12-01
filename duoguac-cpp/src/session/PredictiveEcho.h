#pragma once

#include <QString>
#include <QVector>

#include <cstdint>
#include <optional>

namespace duoguac {

/**
 * High-RTT password-safe Speculative Local Echo engine matching
 * `protocol-conformance/vectors/predictive_echo.json`.
 */
class PredictiveEcho {
public:
    struct Config {
        double activationRttMs = 60.0;
        int64_t retireTimeoutMs = 1500;
        int maxBufferLength = 64;
    };

    struct Modifiers {
        bool ctrl = false;
        bool alt = false;
        bool meta = false;
    };

    PredictiveEcho() noexcept = default;
    explicit PredictiveEcho(Config config) noexcept;

    void setRtt(double rttMs) noexcept;
    void setPasswordMode(bool enabled) noexcept;
    void onKey(int64_t timeMs, const QString& key) { onKey(timeMs, key, Modifiers{}); }
    void onKey(int64_t timeMs, const QString& key, Modifiers mods);
    void onClick(int64_t timeMs) noexcept;
    void onSync(int64_t timeMs, bool hasLocalizedDamage) noexcept;
    void tick(int64_t timeMs) noexcept;
    void reset() noexcept;

    [[nodiscard]] QString predictedText() const;
    [[nodiscard]] bool isSuppressed() const noexcept { return passwordMode_ || suppressedUntilSync_; }
    [[nodiscard]] bool isPasswordMode() const noexcept { return passwordMode_; }
    [[nodiscard]] double rttMs() const noexcept { return rttMs_; }

private:
    struct Entry {
        QString text;
        int64_t sentAtMs = 0;
    };

    void expireEntries(int64_t nowMs) noexcept;
    void suppress(int64_t timeMs) noexcept;

    Config config_;
    double rttMs_ = 0.0;
    bool passwordMode_ = false;
    bool suppressedUntilSync_ = false;
    std::optional<int64_t> lastSuppressMs_;
    QVector<Entry> buffer_;
};

} // namespace duoguac
