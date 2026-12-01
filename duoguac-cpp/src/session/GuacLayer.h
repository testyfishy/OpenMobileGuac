#pragma once

#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QSize>
#include <QTransform>
#include <QVector>
#include <QtGlobal>

namespace duoguac {

/**
 * Software 2D drawing surface implementing Guacamole.Layer semantics.
 *
 * Maintains an ARGB32_Premultiplied backing QImage, persistent vector path,
 * affine transform, clip region, Porter-Duff channel mask, and save/restore stack.
 */
class GuacLayer {
public:
    explicit GuacLayer(int width = 0, int height = 0, bool autosize = false);

    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }
    [[nodiscard]] QSize size() const noexcept { return QSize(width_, height_); }
    [[nodiscard]] bool isEmpty() const noexcept { return empty_; }
    [[nodiscard]] bool autosize() const noexcept { return autosize_; }
    void setAutosize(bool autosize) noexcept { autosize_ = autosize; }

    /** Returns an exact-sized QImage copy/view matching logical (width(), height()). */
    [[nodiscard]] QImage toImage() const;

    /** Returns the transformed integer bounding rect of the current vector path. */
    [[nodiscard]] QRect currentPathBoundingRect(qreal pad = 0.0) const;

    void resize(int newWidth, int newHeight);
    void setChannelMask(int mask);
    void setMiterLimit(qreal limit);

    void drawImage(int x, int y, const QImage& img);
    void copy(
        const GuacLayer& src,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstX,
        int dstY);
    void put(
        const GuacLayer& src,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstX,
        int dstY);
    void transfer(
        const GuacLayer& src,
        int srcX,
        int srcY,
        int srcW,
        int srcH,
        int dstX,
        int dstY,
        int functionIndex);

    void moveTo(qreal x, qreal y);
    void lineTo(qreal x, qreal y);
    void curveTo(qreal cp1x, qreal cp1y, qreal cp2x, qreal cp2y, qreal x, qreal y);
    void arc(
        qreal x,
        qreal y,
        qreal radius,
        qreal startAngleRad,
        qreal endAngleRad,
        bool counterclockwise);
    void rect(qreal x, qreal y, qreal w, qreal h);
    void closePath();
    void clip();

    void strokeColor(
        int capIndex,
        int joinIndex,
        qreal thickness,
        int r,
        int g,
        int b,
        int a);
    void fillColor(int r, int g, int b, int a);
    void strokeLayer(int capIndex, int joinIndex, qreal thickness, const GuacLayer& src);
    void fillLayer(const GuacLayer& src);

    void push();
    void pop();
    void reset();

    void setTransform(qreal a, qreal b, qreal c, qreal d, qreal e, qreal f);
    void transform(qreal a, qreal b, qreal c, qreal d, qreal e, qreal f);

    // Visible layer hierarchy metadata (used for layer index >= 0)
    int parentIndex = -1;
    int x = 0;
    int y = 0;
    int z = 0;
    int alpha = 255;
    quint64 creationOrder = 0;
    QTransform distortTransform;

private:
    struct DrawState {
        QTransform transform;
        QPainterPath clipPath;
        bool hasClip = false;
        QPainter::CompositionMode compositionMode = QPainter::CompositionMode_SourceOver;
        qreal miterLimit = 10.0;
    };

    void fitRect(int rectX, int rectY, int rectW, int rectH);
    void beginPathIfClosed();
    void configurePainter(QPainter& painter, bool applyTransform) const;

    static QPainter::CompositionMode compositionModeForMask(int mask);
    static Qt::PenCapStyle penCapForIndex(int capIndex);
    static Qt::PenJoinStyle penJoinForIndex(int joinIndex);

    int width_ = 0;
    int height_ = 0;
    bool autosize_ = false;
    bool empty_ = true;
    bool pathClosed_ = true;

    QImage image_;
    QPainterPath currentPath_;
    DrawState currentState_;
    QVector<DrawState> stateStack_;
};

} // namespace duoguac
