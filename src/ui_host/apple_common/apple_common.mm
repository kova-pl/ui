#include "kova/ui_host/apple_common.hpp"
#import <ImageIO/ImageIO.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
namespace kova::ui_host::apple_common { namespace { using ui::Composite; using ui::Role; constexpr float Composite::* spring_fields[] = {
    &Composite::a, &Composite::b, &Composite::c, &Composite::d, &Composite::tx, &Composite::ty, &Composite::opacity,
}; CGColorRef create_srgb_color(uint32_t rrggbbaa) CF_RETURNS_RETAINED { constexpr CGFloat s = 1.0 / 255.0; const auto c = host_rgba8(rrggbbaa);
    const CGFloat comp[4] = {c.r * s, c.g * s, c.b * s, c.a * s}; CGColorSpaceRef sp = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGColorRef col = CGColorCreate(sp, comp); CGColorSpaceRelease(sp); return col; }
} // namespace
NSString* copy_string(std::string_view text) { if (text.empty()) { return @""; }
    NSString* s = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
    if (!s) { throw std::invalid_argument("invalid UTF-8 in UI text"); } return s;
} std::string utf8(NSString* string) { const auto n = [string lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    return n == 0 ? std::string{} : std::string{string.UTF8String, n}; } CTFontRef create_font(uint32_t token, CGFloat size) {
    if (!std::isfinite(size) || size <= 0) { throw std::invalid_argument("invalid UI font size"); }
    const bool tab = (token & tabular_nums) != 0 || token == static_cast<uint32_t>(ui::FontToken::TabularNums); token &= ~tabular_nums;
    CTFontUIFontType tp = (token == 2 || token == 3) ? kCTFontUIFontEmphasizedSystem
                        : (token == 4 ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem); CTFontRef f = CTFontCreateUIFontForLanguage(tp, size, nullptr);
    if (!f) { f = CTFontCreateWithName(CFSTR("Helvetica"), size, nullptr); } if (!tab) { return f; } NSDictionary* feat = @{
        (__bridge NSString*)kCTFontFeatureTypeIdentifierKey : [NSNumber numberWithInt:kNumberSpacingType],
        (__bridge NSString*)kCTFontFeatureSelectorIdentifierKey : [NSNumber numberWithInt:kMonospacedNumbersSelector],
    }; NSDictionary* attrs = @{(__bridge NSString*)kCTFontFeatureSettingsAttribute : @[feat]};
    CTFontDescriptorRef desc = CTFontDescriptorCreateWithAttributes((__bridge CFDictionaryRef)attrs);
    auto adj = CTFontCreateCopyWithAttributes(f, size, nullptr, desc); CFRelease(desc); if (!adj) { return f; } CFRelease(f); return adj; }
ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width) { if (text.empty()) { return {}; }
    @autoreleasepool {
        NSString* str = copy_string(text); CTFontRef font = create_font(font_token, font_size);
        NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName : (__bridge id)font};
        const auto eh = CTFontGetAscent(font) + CTFontGetDescent(font) + CTFontGetLeading(font); CFRelease(font); ui::ShapedText res{};
        const auto add_line = [&](CTLineRef line, bool wrapped) { CGFloat a = 0, d = 0, l = 0; double adv = CTLineGetTypographicBounds(line, &a, &d, &l);
            if (wrapped) { adv -= CTLineGetTrailingWhitespaceWidth(line); }
            res.w = std::max(res.w, static_cast<float>(adv)); res.h += static_cast<float>(a + d + l);
            ++res.lines; CFRelease(line);
        }; for (NSUInteger s = 0, e = 0; s < str.length; s = e) {
            NSUInteger ce = 0; [str getLineStart:nullptr end:&e contentsEnd:&ce forRange:NSMakeRange(s, 0)];
            NSString* para = [str substringWithRange:NSMakeRange(s, ce - s)]; if (para.length == 0) { res.h += static_cast<float>(eh); ++res.lines; } else {
                NSAttributedString* at = [[NSAttributedString alloc] initWithString:para attributes:attrs]; auto ch = (__bridge CFAttributedStringRef)at;
                if (!std::isfinite(width)) { add_line(CTLineCreateWithAttributedString(ch), false); } else {
                    CTTypesetterRef ts = CTTypesetterCreateWithAttributedString(ch); const auto len = static_cast<CFIndex>(para.length);
                    for (CFIndex p = 0; p < len;) { auto c = CTTypesetterSuggestLineBreak(ts, p, std::max(0.0f, width));
                        if (c == 0) { c = [para rangeOfComposedCharacterSequenceAtIndex:p].length; }
                        add_line(CTTypesetterCreateLine(ts, CFRangeMake(p, c)), p + c < len); p += c; } CFRelease(ts); } }
            if (e == str.length && e != ce) { res.h += static_cast<float>(eh); ++res.lines; } } return res;
    } } NSRange utf16_range_for_utf8_bytes(std::string_view u8, uint32_t b0, uint32_t b1) noexcept {
    if (b0 >= b1 || b1 > u8.size()) { return NSMakeRange(NSNotFound, 0); } NSUInteger u16 = 0, beg = NSNotFound; size_t i = 0;
    while (i < b1) { if (i == b0) { beg = u16; } const auto c = static_cast<uint8_t>(u8[i]);
        size_t st = c < 0x80 ? 1 : ((c & 0xe0) == 0xc0 ? 2 : ((c & 0xf0) == 0xe0 ? 3 : ((c & 0xf8) == 0xf0 ? 4 : 0)));
        if (st == 0 || i + st > u8.size()) { return NSMakeRange(NSNotFound, 0); } i += st; u16 += (st == 4 ? 2 : 1);
    } return (i == b1 && beg != NSNotFound && u16 > beg) ? NSMakeRange(beg, u16 - beg) : NSMakeRange(NSNotFound, 0); }
CTFrameRef create_styled_text_frame(NSString* text, uint32_t token, CGFloat size, CGColorRef color,
                                    std::span<const ui::TextSpanRun> spans, CGSize bounds) { CTFontRef font = create_font(token, size);
    NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName : (__bridge id)font,
                            (__bridge NSString*)kCTForegroundColorAttributeName : (__bridge id)color}; CFRelease(font);
    NSMutableAttributedString* at = [[NSMutableAttributedString alloc] initWithString:text attributes:attrs]; if (!spans.empty() && text.length > 0) {
        const auto raw = utf8(text); for (const auto& s : spans) { const NSRange r = utf16_range_for_utf8_bytes(raw, s.byte_begin, s.byte_end);
            if (r.location == NSNotFound || r.length == 0 || r.location + r.length > text.length) { continue; } if (s.color != 0) {
                if (CGColorRef fg = create_srgb_color(s.color)) {
                    [at addAttribute:(__bridge NSString*)kCTForegroundColorAttributeName value:(__bridge id)fg range:r]; CGColorRelease(fg); } }
            if ((s.flags & 1u) != 0) { [at addAttribute:(__bridge NSString*)kCTUnderlineStyleAttributeName
                           value:[NSNumber numberWithInt:kCTUnderlineStyleSingle] range:r]; } } }
    auto setter = CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)at); auto path = CGPathCreateWithRect({CGPointZero, bounds}, nullptr);
    auto frame = CTFramesetterCreateFrame(setter, CFRangeMake(0, 0), path, nullptr); CGPathRelease(path); CFRelease(setter); return frame; }
CTFrameRef create_text_frame(NSString* text, uint32_t token, CGFloat size, CGColorRef color, CGSize bounds) {
    return create_styled_text_frame(text, token, size, color, {}, bounds); }
void draw_styled_text_frame(CGContextRef ctx, CTFrameRef frame, NSString* text, std::span<const ui::TextSpanRun> spans) {
    if (text.length > 0 && std::ranges::any_of(spans, [](const auto& s) { return (s.bg & 0xffu) != 0; })) {
        const auto raw = utf8(text); CFArrayRef lines = CTFrameGetLines(frame); const CFIndex n = CFArrayGetCount(lines); if (n > 0) {
            std::vector<CGPoint> org(static_cast<size_t>(n)); CTFrameGetLineOrigins(frame, CFRangeMake(0, 0), org.data());
            for (CFIndex idx = 0; idx < n; ++idx) { auto line = static_cast<CTLineRef>(CFArrayGetValueAtIndex(lines, idx));
                const CFRange lr = CTLineGetStringRange(line); if (lr.length <= 0) { continue; }
                CGFloat asc = 0, desc = 0, lead = 0; (void)CTLineGetTypographicBounds(line, &asc, &desc, &lead);
                const auto ls = static_cast<NSUInteger>(lr.location), le = ls + static_cast<NSUInteger>(lr.length); for (const auto& s : spans) {
                    if ((s.bg & 0xffu) == 0) { continue; } const NSRange r = utf16_range_for_utf8_bytes(raw, s.byte_begin, s.byte_end);
                    if (r.location == NSNotFound || r.length == 0) { continue; }
                    const NSUInteger s0 = std::max(ls, r.location), s1 = std::min(le, r.location + r.length); if (s1 <= s0) { continue; }
                    CGFloat x0 = CTLineGetOffsetForStringIndex(line, static_cast<CFIndex>(s0), nullptr);
                    CGFloat x1 = CTLineGetOffsetForStringIndex(line, static_cast<CFIndex>(s1), nullptr); if (x1 < x0) { std::swap(x0, x1); } if (x1 > x0) {
                        if (CGColorRef bg = create_srgb_color(s.bg)) { CGContextSetFillColorWithColor(ctx, bg);
                            CGContextFillRect(ctx, CGRectMake(org[static_cast<size_t>(idx)].x + x0,
                                org[static_cast<size_t>(idx)].y - desc, x1 - x0, asc + desc)); CGColorRelease(bg); } } } } } } CTFrameDraw(frame, ctx); }
CGImageRef decode_image(std::span<const std::byte> enc) {
    if (enc.empty() || enc.size() > static_cast<size_t>(std::numeric_limits<CFIndex>::max())) { return nullptr; }
    auto data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(enc.data()), static_cast<CFIndex>(enc.size())); if (!data) { return nullptr; }
    auto src = CGImageSourceCreateWithData(data, nullptr); CFRelease(data); if (!src) { return nullptr; }
    NSDictionary* opts = @{(__bridge NSString*)kCGImageSourceShouldCacheImmediately : [NSNumber numberWithBool:YES]};
    auto img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts); CFRelease(src); return img; }
std::string_view accessibility_role(Role role) { switch (role) { case Role::None: return {};
    case Role::Group: case Role::Dialog: case Role::TabPanel: return "AXGroup";
    case Role::Heading: return "AXHeading";
    case Role::Paragraph: case Role::Text: case Role::Status: return "AXStaticText";
    case Role::Button: return "AXButton"; case Role::Link: return "AXLink"; case Role::Image: return "AXImage";
    case Role::List: return "AXList"; case Role::ListItem: case Role::Option: case Role::TreeItem: case Role::Row: return "AXRow";
    case Role::TextBox: return "AXTextField"; case Role::Menu: return "AXMenu"; case Role::MenuItem: return "AXMenuItem";
    case Role::TabList: return "AXTabGroup"; case Role::Tab: return "AXRadioButton"; case Role::Tree: return "AXOutline";
    case Role::Table: return "AXTable"; case Role::Cell: return "AXCell"; case Role::ColumnHeader: return "AXColumn";
    case Role::Separator: return "AXSplitter";
    } throw std::invalid_argument("unknown UI accessibility role"); } std::string json_quote(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef"; std::string out = "\""; for (const unsigned char ch : value) {
        if (ch == '"') { out += "\\\""; } else if (ch == '\\') { out += "\\\\"; } else if (ch == '\b') { out += "\\b"; } else if (ch == '\t') { out += "\\t"; }
        else if (ch == '\n') { out += "\\n"; } else if (ch == '\f') { out += "\\f"; } else if (ch == '\r') { out += "\\r"; }
        else if (ch < 32) { out += "\\u00"; out += hex[ch >> 4]; out += hex[ch & 15]; } else { out += static_cast<char>(ch); } } return out + '"';
} std::string accessibility_tree_json(std::span<const ui::NodeId> roots,
                                    const std::function<AccessibilityNode(ui::NodeId)>& read) {
    std::string out = "{\"role\":\"AXGroup\",\"label\":\"\",\"children\":["; const auto append = [&](std::span<const ui::NodeId> sibs, auto&& self) -> void {
        bool first = true; for (auto id : sibs) { if (!first) { out += ','; } first = false; const auto n = read(id); const auto [x, y, w, h] = n.bounds;
            out += "{\"node_id\":" + std::to_string(id) + ",\"role\":" + json_quote(n.role) + ",\"label\":" + json_quote(n.label);
            if (n.metadata.heading_level) { out += ",\"heading_level\":" + std::to_string(*n.metadata.heading_level); }
            if (!n.metadata.role_description.empty()) { out += ",\"role_description\":" + json_quote(n.metadata.role_description); }
            out += ",\"bounds\":{\"x\":" + std::to_string(x) + ",\"y\":" + std::to_string(y) +
                   ",\"w\":" + std::to_string(w) + ",\"h\":" + std::to_string(h) + "},\"children\":["; self(n.children, self); bool comma = !n.children.empty();
            for (const auto& f : n.fragments) { if (comma) { out += ','; } comma = true;
                out += "{\"stable_key\":" + json_quote(f.descriptor.stable_key) + ",\"role\":" +
                       json_quote(accessibility_role(f.descriptor.role)) + ",\"label\":" + json_quote(f.descriptor.label) +
                       ",\"value\":" + json_quote(f.descriptor.value);
                if (f.descriptor.metadata.heading_level) { out += ",\"heading_level\":" + std::to_string(*f.descriptor.metadata.heading_level); }
                if (!f.descriptor.metadata.role_description.empty()) { out += ",\"role_description\":" + json_quote(f.descriptor.metadata.role_description); }
                out += ",\"bounds\":{\"x\":" + std::to_string(f.bounds.x) + ",\"y\":" + std::to_string(f.bounds.y) +
                       ",\"w\":" + std::to_string(f.bounds.w) + ",\"h\":" + std::to_string(f.bounds.h) + "},\"children\":[]}"; } out += "]}"; } };
    append(roots, append); return out + "]}"; } bool CompositeSpring::set_frequency(float f) {
    if (!std::isfinite(f) || f < 0) { throw std::invalid_argument("invalid UI spring frequency"); }
    frequency_ = f; if (f == 0) { displacement_ = {}; velocity_ = {}; active_ = false; } return active_; } bool CompositeSpring::set_target(Composite v) {
    active_ = false; if (frequency_ != 0) { for (size_t i = 0; i < std::size(spring_fields); ++i) {
            const auto fld = spring_fields[i]; displacement_[i] += double{target_.*fld} - v.*fld; active_ |= displacement_[i] != 0 || velocity_[i] != 0; } }
    target_ = v; return active_; } void CompositeSpring::validate_timestep(double s) {
    if (!std::isfinite(s) || s < 0) { throw std::invalid_argument("invalid UI spring timestep"); } } bool CompositeSpring::step(double s) {
    validate_timestep(s); if (!active_ || s == 0) { return active_; } const double w = frequency_, dec = std::exp(-w * s); bool rest = true;
    for (size_t i = 0; i < std::size(spring_fields); ++i) { auto& d = displacement_[i]; auto& v = velocity_[i]; const double sl = v + w * d;
        d = dec * d + (dec * s) * sl; v = dec * v - (dec * s) * w * sl; rest &= std::abs(d) < 0.0001 && std::abs(v) < 0.001; }
    if (rest) { displacement_ = {}; velocity_ = {}; active_ = false; } return active_;
} SpringSample CompositeSpring::sample() const { const auto val = [&](size_t i) { return target_.*spring_fields[i] + displacement_[i]; };
    return {val(0), val(1), val(2), val(3), val(4), val(5), std::clamp(val(6), 0.0, 1.0)}; }
} // namespace kova::ui_host::apple_common
