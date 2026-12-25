#include "kova/pal/kova_render_pal.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "kova/pal/detail/render_tape.hpp"
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Matrix = D2D1::Matrix3x2F;
struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
using namespace kova::pal::tape;
bool read_string(Reader& r, uint32_t n, std::wstring& out) {
    auto bytes = r.take(n); if (!bytes || n > INT_MAX) return false;
    if (!n) return true;
    out.resize(n);
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(bytes), int(n), out.data(), int(n));
    if (!written) return false;
    out.resize(written); return true;
}
bool outline(ID2D1Factory* factory, Reader bytes, ID2D1PathGeometry** result) {
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(result)) || FAILED((*result)->Open(&sink))) return false;
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    bool active = false;
    while (bytes.left) {
        unsigned verb = *bytes.take(1);
        if (verb > 3 || (verb && !active)) return false;
        float v[6]{}; unsigned count = verb == 3 ? 0 : verb == 2 ? 6 : 2;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t bits; if (!bytes.word(bits) || !std::isfinite(v[i] = std::bit_cast<float>(bits))) return false;
        }
        if (!verb) {
            if (active) sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->BeginFigure({v[0],v[1]}, D2D1_FIGURE_BEGIN_FILLED); active = true;
        } else if (verb == 1) sink->AddLine({v[0],v[1]});
        else if (verb == 2) sink->AddBezier(D2D1::BezierSegment({v[0],v[1]}, {v[2],v[3]}, {v[4],v[5]}));
        else { sink->EndFigure(D2D1_FIGURE_END_CLOSED); active = false; }
    }
    if (active) sink->EndFigure(D2D1_FIGURE_END_OPEN);
    return SUCCEEDED(sink->Close());
}
struct State {
    Matrix transform = Matrix::Identity();
    D2D1_COLOR_F fill = {0,0,0,1}, stroke = {0,0,0,1};
    float line_width = 1;
};
} // namespace

extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) try {
    if (!rgba || !width || !height || width > stride / 4 || height > UINT32_MAX / stride ||
        (!tape_bytes && tape_len) || (!clip_rects && clip_count)) return false;
    Apartment com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return false;
    ComPtr<IWICImagingFactory> wic; ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1Factory> factory; ComPtr<ID2D1RenderTarget> rt; ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteFactory> dw;
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, format, 96, 96);
    std::vector<uint32_t> pixels(size_t(width) * height);
    if (!clear_clips) for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x)
        pixels[y * width + x] = premul(rgba + y * stride + x * 4);
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
        FAILED(wic->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA, width * 4,
               UINT(pixels.size() * 4), reinterpret_cast<BYTE*>(pixels.data()), &bitmap)) ||
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
        FAILED(factory->CreateWicBitmapRenderTarget(bitmap.Get(), props, &rt)) ||
        FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0.f,0.f,0.f,1.f), &brush))) return false;
    State st; std::vector<State> stack;
    D2D1_ROUNDED_RECT rect{}; bool has_rect = false;
    Matrix rect_transform = Matrix::Identity();
    Reader r{tape_bytes, tape_len};
    rt->BeginDraw(); struct EndDrawGuard { ID2D1RenderTarget* t; ~EndDrawGuard() { if (t) t->EndDraw(); } } end_guard{rt.Get()};
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    while (r.left) {
        unsigned op, flags; float v[7]{};
        if (!r.command(op, flags, v, anim_slots, slot_count)) return false;
        switch (op) {
        case 0: has_rect = false; break;
        case 7: case 8:
            rect_transform = st.transform;
            rect = {{v[0], v[1], v[0]+v[2], v[1]+v[3]}, v[4], v[4]}; has_rect = true; break;
        case 10: if (stack.size() >= 64) return false; stack.push_back(st); break;
        case 11: if (!stack.empty()) { st = stack.back(); stack.pop_back(); } break;
        case 12: st.transform = Matrix::Translation(v[0],v[1]) * st.transform; break;
        case 13: st.transform = Matrix::Rotation(v[0] * 57.2957795f) * st.transform; break;
        case 14: st.transform = Matrix::Scale(v[0],v[1]) * st.transform; break;
        case 15: st.transform = Matrix(v[0],v[1],v[2],v[3],v[4],v[5]) * st.transform; break;
        case 16: st.fill = {v[0],v[1],v[2],v[3]}; break;
        case 17: st.stroke = {v[0],v[1],v[2],v[3]}; break;
        case 18: st.line_width = std::max(0.f, v[0]); break;
        case 24: case 25:
            if (!has_rect) break;
            rt->SetTransform(rect_transform);
            brush->SetColor(op == 24 ? st.fill : st.stroke);
            if (op == 24) rt->FillRoundedRectangle(rect, brush.Get());
            else rt->DrawRoundedRectangle(rect, brush.Get(), st.line_width);
            break;
        case 26: {
            uint32_t tl, fl; std::wstring text, family;
            if (!r.word(tl) || !r.word(fl) || !read_string(r,tl,text) || !read_string(r,fl,family)) return false;
            if (!tl || v[2] <= 0) break;
            if (!dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;
            ComPtr<IDWriteTextFormat> font; ComPtr<IDWriteTextLayout> layout;
            if (FAILED(dw->CreateTextFormat(family.empty() ? L"Segoe UI" : family.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, v[2], L"", &font)) ||
                FAILED(font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
                FAILED(dw->CreateTextLayout(text.data(), UINT32(text.size()), font.Get(), 1e6f, 1e6f, &layout))) return false;
            if (flags & 1) {
                ComPtr<IDWriteTypography> features;
                if (FAILED(dw->CreateTypography(&features)) ||
                    FAILED(features->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES,1})) ||
                    FAILED(layout->SetTypography(features.Get(), {0,UINT32(text.size())}))) return false;
            }
            DWRITE_LINE_METRICS line{}; UINT32 n = 0;
            if (FAILED(layout->GetLineMetrics(&line, 1, &n))) {
                if (!n) return false;
                std::vector<DWRITE_LINE_METRICS> lines(n);
                if (FAILED(layout->GetLineMetrics(lines.data(),n,&n))) return false;
                line = lines.front();
            }
            brush->SetColor(st.fill);
            rt->DrawTextLayout({v[0],v[1]-line.baseline}, layout.Get(), brush.Get()); break;
        }
        case 27: {
            uint32_t len; if (!r.word(len)) return false;
            if (!len) break;
            auto data = r.take(len); ComPtr<ID2D1PathGeometry> path;
            if (!data || !outline(factory.Get(), {data,len}, path.GetAddressOf())) return false;
            rt->SetTransform(Matrix::Translation(v[0],v[1]) * st.transform);
            brush->SetColor(D2D1::ColorF(v[2],v[3],v[4],v[5]));
            rt->FillGeometry(path.Get(), brush.Get()); break;
        }
        case 28: {
            uint32_t w,h; if (!r.word(w) || !r.word(h) || !w || !h || w > r.left / 4 / h || w > UINT32_MAX / 4) return false;
            std::vector<uint32_t> src(size_t(w)*h);
            for (auto& pixel : src) pixel = premul(r.take(4));
            ComPtr<ID2D1Bitmap> image;
            if (FAILED(rt->CreateBitmap(D2D1::SizeU(w,h), src.data(), w*4, D2D1::BitmapProperties(format), &image))) return false;
            if (v[2] > 0 && v[3] > 0) rt->DrawBitmap(image.Get(), D2D1::RectF(v[0],v[1],v[0]+v[2],v[1]+v[3]));
            break;
        }
        }
        rt->SetTransform(st.transform);
    }
    end_guard.t = nullptr; if (FAILED(rt->EndDraw())) return false;
    rt.Reset();
    if (FAILED(bitmap->CopyPixels(nullptr, width*4, UINT(pixels.size()*4), reinterpret_cast<BYTE*>(pixels.data())))) return false;
    // Commit only damaged pixels, after successful decoding and rasterization.
    write_damage(rgba, width, height, stride, pixels.data(), clip_rects, clip_count);
    return true;
} catch (...) { return false; }
#endif
