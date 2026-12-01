#include "session/DamageTracker.h"

#include <algorithm>
#include <limits>

namespace duoguac {

DamageTracker::DamageTracker(Config config) noexcept
    : config_(config)
{
}

void DamageTracker::onKeyInput(int64_t timeMs) noexcept
{
    lastKeyTimeMs_ = timeMs;
}

void DamageTracker::onUserPan(int64_t timeMs) noexcept
{
    lastUserPanTimeMs_ = timeMs;
}

DamageTracker::FollowResult DamageTracker::onFrameDamage(
    int64_t timeMs,
    const QVector<QRect>& rects) const noexcept
{
    bool hasPositive = false;
    for (const QRect& r : rects) {
        if (r.width() > 0 && r.height() > 0) {
            hasPositive = true;
            break;
        }
    }
    if (!hasPositive) {
        return {false, std::nullopt, std::nullopt, Reason::NoDamage};
    }

    if (lastUserPanTimeMs_.has_value() && (timeMs - *lastUserPanTimeMs_) < config_.userPanCooldownMs) {
        return {false, std::nullopt, std::nullopt, Reason::UserPanCooldown};
    }

    if (!lastKeyTimeMs_.has_value()
        || timeMs < *lastKeyTimeMs_
        || (timeMs - *lastKeyTimeMs_) > config_.keyCorrelationWindowMs) {
        return {false, std::nullopt, std::nullopt, Reason::NoRecentKey};
    }

    int minX = std::numeric_limits<int>::max();
    int minY = std::numeric_limits<int>::max();
    int maxX = std::numeric_limits<int>::min();
    int maxY = std::numeric_limits<int>::min();

    for (const QRect& r : rects) {
        if (r.width() <= 0 || r.height() <= 0) {
            continue;
        }
        if (r.width() >= config_.maxLocalizedWidthPx || r.height() >= config_.maxLocalizedHeightPx) {
            return {false, std::nullopt, std::nullopt, Reason::DamageTooLarge};
        }
        minX = std::min(minX, r.x());
        minY = std::min(minY, r.y());
        maxX = std::max(maxX, r.x() + r.width());
        maxY = std::max(maxY, r.y() + r.height());
    }

    if ((maxX - minX) >= config_.maxClusterSpreadPx || (maxY - minY) >= config_.maxClusterSpreadPx) {
        return {false, std::nullopt, std::nullopt, Reason::DamageScattered};
    }

    const double cx = static_cast<double>(minX + maxX) * 0.5;
    const double cy = static_cast<double>(minY + maxY) * 0.5;
    return {true, cx, cy, Reason::LocalizedKeyDamage};
}

void DamageTracker::reset() noexcept
{
    lastKeyTimeMs_.reset();
    lastUserPanTimeMs_.reset();
}

QString DamageTracker::reasonName(Reason reason)
{
    switch (reason) {
    case Reason::LocalizedKeyDamage:
        return QStringLiteral("LOCALIZED_KEY_DAMAGE");
    case Reason::NoDamage:
        return QStringLiteral("NO_DAMAGE");
    case Reason::UserPanCooldown:
        return QStringLiteral("USER_PAN_COOLDOWN");
    case Reason::NoRecentKey:
        return QStringLiteral("NO_RECENT_KEY");
    case Reason::DamageTooLarge:
        return QStringLiteral("DAMAGE_TOO_LARGE");
    case Reason::DamageScattered:
        return QStringLiteral("DAMAGE_SCATTERED");
    }
    return QStringLiteral("NO_DAMAGE");
}

} // namespace duoguac
