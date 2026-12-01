#pragma once

#include <QVector>

#include <cstdint>
#include <optional>

namespace duoguac {

/**
 * Pure input coalescer matching `protocol-conformance/vectors/input_coalescer.json`.
 *
 * Coalesces pure pointer moves (same buttonMask as current) to at most 1 per frame tick,
 * suppresses duplicate states, and immediately flushes any pending move ahead of
 * button/wheel edges and keyboard events in exact protocol order.
 */
class InputCoalescer {
public:
    struct MouseEvent {
        int x = 0;
        int y = 0;
        int buttonMask = 0;

        bool operator==(const MouseEvent& other) const = default;
    };

    struct EmittedEvent {
        enum class Kind {
            Mouse,
            Key,
        };

        Kind kind = Kind::Mouse;
        int x = 0;
        int y = 0;
        int buttonMask = 0;
        uint32_t keysym = 0;
        bool pressed = false;

        bool operator==(const EmittedEvent& other) const = default;
    };

    void enqueueMouse(int x, int y, int buttonMask, QVector<EmittedEvent>& out);
    void enqueueKey(uint32_t keysym, bool pressed, QVector<EmittedEvent>& out);
    void flushTick(QVector<EmittedEvent>& out);
    void reset();

    [[nodiscard]] bool hasPendingMove() const noexcept { return pendingMove_.has_value(); }
    [[nodiscard]] std::optional<MouseEvent> lastSentMouse() const noexcept { return lastSentMouse_; }

private:
    void flushPendingMove(QVector<EmittedEvent>& out);

    std::optional<MouseEvent> lastSentMouse_;
    std::optional<MouseEvent> pendingMove_;
};

} // namespace duoguac
