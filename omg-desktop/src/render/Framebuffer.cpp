#include "render/Framebuffer.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace omg {

namespace {

inline void applyRopPixel(int rop, const uint8_t* s, uint8_t* d) noexcept
{
    switch (rop & 0x0F) {
    case 0x0: // CLEAR / BLACK
        d[0] = 0x00;
        d[1] = 0x00;
        d[2] = 0x00;
        break;
    case 0x1: // AND
        d[0] = static_cast<uint8_t>(s[0] & d[0]);
        d[1] = static_cast<uint8_t>(s[1] & d[1]);
        d[2] = static_cast<uint8_t>(s[2] & d[2]);
        break;
    case 0x2: // AND inverted dest
        d[0] = static_cast<uint8_t>(s[0] & ~d[0]);
        d[1] = static_cast<uint8_t>(s[1] & ~d[1]);
        d[2] = static_cast<uint8_t>(s[2] & ~d[2]);
        break;
    case 0x3: // SRC
        d[0] = s[0];
        d[1] = s[1];
        d[2] = s[2];
        d[3] = s[3];
        break;
    case 0x4: // AND inverted src
        d[0] = static_cast<uint8_t>(~s[0] & d[0]);
        d[1] = static_cast<uint8_t>(~s[1] & d[1]);
        d[2] = static_cast<uint8_t>(~s[2] & d[2]);
        break;
    case 0x5: // DEST (no-op)
        break;
    case 0x6: // XOR
        d[0] = static_cast<uint8_t>(s[0] ^ d[0]);
        d[1] = static_cast<uint8_t>(s[1] ^ d[1]);
        d[2] = static_cast<uint8_t>(s[2] ^ d[2]);
        break;
    case 0x7: // OR
        d[0] = static_cast<uint8_t>(s[0] | d[0]);
        d[1] = static_cast<uint8_t>(s[1] | d[1]);
        d[2] = static_cast<uint8_t>(s[2] | d[2]);
        break;
    case 0x8: // NOR
        d[0] = static_cast<uint8_t>(~(s[0] | d[0]));
        d[1] = static_cast<uint8_t>(~(s[1] | d[1]));
        d[2] = static_cast<uint8_t>(~(s[2] | d[2]));
        break;
    case 0x9: // XNOR
        d[0] = static_cast<uint8_t>(~(s[0] ^ d[0]));
        d[1] = static_cast<uint8_t>(~(s[1] ^ d[1]));
        d[2] = static_cast<uint8_t>(~(s[2] ^ d[2]));
        break;
    case 0xA: // INVERT DEST
        d[0] = static_cast<uint8_t>(~d[0]);
        d[1] = static_cast<uint8_t>(~d[1]);
        d[2] = static_cast<uint8_t>(~d[2]);
        break;
    case 0xB: // OR inverted dest
        d[0] = static_cast<uint8_t>(s[0] | ~d[0]);
        d[1] = static_cast<uint8_t>(s[1] | ~d[1]);
        d[2] = static_cast<uint8_t>(s[2] | ~d[2]);
        break;
    case 0xC: // INVERT SRC
        d[0] = static_cast<uint8_t>(~s[0]);
        d[1] = static_cast<uint8_t>(~s[1]);
        d[2] = static_cast<uint8_t>(~s[2]);
        d[3] = s[3];
        break;
    case 0xD: // OR inverted src
        d[0] = static_cast<uint8_t>(~s[0] | d[0]);
        d[1] = static_cast<uint8_t>(~s[1] | d[1]);
        d[2] = static_cast<uint8_t>(~s[2] | d[2]);
        break;
    case 0xE: // NAND
        d[0] = static_cast<uint8_t>(~(s[0] & d[0]));
        d[1] = static_cast<uint8_t>(~(s[1] & d[1]));
        d[2] = static_cast<uint8_t>(~(s[2] & d[2]));
        break;
    case 0xF: // SET / WHITE
        d[0] = 0xFF;
        d[1] = 0xFF;
        d[2] = 0xFF;
        break;
    default:
        break;
    }
}

// Strips an opaque #000000 rectangular background matte from a premultiplied BGRA cursor bitmap
// when TightVNC / guacd drops cursor alpha transparency (all pixels alpha >= 250 with a
// near-black perimeter). Flood-fills connected exterior dark pixels to transparent (0,0,0,0)
// and restores a crisp 1 px premultiplied dark outline (0,0,0,230) around bright foreground
// pixels so white arrows remain sharp on light backgrounds. Leaves cursors with existing
// transparency completely untouched.
bool sanitizeOpaqueCursorBgra(std::vector<uint8_t>& bgra, int width, int height)
{
    if (width < 4 || height < 4 || width > 256 || height > 256) return false;
    const size_t total = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (bgra.size() < total * 4u) return false;

    // Any existing transparent/translucent pixel means alpha is already intact: do not touch.
    for (size_t i = 3; i < total * 4u; i += 4u) {
        if (bgra[i] < 250u) return false;
    }

    auto isDark = [&](size_t idx) noexcept -> bool {
        const size_t o = idx * 4u;
        return bgra[o + 0] <= 16u && bgra[o + 1] <= 16u && bgra[o + 2] <= 16u;
    };

    size_t borderTotal = 0;
    size_t borderDark = 0;
    std::vector<size_t> seeds;
    seeds.reserve(static_cast<size_t>(width + height) * 2u);
    auto checkBorder = [&](int x, int y) {
        const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
        ++borderTotal;
        if (isDark(idx)) {
            ++borderDark;
            seeds.push_back(idx);
        }
    };
    for (int x = 0; x < width; ++x) {
        checkBorder(x, 0);
        checkBorder(x, height - 1);
    }
    for (int y = 1; y < height - 1; ++y) {
        checkBorder(0, y);
        checkBorder(width - 1, y);
    }
    if (borderTotal == 0 || (borderDark * 2u) < borderTotal || seeds.empty()) {
        return false;
    }

    // 4-connected BFS flood fill from dark border pixels to identify exterior matte.
    std::vector<uint8_t> exterior(total, 0u);
    std::vector<size_t> queue(total, 0u);
    size_t head = 0;
    size_t tail = 0;
    for (size_t idx : seeds) {
        if (exterior[idx] == 0u) {
            exterior[idx] = 1u;
            queue[tail++] = idx;
        }
    }
    const size_t uw = static_cast<size_t>(width);
    const size_t uh = static_cast<size_t>(height);
    while (head < tail) {
        const size_t cur = queue[head++];
        const size_t x = cur % uw;
        const size_t y = cur / uw;
        if (x > 0) {
            const size_t n = cur - 1u;
            if (exterior[n] == 0u && isDark(n)) {
                exterior[n] = 1u;
                queue[tail++] = n;
            }
        }
        if (x + 1u < uw) {
            const size_t n = cur + 1u;
            if (exterior[n] == 0u && isDark(n)) {
                exterior[n] = 1u;
                queue[tail++] = n;
            }
        }
        if (y > 0) {
            const size_t n = cur - uw;
            if (exterior[n] == 0u && isDark(n)) {
                exterior[n] = 1u;
                queue[tail++] = n;
            }
        }
        if (y + 1u < uh) {
            const size_t n = cur + uw;
            if (exterior[n] == 0u && isDark(n)) {
                exterior[n] = 1u;
                queue[tail++] = n;
            }
        }
    }

    bool hasForeground = false;
    for (size_t idx = 0; idx < total; ++idx) {
        if (exterior[idx] == 1u) {
            const size_t o = idx * 4u;
            bgra[o + 0] = 0;
            bgra[o + 1] = 0;
            bgra[o + 2] = 0;
            bgra[o + 3] = 0;
        } else {
            hasForeground = true;
        }
    }

    // Restore a crisp 1 px premultiplied dark outline on exterior pixels 8-adjacent to
    // bright foreground pixels so white arrows stay legible over light desktop windows.
    if (hasForeground) {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const size_t idx = static_cast<size_t>(y) * uw + static_cast<size_t>(x);
                if (exterior[idx] != 1u) continue;
                bool touchesBright = false;
                for (int dy = -1; dy <= 1 && !touchesBright; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= height) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx;
                        if (nx < 0 || nx >= width) continue;
                        const size_t nIdx = static_cast<size_t>(ny) * uw + static_cast<size_t>(nx);
                        if (exterior[nIdx] == 0u) {
                            const size_t no = nIdx * 4u;
                            if (bgra[no + 0] > 40u || bgra[no + 1] > 40u || bgra[no + 2] > 40u) {
                                touchesBright = true;
                                break;
                            }
                        }
                    }
                }
                if (touchesBright) {
                    const size_t o = idx * 4u;
                    bgra[o + 0] = 0;
                    bgra[o + 1] = 0;
                    bgra[o + 2] = 0;
                    bgra[o + 3] = 230;
                }
            }
        }
    }

    return true;
}

} // namespace

void DirtyRect::unite(int rx, int ry, int rw, int rh) noexcept
{
    if (rw <= 0 || rh <= 0) return;
    if (empty()) {
        x = rx;
        y = ry;
        w = rw;
        h = rh;
        return;
    }
    const int64_t x1 = std::min<int64_t>(x, rx);
    const int64_t y1 = std::min<int64_t>(y, ry);
    const int64_t x2 = std::max<int64_t>(static_cast<int64_t>(x) + w, static_cast<int64_t>(rx) + rw);
    const int64_t y2 = std::max<int64_t>(static_cast<int64_t>(y) + h, static_cast<int64_t>(ry) + rh);
    const int64_t maxInt = std::numeric_limits<int>::max();
    x = static_cast<int>(std::clamp<int64_t>(x1, std::numeric_limits<int>::min(), maxInt));
    y = static_cast<int>(std::clamp<int64_t>(y1, std::numeric_limits<int>::min(), maxInt));
    w = static_cast<int>(std::clamp<int64_t>(x2 - x1, 0, maxInt));
    h = static_cast<int>(std::clamp<int64_t>(y2 - y1, 0, maxInt));
}

size_t Framebuffer::totalFramebufferBytesLocked() const noexcept
{
    size_t total = 0;
    for (const auto& kv : layers_) {
        total += kv.second.bgra.size();
    }
    return total;
}

Framebuffer::Layer* Framebuffer::ensureLayerLocked(int layerIdx)
{
    if (auto it = layers_.find(layerIdx); it != layers_.end()) {
        return &it->second;
    }
    if (layerIdx != 0 && layers_.size() >= kMaxLayers) {
        return nullptr;
    }
    return &layers_[layerIdx];
}

bool Framebuffer::resizeLayerLocked(int layerIdx, Layer& layer, int width, int height)
{
    if (width <= 0 || height <= 0 || width > kMaxLayerDim || height > kMaxLayerDim) {
        return false;
    }
    if (layer.width == width && layer.height == height) {
        return true;
    }
    const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (pixels > kMaxLayerPixels) {
        return false;
    }
    const uint64_t neededBytes = pixels * 4ull;
    const size_t currentTotal = totalFramebufferBytesLocked();
    const size_t otherBytes = (currentTotal >= layer.bgra.size()) ? (currentTotal - layer.bgra.size()) : 0u;
    if (neededBytes > kMaxTotalFramebufferBytes
        || otherBytes > kMaxTotalFramebufferBytes - static_cast<size_t>(neededBytes)) {
        return false;
    }

    std::vector<uint8_t> next(static_cast<size_t>(neededBytes), 0);
    const int copyW = std::min(layer.width, width);
    const int copyH = std::min(layer.height, height);
    if (copyW > 0 && copyH > 0 && !layer.bgra.empty()) {
        for (int row = 0; row < copyH; ++row) {
            std::memcpy(
                next.data() + static_cast<size_t>(row) * static_cast<size_t>(width) * 4u,
                layer.bgra.data() + static_cast<size_t>(row) * static_cast<size_t>(layer.width) * 4u,
                static_cast<size_t>(copyW) * 4u);
        }
    }
    if (layerIdx == 0) {
        // Initialize newly exposed canvas pixels to opaque black without clobbering copied pixels
        for (int row = 0; row < height; ++row) {
            const int startCol = (row < copyH) ? copyW : 0;
            uint8_t* dstRow = next.data()
                + (static_cast<size_t>(row) * static_cast<size_t>(width) + static_cast<size_t>(startCol)) * 4u;
            for (int col = startCol; col < width; ++col) {
                dstRow[3] = 255;
                dstRow += 4;
            }
        }
    }
    layer.width = width;
    layer.height = height;
    layer.bgra = std::move(next);
    return true;
}

void Framebuffer::markDirtyLocked(int layerIdx, int x, int y, int w, int h)
{
    if (layerIdx != 0 || w <= 0 || h <= 0) return;
    const auto it = layers_.find(0);
    if (it == layers_.end() || it->second.width <= 0 || it->second.height <= 0) return;
    const int64_t x1 = std::clamp<int64_t>(x, 0, it->second.width);
    const int64_t y1 = std::clamp<int64_t>(y, 0, it->second.height);
    const int64_t x2 = std::clamp<int64_t>(static_cast<int64_t>(x) + w, 0, it->second.width);
    const int64_t y2 = std::clamp<int64_t>(static_cast<int64_t>(y) + h, 0, it->second.height);
    if (x2 > x1 && y2 > y1) {
        dirty_.unite(
            static_cast<int>(x1),
            static_cast<int>(y1),
            static_cast<int>(x2 - x1),
            static_cast<int>(y2 - y1));
        ++revision_;
    }
}

void Framebuffer::clear()
{
    std::lock_guard<std::mutex> lock(mu_);
    layers_.clear();
    dirty_ = DirtyRect{};
    fullDirty_ = true;
    ++revision_;
    cursor_ = CursorState{};
}

void Framebuffer::resizeLayer(int layerIdx, int width, int height)
{
    if (width <= 0 || height <= 0 || width > kMaxLayerDim || height > kMaxLayerDim) return;
    std::lock_guard<std::mutex> lock(mu_);
    Layer* layer = ensureLayerLocked(layerIdx);
    if (!layer) return;
    if (layer->width == width && layer->height == height) {
        return;
    }
    if (!resizeLayerLocked(layerIdx, *layer, width, height)) {
        return;
    }
    if (layerIdx == 0) {
        fullDirty_ = true;
        dirty_ = DirtyRect{0, 0, width, height};
        ++revision_;
    }
}

void Framebuffer::disposeLayer(int layerIdx)
{
    if (layerIdx == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    layers_.erase(layerIdx);
}

void Framebuffer::drawImageOnLayer(int layerIdx, int x, int y, const DecodedImage& img, bool alphaBlend)
{
    if (img.width <= 0 || img.height <= 0 || img.bgra.empty()) return;
    const uint64_t imgBytes = static_cast<uint64_t>(img.width) * static_cast<uint64_t>(img.height) * 4ull;
    if (img.bgra.size() < imgBytes) return;

    std::lock_guard<std::mutex> lock(mu_);
    Layer* dst = ensureLayerLocked(layerIdx);
    if (!dst) return;

    const int64_t endReqX = static_cast<int64_t>(x) + static_cast<int64_t>(img.width);
    const int64_t endReqY = static_cast<int64_t>(y) + static_cast<int64_t>(img.height);

    if (dst->width == 0 || dst->height == 0) {
        if (endReqX <= 0 || endReqY <= 0 || endReqX > kMaxLayerDim || endReqY > kMaxLayerDim) {
            return;
        }
        if (!resizeLayerLocked(layerIdx, *dst, static_cast<int>(endReqX), static_cast<int>(endReqY))) {
            return;
        }
        if (layerIdx == 0) fullDirty_ = true;
    } else if (layerIdx < 0 && (endReqX > dst->width || endReqY > dst->height)) {
        // Guacamole offscreen buffers (layer < 0) autosize when draws exceed current bounds
        const int64_t targetW = std::max<int64_t>(dst->width, endReqX);
        const int64_t targetH = std::max<int64_t>(dst->height, endReqY);
        if (targetW > 0 && targetH > 0 && targetW <= kMaxLayerDim && targetH <= kMaxLayerDim) {
            resizeLayerLocked(layerIdx, *dst, static_cast<int>(targetW), static_cast<int>(targetH));
        }
    }

    const int64_t startX64 = std::max<int64_t>(0, x);
    const int64_t startY64 = std::max<int64_t>(0, y);
    const int64_t endX64 = std::min<int64_t>(dst->width, endReqX);
    const int64_t endY64 = std::min<int64_t>(dst->height, endReqY);
    if (endX64 <= startX64 || endY64 <= startY64) return;

    const int startX = static_cast<int>(startX64);
    const int startY = static_cast<int>(startY64);
    const int endX = static_cast<int>(endX64);
    const int endY = static_cast<int>(endY64);
    const int copyW = endX - startX;

    for (int row = startY; row < endY; ++row) {
        const int64_t srcRow = static_cast<int64_t>(row) - static_cast<int64_t>(y);
        const int64_t srcCol = static_cast<int64_t>(startX) - static_cast<int64_t>(x);
        const uint8_t* s = img.bgra.data()
            + (static_cast<size_t>(srcRow) * static_cast<size_t>(img.width) + static_cast<size_t>(srcCol)) * 4u;
        uint8_t* d = dst->bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst->width) + static_cast<size_t>(startX)) * 4u;

        if (!alphaBlend) {
            std::memcpy(d, s, static_cast<size_t>(copyW) * 4u);
        } else {
            for (int col = 0; col < copyW; ++col) {
                const uint32_t sa = s[3];
                if (sa == 255) {
                    d[0] = s[0];
                    d[1] = s[1];
                    d[2] = s[2];
                    d[3] = 255;
                } else if (sa > 0) {
                    const uint32_t inv = 255u - sa;
                    d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[0] + (d[0] * inv + 127u) / 255u));
                    d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[1] + (d[1] * inv + 127u) / 255u));
                    d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[2] + (d[2] * inv + 127u) / 255u));
                    d[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (d[3] * inv + 127u) / 255u));
                }
                s += 4;
                d += 4;
            }
        }
    }
    markDirtyLocked(layerIdx, startX, startY, endX - startX, endY - startY);
}

void Framebuffer::blitRgbaOnLayer(int layerIdx, int x, int y, int w, int h, const uint8_t* rgba)
{
    if (!rgba || w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    Layer* dst = ensureLayerLocked(layerIdx);
    if (!dst || dst->width <= 0 || dst->height <= 0) return;

    const int64_t startX64 = std::max<int64_t>(0, x);
    const int64_t startY64 = std::max<int64_t>(0, y);
    const int64_t endX64 = std::min<int64_t>(dst->width, static_cast<int64_t>(x) + static_cast<int64_t>(w));
    const int64_t endY64 = std::min<int64_t>(dst->height, static_cast<int64_t>(y) + static_cast<int64_t>(h));
    if (endX64 <= startX64 || endY64 <= startY64) return;

    const int startX = static_cast<int>(startX64);
    const int startY = static_cast<int>(startY64);
    const int endX = static_cast<int>(endX64);
    const int endY = static_cast<int>(endY64);
    const int cols = endX - startX;

    for (int row = startY; row < endY; ++row) {
        const int64_t srcRow = static_cast<int64_t>(row) - static_cast<int64_t>(y);
        const int64_t srcCol = static_cast<int64_t>(startX) - static_cast<int64_t>(x);
        const uint8_t* s = rgba
            + (static_cast<size_t>(srcRow) * static_cast<size_t>(w) + static_cast<size_t>(srcCol)) * 4u;
        uint8_t* d = dst->bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst->width) + static_cast<size_t>(startX)) * 4u;
        for (int c = 0; c < cols; ++c) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = 255;
            s += 4;
            d += 4;
        }
    }
    markDirtyLocked(layerIdx, startX, startY, cols, endY - startY);
}

void Framebuffer::fillRectOnLayer(
    int layerIdx, int x, int y, int w, int h,
    uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool alphaBlend)
{
    if (w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    Layer* dst = ensureLayerLocked(layerIdx);
    if (!dst) return;

    const int64_t endReqX = static_cast<int64_t>(x) + static_cast<int64_t>(w);
    const int64_t endReqY = static_cast<int64_t>(y) + static_cast<int64_t>(h);

    if (layerIdx < 0 && (dst->width == 0 || dst->height == 0 || endReqX > dst->width || endReqY > dst->height)) {
        if (endReqX > 0 && endReqY > 0) {
            const int64_t targetW = std::max<int64_t>(dst->width, endReqX);
            const int64_t targetH = std::max<int64_t>(dst->height, endReqY);
            if (targetW <= kMaxLayerDim && targetH <= kMaxLayerDim) {
                resizeLayerLocked(layerIdx, *dst, static_cast<int>(targetW), static_cast<int>(targetH));
            }
        }
    }

    if (dst->width <= 0 || dst->height <= 0) return;

    const int64_t startX64 = std::max<int64_t>(0, x);
    const int64_t startY64 = std::max<int64_t>(0, y);
    const int64_t endX64 = std::min<int64_t>(dst->width, endReqX);
    const int64_t endY64 = std::min<int64_t>(dst->height, endReqY);
    if (endX64 <= startX64 || endY64 <= startY64) return;

    const int startX = static_cast<int>(startX64);
    const int startY = static_cast<int>(startY64);
    const int endX = static_cast<int>(endX64);
    const int endY = static_cast<int>(endY64);
    const int cols = endX - startX;

    const uint8_t pb8 = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
    const uint8_t pg8 = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
    const uint8_t pr8 = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
    const uint32_t px = static_cast<uint32_t>(pb8)
        | (static_cast<uint32_t>(pg8) << 8)
        | (static_cast<uint32_t>(pr8) << 16)
        | (static_cast<uint32_t>(a) << 24);

    for (int row = startY; row < endY; ++row) {
        uint8_t* d = dst->bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst->width) + static_cast<size_t>(startX)) * 4u;
        if (!alphaBlend || a == 255) {
            uint32_t* d32 = reinterpret_cast<uint32_t*>(d);
            std::fill_n(d32, cols, px);
        } else if (a > 0) {
            const uint32_t inv = 255u - a;
            for (int c = 0; c < cols; ++c) {
                d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, pb8 + (d[0] * inv + 127u) / 255u));
                d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, pg8 + (d[1] * inv + 127u) / 255u));
                d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, pr8 + (d[2] * inv + 127u) / 255u));
                d[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, a + (d[3] * inv + 127u) / 255u));
                d += 4;
            }
        }
    }
    markDirtyLocked(layerIdx, startX, startY, cols, endY - startY);
}

void Framebuffer::copyRect(int srcLayer, int sx, int sy, int w, int h, int dstLayer, int dx, int dy, bool alphaBlend)
{
    if (w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    const auto sit = layers_.find(srcLayer);
    if (sit == layers_.end() || sit->second.width <= 0 || sit->second.height <= 0) return;

    Layer* dst = ensureLayerLocked(dstLayer);
    if (!dst) return;

    const int64_t endDstX = static_cast<int64_t>(dx) + static_cast<int64_t>(w);
    const int64_t endDstY = static_cast<int64_t>(dy) + static_cast<int64_t>(h);
    if (dstLayer < 0 && (dst->width == 0 || dst->height == 0 || endDstX > dst->width || endDstY > dst->height)) {
        if (endDstX > 0 && endDstY > 0) {
            const int64_t targetW = std::max<int64_t>(dst->width, endDstX);
            const int64_t targetH = std::max<int64_t>(dst->height, endDstY);
            if (targetW <= kMaxLayerDim && targetH <= kMaxLayerDim) {
                resizeLayerLocked(dstLayer, *dst, static_cast<int>(targetW), static_cast<int>(targetH));
            }
        }
    }

    const Layer& src = layers_.at(srcLayer);
    if (dst->width <= 0 || dst->height <= 0) return;

    int64_t csx = sx;
    int64_t csy = sy;
    int64_t cdx = dx;
    int64_t cdy = dy;
    int64_t cw = w;
    int64_t ch = h;
    if (csx < 0) { cdx -= csx; cw += csx; csx = 0; }
    if (csy < 0) { cdy -= csy; ch += csy; csy = 0; }
    if (cdx < 0) { csx -= cdx; cw += cdx; cdx = 0; }
    if (cdy < 0) { csy -= cdy; ch += cdy; cdy = 0; }
    cw = std::min<int64_t>({cw, static_cast<int64_t>(src.width) - csx, static_cast<int64_t>(dst->width) - cdx});
    ch = std::min<int64_t>({ch, static_cast<int64_t>(src.height) - csy, static_cast<int64_t>(dst->height) - cdy});
    if (cw <= 0 || ch <= 0) return;

    const int icw = static_cast<int>(cw);
    const int ich = static_cast<int>(ch);

    if (srcLayer == dstLayer) {
        if (!alphaBlend) {
            const bool reverseY = (cdy > csy);
            for (int i = 0; i < ich; ++i) {
                const int row = reverseY ? (ich - 1 - i) : i;
                const uint8_t* s = src.bgra.data()
                    + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
                uint8_t* d = dst->bgra.data()
                    + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst->width) + static_cast<size_t>(cdx)) * 4u;
                std::memmove(d, s, static_cast<size_t>(icw) * 4u);
            }
        } else {
            std::vector<uint8_t> tmp(static_cast<size_t>(icw) * static_cast<size_t>(ich) * 4u);
            for (int row = 0; row < ich; ++row) {
                const uint8_t* s = src.bgra.data()
                    + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
                std::memcpy(
                    tmp.data() + static_cast<size_t>(row) * static_cast<size_t>(icw) * 4u,
                    s,
                    static_cast<size_t>(icw) * 4u);
            }
            for (int row = 0; row < ich; ++row) {
                const uint8_t* s = tmp.data() + static_cast<size_t>(row) * static_cast<size_t>(icw) * 4u;
                uint8_t* d = dst->bgra.data()
                    + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst->width) + static_cast<size_t>(cdx)) * 4u;
                for (int c = 0; c < icw; ++c) {
                    const uint32_t sa = s[3];
                    if (sa == 255) {
                        std::memcpy(d, s, 4);
                    } else if (sa > 0) {
                        const uint32_t inv = 255u - sa;
                        d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[0] + (d[0] * inv + 127u) / 255u));
                        d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[1] + (d[1] * inv + 127u) / 255u));
                        d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[2] + (d[2] * inv + 127u) / 255u));
                        d[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (d[3] * inv + 127u) / 255u));
                    }
                    s += 4;
                    d += 4;
                }
            }
        }
    } else {
        for (int row = 0; row < ich; ++row) {
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
            uint8_t* d = dst->bgra.data()
                + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst->width) + static_cast<size_t>(cdx)) * 4u;
            if (!alphaBlend) {
                std::memcpy(d, s, static_cast<size_t>(icw) * 4u);
            } else {
                for (int c = 0; c < icw; ++c) {
                    const uint32_t sa = s[3];
                    if (sa == 255) {
                        std::memcpy(d, s, 4);
                    } else if (sa > 0) {
                        const uint32_t inv = 255u - sa;
                        d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[0] + (d[0] * inv + 127u) / 255u));
                        d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[1] + (d[1] * inv + 127u) / 255u));
                        d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, s[2] + (d[2] * inv + 127u) / 255u));
                        d[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (d[3] * inv + 127u) / 255u));
                    }
                    s += 4;
                    d += 4;
                }
            }
        }
    }
    markDirtyLocked(dstLayer, static_cast<int>(cdx), static_cast<int>(cdy), icw, ich);
}

void Framebuffer::transferRect(int srcLayer, int sx, int sy, int w, int h, int rop, int dstLayer, int dx, int dy)
{
    if (w <= 0 || h <= 0) return;
    const int fn = rop & 0x0F;
    if (fn == 0x5) {
        // DEST (no-op)
        return;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const auto sit = layers_.find(srcLayer);
    if (sit == layers_.end() || sit->second.width <= 0 || sit->second.height <= 0) return;

    Layer* dst = ensureLayerLocked(dstLayer);
    if (!dst) return;

    const int64_t endDstX = static_cast<int64_t>(dx) + static_cast<int64_t>(w);
    const int64_t endDstY = static_cast<int64_t>(dy) + static_cast<int64_t>(h);
    if (dstLayer < 0 && (dst->width == 0 || dst->height == 0 || endDstX > dst->width || endDstY > dst->height)) {
        if (endDstX > 0 && endDstY > 0) {
            const int64_t targetW = std::max<int64_t>(dst->width, endDstX);
            const int64_t targetH = std::max<int64_t>(dst->height, endDstY);
            if (targetW <= kMaxLayerDim && targetH <= kMaxLayerDim) {
                resizeLayerLocked(dstLayer, *dst, static_cast<int>(targetW), static_cast<int>(targetH));
            }
        }
    }

    const Layer& src = layers_.at(srcLayer);
    if (dst->width <= 0 || dst->height <= 0) return;

    int64_t csx = sx;
    int64_t csy = sy;
    int64_t cdx = dx;
    int64_t cdy = dy;
    int64_t cw = w;
    int64_t ch = h;
    if (csx < 0) { cdx -= csx; cw += csx; csx = 0; }
    if (csy < 0) { cdy -= csy; ch += csy; csy = 0; }
    if (cdx < 0) { csx -= cdx; cw += cdx; cdx = 0; }
    if (cdy < 0) { csy -= cdy; ch += cdy; cdy = 0; }
    cw = std::min<int64_t>({cw, static_cast<int64_t>(src.width) - csx, static_cast<int64_t>(dst->width) - cdx});
    ch = std::min<int64_t>({ch, static_cast<int64_t>(src.height) - csy, static_cast<int64_t>(dst->height) - cdy});
    if (cw <= 0 || ch <= 0) return;

    const int icw = static_cast<int>(cw);
    const int ich = static_cast<int>(ch);

    if (srcLayer == dstLayer) {
        std::vector<uint8_t> tmp(static_cast<size_t>(icw) * static_cast<size_t>(ich) * 4u);
        for (int row = 0; row < ich; ++row) {
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
            std::memcpy(
                tmp.data() + static_cast<size_t>(row) * static_cast<size_t>(icw) * 4u,
                s,
                static_cast<size_t>(icw) * 4u);
        }
        for (int row = 0; row < ich; ++row) {
            const uint8_t* s = tmp.data() + static_cast<size_t>(row) * static_cast<size_t>(icw) * 4u;
            uint8_t* d = dst->bgra.data()
                + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst->width) + static_cast<size_t>(cdx)) * 4u;
            for (int c = 0; c < icw; ++c) {
                applyRopPixel(fn, s, d);
                s += 4;
                d += 4;
            }
        }
    } else {
        for (int row = 0; row < ich; ++row) {
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
            uint8_t* d = dst->bgra.data()
                + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst->width) + static_cast<size_t>(cdx)) * 4u;
            for (int c = 0; c < icw; ++c) {
                applyRopPixel(fn, s, d);
                s += 4;
                d += 4;
            }
        }
    }

    markDirtyLocked(dstLayer, static_cast<int>(cdx), static_cast<int>(cdy), icw, ich);
}

void Framebuffer::setCursorFromLayer(int hotspotX, int hotspotY, int srcLayer, int sx, int sy, int w, int h)
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto sit = layers_.find(srcLayer);
    if (sit == layers_.end() || w <= 0 || h <= 0 || w > 256 || h > 256) {
        cursor_.visible = false;
        ++cursor_.revision;
        return;
    }
    const Layer& src = sit->second;
    cursor_.hotspotX = hotspotX;
    cursor_.hotspotY = hotspotY;
    cursor_.width = w;
    cursor_.height = h;
    cursor_.bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0);
    for (int row = 0; row < h; ++row) {
        const int64_t srcY = static_cast<int64_t>(sy) + row;
        if (srcY < 0 || srcY >= src.height) continue;
        for (int col = 0; col < w; ++col) {
            const int64_t srcX = static_cast<int64_t>(sx) + col;
            if (srcX < 0 || srcX >= src.width) continue;
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(srcY) * static_cast<size_t>(src.width) + static_cast<size_t>(srcX)) * 4u;
            uint8_t* d = cursor_.bgra.data()
                + (static_cast<size_t>(row) * static_cast<size_t>(w) + static_cast<size_t>(col)) * 4u;
            std::memcpy(d, s, 4);
        }
    }
    sanitizeOpaqueCursorBgra(cursor_.bgra, w, h);
    cursor_.visible = true;
    ++cursor_.revision;
}

void Framebuffer::setCursorRgba(int hotspotX, int hotspotY, int w, int h, const uint8_t* rgba)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (!rgba || w <= 0 || h <= 0 || w > 256 || h > 256) {
        cursor_.visible = false;
        ++cursor_.revision;
        return;
    }
    cursor_.hotspotX = hotspotX;
    cursor_.hotspotY = hotspotY;
    cursor_.width = w;
    cursor_.height = h;
    cursor_.bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < pxCount; ++i) {
        const uint8_t r = rgba[i * 4 + 0];
        const uint8_t g = rgba[i * 4 + 1];
        const uint8_t b = rgba[i * 4 + 2];
        const uint8_t a = rgba[i * 4 + 3];
        cursor_.bgra[i * 4 + 0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
        cursor_.bgra[i * 4 + 1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
        cursor_.bgra[i * 4 + 2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
        cursor_.bgra[i * 4 + 3] = a;
    }
    sanitizeOpaqueCursorBgra(cursor_.bgra, w, h);
    cursor_.visible = true;
    ++cursor_.revision;
}

void Framebuffer::setCursorPosition(int x, int y)
{
    std::lock_guard<std::mutex> lock(mu_);
    cursor_.x = x;
    cursor_.y = y;
}

bool Framebuffer::hasVisibleCursor() const noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    return cursor_.visible && cursor_.width > 0 && cursor_.height > 0 && !cursor_.bgra.empty();
}

int Framebuffer::width() const noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = layers_.find(0);
    return (it != layers_.end()) ? it->second.width : 0;
}

int Framebuffer::height() const noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = layers_.find(0);
    return (it != layers_.end()) ? it->second.height : 0;
}

uint64_t Framebuffer::revision() const noexcept
{
    std::lock_guard<std::mutex> lock(mu_);
    return revision_;
}

bool Framebuffer::copyPrimaryBgra(int& outW, int& outH, std::vector<uint8_t>& outBgra) const
{
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = layers_.find(0);
    if (it == layers_.end() || it->second.width <= 0 || it->second.height <= 0) {
        return false;
    }
    outW = it->second.width;
    outH = it->second.height;
    outBgra = it->second.bgra;
    return true;
}

Framebuffer::CursorState Framebuffer::cursorSnapshot() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return cursor_;
}

} // namespace omg
