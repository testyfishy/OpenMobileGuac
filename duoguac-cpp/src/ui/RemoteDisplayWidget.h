#pragma once

#include "session/GuacDisplay.h"
#include "ui/ViewportModel.h"

#include <QPointF>
#include <QString>
#include <QWidget>

#include <cstdint>

class QTouchEvent;

namespace duoguac {

/**
 * Pure remote-desktop canvas widget intended for the upper DuoLinux screen.
 *
 * Displays the GuacDisplay frame with zero persistent chrome, renders the remote
 * cursor (or fallback arrow), handles direct pointer/touch/pinch/wheel input,
 * and forwards hardware keyboard events to the session.
 */
class RemoteDisplayWidget : public QWidget {
    Q_OBJECT

public:
    explicit RemoteDisplayWidget(QWidget* parent = nullptr);

    void setDisplay(GuacDisplay* display);
    void setStatusOverlay(const QString& text, bool visible);

    void setFitMode(ViewportModel::FitMode mode);
    [[nodiscard]] ViewportModel::FitMode fitMode() const noexcept { return viewport_.fitMode(); }
    void zoomBy(qreal factor);
    void resetZoom();
    void followRemotePoint(const QPointF& remotePos);

    [[nodiscard]] const ViewportModel& viewport() const noexcept { return viewport_; }

signals:
    void mouseInput(int remoteX, int remoteY, int buttonMask);
    void keyInput(bool pressed, uint32_t keysym);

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
    static int qtButtonsToGuacMask(Qt::MouseButtons buttons);
    bool handleTouchEvent(QTouchEvent* touchEvent);

    GuacDisplay* display_ = nullptr;
    ViewportModel viewport_;
    QString statusText_;
    bool statusVisible_ = false;
    bool pinchActive_ = false;
    qreal lastPinchSpan_ = 0.0;
    QPointF lastPinchCenter_;
    int mouseButtonsDown_ = 0;
    QPoint lastMouseRemotePos_;
};

} // namespace duoguac
