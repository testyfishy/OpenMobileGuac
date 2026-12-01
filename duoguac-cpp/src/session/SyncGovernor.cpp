#include "session/SyncGovernor.h"

#include <algorithm>
#include <cmath>

namespace duoguac {

SyncGovernor::SyncGovernor(Config config) noexcept
    : config_(config)
{
}

SyncGovernor::LinkHealth SyncGovernor::classifyHealth() const noexcept
{
    if (sampleCount_ == 0) {
        return LinkHealth::Unknown;
    }
    if (srttMs_ < 60.0 && jitterMs_ < 20.0) {
        return LinkHealth::Good;
    }
    if (srttMs_ < 150.0 && jitterMs_ < 50.0) {
        return LinkHealth::Fair;
    }
    return LinkHealth::Poor;
}

SyncGovernor::LinkQuality SyncGovernor::linkQuality() const noexcept
{
    return LinkQuality{
        srttMs_,
        jitterMs_,
        sampleCount_,
        classifyHealth(),
    };
}

SyncGovernor::LinkQuality SyncGovernor::onRttSample(double rttMs) noexcept
{
    const double sample = std::max(0.0, rttMs);
    if (sampleCount_ == 0) {
        srttMs_ = sample;
        jitterMs_ = 0.0;
    } else {
        const double delta = std::abs(sample - srttMs_);
        jitterMs_ = (1.0 - config_.jitterBeta) * jitterMs_ + config_.jitterBeta * delta;
        srttMs_ = (1.0 - config_.ewmaAlpha) * srttMs_ + config_.ewmaAlpha * sample;
    }
    ++sampleCount_;
    return linkQuality();
}

SyncGovernor::Liveness SyncGovernor::onInboundActivity(int64_t nowMs) noexcept
{
    lastInboundMs_ = nowMs;
    probeSentAtMs_.reset();
    return Liveness::Alive;
}

int64_t SyncGovernor::computeGestureDelayMs() const noexcept
{
    if (sampleCount_ == 0) {
        return std::clamp(
            config_.defaultGestureAckDelayMs,
            config_.minGestureAckDelayMs,
            config_.maxGestureAckDelayMs);
    }
    const auto raw = static_cast<int64_t>(std::floor(srttMs_ + 2.0 * jitterMs_ + 0.5));
    return std::clamp(raw, config_.minGestureAckDelayMs, config_.maxGestureAckDelayMs);
}

void SyncGovernor::clearDeferred() noexcept
{
    pendingSyncTs_.reset();
    firstDeferredAtMs_.reset();
    scheduledAtMs_ = 0;
}

SyncGovernor::SyncDecision SyncGovernor::onSyncPresented(int64_t timestamp, int64_t nowMs) noexcept
{
    onInboundActivity(nowMs);

    if (!gestureActive_) {
        clearDeferred();
        return SyncDecision{SyncAction::AckNow, timestamp, 0, nowMs};
    }

    if (!firstDeferredAtMs_.has_value()) {
        firstDeferredAtMs_ = nowMs;
    }

    const int64_t ceilingAt = *firstDeferredAtMs_ + config_.maxGestureAckDelayMs;
    if (nowMs >= ceilingAt) {
        clearDeferred();
        return SyncDecision{SyncAction::AckNow, timestamp, 0, nowMs};
    }

    const int64_t delay = computeGestureDelayMs();
    const int64_t scheduledAt = std::min(nowMs + delay, ceilingAt);
    pendingSyncTs_ = timestamp;
    scheduledAtMs_ = scheduledAt;

    return SyncDecision{
        SyncAction::Defer,
        timestamp,
        scheduledAt - nowMs,
        scheduledAt,
    };
}

SyncGovernor::SyncDecision SyncGovernor::setGestureActive(bool active, int64_t nowMs) noexcept
{
    gestureActive_ = active;
    if (!active && pendingSyncTs_.has_value()) {
        const int64_t ts = *pendingSyncTs_;
        clearDeferred();
        return SyncDecision{SyncAction::AckNow, ts, 0, nowMs};
    }
    return SyncDecision{SyncAction::None, 0, 0, 0};
}

std::optional<int64_t> SyncGovernor::pollDeferredAck(int64_t nowMs) noexcept
{
    if (pendingSyncTs_.has_value() && nowMs >= scheduledAtMs_) {
        const int64_t ts = *pendingSyncTs_;
        clearDeferred();
        return ts;
    }
    return std::nullopt;
}

SyncGovernor::PollResult SyncGovernor::poll(int64_t nowMs) noexcept
{
    PollResult out;
    out.ackTimestamp = pollDeferredAck(nowMs);

    if (probeSentAtMs_.has_value()) {
        if ((nowMs - *probeSentAtMs_) >= config_.probeResponseTimeoutMs) {
            out.liveness = Liveness::Zombie;
        } else {
            out.liveness = Liveness::Probing;
        }
        out.shouldProbe = false;
    } else if (lastInboundMs_.has_value() && (nowMs - *lastInboundMs_) >= config_.probeIdleThresholdMs) {
        probeSentAtMs_ = nowMs;
        out.liveness = Liveness::Probing;
        out.shouldProbe = true;
    } else {
        out.liveness = Liveness::Alive;
        out.shouldProbe = false;
    }

    return out;
}

void SyncGovernor::reset() noexcept
{
    srttMs_ = 0.0;
    jitterMs_ = 0.0;
    sampleCount_ = 0;
    gestureActive_ = false;
    clearDeferred();
    lastInboundMs_.reset();
    probeSentAtMs_.reset();
}

} // namespace duoguac
