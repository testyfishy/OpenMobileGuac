#include "render/Framebuffer.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace omg {

using Microsoft::WRL::ComPtr;

namespace {

// Keeps COM apartment alive for the entire lifetime of the thread_local IWICImagingFactory
// so Release() ALWAYS runs before CoUninitialize() on worker thread exit.
struct WicThreadContext {
    bool comOwned = false;
    ComPtr<IWICImagingFactory> factory;

    WicThreadContext()
    {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comOwned = (hr == S_OK);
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
