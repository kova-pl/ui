#include "prepared_text_platform.hpp"
#include "prepared_text_coretext.hpp"

#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <dlfcn.h>
#include <stdexcept>

namespace kovar::ui {

CTFontRef create_coretext_font(uint32_t token, CGFloat size, FontVariantNumeric numeric) {
    if (!std::isfinite(size) || size <= 0) throw std::invalid_argument("invalid UI font size");
    CTFontUIFontType type = kCTFontUIFontSystem;
    // FontToken.TitleMd, TitleLg, and Mono in x/ui/style.kova.
    if (token == 2 || token == 3) type = kCTFontUIFontEmphasizedSystem;
    if (token == 4) type = kCTFontUIFontUserFixedPitch;
    CTFontRef font = CTFontCreateUIFontForLanguage(type, size, nullptr);
    if (!font) font = CTFontCreateWithName(CFSTR("Helvetica"), size, nullptr);
    if (numeric == FontVariantNumeric::Normal) return font;
    NSDictionary* feature = @{
        (__bridge NSString*)kCTFontFeatureTypeIdentifierKey : @(kNumberSpacingType),
        (__bridge NSString*)kCTFontFeatureSelectorIdentifierKey : @(kMonospacedNumbersSelector),
    };
    NSDictionary* attributes = @{(__bridge NSString*)kCTFontFeatureSettingsAttribute : @[feature]};
    CTFontDescriptorRef descriptor = CTFontDescriptorCreateWithAttributes(
        (__bridge CFDictionaryRef)attributes);
    CTFontRef tabular = CTFontCreateCopyWithAttributes(font, size, nullptr, descriptor);
    CFRelease(descriptor);
    if (!tabular) return font;
    CFRelease(font);
    return tabular;
}

PreparedTextHandle shape_platform_text(std::string_view text, uint32_t font_token,
                                       float font_size, float width, FontVariantNumeric numeric) {
    auto prepared = std::make_shared<PreparedText>();
    prepared->format = PreparedTextFormat::CoreText;
    if (text.empty()) return prepared;
    @autoreleasepool {
        NSString* string = [[NSString alloc] initWithBytes:text.data() length:text.size()
                                                 encoding:NSUTF8StringEncoding];
        if (!string) return {};
        CTFontRef font = create_coretext_font(font_token, font_size, numeric);
        NSMutableDictionary* attributes = [@{
            (__bridge NSString*)kCTFontAttributeName : (__bridge id)font,
            (__bridge NSString*)kCTForegroundColorFromContextAttributeName : @YES,
        } mutableCopy];
        if (numeric == FontVariantNumeric::TabularNums) {
            attributes[(__bridge NSString*)kCTKernAttributeName] = @0;
            attributes[(__bridge NSString*)kCTLigatureAttributeName] = @0;
        }
        const auto empty_height = CTFontGetAscent(font) + CTFontGetDescent(font) + CTFontGetLeading(font);
        CFRelease(font);

        auto lines = std::make_shared<CoreTextLines>();
        auto& result = prepared->bounds;
        const auto add_line = [&](CTLineRef line, bool wrapped) {
            CGFloat ascent, descent, leading;
            double advance = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
            // CoreText includes the space consumed at a soft break in the advance.
            if (wrapped) advance -= CTLineGetTrailingWhitespaceWidth(line);
            result.w = std::max(result.w, static_cast<float>(advance));
            if (result.lines == 0) prepared->first_baseline = static_cast<float>(ascent);
            lines->push_back({std::shared_ptr<const void>(line, CFRelease), result.h + ascent});
            result.h += static_cast<float>(ascent + descent + leading);
            ++result.lines;
        };
        for (NSUInteger start = 0, end = 0; start < string.length; start = end) {
            NSUInteger contents_end;
            [string getLineStart:nullptr end:&end contentsEnd:&contents_end forRange:NSMakeRange(start, 0)];
            NSString* paragraph = [string substringWithRange:NSMakeRange(start, contents_end - start)];
            if (paragraph.length == 0) {
                if (result.lines == 0) prepared->first_baseline = static_cast<float>(CTFontGetAscent(font));
                result.h += static_cast<float>(empty_height);
                ++result.lines;
            } else {
                NSAttributedString* attributed = [[NSAttributedString alloc] initWithString:paragraph
                                                                               attributes:attributes];
                auto chars = (__bridge CFAttributedStringRef)attributed;
                if (!std::isfinite(width)) {
                    add_line(CTLineCreateWithAttributedString(chars), false);
                } else {
                    CTTypesetterRef typesetter = CTTypesetterCreateWithAttributedString(chars);
                    const auto length = static_cast<CFIndex>(paragraph.length);
                    for (CFIndex pos = 0; pos < length;) {
                        auto count = CTTypesetterSuggestLineBreak(typesetter, pos, std::max(0.0f, width));
                        if (count == 0) {
                            count = [paragraph rangeOfComposedCharacterSequenceAtIndex:pos].length;
                        }
                        add_line(CTTypesetterCreateLine(typesetter, CFRangeMake(pos, count)),
                                 pos + count < length);
                        pos += count;
                    }
                    CFRelease(typesetter);
                }
            }
            if (end == string.length && end != contents_end) {
                result.h += static_cast<float>(empty_height);
                ++result.lines;
            }
        }
        prepared->platform_runs = std::move(lines);
        return prepared;
    }
}

namespace text_detail {
namespace {

CGFloat box_ascent(void* p) { return static_cast<const InlineBoxSpec*>(p)->ascent; }
CGFloat box_descent(void* p) { return static_cast<const InlineBoxSpec*>(p)->descent; }
CGFloat box_width(void* p) { return static_cast<const InlineBoxSpec*>(p)->width; }

void append_coretext_glyphs(TextOutline& outline, CTRunRef run, CTFontRef font, float baseline,
                            const ParagraphInput& input, size_t first, size_t end) {
    // CoreText loads CoreGraphics, whose path visitor is not re-exported
    // by the CoreText framework linked by kovar_ui.
    static const auto apply = reinterpret_cast<decltype(&CGPathApply)>(dlsym(RTLD_DEFAULT, "CGPathApply"));
    if (!apply) throw std::runtime_error("could not resolve CoreGraphics path visitor");
    const auto count = CTRunGetGlyphCount(run);
    std::vector<CGGlyph> glyphs(count);
    std::vector<CGPoint> positions(count);
    CTRunGetGlyphs(run, CFRangeMake(0, 0), glyphs.data());
    CTRunGetPositions(run, CFRangeMake(0, 0), positions.data());
    for (CFIndex i = 0; i < count; ++i) {
        const auto transform = CGAffineTransformMake(1, 0, 0, -1, positions[i].x, baseline - positions[i].y);
        CGPathRef path = CTFontCreatePathForGlyph(font, glyphs[i], &transform);
        if (!path) {
            // Some fonts only provide bitmap glyphs. Use an outline fallback
            // at the native run position without changing its measured advance.
            CGSize advance{};
            CTRunGetAdvances(run, CFRangeMake(i, 1), &advance);
            if (advance.width <= 0) continue;
            CFIndex offset = 0;
            CTRunGetStringIndices(run, CFRangeMake(i, 1), &offset);
            const auto begin = input.clusters.begin() + first;
            const auto next = std::upper_bound(begin, input.clusters.begin() + end, offset,
                [](CFIndex at, const Cluster& cluster) { return at < cluster.utf16_start; });
            if (next == begin) continue;
            const auto& cluster = *std::prev(next);
            auto style = input.style(cluster.span_index);
            style.strikethrough = false;
            append_grapheme_outline(outline, std::string_view(input.utf8).substr(
                cluster.byte_start, cluster.byte_end - cluster.byte_start),
                style, CTRunGetStatus(run) & kCTRunStatusRightToLeft,
                positions[i].x, baseline - positions[i].y, advance.width);
            continue;
        }
        // Reserve before the path visitor so C++ exceptions cannot cross CoreGraphics.
        const std::shared_ptr<const void> owner(path, CFRelease);
        size_t elements = 0;
        apply(path, &elements, [](void* value, const CGPathElement*) { ++*static_cast<size_t*>(value); });
        if (outline.elements.capacity() - outline.elements.size() < elements)
            outline.elements.reserve(std::max(outline.elements.size() + elements, outline.elements.capacity() * 2));
        struct Visitor {
            TextOutline& outline;
            CGPoint current{}, start{};
        } visitor{outline};
        apply(path, &visitor, [](void* value, const CGPathElement* path) {
            auto& visitor = *static_cast<Visitor*>(value);
            const auto* p = path->points;
            const auto xy = [](CGPoint a) { return std::array{float(a.x), float(a.y)}; };
            using enum TextOutlineVerb;
            switch (path->type) {
            case kCGPathElementMoveToPoint: {
                const auto [x, y] = xy(p[0]);
                visitor.outline.elements.push_back({Move, {x, y}});
                visitor.current = visitor.start = p[0];
                break;
            }
            case kCGPathElementAddLineToPoint: {
                const auto [x, y] = xy(p[0]);
                visitor.outline.elements.push_back({Line, {x, y}});
                visitor.current = p[0];
                break;
            }
            case kCGPathElementAddQuadCurveToPoint: {
                const auto a = visitor.current;
                visitor.outline.elements.push_back({Cubic, {
                    float((a.x + 2 * p[0].x) / 3), float((a.y + 2 * p[0].y) / 3),
                    float((p[1].x + 2 * p[0].x) / 3), float((p[1].y + 2 * p[0].y) / 3),
                    float(p[1].x), float(p[1].y)}});
                visitor.current = p[1];
                break;
            }
            case kCGPathElementAddCurveToPoint:
                visitor.outline.elements.push_back({Cubic, {
                    float(p[0].x), float(p[0].y), float(p[1].x), float(p[1].y), float(p[2].x), float(p[2].y)}});
                visitor.current = p[2];
                break;
            case kCGPathElementCloseSubpath:
                visitor.outline.elements.push_back({Close});
                visitor.current = visitor.start;
                break;
            }
        });
    }
}

} // namespace

std::shared_ptr<ParagraphData> shape_platform_paragraph(const ParagraphInput& input) {
    @autoreleasepool {
        auto output = std::make_shared<ParagraphData>(input);
        NSString* string = [[NSString alloc] initWithCharacters:reinterpret_cast<const unichar*>(input.utf16.data())
                                                           length:input.utf16.size()];
        if (!string) return {};
        NSMutableAttributedString* attributed = [[NSMutableAttributedString alloc] initWithString:string];
        static NSString* const span_key = @"KovarParagraphSpan";
        const CTRunDelegateCallbacks callbacks{kCTRunDelegateVersion1, nullptr, box_ascent, box_descent, box_width};
        for (const auto& segment : input.segments) {
            const auto& style = input.style(segment.span_index);
            CTFontRef base = create_coretext_font(style.font_token, style.font_size,
                style.tabular_nums ? FontVariantNumeric::TabularNums : FontVariantNumeric::Normal);
            // CoreText's normalized weight axis has regular at zero and bold near 0.4.
            const float weight = (static_cast<float>(style.weight) - 400) / 750;
            NSDictionary* traits = @{
                (__bridge NSString*)kCTFontWeightTrait : @(weight),
                (__bridge NSString*)kCTFontSymbolicTrait : @(style.italic ? kCTFontItalicTrait : 0),
            };
            auto descriptor = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)@{
                (__bridge NSString*)kCTFontTraitsAttribute : traits,
            });
            CTFontRef styled = CTFontCreateCopyWithAttributes(base, style.font_size, nullptr, descriptor);
            CFRelease(descriptor);
            if (styled) {
                CFRelease(base);
                base = styled;
            }
            const auto range = NSMakeRange(segment.utf16_start, segment.utf16_end - segment.utf16_start);
            [attributed addAttributes:@{
                (__bridge NSString*)kCTFontAttributeName : (__bridge id)base,
                span_key : @(segment.span_index),
            } range:range];
            CFRelease(base);
            if (style.tabular_nums) {
                [attributed addAttribute:(__bridge NSString*)kCTKernAttributeName value:@0 range:range];
                [attributed addAttribute:(__bridge NSString*)kCTLigatureAttributeName value:@0 range:range];
            }
            if (segment.box_index != no_index) {
                CTRunDelegateRef delegate = CTRunDelegateCreate(&callbacks,
                    const_cast<InlineBoxSpec*>(&input.boxes[segment.box_index]));
                [attributed addAttribute:(__bridge NSString*)kCTRunDelegateAttributeName
                                   value:(__bridge id)delegate range:range];
                CFRelease(delegate);
            }
        }

        CTTypesetterRef raw = CTTypesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attributed);
        if (!raw) return {};
        const std::shared_ptr<const void> typesetter(raw, CFRelease);
        const auto emit = [&](size_t first, size_t end, uint32_t start, uint32_t limit, bool wrapped) {
            CGFloat ascent = 0, descent = 0, leading = 0;
            CTLineRef line = start < limit ? CTTypesetterCreateLine(raw, CFRangeMake(start, limit - start)) : nullptr;
            float width = 0;
            const std::shared_ptr<const void> owner(line, [](const void* p) { if (p) CFRelease(p); });
            if (line) {
                width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
                if (wrapped) width -= CTLineGetTrailingWhitespaceWidth(line);
            } else {
                CTFontRef font = create_coretext_font(0, 14, FontVariantNumeric::Normal);
                if (start < attributed.length) {
                    CTFontRef styled = (__bridge CTFontRef)[attributed
                        attribute:(__bridge NSString*)kCTFontAttributeName atIndex:start effectiveRange:nullptr];
                    if (styled) {
                        CFRelease(font);
                        font = static_cast<CTFontRef>(CFRetain(styled));
                    }
                }
                ascent = CTFontGetAscent(font);
                descent = CTFontGetDescent(font);
                leading = CTFontGetLeading(font);
                CFRelease(font);
            }
            const float baseline = output->bounds.h + static_cast<float>(ascent);
            output->lines.push_back({input.original_offsets[start], input.original_offsets[limit], baseline,
                static_cast<float>(ascent), static_cast<float>(descent), std::max(0.0f, width)});
            output->bounds.w = std::max(output->bounds.w, width);
            output->bounds.h = baseline + static_cast<float>(descent + std::max(0.0, leading));
            if (!line) return;

            // CoreText runs are visual. Record outlines in that order and
            // collect cells by logical cluster index for UTF-16 queries.
            struct Edges { float start, end, ascent, descent; };
            std::vector<Edges> edges(end - first);
            auto runs = CTLineGetGlyphRuns(line);
            for (CFIndex r = 0; r < CFArrayGetCount(runs); ++r) {
                auto run = static_cast<CTRunRef>(CFArrayGetValueAtIndex(runs, r));
                const auto range = CTRunGetStringRange(run);
                if (CTRunGetGlyphCount(run) == 0 || range.location == kCFNotFound) continue;
                const auto attrs = (__bridge NSDictionary*)CTRunGetAttributes(run);
                auto font = (__bridge CTFontRef)attrs[(__bridge NSString*)kCTFontAttributeName];
                const uint32_t span = [attrs[span_key] unsignedIntValue];
                const bool box = attrs[(__bridge NSString*)kCTRunDelegateAttributeName] != nil;
                const bool rtl = (CTRunGetStatus(run) & kCTRunStatusRightToLeft) != 0;
                CGPoint position{};
                CTRunGetPositions(run, CFRangeMake(0, 1), &position);
                CGFloat run_ascent, run_descent;
                const CGFloat advance = CTRunGetTypographicBounds(run, CFRangeMake(0, 0),
                                                                    &run_ascent, &run_descent, nullptr);
                const CGFloat left = position.x, right = left + advance;
                const auto x_at = [&](CFIndex offset) -> float {
                    if (offset <= range.location) return rtl ? right : left;
                    if (offset >= range.location + range.length) return rtl ? left : right;
                    CGFloat secondary;
                    const CGFloat primary = CTLineGetOffsetForStringIndex(line, offset, &secondary);
                    if (primary >= left && primary <= right) return primary;
                    return std::clamp(secondary, left, right);
                };
                auto cluster = std::lower_bound(input.clusters.begin() + first, input.clusters.begin() + end,
                    range.location, [](const Cluster& c, CFIndex at) { return c.utf16_start < at; });
                for (; cluster != input.clusters.begin() + end &&
                       cluster->utf16_start < range.location + range.length; ++cluster) {
                    edges[cluster - input.clusters.begin() - first] = {
                        x_at(cluster->utf16_start), x_at(cluster->utf16_end),
                        static_cast<float>(run_ascent), static_cast<float>(run_descent)};
                }
                if (box || !font) continue;
                TextOutline outline{span, {}};
                append_coretext_glyphs(outline, run, font, baseline, input, first, end);
                if (input.style(span).strikethrough && advance > 0) {
                    const float y = baseline - CTFontGetXHeight(font) * 0.55;
                    const float bottom = y + CTFontGetUnderlineThickness(font);
                    const float x = left, end_x = right;
                    outline.elements.insert(outline.elements.end(), {
                        {TextOutlineVerb::Move, {x, y}}, {TextOutlineVerb::Line, {end_x, y}},
                        {TextOutlineVerb::Line, {end_x, bottom}}, {TextOutlineVerb::Line, {x, bottom}},
                        {TextOutlineVerb::Close}});
                }
                if (!outline.elements.empty()) output->outlines.push_back(std::move(outline));
            }
            for (size_t i = first; i < end; ++i) {
                const auto& edge = edges[i - first];
                output->add_cell(input, input.clusters[i], edge.start, edge.end, edge.ascent, edge.descent);
            }
        };

        const auto start_at = [&](size_t index) -> uint32_t {
            return index < input.clusters.size() ? input.clusters[index].utf16_start : input.utf16.size();
        };
        for (size_t first = 0;;) {
            size_t end = first;
            while (end < input.clusters.size() && !input.clusters[end].newline) ++end;
            if (first == end) emit(first, end, start_at(first), start_at(end), false);
            while (first < end) {
                const auto start = start_at(first);
                size_t limit = end;
                if (std::isfinite(input.width)) {
                    auto count = CTTypesetterSuggestLineBreak(raw, start, input.width);
                    const auto last = input.clusters.begin() + end;
                    const auto next = std::upper_bound(input.clusters.begin() + first + 1, last, start + count,
                        [](CFIndex at, const Cluster& c) { return at < c.utf16_start; });
                    if (start + count < start_at(end))
                        limit = std::max(first + 1, static_cast<size_t>(next - input.clusters.begin()) - 1);
                }
                emit(first, limit, start, start_at(limit), limit < end);
                first = limit;
            }
            if (end == input.clusters.size()) break;
            first = end + 1;
        }
        output->bounds.lines = output->lines.size();
        return output;
    }
}

} // namespace text_detail

} // namespace kovar::ui
