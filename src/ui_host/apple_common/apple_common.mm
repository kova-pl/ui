#include "kova/ui_host/apple_common.hpp"
#include "kova/ui/accessibility_json.hpp"
#include "kova/ui/paint_color.hpp"

#include <locale>
#include <sstream>

#import <ImageIO/ImageIO.h>

#include <algorithm>
#include <cmath>

namespace kova::ui_host::apple_common {
namespace {

using ui::Composite;
using ui::Role;

constexpr float Composite::* spring_fields[] = {
    &Composite::a, &Composite::b, &Composite::c, &Composite::d,
    &Composite::tx, &Composite::ty, &Composite::opacity,
};

} // namespace

NSString* copy_string(std::string_view text) {
    if (text.empty()) return @"";
    NSString* string = [[NSString alloc] initWithBytes:text.data() length:text.size()
                                              encoding:NSUTF8StringEncoding];
    if (!string) throw std::invalid_argument("invalid UTF-8 in UI text");
    return string;
}

std::string utf8(NSString* string) {
    const auto length = [string lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (length == 0) return {};
    return {string.UTF8String, length};
}

CTFontRef create_font(uint32_t token, CGFloat size) {
    if (!std::isfinite(size) || size <= 0) throw std::invalid_argument("invalid UI font size");
    const bool tabular = (token & tabular_nums) != 0 ||
        token == static_cast<uint32_t>(ui::FontToken::TabularNums);
    token &= ~tabular_nums;
    CTFontUIFontType type = kCTFontUIFontSystem;
    // FontToken.TitleMd, TitleLg, and Mono in x/ui/style.kova.
    if (token == 2 || token == 3) type = kCTFontUIFontEmphasizedSystem;
    if (token == 4) type = kCTFontUIFontUserFixedPitch;
    CTFontRef font = CTFontCreateUIFontForLanguage(type, size, nullptr);
    if (!font) font = CTFontCreateWithName(CFSTR("Helvetica"), size, nullptr);
    if (!tabular) return font;

    NSDictionary* feature = @{
        (__bridge NSString*)kCTFontFeatureTypeIdentifierKey : [NSNumber numberWithInt:kNumberSpacingType],
        (__bridge NSString*)kCTFontFeatureSelectorIdentifierKey : [NSNumber numberWithInt:kMonospacedNumbersSelector],
    };
    NSDictionary* attributes = @{(__bridge NSString*)kCTFontFeatureSettingsAttribute : @[feature]};
    CTFontDescriptorRef descriptor = CTFontDescriptorCreateWithAttributes(
        (__bridge CFDictionaryRef)attributes);
    auto adjusted = CTFontCreateCopyWithAttributes(font, size, nullptr, descriptor);
    CFRelease(descriptor);
    if (!adjusted) return font;
    CFRelease(font);
    return adjusted;
}

ui::ShapedText measure_text(std::string_view text, uint32_t font_token,
                                             float font_size, float width) {
    if (text.empty()) return {};
    @autoreleasepool {
        NSString* string = copy_string(text);
        CTFontRef font = create_font(font_token, font_size);
        NSDictionary* attributes = @{(__bridge NSString*)kCTFontAttributeName : (__bridge id)font};
        const auto empty_height = CTFontGetAscent(font) + CTFontGetDescent(font) + CTFontGetLeading(font);
        CFRelease(font);

        ui::ShapedText result{};
        const auto add_line = [&](CTLineRef line, bool wrapped) {
            CGFloat ascent, descent, leading;
            double advance = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
            // CoreText includes the space consumed at a soft break in the advance.
            if (wrapped) advance -= CTLineGetTrailingWhitespaceWidth(line);
            result.w = std::max(result.w, static_cast<float>(advance));
            result.h += static_cast<float>(ascent + descent + leading);
            ++result.lines;
            CFRelease(line);
        };
        for (NSUInteger start = 0, end = 0; start < string.length; start = end) {
            NSUInteger contents_end;
            [string getLineStart:nullptr end:&end contentsEnd:&contents_end forRange:NSMakeRange(start, 0)];
            NSString* paragraph = [string substringWithRange:NSMakeRange(start, contents_end - start)];
            if (paragraph.length == 0) {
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
        return result;
    }
}

namespace {

CGColorRef create_srgb_color(uint32_t rrggbbaa) CF_RETURNS_RETAINED {
    constexpr CGFloat scale = 1.0 / 255.0;
    const auto c = ui::rgba8_from_rrggbbaa(rrggbbaa);
    const CGFloat components[4] = {c.r * scale, c.g * scale, c.b * scale, c.a * scale};
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGColorRef color = CGColorCreate(space, components);
    CGColorSpaceRelease(space);
    return color;
}

} // namespace

NSRange utf16_range_for_utf8_bytes(std::string_view utf8_text, uint32_t byte_begin,
                                   uint32_t byte_end) noexcept {
    if (byte_begin >= byte_end || byte_end > utf8_text.size()) return NSMakeRange(NSNotFound, 0);
    NSUInteger u16_pos = 0;
    NSUInteger u16_begin = NSNotFound;
    size_t i = 0;
    while (i < byte_end) {
        if (i == byte_begin) u16_begin = u16_pos;
        const auto lead = static_cast<uint8_t>(utf8_text[i]);
        size_t step = 1;
        NSUInteger units = 1;
        if (lead < 0x80) {
            step = 1;
        } else if ((lead & 0xe0) == 0xc0) {
            step = 2;
        } else if ((lead & 0xf0) == 0xe0) {
            step = 3;
        } else if ((lead & 0xf8) == 0xf0) {
            step = 4;
            units = 2;
        } else {
            return NSMakeRange(NSNotFound, 0);
        }
        if (i + step > utf8_text.size()) return NSMakeRange(NSNotFound, 0);
        i += step;
        u16_pos += units;
    }
    if (i != byte_end || u16_begin == NSNotFound || u16_pos <= u16_begin) {
        return NSMakeRange(NSNotFound, 0);
    }
    return NSMakeRange(u16_begin, u16_pos - u16_begin);
}

CTFrameRef create_styled_text_frame(NSString* text, uint32_t token, CGFloat size,
                                    CGColorRef color, std::span<const ui::TextSpanRun> spans,
                                    CGSize bounds) {
    CTFontRef font = create_font(token, size);
    NSDictionary* attributes = @{
        (__bridge NSString*)kCTFontAttributeName : (__bridge id)font,
        (__bridge NSString*)kCTForegroundColorAttributeName : (__bridge id)color,
    };
    CFRelease(font);
    NSMutableAttributedString* attributed =
        [[NSMutableAttributedString alloc] initWithString:text attributes:attributes];
    if (!spans.empty() && text.length > 0) {
        const auto raw_utf8 = utf8(text);
        for (const auto& span : spans) {
            const NSRange range = utf16_range_for_utf8_bytes(raw_utf8, span.byte_begin, span.byte_end);
            if (range.location == NSNotFound || range.length == 0 ||
                range.location + range.length > text.length) {
                continue;
            }
            if (span.color != 0) {
                CGColorRef fg = create_srgb_color(span.color);
                if (fg) {
                    [attributed addAttribute:(__bridge NSString*)kCTForegroundColorAttributeName
                                       value:(__bridge id)fg
                                       range:range];
                    CGColorRelease(fg);
                }
            }
            if ((span.flags & 1u) != 0) {
                [attributed addAttribute:(__bridge NSString*)kCTUnderlineStyleAttributeName
                                   value:[NSNumber numberWithInt:kCTUnderlineStyleSingle]
                                   range:range];
            }
        }
    }
    auto setter = CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attributed);
    auto path = CGPathCreateWithRect({CGPointZero, bounds}, nullptr);
    auto frame = CTFramesetterCreateFrame(setter, CFRangeMake(0, 0), path, nullptr);
    CGPathRelease(path);
    CFRelease(setter);
    return frame;
}

CTFrameRef create_text_frame(NSString* text, uint32_t token, CGFloat size,
                             CGColorRef color, CGSize bounds) {
    return create_styled_text_frame(text, token, size, color, {}, bounds);
}

void draw_styled_text_frame(CGContextRef context, CTFrameRef frame, NSString* text,
                            std::span<const ui::TextSpanRun> spans) {
    const bool has_bg = std::ranges::any_of(spans, [](const ui::TextSpanRun& s) {
        return (s.bg & 0xffu) != 0;
    });
    if (has_bg && text.length > 0) {
        const auto raw_utf8 = utf8(text);
        CFArrayRef lines = CTFrameGetLines(frame);
        const CFIndex line_count = CFArrayGetCount(lines);
        if (line_count > 0) {
            std::vector<CGPoint> origins(static_cast<size_t>(line_count));
            CTFrameGetLineOrigins(frame, CFRangeMake(0, 0), origins.data());
            for (CFIndex idx = 0; idx < line_count; ++idx) {
                auto line = static_cast<CTLineRef>(CFArrayGetValueAtIndex(lines, idx));
                const CFRange lr = CTLineGetStringRange(line);
                if (lr.length <= 0) continue;
                CGFloat ascent = 0, descent = 0, leading = 0;
                (void)CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
                const NSUInteger line_start = static_cast<NSUInteger>(lr.location);
                const NSUInteger line_end = line_start + static_cast<NSUInteger>(lr.length);
                for (const auto& span : spans) {
                    if ((span.bg & 0xffu) == 0) continue;
                    const NSRange r = utf16_range_for_utf8_bytes(raw_utf8, span.byte_begin, span.byte_end);
                    if (r.location == NSNotFound || r.length == 0) continue;
                    const NSUInteger s0 = std::max(line_start, r.location);
                    const NSUInteger s1 = std::min(line_end, r.location + r.length);
                    if (s1 <= s0) continue;
                    CGFloat x0 = CTLineGetOffsetForStringIndex(line, static_cast<CFIndex>(s0), nullptr);
                    CGFloat x1 = CTLineGetOffsetForStringIndex(line, static_cast<CFIndex>(s1), nullptr);
                    if (x1 < x0) std::swap(x0, x1);
                    if (x1 <= x0) continue;
                    CGColorRef bg = create_srgb_color(span.bg);
                    if (bg) {
                        CGContextSetFillColorWithColor(context, bg);
                        CGContextFillRect(context,
                                          CGRectMake(origins[static_cast<size_t>(idx)].x + x0,
                                                     origins[static_cast<size_t>(idx)].y - descent,
                                                     x1 - x0, ascent + descent));
                        CGColorRelease(bg);
                    }
                }
            }
        }
    }
    CTFrameDraw(frame, context);
}

CGImageRef decode_image(std::span<const std::byte> encoded) {
    if (encoded.empty()) return nullptr;
    if (encoded.size() > static_cast<size_t>(std::numeric_limits<CFIndex>::max())) return nullptr;
    auto data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(encoded.data()),
                             static_cast<CFIndex>(encoded.size()));
    if (!data) return nullptr;
    auto source = CGImageSourceCreateWithData(data, nullptr);
    CFRelease(data);
    if (!source) return nullptr;
    NSDictionary* options = @{(__bridge NSString*)kCGImageSourceShouldCacheImmediately : [NSNumber numberWithBool:YES]};
    auto image = CGImageSourceCreateImageAtIndex(source, 0, (__bridge CFDictionaryRef)options);
    CFRelease(source);
    return image;
}

std::string_view accessibility_role(Role role) {
    switch (role) {
    case Role::None: return {};
    case Role::Group:
    case Role::Dialog: return "AXGroup";
    case Role::Heading: return "AXHeading";
    case Role::Paragraph:
    case Role::Text:
    case Role::Status: return "AXStaticText";
    case Role::Button: return "AXButton";
    case Role::Link: return "AXLink";
    case Role::Image: return "AXImage";
    case Role::List: return "AXList";
    case Role::ListItem:
    case Role::Option: return "AXRow";
    case Role::TextBox: return "AXTextField";
    case Role::Menu: return "AXMenu";
    case Role::MenuItem: return "AXMenuItem";
    case Role::TabList: return "AXTabGroup";
    case Role::Tab: return "AXRadioButton";
    case Role::TabPanel: return "AXGroup";
    case Role::Tree: return "AXOutline";
    case Role::TreeItem:
    case Role::Row: return "AXRow";
    case Role::Table: return "AXTable";
    case Role::Cell: return "AXCell";
    case Role::ColumnHeader: return "AXColumn";
    case Role::Separator: return "AXSplitter";
    }
    throw std::invalid_argument("unknown UI accessibility role");
}

std::string json_quote(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\f': out += "\\f"; break;
        case '\r': out += "\\r"; break;
        default:
            if (ch < 32) {
                out += "\\u00";
                out += hex[ch >> 4];
                out += hex[ch & 15];
            } else {
                out += static_cast<char>(ch);
            }
        }
    }
    out += '"';
    return out;
}

std::string accessibility_tree_json(
    std::span<const ui::NodeId> roots,
    const std::function<AccessibilityNode(ui::NodeId)>& read) {
    std::string out = "{\"role\":\"AXGroup\",\"label\":\"\",\"children\":[";
    const auto append = [&](std::span<const ui::NodeId> siblings, auto&& self) -> void {
        bool first = true;
        for (auto id : siblings) {
            if (!first) out += ',';
            first = false;
            const auto node = read(id);
            const auto [x, y, w, h] = node.bounds;
            out += "{\"node_id\":" + std::to_string(id);
            out += ",\"role\":" + json_quote(node.role);
            out += ",\"label\":" + json_quote(node.label);
            if (node.metadata.heading_level) {
                out += ",\"heading_level\":" + std::to_string(*node.metadata.heading_level);
            }
            if (!node.metadata.role_description.empty()) {
                out += ",\"role_description\":" + json_quote(node.metadata.role_description);
            }
            out += ",\"bounds\":{\"x\":" + std::to_string(x);
            out += ",\"y\":" + std::to_string(y);
            out += ",\"w\":" + std::to_string(w);
            out += ",\"h\":" + std::to_string(h) + "},\"children\":[";
            self(node.children, self);
            if (!node.fragments.empty()) {
                std::ostringstream fragments;
                fragments.imbue(std::locale::classic());
                bool comma = !node.children.empty();
                for (const auto& fragment : node.fragments) {
                    if (comma) fragments << ',';
                    ui::write_virtual_accessibility(fragments, fragment);
                    comma = true;
                }
                out += fragments.str();
            }
            out += "]}";
        }
    };
    append(roots, append);
    out += "]}";
    return out;
}

bool CompositeSpring::set_frequency(float frequency) {
    if (!std::isfinite(frequency) || frequency < 0) {
        throw std::invalid_argument("invalid UI spring frequency");
    }
    frequency_ = frequency;
    if (frequency_ == 0) {
        displacement_ = {};
        velocity_ = {};
        active_ = false;
    }
    return active_;
}

bool CompositeSpring::set_target(Composite value) {
    active_ = false;
    if (frequency_ != 0) {
        for (size_t i = 0; i < std::size(spring_fields); ++i) {
            const auto field = spring_fields[i];
            displacement_[i] += double{target_.*field} - value.*field;
            active_ |= displacement_[i] != 0 || velocity_[i] != 0;
        }
    }
    target_ = value;
    return active_;
}

void CompositeSpring::validate_timestep(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0) {
        throw std::invalid_argument("invalid UI spring timestep");
    }
}

bool CompositeSpring::step(double seconds) {
    validate_timestep(seconds);
    if (!active_ || seconds == 0) return active_;
    const double omega = frequency_;
    const double decay = std::exp(-omega * seconds);
    bool at_rest = true;
    for (size_t i = 0; i < std::size(spring_fields); ++i) {
        auto& distance = displacement_[i];
        auto& velocity = velocity_[i];
        const double slope = velocity + omega * distance;
        // Closed-form solution for a critically damped spring.
        distance = decay * distance + (decay * seconds) * slope;
        velocity = decay * velocity - (decay * seconds) * omega * slope;
        at_rest &= std::abs(distance) < 0.0001 && std::abs(velocity) < 0.001;
    }
    if (at_rest) {
        displacement_ = {};
        velocity_ = {};
        active_ = false;
    }
    return active_;
}

SpringSample CompositeSpring::sample() const {
    const auto value = [&](size_t i) { return target_.*spring_fields[i] + displacement_[i]; };
    return {value(0), value(1), value(2), value(3), value(4), value(5),
            std::clamp(value(6), 0.0, 1.0)};
}

} // namespace kova::ui_host::apple_common
