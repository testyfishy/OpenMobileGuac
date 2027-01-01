#pragma once

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace omg {

struct DirtyRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool empty() const noexcept { return w <= 0 || h <= 0; }
    void unite(int rx, int ry, int rw, int rh) noexcept;
};

struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra; // Premultiplied 32-bit BGRA (4 bytes per pixel)
};

// Decodes PNG, JPEG, WebP, BMP, or GIF bytes into premultiplied BGRA32 using Windows Imaging Component (WIC).
bool decodeImageWithWic(const uint8_t* bytes, size_t len, DecodedImage& out);

class Framebuffer {
public:
    struct CursorState {
        int x = 0;
        int y = 0;
        int hotspotX = 0;
        int hotspotY = 0;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> bgra;
        bool visible = false;
        uint64_t revision = 0;
    };

    void clear();
    void resizeLayer(int layerIdx, int width, int height);
    void disposeLayer(int layerIdx);

    void drawImageOnLayer(int layerIdx, int x, int y, const DecodedImage& img, bool alphaBlend = true);
    void blitRgbaOnLayer(int layerIdx, int x, int y, int w, int h, const uint8_t* rgba);
    void fillRectOnLayer(int layerIdx, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255);
    void copyRect(int srcLayer, int sx, int sy, int w, int h, int dstLayer, int dx, int dy, bool alphaBlend = false);

    // Guacamole cursor instruction: copies a region from srcLayer into the hardware cursor image.
    void setCursorFromLayer(int hotspotX, int hotspotY, int srcLayer, int sx, int sy, int w, int h);
    // Direct VNC RichCursor: RGBA pixels (premultiplied or straight alpha)
    void setCursorRgba(int hotspotX, int hotspotY, int w, int h, const uint8_t* rgba);
    void setCursorPosition(int x, int y);

    int width() const noexcept;
    int height() const noexcept;
    uint64_t revision() const noexcept;

    // Thread-safe snapshot/upload helper: executes fn(width, height, strideBytes, bgraPtr, dirtyRect, fullUpload)
    // under lock and clears the pending dirty rectangle.
    template <typename Fn>
    bool consumeForUpload(uint64_t& lastRevision, Fn&& fn)
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = layers_.find(0);
        if (it == layers_.end() || it->second.width <= 0 || it->second.height <= 0) {
            return false;
        }
        if (revision_ == lastRevision && dirty_.empty()) {
            return false;
        }
        const Layer& base = it->second;
        const bool fullUpload = fullDirty_ || (lastRevision == 0);
        const DirtyRect rect = fullUpload ? DirtyRect{0, 0, base.width, base.height} : dirty_;
        fn(base.width, base.height, base.width * 4, base.bgra.data(), rect, fullUpload);
        dirty_ = DirtyRect{};
        fullDirty_ = false;
        lastRevision = revision_;
        return true;
    }

    // Copies the full layer-0 framebuffer for GDI fallback rendering.
    bool copyPrimaryBgra(int& outW, int& outH, std::vector<uint8_t>& outBgra) const;
    CursorState cursorSnapshot() const;

private:
    struct Layer {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> bgra;
    };

    Layer& ensureLayerLocked(int layerIdx);
    void markDirtyLocked(int layerIdx, int x, int y, int w, int h);

    mutable std::mutex mu_;
    std::unordered_map<int, Layer> layers_;
    DirtyRect dirty_;
    bool fullDirty_ = true;
    uint64_t revision_ = 0;
    CursorState cursor_;
};

} // namespace omg
