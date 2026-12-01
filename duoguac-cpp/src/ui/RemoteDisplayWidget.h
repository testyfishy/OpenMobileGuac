#pragma once

#include "session/GuacDisplay.h"
#include "ui/ViewportModel.h"

#include <QImage>
#include <QPointF>
#include <QRect>
#include <QString>
#include <QWidget>

#include <cstdint>
#include <optional>

class QTouchEvent;

namespace duoguac {

/**
 * Pure remote-desktop canvas widget intended for the upper DuoLinux screen.
 *
 * Features:
 * - Dirty-region cached frame rendering (zero recompositing on cursor-only moves)
 * - Damage-guided Smart Viewport Follow when zoomed (cancelled on user pan)
 * - Zero-bandwidth 3x Precision Optical Loupe overlay (edge-clamped around cursor)
 * - High-RTT translucent Speculative Local Echo overlay pill
 * - Frozen last-frame hold with subtle non-blocking reconnect banner during recovery
 */
class RemoteDisplayWidget : public QWidget {
    Q_OBJECT

public:
    explicit RemoteDisplayWidget(QWidget* parent = nullptr);

    void setDisplay(GuacDisplay* display);
    void setStatusOverlay(const QString& text, bool visible);
    void setReconnectBanner(const QString& text, bool visible);

    void setFitMode(ViewportModel::FitMode mode);
    [[nodiscard]] ViewportModel::FitMode fitMode() const noexcept { return viewport_.fitMode(); }
    void zoomBy(qreal factor);
    void resetZoom();
    void followRemotePoint(const QPointF& remotePos);
    void followDamagePoint(const QPointF& remotePos);

    void setSmartFollowEnabled(bool enabled);
    [[nodiscard]] bool isSmartFollowEnabled() const noexcept { return smartFollowEnabled_; }

    void setLoupeEnabled(bool enabled);
    [[nodiscard]] bool isLoupeEnabled() const noexcept { return loupeEnabled_; }

    void setPredictiveEchoText(const QString& text);
    [[nodiscard]] QString predictiveEchoText() const { return predictiveEchoText_; }

    [[nodiscard]] const ViewportModel& viewport() const noexcept { return viewport_; }

signals:
    void mouseInput(int remoteX, int remoteY, int buttonMask);
    void keyInput(bool pressed, uint32_t keysym);
    void framePresented(qint64 timestamp);
    void gestureActiveChanged(bool active);
    void userPanned();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    bool focusNextPrevChild(bool next) override;
    bool event(QEvent* event) override;

private:
    QPoint mapToRemoteInt(const QPointF& screenPos) const;
    QRect cursorScreenRect(const QPoint& remoteCursorPos) const;
    QRect loupeScreenRect(const QPoint& remoteCursorPos) const;
    void drawPrecisionLoupe(QPainter& painter, const QImage& frame, const QPoint& remoteCursorPos) const;
    void drawPredictiveEchoPill(QPainter& painter) const;
    void drawReconnectBanner(QPainter& painter) const;
    static int qtButtonsToGuacMask(Qt::MouseButtons buttons);
    bool handleTouchEvent(QTouchEvent* touchEvent);

    GuacDisplay* display_ = nullptr;
    ViewportModel viewport_;
    QImage cachedFrame_;
    QImage frozenFrame_;
    uint64_t cachedRevision_ = 0;
    std::optional<qint64> pendingPresentTimestamp_;

    QString statusText_;
    bool statusVisible_ = false;
    QString reconnectBannerText_;
    bool reconnectBannerVisible_ = false;

    bool smartFollowEnabled_ = true;
    bool loupeEnabled_ = false;
    QString predictiveEchoText_;

    bool pinchActive_ = false;
    qreal lastPinchSpan_ = 0.0;
    QPointF lastPinchCenter_;
    int mouseButtonsDown_ = 0;
    QPoint lastMouseRemotePos_;
    QPoint lastDrawnCursorPos_{-1, -1};
};

} // namespace duoguac
