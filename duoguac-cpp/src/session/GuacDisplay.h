#pragma once

#include "session/GuacLayer.h"

#include <QImage>
#include <QObject>
#include <QPoint>
#include <QSet>
#include <QSize>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>

namespace duoguac {

/**
 * Multi-layer Guacamole 2D display compositor with atomic frame flushing.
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

    /** Composites visible layers into a single ARGB32_Premultiplied frame image. */
    [[nodiscard]] QImage renderComposite() const;

    [[nodiscard]] QImage cursorImage() const { return cursorLayer_.toImage(); }
    [[nodiscard]] QPoint cursorHotspot() const noexcept { return cursorHotspot_; }
    [[nodiscard]] QPoint cursorPos() const noexcept { return cursorPos_; }
    [[nodiscard]] bool isCursorVisible() const noexcept { return cursorVisible_; }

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

signals:
    void resized(const QSize& size);
    void frameReady(qint64 timestamp);
    void cursorChanged(const QImage& image, const QPoint& hotspot);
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
    void compositeLayerRecursive(
        QPainter& painter,
        const GuacLayer& layer,
        int layerIndex,
        qreal inheritedAlpha,
        QSet<int>& visited,
        int depth) const;

    std::unordered_map<int, std::unique_ptr<GuacLayer>> layers_;
    QSize displaySize_;
    quint64 nextCreationOrder_ = 1;

    GuacLayer cursorLayer_{0, 0, false};
    QPoint cursorHotspot_;
    QPoint cursorPos_;
    bool cursorVisible_ = false;

    QVector<Task> pendingTasks_;
    QVector<Frame> pendingFrames_;
    uint64_t resetGen_ = 0;
    bool flushing_ = false;
};

} // namespace duoguac
