#include "ui/ViewportModel.h"

#include <algorithm>

namespace duoguac {

namespace {

constexpr qreal kMinZoom = 0.25;
constexpr qreal kMaxZoom = 8.0;

} // namespace

void ViewportModel::setRemoteSize(const QSize& size)
{
    if (remoteSize_ == size) {
        return;
    }
    remoteSize_ = size;
    clampPan();
}

void ViewportModel::setViewportSize(const QSizeF& size)
{
    if (viewportSize_ == size) {
        return;
    }
    viewportSize_ = size;
    clampPan();
}

void ViewportModel::setFitMode(FitMode mode)
{
    fitMode_ = mode;
    zoom_ = 1.0;
    panOffset_ = QPointF(0.0, 0.0);
    clampPan();
}

qreal ViewportModel::baseScale() const noexcept
{
    if (remoteSize_.width() <= 0 || remoteSize_.height() <= 0
        || viewportSize_.width() <= 0.0 || viewportSize_.height() <= 0.0) {
        return 1.0;
    }

    const qreal sx = viewportSize_.width() / static_cast<qreal>(remoteSize_.width());
    const qreal sy = viewportSize_.height() / static_cast<qreal>(remoteSize_.height());

    switch (fitMode_) {
    case FitMode::FitScreen:
        return std::min(sx, sy);
    case FitMode::FitWidth:
        return sx;
    case FitMode::FitHeight:
        return sy;
    case FitMode::OneToOne:
        return 1.0;
    }
    return 1.0;
}

qreal ViewportModel::effectiveScale() const noexcept
{
    return std::max(0.01, baseScale() * zoom_);
}

QRectF ViewportModel::contentRect() const noexcept
{
    const qreal s = effectiveScale();
    return QRectF(
        panOffset_.x(),
        panOffset_.y(),
        static_cast<qreal>(remoteSize_.width()) * s,
        static_cast<qreal>(remoteSize_.height()) * s);
}

QPointF ViewportModel::screenToRemote(const QPointF& screenPos) const noexcept
{
    const qreal s = effectiveScale();
    return QPointF(
        (screenPos.x() - panOffset_.x()) / s,
        (screenPos.y() - panOffset_.y()) / s);
}

QPointF ViewportModel::remoteToScreen(const QPointF& remotePos) const noexcept
{
    const qreal s = effectiveScale();
    return QPointF(
        remotePos.x() * s + panOffset_.x(),
        remotePos.y() * s + panOffset_.y());
}

void ViewportModel::zoomAt(const QPointF& viewportAnchor, qreal factor)
{
    if (factor <= 0.0) {
        return;
    }
    const QPointF remoteAnchor = screenToRemote(viewportAnchor);
    zoom_ = std::clamp(zoom_ * factor, kMinZoom, kMaxZoom);
    const qreal nextScale = effectiveScale();
    panOffset_ = viewportAnchor - remoteAnchor * nextScale;
    clampPan();
}

void ViewportModel::panBy(const QPointF& delta)
{
    panOffset_ += delta;
    clampPan();
}

void ViewportModel::resetZoom()
{
    zoom_ = 1.0;
    panOffset_ = QPointF(0.0, 0.0);
    clampPan();
}

void ViewportModel::ensureVisible(const QPointF& remotePos, qreal marginPx)
{
    if (viewportSize_.isEmpty() || remoteSize_.isEmpty()) {
        return;
    }

    const qreal mx = std::min(marginPx, viewportSize_.width() * 0.25);
    const qreal my = std::min(marginPx, viewportSize_.height() * 0.25);
    const QPointF screenPt = remoteToScreen(remotePos);

    if (screenPt.x() < mx) {
        panOffset_.rx() += (mx - screenPt.x());
    } else if (screenPt.x() > viewportSize_.width() - mx) {
        panOffset_.rx() -= (screenPt.x() - (viewportSize_.width() - mx));
    }

    if (screenPt.y() < my) {
        panOffset_.ry() += (my - screenPt.y());
    } else if (screenPt.y() > viewportSize_.height() - my) {
        panOffset_.ry() -= (screenPt.y() - (viewportSize_.height() - my));
    }

    clampPan();
}

void ViewportModel::clampPan()
{
    if (remoteSize_.width() <= 0 || remoteSize_.height() <= 0
        || viewportSize_.width() <= 0.0 || viewportSize_.height() <= 0.0) {
        panOffset_ = QPointF(0.0, 0.0);
        return;
    }

    const qreal s = effectiveScale();
    const qreal contentW = static_cast<qreal>(remoteSize_.width()) * s;
    const qreal contentH = static_cast<qreal>(remoteSize_.height()) * s;

    if (contentW <= viewportSize_.width()) {
        panOffset_.setX((viewportSize_.width() - contentW) * 0.5);
    } else {
        panOffset_.setX(std::clamp(panOffset_.x(), viewportSize_.width() - contentW, 0.0));
    }

    if (contentH <= viewportSize_.height()) {
        panOffset_.setY((viewportSize_.height() - contentH) * 0.5);
    } else {
        panOffset_.setY(std::clamp(panOffset_.y(), viewportSize_.height() - contentH, 0.0));
    }
}

} // namespace duoguac
