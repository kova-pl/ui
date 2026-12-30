#include "kova/pal/kova_render_pal.h"
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "kova/pal/detail/render_tape.hpp"
#include <windows.h>
#include <initguid.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numbers>
#include <array>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#ifdef _MSC_VER
#pragma comment(lib, "windowscodecs")
#pragma comment(lib, "dwrite")
#pragma comment(lib, "d2d1")
#pragma comment(lib, "ole32")
#endif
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
using Point = D2D1_POINT_2F;

float unit(float f) { return std::clamp(f, 0.f, 1.f); }
D2D1_COLOR_F color(const float* v) { return {unit(v[0]), unit(v[1]), unit(v[2]), unit(v[3])}; }

struct Segment {
    unsigned op;
    Matrix transform;
    float v[7];

    D2D1_ROUNDED_RECT rectangle() const {
        const float r = std::clamp(v[4], 0.f, .5f * std::min(std::abs(v[2]), std::abs(v[3])));
        return {{std::min(v[0],v[0]+v[2]), std::min(v[1],v[1]+v[3]),
                 std::max(v[0],v[0]+v[2]), std::max(v[1],v[1]+v[3])}, r, r};
    }
};

// The fill rule and stroke transform are only known at paint time. Replay the
// retained figures in paint coordinates, preserving each verb's original CTM.
struct Figures {
    ID2D1GeometrySink* sink;
    Point start{}, current{};
    bool open = false, positioned = false;

    void finish(bool close) {
        if (open) sink->EndFigure(close ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        if (close && open) current = start;
        open = false;
    }
    void move(Point p) {
        finish(false);
        sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
        current = start = p;
        open = positioned = true;
    }
    void line(Point p) {
        if (!positioned) return move(p);
        if (!open) move(current);
        sink->AddLine(p);
        current = p;
    }
    void cubic(Point a, Point b, Point end) {
        if (!open) move(positioned ? current : a);
        sink->AddBezier(D2D1::BezierSegment(a,b,end));
        current = end;
    }
    void rectangle(const D2D1_ROUNDED_RECT& rr, Matrix m) {
        auto p = [&](float x, float y) { return m.TransformPoint({x,y}); };
        const auto [l,t,r,b] = rr.rect;
        const float a = rr.radiusX, d = a * .44771525f;
        move(p(l+a,t)); line(p(r-a,t));
        if (a) cubic(p(r-d,t),p(r,t+d),p(r,t+a));
        line(p(r,b-a));
        if (a) cubic(p(r,b-d),p(r-d,b),p(r-a,b));
        line(p(l+a,b));
        if (a) cubic(p(l+d,b),p(l,b-d),p(l,b-a));
        line(p(l,t+a));
        if (a) cubic(p(l,t+d),p(l+d,t),p(l+a,t));
        finish(true);
    }

    // Use native endpoint arcs in paint space. For a change of coordinates
    // (including shear or reflection), transform cubic control points instead.
    void arc(const Segment& s, Matrix m) {
        const auto* v = s.v;
        Matrix inv = m;
        Point end = s.op == 5 ? Point{v[0],v[1]} : Point{v[5],v[6]};
        if (!positioned || !inv.Invert()) return line(m.TransformPoint(end));
        Point from = inv.TransformPoint(current);
        if (s.op == 6 && m.IsIdentity()) {
            if (from.x == end.x && from.y == end.y) return;
            if (!v[0] || !v[1]) return line(end);
            if (!open) move(current);
            sink->AddArc(D2D1::ArcSegment(end,{std::abs(v[0]),std::abs(v[1])},
                v[2]*57.2957795f, v[4] ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                v[3] ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
            current = end;
            return;
        }
        double rx, ry, angle, cx, cy, begin, sweep;
        if (s.op == 5) {
            double x = double(from.x)-v[0], y = double(from.y)-v[1];
            double u = double(v[2])-v[0], w = double(v[3])-v[1];
            const double a = std::hypot(x,y), b = std::hypot(u,w);
            if (!a || !b || v[4] <= 0) return line(m.TransformPoint(end));
            x /= a; y /= a; u /= b; w /= b;
            const double cross = x*w-y*u, dot = x*u+y*w;
            if (std::abs(cross) < 1e-12) return line(m.TransformPoint(end));
            rx = ry = v[4]; angle = 0;
            const double distance = rx*(1+dot)/std::abs(cross);
            const double side = std::copysign(rx,cross);
            cx = v[0]+x*distance-y*side; cy = v[1]+y*distance+x*side;
            begin = std::atan2(-x*side,y*side);
            sweep = std::atan2(-cross,-dot);
            line(m.TransformPoint({float(v[0]+x*distance),float(v[1]+y*distance)}));
        } else {
            rx = std::abs(v[0]); ry = std::abs(v[1]); angle = v[2];
            if (!rx || !ry) return line(m.TransformPoint(end));
            double dx = (double(from.x)-end.x)*.5, dy = (double(from.y)-end.y)*.5;
            double c = std::cos(angle), sn = std::sin(angle);
            double x = (c*dx+sn*dy)/rx, y = (c*dy-sn*dx)/ry;
            double len = std::hypot(x,y);
            if (!len) return;
            if (len > 1) { rx *= len; ry *= len; x /= len; y /= len; len = 1; }
            const double sign = (v[3]!=0) == (v[4]!=0) ? -1 : 1;
            const double k = sign*std::sqrt(1-len*len)/len;
            double u = y*k, w = -x*k;
            cx = end.x+dx+c*rx*u-sn*ry*w; cy = end.y+dy+sn*rx*u+c*ry*w;
            begin = std::atan2(y-w,x-u);
            sweep = std::atan2(-y-w,-x-u)-begin;
            if (v[4] && sweep < 0) sweep += 2*std::numbers::pi;
            if (!v[4] && sweep > 0) sweep -= 2*std::numbers::pi;
        }
        if (!std::isfinite(sweep)) return;
        const int n = std::max(1, int(std::ceil(std::abs(sweep)/(std::numbers::pi/2))));
        const double step = sweep/n, tangent = 4./3*std::tan(step/4);
        auto point = [&](double a, double t) {
            double x = rx*(std::cos(a)-t*std::sin(a)), y = ry*(std::sin(a)+t*std::cos(a));
            return m.TransformPoint({float(cx+x*std::cos(angle)-y*std::sin(angle)),
                                     float(cy+x*std::sin(angle)+y*std::cos(angle))});
        };
        for (int i=0; i<n; ++i, begin+=step)
            cubic(point(begin,tangent),point(begin+step,-tangent),point(begin+step,0));
    }
};

bool geometry(ID2D1Factory* factory, const std::vector<Segment>& path, Matrix inverse,
              bool alternate, ComPtr<ID2D1PathGeometry>& result) {
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(factory->CreatePathGeometry(&result)) || FAILED(result->Open(&sink))) return false;
    sink->SetFillMode(alternate ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING);
    Figures f{sink.Get()};
    for (auto& s : path) {
        Matrix m = s.transform * inverse;
        auto p = [&](int i) { return m.TransformPoint({s.v[i],s.v[i+1]}); };
        switch (s.op) {
        case 1: f.move(p(0)); break;
        case 2: f.line(p(0)); break;
        case 3:
            if (!f.open) f.move(f.positioned ? f.current : p(0));
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(p(0),p(2)));
            f.current = p(2); break;
        case 4: f.cubic(p(0),p(2),p(4)); break;
        case 5: case 6: f.arc(s,m); break;
        case 7: case 8: {
            auto rect = s.rectangle();
            // Signed dimensions determine winding for compound rectangles.
            if (!rect.radiusX) rect.rect = {s.v[0],s.v[1],s.v[0]+s.v[2],s.v[1]+s.v[3]};
            f.rectangle(rect,m);
            break;
        }
        case 9: f.finish(true); break;
        }
    }
    f.finish(false);
    return SUCCEEDED(sink->Close());
}
struct Paint {
    D2D1_COLOR_F solid = {0,0,0,1};
    unsigned kind = 0;
    Matrix transform = Matrix::Identity();
    float args[6]{};
    std::vector<D2D1_GRADIENT_STOP> stops;

    void gradient(unsigned op, const float* v, Matrix m) {
        kind = op;
        transform = m;
        std::copy_n(v, op == 19 ? 4 : 6, args);
        stops.clear();
    }
    ComPtr<ID2D1Brush> make(ID2D1RenderTarget* rt, Matrix inverse) const {
        if (!kind || stops.size() < 2) {
            ComPtr<ID2D1SolidColorBrush> b;
            auto c = !kind ? solid : stops.empty() ? D2D1_COLOR_F{} : stops.front().color;
            if (FAILED(rt->CreateSolidColorBrush(c,&b))) return {};
            return b;
        }
        auto sorted = stops;
        Point a{args[0],args[1]}, b{args[2],args[3]};
        float radius = 0;
        if (kind == 20) {
            b = {args[3],args[4]};
            float inner = std::max(0.f,args[2]);
            radius = std::max(0.f,args[5]);
            if (inner > radius) {
                std::swap(inner,radius); std::swap(a,b);
                for (auto& stop : sorted) stop.position = 1-stop.position;
            }
            // D2D starts at a point. Extend the two circles back to radius
            // zero and map the stops into the original annulus.
            if (radius > inner) {
                float scale = inner/(radius-inner);
                a.x += (a.x-b.x)*scale; a.y += (a.y-b.y)*scale;
                for (auto& stop : sorted) stop.position += (1-stop.position)*(inner/radius);
            }
        }
        std::stable_sort(sorted.begin(),sorted.end(),[](auto& x, auto& y){ return x.position < y.position; });
        ComPtr<ID2D1GradientStopCollection> collection;
        if (sorted.size() > UINT32_MAX || FAILED(rt->CreateGradientStopCollection(
            sorted.data(),UINT32(sorted.size()),&collection))) return {};
        auto props = D2D1::BrushProperties(1,transform * inverse);
        if (kind == 19) {
            ComPtr<ID2D1LinearGradientBrush> brush;
            if (FAILED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a,b),
                props,collection.Get(),&brush))) return {};
            return brush;
        }
        ComPtr<ID2D1RadialGradientBrush> brush;
        if (FAILED(rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(
            b,{a.x-b.x,a.y-b.y},radius,radius),props,collection.Get(),&brush))) return {};
        return brush;
    }
};

struct Shadow {
    D2D1_COLOR_F color{};
    float dx{}, dy{}, blur{};
};

// The software WIC target has no D2D effect graph. Blur a bounded silhouette
// with sliding box filters, then composite it through the current clips.
bool blurred_shadow(IWICImagingFactory* wic, ID2D1Factory* factory, ID2D1RenderTarget* rt,
                    ID2D1Geometry* shape, Matrix transform, float stroke, const Shadow& sh) {
    transform = transform * Matrix::Translation(sh.dx,sh.dy);
    D2D1_RECT_F bounds;
    if (FAILED(stroke ? shape->GetWidenedBounds(stroke,nullptr,transform,&bounds)
                      : shape->GetBounds(transform,&bounds))) return false;
    if (bounds.left >= bounds.right || bounds.top >= bounds.bottom) return true;
    const auto size = rt->GetPixelSize();
    const int radius = int(std::ceil(std::min(sh.blur*.5f,float(std::max(size.width,size.height)))));
    const float pad = 2.f*radius;
    const float x = std::max(-pad,std::floor(bounds.left)-pad);
    const float y = std::max(-pad,std::floor(bounds.top)-pad);
    const float right = std::min(size.width+pad,std::ceil(bounds.right)+pad);
    const float bottom = std::min(size.height+pad,std::ceil(bounds.bottom)+pad);
    if (right <= x || bottom <= y) return true;
    const int w = int(right-x), h = int(bottom-y);
    if (w > rt->GetMaximumBitmapSize() || h > rt->GetMaximumBitmapSize() ||
        size_t(w)*h > UINT32_MAX/4) return false;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> white;
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,rt->GetPixelFormat(),96,96);
    if (FAILED(wic->CreateBitmap(w,h,GUID_WICPixelFormat32bppPBGRA,WICBitmapCacheOnLoad,&bitmap)) ||
        FAILED(factory->CreateWicBitmapRenderTarget(bitmap.Get(),props,&target)) ||
        FAILED(target->CreateSolidColorBrush(D2D1::ColorF(1.f,1.f,1.f),&white))) return false;
    target->BeginDraw();
    target->Clear();
    target->SetTransform(transform * Matrix::Translation(-x,-y));
    if (stroke) target->DrawGeometry(shape,white.Get(),stroke);
    else target->FillGeometry(shape,white.Get());
    if (FAILED(target->EndDraw())) return false;
    target.Reset();
    std::vector<uint32_t> data(size_t(w)*h);
    if (FAILED(bitmap->CopyPixels(nullptr,w*4,UINT(data.size()*4),reinterpret_cast<BYTE*>(data.data()))))
        return false;
    std::vector<uint8_t> alpha(data.size()), scratch(data.size());
    for (size_t i=0; i<data.size(); ++i) alpha[i] = uint8_t(data[i] >> 24);
    auto pass = [&](int columns, int rows) {
        for (int row=0; row<rows; ++row) {
            auto src = alpha.data()+size_t(row)*columns;
            int sum = 0;
            for (int i=-radius; i<columns; ++i) {
                if (i+radius < columns) sum += src[i+radius];
                if (i > radius) sum -= src[i-radius-1];
                if (i >= 0) scratch[size_t(i)*rows+row] = uint8_t((sum+radius)/(2*radius+1));
            }
        }
        alpha.swap(scratch);
    };
    for (int i=0; i<2; ++i) { pass(w,h); pass(h,w); }
    uint8_t rgba[]{uint8_t(sh.color.r*255),uint8_t(sh.color.g*255),uint8_t(sh.color.b*255),0};
    for (size_t i=0; i<data.size(); ++i) {
        rgba[3] = uint8_t(alpha[i]*sh.color.a+.5f);
        data[i] = premul(rgba);
    }
    ComPtr<ID2D1Bitmap> image;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(w,h),data.data(),w*4,
                                D2D1::BitmapProperties(rt->GetPixelFormat()),&image))) return false;
    rt->SetTransform(Matrix::Identity());
    rt->DrawBitmap(image.Get(),D2D1::RectF(x,y,right,bottom));
    return true;
}

// Extension headers retain the seven-float slot limit. Packed colors, stop
// arrays and the inset sigma live in the trailing payload, never in float slots.
bool command(Reader& r, unsigned& op, unsigned& flags, float (&v)[7],
             const float* slots, size_t count) {
    if (!r.left || *r.p < 32) return r.command(op,flags,v,slots,count);
    uint32_t hdr;
    if (!r.word(hdr)) return false;
    op = hdr & 255;
    flags = hdr >> 24;
    const unsigned n = op == 32 ? 6 : (op == 33 || op == 35) ? 7 : 3;
    unsigned mask = (hdr >> 16) & 255;
    if (op > 35 || flags || ((hdr >> 8) & 255) != n || (mask >> n)) return false;
    for (unsigned i=0; i<n; ++i) {
        uint32_t w;
        if (!r.word(w)) return false;
        if (mask & (1u << i)) {
            if (!w || w > count) return false;
            v[i] = slots[w-1];
        } else v[i] = std::bit_cast<float>(w);
        if (!std::isfinite(v[i])) return false;
    }
    return true;
}

D2D1_COLOR_F unpack(uint32_t rgba) {
    return D2D1::ColorF(rgba >> 8, (rgba & 255)/255.f);
}

struct Drawing {
    ID2D1RenderTarget* rt;
    struct Clip {
        Matrix transform;
        D2D1_RECT_F rect{};
        ComPtr<ID2D1Layer> layer;
        ComPtr<ID2D1Geometry> path;
        ComPtr<ID2D1Brush> opacity;
    };
    std::vector<Clip> layers;

    void push(const Clip& clip) {
        rt->SetTransform(clip.transform);
        if (clip.layer) rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(),clip.path.Get(),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,Matrix::Identity(),1,clip.opacity.Get()),clip.layer.Get());
        else rt->PushAxisAlignedClip(clip.rect,D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }
    // CopyFromRenderTarget requires a resolved target with no outstanding layers.
    void resolve() {
        for (auto it=layers.rbegin(); it!=layers.rend(); ++it) {
            if (it->layer) rt->PopLayer();
            else rt->PopAxisAlignedClip();
        }
    }
    void pop(size_t depth) {
        while (layers.size() > depth) {
            if (layers.back().layer) rt->PopLayer();
            else rt->PopAxisAlignedClip();
            layers.pop_back();
        }
    }
    bool layer(ID2D1Geometry* path, ID2D1Brush* opacity) {
        ComPtr<ID2D1Layer> layer;
        if (FAILED(rt->CreateLayer(&layer))) return false;
        layers.push_back({Matrix::Identity(),{},layer,path,opacity});
        push(layers.back());
        return true;
    }
    ~Drawing() { if (rt) { pop(0); rt->EndDraw(); } }
};

struct Image {
    UINT w, h;
    std::vector<BYTE> rgba;
};
std::mutex registry_mutex;
std::unordered_map<uint64_t, std::shared_ptr<Image>> registry;
uint64_t next_image = 1;

std::wstring wide_string(const char* s, int len) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, nullptr, 0);
    std::wstring result(n, 0);
    if (n && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, result.data(), n) != n) return {};
    if (len == -1 && n) result.pop_back();
    return result;
}

// Some Windows installations lack the optional WIC WebP codec. Allow
// applications already shipping libwebp to use it without a link dependency.
bool decode_webp(IStream* stream, Image& image) {
    BYTE header[12];
    ULONG read = 0;
    if (FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr)) ||
        FAILED(stream->Read(header,sizeof header,&read)) || read != sizeof header ||
        memcmp(header,"RIFF",4) || memcmp(header+8,"WEBP",4)) return false;
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat,STATFLAG_NONAME)) || stat.cbSize.QuadPart > 256ull*1024*1024 ||
        FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) return false;
    struct Module {
        HMODULE dll = LoadLibraryExW(L"libwebp.dll",nullptr,LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        ~Module() { if (dll) FreeLibrary(dll); }
    } webp;
    if (!webp.dll) return false;
    using Info = int (__cdecl*)(const BYTE*,size_t,int*,int*);
    using Decode = BYTE* (__cdecl*)(const BYTE*,size_t,BYTE*,size_t,int);
    auto info = reinterpret_cast<Info>(GetProcAddress(webp.dll,"WebPGetInfo"));
    auto decode = reinterpret_cast<Decode>(GetProcAddress(webp.dll,"WebPDecodeRGBAInto"));
    if (!info || !decode) return false;
    std::vector<BYTE> input(stat.cbSize.LowPart);
    int w, h;
    if (FAILED(stream->Read(input.data(),ULONG(input.size()),&read)) || read != input.size() ||
        !info(input.data(),input.size(),&w,&h) || w <= 0 || h <= 0 || uint64_t(w)*h > 64ull*1024*1024) return false;
    image.w = w;
    image.h = h;
    image.rgba.resize(size_t(w)*h*4);
    return decode(input.data(),input.size(),image.rgba.data(),image.rgba.size(),w*4) != nullptr;
}

uint64_t decode_image(const uint8_t* data, size_t len, const char* path, UINT* w, UINT* h) {
    Apartment com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return 0;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream))) return 0;
    if (path) {
        auto file = wide_string(path, -1);
        if (file.empty() || FAILED(stream->InitializeFromFilename(file.c_str(), GENERIC_READ))) return 0;
    } else if (!data || !len || len > UINT_MAX ||
               FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data), UINT(len)))) return 0;
    auto image = std::make_shared<Image>();
    auto& [width, height, rgba] = *image;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        if (!decode_webp(stream.Get(), *image)) return 0;
    } else {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)) ||
            !width || !height || uint64_t(width)*height > 64ull*1024*1024 ||
            FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                nullptr, 0, WICBitmapPaletteTypeCustom))) return 0;
        rgba.resize(size_t(width)*height*4);
        if (FAILED(converter->CopyPixels(nullptr, width*4, UINT(rgba.size()), rgba.data()))) return 0;
    }
    std::lock_guard lock(registry_mutex);
    if (!next_image) return 0;
    auto id = next_image++;
    registry.emplace(id, image);
    if (w) *w = width;
    if (h) *h = height;
    return id;
}

// A WIC replay owns exactly one target. Never reuse device resources on another.
struct ImageCache {
    struct Entry { uint64_t id; ComPtr<ID2D1Bitmap> bitmap; size_t bytes; };
    std::list<Entry> entries;
    size_t bytes = 0;

    ID2D1Bitmap* get(ID2D1RenderTarget* rt, uint64_t id) {
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->id != id) continue;
            entries.splice(entries.begin(), entries, it);
            return entries.front().bitmap.Get();
        }
        std::shared_ptr<Image> image;
        {
            std::lock_guard lock(registry_mutex);
            auto it = registry.find(id);
            if (it == registry.end()) return nullptr;
            image = it->second;
        }
        auto& [w, h, rgba] = *image;
        if (std::max(w, h) > rt->GetMaximumBitmapSize()) return nullptr;
        std::vector<uint32_t> pixels(rgba.size()/4);
        for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = premul(&rgba[i*4]);
        ComPtr<ID2D1Bitmap> bitmap;
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(w,h), pixels.data(), w*4,
            D2D1::BitmapProperties(rt->GetPixelFormat()), &bitmap))) return nullptr;
        entries.push_front({id, bitmap, rgba.size()});
        bytes += rgba.size();
        while (entries.size() > 1 && (entries.size() > 64 || bytes > 64*1024*1024)) {
            bytes -= entries.back().bytes;
            entries.pop_back();
        }
        return bitmap.Get();
    }

    bool draw(Reader& r, ID2D1Factory* factory, ID2D1RenderTarget* rt, const float* v) {
        uint32_t lo, hi;
        auto [x,y,w,h,opacity,fit,radius] = std::array{v[0],v[1],v[2],v[3],v[4],v[5],v[6]};
        if (!r.word(lo) || !r.word(hi) || w <= 0 || h <= 0 || radius < 0 ||
            opacity < 0 || opacity > 1 || (fit != 0 && fit != 1 && fit != 2)) return false;
        auto bitmap = get(rt, (uint64_t(hi)<<32) | lo);
        if (!bitmap) return false;
        auto [sw,sh] = bitmap->GetSize();
        auto src = D2D1::RectF(0,0,sw,sh);
        if (fit == 1) {
            float scale = std::min(w/sw,h/sh);
            x += (w-sw*scale)/2; y += (h-sh*scale)/2;
            w = sw*scale; h = sh*scale;
        } else if (fit == 2) {
            float scale = std::max(w/sw,h/sh);
            src = D2D1::RectF((sw-w/scale)/2,(sh-h/scale)/2,(sw+w/scale)/2,(sh+h/scale)/2);
        }
        auto dst = D2D1::RectF(x,y,x+w,y+h);
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        ComPtr<ID2D1Layer> layer;
        if (radius > 0) {
            radius = std::min(radius, std::min(w,h)/2);
            if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(dst,radius,radius), &clip)) ||
                FAILED(rt->CreateLayer(&layer))) return false;
            rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(),clip.Get()), layer.Get());
        }
        rt->DrawBitmap(bitmap,dst,opacity,D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,src);
        if (layer) rt->PopLayer();
        return true;
    }
};

bool material(Reader& r, ID2D1Factory* factory, Drawing& drawing,
              Matrix transform, const float* v, bool inset) {
    auto rt = drawing.rt;
    uint32_t bits, rgba;
    if (inset && !r.word(bits)) return false;
    float sigma = inset ? std::bit_cast<float>(bits) : v[5];
    if (!r.word(rgba) || !(sigma >= 0 && sigma <= 250) || v[4]<0 || v[2]<0 || v[3]<0)
        return false;
    if (!v[2] || !v[3] || (inset && !(rgba & 255))) return true;
    float radius = std::min(v[4], .5f*std::min(v[2],v[3]));
    D2D1_ROUNDED_RECT rect{{v[0],v[1],v[0]+v[2],v[1]+v[3]},radius,radius};
    ComPtr<ID2D1RoundedRectangleGeometry> shape;
    D2D1_RECT_F bounds;
    if (FAILED(factory->CreateRoundedRectangleGeometry(rect,&shape)) ||
        FAILED(shape->GetBounds(transform,&bounds))) return false;
    auto size = rt->GetPixelSize();
    float pad = std::ceil(3*sigma);
    // The inverse mask extends beyond the surface to preserve offscreen edges.
    float extra = inset ? pad : 0;
    float x = std::max(-extra,std::floor(bounds.left)-pad);
    float y = std::max(-extra,std::floor(bounds.top)-pad);
    float right = std::min(size.width+extra,std::ceil(bounds.right)+pad);
    float bottom = std::min(size.height+extra,std::ceil(bounds.bottom)+pad);
    if (x>=right || y>=bottom) return true;
    auto extent = D2D1::SizeU(UINT32(right-x),UINT32(bottom-y));
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Effect> blur;
    ComPtr<ID2D1Bitmap> input;
    ComPtr<ID2D1SolidColorBrush> tint;
    if (FAILED(rt->QueryInterface(IID_PPV_ARGS(&dc))) ||
        FAILED(dc->CreateEffect(CLSID_D2D1GaussianBlur,&blur)) ||
        FAILED(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION,sigma)) ||
        FAILED(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE,D2D1_BORDER_MODE_HARD)) ||
        FAILED(rt->CreateSolidColorBrush(unpack(rgba),&tint))) return false;
    if (inset) {
        ComPtr<ID2D1BitmapRenderTarget> mask;
        ComPtr<ID2D1PathGeometry> inverse;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(rt->CreateCompatibleRenderTarget(nullptr,&extent,nullptr,
                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,&mask)) ||
            FAILED(factory->CreatePathGeometry(&inverse)) || FAILED(inverse->Open(&sink))) return false;
        sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
        Figures f{sink.Get()};
        f.rectangle({{0,0,right-x,bottom-y},0,0},Matrix::Identity());
        f.rectangle(rect,transform * Matrix::Translation(v[5]-x,v[6]-y));
        if (FAILED(sink->Close())) return false;
        mask->BeginDraw();
        mask->Clear();
        mask->FillGeometry(inverse.Get(),tint.Get());
        if (FAILED(mask->EndDraw()) || FAILED(mask->GetBitmap(&input))) return false;
    } else {
        drawing.resolve();
        D2D1_RECT_U src{UINT32(x),UINT32(y),UINT32(right),UINT32(bottom)};
        if (FAILED(rt->CreateBitmap(extent,D2D1::BitmapProperties(rt->GetPixelFormat()),&input)) ||
            FAILED(input->CopyFromRenderTarget(nullptr,rt,&src))) {
            drawing.layers.clear();
            return false;
        }
        for (const auto& clip : drawing.layers) drawing.push(clip);
        rt->SetTransform(transform);
    }
    blur->SetInput(0,input.Get());
    dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(),shape.Get()),nullptr);
    dc->SetTransform(Matrix::Identity());
    dc->DrawImage(blur.Get(),D2D1::Point2F(x,y));
    if (!inset && (rgba & 255)) dc->FillRectangle({x,y,right,bottom},tint.Get());
    dc->PopLayer();
    dc->SetTransform(transform);
    return true;
}

// Fill the current clip clockwise from +X. Adjacent aliased triangles
// share identical endpoints so coverage is exactly once even with alpha.
bool conic(Reader& r, ID2D1RenderTarget* rt, Matrix transform, const float* v) {
    uint32_t count;
    if (!r.word(count) || count < 2 || count > r.left/8) return false;
    std::vector<D2D1_GRADIENT_STOP> stops(count);
    float last = 0;
    for (auto& stop : stops) {
        uint32_t bits, rgba;
        if (!r.word(bits) || !r.word(rgba)) return false;
        float t = std::bit_cast<float>(bits);
        if (!(t >= last && t <= 1)) return false;
        stop = {t,unpack(rgba)};
        last = t;
    }
    Matrix inverse = transform;
    if (!inverse.Invert()) return true;
    auto size = rt->GetSize();
    Point center{v[0],v[1]};
    float radius = 0;
    for (float x : {0.f,size.width}) for (float y : {0.f,size.height}) {
        auto p = inverse.TransformPoint({x,y});
        radius = std::max(radius,std::hypot(p.x-center.x,p.y-center.y));
    }
    radius += radius*.001f+1;
    if (!std::isfinite(radius)) return false;
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(stops[0].color,&brush))) return false;
    // Transform a single unit triangle instead of allocating a mesh per sector.
    ComPtr<ID2D1Mesh> mesh;
    ComPtr<ID2D1TessellationSink> sink;
    if (FAILED(rt->CreateMesh(&mesh)) || FAILED(mesh->Open(&sink))) return false;
    D2D1_TRIANGLE triangle{{0,0},{1,0},{0,1}};
    sink->AddTriangles(&triangle,1);
    if (FAILED(sink->Close())) return false;
    const auto previous = rt->GetAntialiasMode();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    constexpr int sectors = 2048;
    auto point = [&](int i) {
        double angle = v[2] + 2*std::numbers::pi*i/sectors;
        return Point{radius*float(std::cos(angle)),radius*float(std::sin(angle))};
    };
    Point first = point(0), from = first;
    size_t j = 0;
    for (int i=0; i<sectors; ++i) {
        float t = (i+.5f)/sectors;
        while (j+1<count && stops[j+1].position<=t) ++j;
        auto a = stops[j], b = stops[std::min(j+1,stops.size()-1)];
        float u = b.position>a.position ? unit((t-a.position)/(b.position-a.position)) : 0;
        brush->SetColor({std::lerp(a.color.r,b.color.r,u),std::lerp(a.color.g,b.color.g,u),
                         std::lerp(a.color.b,b.color.b,u),std::lerp(a.color.a,b.color.a,u)});
        Point to = i+1==sectors ? first : point(i+1);
        rt->SetTransform(Matrix(from.x,from.y,to.x,to.y,center.x,center.y) * transform);
        rt->FillMesh(mesh.Get(),brush.Get());
        from = to;
    }
    rt->SetTransform(transform);
    rt->SetAntialiasMode(previous);
    return true;
}

struct State {
    Matrix transform = Matrix::Identity();
    Paint fill, stroke;
    float line_width = 1;
    Shadow shadow;
    size_t depth = 0;
};
struct Mask {
    State saved;
    size_t saves;
    Paint paint;
    bool pending = true;
};

// D2D requires strict LIFO across both kinds of clip, even on decode errors.
} // namespace

namespace {
static_assert(offsetof(KovaTextRunC, color_rgba) == 20 && offsetof(KovaTextRunC, font_family) == 24);

std::wstring current_locale_wide() {
    char buf[64]{};
    size_t n = kova_pal_text_get_locale(buf, sizeof(buf));
    if (!n || n >= sizeof(buf)) return {};
    return wide_string(buf, int(n));
}

struct RichLayout {
    ComPtr<IDWriteTextLayout> layout;
    // One byte index per UTF-16 code unit, plus an end sentinel. Both halves
    // of a surrogate pair point to the same leading byte.
    std::vector<uint32_t> bytes;

    bool position(uint32_t byte, UINT32& pos) const {
        auto it = std::lower_bound(bytes.begin(), bytes.end(), byte);
        if (it == bytes.end() || *it != byte) return false;
        pos = UINT32(it - bytes.begin());
        return true;
    }

    bool create(const char* text, size_t len, const KovaTextRunC* runs, size_t count, float width) {
        if (!text || len > INT_MAX || (!runs && count) || !std::isfinite(width) || width <= 0) return false;
        auto str = wide_string(text, int(len));
        if (len && str.empty()) return false;
        bytes.reserve(str.size()+1);
        for (uint32_t i = 0; i < len; ++i) {
            auto c = uint8_t(text[i]);
            if ((c & 0xc0) == 0x80) continue;
            bytes.push_back(i);
            if (c >= 0xf0) bytes.push_back(i);
        }
        bytes.push_back(UINT32(len));
        std::wstring locale_w = current_locale_wide();
        ComPtr<IDWriteFactory> factory;
        ComPtr<IDWriteTextFormat> format;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) ||
            FAILED(factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16, locale_w.c_str(), &format)) ||
            FAILED(factory->CreateTextLayout(str.data(), UINT32(str.size()), format.Get(), width, 1e7f, &layout))) return false;
        if (!locale_w.empty() && !str.empty()) (void)layout->SetLocaleName(locale_w.c_str(), {0, UINT32(str.size())});
        for (size_t i = 0; i < count; ++i) {
            const auto& run = runs[i];
            UINT32 start, end;
            if (run.start_byte > len || run.byte_len > len-run.start_byte ||
                !position(run.start_byte,start) || !position(run.start_byte+run.byte_len,end) ||
                !std::isfinite(run.font_size) || run.font_size < 0 || run.font_weight > 999) return false;
            if (start == end) continue;
            DWRITE_TEXT_RANGE range{start,end-start};
            if (run.font_family) {
                auto name = wide_string(run.font_family,-1);
                if (name.empty() || FAILED(layout->SetFontFamilyName(name.c_str(), range))) return false;
            }
            if ((run.font_size && FAILED(layout->SetFontSize(run.font_size*(96.f/72),range))) ||
                (run.font_weight && FAILED(layout->SetFontWeight(DWRITE_FONT_WEIGHT(run.font_weight),range))) ||
                FAILED(layout->SetFontStyle(run.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,range)) ||
                FAILED(layout->SetUnderline(run.underline,range)) ||
                FAILED(layout->SetStrikethrough(run.strikethrough,range))) return false;
        }
        return true;
    }
};
}

int32_t kova_dwrite_rich_measure(const char* text, size_t len, const KovaTextRunC* runs, size_t count,
        float width, float mult, float* w, float* h, uint32_t* lines) try {
    RichLayout rich;
    DWRITE_TEXT_METRICS metrics{};
    if (!w || !h || !lines || !std::isfinite(mult) || mult <= 0 || !rich.create(text,len,runs,count,width) ||
        (mult != 1 && FAILED(rich.layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_PROPORTIONAL,mult,mult))) ||
        FAILED(rich.layout->GetMetrics(&metrics))) return 0;
    *w = metrics.widthIncludingTrailingWhitespace;
    *h = metrics.height;
    *lines = metrics.lineCount;
    return 1;
} catch (...) { return 0; }

int32_t kova_dwrite_rich_hittest_point(const char* text, size_t len, const KovaTextRunC* runs, size_t count,
        float width, float x, float y, uint32_t* offset, int32_t* trailing) try {
    RichLayout rich;
    DWRITE_HIT_TEST_METRICS hit{};
    BOOL tail, inside;
    if (!offset || !trailing || !std::isfinite(x) || !std::isfinite(y) || !rich.create(text,len,runs,count,width) ||
        FAILED(rich.layout->HitTestPoint(x,y,&tail,&inside,&hit)) || hit.textPosition >= rich.bytes.size()) return 0;
    *offset = rich.bytes[hit.textPosition];
    *trailing = tail != FALSE;
    return 1;
} catch (...) { return 0; }

int32_t kova_dwrite_rich_caret_rect(const char* text, size_t len, const KovaTextRunC* runs, size_t count,
        float width, uint32_t offset, float* x, float* y, float* height) try {
    RichLayout rich;
    DWRITE_HIT_TEST_METRICS hit{};
    UINT32 pos;
    if (!x || !y || !height || !rich.create(text,len,runs,count,width) || !rich.position(offset,pos) ||
        FAILED(rich.layout->HitTestTextPosition(pos,FALSE,x,y,&hit))) return 0;
    *height = hit.height;
    return 1;
} catch (...) { return 0; }

uint64_t kova_pal_image_register_bytes(const uint8_t* data, size_t len, UINT* w, UINT* h) try {
    return decode_image(data, len, nullptr, w, h);
} catch (...) { return 0; }

uint64_t kova_pal_image_register_file(const char* path, UINT* w, UINT* h) try {
    return decode_image(nullptr, 0, path, w, h);
} catch (...) { return 0; }

void kova_pal_image_release(uint64_t id) {
    std::lock_guard lock(registry_mutex);
    registry.erase(id);
}

extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) try {
    if (!rgba || !width || !height || width > stride / 4 || height > UINT32_MAX / stride ||
        (!anim_slots && slot_count) || (!tape_bytes && tape_len) || (!clip_rects && clip_count)) return false;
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
    ImageCache images;
    State st;
    std::vector<State> stack;
    std::vector<Mask> masks;
    std::vector<Segment> path;
    enum class Target { None, Fill, Stroke, Mask };
    Target active = Target::None;
    Reader r{tape_bytes, tape_len};
    rt->BeginDraw();
    Drawing drawing{rt.Get()};
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // Subpixel ClearType requires an opaque destination. This WIC target
    // preserves alpha and may subsequently be composited over any background.
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    while (r.left) {
        unsigned op, flags; float v[7]{};
        if (!command(r, op, flags, v, anim_slots, slot_count)) return false;
        // A mask's stops immediately follow its header. Push the layer once
        // its opacity brush is complete, before any enclosed drawing or save.
        if (!masks.empty() && masks.back().pending && op != 21) {
            auto opacity = masks.back().paint.make(rt.Get(),Matrix::Identity());
            rt->SetTransform(Matrix::Identity());
            if (!opacity || !drawing.layer(nullptr,opacity.Get())) return false;
            st.depth = drawing.layers.size();
            masks.back().pending = false;
            active = Target::None;
            rt->SetTransform(st.transform);
        }
        switch (op) {
        case 0: path.clear(); break;
        case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: {
            Segment s{op,st.transform};
            std::copy_n(v,7,s.v);
            path.push_back(s);
            break;
        }
        case 10:
            if (stack.size() >= 64) return false;
            stack.push_back(st); break;
        case 11:
            if (!masks.empty() && masks.back().saves == stack.size()) return false;
            if (!stack.empty()) {
                st = std::move(stack.back()); stack.pop_back();
                drawing.pop(st.depth);
            }
            break;
        case 12: st.transform = Matrix::Translation(v[0],v[1]) * st.transform; break;
        case 13: st.transform = Matrix::Rotation(v[0] * 57.2957795f) * st.transform; break;
        case 14: st.transform = Matrix::Scale(v[0],v[1]) * st.transform; break;
        case 15: st.transform = Matrix(v[0],v[1],v[2],v[3],v[4],v[5]) * st.transform; break;
        case 16: st.fill = Paint{color(v)}; break;
        case 17: st.stroke = Paint{color(v)}; break;
        case 18: st.line_width = std::max(0.f, v[0]); break;
        case 19: case 20:
            active = v[0] ? Target::Stroke : Target::Fill;
            (v[0] ? st.stroke : st.fill).gradient(op,v+1,st.transform);
            break;
        case 21: {
            if (active == Target::None) return false;
            auto& paint = active == Target::Mask ? masks.back().paint :
                          active == Target::Stroke ? st.stroke : st.fill;
            if (!paint.kind) return false;
            paint.stops.push_back({unit(v[0]),color(v+1)});
            break;
        }
        case 22: st.shadow = {color(v),v[4],v[5],std::max(0.f,v[6])}; break;
        case 23: {
            const bool axis = path.size()==1 && path.front().op==7 &&
                path.front().transform._12==0 && path.front().transform._21==0;
            if (axis || path.empty()) {
                D2D1_RECT_F rect{};
                if (axis) {
                    rt->SetTransform(path.front().transform);
                    rect = path.front().rectangle().rect;
                }
                drawing.layers.push_back({axis ? path.front().transform : st.transform,rect});
                drawing.push(drawing.layers.back());
            } else {
                ComPtr<ID2D1PathGeometry> clip;
                rt->SetTransform(Matrix::Identity());
                if (!geometry(factory.Get(),path,Matrix::Identity(),(flags&1)||v[0],clip) ||
                    !drawing.layer(clip.Get(),nullptr)) return false;
            }
            st.depth = drawing.layers.size();
            break;
        }
        case 24: case 25: {
            const bool stroke = op == 25;
            if (path.empty() || (stroke && !st.line_width)) break;
            Matrix inverse = st.transform;
            if (!inverse.Invert()) break;
            const bool simple = path.size()==1 && (path[0].op==7 || path[0].op==8) &&
                std::memcmp(&path[0].transform,&st.transform,sizeof(Matrix))==0;
            D2D1_ROUNDED_RECT rect{};
            ComPtr<ID2D1PathGeometry> shape;
            if (simple) rect = path[0].rectangle();
            else if (!geometry(factory.Get(),path,inverse,(flags&1)||v[0],shape)) return false;
            auto draw = [&](ID2D1Brush* b) {
                if (simple) {
                    if (stroke) rt->DrawRoundedRectangle(rect,b,st.line_width);
                    else rt->FillRoundedRectangle(rect,b);
                } else {
                    if (stroke) rt->DrawGeometry(shape.Get(),b,st.line_width);
                    else rt->FillGeometry(shape.Get(),b);
                }
            };
            const auto& sh = st.shadow;
            if (sh.color.a && sh.blur) {
                ComPtr<ID2D1RoundedRectangleGeometry> rounded;
                if (simple && FAILED(factory->CreateRoundedRectangleGeometry(rect,&rounded))) return false;
                ID2D1Geometry* silhouette = shape.Get();
                if (simple) silhouette = rounded.Get();
                if (!blurred_shadow(wic.Get(),factory.Get(),rt.Get(),silhouette,st.transform,
                                    stroke ? st.line_width : 0,sh)) return false;
                rt->SetTransform(st.transform);
            } else if (sh.color.a && (sh.dx || sh.dy)) {
                rt->SetTransform(st.transform * Matrix::Translation(sh.dx,sh.dy));
                brush->SetColor(sh.color);
                draw(brush.Get());
                rt->SetTransform(st.transform);
            }
            const auto& paint = stroke ? st.stroke : st.fill;
            if (paint.kind) {
                auto gradient = paint.make(rt.Get(),inverse);
                if (!gradient) return false;
                draw(gradient.Get());
            } else {
                brush->SetColor(paint.solid);
                draw(brush.Get());
            }
            break;
        }
        case 26: {
            uint32_t tl, fl; std::wstring text, family;
            if (!r.word(tl) || !r.word(fl) || !read_string(r,tl,text) || !read_string(r,fl,family)) return false;
            if (!tl || v[2] <= 0) break;
            if (!dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;
            std::wstring locale_w = current_locale_wide();
            ComPtr<IDWriteTextFormat> font; ComPtr<IDWriteTextLayout> layout;
            if (FAILED(dw->CreateTextFormat(family.empty() ? L"Segoe UI" : family.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, v[2], locale_w.c_str(), &font)) ||
                FAILED(font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP)) ||
                FAILED(dw->CreateTextLayout(text.data(), UINT32(text.size()), font.Get(), 1e6f, 1e6f, &layout))) return false;
            if (!locale_w.empty() && !text.empty()) (void)layout->SetLocaleName(locale_w.c_str(), {0, UINT32(text.size())});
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
            Matrix inverse = st.transform;
            if (!inverse.Invert()) break;
            auto textBrush = st.fill.make(rt.Get(),inverse);
            if (!textBrush) return false;
            rt->DrawTextLayout({v[0],v[1]-line.baseline}, layout.Get(), textBrush.Get()); break;
        }
        case 27: {
            uint32_t len; if (!r.word(len)) return false;
            if (!len) break;
            auto data = r.take(len); ComPtr<ID2D1PathGeometry> path;
            if (!data || !outline(factory.Get(), {data,len}, path.GetAddressOf())) return false;
            rt->SetTransform(Matrix::Translation(v[0],v[1]) * st.transform);
            brush->SetColor(color(v+2));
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
        case 32: case 33:
            if (!material(r,factory.Get(),drawing,st.transform,v,op==33)) return false;
            break;
        case 35:
            if (!images.draw(r, factory.Get(), rt.Get(), v)) return false;
            break;
        case 34:
            if (!conic(r,rt.Get(),st.transform,v)) return false;
            break;
        case 29:
            if (masks.size() >= 16) return false;
            masks.push_back({st,stack.size()});
            masks.back().paint.gradient(19,v,st.transform);
            active = Target::Mask;
            break;
        case 30:
            if (masks.empty() || masks.back().saves != stack.size()) return false;
            st = std::move(masks.back().saved);
            masks.pop_back();
            drawing.pop(st.depth);
            active = Target::None;
            break;
        }
        rt->SetTransform(st.transform);
    }
    if (!masks.empty()) return false;
    drawing.pop(0);
    drawing.rt = nullptr;
    if (FAILED(rt->EndDraw())) return false;
    rt.Reset();
    if (FAILED(bitmap->CopyPixels(nullptr, width*4, UINT(pixels.size()*4), reinterpret_cast<BYTE*>(pixels.data())))) return false;
    // Commit only damaged pixels, after successful decoding and rasterization.
    write_damage(rgba, width, height, stride, pixels.data(), clip_rects, clip_count);
    return true;
} catch (...) { return false; }
#endif
