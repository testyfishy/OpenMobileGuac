#pragma once

#include "session/CursorClassifier.h"

#include <QPointF>
#include <QPushButton>
#include <QSlider>
#include <QWidget>

class QLabel;

namespace duoguac {

struct TrackpadSettings {
    qreal sensitivity = 1.4;
    bool pointerAcceleration = true;
    bool magneticPrecision = true;
    bool tapToLeftClick = true;
    bool twoFingerRightClick = true;
    bool twoFingerScroll = true;
    bool naturalScroll = false;
    bool showSpeedBar = false;
    bool showScrollButtons = false;

    bool operator==(const TrackpadSettings&) const = default;
};

/**
 * Relative touch/mouse trackpad surface + tactile mouse buttons for DuoLinux's
 * lower screen.
 *
 * Supports:
 * - 1-finger relative movement with optional acceleration
 * - Optional 1-finger tap = left click; 2-finger tap = right click
 * - Optional 2-finger vertical drag = scroll wheel notches (standard or natural)
 * - Toggleable Drag Lock and dedicated Left / Middle / Right buttons
 * - Optional inline Scroll buttons and Speed slider controlled via Settings
 */
class TrackpadWidget : public QWidget {
    Q_OBJECT

public:
    explicit TrackpadWidget(QWidget* parent = nullptr, bool compact = false);

    void applySettings(const TrackpadSettings& settings);
    [[nodiscard]] TrackpadSettings settings() const noexcept { return settings_; }

    void setSensitivity(qreal sensitivity);
    [[nodiscard]] qreal sensitivity() const noexcept { return settings_.sensitivity; }

    void setDragLocked(bool locked);
    [[nodiscard]] bool isDragLocked() const noexcept { return dragLocked_; }

    void setCursorClass(CursorClassifier::CursorClass cursorClass) noexcept;
    [[nodiscard]] CursorClassifier::CursorClass cursorClass() const noexcept { return cursorClass_; }

    void setLoupeActive(bool active);
    [[nodiscard]] bool isLoupeActive() const noexcept { return loupeActive_; }

    [[nodiscard]] bool isSpeedBarVisible() const noexcept;
    [[nodiscard]] bool areScrollButtonsVisible() const noexcept;

    [[nodiscard]] QPointF scaleRelativeDelta(const QPointF& rawDelta) const noexcept;

    // Public helpers for deterministic testing / programmatic input
    void triggerTapGesture(int fingerCount);
    void triggerScrollDelta(qreal dy);

signals:
    void relativeMove(qreal dx, qreal dy);
    void mouseButtonChanged(int buttonBit, bool pressed);
    void mouseClick(int buttonBit);
    void wheelScroll(int steps);
    void sensitivityChanged(qreal sensitivity);
    void loupeToggled(bool active);

private:
    class PadSurface;

    void handleSurfacePointerDelta(const QPointF& rawDelta);
    void handleSurfaceTap(int fingerCount);
    void handleSurfaceScrollDelta(qreal dy);
    void syncAuxBarVisibility();

    TrackpadSettings settings_;
    CursorClassifier::CursorClass cursorClass_ = CursorClassifier::CursorClass::Unknown;
    bool dragLocked_ = false;
    bool loupeActive_ = false;
    qreal scrollAccum_ = 0.0;

    PadSurface* surface_ = nullptr;
    QPushButton* dragLockButton_ = nullptr;
    QPushButton* loupeButton_ = nullptr;
    QWidget* auxRowWidget_ = nullptr;
    QPushButton* scrUpButton_ = nullptr;
    QPushButton* scrDnButton_ = nullptr;
    QLabel* speedLabel_ = nullptr;
    QSlider* speedSlider_ = nullptr;
    QLabel* speedValueLabel_ = nullptr;
};

} // namespace duoguac
