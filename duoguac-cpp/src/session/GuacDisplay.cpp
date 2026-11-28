#include "session/GuacDisplay.h"

#include <QPainter>

#include <algorithm>

namespace duoguac {

bool GuacDisplay::Frame::isReady() const
{
    for (const Task& task : tasks) {
        if (task.blocked && task.blocked->load()) {
            return false;
        }
    }
    return true;
}

GuacDisplay::GuacDisplay(QObject* parent)
    : QObject(parent)
{
    ensureLayer(0);
}

GuacLayer& GuacDisplay::ensureLayer(int index)
{
    auto it = layers_.find(index);
    if (it != layers_.end()) {
        return *it.value();
    }

    const bool isBuffer = index < 0;
    const int initW = isBuffer ? 0 : displaySize_.width();
    const int initH = isBuffer ? 0 : displaySize_.height();

    auto created = std::make_unique<GuacLayer>(initW, initH, isBuffer);
    if (index > 0) {
        created->parentIndex = 0;
        created->creationOrder = nextCreationOrder_++;
    } else if (index == 0) {
        created->parentIndex = -1;
        created->creationOrder = 0;
    }

    GuacLayer& ref = *created;
    layers_.insert(index, std::move(created));
    return ref;
}

const GuacLayer* GuacDisplay::layer(int index) const
{
    const auto it = layers_.constFind(index);
    return (it != layers_.constEnd()) ? it.value().get() : nullptr;
}

void GuacDisplay::scheduleTask(
    std::function<void()> run,
    std::shared_ptr<std::atomic<bool>> blocked)
{
    pendingTasks_.append(Task{std::move(run), std::move(blocked)});
}

void GuacDisplay::notifyTaskUnblocked()
{
    syncFlush();
}

void GuacDisplay::flush(qint64 timestamp, int logicalFrames, std::function<void()> onFlushed)
{
    Frame frame;
    frame.timestamp = timestamp;
    frame.logicalFrames = logicalFrames;
    frame.tasks = std::move(pendingTasks_);
    frame.callback = std::move(onFlushed);
    pendingTasks_.clear();

    pendingFrames_.append(std::move(frame));
    syncFlush();
}

void GuacDisplay::syncFlush()
{
    while (!pendingFrames_.isEmpty()) {
        if (!pendingFrames_.constFirst().isReady()) {
            break;
        }

        Frame frame = std::move(pendingFrames_.first());
        pendingFrames_.removeFirst();

        for (const Task& task : frame.tasks) {
            if (task.run) {
                task.run();
            }
        }

        if (frame.callback) {
            frame.callback();
        }
        emit frameReady(frame.timestamp);
    }
}

void GuacDisplay::cancelPending()
{
    pendingTasks_.clear();
    pendingFrames_.clear();
}

void GuacDisplay::reset()
{
    cancelPending();
    layers_.clear();
    displaySize_ = QSize(0, 0);
    nextCreationOrder_ = 1;
    cursorLayer_ = GuacLayer(0, 0, false);
    cursorHotspot_ = QPoint();
    cursorPos_ = QPoint();
    cursorVisible_ = false;
    ensureLayer(0);
}

void GuacDisplay::resizeLayer(int layerIndex, int width, int height)
{
    scheduleTask([this, layerIndex, width, height]() {
        GuacLayer& target = ensureLayer(layerIndex);
        target.resize(width, height);
        if (layerIndex == 0) {
            const QSize nextSize(target.width(), target.height());
            if (displaySize_ != nextSize) {
                displaySize_ = nextSize;
                emit resized(displaySize_);
            }
        }
    });
}

void GuacDisplay::setChannelMask(int layerIndex, int mask)
{
    scheduleTask([this, layerIndex, mask]() {
        ensureLayer(layerIndex).setChannelMask(mask);
    });
}

void GuacDisplay::setMiterLimit(int layerIndex, qreal limit)
{
    scheduleTask([this, layerIndex, limit]() {
        ensureLayer(layerIndex).setMiterLimit(limit);
    });
}

void GuacDisplay::drawImage(int layerIndex, int x, int y, const QImage& img)
{
    scheduleTask([this, layerIndex, x, y, img]() {
        ensureLayer(layerIndex).drawImage(x, y, img);
    });
}

void GuacDisplay::drawImageAsync(
    int layerIndex,
    int x,
    int y,
    std::shared_ptr<QImage> decodedImage,
    std::shared_ptr<std::atomic<bool>> blockedFlag)
{
    scheduleTask(
        [this, layerIndex, x, y, decodedImage]() {
            if (decodedImage && !decodedImage->isNull()) {
                ensureLayer(layerIndex).drawImage(x, y, *decodedImage);
            }
        },
        std::move(blockedFlag));
}

void GuacDisplay::copy(
    int srcLayerIndex,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstLayerIndex,
    int dstX,
    int dstY)
{
    scheduleTask([this, srcLayerIndex, srcX, srcY, srcW, srcH, dstLayerIndex, dstX, dstY]() {
        GuacLayer& src = ensureLayer(srcLayerIndex);
        GuacLayer& dst = ensureLayer(dstLayerIndex);
        dst.copy(src, srcX, srcY, srcW, srcH, dstX, dstY);
    });
}

void GuacDisplay::put(
    int srcLayerIndex,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstLayerIndex,
    int dstX,
    int dstY)
{
    scheduleTask([this, srcLayerIndex, srcX, srcY, srcW, srcH, dstLayerIndex, dstX, dstY]() {
        GuacLayer& src = ensureLayer(srcLayerIndex);
        GuacLayer& dst = ensureLayer(dstLayerIndex);
        dst.put(src, srcX, srcY, srcW, srcH, dstX, dstY);
    });
}

void GuacDisplay::transfer(
    int srcLayerIndex,
    int srcX,
    int srcY,
    int srcW,
    int srcH,
    int dstLayerIndex,
    int dstX,
    int dstY,
    int functionIndex)
{
    scheduleTask(
        [this, srcLayerIndex, srcX, srcY, srcW, srcH, dstLayerIndex, dstX, dstY, functionIndex]() {
            GuacLayer& src = ensureLayer(srcLayerIndex);
            GuacLayer& dst = ensureLayer(dstLayerIndex);
            dst.transfer(src, srcX, srcY, srcW, srcH, dstX, dstY, functionIndex);
        });
}

void GuacDisplay::moveTo(int layerIndex, qreal x, qreal y)
{
    scheduleTask([this, layerIndex, x, y]() {
        ensureLayer(layerIndex).moveTo(x, y);
    });
}

void GuacDisplay::lineTo(int layerIndex, qreal x, qreal y)
{
    scheduleTask([this, layerIndex, x, y]() {
        ensureLayer(layerIndex).lineTo(x, y);
    });
}

void GuacDisplay::curveTo(
    int layerIndex,
    qreal cp1x,
    qreal cp1y,
    qreal cp2x,
    qreal cp2y,
    qreal x,
    qreal y)
{
    scheduleTask([this, layerIndex, cp1x, cp1y, cp2x, cp2y, x, y]() {
        ensureLayer(layerIndex).curveTo(cp1x, cp1y, cp2x, cp2y, x, y);
    });
}

void GuacDisplay::arc(
    int layerIndex,
    qreal x,
    qreal y,
    qreal radius,
    qreal startAngleRad,
    qreal endAngleRad,
    bool counterclockwise)
{
    scheduleTask([this, layerIndex, x, y, radius, startAngleRad, endAngleRad, counterclockwise]() {
        ensureLayer(layerIndex).arc(x, y, radius, startAngleRad, endAngleRad, counterclockwise);
    });
}

void GuacDisplay::rect(int layerIndex, qreal x, qreal y, qreal w, qreal h)
{
    scheduleTask([this, layerIndex, x, y, w, h]() {
        ensureLayer(layerIndex).rect(x, y, w, h);
    });
}

void GuacDisplay::closePath(int layerIndex)
{
    scheduleTask([this, layerIndex]() {
        ensureLayer(layerIndex).closePath();
    });
}

void GuacDisplay::clip(int layerIndex)
{
    scheduleTask([this, layerIndex]() {
        ensureLayer(layerIndex).clip();
    });
}

void GuacDisplay::strokeColor(
    int layerIndex,
    int capIndex,
    int joinIndex,
    qreal thickness,
    int r,
    int g,
    int b,
    int a)
{
    scheduleTask([this, layerIndex, capIndex, joinIndex, thickness, r, g, b, a]() {
        ensureLayer(layerIndex).strokeColor(capIndex, joinIndex, thickness, r, g, b, a);
    });
}

void GuacDisplay::fillColor(int layerIndex, int r, int g, int b, int a)
{
    scheduleTask([this, layerIndex, r, g, b, a]() {
        ensureLayer(layerIndex).fillColor(r, g, b, a);
    });
}

void GuacDisplay::strokeLayer(
    int layerIndex,
    int capIndex,
    int joinIndex,
    qreal thickness,
    int srcLayerIndex)
{
    scheduleTask([this, layerIndex, capIndex, joinIndex, thickness, srcLayerIndex]() {
        GuacLayer& dst = ensureLayer(layerIndex);
        GuacLayer& src = ensureLayer(srcLayerIndex);
        dst.strokeLayer(capIndex, joinIndex, thickness, src);
    });
}

void GuacDisplay::fillLayer(int layerIndex, int srcLayerIndex)
{
    scheduleTask([this, layerIndex, srcLayerIndex]() {
        GuacLayer& dst = ensureLayer(layerIndex);
        GuacLayer& src = ensureLayer(srcLayerIndex);
        dst.fillLayer(src);
    });
}

void GuacDisplay::push(int layerIndex)
{
    scheduleTask([this, layerIndex]() {
        ensureLayer(layerIndex).push();
    });
}

void GuacDisplay::pop(int layerIndex)
{
    scheduleTask([this, layerIndex]() {
        ensureLayer(layerIndex).pop();
    });
}

void GuacDisplay::resetLayer(int layerIndex)
{
    scheduleTask([this, layerIndex]() {
        ensureLayer(layerIndex).reset();
    });
}

void GuacDisplay::setTransform(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    scheduleTask([this, layerIndex, a, b, c, d, e, f]() {
        ensureLayer(layerIndex).setTransform(a, b, c, d, e, f);
    });
}

void GuacDisplay::transform(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    scheduleTask([this, layerIndex, a, b, c, d, e, f]() {
        ensureLayer(layerIndex).transform(a, b, c, d, e, f);
    });
}

void GuacDisplay::moveLayer(int layerIndex, int parentIndex, int x, int y, int z)
{
    if (layerIndex <= 0 || parentIndex < 0) {
        return;
    }
    scheduleTask([this, layerIndex, parentIndex, x, y, z]() {
        ensureLayer(parentIndex);
        GuacLayer& target = ensureLayer(layerIndex);
        target.parentIndex = parentIndex;
        target.x = x;
        target.y = y;
        target.z = z;
    });
}

void GuacDisplay::shadeLayer(int layerIndex, int alpha)
{
    if (layerIndex < 0) {
        return;
    }
    scheduleTask([this, layerIndex, alpha]() {
        ensureLayer(layerIndex).alpha = std::clamp(alpha, 0, 255);
    });
}

void GuacDisplay::distortLayer(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    if (layerIndex < 0) {
        return;
    }
    scheduleTask([this, layerIndex, a, b, c, d, e, f]() {
        ensureLayer(layerIndex).distortTransform = QTransform(a, b, c, d, e, f);
    });
}

void GuacDisplay::disposeLayer(int layerIndex)
{
    if (layerIndex == 0) {
        return;
    }
    scheduleTask([this, layerIndex]() {
        layers_.remove(layerIndex);
    });
}

void GuacDisplay::setCursor(
    int hotspotX,
    int hotspotY,
    int srcLayerIndex,
    int srcX,
    int srcY,
    int srcW,
    int srcH)
{
    scheduleTask([this, hotspotX, hotspotY, srcLayerIndex, srcX, srcY, srcW, srcH]() {
        cursorHotspot_ = QPoint(hotspotX, hotspotY);
        cursorLayer_.resize(srcW, srcH);
        const GuacLayer* src = layer(srcLayerIndex);
        if (src != nullptr && srcW > 0 && srcH > 0) {
            cursorLayer_.setChannelMask(0xC);
            cursorLayer_.copy(*src, srcX, srcY, srcW, srcH, 0, 0);
        }
        emit cursorChanged(cursorLayer_.toImage(), cursorHotspot_);
    });
}

void GuacDisplay::showCursor(bool shown)
{
    cursorVisible_ = shown;
}

void GuacDisplay::moveCursor(int x, int y)
{
    cursorPos_ = QPoint(x, y);
    emit cursorMoved(cursorPos_);
}

QImage GuacDisplay::renderComposite() const
{
    const GuacLayer* root = layer(0);
    if (root == nullptr || root->width() <= 0 || root->height() <= 0) {
        return {};
    }

    bool hasVisibleChildren = false;
    for (auto it = layers_.cbegin(); it != layers_.cend(); ++it) {
        if (it.key() > 0 && it.value()->parentIndex >= 0 && it.value()->alpha > 0) {
            hasVisibleChildren = true;
            break;
        }
    }

    if (!hasVisibleChildren) {
        return root->toImage();
    }

    QImage output(root->width(), root->height(), QImage::Format_ARGB32_Premultiplied);
    output.fill(Qt::transparent);

    QPainter painter(&output);
    compositeLayerRecursive(painter, *root, 0, 1.0);
    return output;
}

void GuacDisplay::compositeLayerRecursive(
    QPainter& painter,
    const GuacLayer& current,
    int currentIndex,
    qreal inheritedAlpha) const
{
    const qreal effectiveAlpha = inheritedAlpha * (static_cast<qreal>(current.alpha) / 255.0);
    if (effectiveAlpha <= 0.0) {
        return;
    }

    painter.save();
    if (currentIndex > 0) {
        painter.translate(current.x, current.y);
        if (!current.distortTransform.isIdentity()) {
            painter.setTransform(current.distortTransform, true);
        }
    }

    if (current.width() > 0 && current.height() > 0) {
        const QImage img = current.toImage();
        if (!img.isNull()) {
            painter.setOpacity(effectiveAlpha);
            painter.drawImage(0, 0, img);
        }
    }

    struct ChildEntry {
        int index;
        const GuacLayer* ptr;
    };
    QVector<ChildEntry> children;
    for (auto it = layers_.cbegin(); it != layers_.cend(); ++it) {
        if (it.key() > 0 && it.value()->parentIndex == currentIndex) {
            children.append({it.key(), it.value().get()});
        }
    }

    std::sort(children.begin(), children.end(), [](const ChildEntry& a, const ChildEntry& b) {
        if (a.ptr->z != b.ptr->z) {
            return a.ptr->z < b.ptr->z;
        }
        return a.ptr->creationOrder < b.ptr->creationOrder;
    });

    for (const ChildEntry& child : children) {
        compositeLayerRecursive(painter, *child.ptr, child.index, effectiveAlpha);
    }

    painter.restore();
}

} // namespace duoguac
