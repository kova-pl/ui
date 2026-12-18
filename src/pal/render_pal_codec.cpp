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
#include <cstdlib>
#include <cstring>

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
#if defined(_WIN32)
    if (len > UINT32_MAX) return nullptr;
    // An existing STA is usable. Only balance successful calls (including S_FALSE).
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE) return nullptr;

    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(enc), static_cast<DWORD>(len))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(frame->GetSize(&w, &h)) || !w || !h || w > UINT32_MAX / 4 / h ||
        FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return nullptr;
    auto* out = static_cast<uint8_t*>(std::malloc(w * h * 4u));
    if (!out) return nullptr;
    if (FAILED(converter->CopyPixels(nullptr, w * 4u, w * h * 4u, out))) {
        std::free(out);
        return nullptr;
    }
#else
    // CG and Cairo surfaces premultiply into eight bits, losing low-alpha RGB.
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, enc, len)) {
        png_image_free(&image);
        return nullptr;
    }
    image.format = PNG_FORMAT_RGBA;
    const uint32_t w = image.width, h = image.height;
    auto* out = w && h && w <= INT32_MAX / 4 && w <= SIZE_MAX / 4 / h
        ? static_cast<uint8_t*>(std::malloc(size_t(w) * h * 4)) : nullptr;
    if (!out || !png_image_finish_read(&image, nullptr, out, 0, nullptr)) {
        png_image_free(&image);
        std::free(out);
        return nullptr;
    }
    png_image_free(&image);
#endif
    *out_w = w;
    *out_h = h;
    return out;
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
