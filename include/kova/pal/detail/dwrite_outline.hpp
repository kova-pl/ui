#pragma once
#include <d2d1.h>
#include <dwrite.h>
#include <vector>

namespace kova::pal {
// Synchronous DirectWrite callbacks. One block per span, with the baseline
// and inline-box offsets already applied to each contour.
struct OutlineSink final : IDWriteTextRenderer, IDWriteGeometrySink {
    std::vector<uint8_t>& bytes;
    float origin = 0, baseline = 0, scale = 1, x = 0;
    uint32_t count = 0;
    explicit OutlineSink(std::vector<uint8_t>& out) : bytes(out) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** p) override {
        if (!p) return E_POINTER;
        if (id == __uuidof(IUnknown) || id == __uuidof(IDWriteTextRenderer) || id == __uuidof(IDWritePixelSnapping))
            *p = static_cast<IDWriteTextRenderer*>(this);
        else if (id == __uuidof(IDWriteGeometrySink)) *p = static_cast<IDWriteGeometrySink*>(this);
        else { *p = nullptr; return E_NOINTERFACE; }
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* value) override { *value = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) override { *m = {1,0,0,1,0,0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* v) override { *v = 1; return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT left, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
        const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) override {
        x = origin + left * scale;
        return run->fontFace->GetGlyphRunOutline(run->fontEmSize, run->glyphIndices, run->glyphAdvances, run->glyphOffsets,
            run->glyphCount, run->isSideways, run->bidiLevel & 1, this);
    }
    HRESULT STDMETHODCALLTYPE DrawUnderline(void*,FLOAT,FLOAT,const DWRITE_UNDERLINE*,IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*,FLOAT,FLOAT,const DWRITE_STRIKETHROUGH*,IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*,FLOAT,FLOAT,IDWriteInlineObject*,BOOL,BOOL,IUnknown*) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) override {}
    void point(D2D1_POINT_2F p) {
        const float xy[]{x + p.x * scale, baseline + p.y};
        auto a = reinterpret_cast<const uint8_t*>(xy); bytes.insert(bytes.end(), a, a + sizeof(xy));
    }
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F p,D2D1_FIGURE_BEGIN) override { ++count; bytes.push_back(0); point(p); }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* p, UINT n) override { while (n--) { ++count; bytes.push_back(1); point(*p++); } }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* b, UINT n) override {
        while (n--) { ++count; bytes.push_back(2); point(b->point1); point(b->point2); point(b->point3); ++b; }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END) override { ++count; bytes.push_back(3); }
    HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }
};
}
