#include "kova/pal/kova_render_pal.h"
#if defined(__APPLE__)
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <memory>
#include "native_paragraph.hpp"

namespace {
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline float rdf(const uint8_t* p) { return std::bit_cast<float>(rd32(p)); }
inline void wr32(std::vector<uint8_t>& b, uint32_t v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + 4); }
inline void wrf(std::vector<uint8_t>& b, float v) { wr32(b, std::bit_cast<uint32_t>(v)); }
std::atomic<int32_t> g_test_fail_copy_pod_after{-1};
std::atomic<bool> g_test_fail_font_create{false};

template <class T> bool copy_pod(T*& dst, const std::vector<T>& v) {
    if (v.empty()) { dst = nullptr; return true; }
    int32_t fail_after = g_test_fail_copy_pod_after.load(std::memory_order_relaxed);
    if (fail_after >= 0) {
        g_test_fail_copy_pod_after.store(fail_after == 0 ? -1 : fail_after - 1, std::memory_order_relaxed);
        if (fail_after == 0) return false;
    }
    auto* p = static_cast<T*>(std::calloc(v.size(), sizeof(T)));
    if (!p) return false;
    std::memcpy(p, v.data(), v.size() * sizeof(T)); dst = p; return true;
}

bool map_boxes_utf8_to_utf16(const uint8_t* utf8, size_t utf8_len, uint32_t u16_n,
                             const uint8_t* boxes_le, size_t box_cnt, std::vector<uint32_t>& out) {
    out.clear(); if (!box_cnt) return true; if (box_cnt > size_t(INT32_MAX)) return false;
    out.resize(box_cnt); uint32_t u16 = 0; size_t bi = 0;
    for (size_t i = 0; ; ++i) {
        if (i < utf8_len && (utf8[i] & 0xC0u) == 0x80u) continue;
        while (bi < box_cnt && size_t(rd32(boxes_le + bi * 16)) == i) out[bi++] = u16;
        if (i == utf8_len) break;
        u16 += (utf8[i] >= 0xF0u) ? 2u : 1u;
    }
    return u16 == u16_n && bi == box_cnt;
}

bool publish_shaped(kova_pal_shaped_paragraph_c_t* out, float bw, float bh,
                    const std::vector<kova_pal_line_metrics_c_t>& lines, const std::vector<kova_pal_cluster_cell_c_t>& cells,
                    const std::vector<kova_ui_rect_c_t>& boxes, const std::vector<uint8_t>& outlines) {
    if (lines.size() > UINT32_MAX || cells.size() > UINT32_MAX || boxes.size() > UINT32_MAX || outlines.size() > UINT32_MAX ||
        !copy_pod(out->lines, lines) || !copy_pod(out->cells, cells) || !copy_pod(out->boxes, boxes) || !copy_pod(out->outline_bytes, outlines)) {
        kova_pal_shaped_paragraph_free(out); return false;
    }
    out->bounds_w = bw; out->bounds_h = bh;
    out->line_count = static_cast<uint32_t>(lines.size()); out->cell_count = static_cast<uint32_t>(cells.size());
    out->box_count = static_cast<uint32_t>(boxes.size()); out->outline_byte_len = static_cast<uint32_t>(outlines.size());
    return true;
}

CTFontRef create_ui_font(CTFontUIFontType type, CGFloat size) {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return nullptr;
    char loc[64]{};
    size_t loc_len = kova_pal_text_get_locale(loc, sizeof(loc));
    if (loc_len > 0 && loc_len < sizeof(loc)) {
        auto cf_loc = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(loc),
            CFIndex(loc_len), kCFStringEncodingUTF8, false);
        CTFontRef f = CTFontCreateUIFontForLanguage(type, size, cf_loc);
        if (cf_loc) CFRelease(cf_loc);
        if (f) return f;
    }
    return CTFontCreateUIFontForLanguage(type, size, nullptr);
}

CTFontRef create_named_font(CFStringRef name, CGFloat size) {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return nullptr;
    return CTFontCreateWithName(name, size, nullptr);
}

using Native = kova::pal::Paragraph<unichar>;
using kova::pal::Box;
using kova::pal::Style;

template<class T> auto owned(T value) {
    return std::unique_ptr<std::remove_pointer_t<T>, decltype(&CFRelease)>(value, CFRelease);
}

CTFontRef make_font(const Style& s) {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return nullptr;
    CTFontRef base = create_ui_font(
        s.token == 4 ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem, s.size);
    if (!base) base = create_named_font(CFSTR("Helvetica"), s.size);
    CTFontSymbolicTraits traits = 0;
    if (s.weight >= 600) traits |= kCTFontBoldTrait;
    if (s.flags & 1) traits |= kCTFontItalicTrait;
    if (base && traits) {
        if (auto styled = CTFontCreateCopyWithSymbolicTraits(base, s.size, nullptr, traits, traits)) {
            CFRelease(base);
            base = styled;
        }
    }
    if (base && (s.flags & 4)) {
        NSDictionary* settings = @{
            (__bridge NSString*)kCTFontFeatureSettingsAttribute : @[@{
                (__bridge NSString*)kCTFontFeatureTypeIdentifierKey : @(kNumberSpacingType),
                (__bridge NSString*)kCTFontFeatureSelectorIdentifierKey : @(kMonospacedNumbersSelector)
            }]
        };
        auto descriptor = owned(CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)settings));
        if (descriptor) {
            if (auto tabular = CTFontCreateCopyWithAttributes(base, s.size, nullptr, descriptor.get())) {
                CFRelease(base);
                base = tabular;
            }
        }
    }
    return base;
}

bool set_attributes(Native& p, NSMutableAttributedString* attributed) {
    CTRunDelegateCallbacks callbacks{
        kCTRunDelegateCurrentVersion, [](void*) {},
        [](void* b) -> CGFloat { return static_cast<Box*>(b)->ascent; },
        [](void* b) -> CGFloat { return static_cast<Box*>(b)->descent; },
        [](void* b) -> CGFloat { return static_cast<Box*>(b)->width; }};
    for (size_t i = 0; i < p.text.size();) {
        auto index = p.span[i];
        if (p.box[i] != UINT32_MAX) {
            auto delegate = owned(CTRunDelegateCreate(&callbacks, &p.objects[p.box[i]]));
            if (!delegate) return false;
            [attributed addAttribute:(__bridge NSString*)kCTRunDelegateAttributeName
                               value:(__bridge id)delegate.get() range:NSMakeRange(i, 1)];
            ++i;
            continue;
        }
        size_t end = i + 1;
        while (end < p.text.size() && p.span[end] == index && p.box[end] == UINT32_MAX) ++end;
        Style style = index == UINT32_MAX ? Style{0,0,0,14,400,0} : p.styles[index];
        auto font = owned(make_font(style));
        if (!font) return false;
        // Keep adjacent same-font spans separate for independent paint colors.
        [attributed addAttributes:@{(__bridge NSString*)kCTFontAttributeName : (__bridge id)font.get(),
                                    @"KovaSpan" : @(index)} range:NSMakeRange(i, end-i)];
        i = end;
    }
    return true;
}

void append_path(std::vector<uint8_t>& bytes, CGPathRef path, uint32_t& count) {
    // The tape only has cubics. Elevate quadratic Beziers exactly.
    __block CGPoint current{};
    auto point = [&](CGPoint v) { wrf(bytes, float(v.x)); wrf(bytes, float(v.y)); };
    auto control = [](CGPoint a, CGPoint b) {
        return CGPointMake((a.x + 2*b.x)/3, (a.y + 2*b.y)/3);
    };
    CGPathApplyWithBlock(path, ^(const CGPathElement* e) {
        ++count;
        const CGPoint* v = e->points;
        switch (e->type) {
        case kCGPathElementMoveToPoint:
        case kCGPathElementAddLineToPoint:
            bytes.push_back(e->type == kCGPathElementMoveToPoint ? 0 : 1);
            point(current = v[0]);
            break;
        case kCGPathElementAddQuadCurveToPoint:
            bytes.push_back(2);
            point(control(current, v[0]));
            point(control(v[1], v[0]));
            point(current = v[1]);
            break;
        case kCGPathElementAddCurveToPoint:
            bytes.push_back(2);
            point(v[0]); point(v[1]); point(current = v[2]);
            break;
        case kCGPathElementCloseSubpath:
            bytes.push_back(3);
            break;
        }
    });
}

// The paragraph tape carries only vector paths. For bitmap-only color glyphs,
// leave a hollow marker inside the ink bounds without changing the advance.
CGPathRef bitmap_marker(CTFontRef font, CGGlyph glyph, const CGAffineTransform& tx) {
    if (!(CTFontGetSymbolicTraits(font) & kCTFontColorGlyphsTrait)) return nullptr;
    CGRect ink = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &glyph, nullptr, 1);
    if (CGRectIsEmpty(ink)) return nullptr;
    CGFloat thickness = std::min(ink.size.width, ink.size.height) / 12;
    auto frame = owned(CGPathCreateWithRect(CGRectInset(ink, thickness/2, thickness/2), &tx));
    return frame ? CGPathCreateCopyByStrokingPath(frame.get(), nullptr, thickness,
                                                  kCGLineCapButt, kCGLineJoinMiter, 4) : nullptr;
}

void append_run(Native& p, CTRunRef run, NSString* text, float baseline) {
    const CFIndex n = CTRunGetGlyphCount(run);
    if (!n) return;
    auto attrs = CTRunGetAttributes(run);
    auto font = static_cast<CTFontRef>(CFDictionaryGetValue(attrs, kCTFontAttributeName));
    CGFloat ascent = 0, descent = 0;
    CTRunGetTypographicBounds(run, CFRangeMake(0, 0), &ascent, &descent, nullptr);
    const bool rtl = CTRunGetStatus(run) & kCTRunStatusRightToLeft;
    std::vector<CGGlyph> glyphs(n);
    std::vector<CGPoint> positions(n);
    std::vector<CGSize> advances(n);
    std::vector<CFIndex> indices(n);
    CTRunGetGlyphs(run, {}, glyphs.data());
    CTRunGetPositions(run, {}, positions.data());
    CTRunGetAdvances(run, {}, advances.data());
    CTRunGetStringIndices(run, {}, indices.data());
    auto& bytes = p.outlines;
    uint32_t strike = UINT32_MAX;
    float left = INFINITY, right = -INFINITY;
    size_t header = SIZE_MAX;
    uint32_t count = 0;
    for (CFIndex g = 0; g < n; ++g) {
        uint32_t i = uint32_t(indices[g]);
        if (i >= p.text.size()) continue;
        auto pos = positions[g];
        float x = float(pos.x), end = x + float(advances[g].width);
        if (p.box[i] != UINT32_MAX) {
            const auto& b = p.objects[p.box[i]];
            p.rects[p.box[i]] = {x, baseline-b.ascent, b.width, b.ascent+b.descent};
            end = x + b.width;
        }
        auto cluster = [text rangeOfComposedCharacterSequenceAtIndex:i];
        p.cells.push_back({uint32_t(cluster.location), 0, uint32_t(p.lines.size()),
                           rtl ? end : x, rtl ? x : end, float(ascent), float(descent)});
        if (!font || p.span[i] == UINT32_MAX) continue;
        if (p.styles[p.span[i]].flags & 2) {
            strike = p.span[i];
            left = std::min(left, x);
            right = std::max(right, end);
        }
        CGAffineTransform tx = CGAffineTransformMake(1, 0, 0, -1, pos.x, baseline-pos.y);
        auto path = owned(CTFontCreatePathForGlyph(font, glyphs[g], &tx));
        if ((!path || CGPathIsEmpty(path.get())) && end > x &&
            ![[NSCharacterSet whitespaceAndNewlineCharacterSet] characterIsMember:p.text[i]]) {
            path.reset(bitmap_marker(font, glyphs[g], tx));
        }
        if (!path || CGPathIsEmpty(path.get())) continue;
        if (header == SIZE_MAX) header = p.begin_path(p.span[i]);
        append_path(bytes, path.get(), count);
    }
    if (header != SIZE_MAX) p.end_path(header, count);
    if (right > left) {
        float height = float(CTFontGetXHeight(font));
        float thickness = std::max(1.f, float(CTFontGetUnderlineThickness(font)));
        float center = baseline - 0.5f * (height > 0 ? height : float(ascent));
        p.rectangle(strike, left, center - thickness/2, right, center + thickness/2);
    }
}

bool shape_native(Native& p, float width, kova_pal_shaped_paragraph_c_t* out) {
    NSString* text = [[NSString alloc] initWithCharacters:p.text.data() length:p.text.size()];
    auto attributed = [[NSMutableAttributedString alloc] initWithString:text];
    if (!set_attributes(p, attributed)) return false;
    auto setter = owned(CTTypesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attributed));
    if (!setter) return false;
    const uint32_t n = uint32_t(p.text.size());
    uint32_t start = 0;
    float y = 0;
    do {
        uint32_t end = start;
        CGFloat a = 0, d = 0;
        float w = 0;
        size_t first = p.cells.size();
        if (start < n) {
            CFIndex length = CTTypesetterSuggestLineBreak(setter.get(), start,
                std::isfinite(width) ? width : CGFLOAT_MAX);
            if (length <= 0) length = [text rangeOfComposedCharacterSequenceAtIndex:start].length;
            end += uint32_t(length);
            auto line = owned(CTTypesetterCreateLine(setter.get(), CFRangeMake(start, length)));
            if (!line) return false;
            w = float(CTLineGetTypographicBounds(line.get(), &a, &d, nullptr));
            auto runs = CTLineGetGlyphRuns(line.get());
            for (CFIndex r = 0; r < CFArrayGetCount(runs); ++r) {
                auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, r));
                append_run(p, run, text, y + float(a));
            }
        } else {
            auto font = owned(make_font(p.styles.empty() ? Style{0,0,0,14,400,0} : p.styles.back()));
            if (!font) return false;
            a = CTFontGetAscent(font.get());
            d = CTFontGetDescent(font.get());
        }
        uint32_t stop = end;
        if (stop > start && p.text[stop-1] == '\n') --stop;
        if (stop > start && p.text[stop-1] == '\r') --stop;
        // Glyphs are in visual order. Merge marks and derive logical cluster
        // ends from the next distinct index, including ligatures and surrogates.
        std::sort(p.cells.begin()+first, p.cells.end(), [](auto& l, auto& r) {
            return l.utf16_start < r.utf16_start;
        });
        size_t written = first;
        for (size_t i = first; i < p.cells.size();) {
            auto cell = p.cells[i++];
            auto index = cell.utf16_start;
            if (index >= stop) break;
            bool rtl = cell.leading_x > cell.trailing_x;
            while (i < p.cells.size() && p.cells[i].utf16_start == index) {
                auto& next = p.cells[i++];
                cell.leading_x = rtl ? std::max(cell.leading_x, next.leading_x) : std::min(cell.leading_x, next.leading_x);
                cell.trailing_x = rtl ? std::min(cell.trailing_x, next.trailing_x) : std::max(cell.trailing_x, next.trailing_x);
            }
            cell.utf16_start = p.original[index];
            cell.utf16_end = p.original[i < p.cells.size() ? std::min(stop, p.cells[i].utf16_start) : stop];
            p.cells[written++] = cell;
        }
        p.cells.resize(written);
        p.lines.push_back({p.original[start], p.original[stop], y+float(a), float(a), float(d), w});
        y += float(a+d);
        start = end;
        if (end == n && stop == end) break;
    } while (true);
    float bw = 0.f;
    for (const auto& line : p.lines) bw = std::max(bw, line.width);
    const float bh = p.lines.empty() ? 0.f : (p.lines.back().baseline + p.lines.back().descent);
    return publish_shaped(out, bw, bh, p.lines, p.cells, p.rects, p.outlines);
}
} // namespace

extern "C" {

void kova_pal_shaped_paragraph_free(kova_pal_shaped_paragraph_c_t* s) {
    if (!s) return;
    std::free(s->lines); std::free(s->cells); std::free(s->boxes); std::free(s->outline_bytes); std::memset(s, 0, sizeof(*s));
}
void kova_pal_text_test_fail_alloc_after(int32_t countdown) { g_test_fail_copy_pod_after.store(countdown, std::memory_order_relaxed); }
void kova_pal_text_test_fail_font_create(uint32_t enable) { g_test_fail_font_create.store(enable != 0, std::memory_order_relaxed); }

bool kova_pal_shape_paragraph(const uint8_t* utf8, size_t utf8_len, const uint8_t* spans_le, size_t span_cnt,
    const uint8_t* boxes_le, size_t box_cnt, float max_w, uint32_t deterministic, kova_pal_shaped_paragraph_c_t* out) {
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));
    if ((utf8_len && !utf8) || utf8_len > INT32_MAX || (span_cnt && !spans_le) ||
        (box_cnt && !boxes_le) || std::isnan(max_w) || max_w < 0.f) return false;
    for (size_t i = 0; i < span_cnt; ++i) {
        const float span_sz = rdf(spans_le + i * 24 + 12);
        if (!std::isfinite(span_sz) || span_sz <= 0.f) return false;
    }
    for (size_t i = 0; i < box_cnt; ++i) { const float bw = rdf(boxes_le + i * 16 + 4), ba = rdf(boxes_le + i * 16 + 8), bd = rdf(boxes_le + i * 16 + 12);
        if (!std::isfinite(bw) || !std::isfinite(ba) || !std::isfinite(bd) || bw < 0.f || ba < 0.f || bd < 0.f) return false; }
    const float sz = span_cnt > 0 ? rdf(spans_le + 12) : 14.f;
    const uint32_t tok = span_cnt > 0 ? rd32(spans_le + 8) : 0u;
    @autoreleasepool {
        NSString* ns = utf8_len ? [[NSString alloc] initWithBytes:utf8 length:utf8_len encoding:NSUTF8StringEncoding] : @"";
        if (!ns) return false;
        if (!deterministic) {
            try {
                std::vector<unichar> units(ns.length);
                if (ns.length) [ns getCharacters:units.data() range:NSMakeRange(0, ns.length)];
                Native p;
                if (!p.project(utf8, utf8_len, units.data(), spans_le, span_cnt, boxes_le, box_cnt) ||
                    !shape_native(p, max_w, out)) {
                    kova_pal_shaped_paragraph_free(out);
                    return false;
                }
                return true;
            } catch (...) {
                kova_pal_shaped_paragraph_free(out);
                return false;
            }
        }
        try {
            auto font = owned(create_ui_font(
                tok == 4 ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem, sz));
            if (!font) return false;
            const float asc = sz * 0.9f;
            const float desc = sz * 0.3f;
            const uint32_t u16_n = static_cast<uint32_t>(ns.length);
            std::vector<uint32_t> box_u16_offsets;
            if (!map_boxes_utf8_to_utf16(utf8, utf8_len, u16_n, boxes_le, box_cnt, box_u16_offsets)) return false;
            std::vector<kova_pal_line_metrics_c_t> lines; std::vector<kova_pal_cluster_cell_c_t> cells;
            std::vector<kova_ui_rect_c_t> boxes(box_cnt); std::vector<uint8_t> outlines;
            float x = 0.f, y = 0.f, bw = 0.f; uint32_t ls = 0, li = 0, bi = 0;
            for (uint32_t i = 0; i <= u16_n; ++i) {
                while (bi < box_cnt && box_u16_offsets[bi] == i) {
                    const float bxw = rdf(boxes_le + bi * 16 + 4), bxa = rdf(boxes_le + bi * 16 + 8), bxd = rdf(boxes_le + bi * 16 + 12);
                    boxes[bi] = {x, y, bxw, bxa + bxd}; cells.push_back({i, i, li, x, x + bxw, bxa, bxd}); x += bxw; ++bi;
                }
                if (i == u16_n) break;
                unichar ch = [ns characterAtIndex:i];
                if (ch == '\n') { lines.push_back({ls, i, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc; x = 0.f; ls = i + 1; ++li; continue; }
                uint32_t step = (CFStringIsSurrogateHighCharacter(ch) && i + 1 < u16_n) ? 2u : 1u;
                float adv = (tok == 4 ? sz * 0.6f : sz * 0.5f) * (step == 2 || ch >= 0x2E80 ? 2.f : 1.f);
                if (std::isfinite(max_w) && x > 0.f && x + adv > max_w) {
                    lines.push_back({ls, i, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc; x = 0.f; ls = i; ++li;
                }
                cells.push_back({i, i + step, li, x, x + adv, asc, desc}); x += adv; i += step - 1;
            }
            if (bi != box_cnt) return false;
            lines.push_back({ls, u16_n, y + asc, asc, desc, x}); bw = std::max(bw, x); y += asc + desc;
            if (span_cnt > 0 && u16_n > 0) {
                wr32(outlines, 0); wr32(outlines, 4);
                outlines.push_back(0); wrf(outlines, 0.f); wrf(outlines, 0.f);
                outlines.push_back(1); wrf(outlines, std::max(1.f, bw)); wrf(outlines, 0.f);
                outlines.push_back(1); wrf(outlines, std::max(1.f, bw)); wrf(outlines, asc);
                outlines.push_back(3);
            }
            return publish_shaped(out, bw, y, lines, cells, boxes, outlines);
        } catch (...) {
            kova_pal_shaped_paragraph_free(out);
            return false;
        }
    }
}

bool kova_pal_measure_canvas_text(const uint8_t* utf8, size_t utf8_len, const uint8_t* fam_u8, size_t fam_len,
    float font_size, uint32_t tabular_nums, float* out_w, float* out_asc, float* out_desc) {
    if (!out_w || !out_asc || !out_desc || (utf8_len && !utf8) || (fam_len && !fam_u8) ||
        utf8_len > INT32_MAX || fam_len > INT32_MAX || !std::isfinite(font_size) || font_size <= 0.f) return false;
    @autoreleasepool {
        NSString* fam = fam_len ? [[NSString alloc] initWithBytes:fam_u8 length:fam_len encoding:NSUTF8StringEncoding] : @"Helvetica";
        if (!fam) return false;
        auto f = owned(create_named_font((__bridge CFStringRef)fam, font_size));
        if (!f) return false;
        NSString* s = utf8_len ? [[NSString alloc] initWithBytes:utf8 length:utf8_len encoding:NSUTF8StringEncoding] : @"";
        if (!s) return false;
        NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName : (__bridge id)f.get()};
        NSAttributedString* as = [[NSAttributedString alloc] initWithString:s attributes:attrs];
        if (!as) return false;
        auto ln = owned(CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as));
        if (!ln) return false;
        CGFloat a = 0, d = 0, l = 0; double w = tabular_nums ? double(s.length) * font_size * 0.6 : CTLineGetTypographicBounds(ln.get(), &a, &d, &l);
        if (a <= 0) { a = CTFontGetAscent(f.get()); d = CTFontGetDescent(f.get()); }
        *out_w = float(w); *out_asc = float(a); *out_desc = float(d);
        return true;
    }
}

} // extern "C"
#endif
