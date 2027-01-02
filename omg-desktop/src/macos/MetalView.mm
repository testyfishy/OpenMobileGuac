#import "macos/MetalView.h"

#include "core/Keysyms.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

struct DrawUniforms {
    float rectLeft;
    float rectTop;
    float rectWidth;
    float rectHeight;
    float texelSizeX;
    float texelSizeY;
    float sharpness;
    float pad;
};

static const char kMetalShaderSrc[] = R"(
#include <metal_stdlib>
using namespace metal;

struct DrawUniforms {
    float4 rect;       // (left, top, width, height) in NDC
    float2 texelSize;
    float  sharpness;
    float  pad;
};

struct VSOut {
    float4 pos [[position]];
    float2 uv;
};

vertex VSOut vsMain(uint vid [[vertex_id]], constant DrawUniforms& u [[buffer(0)]]) {
    float2 uv = float2(vid & 1, (vid >> 1) & 1);
    VSOut o;
    o.uv = uv;
    o.pos = float4(u.rect.x + uv.x * u.rect.z, u.rect.y - uv.y * u.rect.w, 0.0, 1.0);
    return o;
}

fragment float4 fsCas(
    VSOut in [[stage_in]],
    texture2d<float> tex [[texture(0)]],
    sampler smp [[sampler(0)]],
    constant DrawUniforms& u [[buffer(0)]])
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

DrawUniforms makeQuad(
    double px, double py, double pw, double ph,
    double surfW, double surfH,
    int texW, int texH,
    float sharpness) noexcept
{
    const double sw = std::max(1.0, surfW);
    const double sh = std::max(1.0, surfH);
    DrawUniforms u{};
    u.rectLeft = static_cast<float>((px / sw) * 2.0 - 1.0);
    u.rectTop = static_cast<float>(1.0 - (py / sh) * 2.0);
    u.rectWidth = static_cast<float>((pw / sw) * 2.0);
    u.rectHeight = static_cast<float>((ph / sh) * 2.0);
    u.texelSizeX = 1.0f / static_cast<float>(std::max(1, texW));
    u.texelSizeY = 1.0f / static_cast<float>(std::max(1, texH));
    u.sharpness = sharpness;
    return u;
}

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
    double _drawX, _drawY, _drawW, _drawH;
    uint32_t _buttonMask;
    NSEventModifierFlags _prevModifiers;
    NSCursor* _blankCursor;
    BOOL _lastHideLocalCursor;
    NSRect _lastHiddenCursorRect;
}

- (instancetype)initWithFrame:(NSRect)frameRect device:(id<MTLDevice>)device
{
    self = [super initWithFrame:frameRect device:device];
    if (self) {
        self.delegate = self;
        self.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        // Flagship OMG calibrated slate #12151B
        self.clearColor = MTLClearColorMake(0.071, 0.082, 0.106, 1.0);
        self.enableSetNeedsDisplay = YES;
        self.paused = YES;
        self.scaleFit = YES;
        self.casLevel = 1;
        self.swapCmdCtrl = YES;
        NSImage* blankImg = [[NSImage alloc] initWithSize:NSMakeSize(1.0, 1.0)];
        _blankCursor = [[NSCursor alloc] initWithImage:blankImg hotSpot:NSZeroPoint];
        _lastHideLocalCursor = NO;
        _lastHiddenCursorRect = NSZeroRect;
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
    _cursorW = 0;
    _cursorH = 0;
    _drawX = 0;
    _drawY = 0;
    _drawW = 0;
    _drawH = 0;
    _buttonMask = 0;
    _prevModifiers = 0;
    _lastHideLocalCursor = NO;
    _lastHiddenCursorRect = NSZeroRect;
    if (self.window) {
        [self.window invalidateCursorRectsForView:self];
    }
    self.needsDisplay = YES;
}

- (NSRect)remoteDesktopViewRect
{
    if (_drawW <= 0.0 || _drawH <= 0.0) return NSZeroRect;
    const double dw = std::max(1.0, static_cast<double>(self.drawableSize.width));
    const double dh = std::max(1.0, static_cast<double>(self.drawableSize.height));
    const double bw = static_cast<double>(self.bounds.size.width);
    const double bh = static_cast<double>(self.bounds.size.height);
    if (bw <= 0.0 || bh <= 0.0) return NSZeroRect;
    const double sx = bw / dw;
    const double sy = bh / dh;
    const double vx = _drawX * sx;
    const double vw = _drawW * sx;
    const double vh = _drawH * sy;
    const double vy = bh - (_drawY + _drawH) * sy;
    return NSIntersectionRect(self.bounds, NSMakeRect(vx, vy, vw, vh));
}

- (void)resetCursorRects
{
    [super resetCursorRects];
    if (_blankCursor && self.session && self.session->framebuffer().hasVisibleCursor()) {
        const NSRect deskRect = [self remoteDesktopViewRect];
        if (!NSIsEmptyRect(deskRect)) {
            [self addCursorRect:deskRect cursor:_blankCursor];
        }
    }
}

- (void)syncLocalCursorVisibility:(BOOL)hasRemoteCursor
{
    const NSRect deskRect = hasRemoteCursor ? [self remoteDesktopViewRect] : NSZeroRect;
    const BOOL shouldHide = hasRemoteCursor && !NSIsEmptyRect(deskRect);
    if (shouldHide != _lastHideLocalCursor || !NSEqualRects(deskRect, _lastHiddenCursorRect)) {
        _lastHideLocalCursor = shouldHide;
        _lastHiddenCursorRect = deskRect;
        if (self.window) {
            [self.window invalidateCursorRectsForView:self];
        }
    }
}

- (void)releaseAllInputs
{
    if (self.session) {
        if (_buttonMask != 0) {
            _buttonMask = 0;
            const auto cur = self.session->framebuffer().cursorSnapshot();
            self.session->sendPointer(cur.x, cur.y, 0);
        }
        self.session->sendKey(omg::keysym::ShiftL, false);
        self.session->sendKey(omg::keysym::ShiftR, false);
        self.session->sendKey(omg::keysym::AltL, false);
        self.session->sendKey(omg::keysym::AltR, false);
        self.session->sendKey(omg::keysym::ControlL, false);
        self.session->sendKey(omg::keysym::ControlR, false);
        self.session->sendKey(omg::keysym::SuperL, false);
        self.session->sendKey(omg::keysym::SuperR, false);
    }
    _prevModifiers = 0;
    _buttonMask = 0;
}

- (BOOL)acceptsFirstResponder { return YES; }

- (BOOL)resignFirstResponder
{
    [self releaseAllInputs];
    return [super resignFirstResponder];
}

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
    self.needsDisplay = YES;
    if (self.onResizeBackingSize && size.width >= 320 && size.height >= 240) {
        const double scale = self.window ? self.window.backingScaleFactor : 2.0;
        self.onResizeBackingSize(
            static_cast<int>(std::round(size.width)),
            static_cast<int>(std::round(size.height)),
            static_cast<int>(std::round(96.0 * scale)));
    }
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
            _drawW = std::max(1.0, std::floor(_remoteW * scale));
            _drawH = std::max(1.0, std::floor(_remoteH * scale));
            _drawX = std::floor((dw - _drawW) * 0.5);
            _drawY = std::floor((dh - _drawH) * 0.5);
        } else {
            _drawW = static_cast<double>(_remoteW);
            _drawH = static_cast<double>(_remoteH);
            _drawX = std::floor((dw - _drawW) * 0.5);
            _drawY = std::floor((dh - _drawH) * 0.5);
        }
    }

    id<MTLCommandBuffer> cmd = [_queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:view.currentRenderPassDescriptor];

    // Always use full non-negative viewport; position desktop & cursor via NDC rect uniforms
    MTLViewport fullVp{0.0, 0.0, dw, dh, 0.0, 1.0};
    [enc setViewport:fullVp];

    if (_remoteTex && _remoteW > 0 && _remoteH > 0) {
        const float sharp = (self.casLevel == 2) ? 0.90f : (self.casLevel == 1 ? 0.55f : 0.0f);
        DrawUniforms u = makeQuad(_drawX, _drawY, _drawW, _drawH, dw, dh, _remoteW, _remoteH, sharp);
        [enc setRenderPipelineState:_casPipeline];
        [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentTexture:_remoteTex atIndex:0];
        [enc setFragmentSamplerState:_sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

        BOOL renderedRemoteCursor = NO;
        if (self.session && _cursorPipeline) {
            const auto cur = self.session->framebuffer().cursorSnapshot();
            if (cur.visible && cur.width > 0 && cur.height > 0 && !cur.bgra.empty()) {
                renderedRemoteCursor = YES;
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
                    const NSUInteger maxW = static_cast<NSUInteger>(std::max(1.0, dw));
                    const NSUInteger maxH = static_cast<NSUInteger>(std::max(1.0, dh));
                    const NSUInteger scX = static_cast<NSUInteger>(std::clamp(std::floor(_drawX), 0.0, static_cast<double>(maxW)));
                    const NSUInteger scY = static_cast<NSUInteger>(std::clamp(std::floor(_drawY), 0.0, static_cast<double>(maxH)));
                    const NSUInteger scR = static_cast<NSUInteger>(
                        std::clamp(std::ceil(_drawX + _drawW), static_cast<double>(scX), static_cast<double>(maxW)));
                    const NSUInteger scB = static_cast<NSUInteger>(
                        std::clamp(std::ceil(_drawY + _drawH), static_cast<double>(scY), static_cast<double>(maxH)));
                    if (scR > scX && scB > scY) {
                        MTLScissorRect sc{scX, scY, scR - scX, scB - scY};
                        const double sx = _drawW / _remoteW;
                        const double sy = _drawH / _remoteH;
                        DrawUniforms cu = makeQuad(
                            _drawX + (cur.x - cur.hotspotX) * sx,
                            _drawY + (cur.y - cur.hotspotY) * sy,
                            std::max(1.0, cur.width * sx),
                            std::max(1.0, cur.height * sy),
                            dw, dh, cur.width, cur.height, 0.0f);
                        [enc setScissorRect:sc];
                        [enc setRenderPipelineState:_cursorPipeline];
                        [enc setVertexBytes:&cu length:sizeof(cu) atIndex:0];
                        [enc setFragmentTexture:_cursorTex atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    }
                }
            }
        }
        [self syncLocalCursorVisibility:renderedRemoteCursor];
    }

    [enc endEncoding];
    [cmd presentDrawable:view.currentDrawable];
    [cmd commit];
}

- (BOOL)eventToRemote:(NSEvent*)event outX:(int*)outX outY:(int*)outY
{
    if (_remoteW <= 0 || _remoteH <= 0 || _drawW <= 0.0 || _drawH <= 0.0) return NO;
    const NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    const double bw = std::max(1.0, static_cast<double>(self.bounds.size.width));
    const double bh = std::max(1.0, static_cast<double>(self.bounds.size.height));
    const double sx = static_cast<double>(self.drawableSize.width) / bw;
    const double sy = static_cast<double>(self.drawableSize.height) / bh;
    const double px = pt.x * sx;
    const double py = (bh - pt.y) * sy;
    const double rx = (px - _drawX) / _drawW;
    const double ry = (py - _drawY) / _drawH;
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
- (void)otherMouseDown:(NSEvent*)e
{
    if (e.buttonNumber != 2) return; // Gate strictly on Middle button (ignore Back/Forward)
    _buttonMask |= 2u;
    [self sendPointerForEvent:e];
}
- (void)otherMouseUp:(NSEvent*)e
{
    if (e.buttonNumber != 2) return;
    _buttonMask &= ~2u;
    [self sendPointerForEvent:e];
}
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
    // Use charactersIgnoringModifiers for letters with Shift/CapsLock handling,
    // and full UTF-32 extraction for non-BMP Unicode characters.
    NSString* chars = e.charactersIgnoringModifiers;
    if (chars && chars.length > 0) {
        uint32_t rawCp = 0;
        NSData* utf32 = [chars dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
        if (utf32 && utf32.length >= 4) {
            std::memcpy(&rawCp, utf32.bytes, 4);
        }
        const bool shift = (e.modifierFlags & NSEventModifierFlagShift) != 0;
        const bool caps = (e.modifierFlags & NSEventModifierFlagCapsLock) != 0;
        if (rawCp >= 'a' && rawCp <= 'z') {
            cp = (shift ^ caps) ? (rawCp - 'a' + 'A') : rawCp;
        } else if (rawCp >= 'A' && rawCp <= 'Z') {
            cp = (shift ^ caps) ? rawCp : (rawCp - 'A' + 'a');
        } else {
            // For shifted symbols (!@#), prefer e.characters when Ctrl/Cmd isn't held
            NSString* liveChars = e.characters;
            if ((e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) == 0
                && liveChars && liveChars.length > 0) {
                NSData* l32 = [liveChars dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
                if (l32 && l32.length >= 4) {
                    std::memcpy(&cp, l32.bytes, 4);
                }
            }
            if (cp == 0) cp = rawCp;
        }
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

    if (diff & NSEventModifierFlagCapsLock) {
        self.session->sendKey(omg::keysym::CapsLock, true);
        self.session->sendKey(omg::keysym::CapsLock, false);
    }

    auto syncKey = [&](NSEventModifierFlags flag, uint16_t rightCode, uint32_t leftSym, uint32_t rightSym) {
        if (diff & flag) {
            const uint32_t sym = (e.keyCode == rightCode) ? rightSym : leftSym;
            self.session->sendKey(sym, (cur & flag) != 0);
        }
    };
    syncKey(NSEventModifierFlagShift, 0x3C, omg::keysym::ShiftL, omg::keysym::ShiftR);
    syncKey(NSEventModifierFlagOption, 0x3D, omg::keysym::AltL, omg::keysym::AltR);
    if (self.swapCmdCtrl) {
        syncKey(NSEventModifierFlagCommand, 0x36, omg::keysym::ControlL, omg::keysym::ControlR);
        syncKey(NSEventModifierFlagControl, 0x3E, omg::keysym::SuperL, omg::keysym::SuperR);
    } else {
        syncKey(NSEventModifierFlagCommand, 0x36, omg::keysym::SuperL, omg::keysym::SuperR);
        syncKey(NSEventModifierFlagControl, 0x3E, omg::keysym::ControlL, omg::keysym::ControlR);
    }
}

@end
