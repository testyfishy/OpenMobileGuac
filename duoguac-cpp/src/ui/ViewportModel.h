#pragma once

#include <QPointF>
#include <QRectF>
#include <QSize>
#include <QSizeF>
#include <QtGlobal>

namespace duoguac {

/**
 * Pure viewport transform model mapping between remote desktop pixels and
 * screen coordinates across FitScreen / FitWidth / FitHeight / OneToOne modes.
 */
class ViewportModel {
public:
    enum class FitMode {
        FitScreen,
        FitWidth,
        FitHeight,
        OneToOne,
    };

    void setRemoteSize(const QSize& size);
    void setViewportSize(const QSizeF& size);
    void setFitMode(FitMode mode);

    [[nodiscard]] const QSize& remoteSize() const noexcept { return remoteSize_; }
    [[nodiscard]] const QSizeF& viewportSize() const noexcept { return viewportSize_; }
    [[nodiscard]] FitMode fitMode() const noexcept { return fitMode_; }
    [[nodiscard]] qreal zoom() const noexcept { return zoom_; }
    [[nodiscard]] const QPointF& panOffset() const noexcept { return panOffset_; }

    [[nodiscard]] qreal baseScale() const noexcept;
    [[nodiscard]] qreal effectiveScale() const noexcept;
    [[nodiscard]] QRectF contentRect() const noexcept;

    [[nodiscard]] QPointF screenToRemote(const QPointF& screenPos) const noexcept;
    [[nodiscard]] QPointF remoteToScreen(const QPointF& remotePos) const noexcept;

    void zoomAt(const QPointF& viewportAnchor, qreal factor);
    void panBy(const QPointF& delta);
    void resetZoom();
    void ensureVisible(const QPointF& remotePos, qreal marginPx = 24.0);

private:
    void clampPan();

    QSize remoteSize_;
    QSizeF viewportSize_;
    FitMode fitMode_ = FitMode::FitScreen;
    qreal zoom_ = 1.0;
    QPointF panOffset_;
};

} // namespace duoguac
