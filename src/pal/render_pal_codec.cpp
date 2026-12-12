#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"
#if KOVA_UI_HAS_WEBP
#include <webp/decode.h>
#include <webp/encode.h>
#endif
#if defined(__APPLE__)
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#elif !defined(_WIN32)
#include <cairo/cairo.h>
#endif
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {

uint8_t* kova_pal_decode_image_rgba(const uint8_t* enc, size_t len, uint32_t* out_w, uint32_t* out_h) {
    if (!enc || len < 8 || !out_w || !out_h) return nullptr;
    *out_w = 0; *out_h = 0;
    if (len >= 12 && std::memcmp(enc, "RIFF", 4) == 0 && std::memcmp(enc + 8, "WEBP", 4) == 0) {
#if KOVA_UI_HAS_WEBP
        int w = 0, h = 0;
        uint8_t* decoded = WebPDecodeRGBA(enc, len, &w, &h);
        if (!decoded || w <= 0 || h <= 0) { if (decoded) WebPFree(decoded); return nullptr; }
        const size_t nb = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        auto* out = static_cast<uint8_t*>(std::malloc(nb));
        if (!out) { WebPFree(decoded); return nullptr; }
        std::memcpy(out, decoded, nb);
        WebPFree(decoded);
        *out_w = static_cast<uint32_t>(w); *out_h = static_cast<uint32_t>(h);
        return out;
#else
        return nullptr;
#endif
    }
    const uint8_t png_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(enc, png_sig, 8) != 0) return nullptr;
#if defined(__APPLE__)
    CFDataRef cf = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, enc, static_cast<CFIndex>(len), kCFAllocatorNull);
    CGImageSourceRef src_ref = cf ? CGImageSourceCreateWithData(cf, nullptr) : nullptr;
    CGImageRef img = src_ref ? CGImageSourceCreateImageAtIndex(src_ref, 0, nullptr) : nullptr;
    if (src_ref) CFRelease(src_ref); if (cf) CFRelease(cf); if (!img) return nullptr;
    const size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    auto* out = (w && h) ? static_cast<uint8_t*>(std::malloc(w * h * 4u)) : nullptr;
    if (out) { CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w * 4u, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img); CGContextRelease(ctx); CGColorSpaceRelease(cs);
        *out_w = uint32_t(w); *out_h = uint32_t(h); } CGImageRelease(img); return out;
#elif !defined(_WIN32)
    struct Reader { const uint8_t* p; size_t rem; };
    Reader r{enc, len};
    auto read_cb = [](void* closure, unsigned char* dst, unsigned int n) -> cairo_status_t {
        auto* rd = static_cast<Reader*>(closure);
        if (n > rd->rem) return CAIRO_STATUS_READ_ERROR;
        std::memcpy(dst, rd->p, n); rd->p += n; rd->rem -= n;
        return CAIRO_STATUS_SUCCESS;
    };
    cairo_surface_t* surf = cairo_image_surface_create_from_png_stream(read_cb, &r);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        return nullptr;
    }
    const int w = cairo_image_surface_get_width(surf), h = cairo_image_surface_get_height(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    const uint8_t* src = cairo_image_surface_get_data(surf);
    if (w <= 0 || h <= 0 || !src) { cairo_surface_destroy(surf); return nullptr; }
    auto* out = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(w) * h * 4u));
    if (!out) { cairo_surface_destroy(surf); return nullptr; }
    for (int y = 0; y < h; ++y) {
        const auto* row = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * stride);
        for (int x = 0; x < w; ++x) {
            const uint32_t px = row[x], a = px >> 24;
            uint8_t* d = out + (static_cast<size_t>(y) * w + x) * 4u;
            if (a == 0) { d[0] = d[1] = d[2] = d[3] = 0; }
            else if (a == 255) { d[0] = (px >> 16) & 0xff; d[1] = (px >> 8) & 0xff; d[2] = px & 0xff; d[3] = 255; }
            else {
                d[0] = static_cast<uint8_t>(std::min(255u, (((px >> 16) & 0xffu) * 255u + a / 2u) / a));
                d[1] = static_cast<uint8_t>(std::min(255u, (((px >> 8) & 0xffu) * 255u + a / 2u) / a));
                d[2] = static_cast<uint8_t>(std::min(255u, ((px & 0xffu) * 255u + a / 2u) / a));
                d[3] = static_cast<uint8_t>(a);
            }
        }
    }
    cairo_surface_destroy(surf);
    *out_w = static_cast<uint32_t>(w); *out_h = static_cast<uint32_t>(h);
    return out;
#else
    return nullptr;
#endif
}

uint8_t* kova_pal_encode_webp_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len) {
    if (!rgba || width == 0 || height == 0 || !out_len) return nullptr;
    *out_len = 0;
#if KOVA_UI_HAS_WEBP
    uint8_t* encoded = nullptr;
    const size_t n = WebPEncodeLosslessRGBA(rgba, static_cast<int>(width), static_cast<int>(height),
                                            static_cast<int>(width * 4u), &encoded);
    if (!encoded || n == 0) { if (encoded) WebPFree(encoded); return nullptr; }
    auto* out = static_cast<uint8_t*>(std::malloc(n));
    if (!out) { WebPFree(encoded); return nullptr; }
    std::memcpy(out, encoded, n);
    WebPFree(encoded);
    *out_len = n;
    return out;
#else
    return nullptr;
#endif
}

} // extern "C"
