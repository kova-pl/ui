#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"
#if KOVA_UI_HAS_WEBP
#include <webp/decode.h>
#include <webp/encode.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#else
#include <png.h>
#endif
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {
constexpr uint32_t kMaxImageDim = 16384u;
constexpr uint64_t kMaxImagePixels = 64ull * 1024ull * 1024ull;
constexpr uint64_t kMaxImageBytes = kMaxImagePixels * 4ull;

bool checked_rgba_bytes(uint64_t w, uint64_t h, size_t* out_bytes, uint32_t* out_stride) {
    if (w == 0 || h == 0 || w > kMaxImageDim || h > kMaxImageDim) return false;
    const uint64_t pixels = w * h;
    if (pixels > kMaxImagePixels) return false;
    const uint64_t bytes = pixels * 4ull, stride = w * 4ull;
    if (bytes > kMaxImageBytes || bytes > SIZE_MAX || bytes > UINT32_MAX ||
        stride > static_cast<uint64_t>(INT_MAX) || stride > UINT32_MAX) return false;
    if (out_bytes) *out_bytes = static_cast<size_t>(bytes);
    if (out_stride) *out_stride = static_cast<uint32_t>(stride);
    return true;
}
} // namespace

extern "C" {

uint8_t* kova_pal_decode_image_rgba(const uint8_t* enc, size_t len, uint32_t* out_w, uint32_t* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!enc || len < 8 || !out_w || !out_h) return nullptr;
    if (len >= 12 && std::memcmp(enc, "RIFF", 4) == 0 && std::memcmp(enc + 8, "WEBP", 4) == 0) {
#if KOVA_UI_HAS_WEBP
        int w = 0, h = 0; size_t nb = 0; uint32_t stride = 0;
        if (!WebPGetInfo(enc, len, &w, &h) || w <= 0 || h <= 0 ||
            !checked_rgba_bytes(static_cast<uint64_t>(w), static_cast<uint64_t>(h), &nb, &stride)) return nullptr;
        auto* out = static_cast<uint8_t*>(std::malloc(nb));
        if (!out) return nullptr;
        if (!WebPDecodeRGBAInto(enc, len, out, nb, static_cast<int>(stride))) { std::free(out); return nullptr; }
        *out_w = static_cast<uint32_t>(w); *out_h = static_cast<uint32_t>(h);
        return out;
#else
        return nullptr;
#endif
    }
    const uint8_t png_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(enc, png_sig, 8) != 0) return nullptr;
#if defined(_WIN32)
    if (len > UINT32_MAX) return nullptr;
    // An existing STA is usable. Only balance successful calls (including S_FALSE).
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE) return nullptr;
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory; ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder; ComPtr<IWICBitmapFrameDecode> frame; ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0; size_t nb = 0; uint32_t stride = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(enc), static_cast<DWORD>(len))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) ||
        !checked_rgba_bytes(w, h, &nb, &stride) || FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return nullptr;
    auto* out = static_cast<uint8_t*>(std::malloc(nb));
    if (!out) return nullptr;
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(nb), out))) { std::free(out); return nullptr; }
#else
    // CG and Cairo surfaces premultiply into eight bits, losing low-alpha RGB.
    png_image image{}; image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, enc, len)) { png_image_free(&image); return nullptr; }
    image.format = PNG_FORMAT_RGBA;
    const uint32_t w = image.width, h = image.height; size_t nb = 0;
    auto* out = checked_rgba_bytes(w, h, &nb, nullptr) ? static_cast<uint8_t*>(std::malloc(nb)) : nullptr;
    if (!out || !png_image_finish_read(&image, nullptr, out, 0, nullptr)) { png_image_free(&image); std::free(out); return nullptr; }
    png_image_free(&image);
#endif
    *out_w = w; *out_h = h;
    return out;
}

uint8_t* kova_pal_encode_webp_rgba(const uint8_t* rgba, uint32_t width, uint32_t height, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!rgba || width == 0 || height == 0 || !out_len) return nullptr;
#if KOVA_UI_HAS_WEBP
    uint32_t stride = 0;
    if (width > static_cast<uint32_t>(WEBP_MAX_DIMENSION) || height > static_cast<uint32_t>(WEBP_MAX_DIMENSION) ||
        width > static_cast<uint32_t>(INT_MAX) / 4u || !checked_rgba_bytes(width, height, nullptr, &stride)) return nullptr;
    uint8_t* encoded = nullptr;
    const size_t n = WebPEncodeLosslessRGBA(rgba, static_cast<int>(width), static_cast<int>(height), static_cast<int>(stride), &encoded);
    if (!encoded || n == 0) { if (encoded) WebPFree(encoded); return nullptr; }
    auto* out = static_cast<uint8_t*>(std::malloc(n));
    if (!out) { WebPFree(encoded); return nullptr; }
    std::memcpy(out, encoded, n); WebPFree(encoded); *out_len = n; return out;
#else
    return nullptr;
#endif
}

} // extern "C"
