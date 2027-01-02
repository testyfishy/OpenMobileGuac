#pragma once

#include "render/Framebuffer.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

namespace omg {

struct ViewportRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

class D3D11Renderer {
public:
    D3D11Renderer() = default;
    ~D3D11Renderer();

    bool initialize(HWND hwnd, int width, int height);
    void shutdown();
    void resetSessionState() noexcept;
    void resizeSwapChain(int width, int height);

    void setScaleFit(bool fit) noexcept { scaleFit_ = fit; }
    void setCasLevel(int level) noexcept { casLevel_ = level; } // 0=Off, 1=Crisp, 2=Max

    // Renders the latest framebuffer + optional cursor overlay. Falls back to GDI if D3D11 is unavailable.
    void render(Framebuffer& fb, HWND hwnd, int topInsetPx);

    // Maps a client-area pixel coordinate inside the HWND to remote framebuffer coordinates.
    bool screenToRemote(int clientX, int clientY, int& outRemoteX, int& outRemoteY) const noexcept;
    ViewportRect currentViewport() const noexcept { return viewport_; }
    bool isHardwareAccelerated() const noexcept { return d3dReady_; }

private:
    bool createShaders();
    bool ensureRemoteTexture(int w, int h);
    bool ensureCursorTexture(int w, int h);
    void updateViewport(int surfaceW, int surfaceH, int topInsetPx, int remoteW, int remoteH);
    void renderGdiFallback(Framebuffer& fb, HWND hwnd, int topInsetPx);

    HWND hwnd_ = nullptr;
    int swapW_ = 0;
    int swapH_ = 0;
    int remoteW_ = 0;
    int remoteH_ = 0;
    int topInsetPx_ = 0;
    bool scaleFit_ = true;
    int casLevel_ = 1;
    bool d3dReady_ = false;
    uint64_t uploadedFbRevision_ = 0;
    uint64_t uploadedCursorRevision_ = 0;
    int cursorTexW_ = 0;
    int cursorTexH_ = 0;
    ViewportRect viewport_{};

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psCas_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psCursor_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> samplerLinear_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendAlpha_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterScissor_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuf_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> remoteTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> remoteSrv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursorTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursorSrv_;

    std::vector<uint8_t> gdiScratch_;
};

} // namespace omg
