#pragma once

#include <QPointF>
#include <QPushButton>
#include <QSlider>
#include <QWidget>

class QLabel;

namespace duoguac {

/**
 * Relative touch/mouse trackpad surface + tactile mouse buttons for DuoLinux's
 * lower screen.
 *
 * Supports:
 * - 1-finger relative movement with acceleration
 * - 1-finger tap = left click; 2-finger tap = right click
 * - 2-finger vertical drag = scroll wheel notches
 * - Toggleable Drag Lock and dedicated Left / Middle / Right / Scroll buttons
 */
class TrackpadWidget : public QWidget {
    Q_OBJECT

public:
    explicit TrackpadWidget(QWidget* parent = nullptr, bool compact = false);

    void setSensitivity(qreal sensitivity);
    [[nodiscard]] qreal sensitivity() const noexcept { return sensitivity_; }

    void setDragLocked(bool locked);
    [[nodiscard]] bool isDragLocked() const noexcept { return dragLocked_; }

    [[nodiscard]] QPointF scaleRelativeDelta(const QPointF& rawDelta) const noexcept;

signals:
    void relativeMove(qreal dx, qreal dy);
    void mouseButtonChanged(int buttonBit, bool pressed);
    void mouseClick(int buttonBit);
    void wheelScroll(int steps);

private:
    class PadSurface;

    void handleSurfacePointerDelta(const QPointF& rawDelta);
    void handleSurfaceTap(int fingerCount);
    void handleSurfaceScrollDelta(qreal dy);

    qreal sensitivity_ = 1.4;
    bool dragLocked_ = false;
    qreal scrollAccum_ = 0.0;

    PadSurface* surface_ = nullptr;
    QPushButton* dragLockButton_ = nullptr;
    QSlider* speedSlider_ = nullptr;
    QLabel* speedValueLabel_ = nullptr;
};

} // namespace duoguac
