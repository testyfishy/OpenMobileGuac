#include "session/InputCoalescer.h"

namespace duoguac {

void InputCoalescer::flushPendingMove(QVector<EmittedEvent>& out)
{
    if (!pendingMove_.has_value()) {
        return;
    }
    const MouseEvent move = *pendingMove_;
    pendingMove_.reset();

    if (!lastSentMouse_.has_value() || *lastSentMouse_ != move) {
        out.append(EmittedEvent{
            EmittedEvent::Kind::Mouse,
            move.x,
            move.y,
            move.buttonMask,
            0,
            false,
        });
        lastSentMouse_ = move;
    }
}

void InputCoalescer::enqueueMouse(int x, int y, int buttonMask, QVector<EmittedEvent>& out)
{
    const int currentMask = lastSentMouse_.has_value() ? lastSentMouse_->buttonMask : 0;
    const MouseEvent next{x, y, buttonMask};

    if (buttonMask == currentMask) {
        if (!pendingMove_.has_value() && lastSentMouse_.has_value() && *lastSentMouse_ == next) {
            return;
        }
        pendingMove_ = next;
        return;
    }

    flushPendingMove(out);
    out.append(EmittedEvent{
        EmittedEvent::Kind::Mouse,
        x,
        y,
        buttonMask,
        0,
        false,
    });
    lastSentMouse_ = next;
}

void InputCoalescer::enqueueKey(uint32_t keysym, bool pressed, QVector<EmittedEvent>& out)
{
    flushPendingMove(out);
    out.append(EmittedEvent{
        EmittedEvent::Kind::Key,
        0,
        0,
        0,
        keysym,
        pressed,
    });
}

void InputCoalescer::flushTick(QVector<EmittedEvent>& out)
{
    flushPendingMove(out);
}

void InputCoalescer::reset()
{
    lastSentMouse_.reset();
    pendingMove_.reset();
}

} // namespace duoguac
