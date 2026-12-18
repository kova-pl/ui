#include "kova/pal/kova_render_pal.h"
#if defined(__APPLE__)
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
namespace {
struct Color4 { CGFloat r = 0, g = 0, b = 0, a = 1; };
struct Shadow4 { Color4 c{0, 0, 0, 0}; CGFloat dx = 0, dy = 0, blur = 0; };
struct GradStop { CGFloat off; Color4 c; };
struct Paint { Color4 c{0, 0, 0, 1}; int grad_kind = 0; CGFloat g[7]{}; CGAffineTransform gm = CGAffineTransformIdentity; std::vector<GradStop> stops; };
struct State { Paint fill, stroke; Shadow4 shadow; CGFloat lw = 1; CGAffineTransform m = CGAffineTransformIdentity; bool valid = true; };
inline bool rd_u32(const uint8_t*& p, const uint8_t* e, uint32_t& o) { if (size_t(e - p) < 4) return false; std::memcpy(&o, p, 4); p += 4; return true; }
inline Color4 clamp_c(const double* v) { return {CGFloat(std::clamp(v[0], 0., 1.)), CGFloat(std::clamp(v[1], 0., 1.)), CGFloat(std::clamp(v[2], 0., 1.)), CGFloat(std::clamp(v[3], 0., 1.))}; }
CGGradientRef make_cg_grad(CGColorSpaceRef cs, const std::vector<GradStop>& st) {
    if (st.empty()) return nullptr;
    std::vector<CGFloat> comps, locs; comps.reserve(st.size() * 4); locs.reserve(st.size());
    for (const auto& s : st) { comps.insert(comps.end(), {s.c.r, s.c.g, s.c.b, s.c.a}); locs.push_back(s.off); }
    return CGGradientCreateWithColorComponents(cs, comps.data(), locs.data(), st.size());
}
void draw_paint_path(CGContextRef ctx, CGColorSpaceRef cs, CGMutablePathRef path, bool stroke, bool eo, const State& st) {
    if (!path || CGPathIsEmpty(path) || !st.valid) return;
    const Paint& pt = stroke ? st.stroke : st.fill;
    CGContextSaveGState(ctx);
    if (st.shadow.c.a > 0 && (st.shadow.dx != 0 || st.shadow.dy != 0 || st.shadow.blur > 0)) {
        CGFloat comps[4] = {st.shadow.c.r, st.shadow.c.g, st.shadow.c.b, st.shadow.c.a};
        CGColorRef sc = CGColorCreate(cs, comps);
        CGContextSetShadowWithColor(ctx, CGSizeMake(st.shadow.dx, -st.shadow.dy), st.shadow.blur, sc);
        CGColorRelease(sc);
    }
    if (pt.grad_kind == 0) {
        CGContextBeginPath(ctx); CGContextAddPath(ctx, path);
        if (stroke) { CGContextSetRGBStrokeColor(ctx, pt.c.r, pt.c.g, pt.c.b, pt.c.a); CGContextSetLineWidth(ctx, st.lw); CGContextStrokePath(ctx); }
        else { CGContextSetRGBFillColor(ctx, pt.c.r, pt.c.g, pt.c.b, pt.c.a); if (eo) CGContextEOFillPath(ctx); else CGContextFillPath(ctx); }
    } else if (CGGradientRef gr = make_cg_grad(cs, pt.stops)) {
        CGContextBeginPath(ctx); CGContextAddPath(ctx, path);
        if (stroke) { CGContextSetLineWidth(ctx, st.lw); CGContextReplacePathWithStrokedPath(ctx); CGContextClip(ctx); }
        else if (eo) CGContextEOClip(ctx); else CGContextClip(ctx);
        CGContextConcatCTM(ctx, CGAffineTransformConcat(CGAffineTransformInvert(st.m), pt.gm));
        const CGGradientDrawingOptions opts = kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation;
        if (pt.grad_kind == 1) CGContextDrawLinearGradient(ctx, gr, CGPointMake(pt.g[1], pt.g[2]), CGPointMake(pt.g[3], pt.g[4]), opts);
        else CGContextDrawRadialGradient(ctx, gr, CGPointMake(pt.g[1], pt.g[2]), std::max<CGFloat>(0, pt.g[3]), CGPointMake(pt.g[4], pt.g[5]), std::max<CGFloat>(0, pt.g[6]), opts);
        CGGradientRelease(gr);
    }
    CGContextRestoreGState(ctx);
}
void premul_rgba(const uint8_t* src, uint32_t s_str, uint8_t* dst, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* sr = src + size_t(y) * s_str; uint8_t* dr = dst + size_t(y) * w * 4u;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = sr + x * 4u; const uint32_t a = p[3];
            dr[x * 4 + 0] = uint8_t((p[0] * a + 127u) / 255u); dr[x * 4 + 1] = uint8_t((p[1] * a + 127u) / 255u);
            dr[x * 4 + 2] = uint8_t((p[2] * a + 127u) / 255u); dr[x * 4 + 3] = uint8_t(a); } } }
void unpremul_rgba(const uint8_t* src, uint8_t* dst, uint32_t d_str, uint32_t w, int x0, int y0, int x1, int y1) {
    for (int y = y0; y < y1; ++y) {
        const uint8_t* sr = src + size_t(y) * w * 4u; uint8_t* dr = dst + size_t(y) * d_str;
        for (int x = x0; x < x1; ++x) {
            const uint8_t* p = sr + x * 4u; const uint32_t a = p[3]; uint8_t* d = dr + x * 4u;
            if (a == 255) { std::memcpy(d, p, 4); continue; }
            d[3] = uint8_t(a);
            for (int c = 0; c < 3; ++c) d[c] = a ? uint8_t(std::min(255u, (p[c] * 255u + a / 2u) / a)) : 0;
        }
    }
}
} // namespace
extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || !width || !height || width > uint32_t(INT32_MAX) || height > uint32_t(INT32_MAX) || width > stride / 4u || width > SIZE_MAX / 4u / height || (!tape_bytes && tape_len > 0) || (!clip_rects && clip_count > 0)) return false;
    std::unique_ptr<uint8_t[]> pm(new (std::nothrow) uint8_t[size_t(width) * height * 4u]()); if (!pm) return false;
    premul_rgba(rgba, stride, pm.get(), width, height); CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB(); if (!cs) return false;
    CGContextRef ctx = CGBitmapContextCreate(pm.get(), width, height, 8, size_t(width) * 4u, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!ctx) { CGColorSpaceRelease(cs); return false; }
    CGContextTranslateCTM(ctx, 0, height); CGContextScaleCTM(ctx, 1, -1);
    if (clip_rects && clip_count > 0) {
        std::vector<CGRect> rs; rs.reserve(clip_count);
        for (size_t i = 0; i < clip_count; ++i) rs.push_back(CGRectMake(clip_rects[i].x, clip_rects[i].y, clip_rects[i].w, clip_rects[i].h));
        CGContextClipToRects(ctx, rs.data(), rs.size());
    }
    if (clear_clips) CGContextClearRect(ctx, CGRectMake(0, 0, width, height));
    CGMutablePathRef path = CGPathCreateMutable(); if (!path) { CGContextRelease(ctx); CGColorSpaceRelease(cs); return false; } State st; std::vector<State> stk; Paint* agrad = nullptr;
    struct Mask { State sv; Paint pt; size_t d; }; std::vector<Mask> masks;
    const uint8_t* p = tape_bytes; const uint8_t* end = tape_bytes + tape_len; bool ok = true;
    auto mul_m = [&](CGAffineTransform a) { st.m = CGAffineTransformConcat(a, st.m); double det = st.m.a * st.m.d - st.m.b * st.m.c;
        st.valid = std::isfinite(det) && std::abs(det) > 1e-12; if (st.valid) CGContextConcatCTM(ctx, a); };
    while (p < end && ok) {
        uint32_t hdr = 0; if (!rd_u32(p, end, hdr)) { ok = false; break; }
        const uint8_t op = hdr & 0xffu, argc = (hdr >> 8) & 0xffu, am = (hdr >> 16) & 0xffu, fl = (hdr >> 24) & 0xffu;
        if (argc > 7 || size_t(end - p) < size_t(argc) * 4u) { ok = false; break; } double v[7]{};
        for (uint8_t i = 0; i < argc; ++i) { uint32_t w = 0; rd_u32(p, end, w);
            if (am & (1u << i)) { if (!w || w > slot_count || !std::isfinite(anim_slots[w - 1])) { ok = false; break; } v[i] = anim_slots[w - 1]; }
            else v[i] = std::bit_cast<float>(w); } if (!ok) break; if (op != 21) agrad = nullptr;
        switch (op) {
        case 0: CGPathRelease(path); path = CGPathCreateMutable(); break;
        case 1: if (st.valid) CGPathMoveToPoint(path, &st.m, v[0], v[1]); break;
        case 2: if (st.valid) CGPathAddLineToPoint(path, &st.m, v[0], v[1]); break;
        case 3: if (st.valid) CGPathAddQuadCurveToPoint(path, &st.m, v[0], v[1], v[2], v[3]); break;
        case 4: if (st.valid) CGPathAddCurveToPoint(path, &st.m, v[0], v[1], v[2], v[3], v[4], v[5]); break;
        case 5: if (st.valid) CGPathAddArcToPoint(path, &st.m, v[0], v[1], v[2], v[3], std::max(0., v[4])); break;
        case 6: if (st.valid) CGPathAddLineToPoint(path, &st.m, v[5], v[6]); break;
        case 7: if (st.valid) CGPathAddRect(path, &st.m, CGRectMake(v[0], v[1], v[2], v[3])); break;
        case 8: if (st.valid) { CGFloat r = std::clamp<CGFloat>(v[4], 0, std::min(std::abs(v[2]), std::abs(v[3])) * .5);
            CGPathAddRoundedRect(path, &st.m, CGRectMake(v[0], v[1], v[2], v[3]), r, r); } break;
        case 9: CGPathCloseSubpath(path); break;
        case 10: stk.push_back(st); CGContextSaveGState(ctx); break;
        case 11: if (!masks.empty() && masks.back().d == stk.size()) { ok = false; break; }
                 if (!stk.empty()) { st = std::move(stk.back()); stk.pop_back(); CGContextRestoreGState(ctx); } break;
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
        case 23: if (!CGPathIsEmpty(path)) { CGContextBeginPath(ctx); CGContextAddPath(ctx, path);
            if ((fl & 1) || v[0] != 0) CGContextEOClip(ctx); else CGContextClip(ctx); } break;
        case 24: CGContextSaveGState(ctx); CGContextConcatCTM(ctx, CGAffineTransformInvert(st.m));
            draw_paint_path(ctx, cs, path, false, (fl & 1) || v[0] != 0, st); CGContextRestoreGState(ctx); break;
        case 25: if (st.lw > 0) { CGContextSaveGState(ctx); CGContextConcatCTM(ctx, CGAffineTransformInvert(st.m));
            draw_paint_path(ctx, cs, path, true, false, st); CGContextRestoreGState(ctx); } break;
        case 26: { uint32_t tl = 0, fln = 0; if (!rd_u32(p, end, tl) || !rd_u32(p, end, fln) || size_t(end - p) < size_t(tl) + fln) { ok = false; break; }
            NSString* ns = [[NSString alloc] initWithBytes:p length:tl encoding:NSUTF8StringEncoding]; p += tl;
            NSString* fm = fln ? [[NSString alloc] initWithBytes:p length:fln encoding:NSUTF8StringEncoding] : @"Helvetica"; p += fln;
            if (st.valid && v[2] > 0 && ns.length > 0) { CTFontRef f = CTFontCreateWithName((__bridge CFStringRef)fm, v[2], nullptr);
                CGFloat comps[4] = {st.fill.c.r, st.fill.c.g, st.fill.c.b, st.fill.c.a}; CGColorRef cc = CGColorCreate(cs, comps);
                NSDictionary* at = @{(__bridge NSString*)kCTFontAttributeName: (__bridge id)f, (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)cc};
                CTLineRef ln = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:ns attributes:at]);
                CGContextSaveGState(ctx); CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1, -1));
                CGContextSetTextPosition(ctx, v[0], v[1]); CTLineDraw(ln, ctx); CGContextRestoreGState(ctx);
                CFRelease(ln); CGColorRelease(cc); CFRelease(f); } break; }
        case 27: { uint32_t bl = 0; if (!rd_u32(p, end, bl) || size_t(end - p) < bl) { ok = false; break; }
            const uint8_t* bp = p; const uint8_t* be = p + bl; p += bl; if (!st.valid || !bl) break;
            CGMutablePathRef gp = CGPathCreateMutable(); CGAffineTransform tr = CGAffineTransformTranslate(st.m, v[0], v[1]);
            while (bp < be) { uint8_t vb = *bp++; int nf = (vb <= 1) ? 2 : (vb == 2 ? 6 : 0);
                if (size_t(be - bp) < size_t(nf) * 4u) { ok = false; break; } float pts[6]{}; if (nf) { std::memcpy(pts, bp, size_t(nf) * 4u); bp += size_t(nf) * 4u; }
                if (vb == 0) CGPathMoveToPoint(gp, &tr, pts[0], pts[1]); else if (vb == 1) CGPathAddLineToPoint(gp, &tr, pts[0], pts[1]);
                else if (vb == 2) CGPathAddCurveToPoint(gp, &tr, pts[0], pts[1], pts[2], pts[3], pts[4], pts[5]); else CGPathCloseSubpath(gp); }
            State gst = st; gst.fill = {clamp_c(v + 2), 0, {}, st.m, {}};
            CGContextSaveGState(ctx); CGContextConcatCTM(ctx, CGAffineTransformInvert(st.m));
            draw_paint_path(ctx, cs, gp, false, false, gst); CGContextRestoreGState(ctx); CGPathRelease(gp); break; }
        case 28: { uint32_t bw = 0, bh = 0; if (!rd_u32(p, end, bw) || !rd_u32(p, end, bh) || !bw || !bh || bw > UINT32_MAX / 4u || bw > size_t(end - p) / 4u / bh) { ok = false; break; }
            const uint32_t bstr = bw * 4u; const size_t nb = size_t(bstr) * bh; const uint8_t* px = p; p += nb; if (!st.valid || v[2] <= 0 || v[3] <= 0) break;
            std::unique_ptr<uint8_t[]> bpm(new (std::nothrow) uint8_t[nb]); if (!bpm) { ok = false; break; }
            premul_rgba(px, bstr, bpm.get(), bw, bh); CGDataProviderRef dp = CGDataProviderCreateWithData(nullptr, bpm.get(), nb, nullptr); if (!dp) { ok = false; break; }
            CGImageRef im = CGImageCreate(bw, bh, 8, 32, bstr, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big, dp, nullptr, true, kCGRenderingIntentDefault);
            if (!im) { CGDataProviderRelease(dp); ok = false; break; }
            CGContextSaveGState(ctx); CGContextTranslateCTM(ctx, v[0], v[1] + v[3]); CGContextScaleCTM(ctx, 1, -1);
            CGContextDrawImage(ctx, CGRectMake(0, 0, v[2], v[3]), im); CGContextRestoreGState(ctx); CGImageRelease(im); CGDataProviderRelease(dp); break; }
        case 29: if (masks.size() >= 16) { ok = false; break; } masks.push_back({st, {{}, 1, {0, CGFloat(v[0]), CGFloat(v[1]), CGFloat(v[2]), CGFloat(v[3])}, st.m, {}}, stk.size()});
            agrad = &masks.back().pt; CGContextBeginTransparencyLayer(ctx, nullptr); CGContextSaveGState(ctx); break;
        case 30: if (masks.empty() || masks.back().d != stk.size()) { ok = false; break; }
            CGContextRestoreGState(ctx); CGContextSetBlendMode(ctx, kCGBlendModeDestinationIn);
            if (CGGradientRef gr = make_cg_grad(cs, masks.back().pt.stops)) { const auto& g = masks.back().pt.g;
                CGContextDrawLinearGradient(ctx, gr, CGPointMake(g[1], g[2]), CGPointMake(g[3], g[4]), kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
                CGGradientRelease(gr); } else ok = false;
            st = std::move(masks.back().sv); masks.pop_back(); CGContextEndTransparencyLayer(ctx); break;
        default: ok = false; break;
        }
    }
    if (!masks.empty()) ok = false;
    if (ok) {
        if (clip_rects && clip_count > 0) for (size_t i = 0; i < clip_count; ++i)
            unpremul_rgba(pm.get(), rgba, stride, width, std::max(0, int(std::floor(clip_rects[i].x))), std::max(0, int(std::floor(clip_rects[i].y))),
                          std::min(int(width), int(std::ceil(clip_rects[i].x + clip_rects[i].w))), std::min(int(height), int(std::ceil(clip_rects[i].y + clip_rects[i].h))));
        else unpremul_rgba(pm.get(), rgba, stride, width, 0, 0, int(width), int(height));
    }
    CGPathRelease(path); CGContextRelease(ctx); CGColorSpaceRelease(cs); return ok;
}
#endif
