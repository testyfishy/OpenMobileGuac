#pragma once

#include <cstdint>
#include <optional>

namespace omg {

class SyncGovernor {
public:
    enum class LinkHealth { Unknown, Good, Fair, Poor };
    enum class Liveness { Alive, Probing, Zombie };

    struct Config {
        double ewmaAlpha = 0.25;
        double jitterBeta = 0.25;
        int64_t minGestureAckDelayMs = 20;
        int64_t maxGestureAckDelayMs = 180;
        int64_t defaultGestureAckDelayMs = 60;
        int64_t probeIdleThresholdMs = 5000;
        int64_t probeResponseTimeoutMs = 4000;
    };

    struct LinkQuality {
        double srttMs = 0.0;
        double jitterMs = 0.0;
        uint64_t sampleCount = 0;
        LinkHealth health = LinkHealth::Unknown;
    };

    struct PollResult {
        std::optional<int64_t> ackTimestamp;
        bool shouldProbe = false;
        Liveness liveness = Liveness::Alive;
    };

    SyncGovernor() noexcept = default;
    explicit SyncGovernor(Config config) noexcept;

    LinkQuality onRttSample(double rttMs) noexcept;
    LinkQuality linkQuality() const noexcept;
    Liveness onInboundActivity(int64_t nowMs) noexcept;
    std::optional<int64_t> onSyncPresented(int64_t timestamp, int64_t nowMs) noexcept;
    PollResult poll(int64_t nowMs) noexcept;
    void reset() noexcept;

private:
    LinkHealth classifyHealth() const noexcept;

    Config config_;
    double srttMs_ = 0.0;
    double jitterMs_ = 0.0;
    uint64_t sampleCount_ = 0;
    std::optional<int64_t> lastInboundMs_;
    std::optional<int64_t> probeSentAtMs_;
};

} // namespace omg
