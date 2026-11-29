#include "ui/RemoteDisplayWidget.h"

#include "core/GuacKeysyms.h"

#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QResizeEvent>
#include <QTouchEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace duoguac {

namespace {

qreal distanceBetween(const QPointF& a, const QPointF& b)
{
    const qreal dx = a.x() - b.x();
    const qreal dy = a.y() - b.y();
    return std::hypot(dx, dy);
}

void drawFallbackCursor(QPainter& painter, const QPointF& tip)
{
    QPolygonF arrow;
    arrow << tip
          << tip + QPointF(0.0, 16.0)
          << tip + QPointF(4.5, 12.0)
          << tip + QPointF(8.0, 19.0)
          << tip + QPointF(10.5, 17.8)
          << tip + QPointF(7.2, 11.0)
          << tip + QPointF(12.5, 11.0);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(QColor(20, 20, 20), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(QColor(250, 250, 250));
    painter.drawPolygon(arrow);
    painter.restore();
}

} // namespace

RemoteDisplayWidget::RemoteDisplayWidget(QWidget* parent)
    : QWidget(parent)
{
    setAttribute(Qt::WA_AcceptTouchEvents, true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
}

void RemoteDisplayWidget::setDisplay(GuacDisplay* display)
{
    if (display_ != nullptr) {
        disconnect(display_, nullptr, this, nullptr);
    }
    display_ = display;
    if (display_ != nullptr) {
        viewport_.setRemoteSize(display_->size());
        connect(display_, &GuacDisplay::frameReady, this, [this](qint64) { update(); });
        connect(display_, &GuacDisplay::resized, this, [this](const QSize& s) {
            viewport_.setRemoteSize(s);
            update();
        });
        connect(display_, &GuacDisplay::cursorChanged, this, [this](const QImage&, const QPoint&) {
            update();
        });
        connect(display_, &GuacDisplay::cursorMoved, this, [this](const QPoint&) {
            update();
        });
    }
    update();
}

void RemoteDisplayWidget::setStatusOverlay(const QString& text, bool visible)
{
    statusText_ = text;
    statusVisible_ = visible;
    update();
}

void RemoteDisplayWidget::setFitMode(ViewportModel::FitMode mode)
{
    viewport_.setFitMode(mode);
    update();
}

void RemoteDisplayWidget::zoomBy(qreal factor)
{
    const QPointF center(static_cast<qreal>(width()) * 0.5, static_cast<qreal>(height()) * 0.5);
    viewport_.zoomAt(center, factor);
    update();
}

void RemoteDisplayWidget::resetZoom()
{
    viewport_.resetZoom();
    update();
}

void RemoteDisplayWidget::followRemotePoint(const QPointF& remotePos)
{
    viewport_.ensureVisible(remotePos);
    update();
}

QPoint RemoteDisplayWidget::mapToRemoteInt(const QPointF& screenPos) const
{
    const QSize rSize = viewport_.remoteSize();
    if (rSize.isEmpty()) {
        return {0, 0};
    }
    const QPointF pt = viewport_.screenToRemote(screenPos);
    const int rx = std::clamp(static_cast<int>(std::floor(pt.x())), 0, rSize.width() - 1);
    const int ry = std::clamp(static_cast<int>(std::floor(pt.y())), 0, rSize.height() - 1);
    return {rx, ry};
}

int RemoteDisplayWidget::qtButtonsToGuacMask(Qt::MouseButtons buttons)
{
    int mask = 0;
    if (buttons.testFlag(Qt::LeftButton)) {
        mask |= 1;
    }
    if (buttons.testFlag(Qt::MiddleButton)) {
        mask |= 2;
    }
    if (buttons.testFlag(Qt::RightButton)) {
        mask |= 4;
    }
    return mask;
}

void RemoteDisplayWidget::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.fillRect(rect(), QColor(0, 0, 0));

    if (display_ != nullptr) {
        viewport_.setRemoteSize(display_->size());
        const QImage frame = display_->renderComposite();
        if (!frame.isNull()) {
            const qreal scale = viewport_.effectiveScale();
            painter.setRenderHint(QPainter::SmoothPixmapTransform, std::abs(scale - 1.0) > 0.001);
            painter.drawImage(viewport_.contentRect(), frame);
        }

        if (!display_->size().isEmpty() && display_->isCursorVisible()) {
            const QImage cursorImg = display_->cursorImage();
            const QPoint cPos = display_->cursorPos();
            const QPoint hotspot = display_->cursorHotspot();
            const qreal scale = viewport_.effectiveScale();

            if (!cursorImg.isNull()) {
                const QPointF topLeft = viewport_.remoteToScreen(
                    QPointF(cPos.x() - hotspot.x(), cPos.y() - hotspot.y()));
                const QRectF target(
                    topLeft.x(),
                    topLeft.y(),
                    static_cast<qreal>(cursorImg.width()) * scale,
                    static_cast<qreal>(cursorImg.height()) * scale);
                painter.drawImage(target, cursorImg);
            } else {
                drawFallbackCursor(painter, viewport_.remoteToScreen(QPointF(cPos)));
            }
        }
    }

    if (statusVisible_ && !statusText_.isEmpty()) {
        painter.save();
        painter.setRenderHint(QPainter::Antialiasing, true);
        QFont f = font();
        f.setPointSize(11);
        f.setWeight(QFont::DemiBold);
        painter.setFont(f);

        const QFontMetrics fm(f);
        const QRect textBounds = fm.boundingRect(
            QRect(0, 0, std::max(240, width() - 48), 200),
            Qt::AlignCenter | Qt::TextWordWrap,
            statusText_);
        const QRectF pillRect(
            (width() - (textBounds.width() + 36)) * 0.5,
            (height() - (textBounds.height() + 24)) * 0.5,
            textBounds.width() + 36,
            textBounds.height() + 24);
        painter.setPen(QPen(QColor(80, 92, 110), 1.0));
        painter.setBrush(QColor(18, 22, 28, 220));
        painter.drawRoundedRect(pillRect, 12.0, 12.0);
        painter.setPen(QColor(235, 240, 248));
        painter.drawText(pillRect, Qt::AlignCenter | Qt::TextWordWrap, statusText_);
        painter.restore();
    }
}

void RemoteDisplayWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    viewport_.setViewportSize(QSizeF(event->size()));
}

void RemoteDisplayWidget::mousePressEvent(QMouseEvent* event)
{
    setFocus(Qt::MouseFocusReason);
    if (pinchActive_ || viewport_.remoteSize().isEmpty()) {
        return;
    }
    const QPoint pt = mapToRemoteInt(event->position());
    const int mask = qtButtonsToGuacMask(event->buttons());
    mouseButtonsDown_ = mask;
    lastMouseRemotePos_ = pt;
    emit mouseInput(pt.x(), pt.y(), mask);
    event->accept();
}

void RemoteDisplayWidget::mouseMoveEvent(QMouseEvent* event)
{
    if (pinchActive_ || viewport_.remoteSize().isEmpty()) {
        return;
    }
    const QPoint pt = mapToRemoteInt(event->position());
    const int mask = qtButtonsToGuacMask(event->buttons());
    mouseButtonsDown_ = mask;
    lastMouseRemotePos_ = pt;
    emit mouseInput(pt.x(), pt.y(), mask);
    event->accept();
}

void RemoteDisplayWidget::mouseReleaseEvent(QMouseEvent* event)
{
    if (pinchActive_ || viewport_.remoteSize().isEmpty()) {
        return;
    }
    const QPoint pt = mapToRemoteInt(event->position());
    const int mask = qtButtonsToGuacMask(event->buttons());
    mouseButtonsDown_ = mask;
    lastMouseRemotePos_ = pt;
    emit mouseInput(pt.x(), pt.y(), mask);
    event->accept();
}

void RemoteDisplayWidget::wheelEvent(QWheelEvent* event)
{
    if (viewport_.remoteSize().isEmpty()) {
        return;
    }
    const QPoint pt = mapToRemoteInt(event->position());
    const int deltaY = event->angleDelta().y();
    if (deltaY != 0) {
        const int steps = std::max(1, std::abs(deltaY) / 120);
        const int bit = (deltaY > 0) ? 8 : 16;
        for (int i = 0; i < steps; ++i) {
            emit mouseInput(pt.x(), pt.y(), bit);
            emit mouseInput(pt.x(), pt.y(), 0);
        }
    }
    event->accept();
}

void RemoteDisplayWidget::keyPressEvent(QKeyEvent* event)
{
    const uint32_t ks = qtKeyToKeysym(event->key(), event->text());
    if (ks != 0) {
        emit keyInput(true, ks);
        event->accept();
        return;
    }
    QWidget::keyPressEvent(event);
}

void RemoteDisplayWidget::keyReleaseEvent(QKeyEvent* event)
{
    const uint32_t ks = qtKeyToKeysym(event->key(), event->text());
    if (ks != 0) {
        emit keyInput(false, ks);
        event->accept();
        return;
    }
    QWidget::keyReleaseEvent(event);
}

bool RemoteDisplayWidget::focusNextPrevChild(bool)
{
    return false;
}

bool RemoteDisplayWidget::event(QEvent* ev)
{
    switch (ev->type()) {
    case QEvent::TouchBegin:
    case QEvent::TouchUpdate:
    case QEvent::TouchEnd:
    case QEvent::TouchCancel:
        if (handleTouchEvent(static_cast<QTouchEvent*>(ev))) {
            return true;
        }
        break;
    default:
        break;
    }
    return QWidget::event(ev);
}

bool RemoteDisplayWidget::handleTouchEvent(QTouchEvent* touchEvent)
{
    const auto& points = touchEvent->points();
    if (points.size() >= 2) {
        const QPointF p0 = points[0].position();
        const QPointF p1 = points[1].position();
        const qreal span = distanceBetween(p0, p1);
        const QPointF center = (p0 + p1) * 0.5;

        if (!pinchActive_ || touchEvent->type() == QEvent::TouchBegin) {
            if (!pinchActive_ && mouseButtonsDown_ != 0) {
                emit mouseInput(lastMouseRemotePos_.x(), lastMouseRemotePos_.y(), 0);
                mouseButtonsDown_ = 0;
            }
            pinchActive_ = true;
            lastPinchSpan_ = span;
            lastPinchCenter_ = center;
        } else if (touchEvent->type() == QEvent::TouchUpdate) {
            if (lastPinchSpan_ > 8.0 && span > 8.0) {
                const qreal factor = span / lastPinchSpan_;
                viewport_.zoomAt(center, factor);
            }
            viewport_.panBy(center - lastPinchCenter_);
            lastPinchSpan_ = span;
            lastPinchCenter_ = center;
            update();
        } else {
            pinchActive_ = false;
        }
        touchEvent->accept();
        return true;
    }

    if (pinchActive_ && (touchEvent->type() == QEvent::TouchEnd || touchEvent->type() == QEvent::TouchCancel)) {
        pinchActive_ = false;
        touchEvent->accept();
        return true;
    }

    // Let Qt synthesize single-finger touch into mouse press/move/release when not pinching.
    return false;
}

} // namespace duoguac
