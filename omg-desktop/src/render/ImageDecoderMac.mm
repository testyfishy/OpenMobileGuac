#include "render/Framebuffer.h"

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

namespace omg {

bool decodeEncodedImage(const uint8_t* bytes, size_t len, DecodedImage& out)
{
    if (!bytes || len == 0 || len > 64u * 1024u * 1024u) {
        return false;
    }

    CFDataRef data = CFDataCreateWithBytesNoCopy(
        kCFAllocatorDefault, bytes, static_cast<CFIndex>(len), kCFAllocatorNull);
    if (!data) return false;

    CGImageSourceRef src = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    if (!src) return false;

    CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
    CFRelease(src);
    if (!image) return false;

    const size_t w = CGImageGetWidth(image);
    const size_t h = CGImageGetHeight(image);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) {
        CGImageRelease(image);
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.bgra.assign(w * h * 4u, 0);

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    const CGBitmapInfo info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little)
        | static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
    CGContextRef ctx = CGBitmapContextCreate(
        out.bgra.data(), w, h, 8, w * 4u, cs, info);
    CGColorSpaceRelease(cs);

    if (!ctx) {
        CGImageRelease(image);
        out.width = 0;
        out.height = 0;
        out.bgra.clear();
        return false;
    }

    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)), image);
    CGContextRelease(ctx);
    CGImageRelease(image);
    return true;
}

} // namespace omg
