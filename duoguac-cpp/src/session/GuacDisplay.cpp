#include "session/GuacDisplay.h"

#include <QPainter>

#include <algorithm>

namespace duoguac {

bool GuacDisplay::Frame::isReady() const
{
    for (const Task& task : tasks) {
        if (task.blocked && task.blocked->load(std::memory_order_acquire)) {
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
        return *it->second;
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
    layers_.emplace(index, std::move(created));
    return ref;
}

const GuacLayer* GuacDisplay::layer(int index) const
{
    const auto it = layers_.find(index);
    return (it != layers_.end()) ? it->second.get() : nullptr;
}

QPoint GuacDisplay::mapLayerOriginToRoot(int layerIndex) const
{
    if (layerIndex <= 0) {
        return {0, 0};
    }
    QPoint offset(0, 0);
    int cur = layerIndex;
    int guard = 0;
    while (cur > 0 && guard < 64) {
        const GuacLayer* l = layer(cur);
        if (l == nullptr) {
            break;
        }
        offset += QPoint(l->x, l->y);
        if (l->parentIndex < 0 || l->parentIndex == cur) {
            break;
        }
        cur = l->parentIndex;
        ++guard;
    }
    return offset;
}

void GuacDisplay::markLayerDamage(int layerIndex, const QRect& localRect)
{
    if (layerIndex < 0 || localRect.width() <= 0 || localRect.height() <= 0) {
        return;
    }

    const QPoint origin = mapLayerOriginToRoot(layerIndex);
    QRect mapped = localRect.translated(origin);
    if (!displaySize_.isEmpty()) {
        mapped = mapped.intersected(QRect(QPoint(0, 0), displaySize_));
    }
    if (mapped.width() <= 0 || mapped.height() <= 0) {
        return;
    }

    currentFrameDamageRects_.append(mapped);
    dirtyCompositeRegion_ += mapped;
    compositeDirty_ = true;
}

void GuacDisplay::markFullCompositeDirty()
{
    compositeDirty_ = true;
    fullCompositeDirty_ = true;
    if (!displaySize_.isEmpty()) {
        dirtyCompositeRegion_ = QRegion(QRect(QPoint(0, 0), displaySize_));
    }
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

    pendingFrames_.push_back(std::move(frame));
    syncFlush();
}

void GuacDisplay::syncFlush()
{
    if (flushing_) {
        return;
    }
    struct FlushGuard {
        bool& flag;
        ~FlushGuard() { flag = false; }
    } guard{flushing_};
    flushing_ = true;

    const uint64_t gen = resetGen_;
    while (!pendingFrames_.empty() && resetGen_ == gen) {
        if (!pendingFrames_.front().isReady()) {
            break;
        }

        Frame frame = std::move(pendingFrames_.front());
        pendingFrames_.pop_front();
        currentFrameDamageRects_.clear();

        for (const Task& task : frame.tasks) {
            if (resetGen_ != gen) {
                break;
            }
            if (task.run) {
                task.run();
            }
        }

        if (resetGen_ != gen) {
            break;
        }

        lastFrameDamageRects_ = currentFrameDamageRects_;
        if (compositeDirty_) {
            ++compositeRevision_;
        }

        if (frame.callback) {
            frame.callback();
        }
        if (resetGen_ != gen) {
            break;
        }
        emit frameReadyWithDamage(frame.timestamp, lastFrameDamageRects_);
        emit frameReady(frame.timestamp);
    }
}

void GuacDisplay::cancelPending()
{
    ++resetGen_;
    pendingTasks_.clear();
    pendingFrames_.clear();
    currentFrameDamageRects_.clear();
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
    cursorClassification_ = {};
    lastFrameDamageRects_.clear();
    cachedComposite_ = QImage();
    compositeDirty_ = true;
    fullCompositeDirty_ = true;
    dirtyCompositeRegion_ = QRegion();
    compositeRevision_ = 0;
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
                markFullCompositeDirty();
                emit resized(displaySize_);
            }
        } else if (layerIndex > 0) {
            markFullCompositeDirty();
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
        if (img.isNull()) {
            return;
        }
        ensureLayer(layerIndex).drawImage(x, y, img);
        markLayerDamage(layerIndex, QRect(x, y, img.width(), img.height()));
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
                markLayerDamage(layerIndex, QRect(x, y, decodedImage->width(), decodedImage->height()));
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
        markLayerDamage(dstLayerIndex, QRect(dstX, dstY, srcW, srcH));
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
        markLayerDamage(dstLayerIndex, QRect(dstX, dstY, srcW, srcH));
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
            markLayerDamage(dstLayerIndex, QRect(dstX, dstY, srcW, srcH));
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
        GuacLayer& target = ensureLayer(layerIndex);
        const QRect bounds = target.currentPathBoundingRect(thickness * 0.5 + 1.0);
        target.strokeColor(capIndex, joinIndex, thickness, r, g, b, a);
        markLayerDamage(layerIndex, bounds);
    });
}

void GuacDisplay::fillColor(int layerIndex, int r, int g, int b, int a)
{
    scheduleTask([this, layerIndex, r, g, b, a]() {
        GuacLayer& target = ensureLayer(layerIndex);
        const QRect bounds = target.currentPathBoundingRect();
        target.fillColor(r, g, b, a);
        markLayerDamage(layerIndex, bounds);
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
        const QRect bounds = dst.currentPathBoundingRect(thickness * 0.5 + 1.0);
        dst.strokeLayer(capIndex, joinIndex, thickness, src);
        markLayerDamage(layerIndex, bounds);
    });
}

void GuacDisplay::fillLayer(int layerIndex, int srcLayerIndex)
{
    scheduleTask([this, layerIndex, srcLayerIndex]() {
        GuacLayer& dst = ensureLayer(layerIndex);
        GuacLayer& src = ensureLayer(srcLayerIndex);
        const QRect bounds = dst.currentPathBoundingRect();
        dst.fillLayer(src);
        markLayerDamage(layerIndex, bounds);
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
    if (layerIndex <= 0 || parentIndex < 0 || layerIndex == parentIndex) {
        return;
    }
    scheduleTask([this, layerIndex, parentIndex, x, y, z]() {
        ensureLayer(parentIndex);
        GuacLayer& target = ensureLayer(layerIndex);
        const QRect oldBounds(mapLayerOriginToRoot(layerIndex), target.size());
        target.parentIndex = parentIndex;
        target.x = x;
        target.y = y;
        target.z = z;
        const QRect newBounds(mapLayerOriginToRoot(layerIndex), target.size());
        if (!oldBounds.isEmpty()) {
            dirtyCompositeRegion_ += oldBounds;
        }
        if (!newBounds.isEmpty()) {
            dirtyCompositeRegion_ += newBounds;
        }
        compositeDirty_ = true;
    });
}

void GuacDisplay::shadeLayer(int layerIndex, int alpha)
{
    if (layerIndex < 0) {
        return;
    }
    scheduleTask([this, layerIndex, alpha]() {
        GuacLayer& target = ensureLayer(layerIndex);
        const int clamped = std::clamp(alpha, 0, 255);
        if (target.alpha != clamped) {
            target.alpha = clamped;
            if (layerIndex == 0) {
                markFullCompositeDirty();
            } else {
                const QRect bounds(mapLayerOriginToRoot(layerIndex), target.size());
                if (!bounds.isEmpty()) {
                    dirtyCompositeRegion_ += bounds;
                }
                compositeDirty_ = true;
            }
        }
    });
}

void GuacDisplay::distortLayer(int layerIndex, qreal a, qreal b, qreal c, qreal d, qreal e, qreal f)
{
    if (layerIndex < 0) {
        return;
    }
    scheduleTask([this, layerIndex, a, b, c, d, e, f]() {
        ensureLayer(layerIndex).distortTransform = QTransform(a, b, c, d, e, f);
        markFullCompositeDirty();
    });
}

void GuacDisplay::disposeLayer(int layerIndex)
{
    if (layerIndex == 0) {
        return;
    }
    scheduleTask([this, layerIndex]() {
        if (layerIndex > 0) {
            if (const GuacLayer* l = layer(layerIndex)) {
                const QRect bounds(mapLayerOriginToRoot(layerIndex), l->size());
                if (!bounds.isEmpty()) {
                    dirtyCompositeRegion_ += bounds;
                }
                compositeDirty_ = true;
            }
        }
        layers_.erase(layerIndex);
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
        const QImage sprite = cursorLayer_.toImage();
        cursorClassification_ = CursorClassifier::classifyImage(sprite, hotspotX, hotspotY);
        emit cursorChanged(sprite, cursorHotspot_);
        emit cursorClassified(cursorClassification_.cursorClass, cursorClassification_.confidence);
    });
}

void GuacDisplay::showCursor(bool shown)
{
    cursorVisible_ = shown;
}

void GuacDisplay::moveCursor(int x, int y)
{
    const QPoint next(x, y);
    if (cursorPos_ == next) {
        return;
    }
    cursorPos_ = next;
    emit cursorMoved(cursorPos_);
}

QImage GuacDisplay::renderComposite() const
{
    const GuacLayer* root = layer(0);
    if (root == nullptr || root->width() <= 0 || root->height() <= 0) {
        return {};
    }

    if (!compositeDirty_ && !cachedComposite_.isNull()
        && cachedComposite_.width() == root->width()
        && cachedComposite_.height() == root->height()) {
        return cachedComposite_;
    }

    bool hasVisibleChildren = false;
    for (const auto& [idx, ptr] : layers_) {
        if (idx > 0 && ptr->parentIndex >= 0 && ptr->alpha > 0) {
            hasVisibleChildren = true;
            break;
        }
    }

    if (!hasVisibleChildren) {
        cachedComposite_ = root->toImage();
        compositeDirty_ = false;
        fullCompositeDirty_ = false;
        dirtyCompositeRegion_ = QRegion();
        return cachedComposite_;
    }

    const bool needFullRebuild = fullCompositeDirty_
        || cachedComposite_.isNull()
        || cachedComposite_.width() != root->width()
        || cachedComposite_.height() != root->height()
        || cachedComposite_.format() != QImage::Format_ARGB32_Premultiplied
        || dirtyCompositeRegion_.isEmpty();

    if (needFullRebuild) {
        if (cachedComposite_.width() != root->width()
            || cachedComposite_.height() != root->height()
            || cachedComposite_.format() != QImage::Format_ARGB32_Premultiplied
            || !cachedComposite_.isDetached()) {
            cachedComposite_ = QImage(root->width(), root->height(), QImage::Format_ARGB32_Premultiplied);
        }
        if (cachedComposite_.isNull()) {
            return {};
        }
        cachedComposite_.fill(Qt::transparent);

        QPainter painter(&cachedComposite_);
        QSet<int> visited;
        compositeLayerRecursive(painter, *root, 0, 1.0, visited, 0, nullptr);
    } else {
        if (!cachedComposite_.isDetached()) {
            cachedComposite_.detach();
        }
        const QRegion clipped = dirtyCompositeRegion_.intersected(QRect(0, 0, root->width(), root->height()));
        if (!clipped.isEmpty()) {
            const QRect clipBounds = clipped.boundingRect();
            QPainter painter(&cachedComposite_);
            painter.setClipRegion(clipped);
            painter.setCompositionMode(QPainter::CompositionMode_Source);
            for (const QRect& r : clipped) {
                painter.fillRect(r, Qt::transparent);
            }
            painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
            QSet<int> visited;
            compositeLayerRecursive(painter, *root, 0, 1.0, visited, 0, &clipBounds);
        }
    }

    compositeDirty_ = false;
    fullCompositeDirty_ = false;
    dirtyCompositeRegion_ = QRegion();
    return cachedComposite_;
}

void GuacDisplay::compositeLayerRecursive(
    QPainter& painter,
    const GuacLayer& current,
    int currentIndex,
    qreal inheritedAlpha,
    QSet<int>& visited,
    int depth,
    const QRect* clipBounds) const
{
    if (depth > 64 || visited.contains(currentIndex)) {
        return;
    }

    const qreal effectiveAlpha = inheritedAlpha * (static_cast<qreal>(current.alpha) / 255.0);
    if (effectiveAlpha <= 0.0) {
        return;
    }

    visited.insert(currentIndex);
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
            if (clipBounds != nullptr && currentIndex == 0 && current.distortTransform.isIdentity()) {
                const QRect srcRect = clipBounds->intersected(img.rect());
                if (!srcRect.isEmpty()) {
                    painter.drawImage(srcRect.topLeft(), img, srcRect);
                }
            } else {
                painter.drawImage(0, 0, img);
            }
        }
    }

    struct ChildEntry {
        int index;
        const GuacLayer* ptr;
    };
    QVector<ChildEntry> children;
    for (const auto& [idx, ptr] : layers_) {
        if (idx > 0 && ptr->parentIndex == currentIndex) {
            children.append({idx, ptr.get()});
        }
    }

    std::sort(children.begin(), children.end(), [](const ChildEntry& a, const ChildEntry& b) {
        if (a.ptr->z != b.ptr->z) {
            return a.ptr->z < b.ptr->z;
        }
        return a.ptr->creationOrder < b.ptr->creationOrder;
    });

    for (const ChildEntry& child : children) {
        compositeLayerRecursive(painter, *child.ptr, child.index, effectiveAlpha, visited, depth + 1, clipBounds);
    }

    painter.restore();
    visited.remove(currentIndex);
}

} // namespace duoguac
