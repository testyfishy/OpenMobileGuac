#import "macos/MetalView.h"

#include "core/Keysyms.h"

#include <algorithm>
#include <cmath>

namespace {

struct CasUniforms {
    float texelSizeX;
    float texelSizeY;
    float sharpness;
    float pad;
};

static const char kMetalShaderSrc[] = R"(
#include <metal_stdlib>
using namespace metal;

struct VSOut {
    float4 pos [[position]];
    float2 uv;
};

vertex VSOut vsMain(uint vid [[vertex_id]]) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

struct CasUniforms {
    float2 texelSize;
    float  sharpness;
    float  pad;
};

fragment float4 fsCas(
    VSOut in [[stage_in]],
    texture2d<float> tex [[texture(0)]],
    sampler smp [[sampler(0)]],
    constant CasUniforms& u [[buffer(0)]])
{
    float3 e = tex.sample(smp, in.uv).rgb;
    if (u.sharpness <= 0.001) {
        return float4(e, 1.0);
    }
    float3 b = tex.sample(smp, in.uv + float2(0.0, -u.texelSize.y)).rgb;
    float3 d = tex.sample(smp, in.uv + float2(-u.texelSize.x, 0.0)).rgb;
    float3 f = tex.sample(smp, in.uv + float2(u.texelSize.x, 0.0)).rgb;
    float3 h = tex.sample(smp, in.uv + float2(0.0, u.texelSize.y)).rgb;

    float3 mn = min(min(min(b, d), min(f, h)), e);
    float3 mx = max(max(max(b, d), max(f, h)), e);

    float3 amp = saturate(min(mn, 1.0 - mx) / max(mx, float3(1e-5)));
    amp = sqrt(amp);

    float peak = -1.0 / mix(8.0, 5.0, saturate(u.sharpness));
    float3 w = amp * peak;
    float3 outColor = saturate(((b + d + f + h) * w + e) / (1.0 + 4.0 * w));
    return float4(outColor, 1.0);
}

fragment float4 fsCursor(
    VSOut in [[stage_in]],
    texture2d<float> tex [[texture(0)]],
    sampler smp [[sampler(0)]])
{
    return tex.sample(smp, in.uv);
}
)";

} // namespace

@implementation OmgMetalView {
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _casPipeline;
    id<MTLRenderPipelineState> _cursorPipeline;
    id<MTLSamplerState> _sampler;
    id<MTLTexture> _remoteTex;
    id<MTLTexture> _cursorTex;
    int _remoteW;
    int _remoteH;
    int _cursorW;
    int _cursorH;
    uint64_t _fbRevision;
    uint64_t _cursorRevision;
    MTLViewport _vp;
    uint32_t _buttonMask;
    NSEventModifierFlags _prevModifiers;
}

- (instancetype)initWithFrame:(NSRect)frameRect device:(id<MTLDevice>)device
{
    self = [super initWithFrame:frameRect device:device];
    if (self) {
        self.delegate = self;
        self.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        self.clearColor = MTLClearColorMake(0.043, 0.055, 0.075, 1.0);
        self.enableSetNeedsDisplay = YES;
        self.paused = YES;
        self.scaleFit = YES;
        self.casLevel = 1;
        self.swapCmdCtrl = YES;
        [self setupMetal];

        NSTrackingArea* area = [[NSTrackingArea alloc]
            initWithRect:NSZeroRect
                 options:(NSTrackingActiveInKeyWindow | NSTrackingMouseMoved | NSTrackingInVisibleRect)
                   owner:self
                userInfo:nil];
        [self addTrackingArea:area];
    }
    return self;
}

- (void)setupMetal
{
    if (!self.device) return;
    _queue = [self.device newCommandQueue];

    NSError* err = nil;
    NSString* shaderSource = [NSString stringWithUTF8String:kMetalShaderSrc];
    id<MTLLibrary> lib = [self.device newLibraryWithSource:shaderSource options:nil error:&err];
    if (!lib) return;

    id<MTLFunction> vs = [lib newFunctionWithName:@"vsMain"];
    id<MTLFunction> fsCas = [lib newFunctionWithName:@"fsCas"];
    id<MTLFunction> fsCur = [lib newFunctionWithName:@"fsCursor"];

    MTLRenderPipelineDescriptor* p = [[MTLRenderPipelineDescriptor alloc] init];
    p.vertexFunction = vs;
    p.fragmentFunction = fsCas;
    p.colorAttachments[0].pixelFormat = self.colorPixelFormat;
    _casPipeline = [self.device newRenderPipelineStateWithDescriptor:p error:&err];

    MTLRenderPipelineDescriptor* cp = [[MTLRenderPipelineDescriptor alloc] init];
    cp.vertexFunction = vs;
    cp.fragmentFunction = fsCur;
    cp.colorAttachments[0].pixelFormat = self.colorPixelFormat;
    cp.colorAttachments[0].blendingEnabled = YES;
    cp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    cp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    cp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    cp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    _cursorPipeline = [self.device newRenderPipelineStateWithDescriptor:cp error:&err];

    MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    _sampler = [self.device newSamplerStateWithDescriptor:sd];
}

- (void)resetSessionState
{
    _fbRevision = 0;
    _cursorRevision = 0;
    _remoteTex = nil;
    _cursorTex = nil;
    _remoteW = 0;
    _remoteH = 0;
    _buttonMask = 0;
    self.needsDisplay = YES;
}

- (BOOL)acceptsFirstResponder { return YES; }

- (void)ensureRemoteTextureW:(int)w H:(int)h
{
    if (_remoteTex && _remoteW == w && _remoteH == h) return;
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:static_cast<NSUInteger>(w)
                                    height:static_cast<NSUInteger>(h)
                                 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    _remoteTex = [self.device newTextureWithDescriptor:td];
    _remoteW = w;
    _remoteH = h;
    _fbRevision = 0;
}

- (void)ensureCursorTextureW:(int)w H:(int)h
{
    if (_cursorTex && _cursorW == w && _cursorH == h) return;
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:static_cast<NSUInteger>(w)
                                    height:static_cast<NSUInteger>(h)
                                 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    _cursorTex = [self.device newTextureWithDescriptor:td];
    _cursorW = w;
    _cursorH = h;
}

- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size
{
    (void)view;
    (void)size;
    self.needsDisplay = YES;
}

- (void)drawInMTKView:(MTKView*)view
{
    if (!_queue || !_casPipeline || !view.currentRenderPassDescriptor || !view.currentDrawable) return;

    if (self.session) {
        self.session->framebuffer().consumeForUpload(
            _fbRevision,
            [&](int w, int h, int stride, const uint8_t* bgra, const omg::DirtyRect& dirty, bool full) {
                [self ensureRemoteTextureW:w H:h];
                if (!_remoteTex) return;
                if (full || dirty.empty() || (dirty.w == w && dirty.h == h)) {
                    [_remoteTex replaceRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h))
                                  mipmapLevel:0
                                    withBytes:bgra
                                  bytesPerRow:static_cast<NSUInteger>(stride)];
                } else {
                    const uint8_t* sub = bgra
                        + static_cast<size_t>(dirty.y) * static_cast<size_t>(stride)
                        + static_cast<size_t>(dirty.x) * 4u;
                    [_remoteTex replaceRegion:MTLRegionMake2D(
                                                  static_cast<NSUInteger>(dirty.x),
                                                  static_cast<NSUInteger>(dirty.y),
                                                  static_cast<NSUInteger>(dirty.w),
                                                  static_cast<NSUInteger>(dirty.h))
                                  mipmapLevel:0
                                    withBytes:sub
                                  bytesPerRow:static_cast<NSUInteger>(stride)];
                }
            });
    }

    const double dw = std::max(1.0, static_cast<double>(view.drawableSize.width));
    const double dh = std::max(1.0, static_cast<double>(view.drawableSize.height));

    if (_remoteW > 0 && _remoteH > 0) {
        if (self.scaleFit) {
            const double scale = std::min(dw / _remoteW, dh / _remoteH);
            const double vw = std::floor(_remoteW * scale);
            const double vh = std::floor(_remoteH * scale);
            _vp = {std::floor((dw - vw) * 0.5), std::floor((dh - vh) * 0.5), std::max(1.0, vw), std::max(1.0, vh), 0.0, 1.0};
        } else {
            const double vw = static_cast<double>(_remoteW);
            const double vh = static_cast<double>(_remoteH);
            _vp = {std::floor((dw - vw) * 0.5), std::floor((dh - vh) * 0.5), vw, vh, 0.0, 1.0};
        }
    }

    id<MTLCommandBuffer> cmd = [_queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:view.currentRenderPassDescriptor];

    if (_remoteTex && _remoteW > 0 && _remoteH > 0) {
        [enc setViewport:_vp];
        [enc setRenderPipelineState:_casPipeline];
        [enc setFragmentTexture:_remoteTex atIndex:0];
        [enc setFragmentSamplerState:_sampler atIndex:0];

        CasUniforms u{};
        u.texelSizeX = 1.0f / static_cast<float>(_remoteW);
        u.texelSizeY = 1.0f / static_cast<float>(_remoteH);
        u.sharpness = (self.casLevel == 2) ? 0.90f : (self.casLevel == 1 ? 0.55f : 0.0f);
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        if (self.session && _cursorPipeline) {
            const auto cur = self.session->framebuffer().cursorSnapshot();
            if (cur.visible && cur.width > 0 && cur.height > 0 && !cur.bgra.empty()) {
                if (cur.revision != _cursorRevision) {
                    [self ensureCursorTextureW:cur.width H:cur.height];
                    if (_cursorTex) {
                        [_cursorTex replaceRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(cur.width), static_cast<NSUInteger>(cur.height))
                                      mipmapLevel:0
                                        withBytes:cur.bgra.data()
                                      bytesPerRow:static_cast<NSUInteger>(cur.width * 4)];
                        _cursorRevision = cur.revision;
                    }
                }
                if (_cursorTex) {
                    const double sx = _vp.width / _remoteW;
                    const double sy = _vp.height / _remoteH;
                    MTLViewport cvp{
                        _vp.originX + (cur.x - cur.hotspotX) * sx,
                        _vp.originY + (cur.y - cur.hotspotY) * sy,
                        std::max(1.0, cur.width * sx),
                        std::max(1.0, cur.height * sy),
                        0.0, 1.0};
                    [enc setViewport:cvp];
                    [enc setRenderPipelineState:_cursorPipeline];
                    [enc setFragmentTexture:_cursorTex atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
            }
        }
    }

    [enc endEncoding];
    [cmd presentDrawable:view.currentDrawable];
    [cmd commit];
}

- (BOOL)eventToRemote:(NSEvent*)event outX:(int*)outX outY:(int*)outY
{
    if (_remoteW <= 0 || _remoteH <= 0 || _vp.width <= 0.0 || _vp.height <= 0.0) return NO;
    const NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    const CGFloat backingScale = self.window ? self.window.backingScaleFactor : 2.0;
    const double px = pt.x * backingScale;
    // AppKit Y=0 is bottom; Metal Y=0 is top
    const double py = (self.bounds.size.height - pt.y) * backingScale;
    const double rx = (px - _vp.originX) / _vp.width;
    const double ry = (py - _vp.originY) / _vp.height;
    *outX = std::clamp(static_cast<int>(std::floor(rx * _remoteW)), 0, _remoteW - 1);
    *outY = std::clamp(static_cast<int>(std::floor(ry * _remoteH)), 0, _remoteH - 1);
    return YES;
}

- (void)sendPointerForEvent:(NSEvent*)event
{
    if (!self.session) return;
    int rx = 0, ry = 0;
    if ([self eventToRemote:event outX:&rx outY:&ry]) {
        self.session->sendPointer(rx, ry, _buttonMask);
        self.needsDisplay = YES;
    }
}

- (void)mouseMoved:(NSEvent*)e { [self sendPointerForEvent:e]; }
- (void)mouseDragged:(NSEvent*)e { [self sendPointerForEvent:e]; }
- (void)rightMouseDragged:(NSEvent*)e { [self sendPointerForEvent:e]; }
- (void)otherMouseDragged:(NSEvent*)e { [self sendPointerForEvent:e]; }

- (void)mouseDown:(NSEvent*)e
{
    [self.window makeFirstResponder:self];
    _buttonMask |= 1u;
    [self sendPointerForEvent:e];
}
- (void)mouseUp:(NSEvent*)e { _buttonMask &= ~1u; [self sendPointerForEvent:e]; }
- (void)otherMouseDown:(NSEvent*)e { _buttonMask |= 2u; [self sendPointerForEvent:e]; }
- (void)otherMouseUp:(NSEvent*)e { _buttonMask &= ~2u; [self sendPointerForEvent:e]; }
- (void)rightMouseDown:(NSEvent*)e { _buttonMask |= 4u; [self sendPointerForEvent:e]; }
- (void)rightMouseUp:(NSEvent*)e { _buttonMask &= ~4u; [self sendPointerForEvent:e]; }

- (void)scrollWheel:(NSEvent*)e
{
    if (!self.session) return;
    int rx = 0, ry = 0;
    if (![self eventToRemote:e outX:&rx outY:&ry]) return;
    if (std::abs(e.scrollingDeltaY) > 0.1) {
        const uint32_t bit = (e.scrollingDeltaY > 0.0) ? 8u : 16u;
        self.session->sendPointer(rx, ry, _buttonMask | bit);
        self.session->sendPointer(rx, ry, _buttonMask);
    }
    if (std::abs(e.scrollingDeltaX) > 0.1) {
        const uint32_t bit = (e.scrollingDeltaX > 0.0) ? 32u : 64u;
        self.session->sendPointer(rx, ry, _buttonMask | bit);
        self.session->sendPointer(rx, ry, _buttonMask);
    }
}

- (void)dispatchKeyEvent:(NSEvent*)e pressed:(BOOL)pressed
{
    if (!self.session) return;
    uint32_t cp = 0;
    NSString* chars = e.charactersIgnoringModifiers;
    if (chars && chars.length > 0) {
        unichar ch = [chars characterAtIndex:0];
        if ((e.modifierFlags & NSEventModifierFlagShift) == 0 && ch >= 'A' && ch <= 'Z') {
            ch = static_cast<unichar>(ch - 'A' + 'a');
        }
        cp = static_cast<uint32_t>(ch);
    }
    const uint32_t sym = omg::macKeyCodeToKeysym(e.keyCode, cp, self.swapCmdCtrl);
    if (sym != 0) {
        self.session->sendKey(sym, pressed);
    }
}

- (void)keyDown:(NSEvent*)e { [self dispatchKeyEvent:e pressed:YES]; }
- (void)keyUp:(NSEvent*)e { [self dispatchKeyEvent:e pressed:NO]; }

- (void)flagsChanged:(NSEvent*)e
{
    if (!self.session) return;
    const NSEventModifierFlags cur = e.modifierFlags;
    const NSEventModifierFlags diff = cur ^ _prevModifiers;
    _prevModifiers = cur;

    auto syncMod = [&](NSEventModifierFlags flag, uint32_t sym) {
        if (diff & flag) {
            self.session->sendKey(sym, (cur & flag) != 0);
        }
    };
    syncMod(NSEventModifierFlagShift, omg::keysym::ShiftL);
    syncMod(NSEventModifierFlagOption, omg::keysym::AltL);
    syncMod(NSEventModifierFlagCommand, self.swapCmdCtrl ? omg::keysym::ControlL : omg::keysym::SuperL);
    syncMod(NSEventModifierFlagControl, self.swapCmdCtrl ? omg::keysym::SuperL : omg::keysym::ControlL);
}

@end
