#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "canvas_replay.hpp"
#include "prepared_text_platform.hpp"
#include "wic_png.hpp"

#include <windows.h>
#include <objbase.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#ifdef DrawText
#undef DrawText
#endif
#if KOVA_UI_HAS_WEBP
#include <webp/decode.h>
#include <webp/encode.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace kova::ui {
namespace {

using namespace canvas_detail;

constexpr double kPi = std::numbers::pi;

template<class T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    explicit ComPtr(T* ptr) noexcept : ptr_(ptr) {}
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            if (other.ptr_) other.ptr_->AddRef();
            reset();
            ptr_ = other.ptr_;
        }
        return *this;
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void reset(T* ptr = nullptr) noexcept {
        if (ptr_) ptr_->Release();
        ptr_ = ptr;
    }
    T* get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    T** put() noexcept {
        reset();
        return &ptr_;
    }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    T* ptr_ = nullptr;
};

void check_hr(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(what);
}

struct ComThreadGuard {
    bool initialized = false;
    ComThreadGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~ComThreadGuard() {
        if (initialized) CoUninitialize();
    }
};

void ensure_com() noexcept {
    thread_local ComThreadGuard guard;
    (void)guard;
}

ID2D1Factory1* d2d_factory() {
    ensure_com();
    static std::once_flag flag;
    static ID2D1Factory1* factory = nullptr;
    static HRESULT init_hr = S_OK;
    std::call_once(flag, [] {
        D2D1_FACTORY_OPTIONS opts{};
        init_hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory1),
                                    &opts, reinterpret_cast<void**>(&factory));
    });
    check_hr(init_hr, "D2D1CreateFactory failed");
    return factory;
}

IDWriteFactory* dwrite_factory() {
    ensure_com();
    static std::once_flag flag;
    static IDWriteFactory* factory = nullptr;
    static HRESULT init_hr = S_OK;
    std::call_once(flag, [] {
        init_hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                      reinterpret_cast<IUnknown**>(&factory));
    });
    check_hr(init_hr, "DWriteCreateFactory failed");
    return factory;
}

IWICImagingFactory* wic_factory() {
    ensure_com();
    thread_local ComPtr<IWICImagingFactory> factory;
    if (!factory) {
        const HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_PPV_ARGS(factory.put()));
        check_hr(hr, "CoCreateInstance(CLSID_WICImagingFactory) failed");
    }
    return factory.get();
}

std::wstring utf8_to_wide(std::string_view text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<size_t>(INT_MAX))
        throw std::length_error("canvas text is too long");
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                      nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::wstring resolve_family_wide(std::string_view family) {
    if (family.empty() || family == "sans-serif" || family == "system-ui" ||
        family == "ui-sans-serif" || family == "ui-rounded") {
        return L"Segoe UI";
    }
    if (family == "monospace" || family == "ui-monospace") return L"Consolas";
    if (family == "serif" || family == "ui-serif") return L"Georgia";
    return utf8_to_wide(family);
}

void validate_size(int width, int height) {
    if (width <= 0 || height <= 0) throw std::invalid_argument("canvas size must be positive");
}

float resolve_slot(uint32_t id, AnimSnapshot slots) {
    if (id == 0 || id > slots.size()) throw std::out_of_range("canvas animation slot");
    const float value = slots[id - 1];
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    return value;
}

struct Matrix {
    double xx = 1, yx = 0, xy = 0, yy = 1, x0 = 0, y0 = 0;

    static Matrix identity() noexcept { return {}; }
    static Matrix translate(double tx, double ty) noexcept { return {1, 0, 0, 1, tx, ty}; }
    static Matrix scale(double sx, double sy) noexcept { return {sx, 0, 0, sy, 0, 0}; }
    static Matrix rotate(double rad) noexcept {
        const double c = std::cos(rad), s = std::sin(rad);
        return {c, s, -s, c, 0, 0};
    }

    // Matches cairo_matrix_multiply(&out, &a, &b): applies a then b.
    static Matrix multiply(const Matrix& a, const Matrix& b) noexcept {
        return {
            a.xx * b.xx + a.yx * b.xy,
            a.xx * b.yx + a.yx * b.yy,
            a.xy * b.xx + a.yy * b.xy,
            a.xy * b.yx + a.yy * b.yy,
            a.x0 * b.xx + a.y0 * b.xy + b.x0,
            a.x0 * b.yx + a.y0 * b.yy + b.y0,
        };
    }

    bool invert(Matrix& inv) const noexcept {
        const double det = xx * yy - yx * xy;
        if (det == 0.0 || !std::isfinite(det)) return false;
        const double inv_det = 1.0 / det;
        inv.xx = yy * inv_det;
        inv.yx = -yx * inv_det;
        inv.xy = -xy * inv_det;
        inv.yy = xx * inv_det;
        inv.x0 = (xy * y0 - yy * x0) * inv_det;
        inv.y0 = (yx * x0 - xx * y0) * inv_det;
        return std::isfinite(inv.xx) && std::isfinite(inv.xy) && std::isfinite(inv.yx) &&
               std::isfinite(inv.yy) && std::isfinite(inv.x0) && std::isfinite(inv.y0);
    }

    void transform_point(double& x, double& y) const noexcept {
        const double nx = xx * x + xy * y + x0;
        const double ny = yx * x + yy * y + y0;
        x = nx;
        y = ny;
    }

    D2D1_MATRIX_3X2_F to_d2d() const noexcept {
        return D2D1::Matrix3x2F(static_cast<FLOAT>(xx), static_cast<FLOAT>(yx),
                                static_cast<FLOAT>(xy), static_cast<FLOAT>(yy),
                                static_cast<FLOAT>(x0), static_cast<FLOAT>(y0));
    }
};

struct Color {
    double r = 0, g = 0, b = 0, a = 1;
    D2D1_COLOR_F to_d2d() const noexcept {
        return D2D1::ColorF(static_cast<FLOAT>(r), static_cast<FLOAT>(g),
                            static_cast<FLOAT>(b), static_cast<FLOAT>(a));
    }
};

Color make_color(const double* v) noexcept {
    return {std::clamp(v[0], 0., 1.), std::clamp(v[1], 0., 1.),
            std::clamp(v[2], 0., 1.), std::clamp(v[3], 0., 1.)};
}

struct Shadow {
    Color color{0, 0, 0, 0};
    double x = 0, y = 0, blur = 0;
};

double shadow_radius(const Shadow& s) noexcept { return std::ceil(s.blur); }

Rect make_bounds(double x0, double y0, double x1, double y1) noexcept {
    return {static_cast<float>(x0), static_cast<float>(y0),
            static_cast<float>(std::max(0., x1 - x0)),
            static_cast<float>(std::max(0., y1 - y0))};
}

Rect rect_intersect(Rect a, Rect b) noexcept {
    return make_bounds(std::max(a.x, b.x), std::max(a.y, b.y),
                       std::min(double(a.x) + a.w, double(b.x) + b.w),
                       std::min(double(a.y) + a.h, double(b.y) + b.h));
}

Rect rect_unite(Rect a, Rect b) noexcept {
    return make_bounds(std::min(a.x, b.x), std::min(a.y, b.y),
                       std::max(double(a.x) + a.w, double(b.x) + b.w),
                       std::max(double(a.y) + a.h, double(b.y) + b.h));
}

void push_damage_rect(std::vector<Rect>& damage, Rect rect) {
    if (rect.w <= 0 || rect.h <= 0) return;
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < damage.size();) {
            const auto overlap = rect_intersect(rect, damage[i]);
            if (overlap.w > 0 && overlap.h > 0) {
                rect = rect_unite(rect, damage[i]);
                damage[i] = damage.back();
                damage.pop_back();
                merged = true;
            } else {
                ++i;
            }
        }
    }
    damage.push_back(rect);
}

struct GradientStop {
    float position = 0;
    Color color{};
};

struct GradientSpec {
    enum class Kind { Linear, Radial };
    Kind kind = Kind::Linear;
    double x0 = 0, y0 = 0, r0 = 0;
    double x1 = 0, y1 = 0, r1 = 0;
    std::vector<GradientStop> stops;
};

struct PaintStyle {
    Color color{0, 0, 0, 1};
    std::shared_ptr<GradientSpec> gradient;
    Matrix gradient_transform{};
    bool changed = false;
};

// Device-space double-precision path representation matching Cairo's path model.
class DevicePath {
public:
    enum class Verb : uint8_t { MoveTo, LineTo, CubicTo, Close };

    struct Point {
        double x = 0, y = 0;
    };

    void clear() noexcept {
        verbs_.clear();
        pts_.clear();
        has_current_ = false;
        has_subpath_ = false;
    }

    bool empty() const noexcept { return verbs_.empty(); }
    bool has_current() const noexcept { return has_current_; }
    Point current_device() const noexcept { return current_; }

    size_t non_move_segment_count() const noexcept {
        size_t n = 0;
        for (const auto v : verbs_) {
            if (v != Verb::MoveTo && v != Verb::Close) ++n;
        }
        return n;
    }

    bool current_user(const Matrix& ctm, double& x, double& y) const noexcept {
        if (!has_current_) return false;
        Matrix inv;
        if (!ctm.invert(inv)) return false;
        x = current_.x;
        y = current_.y;
        inv.transform_point(x, y);
        return true;
    }

    void move_to_device(double dx, double dy) {
        verbs_.push_back(Verb::MoveTo);
        pts_.push_back({dx, dy});
        current_ = {dx, dy};
        subpath_ = {dx, dy};
        has_current_ = true;
        has_subpath_ = true;
    }

    void line_to_device(double dx, double dy) {
        if (!has_current_) {
            move_to_device(dx, dy);
            return;
        }
        verbs_.push_back(Verb::LineTo);
        pts_.push_back({dx, dy});
        current_ = {dx, dy};
    }

    void cubic_to_device(double dx1, double dy1, double dx2, double dy2, double dx3, double dy3) {
        if (!has_current_) move_to_device(dx1, dy1);
        verbs_.push_back(Verb::CubicTo);
        pts_.push_back({dx1, dy1});
        pts_.push_back({dx2, dy2});
        pts_.push_back({dx3, dy3});
        current_ = {dx3, dy3};
    }

    void close_path() {
        if (!has_current_) return;
        verbs_.push_back(Verb::Close);
        if (has_subpath_) {
            current_ = subpath_;
            has_current_ = true;
        }
    }

    void move_to(const Matrix& ctm, double x, double y) {
        ctm.transform_point(x, y);
        move_to_device(x, y);
    }

    void line_to(const Matrix& ctm, double x, double y) {
        ctm.transform_point(x, y);
        line_to_device(x, y);
    }

    void quad_to(const Matrix& ctm, double cx, double cy, double x, double y) {
        double x0 = cx, y0 = cy;
        if (!current_user(ctm, x0, y0)) {
            move_to(ctm, cx, cy);
            x0 = cx;
            y0 = cy;
        }
        const double c1x = x0 + (cx - x0) * (2.0 / 3.0);
        const double c1y = y0 + (cy - y0) * (2.0 / 3.0);
        const double c2x = x + (cx - x) * (2.0 / 3.0);
        const double c2y = y + (cy - y) * (2.0 / 3.0);
        cubic_to(ctm, c1x, c1y, c2x, c2y, x, y);
    }

    void cubic_to(const Matrix& ctm, double x1, double y1, double x2, double y2, double x3, double y3) {
        ctm.transform_point(x1, y1);
        ctm.transform_point(x2, y2);
        ctm.transform_point(x3, y3);
        cubic_to_device(x1, y1, x2, y2, x3, y3);
    }

    void new_sub_path() noexcept {
        has_current_ = false;
        has_subpath_ = false;
    }

    void arc(const Matrix& ctm, double cx, double cy, double r, double start, double end, bool negative) {
        if (r < 0) return;
        if (!negative) {
            while (end < start) end += 2.0 * kPi;
        } else {
            while (end > start) end -= 2.0 * kPi;
        }
        const double total = end - start;
        const double sx = cx + r * std::cos(start);
        const double sy = cy + r * std::sin(start);
        if (!has_current_) move_to(ctm, sx, sy);
        else line_to(ctm, sx, sy);

        const int segments = std::max(1, static_cast<int>(std::ceil(std::abs(total) / (kPi * 0.5))));
        const double step = total / segments;
        const double k = (4.0 / 3.0) * std::tan(step * 0.25);
        double a0 = start;
        for (int i = 0; i < segments; ++i) {
            const double a1 = (i + 1 == segments) ? end : (a0 + step);
            const double c0 = std::cos(a0), s0 = std::sin(a0);
            const double c1 = std::cos(a1), s1 = std::sin(a1);
            const double p1x = cx + r * (c0 - k * s0);
            const double p1y = cy + r * (s0 + k * c0);
            const double p2x = cx + r * (c1 + k * s1);
            const double p2y = cy + r * (s1 - k * c1);
            const double p3x = cx + r * c1;
            const double p3y = cy + r * s1;
            cubic_to(ctm, p1x, p1y, p2x, p2y, p3x, p3y);
            a0 = a1;
        }
    }

    void arc_to(const Matrix& ctm, double x1, double y1, double x2, double y2, double radius) {
        double x0 = 0, y0 = 0;
        if (!current_user(ctm, x0, y0)) {
            move_to(ctm, x1, y1);
            return;
        }
        double ux = x0 - x1, uy = y0 - y1, vx = x2 - x1, vy = y2 - y1;
        const double ulen = std::hypot(ux, uy), vlen = std::hypot(vx, vy);
        if (ulen == 0 || vlen == 0 || radius <= 0) {
            line_to(ctm, x1, y1);
            return;
        }
        ux /= ulen;
        uy /= ulen;
        vx /= vlen;
        vy /= vlen;
        const double cross = ux * vy - uy * vx;
        if (std::abs(cross) < 1e-12) {
            line_to(ctm, x1, y1);
            return;
        }
        const double distance = radius * (1.0 + ux * vx + uy * vy) / std::abs(cross);
        const double direction = std::copysign(1.0, cross);
        const double cx = x1 + ux * distance - direction * uy * radius;
        const double cy = y1 + uy * distance + direction * ux * radius;
        const double start = std::atan2(-direction * ux, direction * uy);
        const double end = std::atan2(direction * vx, -direction * vy);
        arc(ctm, cx, cy, radius, start, end, !(cross < 0));
    }

    void ellipse_to(const Matrix& ctm, double rx, double ry, double rotation,
                    bool large, bool sweep, double x2, double y2) {
        double x1 = 0, y1 = 0;
        if (!current_user(ctm, x1, y1)) {
            x1 = 0;
            y1 = 0;
        }
        if (x1 == x2 && y1 == y2) return;
        if (rx == 0 || ry == 0) {
            line_to(ctm, x2, y2);
            return;
        }
        const double cosine = std::cos(rotation), sine = std::sin(rotation);
        const double dx = (x1 - x2) * 0.5, dy = (y1 - y2) * 0.5;
        double x = (cosine * dx + sine * dy) / rx;
        double y = (-sine * dx + cosine * dy) / ry;
        double length = std::hypot(x, y);
        if (length == 0) {
            double tx = x2, ty = y2;
            ctm.transform_point(tx, ty);
            current_ = {tx, ty};
            has_current_ = true;
            return;
        }
        if (length > 1.0) {
            rx *= length;
            ry *= length;
            x /= length;
            y /= length;
            length = 1.0;
        }
        const double direction = (large == sweep) ? -1.0 : 1.0;
        const double factor = direction * std::sqrt(std::max(0.0, 1.0 - length * length));
        const double u = factor * (y / length), v = -factor * (x / length);
        const double cx = cosine * rx * u - sine * ry * v + (x1 + x2) * 0.5;
        const double cy = sine * rx * u + cosine * ry * v + (y1 + y2) * 0.5;
        const double start = std::atan2(y - v, x - u);
        const double end = std::atan2(-y - v, -x - u);
        Matrix ell = Matrix::multiply(Matrix::scale(rx, ry), Matrix::rotate(rotation));
        ell = Matrix::multiply(ell, Matrix::translate(cx, cy));
        ell = Matrix::multiply(ell, ctm);
        arc(ell, 0, 0, 1.0, start, end, !sweep);
        double tx = x2, ty = y2;
        ctm.transform_point(tx, ty);
        current_ = {tx, ty};
        has_current_ = true;
    }

    void rect(const Matrix& ctm, double x, double y, double w, double h) {
        move_to(ctm, x, y);
        line_to(ctm, x + w, y);
        line_to(ctm, x + w, y + h);
        line_to(ctm, x, y + h);
        close_path();
    }

    void rounded_rect(const Matrix& ctm, double x, double y, double w, double h, double r) {
        r = std::clamp(r, 0., std::min(std::abs(w), std::abs(h)) * 0.5);
        if (r == 0.0) {
            rect(ctm, x, y, w, h);
            return;
        }
        const double sx = std::copysign(1.0, w);
        const double sy = std::copysign(1.0, h);
        const double aw = std::abs(w), ah = std::abs(h);
        Matrix local = Matrix::multiply(Matrix::scale(sx, sy), Matrix::translate(x, y));
        local = Matrix::multiply(local, ctm);
        new_sub_path();
        arc(local, aw - r, r, r, -kPi * 0.5, 0.0, false);
        arc(local, aw - r, ah - r, r, 0.0, kPi * 0.5, false);
        arc(local, r, ah - r, r, kPi * 0.5, kPi, false);
        arc(local, r, r, r, kPi, 1.5 * kPi, false);
        close_path();
    }

    ComPtr<ID2D1PathGeometry> to_d2d_geometry(ID2D1Factory1* factory, D2D1_FILL_MODE fill_mode,
                                              const Matrix* post_transform = nullptr) const {
        ComPtr<ID2D1PathGeometry> geom;
        check_hr(factory->CreatePathGeometry(geom.put()), "CreatePathGeometry failed");
        ComPtr<ID2D1GeometrySink> sink;
        check_hr(geom->Open(sink.put()), "ID2D1PathGeometry::Open failed");
        sink->SetFillMode(fill_mode);

        auto pt = [&](const Point& p) -> D2D1_POINT_2F {
            double x = p.x, y = p.y;
            if (post_transform) post_transform->transform_point(x, y);
            return D2D1::Point2F(static_cast<FLOAT>(x), static_cast<FLOAT>(y));
        };

        size_t pi = 0;
        bool open = false;
        for (const auto v : verbs_) {
            switch (v) {
            case Verb::MoveTo:
                if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->BeginFigure(pt(pts_[pi++]), D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                break;
            case Verb::LineTo:
                if (!open) {
                    sink->BeginFigure(pt(pts_[pi++]), D2D1_FIGURE_BEGIN_FILLED);
                    open = true;
                } else {
                    sink->AddLine(pt(pts_[pi++]));
                }
                break;
            case Verb::CubicTo: {
                const auto p1 = pt(pts_[pi++]);
                const auto p2 = pt(pts_[pi++]);
                const auto p3 = pt(pts_[pi++]);
                if (!open) {
                    sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                    open = true;
                }
                sink->AddBezier(D2D1::BezierSegment(p1, p2, p3));
                break;
            }
            case Verb::Close:
                if (open) {
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    open = false;
                }
                break;
            }
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
        check_hr(sink->Close(), "ID2D1GeometrySink::Close failed");
        return geom;
    }

private:
    std::vector<Verb> verbs_;
    std::vector<Point> pts_;
    Point current_{};
    Point subpath_{};
    bool has_current_ = false;
    bool has_subpath_ = false;
};

// DirectWrite outline sink that appends into a DevicePath under a given CTM.
class DevicePathOutlineSink final : public ID2D1SimplifiedGeometrySink {
public:
    DevicePathOutlineSink(DevicePath& path, const Matrix& ctm) noexcept : path_(path), ctm_(ctm) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID2D1SimplifiedGeometrySink)) {
            *ppv = static_cast<ID2D1SimplifiedGeometrySink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }

    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) noexcept override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) noexcept override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F start, D2D1_FIGURE_BEGIN) noexcept override {
        path_.move_to(ctm_, start.x, start.y);
    }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* pts, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i) path_.line_to(ctm_, pts[i].x, pts[i].y);
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* segs, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i) {
            path_.cubic_to(ctm_, segs[i].point1.x, segs[i].point1.y,
                           segs[i].point2.x, segs[i].point2.y,
                           segs[i].point3.x, segs[i].point3.y);
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) noexcept override {
        if (end == D2D1_FIGURE_END_CLOSED) path_.close_path();
    }
    HRESULT STDMETHODCALLTYPE Close() noexcept override { return S_OK; }

private:
    DevicePath& path_;
    Matrix ctm_;
    ULONG refs_ = 1;
};

// DirectWrite outline sink into TextOutline (for prepared_text sim grapheme outlines).
class TextOutlineSink final : public ID2D1SimplifiedGeometrySink {
public:
    TextOutlineSink(TextOutline& out, float ox, float oy, float sx) noexcept
        : out_(out), ox_(ox), oy_(oy), sx_(sx) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID2D1SimplifiedGeometrySink)) {
            *ppv = static_cast<ID2D1SimplifiedGeometrySink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }

    void STDMETHODCALLTYPE SetFillMode(D2D1_FILL_MODE) noexcept override {}
    void STDMETHODCALLTYPE SetSegmentFlags(D2D1_PATH_SEGMENT) noexcept override {}
    void STDMETHODCALLTYPE BeginFigure(D2D1_POINT_2F start, D2D1_FIGURE_BEGIN) noexcept override {
        out_.elements.push_back({TextOutlineVerb::Move, {ox_ + start.x * sx_, oy_ + start.y}});
    }
    void STDMETHODCALLTYPE AddLines(const D2D1_POINT_2F* pts, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i) {
            out_.elements.push_back({TextOutlineVerb::Line, {ox_ + pts[i].x * sx_, oy_ + pts[i].y}});
        }
    }
    void STDMETHODCALLTYPE AddBeziers(const D2D1_BEZIER_SEGMENT* segs, UINT32 count) noexcept override {
        for (UINT32 i = 0; i < count; ++i) {
            out_.elements.push_back({TextOutlineVerb::Cubic, {
                ox_ + segs[i].point1.x * sx_, oy_ + segs[i].point1.y,
                ox_ + segs[i].point2.x * sx_, oy_ + segs[i].point2.y,
                ox_ + segs[i].point3.x * sx_, oy_ + segs[i].point3.y,
            }});
        }
    }
    void STDMETHODCALLTYPE EndFigure(D2D1_FIGURE_END end) noexcept override {
        if (end == D2D1_FIGURE_END_CLOSED) out_.elements.push_back({TextOutlineVerb::Close, {}});
    }
    HRESULT STDMETHODCALLTYPE Close() noexcept override { return S_OK; }

private:
    TextOutline& out_;
    float ox_, oy_, sx_;
    ULONG refs_ = 1;
};

float max_digit_advance_dwrite(IDWriteFontFace* face, float em_size) noexcept {
    DWRITE_FONT_METRICS fm{};
    face->GetMetrics(&fm);
    if (fm.designUnitsPerEm == 0) return 0.0f;
    const float scale = em_size / static_cast<float>(fm.designUnitsPerEm);
    UINT32 cps[10]{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};
    UINT16 glyphs[10]{};
    if (FAILED(face->GetGlyphIndices(cps, 10, glyphs))) return 0.0f;
    DWRITE_GLYPH_METRICS gm[10]{};
    if (FAILED(face->GetDesignGlyphMetrics(glyphs, 10, gm, FALSE))) return 0.0f;
    float widest = 0.0f;
    for (int i = 0; i < 10; ++i) widest = std::max(widest, static_cast<float>(gm[i].advanceWidth) * scale);
    return widest;
}

class CanvasTextOutlineRenderer final : public IDWriteTextRenderer {
public:
    CanvasTextOutlineRenderer(DevicePath* path, const Matrix& ctm, double ox, double oy,
                              const std::wstring& utf16, bool tabular) noexcept
        : path_(path), ctm_(ctm), ox_(ox), oy_(oy), utf16_(utf16), tabular_(tabular) {}

    double extra_width = 0.0;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *ppv = static_cast<IDWriteTextRenderer*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }

    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* is_disabled) noexcept override {
        *is_disabled = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) noexcept override {
        *m = {1, 0, 0, 1, 0, 0};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* ppd) noexcept override {
        *ppd = 1.0f;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT bx, FLOAT by, DWRITE_MEASURING_MODE,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION* desc,
                                           IUnknown*) noexcept override {
        if (!run || !run->fontFace || run->glyphCount == 0) return S_OK;
        std::vector<FLOAT> advances;
        std::vector<DWRITE_GLYPH_OFFSET> offsets;
        const FLOAT* adv_ptr = run->glyphAdvances;
        const DWRITE_GLYPH_OFFSET* off_ptr = run->glyphOffsets;
        const double run_x_offset = extra_width;

        if (tabular_ && desc && desc->clusterMap && run->glyphAdvances) {
            float digit_cell = -1.0f;
            for (UINT32 g = 0; g < run->glyphCount; ++g) {
                bool is_digit = false;
                for (UINT32 t = 0; t < desc->stringLength; ++t) {
                    if (desc->clusterMap[t] == g) {
                        const UINT32 idx = desc->textPosition + t;
                        if (idx < utf16_.size() && utf16_[idx] >= L'0' && utf16_[idx] <= L'9') {
                            is_digit = true;
                        }
                        break;
                    }
                }
                if (!is_digit) continue;
                if (digit_cell < 0.0f) digit_cell = max_digit_advance_dwrite(run->fontFace, run->fontEmSize);
                const float pad = digit_cell - run->glyphAdvances[g];
                if (pad > 1e-4f) {
                    if (advances.empty()) {
                        advances.assign(run->glyphAdvances, run->glyphAdvances + run->glyphCount);
                        if (run->glyphOffsets) {
                            offsets.assign(run->glyphOffsets, run->glyphOffsets + run->glyphCount);
                        } else {
                            offsets.assign(run->glyphCount, DWRITE_GLYPH_OFFSET{0, 0});
                        }
                    }
                    advances[g] += pad;
                    offsets[g].advanceOffset += pad * 0.5f;
                    extra_width += pad;
                }
            }
            if (!advances.empty()) {
                adv_ptr = advances.data();
                off_ptr = offsets.data();
            }
        }

        if (path_) {
            const Matrix run_ctm = Matrix::multiply(
                Matrix::translate(ox_ + bx + run_x_offset, oy_ + by), ctm_);
            DevicePathOutlineSink sink(*path_, run_ctm);
            (void)run->fontFace->GetGlyphRunOutline(
                run->fontEmSize, run->glyphIndices, adv_ptr, off_ptr, run->glyphCount,
                run->isSideways, (run->bidiLevel & 1) != 0, &sink);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*,
                                            IUnknown*) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*,
                                                IUnknown*) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL,
                                               IUnknown*) noexcept override { return S_OK; }

private:
    DevicePath* path_;
    Matrix ctm_;
    double ox_, oy_;
    const std::wstring& utf16_;
    bool tabular_;
    ULONG refs_ = 1;
};

struct DWriteTextLayoutInfo {
    ComPtr<IDWriteTextLayout> layout;
    std::wstring utf16;
    float width = 0;
    float ascent = 0;
    float descent = 0;
    float baseline = 0;
};

DWriteTextLayoutInfo make_dwrite_text_layout(std::string_view text, std::string_view family,
                                             double size, bool tabular_nums) {
    DWriteTextLayoutInfo info;
    info.utf16 = utf8_to_wide(text);
    const auto wfamily = resolve_family_wide(family);
    auto* dw = dwrite_factory();
    ComPtr<IDWriteTextFormat> fmt;
    check_hr(dw->CreateTextFormat(wfamily.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                  static_cast<FLOAT>(size), L"", fmt.put()),
             "IDWriteFactory::CreateTextFormat failed");
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    constexpr float unbounded = std::numeric_limits<float>::max();
    check_hr(dw->CreateTextLayout(info.utf16.c_str(), static_cast<UINT32>(info.utf16.size()),
                                  fmt.get(), unbounded, unbounded, info.layout.put()),
             "IDWriteFactory::CreateTextLayout failed");
    if (tabular_nums && !info.utf16.empty()) {
        ComPtr<IDWriteTypography> typo;
        check_hr(dw->CreateTypography(typo.put()), "CreateTypography failed");
        typo->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
        info.layout->SetTypography(typo.get(), {0, static_cast<UINT32>(info.utf16.size())});
    }
    DWRITE_TEXT_METRICS tm{};
    check_hr(info.layout->GetMetrics(&tm), "IDWriteTextLayout::GetMetrics failed");
    info.width = tm.widthIncludingTrailingWhitespace;
    DWRITE_LINE_METRICS lm{};
    UINT32 line_count = 0;
    if (SUCCEEDED(info.layout->GetLineMetrics(&lm, 1, &line_count)) && line_count > 0) {
        info.baseline = lm.baseline;
        info.ascent = lm.baseline;
        info.descent = std::max(0.0f, lm.height - lm.baseline);
    } else {
        info.baseline = tm.height * 0.8f;
        info.ascent = info.baseline;
        info.descent = std::max(0.0f, tm.height - info.baseline);
    }
    return info;
}

uint64_t hash_bitmap_bytes(CanvasFrame payload) noexcept {
    uint64_t h = 14695981039346656037ull ^ payload.size();
    const auto* p = reinterpret_cast<const uint8_t*>(payload.data());
    const size_t n = payload.size();
    const size_t step = n > 4096 ? (n / 256) & ~size_t{7} : 8;
    for (size_t i = 0; i + 8 <= n; i += step ? step : 8) {
        uint64_t word = 0;
        std::memcpy(&word, p + i, sizeof(word));
        h = (h ^ word) * 1099511628211ull;
    }
    return h;
}

const std::vector<uint8_t>& premultiplied_bgra_bitmap(const CanvasCommand& cmd) {
    struct CachedBitmap {
        uint32_t width = 0, height = 0;
        uint64_t hash = 0;
        std::vector<std::byte> raw;
        std::vector<uint8_t> pbgra;
    };
    thread_local CachedBitmap cache;
    const uint64_t h = hash_bitmap_bytes(cmd.payload);
    if (!cache.pbgra.empty() && cache.width == cmd.bitmap_width && cache.height == cmd.bitmap_height &&
        cache.hash == h && cache.raw.size() == cmd.payload.size() &&
        std::memcmp(cache.raw.data(), cmd.payload.data(), cmd.payload.size()) == 0) {
        return cache.pbgra;
    }
    const size_t pixels = static_cast<size_t>(cmd.bitmap_width) * cmd.bitmap_height;
    std::vector<uint8_t> pbgra(pixels * 4);
    const auto* src = reinterpret_cast<const uint8_t*>(cmd.payload.data());
    for (size_t i = 0; i < pixels; ++i) {
        const uint8_t r = src[i * 4 + 0];
        const uint8_t g = src[i * 4 + 1];
        const uint8_t b = src[i * 4 + 2];
        const uint8_t a = src[i * 4 + 3];
        if (a == 255u) {
            pbgra[i * 4 + 0] = b;
            pbgra[i * 4 + 1] = g;
            pbgra[i * 4 + 2] = r;
            pbgra[i * 4 + 3] = 255u;
        } else if (a == 0u) {
            pbgra[i * 4 + 0] = pbgra[i * 4 + 1] = pbgra[i * 4 + 2] = pbgra[i * 4 + 3] = 0;
        } else {
            pbgra[i * 4 + 0] = static_cast<uint8_t>((uint32_t{b} * a + 127u) / 255u);
            pbgra[i * 4 + 1] = static_cast<uint8_t>((uint32_t{g} * a + 127u) / 255u);
            pbgra[i * 4 + 2] = static_cast<uint8_t>((uint32_t{r} * a + 127u) / 255u);
            pbgra[i * 4 + 3] = a;
        }
    }
    cache.width = cmd.bitmap_width;
    cache.height = cmd.bitmap_height;
    cache.hash = h;
    if (cmd.payload.size() <= 1024 * 1024) {
        cache.raw.assign(cmd.payload.begin(), cmd.payload.end());
    } else {
        cache.raw.clear();
    }
    cache.pbgra = std::move(pbgra);
    return cache.pbgra;
}

RgbaPixel read_pbgra_pixel(const uint8_t* px) noexcept {
    const unsigned a = px[3];
    if (a == 0) return {};
    if (a == 255u) return {px[2], px[1], px[0], 255u};
    const auto unpremul = [a](unsigned c) -> uint8_t {
        return static_cast<uint8_t>(std::min(255u, (c * 255u + a / 2u) / a));
    };
    return {unpremul(px[2]), unpremul(px[1]), unpremul(px[0]), static_cast<uint8_t>(a)};
}

void blur_row_horizontal(uint8_t* row, size_t w, size_t reach, uint64_t count, std::span<uint8_t> scratch) {
    const uint64_t half = count / 2;
    uint64_t sum = 0;
    const size_t preload = std::min(w, reach);
    for (size_t x = 0; x < preload; ++x) sum += row[x];
    for (size_t x = 0; x < w; ++x) {
        if (x + reach < w) sum += row[x + reach];
        scratch[x] = static_cast<uint8_t>((sum + half) / count);
        if (x >= reach) sum -= row[x - reach];
    }
    std::memcpy(row, scratch.data(), w);
}

void blur_mask_a8(uint8_t* pixels, size_t w, size_t h, size_t stride, int radius) {
    if (radius <= 0 || w == 0 || h == 0) return;
    const size_t reach = static_cast<size_t>(radius);
    const uint64_t count = 2ull * reach + 1ull;
    const uint64_t half = count / 2ull;

    std::vector<uint8_t> line(w);
    for (size_t y = 0; y < h; ++y) {
        blur_row_horizontal(pixels + y * stride, w, reach, count, line);
    }

    std::vector<uint64_t> col_sums(w, 0);
    const size_t preload_rows = std::min(h, reach);
    for (size_t y = 0; y < preload_rows; ++y) {
        const uint8_t* src = pixels + y * stride;
        for (size_t x = 0; x < w; ++x) col_sums[x] += src[x];
    }

    std::vector<uint8_t> ring(reach * w);
    for (size_t y = 0; y < h; ++y) {
        uint8_t* cur = pixels + y * stride;
        uint8_t* ring_slot = ring.data() + (y % reach) * w;
        if (y + reach < h) {
            const uint8_t* add_row = pixels + (y + reach) * stride;
            if (y >= reach) {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x] + add_row[x];
                    const uint8_t orig = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s - ring_slot[x];
                    ring_slot[x] = orig;
                }
            } else {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x] + add_row[x];
                    ring_slot[x] = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s;
                }
            }
        } else {
            if (y >= reach) {
                for (size_t x = 0; x < w; ++x) {
                    const uint64_t s = col_sums[x];
                    const uint8_t orig = cur[x];
                    cur[x] = static_cast<uint8_t>((s + half) / count);
                    col_sums[x] = s - ring_slot[x];
                    ring_slot[x] = orig;
                }
            } else {
                for (size_t x = 0; x < w; ++x) {
                    ring_slot[x] = cur[x];
                    cur[x] = static_cast<uint8_t>((col_sums[x] + half) / count);
                }
            }
        }
    }
}

ComPtr<ID2D1Brush> make_d2d_brush(ID2D1RenderTarget* rt, const PaintStyle& paint,
                                  const Matrix& extra_translate = Matrix::identity()) {
    if (!paint.gradient) {
        ComPtr<ID2D1SolidColorBrush> solid;
        check_hr(rt->CreateSolidColorBrush(paint.color.to_d2d(), solid.put()),
                 "CreateSolidColorBrush failed");
        return ComPtr<ID2D1Brush>(static_cast<ID2D1Brush*>(solid.get()) ? (solid->AddRef(), static_cast<ID2D1Brush*>(solid.get())) : nullptr);
    }
    const auto& g = *paint.gradient;
    std::vector<D2D1_GRADIENT_STOP> stops;
    stops.reserve(std::max<size_t>(1, g.stops.size()));
    for (const auto& s : g.stops) {
        stops.push_back({s.position, s.color.to_d2d()});
    }
    if (stops.empty()) {
        stops.push_back({0.0f, D2D1::ColorF(0, 0, 0, 0)});
    }
    ComPtr<ID2D1GradientStopCollection> coll;
    check_hr(rt->CreateGradientStopCollection(stops.data(), static_cast<UINT32>(stops.size()),
                                              D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put()),
             "CreateGradientStopCollection failed");
    const Matrix xf = Matrix::multiply(paint.gradient_transform, extra_translate);
    if (g.kind == GradientSpec::Kind::Linear) {
        ComPtr<ID2D1LinearGradientBrush> lg;
        check_hr(rt->CreateLinearGradientBrush(
                     D2D1::LinearGradientBrushProperties(
                         D2D1::Point2F(static_cast<FLOAT>(g.x0), static_cast<FLOAT>(g.y0)),
                         D2D1::Point2F(static_cast<FLOAT>(g.x1), static_cast<FLOAT>(g.y1))),
                     D2D1::BrushProperties(1.0f, xf.to_d2d()), coll.get(), lg.put()),
                 "CreateLinearGradientBrush failed");
        lg->AddRef();
        return ComPtr<ID2D1Brush>(lg.get());
    }
    ComPtr<ID2D1RadialGradientBrush> rg;
    check_hr(rt->CreateRadialGradientBrush(
                 D2D1::RadialGradientBrushProperties(
                     D2D1::Point2F(static_cast<FLOAT>(g.x1), static_cast<FLOAT>(g.y1)),
                     D2D1::Point2F(static_cast<FLOAT>(g.x0 - g.x1), static_cast<FLOAT>(g.y0 - g.y1)),
                     static_cast<FLOAT>(g.r1), static_cast<FLOAT>(g.r1)),
                 D2D1::BrushProperties(1.0f, xf.to_d2d()), coll.get(), rg.put()),
             "CreateRadialGradientBrush failed");
    rg->AddRef();
    return ComPtr<ID2D1Brush>(rg.get());
}

ComPtr<IWICBitmap> create_wic_pbgra(uint32_t width, uint32_t height) {
    ComPtr<IWICBitmap> bmp;
    check_hr(wic_factory()->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA,
                                         WICBitmapCacheOnDemand, bmp.put()),
             "IWICImagingFactory::CreateBitmap failed");
    return bmp;
}

ComPtr<ID2D1RenderTarget> create_wic_rt(IWICBitmap* bmp) {
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    check_hr(d2d_factory()->CreateWicBitmapRenderTarget(bmp, props, rt.put()),
             "CreateWicBitmapRenderTarget failed");
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    return rt;
}

struct ReplayState {
    PaintStyle fill, stroke;
    Shadow shadow;
    Matrix transform;
    double line_width = 1.0;
    Rect clip_bounds{0, 0, 0, 0};
    size_t clip_layer_count = 0;
    bool transform_valid = true;
    bool transform_changed = false;
    bool clip_changed = false;
    bool width_changed = false;
    bool shadow_changed = false;
};

struct MaskFrame {
    ReplayState saved;
    PaintStyle paint;
    size_t save_depth = 0;
    bool grouped = false;
    ComPtr<IWICBitmap> group_bmp;
    ComPtr<ID2D1RenderTarget> group_rt;
    ID2D1RenderTarget* parent_rt = nullptr;
    size_t parent_clip_depth = 0;
};

struct ReplayDrawInfo {
    bool stroke = false;
    bool changed = false;
    bool even_odd = false;
    Shadow shadow{};
    PaintStyle paint{};
    Matrix ctm{};
    double line_width = 1.0;
    const DevicePath* path = nullptr;
    const CanvasCommand* bitmap_cmd = nullptr;
    Rect bitmap_rect{};
};

Rect geometry_bounds(ID2D1Factory1* factory, const DevicePath& path, bool stroke,
                     const Matrix& ctm, double line_width, bool even_odd) {
    if (path.empty()) return {};
    const auto fm = even_odd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING;
    D2D1_RECT_F rc{};
    if (!stroke) {
        const auto geom = path.to_d2d_geometry(factory, fm);
        if (FAILED(geom->GetBounds(nullptr, &rc))) return {};
    } else {
        Matrix inv;
        if (!ctm.invert(inv)) return {};
        const auto user_geom = path.to_d2d_geometry(factory, fm, &inv);
        const auto d2d_m = ctm.to_d2d();
        if (FAILED(user_geom->GetWidenedBounds(static_cast<FLOAT>(line_width), nullptr, &d2d_m, 0.01f, &rc)))
            return {};
    }
    if (rc.left >= rc.right || rc.top >= rc.bottom) return {};
    return make_bounds(rc.left, rc.top, rc.right, rc.bottom);
}

void paint_d2d_shadow(ID2D1RenderTarget* rt, ID2D1Factory1* factory, const ReplayDrawInfo& info,
                      Rect clip_rect) {
    const auto& sh = info.shadow;
    if (sh.color.a <= 0.0 || clip_rect.w <= 0 || clip_rect.h <= 0) return;

    Rect shape{};
    if (info.bitmap_cmd) {
        std::array<double, 4> xs{info.bitmap_rect.x, info.bitmap_rect.x + info.bitmap_rect.w,
                                 info.bitmap_rect.x, info.bitmap_rect.x + info.bitmap_rect.w};
        std::array<double, 4> ys{info.bitmap_rect.y, info.bitmap_rect.y,
                                 info.bitmap_rect.y + info.bitmap_rect.h,
                                 info.bitmap_rect.y + info.bitmap_rect.h};
        for (size_t i = 0; i < 4; ++i) info.ctm.transform_point(xs[i], ys[i]);
        const auto [min_x, max_x] = std::minmax_element(xs.begin(), xs.end());
        const auto [min_y, max_y] = std::minmax_element(ys.begin(), ys.end());
        shape = make_bounds(*min_x, *min_y, *max_x, *max_y);
    } else if (info.path) {
        shape = geometry_bounds(factory, *info.path, info.stroke, info.ctm, info.line_width, info.even_odd);
    }
    if (shape.w <= 0 || shape.h <= 0) return;

    const double r = shadow_radius(sh);
    const double left = std::floor(std::max(double(clip_rect.x), shape.x + sh.x) - r - 1);
    const double top = std::floor(std::max(double(clip_rect.y), shape.y + sh.y) - r - 1);
    const double right = std::ceil(std::min(double(clip_rect.x) + clip_rect.w, shape.x + shape.w + sh.x) + r + 1);
    const double bottom = std::ceil(std::min(double(clip_rect.y) + clip_rect.h, shape.y + shape.h + sh.y) + r + 1);
    const double wd = right - left, hd = bottom - top;
    if (wd <= 0 || hd <= 0) return;
    if (std::max({wd, hd, r}) > std::numeric_limits<int>::max())
        throw std::length_error("canvas shadow exceeds raster limits");

    const uint32_t w = static_cast<uint32_t>(wd);
    const uint32_t h = static_cast<uint32_t>(hd);
    const auto mask_bmp = create_wic_pbgra(w, h);
    const auto mask_rt = create_wic_rt(mask_bmp.get());
    const Matrix shift = Matrix::translate(sh.x - left, sh.y - top);

    mask_rt->BeginDraw();
    mask_rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    if (info.bitmap_cmd) {
        const auto& pbgra = premultiplied_bgra_bitmap(*info.bitmap_cmd);
        ComPtr<ID2D1Bitmap> src_bmp;
        const D2D1_BITMAP_PROPERTIES bprops = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        check_hr(mask_rt->CreateBitmap(D2D1::SizeU(info.bitmap_cmd->bitmap_width, info.bitmap_cmd->bitmap_height),
                                       pbgra.data(), info.bitmap_cmd->bitmap_width * 4, bprops, src_bmp.put()),
                 "shadow CreateBitmap failed");
        const Matrix m = Matrix::multiply(info.ctm, shift);
        mask_rt->SetTransform(m.to_d2d());
        mask_rt->DrawBitmap(src_bmp.get(),
                            D2D1::RectF(info.bitmap_rect.x, info.bitmap_rect.y,
                                        info.bitmap_rect.x + info.bitmap_rect.w,
                                        info.bitmap_rect.y + info.bitmap_rect.h));
    } else if (info.path) {
        const auto fm = info.even_odd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING;
        const auto brush = make_d2d_brush(mask_rt.get(), info.paint, shift);
        if (!info.stroke) {
            const auto geom = info.path->to_d2d_geometry(factory, fm);
            mask_rt->SetTransform(shift.to_d2d());
            mask_rt->FillGeometry(geom.get(), brush.get());
        } else {
            Matrix inv;
            if (info.ctm.invert(inv)) {
                const auto user_geom = info.path->to_d2d_geometry(factory, fm, &inv);
                const Matrix m = Matrix::multiply(info.ctm, shift);
                mask_rt->SetTransform(m.to_d2d());
                mask_rt->DrawGeometry(user_geom.get(), brush.get(), static_cast<FLOAT>(info.line_width));
            }
        }
    }
    check_hr(mask_rt->EndDraw(), "shadow EndDraw failed");

    // Extract alpha channel, blur, and build premultiplied shadow bitmap.
    std::vector<uint8_t> alpha(static_cast<size_t>(w) * h);
    {
        WICRect lock_rect{0, 0, static_cast<INT>(w), static_cast<INT>(h)};
        ComPtr<IWICBitmapLock> lock;
        check_hr(mask_bmp->Lock(&lock_rect, WICBitmapLockRead, lock.put()), "shadow Lock failed");
        UINT stride = 0, buf_size = 0;
        BYTE* data = nullptr;
        check_hr(lock->GetStride(&stride), "shadow GetStride failed");
        check_hr(lock->GetDataPointer(&buf_size, &data), "shadow GetDataPointer failed");
        for (uint32_t y = 0; y < h; ++y) {
            const BYTE* row = data + static_cast<size_t>(y) * stride;
            uint8_t* dst = alpha.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) dst[x] = row[x * 4 + 3];
        }
    }
    if (r > 0) blur_mask_a8(alpha.data(), w, h, w, static_cast<int>(r));

    std::vector<uint8_t> colored(static_cast<size_t>(w) * h * 4);
    const double cr = sh.color.r, cg = sh.color.g, cb = sh.color.b, ca = sh.color.a;
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        const double a = (alpha[i] / 255.0) * ca;
        const uint8_t out_a = static_cast<uint8_t>(std::clamp(std::lround(a * 255.0), 0l, 255l));
        colored[i * 4 + 0] = static_cast<uint8_t>(std::clamp(std::lround(cb * a * 255.0), 0l, 255l));
        colored[i * 4 + 1] = static_cast<uint8_t>(std::clamp(std::lround(cg * a * 255.0), 0l, 255l));
        colored[i * 4 + 2] = static_cast<uint8_t>(std::clamp(std::lround(cr * a * 255.0), 0l, 255l));
        colored[i * 4 + 3] = out_a;
    }

    ComPtr<ID2D1Bitmap> shadow_bmp;
    const D2D1_BITMAP_PROPERTIES bprops = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    check_hr(rt->CreateBitmap(D2D1::SizeU(w, h), colored.data(), w * 4, bprops, shadow_bmp.put()),
             "shadow final CreateBitmap failed");
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->DrawBitmap(shadow_bmp.get(), D2D1::RectF(static_cast<FLOAT>(left), static_cast<FLOAT>(top),
                                                 static_cast<FLOAT>(right), static_cast<FLOAT>(bottom)));
}

void paint_d2d_draw(ID2D1RenderTarget* rt, ID2D1Factory1* factory, const ReplayDrawInfo& info,
                    Rect clip_rect) {
    paint_d2d_shadow(rt, factory, info, clip_rect);
    if (info.bitmap_cmd) {
        const auto& pbgra = premultiplied_bgra_bitmap(*info.bitmap_cmd);
        ComPtr<ID2D1Bitmap> bmp;
        const D2D1_BITMAP_PROPERTIES bprops = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        check_hr(rt->CreateBitmap(D2D1::SizeU(info.bitmap_cmd->bitmap_width, info.bitmap_cmd->bitmap_height),
                                  pbgra.data(), info.bitmap_cmd->bitmap_width * 4, bprops, bmp.put()),
                 "DrawBitmap CreateBitmap failed");
        rt->SetTransform(info.ctm.to_d2d());
        rt->DrawBitmap(bmp.get(),
                       D2D1::RectF(info.bitmap_rect.x, info.bitmap_rect.y,
                                   info.bitmap_rect.x + info.bitmap_rect.w,
                                   info.bitmap_rect.y + info.bitmap_rect.h));
        return;
    }
    if (!info.path || info.path->empty()) return;
    const auto fm = info.even_odd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING;
    const auto brush = make_d2d_brush(rt, info.paint);
    if (!info.stroke) {
        const auto geom = info.path->to_d2d_geometry(factory, fm);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        rt->FillGeometry(geom.get(), brush.get());
    } else {
        Matrix inv;
        if (!info.ctm.invert(inv)) return;
        const auto user_geom = info.path->to_d2d_geometry(factory, fm, &inv);
        rt->SetTransform(info.ctm.to_d2d());
        rt->DrawGeometry(user_geom.get(), brush.get(), static_cast<FLOAT>(info.line_width));
    }
}

struct ReplayOutput {
    DevicePath final_path;
    Matrix final_ctm{};
    double final_line_width = 1.0;
    bool transform_valid = true;
};

template<class Observer>
ReplayOutput replay_d2d(ID2D1RenderTarget* rt, uint32_t rt_w, uint32_t rt_h,
                        CanvasFrame frame, AnimSnapshot slots,
                        Observer&& observer, const AnimSnapshot* compare = nullptr) {
    auto* factory = d2d_factory();
    ReplayState state;
    state.clip_bounds = {0, 0, static_cast<float>(rt_w), static_cast<float>(rt_h)};
    DevicePath path;
    std::vector<ReplayState> stack;
    std::vector<MaskFrame> masks;
    bool path_changed = false;
    PaintStyle* gradient = nullptr;
    ID2D1RenderTarget* active_rt = rt;
    size_t active_clip_layers = 0;

    auto pop_clips_to = [&](size_t target_count) {
        while (active_clip_layers > target_count) {
            if (active_rt) active_rt->PopLayer();
            --active_clip_layers;
        }
    };

    auto apply_transform = [&](const Matrix& adj, bool changed) {
        state.transform = Matrix::multiply(adj, state.transform);
        Matrix inv;
        state.transform_valid = state.transform.invert(inv);
        state.transform_changed |= changed;
    };

    CanvasCommandReader reader(frame);
    while (!reader.done()) {
        const auto cmd = reader.next();
        const auto& op = cmd.op;
        std::array<double, 7> v{};
        bool changed = false;
        for (unsigned i = 0; i < op.operand_count; ++i) {
            const auto word = cmd.words[i];
            if (op.animated_operands & (1u << i)) {
                v[i] = resolve_slot(word, slots);
                if (compare) changed |= v[i] != resolve_slot(word, *compare);
            } else {
                v[i] = std::bit_cast<float>(word);
            }
        }

        const bool mask_changed = compare && std::ranges::any_of(masks, [](const auto& m) {
            return m.paint.changed;
        });
        if (op.opcode != CanvasOpcode::ColorStop) gradient = nullptr;
        if (op.opcode >= CanvasOpcode::MoveTo && op.opcode <= CanvasOpcode::ClosePath) {
            path_changed |= changed || state.transform_changed;
            if (!state.transform_valid && op.opcode != CanvasOpcode::ClosePath) continue;
        }

        switch (op.opcode) {
        case CanvasOpcode::BeginPath:
            path.clear();
            path_changed = false;
            break;
        case CanvasOpcode::MoveTo:
            path.move_to(state.transform, v[0], v[1]);
            break;
        case CanvasOpcode::LineTo:
            path.line_to(state.transform, v[0], v[1]);
            break;
        case CanvasOpcode::QuadTo:
            path.quad_to(state.transform, v[0], v[1], v[2], v[3]);
            break;
        case CanvasOpcode::CubicTo:
            path.cubic_to(state.transform, v[0], v[1], v[2], v[3], v[4], v[5]);
            break;
        case CanvasOpcode::ArcTo:
            path.arc_to(state.transform, v[0], v[1], v[2], v[3], v[4]);
            break;
        case CanvasOpcode::EllipseTo:
            path.ellipse_to(state.transform, std::abs(v[0]), std::abs(v[1]), v[2],
                            v[3] != 0, v[4] != 0, v[5], v[6]);
            break;
        case CanvasOpcode::Rect:
            path.rect(state.transform, v[0], v[1], v[2], v[3]);
            break;
        case CanvasOpcode::RoundedRect:
            path.rounded_rect(state.transform, v[0], v[1], v[2], v[3], v[4]);
            break;
        case CanvasOpcode::ClosePath:
            path.close_path();
            break;
        case CanvasOpcode::Save:
            state.clip_layer_count = active_clip_layers;
            stack.push_back(state);
            break;
        case CanvasOpcode::Restore:
            if (!masks.empty() && masks.back().save_depth == stack.size())
                throw std::invalid_argument("canvas restore crosses a mask");
            if (!stack.empty()) {
                state = std::move(stack.back());
                stack.pop_back();
                pop_clips_to(state.clip_layer_count);
            }
            break;
        case CanvasOpcode::Translate:
            apply_transform(Matrix::translate(v[0], v[1]), changed);
            break;
        case CanvasOpcode::Rotate:
            apply_transform(Matrix::rotate(v[0]), changed);
            break;
        case CanvasOpcode::Scale:
            apply_transform(Matrix::scale(v[0], v[1]), changed);
            break;
        case CanvasOpcode::Transform:
            apply_transform({v[0], v[1], v[2], v[3], v[4], v[5]}, changed);
            break;
        case CanvasOpcode::FillColor:
        case CanvasOpcode::StrokeColor: {
            auto& style = op.opcode == CanvasOpcode::FillColor ? state.fill : state.stroke;
            style = PaintStyle{make_color(v.data()), {}, {}, changed};
            break;
        }
        case CanvasOpcode::StrokeWidth:
            state.line_width = std::max(0.0, v[0]);
            state.width_changed = changed;
            break;
        case CanvasOpcode::LinearGradient:
        case CanvasOpcode::RadialGradient: {
            gradient = v[0] == 0 ? &state.fill : &state.stroke;
            if (!compare) {
                auto spec = std::make_shared<GradientSpec>();
                if (op.opcode == CanvasOpcode::LinearGradient) {
                    spec->kind = GradientSpec::Kind::Linear;
                    spec->x0 = v[1]; spec->y0 = v[2]; spec->x1 = v[3]; spec->y1 = v[4];
                } else {
                    spec->kind = GradientSpec::Kind::Radial;
                    spec->x0 = v[1]; spec->y0 = v[2]; spec->r0 = std::max(0.0, v[3]);
                    spec->x1 = v[4]; spec->y1 = v[5]; spec->r1 = std::max(0.0, v[6]);
                }
                gradient->gradient = std::move(spec);
                gradient->gradient_transform = state.transform;
            } else {
                gradient->gradient.reset();
            }
            gradient->changed = changed || state.transform_changed;
            break;
        }
        case CanvasOpcode::ColorStop: {
            if (!gradient) throw std::invalid_argument("canvas color stop without a gradient");
            if (!compare && gradient->gradient) {
                gradient->gradient->stops.push_back(
                    {static_cast<float>(std::clamp(v[0], 0.0, 1.0)), make_color(v.data() + 1)});
            }
            gradient->changed |= changed;
            break;
        }
        case CanvasOpcode::Shadow:
            state.shadow = {make_color(v.data()), v[4], v[5], std::max(0.0, v[6])};
            state.shadow_changed = changed;
            break;
        case CanvasOpcode::Clip: {
            const bool even_odd = v[0] != 0;
            const Rect pbounds = geometry_bounds(factory, path, false, state.transform, 0, even_odd);
            state.clip_bounds = rect_intersect(state.clip_bounds, pbounds);
            if (active_rt) {
                const auto fm = even_odd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING;
                const auto geom = path.to_d2d_geometry(factory, fm);
                active_rt->SetTransform(D2D1::Matrix3x2F::Identity());
                active_rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geom.get()), nullptr);
                ++active_clip_layers;
            }
            state.clip_changed |= path_changed || changed;
            break;
        }
        case CanvasOpcode::Fill: {
            const bool affected = mask_changed || changed || path_changed || state.clip_changed ||
                                  state.fill.changed || state.shadow_changed;
            if (!compare || affected) {
                ReplayDrawInfo info{false, affected, v[0] != 0, state.shadow, state.fill,
                                    state.transform, state.line_width, &path, nullptr, {}};
                observer(active_rt, info, state.clip_bounds);
            }
            break;
        }
        case CanvasOpcode::Stroke: {
            if (state.transform_valid && state.line_width > 0.0) {
                const bool affected = mask_changed || path_changed || state.transform_changed ||
                                      state.clip_changed || state.width_changed || state.stroke.changed ||
                                      state.shadow_changed;
                if (!compare || affected) {
                    ReplayDrawInfo info{true, affected, false, state.shadow, state.stroke,
                                        state.transform, state.line_width, &path, nullptr, {}};
                    observer(active_rt, info, state.clip_bounds);
                }
            }
            break;
        }
        case CanvasOpcode::DrawText: {
            const bool affected = mask_changed || changed || state.transform_changed || state.clip_changed ||
                                  state.fill.changed || state.shadow_changed;
            if (!state.transform_valid || v[2] <= 0 || cmd.text.empty() || (compare && !affected)) break;
            const auto tinfo = make_dwrite_text_layout(cmd.text, cmd.family, v[2], v[3] != 0);
            DevicePath text_path;
            CanvasTextOutlineRenderer renderer(&text_path, state.transform,
                                               v[0], v[1] - tinfo.baseline,
                                               tinfo.utf16, v[3] != 0);
            tinfo.layout->Draw(nullptr, &renderer, 0, 0);
            ReplayDrawInfo info{false, affected, false, state.shadow, state.fill,
                                state.transform, state.line_width, &text_path, nullptr, {}};
            observer(active_rt, info, state.clip_bounds);
            break;
        }
        case CanvasOpcode::ParagraphGeometry:
            break;
        case CanvasOpcode::DrawParagraphColors:
        case CanvasOpcode::DrawBitmap: {
            const bool is_bitmap = op.opcode == CanvasOpcode::DrawBitmap;
            const PaintStyle fill = (is_bitmap || v[2] != 0)
                ? PaintStyle{make_color(v.data() + 3), {}, {}, changed} : state.fill;
            const bool affected = mask_changed || changed || state.transform_changed || state.clip_changed ||
                                  fill.changed || state.shadow_changed;
            if (!state.transform_valid || (compare && !affected) || (is_bitmap && (v[2] <= 0 || v[3] <= 0)))
                break;
            if (is_bitmap) {
                ReplayDrawInfo info{false, affected, false, state.shadow, fill, state.transform,
                                    state.line_width, nullptr, &cmd,
                                    {static_cast<float>(v[0]), static_cast<float>(v[1]),
                                     static_cast<float>(v[2]), static_cast<float>(v[3])}};
                observer(active_rt, info, state.clip_bounds);
            } else {
                DevicePath para_path;
                const Matrix shifted = Matrix::multiply(Matrix::translate(v[0], v[1]), state.transform);
                visit_outline(cmd.payload, [&](uint8_t verb, const auto& p) {
                    switch (verb) {
                    case 0: para_path.move_to(shifted, p[0], p[1]); break;
                    case 1: para_path.line_to(shifted, p[0], p[1]); break;
                    case 2: para_path.cubic_to(shifted, p[0], p[1], p[2], p[3], p[4], p[5]); break;
                    case 3: para_path.close_path(); break;
                    }
                });
                ReplayDrawInfo info{false, affected, false, state.shadow, fill, state.transform,
                                    state.line_width, &para_path, nullptr, {}};
                observer(active_rt, info, state.clip_bounds);
            }
            break;
        }
        case CanvasOpcode::PushLinearGradientMask: {
            if (masks.size() == CanvasTape::max_mask_depth)
                throw std::invalid_argument("canvas mask stack too deep");
            MaskFrame mf;
            mf.saved = state;
            mf.save_depth = stack.size();
            mf.grouped = (active_rt != nullptr && !compare && rt_w > 0 && rt_h > 0);
            mf.parent_rt = active_rt;
            mf.parent_clip_depth = active_clip_layers;
            if (!compare) {
                auto spec = std::make_shared<GradientSpec>();
                spec->kind = GradientSpec::Kind::Linear;
                spec->x0 = v[0]; spec->y0 = v[1]; spec->x1 = v[2]; spec->y1 = v[3];
                mf.paint.gradient = std::move(spec);
                mf.paint.gradient_transform = state.transform;
            }
            mf.paint.changed = changed || state.transform_changed;
            if (mf.grouped) {
                mf.group_bmp = create_wic_pbgra(rt_w, rt_h);
                mf.group_rt = create_wic_rt(mf.group_bmp.get());
                mf.group_rt->BeginDraw();
                mf.group_rt->Clear(D2D1::ColorF(0, 0, 0, 0));
                active_rt = mf.group_rt.get();
                active_clip_layers = 0;
                state.clip_bounds = {0, 0, static_cast<float>(rt_w), static_cast<float>(rt_h)};
            }
            masks.push_back(std::move(mf));
            gradient = &masks.back().paint;
            break;
        }
        case CanvasOpcode::PopMask: {
            if (masks.empty() || masks.back().save_depth != stack.size())
                throw std::invalid_argument("unbalanced canvas mask");
            MaskFrame mf = std::move(masks.back());
            masks.pop_back();
            pop_clips_to(0);
            state = std::move(mf.saved);
            if (mf.grouped) {
                check_hr(mf.group_rt->EndDraw(), "mask group EndDraw failed");
                active_rt = mf.parent_rt;
                active_clip_layers = mf.parent_clip_depth;
                if (state.transform_valid && active_rt) {
                    ComPtr<ID2D1Bitmap> group_d2d;
                    check_hr(active_rt->CreateBitmapFromWicBitmap(mf.group_bmp.get(), nullptr, group_d2d.put()),
                             "CreateBitmapFromWicBitmap for mask failed");
                    const auto opacity_brush = make_d2d_brush(active_rt, mf.paint);
                    active_rt->SetTransform(D2D1::Matrix3x2F::Identity());
                    active_rt->PushLayer(D2D1::LayerParameters(
                        D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                        D2D1::Matrix3x2F::Identity(), 1.0f, opacity_brush.get()), nullptr);
                    active_rt->DrawBitmap(group_d2d.get());
                    active_rt->PopLayer();
                }
            }
            break;
        }
        }
    }
    if (!masks.empty()) throw std::invalid_argument("unclosed canvas mask");
    pop_clips_to(0);
    return {std::move(path), state.transform, state.line_width, state.transform_valid};
}

// Fast 1-pass analytical damage computation (backend-neutral, exact match to canvas_replay.cpp).
struct AnalyticalState {
    Matrix transform{};
    Rect clip{};
    Shadow shadow{};
    double line_width = 1.0;
    bool transform_valid = true;
    bool transform_changed = false;
    bool clip_changed = false;
    bool fill_changed = false;
    bool stroke_changed = false;
    bool width_changed = false;
    bool shadow_changed = false;
};

Rect transform_rect_aabb(const Matrix& m, double x, double y, double w, double h) noexcept {
    if (w == 0.0 || h == 0.0) return {};
    std::array<double, 4> xs{x, x + w, x, x + w};
    std::array<double, 4> ys{y, y, y + h, y + h};
    for (size_t i = 0; i < 4; ++i) m.transform_point(xs[i], ys[i]);
    const auto [min_x, max_x] = std::minmax_element(xs.begin(), xs.end());
    const auto [min_y, max_y] = std::minmax_element(ys.begin(), ys.end());
    return make_bounds(*min_x, *min_y, *max_x, *max_y);
}

struct AnalyticalPath {
    bool empty = true;
    bool has_bounds = false;
    bool deferred_local = false;
    bool axis_aligned_rect = false;
    double lx = 0, ly = 0, lw = 0, lh = 0;
    Matrix deferred_m{};
    Rect bounds_box{};

    void clear() noexcept {
        empty = true;
        has_bounds = false;
        deferred_local = false;
        axis_aligned_rect = false;
    }
    Rect materialize() noexcept {
        if (deferred_local) {
            bounds_box = (deferred_m.xy == 0.0 && deferred_m.yx == 0.0)
                ? make_bounds(std::min(deferred_m.xx * lx + deferred_m.x0, deferred_m.xx * (lx + lw) + deferred_m.x0),
                              std::min(deferred_m.yy * ly + deferred_m.y0, deferred_m.yy * (ly + lh) + deferred_m.y0),
                              std::max(deferred_m.xx * lx + deferred_m.x0, deferred_m.xx * (lx + lw) + deferred_m.x0),
                              std::max(deferred_m.yy * ly + deferred_m.y0, deferred_m.yy * (ly + lh) + deferred_m.y0))
                : transform_rect_aabb(deferred_m, lx, ly, lw, lh);
            deferred_local = false;
        }
        return bounds_box;
    }
    void add_local_rect(const Matrix& m, double x, double y, double w, double h, bool axis_rect) noexcept {
        if (empty) {
            empty = false;
            has_bounds = true;
            deferred_local = true;
            axis_aligned_rect = axis_rect;
            lx = x; ly = y; lw = w; lh = h;
            deferred_m = m;
        } else {
            (void)materialize();
            axis_aligned_rect = false;
            const Rect box = transform_rect_aabb(m, x, y, w, h);
            if (box.w > 0 && box.h > 0) {
                bounds_box = bounds_box.w > 0 && bounds_box.h > 0 ? rect_unite(bounds_box, box) : box;
            }
        }
    }
};

void apply_analytical_matrix(AnalyticalState& st, const Matrix& adj, bool changed) noexcept {
    st.transform = Matrix::multiply(adj, st.transform);
    Matrix inv;
    st.transform_valid = st.transform.invert(inv);
    st.transform_changed |= changed;
}

void emit_analytical_damage(std::vector<Rect>& damage, Rect viewport, const AnalyticalState& st, Rect area) {
    if (area.w <= 0 || area.h <= 0) return;
    const Rect clip = rect_intersect(viewport, st.clip);
    if (clip.w <= 0 || clip.h <= 0) return;
    const auto push_padded = [&](double left, double top, double right, double bottom) {
        const Rect r = rect_intersect(clip, make_bounds(std::floor(left - 1), std::floor(top - 1),
                                                        std::ceil(right + 1), std::ceil(bottom + 1)));
        push_damage_rect(damage, r);
    };
    const double right = double(area.x) + area.w;
    const double bottom = double(area.y) + area.h;
    push_padded(area.x, area.y, right, bottom);
    if (st.shadow.color.a > 0) {
        const double r = shadow_radius(st.shadow);
        push_padded(area.x + st.shadow.x - r, area.y + st.shadow.y - r,
                    right + st.shadow.x + r, bottom + st.shadow.y + r);
    }
}

bool try_compute_analytical_damage(CanvasFrame frame, AnimSnapshot before, AnimSnapshot after,
                                   Rect viewport, std::vector<Rect>& out_damage) {
    AnalyticalState s0{.clip = viewport}, s1{.clip = viewport};
    AnalyticalPath p0, p1;
    std::vector<std::pair<AnalyticalState, AnalyticalState>> stack;
    struct MaskPair {
        AnalyticalState saved0, saved1;
        bool changed = false;
        size_t save_depth = 0;
    };
    std::vector<MaskPair> masks;
    enum class GradTarget { None, Fill, Stroke, Mask };
    GradTarget grad_target = GradTarget::None;
    bool path_changed = false;
    std::vector<Rect> local_damage;

    CanvasCommandReader reader(frame);
    while (!reader.done()) {
        const auto cmd = reader.next();
        const auto& op = cmd.op;
        std::array<double, 7> v0{}, v1{};
        bool changed = false;
        if (op.animated_operands == 0) {
            for (unsigned i = 0; i < op.operand_count; ++i)
                v0[i] = v1[i] = std::bit_cast<float>(cmd.words[i]);
        } else {
            for (unsigned i = 0; i < op.operand_count; ++i) {
                const auto w = cmd.words[i];
                if (op.animated_operands & (1u << i)) {
                    v0[i] = resolve_slot(w, before);
                    v1[i] = resolve_slot(w, after);
                    changed |= (v0[i] != v1[i]);
                } else {
                    v0[i] = v1[i] = std::bit_cast<float>(w);
                }
            }
        }
        const bool mask_changed = std::ranges::any_of(masks, [](const MaskPair& m) { return m.changed; });
        if (op.opcode != CanvasOpcode::ColorStop) grad_target = GradTarget::None;
        if (op.opcode >= CanvasOpcode::MoveTo && op.opcode <= CanvasOpcode::ClosePath)
            path_changed |= changed || s0.transform_changed;

        switch (op.opcode) {
        case CanvasOpcode::BeginPath:
            p0.clear(); p1.clear(); path_changed = false; break;
        case CanvasOpcode::ClosePath:
            break;
        case CanvasOpcode::Rect:
            if (s0.transform_valid)
                p0.add_local_rect(s0.transform, v0[0], v0[1], v0[2], v0[3], s0.transform.xy == 0 && s0.transform.yx == 0);
            if (s1.transform_valid)
                p1.add_local_rect(s1.transform, v1[0], v1[1], v1[2], v1[3], s1.transform.xy == 0 && s1.transform.yx == 0);
            break;
        case CanvasOpcode::RoundedRect:
            if ((s0.transform_valid && (s0.transform.xy != 0 || s0.transform.yx != 0)) ||
                (s1.transform_valid && (s1.transform.xy != 0 || s1.transform.yx != 0))) return false;
            if (s0.transform_valid) {
                const double r0 = std::clamp(v0[4], 0., std::min(std::abs(v0[2]), std::abs(v0[3])) * 0.5);
                p0.add_local_rect(s0.transform, v0[0], v0[1], v0[2], v0[3], r0 == 0.0);
            }
            if (s1.transform_valid) {
                const double r1 = std::clamp(v1[4], 0., std::min(std::abs(v1[2]), std::abs(v1[3])) * 0.5);
                p1.add_local_rect(s1.transform, v1[0], v1[1], v1[2], v1[3], r1 == 0.0);
            }
            break;
        case CanvasOpcode::Save:
            stack.emplace_back(s0, s1); break;
        case CanvasOpcode::Restore:
            if (!masks.empty() && masks.back().save_depth == stack.size())
                throw std::invalid_argument("canvas restore crosses a mask");
            if (!stack.empty()) { std::tie(s0, s1) = stack.back(); stack.pop_back(); }
            break;
        case CanvasOpcode::Translate: {
            const Matrix m0 = Matrix::translate(v0[0], v0[1]);
            apply_analytical_matrix(s0, m0, changed);
            apply_analytical_matrix(s1, changed ? Matrix::translate(v1[0], v1[1]) : m0, changed);
            break;
        }
        case CanvasOpcode::Rotate: {
            const Matrix m0 = Matrix::rotate(v0[0]);
            apply_analytical_matrix(s0, m0, changed);
            apply_analytical_matrix(s1, changed ? Matrix::rotate(v1[0]) : m0, changed);
            break;
        }
        case CanvasOpcode::Scale: {
            const Matrix m0 = Matrix::scale(v0[0], v0[1]);
            apply_analytical_matrix(s0, m0, changed);
            apply_analytical_matrix(s1, changed ? Matrix::scale(v1[0], v1[1]) : m0, changed);
            break;
        }
        case CanvasOpcode::Transform: {
            const Matrix m0{v0[0], v0[1], v0[2], v0[3], v0[4], v0[5]};
            apply_analytical_matrix(s0, m0, changed);
            apply_analytical_matrix(s1, changed ? Matrix{v1[0], v1[1], v1[2], v1[3], v1[4], v1[5]} : m0, changed);
            break;
        }
        case CanvasOpcode::FillColor: s0.fill_changed = s1.fill_changed = changed; break;
        case CanvasOpcode::StrokeColor: s0.stroke_changed = s1.stroke_changed = changed; break;
        case CanvasOpcode::StrokeWidth:
            s0.line_width = std::max(0., v0[0]);
            s1.line_width = std::max(0., v1[0]);
            s0.width_changed = s1.width_changed = changed;
            break;
        case CanvasOpcode::LinearGradient:
        case CanvasOpcode::RadialGradient: {
            const bool is_fill = (v0[0] == 0.0);
            if ((v1[0] == 0.0) != is_fill) return false;
            grad_target = is_fill ? GradTarget::Fill : GradTarget::Stroke;
            const bool gc = changed || s0.transform_changed;
            if (is_fill) s0.fill_changed = s1.fill_changed = gc;
            else s0.stroke_changed = s1.stroke_changed = gc;
            break;
        }
        case CanvasOpcode::ColorStop:
            if (grad_target == GradTarget::None)
                throw std::invalid_argument("canvas color stop without a gradient");
            if (grad_target == GradTarget::Fill) { s0.fill_changed |= changed; s1.fill_changed |= changed; }
            else if (grad_target == GradTarget::Stroke) { s0.stroke_changed |= changed; s1.stroke_changed |= changed; }
            else if (!masks.empty()) { masks.back().changed |= changed; }
            break;
        case CanvasOpcode::Shadow:
            s0.shadow = {make_color(v0.data()), v0[4], v0[5], std::max(0., v0[6])};
            s1.shadow = {make_color(v1.data()), v1[4], v1[5], std::max(0., v1[6])};
            s0.shadow_changed = s1.shadow_changed = changed;
            break;
        case CanvasOpcode::Clip:
            if (!p0.axis_aligned_rect || !p1.axis_aligned_rect) return false;
            s0.clip = rect_intersect(s0.clip, p0.materialize());
            s1.clip = rect_intersect(s1.clip, p1.materialize());
            s0.clip_changed |= path_changed || changed;
            s1.clip_changed |= path_changed || changed;
            break;
        case CanvasOpcode::Fill: {
            if (!p0.empty && !p0.has_bounds) return false;
            if (!p1.empty && !p1.has_bounds) return false;
            const bool affected = mask_changed || changed || path_changed || s0.clip_changed ||
                                  s0.fill_changed || s0.shadow_changed;
            if (affected) {
                if (p0.has_bounds) emit_analytical_damage(local_damage, viewport, s0, p0.materialize());
                if (p1.has_bounds) emit_analytical_damage(local_damage, viewport, s1, p1.materialize());
            }
            break;
        }
        case CanvasOpcode::DrawBitmap: {
            const bool affected = mask_changed || changed || s0.transform_changed ||
                                  s0.clip_changed || s0.shadow_changed;
            if (affected) {
                if (s0.transform_valid && v0[2] > 0 && v0[3] > 0)
                    emit_analytical_damage(local_damage, viewport, s0,
                                           transform_rect_aabb(s0.transform, v0[0], v0[1], v0[2], v0[3]));
                if (s1.transform_valid && v1[2] > 0 && v1[3] > 0)
                    emit_analytical_damage(local_damage, viewport, s1,
                                           transform_rect_aabb(s1.transform, v1[0], v1[1], v1[2], v1[3]));
            }
            break;
        }
        case CanvasOpcode::ParagraphGeometry: break;
        case CanvasOpcode::PushLinearGradientMask:
            if (masks.size() == CanvasTape::max_mask_depth)
                throw std::invalid_argument("canvas mask stack too deep");
            masks.push_back({s0, s1, changed || s0.transform_changed, stack.size()});
            grad_target = GradTarget::Mask;
            break;
        case CanvasOpcode::PopMask:
            if (masks.empty() || masks.back().save_depth != stack.size())
                throw std::invalid_argument("unbalanced canvas mask");
            s0 = masks.back().saved0;
            s1 = masks.back().saved1;
            masks.pop_back();
            break;
        default:
            return false;
        }
    }
    if (!masks.empty()) throw std::invalid_argument("unclosed canvas mask");
    out_damage = std::move(local_damage);
    return true;
}

class ImageWorker {
public:
    ImageWorker() : worker_([this] { run(); }) {}
    ~ImageWorker() {
        {
            const std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

    template<class Result>
    std::future<Result> submit(std::packaged_task<Result()> task) {
        auto result = task.get_future();
        {
            const std::lock_guard lock(mutex_);
            tasks_.emplace_back(std::move(task));
        }
        ready_.notify_one();
        return result;
    }

private:
    void run() {
        for (;;) {
            std::packaged_task<void()> task;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
                if (tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::packaged_task<void()>> tasks_;
    bool stopping_ = false;
    std::thread worker_;
};

ImageWorker& image_worker() {
    static ImageWorker worker;
    return worker;
}

uint64_t new_request_id() {
    static std::atomic<uint64_t> next{1};
    auto id = next.load(std::memory_order_relaxed);
    do {
        if (id == std::numeric_limits<uint64_t>::max())
            throw std::length_error("canvas export request IDs exhausted");
    } while (!next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed));
    return id;
}

CanvasBitmap decode_bitmap(std::span<const uint8_t> bytes) {
    constexpr std::array<uint8_t, 8> png_magic{137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() >= 24 && std::ranges::equal(bytes.first(8), png_magic)) {
        return wic_detail::decode_png(bytes);
    }
#if KOVA_UI_HAS_WEBP
    int width = 0, height = 0;
    if (!WebPGetInfo(bytes.data(), bytes.size(), &width, &height) ||
        !valid_bitmap_size(static_cast<uint32_t>(width), static_cast<uint32_t>(height)))
        throw std::invalid_argument("invalid canvas WebP image");
    CanvasBitmap result{static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                        std::vector<uint8_t>(size_t(width) * height * 4)};
    if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), result.rgba.data(), result.rgba.size(), width * 4))
        throw std::invalid_argument("could not decode canvas WebP image");
    return result;
#else
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
        std::memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
        throw std::runtime_error("WebP support is disabled (KOVA_UI_ENABLE_WEBP=OFF)");
    }
    throw std::invalid_argument("invalid canvas bitmap image (WebP disabled)");
#endif
}

} // namespace

namespace wic_detail {

std::vector<uint8_t> encode_rgba_png(const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (!rgba || width == 0 || height == 0) return {};
    auto* wic = wic_factory();
    const size_t pixels = static_cast<size_t>(width) * height;
    std::vector<uint8_t> bgra(pixels * 4);
    for (size_t i = 0; i < pixels; ++i) {
        bgra[i * 4 + 0] = rgba[i * 4 + 2];
        bgra[i * 4 + 1] = rgba[i * 4 + 1];
        bgra[i * 4 + 2] = rgba[i * 4 + 0];
        bgra[i * 4 + 3] = rgba[i * 4 + 3];
    }

    ComPtr<IStream> stream;
    check_hr(CreateStreamOnHGlobal(nullptr, TRUE, stream.put()), "CreateStreamOnHGlobal failed");
    ComPtr<IWICBitmapEncoder> encoder;
    check_hr(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put()),
             "WIC CreateEncoder(PNG) failed");
    check_hr(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), "WIC encoder Initialize failed");
    ComPtr<IWICBitmapFrameEncode> frame;
    check_hr(encoder->CreateNewFrame(frame.put(), nullptr), "WIC CreateNewFrame failed");
    check_hr(frame->Initialize(nullptr), "WIC frame Initialize failed");
    check_hr(frame->SetSize(width, height), "WIC frame SetSize failed");
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    check_hr(frame->SetPixelFormat(&fmt), "WIC frame SetPixelFormat failed");
    check_hr(frame->WritePixels(height, width * 4, static_cast<UINT>(bgra.size()), bgra.data()),
             "WIC frame WritePixels failed");
    check_hr(frame->Commit(), "WIC frame Commit failed");
    check_hr(encoder->Commit(), "WIC encoder Commit failed");

    STATSTG stat{};
    check_hr(stream->Stat(&stat, STATFLAG_NONAME), "IStream::Stat failed");
    const size_t size = static_cast<size_t>(stat.cbSize.QuadPart);
    HGLOBAL hglobal = nullptr;
    check_hr(GetHGlobalFromStream(stream.get(), &hglobal), "GetHGlobalFromStream failed");
    const void* raw = GlobalLock(hglobal);
    if (!raw) throw std::runtime_error("GlobalLock failed");
    std::vector<uint8_t> out(static_cast<const uint8_t*>(raw), static_cast<const uint8_t*>(raw) + size);
    GlobalUnlock(hglobal);
    return out;
}

CanvasBitmap decode_png(std::span<const uint8_t> bytes) {
    constexpr std::array<uint8_t, 8> png_magic{137, 80, 78, 71, 13, 10, 26, 10};
    if (bytes.size() < 24 || !std::ranges::equal(bytes.first(8), png_magic))
        throw std::invalid_argument("invalid canvas PNG header");
    const auto png_word = [&](size_t start) {
        uint32_t word = 0;
        for (unsigned i = 0; i < 4; ++i) word = (word << 8) | bytes[start + i];
        return word;
    };
    const uint32_t width = png_word(16), height = png_word(20);
    if (png_word(8) != 13 || png_word(12) != 0x49484452 || !valid_bitmap_size(width, height))
        throw std::invalid_argument("invalid canvas PNG dimensions");

    auto* wic = wic_factory();
    ComPtr<IWICStream> stream;
    check_hr(wic->CreateStream(stream.put()), "WIC CreateStream failed");
    check_hr(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()),
                                          static_cast<DWORD>(bytes.size())),
             "WIC InitializeFromMemory failed");
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                            decoder.put()))) {
        throw std::invalid_argument("could not decode canvas PNG image");
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put())))
        throw std::invalid_argument("could not decode canvas PNG frame");
    UINT fw = 0, fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw != width || fh != height)
        throw std::invalid_argument("unsupported canvas PNG image");
    ComPtr<IWICFormatConverter> conv;
    check_hr(wic->CreateFormatConverter(conv.put()), "WIC CreateFormatConverter failed");
    if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        throw std::invalid_argument("unsupported canvas PNG pixel format");
    }
    CanvasBitmap result{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 4)};
    if (FAILED(conv->CopyPixels(nullptr, width * 4, static_cast<UINT>(result.rgba.size()),
                                result.rgba.data()))) {
        throw std::invalid_argument("could not copy decoded PNG pixels");
    }
    return result;
}

} // namespace wic_detail

namespace canvas_detail {

size_t count_replay_path_segments(CanvasFrame frame, AnimSnapshot slots) {
    const auto out = replay_d2d(nullptr, 0, 0, frame, slots,
                                [](ID2D1RenderTarget*, const ReplayDrawInfo&, Rect) {});
    return out.final_path.non_move_segment_count();
}

} // namespace canvas_detail

namespace text_detail {

namespace {

class SimGraphemeRenderer final : public IDWriteTextRenderer {
public:
    SimGraphemeRenderer(TextOutline* single_out, std::vector<TextOutline>* split_out,
                        const ParagraphInput* input, const std::vector<uint32_t>* utf16_spans,
                        float x, float baseline, float left_offset, float layout_width,
                        float scale_x, bool strikethrough) noexcept
        : single_out_(single_out),
          split_out_(split_out),
          input_(input),
          utf16_spans_(utf16_spans),
          x_(x),
          baseline_(baseline),
          left_offset_(left_offset),
          layout_width_(layout_width),
          scale_x_(scale_x),
          strikethrough_(strikethrough) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
            riid == __uuidof(IDWriteTextRenderer)) {
            *ppv = static_cast<IDWriteTextRenderer*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return --refs_; }
    HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* d) noexcept override { *d = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) noexcept override {
        *m = {1, 0, 0, 1, 0, 0}; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* p) noexcept override { *p = 1.0f; return S_OK; }

    HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT bx, FLOAT, DWRITE_MEASURING_MODE,
                                           const DWRITE_GLYPH_RUN* run,
                                           const DWRITE_GLYPH_RUN_DESCRIPTION* desc,
                                           IUnknown*) noexcept override {
        if (!run || !run->fontFace || run->glyphCount == 0) return S_OK;
        const bool is_rtl = (run->bidiLevel & 1) != 0;
        if (single_out_) {
            const float origin_x = x_ + (bx - left_offset_) * scale_x_;
            TextOutlineSink sink(*single_out_, origin_x, baseline_, scale_x_);
            (void)run->fontFace->GetGlyphRunOutline(
                run->fontEmSize, run->glyphIndices, run->glyphAdvances, run->glyphOffsets,
                run->glyphCount, run->isSideways, is_rtl, &sink);
            if (strikethrough_) {
                append_strike(*single_out_, run, origin_x, is_rtl);
            }
            return S_OK;
        }
        if (!split_out_ || !utf16_spans_) return S_OK;

        // Map each glyph index to the span owning its first UTF-16 code unit.
        std::vector<uint32_t> glyph_spans(run->glyphCount, no_index);
        if (desc && desc->clusterMap) {
            for (UINT32 t = 0; t < desc->stringLength; ++t) {
                const UINT32 g = desc->clusterMap[t];
                const UINT32 u16_pos = desc->textPosition + t;
                if (g < run->glyphCount && glyph_spans[g] == no_index && u16_pos < utf16_spans_->size()) {
                    const uint32_t sp = (*utf16_spans_)[u16_pos];
                    if (sp != no_index) glyph_spans[g] = sp;
                }
            }
        }
        // When DirectWrite collapses clusterMap entries onto the base glyph (e.g. base + CGJ + mark),
        // distribute unassigned glyphs in order across the distinct non-CGJ spans.
        std::vector<uint32_t> distinct;
        for (const uint32_t sp : *utf16_spans_) {
            if (sp != no_index && (distinct.empty() || distinct.back() != sp))
                distinct.push_back(sp);
        }
        if (!distinct.empty()) {
            if (glyph_spans[0] == no_index) glyph_spans[0] = distinct.front();
            size_t next_span = 1;
            for (UINT32 g = 1; g < run->glyphCount; ++g) {
                if (glyph_spans[g] != no_index) continue;
                // Skip empty zero-advance separator glyphs (like CGJ) before assigning mark spans.
                const float g_adv = run->glyphAdvances ? run->glyphAdvances[g] : 0.0f;
                const DWRITE_GLYPH_OFFSET g_off = run->glyphOffsets ? run->glyphOffsets[g] : DWRITE_GLYPH_OFFSET{0, 0};
                TextOutline probe{0, {}};
                TextOutlineSink psink(probe, 0.0f, 0.0f, 1.0f);
                (void)run->fontFace->GetGlyphRunOutline(
                    run->fontEmSize, &run->glyphIndices[g], &g_adv, &g_off, 1, run->isSideways, is_rtl, &psink);
                if (probe.elements.empty()) continue;
                glyph_spans[g] = distinct[std::min(next_span, distinct.size() - 1)];
                if (next_span + 1 < distinct.size()) ++next_span;
            }
        }

        float cursor = 0.0f;
        for (UINT32 g = 0; g < run->glyphCount; ++g) {
            const float g_adv = run->glyphAdvances ? run->glyphAdvances[g] : 0.0f;
            const DWRITE_GLYPH_OFFSET g_off = run->glyphOffsets ? run->glyphOffsets[g] : DWRITE_GLYPH_OFFSET{0, 0};
            const uint32_t span_idx = glyph_spans[g];
            if (span_idx == no_index) {
                cursor += g_adv;
                continue;
            }
            TextOutline raw{span_idx, {}};
            TextOutlineSink raw_sink(raw, 0.0f, 0.0f, 1.0f);
            (void)run->fontFace->GetGlyphRunOutline(
                run->fontEmSize, &run->glyphIndices[g], &g_adv, &g_off,
                1, run->isSideways, is_rtl, &raw_sink);
            if (!raw.elements.empty()) {
                float gx = (bx - left_offset_) + (is_rtl ? -cursor : cursor);
                if (g_adv == 0.0f && layout_width_ > 0.0f) {
                    float minx = std::numeric_limits<float>::infinity();
                    float maxx = -std::numeric_limits<float>::infinity();
                    for (const auto& el : raw.elements) {
                        if (el.verb == TextOutlineVerb::Move || el.verb == TextOutlineVerb::Line) {
                            minx = std::min(minx, el.points[0]);
                            maxx = std::max(maxx, el.points[0]);
                        } else if (el.verb == TextOutlineVerb::Cubic) {
                            for (int k = 0; k < 6; k += 2) {
                                minx = std::min(minx, el.points[k]);
                                maxx = std::max(maxx, el.points[k]);
                            }
                        }
                    }
                    if (std::isfinite(minx) && (gx + minx >= layout_width_ * 0.9f || gx + maxx <= 0.0f)) {
                        gx = layout_width_ * 0.5f - (minx + maxx) * 0.5f;
                    }
                }
                TextOutline placed{span_idx, {}};
                placed.elements.reserve(raw.elements.size());
                for (auto el : raw.elements) {
                    if (el.verb == TextOutlineVerb::Move || el.verb == TextOutlineVerb::Line) {
                        el.points[0] = x_ + (gx + el.points[0]) * scale_x_;
                        el.points[1] = baseline_ + el.points[1];
                    } else if (el.verb == TextOutlineVerb::Cubic) {
                        for (int k = 0; k < 6; k += 2) {
                            el.points[k] = x_ + (gx + el.points[k]) * scale_x_;
                            el.points[k + 1] = baseline_ + el.points[k + 1];
                        }
                    }
                    placed.elements.push_back(el);
                }
                split_out_->push_back(std::move(placed));
            }
            cursor += g_adv;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) noexcept override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*,
                                                IUnknown*) noexcept override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL,
                                               IUnknown*) noexcept override { return S_OK; }

private:
    void append_strike(TextOutline& dst, const DWRITE_GLYPH_RUN* run, float origin_x, bool is_rtl) const {
        DWRITE_FONT_METRICS fm{};
        run->fontFace->GetMetrics(&fm);
        float run_w = 0.0f;
        if (run->glyphAdvances) {
            for (UINT32 i = 0; i < run->glyphCount; ++i) run_w += run->glyphAdvances[i];
        }
        if (fm.designUnitsPerEm > 0 && run_w > 0.0f) {
            const float s = run->fontEmSize / static_cast<float>(fm.designUnitsPerEm);
            const float top = baseline_ - static_cast<float>(fm.strikethroughPosition) * s;
            const float thick = std::max(0.5f, static_cast<float>(fm.strikethroughThickness) * s);
            const float x0 = is_rtl ? (origin_x - run_w * scale_x_) : origin_x;
            const float x1 = x0 + run_w * scale_x_;
            dst.elements.push_back({TextOutlineVerb::Move, {x0, top}});
            dst.elements.push_back({TextOutlineVerb::Line, {x1, top}});
            dst.elements.push_back({TextOutlineVerb::Line, {x1, top + thick}});
            dst.elements.push_back({TextOutlineVerb::Line, {x0, top + thick}});
            dst.elements.push_back({TextOutlineVerb::Close, {}});
        }
    }

    TextOutline* single_out_;
    std::vector<TextOutline>* split_out_;
    const ParagraphInput* input_;
    const std::vector<uint32_t>* utf16_spans_;
    float x_, baseline_, left_offset_, layout_width_, scale_x_;
    bool strikethrough_;
    ULONG refs_ = 1;
};

} // namespace

void append_grapheme_outline(TextOutline& outline, std::string_view text, const TextSpan& style, bool rtl,
                             float x, float baseline, float advance) {
    if (advance <= 0 || text.empty()) return;
    const std::wstring utf16 = utf8_to_wide(text);
    if (utf16.empty()) return;
    auto* dw = dwrite_factory();
    ComPtr<IDWriteTextFormat> fmt;
    const auto wfamily = style.font_token == 4 ? L"Consolas" : L"Segoe UI";
    if (FAILED(dw->CreateTextFormat(wfamily, nullptr, static_cast<DWRITE_FONT_WEIGHT>(style.weight),
                                    style.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, style.font_size, L"", fmt.put())))
        return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetReadingDirection(rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(utf16.c_str(), static_cast<UINT32>(utf16.size()),
                                    fmt.get(), 0.0f, 0.0f, layout.put())))
        return;
    if (style.tabular_nums) {
        ComPtr<IDWriteTypography> typo;
        if (SUCCEEDED(dw->CreateTypography(typo.put()))) {
            typo->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
            typo->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 0});
            layout->SetTypography(typo.get(), {0, static_cast<UINT32>(utf16.size())});
        }
    }
    DWRITE_TEXT_METRICS tm{};
    if (FAILED(layout->GetMetrics(&tm)) || tm.widthIncludingTrailingWhitespace <= 0.0f) return;
    const float sx = advance / tm.widthIncludingTrailingWhitespace;
    SimGraphemeRenderer renderer(&outline, nullptr, nullptr, nullptr, x, baseline, tm.left,
                                 tm.widthIncludingTrailingWhitespace, sx, style.strikethrough);
    layout->Draw(nullptr, &renderer, 0, 0);
}

void append_dwrite_split_grapheme_outlines(std::vector<TextOutline>& target_outlines,
                                           const ParagraphInput& input, const Cluster& cluster,
                                           std::span<const Segment> segments, bool rtl,
                                           float x, float baseline, float advance) {
    if (advance <= 0 || segments.empty()) return;
    std::wstring utf16;
    std::vector<uint32_t> utf16_spans;
    struct RangeSpec {
        UINT32 start;
        UINT32 length;
        uint32_t span_index;
    };
    std::vector<RangeSpec> ranges;
    ranges.reserve(segments.size());
    for (const auto& seg : segments) {
        const auto from = std::max(cluster.byte_start, seg.byte_start);
        const auto to = std::min(cluster.byte_end, seg.byte_end);
        const UINT32 start = static_cast<UINT32>(utf16.size());
        if (to > from) {
            const std::wstring part = utf8_to_wide(std::string_view(input.utf8).substr(from, to - from));
            utf16 += part;
            utf16_spans.insert(utf16_spans.end(), part.size(), seg.span_index);
        }
        if (to != cluster.byte_end) {
            // CGJ prevents precomposition across span boundaries so base + mark emit separate glyphs.
            utf16.push_back(L'\x034F');
            utf16_spans.push_back(no_index);
        }
        const UINT32 end = static_cast<UINT32>(utf16.size());
        if (end > start) ranges.push_back({start, end - start, seg.span_index});
    }
    if (utf16.empty() || ranges.empty()) return;

    auto* dw = dwrite_factory();
    const auto& base_style = input.style(ranges.front().span_index);
    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dw->CreateTextFormat(base_style.font_token == 4 ? L"Consolas" : L"Segoe UI", nullptr,
                                    static_cast<DWRITE_FONT_WEIGHT>(base_style.weight),
                                    base_style.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL, base_style.font_size, L"", fmt.put())))
        return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetReadingDirection(rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT);
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dw->CreateTextLayout(utf16.c_str(), static_cast<UINT32>(utf16.size()),
                                    fmt.get(), 0.0f, 0.0f, layout.put())))
        return;

    ComPtr<IDWriteTypography> typo;
    if (SUCCEEDED(dw->CreateTypography(typo.put()))) {
        typo->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
        typo->AddFontFeature({DWRITE_FONT_FEATURE_TAG_KERNING, 0});
    }
    for (const auto& r : ranges) {
        const auto& st = input.style(r.span_index);
        const DWRITE_TEXT_RANGE dr{r.start, r.length};
        layout->SetFontFamilyName(st.font_token == 4 ? L"Consolas" : L"Segoe UI", dr);
        layout->SetFontSize(st.font_size, dr);
        layout->SetFontWeight(static_cast<DWRITE_FONT_WEIGHT>(st.weight), dr);
        layout->SetFontStyle(st.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, dr);
        if (st.tabular_nums && typo) layout->SetTypography(typo.get(), dr);
    }

    DWRITE_TEXT_METRICS tm{};
    if (FAILED(layout->GetMetrics(&tm)) || tm.widthIncludingTrailingWhitespace <= 0.0f) return;
    const float sx = advance / tm.widthIncludingTrailingWhitespace;
    SimGraphemeRenderer renderer(nullptr, &target_outlines, &input, &utf16_spans, x, baseline, tm.left,
                                 tm.widthIncludingTrailingWhitespace, sx, false);
    layout->Draw(nullptr, &renderer, 0, 0);
}

} // namespace text_detail

AnimSlot AnimSlots::create(float value) {
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    const std::lock_guard lock(mutex_);
    if (values_.size() == std::numeric_limits<uint32_t>::max())
        throw std::length_error("canvas animation slots exhausted");
    values_.push_back(value);
    return {static_cast<uint32_t>(values_.size())};
}

void AnimSlots::set(AnimSlot slot, float value) {
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite animation value");
    const std::lock_guard lock(mutex_);
    if (slot.id == 0 || slot.id > values_.size()) throw std::out_of_range("canvas animation slot");
    values_[slot.id - 1] = value;
}

std::vector<float> AnimSlots::snapshot() const {
    const std::lock_guard lock(mutex_);
    return values_;
}

CanvasTextMetrics measure_text(std::string_view text, CanvasFont font, AnimSnapshot slots) {
    const auto size = font.size.slot.id ? resolve_slot(font.size.slot.id, slots) : font.size.value;
    if (size <= 0 || !std::isfinite(size)) return {};
    const auto info = make_dwrite_text_layout(text, font.family, size, font.tabular_nums);
    double width = info.width;
    if (font.tabular_nums && !info.utf16.empty()) {
        CanvasTextOutlineRenderer measure_only(nullptr, Matrix::identity(), 0, 0, info.utf16, true);
        info.layout->Draw(nullptr, &measure_only, 0, 0);
        width += measure_only.extra_width;
    }
    return {static_cast<float>(width), info.ascent, info.descent};
}

bool is_point_in_path(CanvasFrame frame, float x, float y, FillRule rule, AnimSnapshot slots) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    const auto out = replay_d2d(nullptr, 0, 0, frame, slots,
                                [](ID2D1RenderTarget*, const ReplayDrawInfo&, Rect) {});
    if (out.final_path.empty()) return false;
    const auto fm = rule == FillRule::EvenOdd ? D2D1_FILL_MODE_ALTERNATE : D2D1_FILL_MODE_WINDING;
    const auto geom = out.final_path.to_d2d_geometry(d2d_factory(), fm);
    BOOL contains = FALSE;
    return SUCCEEDED(geom->FillContainsPoint(D2D1::Point2F(x, y), nullptr, 0.01f, &contains)) && contains;
}

bool is_point_in_stroke(CanvasFrame frame, float x, float y, AnimSnapshot slots) {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    const auto out = replay_d2d(nullptr, 0, 0, frame, slots,
                                [](ID2D1RenderTarget*, const ReplayDrawInfo&, Rect) {});
    if (!out.transform_valid || out.final_line_width <= 0.0 || out.final_path.empty()) return false;
    Matrix inv;
    if (!out.final_ctm.invert(inv)) return false;
    const auto user_geom = out.final_path.to_d2d_geometry(d2d_factory(), D2D1_FILL_MODE_WINDING, &inv);
    double ux = x, uy = y;
    inv.transform_point(ux, uy);
    BOOL contains = FALSE;
    return SUCCEEDED(user_geom->StrokeContainsPoint(
               D2D1::Point2F(static_cast<FLOAT>(ux), static_cast<FLOAT>(uy)),
               static_cast<FLOAT>(out.final_line_width), nullptr, nullptr, 0.01f, &contains)) && contains;
}

std::vector<Rect> compute_damage_rects(CanvasFrame frame, AnimSnapshot before,
                                       AnimSnapshot after, Rect viewport) {
    std::vector<Rect> damage;
    if (viewport.w <= 0 || viewport.h <= 0 || std::ranges::equal(before, after)) return damage;
    if (try_compute_analytical_damage(frame, before, after, viewport, damage)) return damage;

    auto* factory = d2d_factory();
    const uint32_t vw = static_cast<uint32_t>(std::ceil(viewport.x + viewport.w));
    const uint32_t vh = static_cast<uint32_t>(std::ceil(viewport.y + viewport.h));
    const auto add = [&](ID2D1RenderTarget*, const ReplayDrawInfo& info, Rect clip_rect) {
        if (!info.changed) return;
        Rect area{};
        if (info.bitmap_cmd) {
            area = transform_rect_aabb(info.ctm, info.bitmap_rect.x, info.bitmap_rect.y,
                                       info.bitmap_rect.w, info.bitmap_rect.h);
        } else if (info.path) {
            area = geometry_bounds(factory, *info.path, info.stroke, info.ctm, info.line_width, info.even_odd);
        }
        if (area.w <= 0 || area.h <= 0) return;
        const Rect clip = rect_intersect(viewport, clip_rect);
        const auto push_padded = [&](double left, double top, double right, double bottom) {
            const Rect r = rect_intersect(clip, make_bounds(std::floor(left - 1), std::floor(top - 1),
                                                            std::ceil(right + 1), std::ceil(bottom + 1)));
            push_damage_rect(damage, r);
        };
        const double right = double(area.x) + area.w;
        const double bottom = double(area.y) + area.h;
        push_padded(area.x, area.y, right, bottom);
        if (info.shadow.color.a > 0) {
            const double r = shadow_radius(info.shadow);
            push_padded(area.x + info.shadow.x - r, area.y + info.shadow.y - r,
                        right + info.shadow.x + r, bottom + info.shadow.y + r);
        }
    };
    replay_d2d(nullptr, vw, vh, frame, before, add, &after);
    replay_d2d(nullptr, vw, vh, frame, after, add, &before);
    return damage;
}

BitmapHandle decode_canvas_bitmap(std::span<const uint8_t> encoded) {
    if (encoded.empty() || encoded.size() > CanvasTape::max_bytes)
        throw std::invalid_argument("invalid encoded canvas bitmap size");
    return image_worker().submit(std::packaged_task<CanvasBitmap()>(
        [bytes = std::vector<uint8_t>(encoded.begin(), encoded.end())] {
            return decode_bitmap(bytes);
        })).share();
}

struct CanvasRaster::Image {
    Image(int w, int h)
        : width(w),
          height(h),
          bitmap(create_wic_pbgra(static_cast<uint32_t>(w), static_cast<uint32_t>(h))),
          rt(create_wic_rt(bitmap.get())) {}
    int width, height;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> rt;
};

CanvasRaster::CanvasRaster(int width, int height) {
    validate_size(width, height);
    image_ = std::make_unique<Image>(width, height);
}

CanvasRaster::~CanvasRaster() = default;

void CanvasRaster::render(CanvasFrame frame, AnimSnapshot slots) {
    const Rect area{0, 0, static_cast<float>(image_->width), static_cast<float>(image_->height)};
    redraw(frame, slots, std::span(&area, 1));
}

void CanvasRaster::render_tape(CanvasTape tape) {
    validate_canvas_tape(tape);
    render(tape.bytes);
}

void CanvasRaster::redraw(CanvasFrame frame, AnimSnapshot slots, std::span<const Rect> damage) {
    if (damage.empty()) return;
    for (const auto& rect : damage) {
        if (!std::isfinite(rect.x) || !std::isfinite(rect.y) ||
            !std::isfinite(rect.w) || !std::isfinite(rect.h))
            throw std::invalid_argument("invalid canvas damage rectangle");
    }

    auto* factory = d2d_factory();
    auto* rt = image_->rt.get();
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    // Build combined damage clip geometry.
    ComPtr<ID2D1PathGeometry> damage_geom;
    check_hr(factory->CreatePathGeometry(damage_geom.put()), "damage CreatePathGeometry failed");
    {
        ComPtr<ID2D1GeometrySink> sink;
        check_hr(damage_geom->Open(sink.put()), "damage sink Open failed");
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        for (const auto& r : damage) {
            if (r.w <= 0 || r.h <= 0) continue;
            sink->BeginFigure(D2D1::Point2F(r.x, r.y), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(r.x + r.w, r.y));
            sink->AddLine(D2D1::Point2F(r.x + r.w, r.y + r.h));
            sink->AddLine(D2D1::Point2F(r.x, r.y + r.h));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        }
        check_hr(sink->Close(), "damage sink Close failed");
    }

    // Clear damage region(s) directly in WIC backing bitmap (equivalent to CAIRO_OPERATOR_CLEAR
    // inside the clip region, preserving untouched pixels outside damage rects).
    const bool full_redraw = damage.size() == 1 && damage[0].x <= 0 && damage[0].y <= 0 &&
                             damage[0].x + damage[0].w >= image_->width &&
                             damage[0].y + damage[0].h >= image_->height;
    if (full_redraw) {
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    } else {
        check_hr(rt->EndDraw(), "damage pre-clear EndDraw failed");
        WICRect full{0, 0, image_->width, image_->height};
        ComPtr<IWICBitmapLock> lock;
        check_hr(image_->bitmap->Lock(&full, WICBitmapLockWrite, lock.put()), "damage Lock failed");
        UINT stride = 0, buf_size = 0;
        BYTE* data = nullptr;
        check_hr(lock->GetStride(&stride), "damage GetStride failed");
        check_hr(lock->GetDataPointer(&buf_size, &data), "damage GetDataPointer failed");
        for (const auto& r : damage) {
            if (r.w <= 0 || r.h <= 0) continue;
            const int x0 = std::clamp(static_cast<int>(std::floor(r.x)), 0, image_->width);
            const int y0 = std::clamp(static_cast<int>(std::floor(r.y)), 0, image_->height);
            const int x1 = std::clamp(static_cast<int>(std::ceil(r.x + r.w)), 0, image_->width);
            const int y1 = std::clamp(static_cast<int>(std::ceil(r.y + r.h)), 0, image_->height);
            if (x1 <= x0 || y1 <= y0) continue;
            for (int y = y0; y < y1; ++y) {
                std::memset(data + static_cast<size_t>(y) * stride + static_cast<size_t>(x0) * 4,
                            0, static_cast<size_t>(x1 - x0) * 4);
            }
        }
        lock.reset();
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    if (!full_redraw) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), damage_geom.get()), nullptr);
    }

    try {
        replay_d2d(rt, static_cast<uint32_t>(image_->width), static_cast<uint32_t>(image_->height),
                   frame, slots, [&](ID2D1RenderTarget* cur_rt, const ReplayDrawInfo& info, Rect clip) {
                       if (cur_rt) paint_d2d_draw(cur_rt, factory, info, clip);
                   });
    } catch (...) {
        if (!full_redraw) rt->PopLayer();
        (void)rt->EndDraw();
        throw;
    }

    if (!full_redraw) rt->PopLayer();
    check_hr(rt->EndDraw(), "CanvasRaster::redraw EndDraw failed");
}

RgbaPixel CanvasRaster::pixel_at(int x, int y) const {
    if (x < 0 || y < 0 || x >= image_->width || y >= image_->height)
        throw std::out_of_range("canvas pixel");
    WICRect rc{x, y, 1, 1};
    uint8_t px[4]{};
    check_hr(image_->bitmap->CopyPixels(&rc, 4, sizeof(px), px), "CopyPixels failed");
    return read_pbgra_pixel(px);
}

bool CanvasRaster::probe_far_corner(RgbaPixel expected) const {
    return pixel_at(image_->width - 1, image_->height - 1) == expected;
}

std::vector<uint8_t> CanvasRaster::encode(CanvasImageFormat format) const {
    if (format != CanvasImageFormat::PNG && format != CanvasImageFormat::WebP)
        throw std::invalid_argument("unknown canvas export format");
    const uint32_t width = static_cast<uint32_t>(image_->width);
    const uint32_t height = static_cast<uint32_t>(image_->height);
#if !KOVA_UI_HAS_WEBP
    if (format == CanvasImageFormat::WebP)
        throw std::runtime_error("WebP support is disabled (KOVA_UI_ENABLE_WEBP=OFF)");
#else
    if (format == CanvasImageFormat::WebP &&
        (image_->width > WEBP_MAX_DIMENSION || image_->height > WEBP_MAX_DIMENSION))
        throw std::length_error("canvas size exceeds WebP limits");
#endif

    std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
    {
        WICRect full{0, 0, image_->width, image_->height};
        ComPtr<IWICBitmapLock> lock;
        check_hr(image_->bitmap->Lock(&full, WICBitmapLockRead, lock.put()), "encode Lock failed");
        UINT stride = 0, buf_size = 0;
        BYTE* data = nullptr;
        check_hr(lock->GetStride(&stride), "encode GetStride failed");
        check_hr(lock->GetDataPointer(&buf_size, &data), "encode GetDataPointer failed");
        for (uint32_t y = 0; y < height; ++y) {
            const BYTE* row = data + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < width; ++x) {
                const auto p = read_pbgra_pixel(row + static_cast<size_t>(x) * 4);
                const size_t at = (static_cast<size_t>(y) * width + x) * 4;
                rgba[at + 0] = p.r;
                rgba[at + 1] = p.g;
                rgba[at + 2] = p.b;
                rgba[at + 3] = p.a;
            }
        }
    }

    if (format == CanvasImageFormat::PNG) {
        return wic_detail::encode_rgba_png(rgba.data(), width, height);
    }
#if KOVA_UI_HAS_WEBP
    uint8_t* bytes = nullptr;
    const size_t length = WebPEncodeLosslessRGBA(rgba.data(), image_->width, image_->height,
                                                 image_->width * 4, &bytes);
    const std::unique_ptr<uint8_t, decltype(&WebPFree)> encoded(bytes, WebPFree);
    if (!length) throw std::runtime_error("WebP encoding failed");
    return {encoded.get(), encoded.get() + length};
#else
    throw std::runtime_error("WebP support is disabled (KOVA_UI_ENABLE_WEBP=OFF)");
#endif
}

Canvas::Canvas(int width, int height) : width_(width), height_(height) {
    validate_size(width, height);
}

void Canvas::resize(int width, int height) {
    validate_size(width, height);
    if (width == width_ && height == height_) return;
    width_ = width;
    height_ = height;
    raster_.reset();
}

std::vector<Rect> Canvas::repaint() {
    auto slots = animations_.snapshot();
    const auto revision = recorder_.revision();
    const Rect area{0, 0, static_cast<float>(width_), static_cast<float>(height_)};
    std::vector<Rect> damage;
    if (!raster_ || painted_revision_ != revision) {
        auto raster = std::make_unique<CanvasRaster>(width_, height_);
        raster->render(recorder_.frame(), slots);
        damage.push_back(area);
        raster_ = std::move(raster);
    } else {
        damage = compute_damage_rects(recorder_.frame(), painted_slots_, slots, area);
        try {
            raster_->redraw(recorder_.frame(), slots, damage);
        } catch (...) {
            raster_.reset();
            throw;
        }
    }
    painted_revision_ = revision;
    painted_slots_ = std::move(slots);
    return damage;
}

const CanvasRaster& Canvas::raster() const {
    if (!raster_) throw std::logic_error("canvas needs a repaint");
    return *raster_;
}

CanvasExportRequest OffscreenCanvas::export_image(CanvasImageFormat format) const {
    const auto id = new_request_id();
    const auto frame = context().frame();
    auto job = [id, width = width(), height = height(), format, slots = animations().snapshot(),
                bytes = std::vector(frame.begin(), frame.end())] {
        CanvasRaster raster(width, height);
        raster.render(bytes, slots);
        return CanvasExport{id, raster.encode(format)};
    };
    return {id, image_worker().submit(std::packaged_task<CanvasExport()>(std::move(job)))};
}

bool OffscreenCanvas::probe_far_corner(RgbaPixel expected) const {
    CanvasRaster raster(width(), height());
    raster.render(context().frame(), animations().snapshot());
    return raster.probe_far_corner(expected);
}

} // namespace kova::ui

#endif // defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
