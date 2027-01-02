#include "render/D3D11Renderer.h"

#include "core/DiagnosticLog.h"
#include "core/Utf8.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace omg {

using Microsoft::WRL::ComPtr;

namespace {

struct alignas(16) DrawConstants {
    // NDC rect: (left, top, width, height) in [-1, 1] space so viewport stays [0,0,swapW,swapH]
    float rectLeft;
    float rectTop;
    float rectWidth;
    float rectHeight;
    float texelSizeX;
    float texelSizeY;
    float sharpness;
    float pad;
};

constexpr char kShaderSrc[] = R"(
cbuffer DrawCB : register(b0) {
    float4 gRect;       // (left, top, width, height) in NDC
    float2 gTexelSize;
    float  gSharpness;
    float  gPad;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    // Triangle strip quad: 0=(0,0), 1=(1,0), 2=(0,1), 3=(1,1)
    float2 uv = float2(id & 1, (id >> 1) & 1);
    VSOut o;
    o.uv = uv;
    o.pos = float4(gRect.x + uv.x * gRect.z, gRect.y - uv.y * gRect.w, 0.0, 1.0);
    return o;
}

Texture2D    gTex : register(t0);
SamplerState gSmp : register(s0);

// AMD FidelityFX Contrast-Adaptive Sharpening (CAS) tuned for crisp remote desktop text.
float4 PSCas(VSOut i) : SV_TARGET {
    float3 e = gTex.Sample(gSmp, i.uv).rgb;
    if (gSharpness <= 0.001) {
        return float4(e, 1.0);
    }
    float3 b = gTex.Sample(gSmp, i.uv + float2(0.0, -gTexelSize.y)).rgb;
    float3 d = gTex.Sample(gSmp, i.uv + float2(-gTexelSize.x, 0.0)).rgb;
    float3 f = gTex.Sample(gSmp, i.uv + float2(gTexelSize.x, 0.0)).rgb;
    float3 h = gTex.Sample(gSmp, i.uv + float2(0.0, gTexelSize.y)).rgb;

    float3 mn = min(min(min(b, d), min(f, h)), e);
    float3 mx = max(max(max(b, d), max(f, h)), e);

    float3 invMx = rcp(max(mx, float3(1e-5, 1e-5, 1e-5)));
    float3 amp = saturate(min(mn, 1.0 - mx) * invMx);
    amp = sqrt(amp);

    float peak = -1.0 / lerp(8.0, 5.0, saturate(gSharpness));
    float3 w = amp * peak;
    float3 rcpWeight = rcp(1.0 + 4.0 * w);

    float3 outColor = saturate(((b + d + f + h) * w + e) * rcpWeight);
    return float4(outColor, 1.0);
}

float4 PSCursor(VSOut i) : SV_TARGET {
    return gTex.Sample(gSmp, i.uv);
}
)";

DrawConstants makeQuadConstants(
    float px, float py, float pw, float ph,
    int surfW, int surfH,
    int texW, int texH,
    float sharpness) noexcept
{
    const float sw = static_cast<float>(std::max(1, surfW));
    const float sh = static_cast<float>(std::max(1, surfH));
    DrawConstants c{};
    c.rectLeft = (px / sw) * 2.0f - 1.0f;
    c.rectTop = 1.0f - (py / sh) * 2.0f;
    c.rectWidth = (pw / sw) * 2.0f;
    c.rectHeight = (ph / sh) * 2.0f;
    c.texelSizeX = 1.0f / static_cast<float>(std::max(1, texW));
    c.texelSizeY = 1.0f / static_cast<float>(std::max(1, texH));
    c.sharpness = sharpness;
    return c;
}

} // namespace

D3D11Renderer::~D3D11Renderer()
{
    shutdown();
}

void D3D11Renderer::resetSessionState() noexcept
{
    cursorSrv_.Reset();
    cursorTex_.Reset();
    remoteSrv_.Reset();
    remoteTex_.Reset();
    uploadedFbRevision_ = 0;
    uploadedCursorRevision_ = 0;
    remoteW_ = 0;
    remoteH_ = 0;
    cursorTexW_ = 0;
    cursorTexH_ = 0;
    viewport_ = {};
}

void D3D11Renderer::shutdown()
{
    resetSessionState();
    constantBuf_.Reset();
    rasterScissor_.Reset();
    blendAlpha_.Reset();
    samplerLinear_.Reset();
    psCursor_.Reset();
    psCas_.Reset();
    vs_.Reset();
    rtv_.Reset();
    swapChain_.Reset();
    ctx_.Reset();
    device_.Reset();
    d3dReady_ = false;
}

bool D3D11Renderer::initialize(HWND hwnd, int width, int height)
{
    shutdown();
    hwnd_ = hwnd;
    swapW_ = std::max(1, width);
    swapH_ = std::max(1, height);

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;
    const char* driverLabel = "Hardware";

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = static_cast<UINT>(swapW_);
    scd.BufferDesc.Height = static_cast<UINT>(swapH_);
    scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
        &scd, &swapChain_, &device_, &achievedLevel, &ctx_);

    if (FAILED(hr)) {
        scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        scd.BufferCount = 1;
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &scd, &swapChain_, &device_, &achievedLevel, &ctx_);
    }

    if (FAILED(hr)) {
        driverLabel = "WARP";
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.BufferCount = 2;
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &scd, &swapChain_, &device_, &achievedLevel, &ctx_);
    }

    if (FAILED(hr)) {
        diagLog().warn("gpu", "D3D11 initialization failed; falling back to GDI StretchDIBits");
        shutdown();
        return false;
    }

    // Prevent DXGI from hijacking Alt+Enter inside remote desktop sessions.
    ComPtr<IDXGIDevice> dxgiDevice;
    if (SUCCEEDED(device_.As(&dxgiDevice))) {
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDevice->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC ad{};
            if (SUCCEEDED(adapter->GetDesc(&ad))) {
                const char* fl = (achievedLevel >= D3D_FEATURE_LEVEL_11_1) ? "11.1"
                    : (achievedLevel >= D3D_FEATURE_LEVEL_11_0 ? "11.0" : "10.1");
                diagLog().info(
                    "gpu",
                    std::string("D3D11 ") + driverLabel + " ready (" + toUtf8(ad.Description)
                        + ", FL " + fl + ")");
            }
            ComPtr<IDXGIFactory> factory;
            if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
                factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
            }
        }
    }

    ComPtr<ID3D11Texture2D> backBuf;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuf)))
        || FAILED(device_->CreateRenderTargetView(backBuf.Get(), nullptr, &rtv_))) {
        shutdown();
        return false;
    }

    if (!createShaders()) {
        shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    device_->CreateSamplerState(&smp, &samplerLinear_);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    device_->CreateBlendState(&bd, &blendAlpha_);

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    device_->CreateRasterizerState(&rd, &rasterScissor_);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(DrawConstants);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    device_->CreateBuffer(&cbd, nullptr, &constantBuf_);

    d3dReady_ = (vs_ && psCas_ && psCursor_ && samplerLinear_ && blendAlpha_ && rasterScissor_ && constantBuf_);
    return d3dReady_;
}

bool D3D11Renderer::createShaders()
{
    ComPtr<ID3DBlob> vsBlob, psCasBlob, psCurBlob, errBlob;
    if (FAILED(D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr,
                          "VSMain", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob))) {
        return false;
    }
    if (FAILED(D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr,
                          "PSCas", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psCasBlob, &errBlob))) {
        return false;
    }
    if (FAILED(D3DCompile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr,
                          "PSCursor", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psCurBlob, &errBlob))) {
        return false;
    }

    return SUCCEEDED(device_->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs_))
        && SUCCEEDED(device_->CreatePixelShader(psCasBlob->GetBufferPointer(), psCasBlob->GetBufferSize(), nullptr, &psCas_))
        && SUCCEEDED(device_->CreatePixelShader(psCurBlob->GetBufferPointer(), psCurBlob->GetBufferSize(), nullptr, &psCursor_));
}

void D3D11Renderer::resizeSwapChain(int width, int height)
{
    if (width <= 0 || height <= 0) return; // Ignore minimize (0x0)
    if (width == swapW_ && height == swapH_) return;
    swapW_ = width;
    swapH_ = height;

    if (!d3dReady_ || !swapChain_) return;
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    rtv_.Reset();

    if (FAILED(swapChain_->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, 0))) {
        initialize(hwnd_, width, height);
        return;
    }

    ComPtr<ID3D11Texture2D> backBuf;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuf)))
        || FAILED(device_->CreateRenderTargetView(backBuf.Get(), nullptr, &rtv_))) {
        d3dReady_ = false;
    }
}

bool D3D11Renderer::ensureRemoteTexture(int w, int h)
{
    if (remoteTex_ && remoteW_ == w && remoteH_ == h) return true;
    remoteSrv_.Reset();
    remoteTex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &remoteTex_))
        || FAILED(device_->CreateShaderResourceView(remoteTex_.Get(), nullptr, &remoteSrv_))) {
        remoteTex_.Reset();
        remoteSrv_.Reset();
        return false;
    }
    remoteW_ = w;
    remoteH_ = h;
    uploadedFbRevision_ = 0;
    return true;
}

bool D3D11Renderer::ensureCursorTexture(int w, int h)
{
    if (cursorTex_ && cursorTexW_ == w && cursorTexH_ == h) return true;
    cursorSrv_.Reset();
    cursorTex_.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device_->CreateTexture2D(&td, nullptr, &cursorTex_))
        || FAILED(device_->CreateShaderResourceView(cursorTex_.Get(), nullptr, &cursorSrv_))) {
        cursorTex_.Reset();
        cursorSrv_.Reset();
        return false;
    }
    cursorTexW_ = w;
    cursorTexH_ = h;
    return true;
}

void D3D11Renderer::updateViewport(int surfaceW, int surfaceH, int topInsetPx, int remoteW, int remoteH)
{
    topInsetPx_ = topInsetPx;
    const float availW = static_cast<float>(std::max(1, surfaceW));
    const float availH = static_cast<float>(std::max(1, surfaceH - topInsetPx));
    if (remoteW <= 0 || remoteH <= 0) {
        viewport_ = {0.0f, static_cast<float>(topInsetPx), availW, availH};
        return;
    }

    if (scaleFit_) {
        const float scale = std::min(availW / static_cast<float>(remoteW), availH / static_cast<float>(remoteH));
        const float drawW = std::floor(static_cast<float>(remoteW) * scale);
        const float drawH = std::floor(static_cast<float>(remoteH) * scale);
        viewport_.x = std::floor((availW - drawW) * 0.5f);
        viewport_.y = static_cast<float>(topInsetPx) + std::floor((availH - drawH) * 0.5f);
        viewport_.w = std::max(1.0f, drawW);
        viewport_.h = std::max(1.0f, drawH);
    } else {
        viewport_.w = static_cast<float>(remoteW);
        viewport_.h = static_cast<float>(remoteH);
        viewport_.x = std::floor((availW - viewport_.w) * 0.5f);
        viewport_.y = static_cast<float>(topInsetPx) + std::floor((availH - viewport_.h) * 0.5f);
    }
}

void D3D11Renderer::render(Framebuffer& fb, HWND hwnd, int topInsetPx)
{
    if (!d3dReady_ || !rtv_) {
        renderGdiFallback(fb, hwnd, topInsetPx);
        return;
    }

    fb.consumeForUpload(
        uploadedFbRevision_,
        [&](int w, int h, int strideBytes, const uint8_t* bgra, const DirtyRect& dirty, bool fullUpload) {
            if (!ensureRemoteTexture(w, h)) return;
            if (fullUpload || dirty.empty() || (dirty.w == w && dirty.h == h)) {
                ctx_->UpdateSubresource(remoteTex_.Get(), 0, nullptr, bgra, static_cast<UINT>(strideBytes), 0);
            } else {
                D3D11_BOX box{};
                box.left = static_cast<UINT>(dirty.x);
                box.top = static_cast<UINT>(dirty.y);
                box.front = 0;
                box.right = static_cast<UINT>(dirty.x + dirty.w);
                box.bottom = static_cast<UINT>(dirty.y + dirty.h);
                box.back = 1;
                const uint8_t* subPtr = bgra
                    + static_cast<size_t>(dirty.y) * static_cast<size_t>(strideBytes)
                    + static_cast<size_t>(dirty.x) * 4u;
                ctx_->UpdateSubresource(remoteTex_.Get(), 0, &box, subPtr, static_cast<UINT>(strideBytes), 0);
            }
        });

    updateViewport(swapW_, swapH_, topInsetPx, remoteW_, remoteH_);

    // Flagship OMG calibrated dark slate #12151B
    const float clearColor[4] = {0.071f, 0.082f, 0.106f, 1.0f};
    ctx_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
    ctx_->ClearRenderTargetView(rtv_.Get(), clearColor);

    // Always use full non-negative viewport; position desktop & cursor via NDC rect constants
    D3D11_VIEWPORT fullVp{0.0f, 0.0f, static_cast<float>(swapW_), static_cast<float>(swapH_), 0.0f, 1.0f};
    ctx_->RSSetViewports(1, &fullVp);

    if (remoteSrv_ && remoteW_ > 0 && remoteH_ > 0) {
        const float sharp = (casLevel_ == 2) ? 0.90f : (casLevel_ == 1 ? 0.55f : 0.0f);
        const DrawConstants cb = makeQuadConstants(
            viewport_.x, viewport_.y, viewport_.w, viewport_.h,
            swapW_, swapH_, remoteW_, remoteH_, sharp);
        ctx_->UpdateSubresource(constantBuf_.Get(), 0, nullptr, &cb, 0, 0);

        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx_->IASetInputLayout(nullptr);
        ctx_->VSSetShader(vs_.Get(), nullptr, 0);
        ctx_->VSSetConstantBuffers(0, 1, constantBuf_.GetAddressOf());
        ctx_->PSSetShader(psCas_.Get(), nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, constantBuf_.GetAddressOf());
        ctx_->PSSetShaderResources(0, 1, remoteSrv_.GetAddressOf());
        ctx_->PSSetSamplers(0, 1, samplerLinear_.GetAddressOf());
        ctx_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        ctx_->Draw(4, 0);

        const auto cur = fb.cursorSnapshot();
        if (cur.visible && cur.width > 0 && cur.height > 0 && !cur.bgra.empty()) {
            if (cur.revision != uploadedCursorRevision_) {
                if (ensureCursorTexture(cur.width, cur.height)) {
                    ctx_->UpdateSubresource(
                        cursorTex_.Get(), 0, nullptr, cur.bgra.data(), static_cast<UINT>(cur.width * 4), 0);
                    uploadedCursorRevision_ = cur.revision;
                }
            }
            if (cursorSrv_) {
                const LONG scLeft = std::clamp(static_cast<LONG>(std::floor(viewport_.x)), 0L, static_cast<LONG>(swapW_));
                const LONG scTop = std::clamp(static_cast<LONG>(std::floor(viewport_.y)), 0L, static_cast<LONG>(swapH_));
                const LONG scRight = std::clamp(
                    static_cast<LONG>(std::ceil(viewport_.x + viewport_.w)), scLeft, static_cast<LONG>(swapW_));
                const LONG scBottom = std::clamp(
                    static_cast<LONG>(std::ceil(viewport_.y + viewport_.h)), scTop, static_cast<LONG>(swapH_));
                if (scRight > scLeft && scBottom > scTop) {
                    const D3D11_RECT scissor{scLeft, scTop, scRight, scBottom};
                    const float scaleX = viewport_.w / static_cast<float>(remoteW_);
                    const float scaleY = viewport_.h / static_cast<float>(remoteH_);
                    const DrawConstants ccb = makeQuadConstants(
                        viewport_.x + static_cast<float>(cur.x - cur.hotspotX) * scaleX,
                        viewport_.y + static_cast<float>(cur.y - cur.hotspotY) * scaleY,
                        std::max(1.0f, static_cast<float>(cur.width) * scaleX),
                        std::max(1.0f, static_cast<float>(cur.height) * scaleY),
                        swapW_, swapH_, cur.width, cur.height, 0.0f);
                    ctx_->UpdateSubresource(constantBuf_.Get(), 0, nullptr, &ccb, 0, 0);
                    ctx_->RSSetState(rasterScissor_.Get());
                    ctx_->RSSetScissorRects(1, &scissor);
                    ctx_->PSSetShader(psCursor_.Get(), nullptr, 0);
                    ctx_->PSSetShaderResources(0, 1, cursorSrv_.GetAddressOf());
                    ctx_->OMSetBlendState(blendAlpha_.Get(), nullptr, 0xFFFFFFFFu);
                    ctx_->Draw(4, 0);
                    ctx_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
                    ctx_->RSSetState(nullptr);
                }
            }
        }
    }

    const HRESULT hr = swapChain_->Present(1, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        initialize(hwnd_, swapW_, swapH_);
    }
}

void D3D11Renderer::renderGdiFallback(Framebuffer& fb, HWND hwnd, int topInsetPx)
{
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int cw = std::max(1, static_cast<int>(rc.right - rc.left));
    const int ch = std::max(1, static_cast<int>(rc.bottom - rc.top));

    HDC hdc = GetDC(hwnd);
    if (!hdc) return;

    HBRUSH bg = CreateSolidBrush(RGB(18, 21, 27));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    int rw = 0, rh = 0;
    if (fb.copyPrimaryBgra(rw, rh, gdiScratch_)) {
        remoteW_ = rw;
        remoteH_ = rh;
        updateViewport(cw, ch, topInsetPx, rw, rh);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = rw;
        bmi.bmiHeader.biHeight = -rh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        SetStretchBltMode(hdc, HALFTONE);
        StretchDIBits(
            hdc,
            static_cast<int>(viewport_.x), static_cast<int>(viewport_.y),
            static_cast<int>(viewport_.w), static_cast<int>(viewport_.h),
            0, 0, rw, rh, gdiScratch_.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
    }
    ReleaseDC(hwnd, hdc);
}

bool D3D11Renderer::screenToRemote(int clientX, int clientY, int& outRemoteX, int& outRemoteY) const noexcept
{
    if (remoteW_ <= 0 || remoteH_ <= 0 || viewport_.w <= 0.0f || viewport_.h <= 0.0f) return false;
    if (clientY < topInsetPx_) return false;
    const float relX = (static_cast<float>(clientX) - viewport_.x) / viewport_.w;
    const float relY = (static_cast<float>(clientY) - viewport_.y) / viewport_.h;
    outRemoteX = std::clamp(static_cast<int>(std::floor(relX * static_cast<float>(remoteW_))), 0, remoteW_ - 1);
    outRemoteY = std::clamp(static_cast<int>(std::floor(relY * static_cast<float>(remoteH_))), 0, remoteH_ - 1);
    return true;
}

} // namespace omg
