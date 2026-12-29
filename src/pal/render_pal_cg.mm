#include "kova/pal/kova_render_pal.h"
#if defined(__APPLE__)
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
namespace {
std::atomic<int> g_test_fail_stage{0};
template <class T, auto Fn> struct ScopedRef {
    T ref = nullptr;
    explicit ScopedRef(T r = nullptr) : ref(r) {}
    ~ScopedRef() { if (ref) Fn(ref); }
    ScopedRef(const ScopedRef&) = delete;
    ScopedRef& operator=(const ScopedRef&) = delete;
    void reset(T r = nullptr) { if (ref) Fn(ref); ref = r; }
    explicit operator bool() const { return ref != nullptr; }
};
struct Color4 { CGFloat r = 0, g = 0, b = 0, a = 1; };
struct Shadow4 { Color4 c{0, 0, 0, 0}; CGFloat dx = 0, dy = 0, blur = 0; };
struct GradStop { CGFloat off; Color4 c; };
struct Paint { Color4 c{0, 0, 0, 1}; int grad_kind = 0; CGFloat g[7]{}; CGAffineTransform gm = CGAffineTransformIdentity; std::vector<GradStop> stops; };
struct State { Paint fill, stroke; Shadow4 shadow; CGFloat lw = 1; CGAffineTransform m = CGAffineTransformIdentity; bool valid = true; };
inline bool rd_u32(const uint8_t*& p, const uint8_t* e, uint32_t& o) { if (size_t(e - p) < 4) return false; std::memcpy(&o, p, 4); p += 4; return true; }
inline bool validate_outline(const uint8_t* bp, const uint8_t* be) {
    while (bp < be) {
        const uint8_t vb = *bp++;
        if (vb > 3) return false;
        const int nf = (vb <= 1) ? 2 : (vb == 2 ? 6 : 0);
        if (size_t(be - bp) < size_t(nf) * 4u) return false;
        for (int k = 0; k < nf; ++k) {
            float pt = 0;
            std::memcpy(&pt, bp, 4);
            bp += 4;
            if (!std::isfinite(pt)) return false;
        }
    }
    return true;
}
inline Color4 clamp_c(const double* v) { return {CGFloat(std::clamp(v[0], 0., 1.)), CGFloat(std::clamp(v[1], 0., 1.)), CGFloat(std::clamp(v[2], 0., 1.)), CGFloat(std::clamp(v[3], 0., 1.))}; }
CGGradientRef make_cg_grad(CGColorSpaceRef cs, const std::vector<GradStop>& st) {
    if (st.empty()) return nullptr;
    std::vector<CGFloat> comps, locs; comps.reserve(st.size() * 4); locs.reserve(st.size());
    for (const auto& s : st) { comps.insert(comps.end(), {s.c.r, s.c.g, s.c.b, s.c.a}); locs.push_back(s.off); }
    return CGGradientCreateWithColorComponents(cs, comps.data(), locs.data(), st.size());
}
bool draw_paint_path(CGContextRef ctx, CGColorSpaceRef cs, CGMutablePathRef path, bool stroke, bool eo, const State& st) {
    if (!path || CGPathIsEmpty(path) || !st.valid) return true;
    const Paint& pt = stroke ? st.stroke : st.fill;
    CGContextSaveGState(ctx);
    if (st.shadow.c.a > 0 && (st.shadow.dx != 0 || st.shadow.dy != 0 || st.shadow.blur > 0)) {
        CGFloat comps[4] = {st.shadow.c.r, st.shadow.c.g, st.shadow.c.b, st.shadow.c.a};
        ScopedRef<CGColorRef, CGColorRelease> sc(CGColorCreate(cs, comps));
        if (!sc) { CGContextRestoreGState(ctx); return false; }
        CGContextSetShadowWithColor(ctx, CGSizeMake(st.shadow.dx, -st.shadow.dy), st.shadow.blur, sc.ref);
    }
    if (pt.grad_kind == 0) {
        CGContextBeginPath(ctx); CGContextAddPath(ctx, path);
        if (stroke) { CGContextSetRGBStrokeColor(ctx, pt.c.r, pt.c.g, pt.c.b, pt.c.a); CGContextSetLineWidth(ctx, st.lw); CGContextStrokePath(ctx); }
        else { CGContextSetRGBFillColor(ctx, pt.c.r, pt.c.g, pt.c.b, pt.c.a); if (eo) CGContextEOFillPath(ctx); else CGContextFillPath(ctx); }
    } else if (!pt.stops.empty()) {
        ScopedRef<CGGradientRef, CGGradientRelease> gr(make_cg_grad(cs, pt.stops));
        if (!gr) { CGContextRestoreGState(ctx); return false; }
        CGContextBeginPath(ctx); CGContextAddPath(ctx, path);
        if (stroke) { CGContextSetLineWidth(ctx, st.lw); CGContextReplacePathWithStrokedPath(ctx); CGContextClip(ctx); }
        else if (eo) CGContextEOClip(ctx); else CGContextClip(ctx);
        CGContextConcatCTM(ctx, CGAffineTransformConcat(CGAffineTransformInvert(st.m), pt.gm));
        const CGGradientDrawingOptions opts = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
        if (pt.grad_kind == 1) CGContextDrawLinearGradient(ctx, gr.ref, CGPointMake(pt.g[1], pt.g[2]), CGPointMake(pt.g[3], pt.g[4]), opts);
        else CGContextDrawRadialGradient(ctx, gr.ref, CGPointMake(pt.g[1], pt.g[2]), std::max<CGFloat>(0, pt.g[3]), CGPointMake(pt.g[4], pt.g[5]), std::max<CGFloat>(0, pt.g[6]), opts);
    }
    CGContextRestoreGState(ctx);
    return true;
}
void premul_rgba(const uint8_t* src, uint32_t s_str, uint8_t* dst, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* sr = src + size_t(y) * s_str; uint8_t* dr = dst + size_t(y) * w * 4u;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = sr + x * 4u; const uint32_t a = p[3];
            dr[x * 4 + 0] = uint8_t((p[0] * a + 127u) / 255u); dr[x * 4 + 1] = uint8_t((p[1] * a + 127u) / 255u);
            dr[x * 4 + 2] = uint8_t((p[2] * a + 127u) / 255u); dr[x * 4 + 3] = uint8_t(a); } } }
void unpremul_rgba(const uint8_t* src, uint8_t* dst, uint32_t d_str, uint32_t w, int x0, int y0, int x1, int y1, int bx0, int by0) {
    for (int y = y0; y < y1; ++y) {
        const uint8_t* sr = src + size_t(y - by0) * w * 4u; uint8_t* dr = dst + size_t(y) * d_str;
        for (int x = x0; x < x1; ++x) {
            const uint8_t* p = sr + size_t(x - bx0) * 4u; const uint32_t a = p[3]; uint8_t* d = dr + x * 4u;
            if (a == 255) { std::memcpy(d, p, 4); continue; }
            d[3] = uint8_t(a);
            for (int c = 0; c < 3; ++c) d[c] = a ? uint8_t(std::min(255u, (p[c] * 255u + a / 2u) / a)) : 0;
        }
    }
}
bool draw_backdrop(CGContextRef ctx, const double* v, uint32_t tint) {
    const CGRect rect = CGRectMake(v[0], v[1], v[2], v[3]);
    const CGFloat radius = std::min(v[4], std::min(v[2], v[3]) * 0.5);
    ScopedRef<CGPathRef, CGPathRelease> shape(CGPathCreateWithRoundedRect(rect, radius, radius, nullptr));
    if (!shape) return false;
    CGContextSaveGState(ctx);
    CGContextBeginPath(ctx);
    CGContextAddPath(ctx, shape.ref);
    CGContextClip(ctx);
    if (v[5] > 0 && (tint & 255) != 255 && !CGRectIsEmpty(CGContextGetClipBoundingBox(ctx))) {
        // The snapshot and Gaussian sigma are in backing pixels. Render only
        // the clipped output, sampling the uncut backdrop across its edges.
        ScopedRef<CGImageRef, CGImageRelease> snapshot(CGBitmapContextCreateImage(ctx));
        if (!snapshot) { CGContextRestoreGState(ctx); return false; }
        static CIContext* const filters = [CIContext contextWithOptions:@{kCIContextWorkingColorSpace: NSNull.null}];
        CIImage* source = [CIImage imageWithCGImage:snapshot.ref];
        CIImage* blurred = [[source imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:v[5]];
        CGContextConcatCTM(ctx, CGAffineTransformInvert(CGContextGetCTM(ctx)));
        const CGRect area = CGRectIntegral(CGContextGetClipBoundingBox(ctx));
        ScopedRef<CGImageRef, CGImageRelease> result([filters createCGImage:blurred fromRect:area]);
        if (!result) { CGContextRestoreGState(ctx); return false; }
        CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        CGContextDrawImage(ctx, area, result.ref);
        CGContextSetBlendMode(ctx, kCGBlendModeNormal);
    }
    CGContextSetRGBFillColor(ctx, (tint >> 24) / 255., ((tint >> 16) & 255) / 255.,
                             ((tint >> 8) & 255) / 255., (tint & 255) / 255.);
    CGContextFillRect(ctx, CGContextGetClipBoundingBox(ctx));
    CGContextRestoreGState(ctx);
    return true;
}
bool replay_cg_impl(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips, bool full_backdrop = false) {
    auto clamp_i = [](double val, uint32_t lim) { return int(std::clamp(val, 0.0, double(lim))); };
    int bx0 = 0, by0 = 0, bx1 = int(width), by1 = int(height); bool all_int_clips = true;
    std::vector<CGRect> rs;
    if (!full_backdrop && clip_rects && clip_count > 0) { bx0 = int(width); by0 = int(height); bx1 = 0; by1 = 0; rs.reserve(clip_count);
        for (size_t i = 0; i < clip_count; ++i) { const auto& c = clip_rects[i]; const double x_end = double(c.x) + double(c.w), y_end = double(c.y) + double(c.h);
            if (!(c.w > 0 && c.h > 0) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(x_end) || !std::isfinite(y_end)) continue;
            rs.push_back(CGRectMake(c.x, c.y, c.w, c.h));
            const int x0 = clamp_i(std::floor(double(c.x)), width), y0 = clamp_i(std::floor(double(c.y)), height), x1 = clamp_i(std::ceil(x_end), width), y1 = clamp_i(std::ceil(y_end), height);
            if (x1 > x0 && y1 > y0) { bx0 = std::min(bx0, x0); by0 = std::min(by0, y0); bx1 = std::max(bx1, x1); by1 = std::max(by1, y1);
                if (std::floor(double(c.x)) != double(c.x) || std::floor(double(c.y)) != double(c.y) || std::floor(x_end) != x_end || std::floor(y_end) != y_end) all_int_clips = false; } }
    }
    const bool empty_clip = (bx1 <= bx0 || by1 <= by0);
    if (empty_clip && tape_len == 0) return true;
    const uint32_t sw = empty_clip ? 1u : uint32_t(bx1 - bx0), sh = empty_clip ? 1u : uint32_t(by1 - by0);
    std::unique_ptr<uint8_t[]> pm(new (std::nothrow) uint8_t[size_t(sw) * sh * 4u]()); if (!pm) return false;
    if (!empty_clip && (!clear_clips || !all_int_clips)) premul_rgba(rgba + size_t(by0) * stride + size_t(bx0) * 4u, stride, pm.get(), sw, sh);
    ScopedRef<CGColorSpaceRef, CGColorSpaceRelease> cs(CGColorSpaceCreateDeviceRGB()); if (!cs) return false;
    ScopedRef<CGContextRef, CGContextRelease> ctx(CGBitmapContextCreate(pm.get(), sw, sh, 8, size_t(sw) * 4u, cs.ref, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)); if (!ctx) return false;
    CGContextTranslateCTM(ctx.ref, 0, sh); CGContextScaleCTM(ctx.ref, 1, -1); if (!empty_clip) CGContextTranslateCTM(ctx.ref, -CGFloat(bx0), -CGFloat(by0));
    if (empty_clip) CGContextClipToRect(ctx.ref, CGRectZero); else if (!full_backdrop && clip_rects && clip_count > 0) { if (!rs.empty()) CGContextClipToRects(ctx.ref, rs.data(), rs.size()); else CGContextClipToRect(ctx.ref, CGRectZero); }
    if (!empty_clip && clear_clips && !all_int_clips) CGContextClearRect(ctx.ref, CGRectMake(bx0, by0, sw, sh));
    ScopedRef<CGMutablePathRef, CGPathRelease> path(CGPathCreateMutable());
    if (!path) return false;
    State st; std::vector<State> stk; Paint* agrad = nullptr;
    struct Mask { State sv; Paint pt; size_t d; }; std::vector<Mask> masks;
    const uint8_t* p = tape_bytes; const uint8_t* end = tape_bytes + tape_len; bool ok = true;
    constexpr uint8_t kArity[31] = {0,2,2,4,6,5,7,4,5,0,0,0,2,1,2,6,4,4,1,5,7,5,7,1,1,0,3,6,4,4,0};
    auto mul_m = [&](CGAffineTransform a) { st.m = CGAffineTransformConcat(a, st.m); double det = st.m.a * st.m.d - st.m.b * st.m.c;
        st.valid = std::isfinite(det) && std::abs(det) > 1e-12; if (st.valid) CGContextConcatCTM(ctx.ref, a); };
    while (p < end && ok) {
        uint32_t hdr = 0; if (!rd_u32(p, end, hdr)) { ok = false; break; }
        const uint8_t op = hdr & 0xffu, argc = (hdr >> 8) & 0xffu, am = (hdr >> 16) & 0xffu, fl = (hdr >> 24) & 0xffu;
        const bool argc_ok = op == 32 ? (argc == 6 && !fl) : (op <= 30) && ((op == 23 || op == 24) ? (argc <= 1) : (argc == kArity[op]));
        if (!argc_ok || (fl & 0x10u) != 0 || (am >> argc) != 0 || size_t(end - p) < size_t(argc) * 4u) { ok = false; break; }
        double v[7]{};
        for (uint8_t i = 0; i < argc; ++i) {
            uint32_t w = 0; rd_u32(p, end, w);
            if (am & (1u << i)) { if (!anim_slots || !w || w > slot_count) { ok = false; break; } v[i] = anim_slots[w - 1]; }
            else v[i] = std::bit_cast<float>(w);
            if (!std::isfinite(v[i])) { ok = false; break; }
        }
        if (!ok) break; if (op != 21) agrad = nullptr;
        switch (op) {
        case 0: path.reset(CGPathCreateMutable()); if (!path) { ok = false; break; } break;
        case 1: if (st.valid) CGPathMoveToPoint(path.ref, &st.m, v[0], v[1]); break;
        case 2: if (st.valid) CGPathAddLineToPoint(path.ref, &st.m, v[0], v[1]); break;
        case 3: if (st.valid) CGPathAddQuadCurveToPoint(path.ref, &st.m, v[0], v[1], v[2], v[3]); break;
        case 4: if (st.valid) CGPathAddCurveToPoint(path.ref, &st.m, v[0], v[1], v[2], v[3], v[4], v[5]); break;
        case 5: if (st.valid) CGPathAddArcToPoint(path.ref, &st.m, v[0], v[1], v[2], v[3], std::max(0., v[4])); break;
        case 6: if (st.valid) CGPathAddLineToPoint(path.ref, &st.m, v[5], v[6]); break;
        case 7: if (st.valid) CGPathAddRect(path.ref, &st.m, CGRectMake(v[0], v[1], v[2], v[3])); break;
        case 8: if (st.valid) {
            const CGRect rc = CGRectStandardize(CGRectMake(v[0], v[1], v[2], v[3]));
            const CGFloat r = std::clamp<CGFloat>(v[4], 0, std::min(rc.size.width, rc.size.height) * CGFloat(0.5));
            if (r == 0) CGPathAddRect(path.ref, &st.m, rc);
            else CGPathAddRoundedRect(path.ref, &st.m, rc, r, r);
        } break;
        case 9: CGPathCloseSubpath(path.ref); break;
        case 10: stk.push_back(st); CGContextSaveGState(ctx.ref); break;
        case 11: if (!masks.empty() && masks.back().d == stk.size()) { ok = false; break; }
                 if (!stk.empty()) { st = std::move(stk.back()); stk.pop_back(); CGContextRestoreGState(ctx.ref); } break;
        case 12: mul_m(CGAffineTransformMakeTranslation(v[0], v[1])); break;
        case 13: mul_m(CGAffineTransformMakeRotation(v[0])); break;
        case 14: mul_m(CGAffineTransformMakeScale(v[0], v[1])); break;
        case 15: mul_m(CGAffineTransformMake(v[0], v[1], v[2], v[3], v[4], v[5])); break;
        case 16: st.fill = {clamp_c(v), 0, {}, st.m, {}}; break; case 17: st.stroke = {clamp_c(v), 0, {}, st.m, {}}; break;
        case 18: st.lw = std::max<CGFloat>(0, v[0]); break;
        case 19: case 20: agrad = (v[0] == 0.0) ? &st.fill : &st.stroke; agrad->grad_kind = (op == 19) ? 1 : 2;
            agrad->stops.clear(); agrad->gm = st.m; for (int i = 0; i < argc; ++i) agrad->g[i] = v[i]; break;
        case 21: if (!agrad || !agrad->grad_kind) { ok = false; break; } agrad->stops.push_back({CGFloat(std::clamp(v[0], 0., 1.)), clamp_c(v + 1)}); break;
        case 22: st.shadow = {clamp_c(v), CGFloat(v[4]), CGFloat(v[5]), CGFloat(std::max(0., v[6]))}; break;
        case 23: if (!CGPathIsEmpty(path.ref)) {
            // Path points already include st.m. Restore the CTM before clipping
            // because the clip must survive until the matching tape restore.
            CGContextSaveGState(ctx.ref);
            CGContextConcatCTM(ctx.ref, CGAffineTransformInvert(st.m));
            CGContextBeginPath(ctx.ref); CGContextAddPath(ctx.ref, path.ref);
            CGContextRestoreGState(ctx.ref);
            if ((fl & 1) || v[0] != 0) CGContextEOClip(ctx.ref); else CGContextClip(ctx.ref); } break;
        case 24: CGContextSaveGState(ctx.ref); CGContextConcatCTM(ctx.ref, CGAffineTransformInvert(st.m));
            if (!draw_paint_path(ctx.ref, cs.ref, path.ref, false, (fl & 1) || v[0] != 0, st)) ok = false;
            CGContextRestoreGState(ctx.ref); break;
        case 25: if (st.lw > 0) { CGContextSaveGState(ctx.ref); CGContextConcatCTM(ctx.ref, CGAffineTransformInvert(st.m));
            if (!draw_paint_path(ctx.ref, cs.ref, path.ref, true, false, st)) ok = false;
            CGContextRestoreGState(ctx.ref); } break;
        case 26: { uint32_t tl = 0, fln = 0; if (!rd_u32(p, end, tl) || !rd_u32(p, end, fln) || size_t(end - p) < size_t(tl) + size_t(fln)) { ok = false; break; }
            const uint8_t* txt_bytes = p; p += tl;
            const uint8_t* fam_bytes = p; p += fln;
            if (tl > uint32_t(INT32_MAX) || v[2] >= double(INT32_MAX) / 1024.0) { ok = false; break; }
            NSString* ns = tl ? [[NSString alloc] initWithBytes:txt_bytes length:tl encoding:NSUTF8StringEncoding] : @"";
            if (tl > 0 && !ns) { ok = false; break; }
            NSString* fm = (fln && std::memchr(fam_bytes, '\0', fln) == nullptr)
                ? [[NSString alloc] initWithBytes:fam_bytes length:fln encoding:NSUTF8StringEncoding] : nil;
            if (!fm || fm.length == 0) fm = @"Helvetica";
            if (st.valid && v[2] > 0 && ns.length > 0) {
                const int fail_stage = g_test_fail_stage.load(std::memory_order_relaxed);
                if (fail_stage == 4) @throw [NSException exceptionWithName:NSGenericException reason:@"test" userInfo:nil];
                ScopedRef<CTFontRef, CFRelease> f(fail_stage == 1 ? nullptr : CTFontCreateWithName((__bridge CFStringRef)fm, v[2], nullptr));
                if (!f) { ok = false; break; }
                CGFloat comps[4] = {st.fill.c.r, st.fill.c.g, st.fill.c.b, st.fill.c.a};
                ScopedRef<CGColorRef, CGColorRelease> cc(fail_stage == 2 ? nullptr : CGColorCreate(cs.ref, comps));
                if (!cc) { ok = false; break; }
                NSDictionary* at = @{(__bridge NSString*)kCTFontAttributeName: (__bridge id)f.ref,
                                     (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)cc.ref};
                NSAttributedString* as = [[NSAttributedString alloc] initWithString:ns attributes:at];
                ScopedRef<CTLineRef, CFRelease> ln((fail_stage == 3 || !as) ? nullptr : CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as));
                if (!ln) { ok = false; break; }
                CGContextSaveGState(ctx.ref); CGContextSetTextMatrix(ctx.ref, CGAffineTransformMakeScale(1, -1));
                CGContextSetTextPosition(ctx.ref, v[0], v[1]); CTLineDraw(ln.ref, ctx.ref); CGContextRestoreGState(ctx.ref);
            } break; }
        case 27: { uint32_t bl = 0; if (!rd_u32(p, end, bl) || size_t(end - p) < bl) { ok = false; break; }
            const uint8_t* bp = p; const uint8_t* be = p + bl; p += bl;
            if (!validate_outline(bp, be)) { ok = false; break; }
            if (!st.valid || !bl) break;
            ScopedRef<CGMutablePathRef, CGPathRelease> gp(CGPathCreateMutable());
            if (!gp) { ok = false; break; }
            CGAffineTransform tr = CGAffineTransformTranslate(st.m, v[0], v[1]);
            while (bp < be) { uint8_t vb = *bp++; int nf = (vb <= 1) ? 2 : (vb == 2 ? 6 : 0);
                float pts[6]{}; if (nf) { std::memcpy(pts, bp, size_t(nf) * 4u); bp += size_t(nf) * 4u; }
                if (vb == 0) CGPathMoveToPoint(gp.ref, &tr, pts[0], pts[1]); else if (vb == 1) CGPathAddLineToPoint(gp.ref, &tr, pts[0], pts[1]);
                else if (vb == 2) CGPathAddCurveToPoint(gp.ref, &tr, pts[0], pts[1], pts[2], pts[3], pts[4], pts[5]); else CGPathCloseSubpath(gp.ref); }
            State gst = st; gst.fill = {clamp_c(v + 2), 0, {}, st.m, {}};
            CGContextSaveGState(ctx.ref); CGContextConcatCTM(ctx.ref, CGAffineTransformInvert(st.m));
            if (!draw_paint_path(ctx.ref, cs.ref, gp.ref, false, false, gst)) ok = false;
            CGContextRestoreGState(ctx.ref); break; }
        case 28: { uint32_t bw = 0, bh = 0; if (!rd_u32(p, end, bw) || !rd_u32(p, end, bh) || !bw || !bh || bw > UINT32_MAX / 4u || bw > size_t(end - p) / 4u / bh) { ok = false; break; }
            const uint32_t bstr = bw * 4u; const size_t nb = size_t(bstr) * bh; const uint8_t* px = p; p += nb; if (!st.valid || v[2] <= 0 || v[3] <= 0) break;
            std::unique_ptr<uint8_t[]> bpm(new (std::nothrow) uint8_t[nb]); if (!bpm) { ok = false; break; }
            premul_rgba(px, bstr, bpm.get(), bw, bh);
            ScopedRef<CGDataProviderRef, CGDataProviderRelease> dp(CGDataProviderCreateWithData(nullptr, bpm.get(), nb, nullptr));
            if (!dp) { ok = false; break; }
            ScopedRef<CGImageRef, CGImageRelease> im(CGImageCreate(bw, bh, 8, 32, bstr, cs.ref, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big, dp.ref, nullptr, true, kCGRenderingIntentDefault));
            if (!im) { ok = false; break; }
            CGContextSaveGState(ctx.ref); CGContextTranslateCTM(ctx.ref, v[0], v[1] + v[3]); CGContextScaleCTM(ctx.ref, 1, -1);
            CGContextDrawImage(ctx.ref, CGRectMake(0, 0, v[2], v[3]), im.ref); CGContextRestoreGState(ctx.ref); break; }
        case 29: if (masks.size() >= 16) { ok = false; break; } masks.push_back({st, {{}, 1, {0, CGFloat(v[0]), CGFloat(v[1]), CGFloat(v[2]), CGFloat(v[3])}, st.m, {}}, stk.size()});
            agrad = &masks.back().pt; CGContextBeginTransparencyLayer(ctx.ref, nullptr); CGContextSaveGState(ctx.ref); break;
        case 30: if (masks.empty() || masks.back().d != stk.size()) { ok = false; break; }
            CGContextRestoreGState(ctx.ref); CGContextSetBlendMode(ctx.ref, kCGBlendModeDestinationIn);
            if (ScopedRef<CGGradientRef, CGGradientRelease> gr(make_cg_grad(cs.ref, masks.back().pt.stops)); gr) { const auto& g = masks.back().pt.g;
                CGContextDrawLinearGradient(ctx.ref, gr.ref, CGPointMake(g[1], g[2]), CGPointMake(g[3], g[4]), kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
            } else ok = false;
            st = std::move(masks.back().sv); masks.pop_back(); CGContextEndTransparencyLayer(ctx.ref); break;
        case 32: {
            uint32_t tint;
            if (!rd_u32(p, end, tint) || v[2] < 0 || v[3] < 0 || v[4] < 0 || v[5] < 0 || v[5] > 250) {
                ok = false; break;
            }
            if (!st.valid || !v[2] || !v[3] || empty_clip) break;
            if (!full_backdrop && clip_rects && clip_count && v[5] > 0 && (tint & 255) != 255 &&
                !(rs.size() == 1 && CGRectContainsRect(rs.front(), CGRectMake(0, 0, width, height)))) {
                // Damage bounds restrict writes, but a blur reads adjacent pixels.
                // Replay once without the damage clip, retaining clipped writeback.
                return replay_cg_impl(rgba, width, height, stride, tape_bytes, tape_len,
                                      anim_slots, slot_count, clip_rects, clip_count, clear_clips, true);
            }
            ok = draw_backdrop(ctx.ref, v, tint);
            break;
        }
        default: ok = false; break;
        }
    }
    if (!masks.empty()) ok = false;
    if (ok && !empty_clip) { if (clip_rects && clip_count > 0) {
            for (size_t i = 0; i < clip_count; ++i) { const auto& c = clip_rects[i]; const double x_end = double(c.x) + double(c.w), y_end = double(c.y) + double(c.h);
                if (!(c.w > 0 && c.h > 0) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(x_end) || !std::isfinite(y_end)) continue;
                const int x0 = clamp_i(std::floor(double(c.x)), width), y0 = clamp_i(std::floor(double(c.y)), height), x1 = clamp_i(std::ceil(x_end), width), y1 = clamp_i(std::ceil(y_end), height);
                if (x1 > x0 && y1 > y0) unpremul_rgba(pm.get(), rgba, stride, sw, x0, y0, x1, y1, bx0, by0); }
        } else unpremul_rgba(pm.get(), rgba, stride, sw, 0, 0, int(width), int(height), 0, 0); }
    return ok;
}
} // namespace
extern "C" void kova_pal_render_tape_set_test_fail_stage(int stage) {
    g_test_fail_stage.store(stage, std::memory_order_relaxed);
}
extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || !width || !height || width > uint32_t(INT32_MAX) || height > uint32_t(INT32_MAX) || width > stride / 4u || width > SIZE_MAX / 4u / height || (!tape_bytes && tape_len > 0) || (!anim_slots && slot_count > 0) || (!clip_rects && clip_count > 0)) return false;
    bool ok = false;
    @autoreleasepool {
        @try {
            try {
                ok = replay_cg_impl(rgba, width, height, stride, tape_bytes, tape_len, anim_slots, slot_count, clip_rects, clip_count, clear_clips);
            } catch (...) { ok = false; }
        } @catch (...) { ok = false; }
    }
    return ok;
}
#endif
