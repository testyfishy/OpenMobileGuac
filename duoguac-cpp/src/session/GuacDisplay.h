#pragma once

#include "session/CursorClassifier.h"
#include "session/GuacLayer.h"

#include <QImage>
#include <QObject>
#include <QPoint>
#include <QRect>
#include <QRegion>
#include <QSet>
#include <QSize>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>

namespace duoguac {

/**
 * Multi-layer Guacamole 2D display compositor with atomic frame flushing,
 * dirty-region cached compositing, and geometric cursor classification.
 *
 * Drawing operations queue into pending tasks until `flush()` (called on `sync`),
 * waiting if any async stream image decode is still blocked.
 */
class GuacDisplay : public QObject {
    Q_OBJECT

public:
    explicit GuacDisplay(QObject* parent = nullptr);

    [[nodiscard]] QSize size() const noexcept { return displaySize_; }
    [[nodiscard]] int width() const noexcept { return displaySize_.width(); }
    [[nodiscard]] int height() const noexcept { return displaySize_.height(); }

    /**
     * Composites visible layers into a cached ARGB32_Premultiplied frame image.
     * Re-composites ONLY dirty regions when possible, and returns the cached
     * composite immediately with zero recompositing on cursor-only moves.
     */
    [[nodiscard]] QImage renderComposite() const;
    [[nodiscard]] uint64_t compositeRevision() const noexcept { return compositeRevision_; }
    [[nodiscard]] QVector<QRect> lastFrameDamageRects() const { return lastFrameDamageRects_; }

    [[nodiscard]] QImage cursorImage() const { return cursorLayer_.toImage(); }
    [[nodiscard]] QPoint cursorHotspot() const noexcept { return cursorHotspot_; }
    [[nodiscard]] QPoint cursorPos() const noexcept { return cursorPos_; }
    [[nodiscard]] bool isCursorVisible() const noexcept { return cursorVisible_; }
    [[nodiscard]] CursorClassifier::Classification cursorClassification() const noexcept
    {
        return cursorClassification_;
    }
    [[nodiscard]] CursorClassifier::CursorClass cursorClass() const noexcept
    {
        return cursorClassification_.cursorClass;
    }

    // Queued display operations (executed atomically in protocol order on flush)
    void resizeLayer(int layerIndex, int width, int height);
    void setChannelMask(int layerIndex, int mask);
    void setMiterLimit(int layerIndex, qreal limit);

    void drawImage(int layerIndex, int x, int y, const QImage& img);
    void drawImageAsync(
        int layerIndex,
        int x,
        int y,
        std::shared_ptr<QImage> decodedImage,
        std::shared_ptr<std::atomic<bool>> blockedFlag);
    void notifyTaskUnblocked();

    void copy(
        int srcLayerIndex,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstLayerIndex,
        int dstX,
        int dstY);
    void put(
        int srcLayerIndex,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstLayerIndex,
        int dstX,
        int dstY);
    void transfer(
        int srcLayerIndex,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstLayerIndex,
        int dstX,
        int dstY,
        int functionIndex);

    void moveTo(int layerIndex, qreal x, qreal y);
    void lineTo(int layerIndex, qreal x, qreal y);
    void curveTo(int layerIndex, qreal cp1x, qreal cp1y, qreal cp2x, qreal cp2y, qreal x, qreal y);
    void arc(
        int layerIndex,
        qreal x,
        qreal y,
        qreal radius,
        qreal startAngleRad,
        qreal endAngleRad,
        bool counterclockwise);
    void rect(int layerIndex, qreal x, qreal y, qreal w, qreal h);
    void closePath(int layerIndex);
    void clip(int layerIndex);

    void strokeColor(
        int layerIndex,
        int capIndex,
        int joinIndex,
        qreal thickness,
        int r,
        int g,
        int b,
        int a);
    void fillColor(int layerIndex, int r, int g, int b, int a);
    void strokeLayer(
        int layerIndex,
        int capIndex,
        int joinIndex,
        qreal thickness,
        int srcLayerIndex);
    void fillLayer(int layerIndex, int srcLayerIndex);

    void push(int layerIndex);
    void pop(int layerIndex);
    void resetLayer(int layerIndex);
    void setTransform(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f);
    void transform(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f);

    void moveLayer(int layerIndex, int parentIndex, int x, int y, int z);
    void shadeLayer(int layerIndex, int alpha);
    void distortLayer(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f);
    void disposeLayer(int layerIndex);

    void setCursor(
        int hotspotX,
        int hotspotY,
        int srcLayerIndex,
        int srcX,
        int srcY,
        int srcW,
        int srcH);
    void showCursor(bool shown);
    void moveCursor(int x, int y);

    void flush(qint64 timestamp = 0, int logicalFrames = 0, std::function<void()> onFlushed = {});
    void cancelPending();
    void reset();

    [[nodiscard]] const GuacLayer* layer(int index) const;
    [[nodiscard]] int pendingFrameCount() const noexcept { return static_cast<int>(pendingFrames_.size()); }

signals:
    void resized(const QSize& size);
    void frameReady(qint64 timestamp);
    void frameReadyWithDamage(qint64 timestamp, const QVector<QRect>& damageRects);
    void cursorChanged(const QImage& image, const QPoint& hotspot);
    void cursorClassified(duoguac::CursorClassifier::CursorClass cursorClass, double confidence);
    void cursorMoved(const QPoint& pos);

private:
    struct Task {
        std::function<void()> run;
        std::shared_ptr<std::atomic<bool>> blocked;
    };

    struct Frame {
        qint64 timestamp = 0;
        int logicalFrames = 0;
        QVector<Task> tasks;
        std::function<void()> callback;

        [[nodiscard]] bool isReady() const;
    };

    void scheduleTask(
        std::function<void()> run,
        std::shared_ptr<std::atomic<bool>> blocked = {});
    void syncFlush();
    GuacLayer& ensureLayer(int index);
    void markLayerDamage(int layerIndex, const QRect& localRect);
    void markFullCompositeDirty();
    [[nodiscard]] QPoint mapLayerOriginToRoot(int layerIndex) const;
    void compositeLayerRecursive(
        QPainter& painter,
        const GuacLayer& layer,
        int layerIndex,
        qreal inheritedAlpha,
        QSet<int>& visited,
        int depth,
        const QRect* clipBounds) const;

    std::unordered_map<int, std::unique_ptr<GuacLayer>> layers_;
    QSize displaySize_;
    quint64 nextCreationOrder_ = 1;

    GuacLayer cursorLayer_{0, 0, false};
    QPoint cursorHotspot_;
    QPoint cursorPos_;
    bool cursorVisible_ = false;
    CursorClassifier::Classification cursorClassification_;

    QVector<Task> pendingTasks_;
    std::deque<Frame> pendingFrames_;
    QVector<QRect> currentFrameDamageRects_;
    QVector<QRect> lastFrameDamageRects_;

    mutable QImage cachedComposite_;
    mutable bool compositeDirty_ = true;
    mutable bool fullCompositeDirty_ = true;
    mutable QRegion dirtyCompositeRegion_;
    uint64_t compositeRevision_ = 0;

    uint64_t resetGen_ = 0;
    bool flushing_ = false;
};

} // namespace duoguac
