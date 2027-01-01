#include "core/SyncGovernor.h"

#include <algorithm>
#include <cmath>

namespace omg {

SyncGovernor::SyncGovernor(Config config) noexcept
    : config_(config)
{
}

SyncGovernor::LinkHealth SyncGovernor::classifyHealth() const noexcept
{
    if (sampleCount_ == 0) return LinkHealth::Unknown;
    if (srttMs_ < 60.0 && jitterMs_ < 20.0) return LinkHealth::Good;
    if (srttMs_ < 150.0 && jitterMs_ < 50.0) return LinkHealth::Fair;
    return LinkHealth::Poor;
}

SyncGovernor::LinkQuality SyncGovernor::linkQuality() const noexcept
{
    return LinkQuality{srttMs_, jitterMs_, sampleCount_, classifyHealth()};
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

std::optional<int64_t> SyncGovernor::onSyncPresented(int64_t timestamp, int64_t nowMs) noexcept
{
    onInboundActivity(nowMs);
    return timestamp;
}

SyncGovernor::PollResult SyncGovernor::poll(int64_t nowMs) noexcept
{
    PollResult out;
    if (probeSentAtMs_.has_value()) {
        out.liveness = ((nowMs - *probeSentAtMs_) >= config_.probeResponseTimeoutMs)
            ? Liveness::Zombie
            : Liveness::Probing;
        out.shouldProbe = false;
    } else if (lastInboundMs_.has_value()
               && (nowMs - *lastInboundMs_) >= config_.probeIdleThresholdMs) {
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
    lastInboundMs_.reset();
    probeSentAtMs_.reset();
}

} // namespace omg
