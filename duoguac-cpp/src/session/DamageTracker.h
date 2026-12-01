#pragma once

#include <QRect>
#include <QString>
#include <QVector>

#include <cstdint>
#include <optional>

namespace duoguac {

/**
 * Damage-guided Smart Viewport Follow tracker matching
 * `protocol-conformance/vectors/damage_tracker.json`.
 */
class DamageTracker {
public:
    struct Config {
        int maxLocalizedWidthPx = 200;
        int maxLocalizedHeightPx = 200;
        int maxClusterSpreadPx = 200;
        int64_t keyCorrelationWindowMs = 350;
        int64_t userPanCooldownMs = 3000;
    };

    enum class Reason {
        LocalizedKeyDamage,
        NoDamage,
        UserPanCooldown,
        NoRecentKey,
        DamageTooLarge,
        DamageScattered,
    };

    struct FollowResult {
        bool shouldFollow = false;
        std::optional<double> targetX;
        std::optional<double> targetY;
        Reason reason = Reason::NoDamage;
    };

    DamageTracker() noexcept = default;
    explicit DamageTracker(Config config) noexcept;

    void onKeyInput(int64_t timeMs) noexcept;
    void onUserPan(int64_t timeMs) noexcept;
    [[nodiscard]] FollowResult onFrameDamage(int64_t timeMs, const QVector<QRect>& rects) const noexcept;
    void reset() noexcept;

    [[nodiscard]] static QString reasonName(Reason reason);

private:
    Config config_;
    std::optional<int64_t> lastKeyTimeMs_;
    std::optional<int64_t> lastUserPanTimeMs_;
};

} // namespace duoguac
