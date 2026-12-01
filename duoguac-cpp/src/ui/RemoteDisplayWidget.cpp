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

constexpr int kLoupeDiameterPx = 148;
constexpr qreal kLoupeZoomFactor = 3.0;
constexpr int kLoupeMarginPx = 12;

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
    cachedFrame_ = QImage();
    cachedRevision_ = 0;
    pendingPresentTimestamp_.reset();
    lastDrawnCursorPos_ = QPoint(-1, -1);

    if (display_ != nullptr) {
        viewport_.setRemoteSize(display_->size());
        connect(
            display_,
            &GuacDisplay::frameReadyWithDamage,
            this,
            [this](qint64 timestamp, const QVector<QRect>& damageRects) {
                pendingPresentTimestamp_ = timestamp;
                if (display_ == nullptr) {
                    return;
                }
                const uint64_t rev = display_->compositeRevision();
                if (rev != cachedRevision_ || cachedFrame_.isNull()) {
                    cachedFrame_ = display_->renderComposite();
                    cachedRevision_ = rev;
                    if (!cachedFrame_.isNull()) {
                        frozenFrame_ = cachedFrame_;
                    }
                }
                if (damageRects.isEmpty() || loupeEnabled_ || statusVisible_ || reconnectBannerVisible_) {
                    update();
                    return;
                }
                QRegion dirtyScreen;
                for (const QRect& r : damageRects) {
                    const QPointF tl = viewport_.remoteToScreen(QPointF(r.topLeft()));
                    const QPointF br = viewport_.remoteToScreen(QPointF(r.bottomRight() + QPoint(1, 1)));
                    dirtyScreen += QRectF(tl, br).toAlignedRect().adjusted(-2, -2, 2, 2);
                }
                if (dirtyScreen.isEmpty()) {
                    update();
                } else {
                    update(dirtyScreen.intersected(rect()));
                }
            });
        connect(display_, &GuacDisplay::resized, this, [this](const QSize& s) {
            viewport_.setRemoteSize(s);
            cachedFrame_ = QImage();
            cachedRevision_ = 0;
            update();
        });
        connect(display_, &GuacDisplay::cursorChanged, this, [this](const QImage&, const QPoint&) {
            if (display_ != nullptr) {
                update(cursorScreenRect(display_->cursorPos()).adjusted(-8, -8, 8, 8));
            } else {
                update();
            }
        });
        connect(display_, &GuacDisplay::cursorMoved, this, [this](const QPoint& pos) {
            QRegion dirty;
            if (lastDrawnCursorPos_.x() >= 0) {
                dirty += cursorScreenRect(lastDrawnCursorPos_);
                if (loupeEnabled_) {
                    dirty += loupeScreenRect(lastDrawnCursorPos_);
                }
            }
            dirty += cursorScreenRect(pos);
            if (loupeEnabled_) {
                dirty += loupeScreenRect(pos);
            }
            lastDrawnCursorPos_ = pos;
            const QRegion clipped = dirty.intersected(rect());
            if (clipped.isEmpty()) {
                update();
            } else {
                update(clipped);
            }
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

void RemoteDisplayWidget::setReconnectBanner(const QString& text, bool visible)
{
    reconnectBannerText_ = text;
    reconnectBannerVisible_ = visible;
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

void RemoteDisplayWidget::followDamagePoint(const QPointF& remotePos)
{
    if (!smartFollowEnabled_) {
        return;
    }
    const QRectF content = viewport_.contentRect();
    const bool isZoomedIn = viewport_.zoom() > 1.01
        || content.width() > static_cast<qreal>(width()) + 1.0
        || content.height() > static_cast<qreal>(height()) + 1.0;
    if (!isZoomedIn) {
        return;
    }
    const QPointF before = viewport_.panOffset();
    viewport_.ensureVisible(remotePos, 56.0);
    if (viewport_.panOffset() != before) {
        update();
    }
}

void RemoteDisplayWidget::setSmartFollowEnabled(bool enabled)
{
    smartFollowEnabled_ = enabled;
}

void RemoteDisplayWidget::setLoupeEnabled(bool enabled)
{
    if (loupeEnabled_ == enabled) {
        return;
    }
    loupeEnabled_ = enabled;
    update();
}

void RemoteDisplayWidget::setPredictiveEchoText(const QString& text)
{
    if (predictiveEchoText_ == text) {
        return;
    }
    predictiveEchoText_ = text;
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

QRect RemoteDisplayWidget::cursorScreenRect(const QPoint& remoteCursorPos) const
{
    if (display_ == nullptr || display_->size().isEmpty()) {
        return {};
    }
    const QImage cursorImg = display_->cursorImage();
    const QPoint hotspot = display_->cursorHotspot();
    const qreal scale = viewport_.effectiveScale();
    if (!cursorImg.isNull()) {
        const QPointF topLeft = viewport_.remoteToScreen(
            QPointF(remoteCursorPos.x() - hotspot.x(), remoteCursorPos.y() - hotspot.y()));
        return QRectF(
            topLeft.x() - 2.0,
            topLeft.y() - 2.0,
            static_cast<qreal>(cursorImg.width()) * scale + 4.0,
            static_cast<qreal>(cursorImg.height()) * scale + 4.0)
            .toAlignedRect();
    }
    const QPointF tip = viewport_.remoteToScreen(QPointF(remoteCursorPos));
    return QRectF(tip.x() - 4.0, tip.y() - 4.0, 22.0, 26.0).toAlignedRect();
}

QRect RemoteDisplayWidget::loupeScreenRect(const QPoint& remoteCursorPos) const
{
    const int diameter = std::min(kLoupeDiameterPx, std::max(64, std::min(width(), height()) - 16));
    const int radius = diameter / 2;
    const QPointF screenCursor = viewport_.remoteToScreen(QPointF(remoteCursorPos));

    // Place loupe above the cursor when room exists, otherwise below, and strictly clamp inside widget bounds.
    int cx = static_cast<int>(std::round(screenCursor.x()));
    int cy = static_cast<int>(std::round(screenCursor.y())) - radius - 26;
    if (cy - radius < kLoupeMarginPx) {
        cy = static_cast<int>(std::round(screenCursor.y())) + radius + 26;
    }

    const int minCx = radius + kLoupeMarginPx;
    const int maxCx = std::max(minCx, width() - radius - kLoupeMarginPx);
    const int minCy = radius + kLoupeMarginPx;
    const int maxCy = std::max(minCy, height() - radius - kLoupeMarginPx);

    cx = std::clamp(cx, minCx, maxCx);
    cy = std::clamp(cy, minCy, maxCy);

    return QRect(cx - radius - 4, cy - radius - 4, diameter + 8, diameter + 8);
}

void RemoteDisplayWidget::drawPrecisionLoupe(
    QPainter& painter,
    const QImage& frame,
    const QPoint& remoteCursorPos) const
{
    if (frame.isNull() || width() < 80 || height() < 80) {
        return;
    }

    const QRect outer = loupeScreenRect(remoteCursorPos);
    const QRectF circleRect = QRectF(outer).adjusted(4.0, 4.0, -4.0, -4.0);
    const qreal diameter = circleRect.width();
    const qreal srcSpan = std::max<qreal>(12.0, diameter / kLoupeZoomFactor);

    QRectF srcRect(
        static_cast<qreal>(remoteCursorPos.x()) - srcSpan * 0.5,
        static_cast<qreal>(remoteCursorPos.y()) - srcSpan * 0.5,
        srcSpan,
        srcSpan);

    // Clamp source crop cleanly within frame bounds
    const qreal maxSrcX = std::max<qreal>(0.0, static_cast<qreal>(frame.width()) - srcRect.width());
    const qreal maxSrcY = std::max<qreal>(0.0, static_cast<qreal>(frame.height()) - srcRect.height());
    srcRect.moveLeft(std::clamp(srcRect.left(), 0.0, maxSrcX));
    srcRect.moveTop(std::clamp(srcRect.top(), 0.0, maxSrcY));

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);

    QPainterPath clipCircle;
    clipCircle.addEllipse(circleRect);
    painter.setClipPath(clipCircle);
    painter.fillRect(circleRect, QColor(12, 16, 22));
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    painter.drawImage(circleRect, frame, srcRect);

    // Pixel-accurate crosshair at the mapped cursor location inside the loupe
    const qreal relX = (static_cast<qreal>(remoteCursorPos.x()) - srcRect.left()) / std::max<qreal>(1.0, srcRect.width());
    const qreal relY = (static_cast<qreal>(remoteCursorPos.y()) - srcRect.top()) / std::max<qreal>(1.0, srcRect.height());
    const QPointF crossPt(
        circleRect.left() + relX * circleRect.width(),
        circleRect.top() + relY * circleRect.height());

    painter.setPen(QPen(QColor(0, 0, 0, 170), 2.5));
    painter.drawLine(QPointF(crossPt.x() - 10.0, crossPt.y()), QPointF(crossPt.x() + 10.0, crossPt.y()));
    painter.drawLine(QPointF(crossPt.x(), crossPt.y() - 10.0), QPointF(crossPt.x(), crossPt.y() + 10.0));
    painter.setPen(QPen(QColor(96, 178, 255, 240), 1.3));
    painter.drawLine(QPointF(crossPt.x() - 10.0, crossPt.y()), QPointF(crossPt.x() + 10.0, crossPt.y()));
    painter.drawLine(QPointF(crossPt.x(), crossPt.y() - 10.0), QPointF(crossPt.x(), crossPt.y() + 10.0));

    painter.setClipping(false);
    painter.setPen(QPen(QColor(74, 152, 255, 225), 2.4));
    painter.setBrush(Qt::NoBrush);
    painter.drawEllipse(circleRect);
    painter.restore();
}

void RemoteDisplayWidget::drawPredictiveEchoPill(QPainter& painter) const
{
    if (predictiveEchoText_.isEmpty()) {
        return;
    }

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    QFont f = font();
    f.setPointSize(11);
    f.setWeight(QFont::DemiBold);
    painter.setFont(f);

    const QString shown = predictiveEchoText_.size() > 36
        ? (QStringLiteral("…") + predictiveEchoText_.right(35))
        : predictiveEchoText_;
    const QFontMetrics fm(f);
    const int textW = fm.horizontalAdvance(shown);
    const int pillW = std::clamp(textW + 28, 48, std::max(64, width() - 32));
    const int pillH = fm.height() + 14;
    const QRectF pillRect(
        (width() - pillW) * 0.5,
        std::max(10, height() - pillH - 16),
        pillW,
        pillH);

    painter.setPen(QPen(QColor(96, 165, 250, 170), 1.1));
    painter.setBrush(QColor(15, 22, 34, 195));
    painter.drawRoundedRect(pillRect, 10.0, 10.0);
    painter.setPen(QColor(226, 238, 255, 235));
    painter.drawText(pillRect.adjusted(10, 0, -10, 0), Qt::AlignCenter, shown);
    painter.restore();
}

void RemoteDisplayWidget::drawReconnectBanner(QPainter& painter) const
{
    if (!reconnectBannerVisible_ || reconnectBannerText_.isEmpty()) {
        return;
    }

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    QFont f = font();
    f.setPointSize(10);
    f.setWeight(QFont::DemiBold);
    painter.setFont(f);

    const QFontMetrics fm(f);
    const int textW = fm.horizontalAdvance(reconnectBannerText_);
    const int pillW = std::clamp(textW + 32, 160, std::max(180, width() - 24));
    const int pillH = fm.height() + 14;
    const QRectF pillRect((width() - pillW) * 0.5, 12.0, pillW, pillH);

    painter.setPen(QPen(QColor(245, 185, 83, 210), 1.2));
    painter.setBrush(QColor(33, 26, 15, 215));
    painter.drawRoundedRect(pillRect, 10.0, 10.0);
    painter.setPen(QColor(253, 230, 178));
    painter.drawText(pillRect.adjusted(10, 0, -10, 0), Qt::AlignCenter, reconnectBannerText_);
    painter.restore();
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

    QImage activeFrame;
    if (display_ != nullptr) {
        viewport_.setRemoteSize(display_->size());
        const uint64_t rev = display_->compositeRevision();
        if (rev != cachedRevision_ || cachedFrame_.isNull()) {
            cachedFrame_ = display_->renderComposite();
            cachedRevision_ = rev;
            if (!cachedFrame_.isNull()) {
                frozenFrame_ = cachedFrame_;
            }
        }
        activeFrame = cachedFrame_;
    }

    // Hold frozen last frame during zombie-tunnel / transient reconnect recovery.
    if (activeFrame.isNull() && reconnectBannerVisible_ && !frozenFrame_.isNull()) {
        viewport_.setRemoteSize(frozenFrame_.size());
        activeFrame = frozenFrame_;
    }

    const QRectF content = viewport_.contentRect();
    if (activeFrame.isNull() || !content.contains(QRectF(rect()))) {
        painter.fillRect(rect(), QColor(0, 0, 0));
    }

    if (!activeFrame.isNull()) {
        const qreal scale = viewport_.effectiveScale();
        painter.setRenderHint(QPainter::SmoothPixmapTransform, std::abs(scale - 1.0) > 0.001);
        painter.drawImage(content, activeFrame);
    }

    if (display_ != nullptr && !display_->size().isEmpty() && display_->isCursorVisible()) {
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

        if (loupeEnabled_ && !activeFrame.isNull()) {
            drawPrecisionLoupe(painter, activeFrame, cPos);
        }
    }

    drawPredictiveEchoPill(painter);

    if (reconnectBannerVisible_ && !activeFrame.isNull()) {
        drawReconnectBanner(painter);
    } else if (statusVisible_ && !statusText_.isEmpty()) {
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

    if (pendingPresentTimestamp_.has_value()) {
        const qint64 ts = *pendingPresentTimestamp_;
        pendingPresentTimestamp_.reset();
        emit framePresented(ts);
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
    if (pt == lastMouseRemotePos_ && mask == mouseButtonsDown_) {
        event->accept();
        return;
    }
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
            const bool wasActive = pinchActive_;
            pinchActive_ = true;
            lastPinchSpan_ = span;
            lastPinchCenter_ = center;
            if (!wasActive) {
                emit gestureActiveChanged(true);
            }
        } else if (touchEvent->type() == QEvent::TouchUpdate) {
            if (lastPinchSpan_ > 8.0 && span > 8.0) {
                const qreal factor = span / lastPinchSpan_;
                viewport_.zoomAt(center, factor);
            }
            viewport_.panBy(center - lastPinchCenter_);
            lastPinchSpan_ = span;
            lastPinchCenter_ = center;
            emit userPanned();
            update();
        } else {
            if (pinchActive_) {
                pinchActive_ = false;
                emit gestureActiveChanged(false);
            }
        }
        touchEvent->accept();
        return true;
    }

    if (pinchActive_ && (touchEvent->type() == QEvent::TouchEnd || touchEvent->type() == QEvent::TouchCancel)) {
        pinchActive_ = false;
        emit gestureActiveChanged(false);
        touchEvent->accept();
        return true;
    }

    return false;
}

} // namespace duoguac
