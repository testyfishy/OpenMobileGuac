#pragma once

#include <cstdint>
#include <optional>

namespace duoguac {

/**
 * Closed-loop Sync ACK governor & Jacobson/Karels link quality estimator
 * matching `protocol-conformance/vectors/sync_governor.json`.
 */
class SyncGovernor {
public:
    struct Config {
        double ewmaAlpha = 0.25;
        double jitterBeta = 0.25;
        int64_t minGestureAckDelayMs = 80;
        int64_t maxGestureAckDelayMs = 200;
        int64_t defaultGestureAckDelayMs = 100;
        int64_t probeIdleThresholdMs = 2500;
        int64_t probeResponseTimeoutMs = 2500;
    };

    enum class LinkHealth {
        Unknown,
        Good,
        Fair,
        Poor,
    };

    enum class Liveness {
        Alive,
        Probing,
        Zombie,
    };

    enum class SyncAction {
        None,
        AckNow,
        Defer,
    };

    struct LinkQuality {
        double srttMs = 0.0;
        double jitterMs = 0.0;
        int sampleCount = 0;
        LinkHealth health = LinkHealth::Unknown;
    };

    struct SyncDecision {
        SyncAction action = SyncAction::None;
        int64_t timestamp = 0;
        int64_t delayMs = 0;
        int64_t scheduledAtMs = 0;
    };

    struct PollResult {
        std::optional<int64_t> ackTimestamp;
        Liveness liveness = Liveness::Alive;
        bool shouldProbe = false;
    };

    SyncGovernor() noexcept = default;
    explicit SyncGovernor(Config config) noexcept;

    LinkQuality onRttSample(double rttMs) noexcept;
    Liveness onInboundActivity(int64_t nowMs) noexcept;
    SyncDecision onSyncPresented(int64_t timestamp, int64_t nowMs) noexcept;
    SyncDecision setGestureActive(bool active, int64_t nowMs) noexcept;
    PollResult poll(int64_t nowMs) noexcept;
    [[nodiscard]] std::optional<int64_t> pollDeferredAck(int64_t nowMs) noexcept;
    void reset() noexcept;

    [[nodiscard]] LinkQuality linkQuality() const noexcept;
    [[nodiscard]] bool isGestureActive() const noexcept { return gestureActive_; }
    [[nodiscard]] bool hasPendingAck() const noexcept { return pendingSyncTs_.has_value(); }
    [[nodiscard]] int64_t scheduledAckAtMs() const noexcept { return scheduledAtMs_; }
    [[nodiscard]] const Config& config() const noexcept { return config_; }

private:
    [[nodiscard]] LinkHealth classifyHealth() const noexcept;
    [[nodiscard]] int64_t computeGestureDelayMs() const noexcept;
    void clearDeferred() noexcept;

    Config config_;
    double srttMs_ = 0.0;
    double jitterMs_ = 0.0;
    int sampleCount_ = 0;

    bool gestureActive_ = false;
    std::optional<int64_t> pendingSyncTs_;
    std::optional<int64_t> firstDeferredAtMs_;
    int64_t scheduledAtMs_ = 0;

    std::optional<int64_t> lastInboundMs_;
    std::optional<int64_t> probeSentAtMs_;
};

} // namespace duoguac
