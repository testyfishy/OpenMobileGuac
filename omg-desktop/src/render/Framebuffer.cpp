#include "render/Framebuffer.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>

namespace omg {

using Microsoft::WRL::ComPtr;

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
    const int x1 = std::min(x, rx);
    const int y1 = std::min(y, ry);
    const int x2 = std::max(x + w, rx + rw);
    const int y2 = std::max(y + h, ry + rh);
    x = x1;
    y = y1;
    w = x2 - x1;
    h = y2 - y1;
}

bool decodeImageWithWic(const uint8_t* bytes, size_t len, DecodedImage& out)
{
    if (!bytes || len == 0 || len > 64u * 1024u * 1024u) {
        return false;
    }

    // Ensure COM is initialized on worker threads (harmless if already initialized on this thread).
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninitCom = (comHr == S_OK);
    struct ComGuard {
        bool active;
        ~ComGuard()
        {
            if (active) CoUninitialize();
        }
    } guard{uninitCom};

    thread_local ComPtr<IWICImagingFactory> factory;
    if (!factory) {
        if (FAILED(CoCreateInstance(
                CLSID_WICImagingFactory2,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&factory)))) {
            if (FAILED(CoCreateInstance(
                    CLSID_WICImagingFactory,
                    nullptr,
                    CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(&factory)))) {
                return false;
            }
        }
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(bytes), static_cast<DWORD>(len)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) {
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter))) return false;
    if (FAILED(converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }

    const UINT stride = w * 4u;
    const size_t totalBytes = static_cast<size_t>(stride) * static_cast<size_t>(h);
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.bgra.resize(totalBytes);

    if (FAILED(converter->CopyPixels(
            nullptr, stride, static_cast<UINT>(totalBytes), out.bgra.data()))) {
        out.width = 0;
        out.height = 0;
        out.bgra.clear();
        return false;
    }
    return true;
}

Framebuffer::Layer& Framebuffer::ensureLayerLocked(int layerIdx)
{
    return layers_[layerIdx];
}

void Framebuffer::markDirtyLocked(int layerIdx, int x, int y, int w, int h)
{
    if (layerIdx != 0) return;
    const auto it = layers_.find(0);
    if (it == layers_.end() || it->second.width <= 0 || it->second.height <= 0) return;
    const int x1 = std::clamp(x, 0, it->second.width);
    const int y1 = std::clamp(y, 0, it->second.height);
    const int x2 = std::clamp(x + w, 0, it->second.width);
    const int y2 = std::clamp(y + h, 0, it->second.height);
    if (x2 > x1 && y2 > y1) {
        dirty_.unite(x1, y1, x2 - x1, y2 - y1);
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
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return;
    std::lock_guard<std::mutex> lock(mu_);
    Layer& layer = ensureLayerLocked(layerIdx);
    if (layer.width == width && layer.height == height) {
        return;
    }
    std::vector<uint8_t> next(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0);
    // Preserve top-left overlap if resizing an existing surface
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
    // Fill alpha=255 for newly created layer 0 pixels so background is opaque black
    if (layerIdx == 0) {
        for (size_t i = 3; i < next.size(); i += 4) {
            if (next[i] == 0) next[i] = 255;
        }
    }
    layer.width = width;
    layer.height = height;
    layer.bgra = std::move(next);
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
    std::lock_guard<std::mutex> lock(mu_);
    Layer& dst = ensureLayerLocked(layerIdx);
    if (dst.width == 0 || dst.height == 0) {
        // Auto-grow offscreen buffers/layers if drawn before explicit size instruction
        const int newW = std::max(1, x + img.width);
        const int newH = std::max(1, y + img.height);
        dst.width = newW;
        dst.height = newH;
        dst.bgra.assign(static_cast<size_t>(newW) * static_cast<size_t>(newH) * 4u, 0);
        if (layerIdx == 0) fullDirty_ = true;
    }

    const int startX = std::max(0, x);
    const int startY = std::max(0, y);
    const int endX = std::min(dst.width, x + img.width);
    const int endY = std::min(dst.height, y + img.height);
    if (endX <= startX || endY <= startY) return;

    const int copyW = endX - startX;
    for (int row = startY; row < endY; ++row) {
        const int srcRow = row - y;
        const uint8_t* s = img.bgra.data()
            + (static_cast<size_t>(srcRow) * static_cast<size_t>(img.width) + static_cast<size_t>(startX - x)) * 4u;
        uint8_t* d = dst.bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst.width) + static_cast<size_t>(startX)) * 4u;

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
                    // Porter-Duff SrcOver for premultiplied BGRA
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
    Layer& dst = ensureLayerLocked(layerIdx);
    if (dst.width <= 0 || dst.height <= 0) return;

    const int startX = std::max(0, x);
    const int startY = std::max(0, y);
    const int endX = std::min(dst.width, x + w);
    const int endY = std::min(dst.height, y + h);
    if (endX <= startX || endY <= startY) return;

    for (int row = startY; row < endY; ++row) {
        const uint8_t* s = rgba
            + (static_cast<size_t>(row - y) * static_cast<size_t>(w) + static_cast<size_t>(startX - x)) * 4u;
        uint8_t* d = dst.bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst.width) + static_cast<size_t>(startX)) * 4u;
        const int cols = endX - startX;
        for (int c = 0; c < cols; ++c) {
            d[0] = s[2]; // B
            d[1] = s[1]; // G
            d[2] = s[0]; // R
            d[3] = 255;  // A
            s += 4;
            d += 4;
        }
    }
    markDirtyLocked(layerIdx, startX, startY, endX - startX, endY - startY);
}

void Framebuffer::fillRectOnLayer(int layerIdx, int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    Layer& dst = ensureLayerLocked(layerIdx);
    if (dst.width <= 0 || dst.height <= 0) return;

    const int startX = std::max(0, x);
    const int startY = std::max(0, y);
    const int endX = std::min(dst.width, x + w);
    const int endY = std::min(dst.height, y + h);
    if (endX <= startX || endY <= startY) return;

    const uint32_t px = static_cast<uint32_t>(b)
        | (static_cast<uint32_t>(g) << 8)
        | (static_cast<uint32_t>(r) << 16)
        | (static_cast<uint32_t>(a) << 24);

    for (int row = startY; row < endY; ++row) {
        uint8_t* d = dst.bgra.data()
            + (static_cast<size_t>(row) * static_cast<size_t>(dst.width) + static_cast<size_t>(startX)) * 4u;
        const int cols = endX - startX;
        if (a == 255) {
            uint32_t* d32 = reinterpret_cast<uint32_t*>(d);
            std::fill_n(d32, cols, px);
        } else if (a > 0) {
            const uint32_t inv = 255u - a;
            const uint32_t pb = (static_cast<uint32_t>(b) * a + 127u) / 255u;
            const uint32_t pg = (static_cast<uint32_t>(g) * a + 127u) / 255u;
            const uint32_t pr = (static_cast<uint32_t>(r) * a + 127u) / 255u;
            for (int c = 0; c < cols; ++c) {
                d[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, pb + (d[0] * inv + 127u) / 255u));
                d[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, pg + (d[1] * inv + 127u) / 255u));
                d[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, pr + (d[2] * inv + 127u) / 255u));
                d[3] = 255;
                d += 4;
            }
        }
    }
    markDirtyLocked(layerIdx, startX, startY, endX - startX, endY - startY);
}

void Framebuffer::copyRect(int srcLayer, int sx, int sy, int w, int h, int dstLayer, int dx, int dy, bool alphaBlend)
{
    if (w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    const auto sit = layers_.find(srcLayer);
    const auto dit = layers_.find(dstLayer);
    if (sit == layers_.end() || dit == layers_.end()) return;
    const Layer& src = sit->second;
    Layer& dst = dit->second;
    if (src.width <= 0 || src.height <= 0 || dst.width <= 0 || dst.height <= 0) return;

    // Clip both source and destination simultaneously
    int csx = sx, csy = sy, cdx = dx, cdy = dy, cw = w, ch = h;
    if (csx < 0) { cdx -= csx; cw += csx; csx = 0; }
    if (csy < 0) { cdy -= csy; ch += csy; csy = 0; }
    if (cdx < 0) { csx -= cdx; cw += cdx; cdx = 0; }
    if (cdy < 0) { csy -= cdy; ch += cdy; cdy = 0; }
    cw = std::min({cw, src.width - csx, dst.width - cdx});
    ch = std::min({ch, src.height - csy, dst.height - cdy});
    if (cw <= 0 || ch <= 0) return;

    if (srcLayer == dstLayer) {
        // Overlap-safe copy inside the same layer
        const bool reverseY = (cdy > csy);
        for (int i = 0; i < ch; ++i) {
            const int row = reverseY ? (ch - 1 - i) : i;
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
            uint8_t* d = dst.bgra.data()
                + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst.width) + static_cast<size_t>(cdx)) * 4u;
            std::memmove(d, s, static_cast<size_t>(cw) * 4u);
        }
    } else {
        for (int row = 0; row < ch; ++row) {
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(csy + row) * static_cast<size_t>(src.width) + static_cast<size_t>(csx)) * 4u;
            uint8_t* d = dst.bgra.data()
                + (static_cast<size_t>(cdy + row) * static_cast<size_t>(dst.width) + static_cast<size_t>(cdx)) * 4u;
            if (!alphaBlend) {
                std::memcpy(d, s, static_cast<size_t>(cw) * 4u);
            } else {
                for (int c = 0; c < cw; ++c) {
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
    markDirtyLocked(dstLayer, cdx, cdy, cw, ch);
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
        const int srcY = sy + row;
        if (srcY < 0 || srcY >= src.height) continue;
        for (int col = 0; col < w; ++col) {
            const int srcX = sx + col;
            if (srcX < 0 || srcX >= src.width) continue;
            const uint8_t* s = src.bgra.data()
                + (static_cast<size_t>(srcY) * static_cast<size_t>(src.width) + static_cast<size_t>(srcX)) * 4u;
            uint8_t* d = cursor_.bgra.data()
                + (static_cast<size_t>(row) * static_cast<size_t>(w) + static_cast<size_t>(col)) * 4u;
            std::memcpy(d, s, 4);
        }
    }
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
    cursor_.visible = true;
    ++cursor_.revision;
}

void Framebuffer::setCursorPosition(int x, int y)
{
    std::lock_guard<std::mutex> lock(mu_);
    cursor_.x = x;
    cursor_.y = y;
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
