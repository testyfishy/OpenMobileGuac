#include "render/Framebuffer.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <mutex>

namespace omg {

using Microsoft::WRL::ComPtr;

namespace {

// GUID_ContainerFormatWebp ({e094b0e2-67f2-45b3-b0ea-115337ca7cf3})
constexpr GUID kContainerFormatWebp = {
    0xe094b0e2u, 0x67f2u, 0x45b3u,
    {0xb0u, 0xeau, 0x11u, 0x53u, 0x37u, 0xcau, 0x7cu, 0xf3u}
};

constexpr uint64_t kMaxDecodedPixels = 64ull * 1024ull * 1024ull;

// Keeps COM apartment alive for the entire lifetime of the thread_local IWICImagingFactory
// so Release() ALWAYS runs before CoUninitialize() on worker thread exit.
struct WicThreadContext {
    bool comOwned = false;
    ComPtr<IWICImagingFactory> factory;

    WicThreadContext()
    {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // CoUninitialize must be balanced for BOTH S_OK and S_FALSE (SUCCEEDED(hr)).
        comOwned = SUCCEEDED(hr);
        if (FAILED(CoCreateInstance(
                CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        }
    }

    ~WicThreadContext()
    {
        factory.Reset();
        if (comOwned) {
            CoUninitialize();
        }
    }
};

} // namespace

bool supportsWebpDecode() noexcept
{
    static std::once_flag sOnce;
    static bool sSupported = false;
    std::call_once(sOnce, []() noexcept {
        try {
            thread_local WicThreadContext ctx;
            if (!ctx.factory) {
                sSupported = false;
                return;
            }
            ComPtr<IWICBitmapDecoder> decoder;
            const HRESULT hr = ctx.factory->CreateDecoder(kContainerFormatWebp, nullptr, &decoder);
            sSupported = SUCCEEDED(hr) && decoder != nullptr;
        } catch (...) {
            sSupported = false;
        }
    });
    return sSupported;
}

bool decodeEncodedImage(const uint8_t* bytes, size_t len, DecodedImage& out)
{
    if (!bytes || len == 0 || len > 64u * 1024u * 1024u) {
        return false;
    }

    thread_local WicThreadContext ctx;
    if (!ctx.factory) return false;

    ComPtr<IWICStream> stream;
    if (FAILED(ctx.factory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes), static_cast<DWORD>(len)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(ctx.factory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) {
        return false;
    }
    const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    if (pixels > kMaxDecodedPixels) {
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(ctx.factory->CreateFormatConverter(&converter))) return false;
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

    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(totalBytes), out.bgra.data()))) {
        out.width = 0;
        out.height = 0;
        out.bgra.clear();
        return false;
    }
    return true;
}

} // namespace omg
