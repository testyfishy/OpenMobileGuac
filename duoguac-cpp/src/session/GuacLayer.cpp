#include "session/GuacLayer.h"

#include <QBrush>
#include <QColor>
#include <QPen>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace duoguac {

namespace {

constexpr int kBackingGranularity = 64;
constexpr int kMaxLayerDimension = 16384;
constexpr qreal kPi = 3.14159265358979323846;
constexpr qreal kTwoPi = 2.0 * kPi;

int alignUp64(int value)
{
    if (value <= 0) {
        return 0;
    }
    return ((value + kBackingGranularity - 1) / kBackingGranularity) * kBackingGranularity;
}

bool clipCopyRects(
    int srcTotalW,
    int srcTotalH,
    int& srcX,
    int& srcY,
    int& width,
    int& height,
    int& dstX,
    int& dstY)
{
    if (srcTotalW <= 0 || srcTotalH <= 0 || width <= 0 || height <= 0) {
        return false;
    }

    if (srcX < 0) {
        width += srcX;
        dstX -= srcX;
        srcX = 0;
    }
    if (srcY < 0) {
        height += srcY;
        dstY -= srcY;
        srcY = 0;
    }
    if (srcX >= srcTotalW || srcY >= srcTotalH) {
        return false;
    }

    width = std::min(width, srcTotalW - srcX);
    height = std::min(height, srcTotalH - srcY);
    return width > 0 && height > 0;
}

uint32_t applyTransferOp(int fn, uint32_t srcPixel, uint32_t dstPixel)
{
    const uint8_t sr = static_cast<uint8_t>(qRed(srcPixel));
    const uint8_t sg = static_cast<uint8_t>(qGreen(srcPixel));
    const uint8_t sb = static_cast<uint8_t>(qBlue(srcPixel));
    const uint8_t sa = static_cast<uint8_t>(qAlpha(srcPixel));

    const uint8_t dr = static_cast<uint8_t>(qRed(dstPixel));
    const uint8_t dg = static_cast<uint8_t>(qGreen(dstPixel));
    const uint8_t db = static_cast<uint8_t>(qBlue(dstPixel));
    const uint8_t da = static_cast<uint8_t>(qAlpha(dstPixel));

    uint8_t r = dr;
    uint8_t g = dg;
    uint8_t b = db;
    uint8_t a = da;

    switch (fn & 0xF) {
    case 0x0: // BLACK
        r = g = b = 0x00;
        break;
    case 0x1: // AND
        r = sr & dr;
        g = sg & dg;
        b = sb & db;
        break;
    case 0x2: // AND inverted destination
        r = sr & static_cast<uint8_t>(~dr);
        g = sg & static_cast<uint8_t>(~dg);
        b = sb & static_cast<uint8_t>(~db);
        break;
    case 0x3: // SRC
        r = sr;
        g = sg;
        b = sb;
        a = sa;
        break;
    case 0x4: // AND inverted source
        r = static_cast<uint8_t>(~sr) & dr;
        g = static_cast<uint8_t>(~sg) & dg;
        b = static_cast<uint8_t>(~sb) & db;
        break;
    case 0x5: // DEST (no-op)
        return dstPixel;
    case 0x6: // XOR
        r = sr ^ dr;
        g = sg ^ dg;
        b = sb ^ db;
        break;
    case 0x7: // OR
        r = sr | dr;
        g = sg | dg;
        b = sb | db;
        break;
    case 0x8: // NOR
        r = static_cast<uint8_t>(~(sr | dr));
        g = static_cast<uint8_t>(~(sg | dg));
        b = static_cast<uint8_t>(~(sb | db));
        break;
    case 0x9: // XNOR
        r = static_cast<uint8_t>(~(sr ^ dr));
        g = static_cast<uint8_t>(~(sg ^ dg));
        b = static_cast<uint8_t>(~(sb ^ db));
        break;
    case 0xA: // Invert DEST
        r = static_cast<uint8_t>(~dr);
        g = static_cast<uint8_t>(~dg);
        b = static_cast<uint8_t>(~db);
        break;
    case 0xB: // OR inverted destination
        r = sr | static_cast<uint8_t>(~dr);
        g = sg | static_cast<uint8_t>(~dg);
        b = sb | static_cast<uint8_t>(~db);
        break;
    case 0xC: // Invert SRC
        r = static_cast<uint8_t>(~sr);
        g = static_cast<uint8_t>(~sg);
        b = static_cast<uint8_t>(~sb);
        a = sa;
        break;
    case 0xD: // OR inverted source
        r = static_cast<uint8_t>(~sr) | dr;
        g = static_cast<uint8_t>(~sg) | dg;
        b = static_cast<uint8_t>(~sb) | db;
        break;
    case 0xE: // NAND
        r = static_cast<uint8_t>(~(sr & dr));
        g = static_cast<uint8_t>(~(sg & dg));
        b = static_cast<uint8_t>(~(sb & db));
        break;
    case 0xF: // WHITE
        r = g = b = 0xFF;
        break;
    default:
        break;
    }

    return qRgba(r, g, b, a);
}

} // namespace

GuacLayer::GuacLayer(int width, int height, bool autosize)
    : autosize_(autosize)
{
    resize(width, height);
}

QImage GuacLayer::toImage() const
{
    if (width_ <= 0 || height_ <= 0 || image_.isNull()) {
        return {};
    }
    if (image_.width() == width_ && image_.height() == height_) {
        return image_;
    }
    return image_.copy(0, 0, width_, height_);
}

QRect GuacLayer::currentPathBoundingRect(qreal pad) const
{
    if (currentPath_.isEmpty()) {
        return {};
    }
    QRectF bounds = currentState_.transform.mapRect(currentPath_.boundingRect());
    if (pad > 0.0) {
        bounds.adjust(-pad, -pad, pad, pad);
    }
    return bounds.toAlignedRect();
}

void GuacLayer::resize(int newWidth, int newHeight)
{
    const int targetW = std::clamp(newWidth, 0, kMaxLayerDimension);
    const int targetH = std::clamp(newHeight, 0, kMaxLayerDimension);
    if (targetW == width_ && targetH == height_) {
        return;
    }

    const int backingW = autosize_ ? alignUp64(targetW) : targetW;
    const int backingH = autosize_ ? alignUp64(targetH) : targetH;

    if (backingW <= 0 || backingH <= 0) {
        image_ = QImage();
        width_ = targetW;
        height_ = targetH;
        empty_ = true;
        reset();
        return;
    }

    if (image_.width() != backingW || image_.height() != backingH) {
        QImage next(backingW, backingH, QImage::Format_ARGB32_Premultiplied);
        if (next.isNull()) {
            image_ = QImage();
            width_ = 0;
            height_ = 0;
            empty_ = true;
            reset();
            return;
        }
        next.fill(Qt::transparent);

        if (!empty_ && !image_.isNull() && width_ > 0 && height_ > 0) {
            const int copyW = std::min(width_, targetW);
            const int copyH = std::min(height_, targetH);
            if (copyW > 0 && copyH > 0) {
                QPainter p(&next);
                p.setCompositionMode(QPainter::CompositionMode_Source);
                p.drawImage(0, 0, image_, 0, 0, copyW, copyH);
            }
        }
        image_ = std::move(next);
    }

    width_ = targetW;
    height_ = targetH;
    reset();
}

void GuacLayer::fitRect(int rectX, int rectY, int rectW, int rectH)
{
    if (!autosize_) {
        return;
    }
    const int needW = std::max(width_, rectX + std::max(0, rectW));
    const int needH = std::max(height_, rectY + std::max(0, rectH));
    if (needW > width_ || needH > height_) {
        resize(needW, needH);
    }
}

void GuacLayer::beginPathIfClosed()
{
    if (pathClosed_) {
        currentPath_ = QPainterPath();
        pathClosed_ = false;
    }
}

void GuacLayer::configurePainter(QPainter& painter, bool applyTransform) const
{
    painter.setCompositionMode(currentState_.compositionMode);
    if (currentState_.hasClip) {
        painter.setClipPath(currentState_.clipPath);
    }
    if (applyTransform) {
        painter.setTransform(currentState_.transform, false);
    }
}

QPainter::CompositionMode GuacLayer::compositionModeForMask(int mask)
{
    switch (mask) {
    case 0x1:
        return QPainter::CompositionMode_DestinationIn;
    case 0x2:
        return QPainter::CompositionMode_DestinationOut;
    case 0x4:
        return QPainter::CompositionMode_SourceIn;
    case 0x6:
        return QPainter::CompositionMode_SourceAtop;
    case 0x8:
        return QPainter::CompositionMode_SourceOut;
    case 0x9:
        return QPainter::CompositionMode_DestinationAtop;
    case 0xA:
        return QPainter::CompositionMode_Xor;
    case 0xB:
        return QPainter::CompositionMode_DestinationOver;
    case 0xC:
        return QPainter::CompositionMode_Source;
    case 0xE:
        return QPainter::CompositionMode_SourceOver;
    case 0xF:
        return QPainter::CompositionMode_Plus;
    default:
        return QPainter::CompositionMode_SourceOver;
    }
}

Qt::PenCapStyle GuacLayer::penCapForIndex(int capIndex)
{
    switch (capIndex) {
    case 1:
        return Qt::RoundCap;
    case 2:
        return Qt::SquareCap;
    case 0:
    default:
        return Qt::FlatCap;
    }
}

Qt::PenJoinStyle GuacLayer::penJoinForIndex(int joinIndex)
{
    switch (joinIndex) {
    case 0:
        return Qt::BevelJoin;
    case 2:
        return Qt::RoundJoin;
    case 1:
    default:
        return Qt::MiterJoin;
    }
}

void GuacLayer::setChannelMask(int mask)
{
    currentState_.compositionMode = compositionModeForMask(mask);
}

void GuacLayer::setMiterLimit(qreal limit)
{
    currentState_.miterLimit = limit;
}

void GuacLayer::drawImage(int xPos, int yPos, const QImage& img)
{
    if (img.isNull()) {
        return;
    }
    if (autosize_) {
        fitRect(xPos, yPos, img.width(), img.height());
    }
    if (image_.isNull() || width_ <= 0 || height_ <= 0) {
        return;
    }

    QPainter p(&image_);
    configurePainter(p, true);
    p.drawImage(xPos, yPos, img);
    empty_ = false;
}

void GuacLayer::copy(
    const GuacLayer& src,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstX,
    int dstY)
{
    if (!clipCopyRects(src.width_, src.height_, srcX, srcY, srcW, srcH, dstX, dstY)) {
        return;
    }
    if (src.image_.isNull()) {
        return;
    }

    // Snapshot before autosize resize or overlapping self-copy.
    const QImage srcSlice = (&src == this)
        ? src.image_.copy(srcX, srcY, srcW, srcH)
        : QImage();

    if (autosize_) {
        fitRect(dstX, dstY, srcW, srcH);
    }
    if (image_.isNull() || width_ <= 0 || height_ <= 0) {
        return;
    }

    QPainter p(&image_);
    configurePainter(p, true);
    if (!srcSlice.isNull()) {
        p.drawImage(dstX, dstY, srcSlice);
    } else {
        p.drawImage(dstX, dstY, src.image_, srcX, srcY, srcW, srcH);
    }
    empty_ = false;
}

void GuacLayer::put(
    const GuacLayer& src,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstX,
    int dstY)
{
    if (!clipCopyRects(src.width_, src.height_, srcX, srcY, srcW, srcH, dstX, dstY)) {
        return;
    }
    if (src.image_.isNull()) {
        return;
    }

    const QImage srcSlice = (&src == this)
        ? src.image_.copy(srcX, srcY, srcW, srcH)
        : QImage();

    if (autosize_) {
        fitRect(dstX, dstY, srcW, srcH);
    }
    if (image_.isNull() || width_ <= 0 || height_ <= 0) {
        return;
    }

    if (dstX < 0) {
        srcX -= dstX;
        srcW += dstX;
        dstX = 0;
    }
    if (dstY < 0) {
        srcY -= dstY;
        srcH += dstY;
        dstY = 0;
    }
    srcW = std::min(srcW, width_ - dstX);
    srcH = std::min(srcH, height_ - dstY);
    if (srcW <= 0 || srcH <= 0) {
        return;
    }

    QPainter p(&image_);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    if (!srcSlice.isNull()) {
        p.drawImage(dstX, dstY, srcSlice, 0, 0, srcW, srcH);
    } else {
        p.drawImage(dstX, dstY, src.image_, srcX, srcY, srcW, srcH);
    }
    empty_ = false;
}

void GuacLayer::transfer(
    const GuacLayer& src,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstX,
    int dstY,
    int functionIndex)
{
    const int op = functionIndex & 0xF;
    if (op == 0x5) {
        return;
    }
    if (op == 0x3) {
        put(src, srcX, srcY, srcW, srcH, dstX, dstY);
        return;
    }

    if (!clipCopyRects(src.width_, src.height_, srcX, srcY, srcW, srcH, dstX, dstY)) {
        return;
    }
    if (src.image_.isNull()) {
        return;
    }

    const QImage srcCopy = src.image_.copy(srcX, srcY, srcW, srcH).convertToFormat(QImage::Format_ARGB32);

    if (autosize_) {
        fitRect(dstX, dstY, srcW, srcH);
    }
    if (image_.isNull() || width_ <= 0 || height_ <= 0) {
        return;
    }

    int sliceOffsetX = 0;
    int sliceOffsetY = 0;
    if (dstX < 0) {
        sliceOffsetX = -dstX;
        srcW += dstX;
        dstX = 0;
    }
    if (dstY < 0) {
        sliceOffsetY = -dstY;
        srcH += dstY;
        dstY = 0;
    }
    srcW = std::min(srcW, width_ - dstX);
    srcH = std::min(srcH, height_ - dstY);
    if (srcW <= 0 || srcH <= 0) {
        return;
    }

    QImage dstUnpremul = image_.copy(dstX, dstY, srcW, srcH).convertToFormat(QImage::Format_ARGB32);

    for (int row = 0; row < srcH; ++row) {
        const auto* srcLine = reinterpret_cast<const uint32_t*>(
            srcCopy.constScanLine(row + sliceOffsetY))
            + sliceOffsetX;
        auto* dstLine = reinterpret_cast<uint32_t*>(dstUnpremul.scanLine(row));
        for (int col = 0; col < srcW; ++col) {
            dstLine[col] = applyTransferOp(op, srcLine[col], dstLine[col]);
        }
    }

    const QImage dstPremul = dstUnpremul.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    QPainter p(&image_);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.drawImage(dstX, dstY, dstPremul);
    empty_ = false;
}

void GuacLayer::moveTo(qreal xPos, qreal yPos)
{
    beginPathIfClosed();
    if (autosize_) {
        fitRect(static_cast<int>(std::ceil(xPos)), static_cast<int>(std::ceil(yPos)), 0, 0);
    }
    currentPath_.moveTo(xPos, yPos);
}

void GuacLayer::lineTo(qreal xPos, qreal yPos)
{
    beginPathIfClosed();
    if (autosize_) {
        fitRect(static_cast<int>(std::ceil(xPos)), static_cast<int>(std::ceil(yPos)), 0, 0);
    }
    currentPath_.lineTo(xPos, yPos);
}

void GuacLayer::curveTo(qreal cp1x, qreal cp1y, qreal cp2x, qreal cp2y, qreal xPos, qreal yPos)
{
    beginPathIfClosed();
    if (autosize_) {
        fitRect(static_cast<int>(std::ceil(xPos)), static_cast<int>(std::ceil(yPos)), 0, 0);
    }
    currentPath_.cubicTo(cp1x, cp1y, cp2x, cp2y, xPos, yPos);
}

void GuacLayer::arc(
    qreal xPos,
    qreal yPos,
    qreal radius,
    qreal startAngleRad,
    qreal endAngleRad,
    bool counterclockwise)
{
    if (radius < 0.0) {
        return;
    }
    beginPathIfClosed();
    if (autosize_) {
        fitRect(
            static_cast<int>(std::ceil(xPos + radius)),
            static_cast<int>(std::ceil(yPos + radius)),
            0,
            0);
    }

    if (radius == 0.0) {
        if (currentPath_.elementCount() == 0) {
            currentPath_.moveTo(xPos, yPos);
        } else {
            currentPath_.lineTo(xPos, yPos);
        }
        return;
    }

    const QRectF bounds(xPos - radius, yPos - radius, radius * 2.0, radius * 2.0);
    const qreal startDeg = -startAngleRad * (180.0 / kPi);
    const qreal diff = counterclockwise ? (startAngleRad - endAngleRad) : (endAngleRad - startAngleRad);

    qreal sweepRad = 0.0;
    if (diff >= kTwoPi) {
        sweepRad = kTwoPi;
    } else if (diff > 0.0 || startAngleRad != endAngleRad) {
        sweepRad = std::fmod(diff, kTwoPi);
        if (sweepRad <= 0.0) {
            sweepRad += kTwoPi;
        }
    }

    const qreal qtSweepDeg = counterclockwise ? (sweepRad * (180.0 / kPi)) : (-sweepRad * (180.0 / kPi));
    if (currentPath_.elementCount() == 0) {
        currentPath_.arcMoveTo(bounds, startDeg);
    }
    currentPath_.arcTo(bounds, startDeg, qtSweepDeg);
}

void GuacLayer::rect(qreal xPos, qreal yPos, qreal w, qreal h)
{
    beginPathIfClosed();
    if (autosize_) {
        fitRect(
            static_cast<int>(std::floor(xPos)),
            static_cast<int>(std::floor(yPos)),
            static_cast<int>(std::ceil(w)),
            static_cast<int>(std::ceil(h)));
    }
    currentPath_.addRect(xPos, yPos, w, h);
}

void GuacLayer::closePath()
{
    currentPath_.closeSubpath();
    pathClosed_ = true;
}

void GuacLayer::clip()
{
    const QPainterPath worldPath = currentState_.transform.map(currentPath_);
    if (currentState_.hasClip) {
        currentState_.clipPath = currentState_.clipPath.intersected(worldPath);
    } else {
        currentState_.clipPath = worldPath;
        currentState_.hasClip = true;
    }
    pathClosed_ = true;
}

void GuacLayer::strokeColor(
    int capIndex,
    int joinIndex,
    qreal thickness,
    int r,
    int g,
    int b,
    int a)
{
    if (!image_.isNull() && width_ > 0 && height_ > 0) {
        QPainter p(&image_);
        configurePainter(p, true);
        QPen pen(QColor(r, g, b, a), thickness, Qt::SolidLine, penCapForIndex(capIndex), penJoinForIndex(joinIndex));
        pen.setMiterLimit(currentState_.miterLimit);
        p.strokePath(currentPath_, pen);
        empty_ = false;
    }
    pathClosed_ = true;
}

void GuacLayer::fillColor(int r, int g, int b, int a)
{
    if (!image_.isNull() && width_ > 0 && height_ > 0) {
        QPainter p(&image_);
        configurePainter(p, true);
        p.fillPath(currentPath_, QBrush(QColor(r, g, b, a)));
        empty_ = false;
    }
    pathClosed_ = true;
}

void GuacLayer::strokeLayer(int capIndex, int joinIndex, qreal thickness, const GuacLayer& src)
{
    if (!image_.isNull() && width_ > 0 && height_ > 0 && !src.image_.isNull()) {
        const QImage patternImg = src.toImage();
        if (!patternImg.isNull()) {
            QPainter p(&image_);
            configurePainter(p, true);
            QPen pen(QBrush(patternImg), thickness, Qt::SolidLine, penCapForIndex(capIndex), penJoinForIndex(joinIndex));
            pen.setMiterLimit(currentState_.miterLimit);
            p.strokePath(currentPath_, pen);
            empty_ = false;
        }
    }
    pathClosed_ = true;
}

void GuacLayer::fillLayer(const GuacLayer& src)
{
    if (!image_.isNull() && width_ > 0 && height_ > 0 && !src.image_.isNull()) {
        const QImage patternImg = src.toImage();
        if (!patternImg.isNull()) {
            QPainter p(&image_);
            configurePainter(p, true);
            p.fillPath(currentPath_, QBrush(patternImg));
            empty_ = false;
        }
    }
    pathClosed_ = true;
}

void GuacLayer::push()
{
    stateStack_.append(currentState_);
}

void GuacLayer::pop()
{
    if (!stateStack_.isEmpty()) {
        currentState_ = stateStack_.takeLast();
    }
}

void GuacLayer::reset()
{
    stateStack_.clear();
    currentState_ = DrawState{};
    currentPath_ = QPainterPath();
    pathClosed_ = false;
}

void GuacLayer::setTransform(qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    currentState_.transform = QTransform(a, b, c, d, e, f);
}

void GuacLayer::transform(qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    currentState_.transform = QTransform(a, b, c, d, e, f) * currentState_.transform;
}

} // namespace duoguac
