#pragma once
#include "kova/pal/kova_scene_pal.h"
#include <array>
#include <functional>
#include <span>
#ifdef __OBJC__
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#endif
namespace kova::ui_host::apple_common {
inline constexpr uint32_t tabular_nums = 1u << 31;
[[nodiscard]] ui::ShapedText measure_text(std::string_view text, uint32_t font_token, float font_size, float width);
#ifdef __OBJC__
NSString* copy_string(std::string_view text);
std::string utf8(NSString* string);
NSRange utf16_range_for_utf8_bytes(std::string_view utf8_text, uint32_t byte_begin, uint32_t byte_end) noexcept;
CTFontRef create_font(uint32_t token, CGFloat size) CF_RETURNS_RETAINED;
CTFrameRef create_text_frame(NSString* text, uint32_t token, CGFloat size, CGColorRef color, CGSize bounds) CF_RETURNS_RETAINED;
CTFrameRef create_styled_text_frame(NSString* text, uint32_t token, CGFloat size, CGColorRef color,
                                    std::span<const ui::TextSpanRun> spans, CGSize bounds) CF_RETURNS_RETAINED;
void draw_styled_text_frame(CGContextRef context, CTFrameRef frame, NSString* text, std::span<const ui::TextSpanRun> spans);
CGImageRef decode_image(std::span<const std::byte> encoded) CF_RETURNS_RETAINED;
#endif
[[nodiscard]] std::string_view accessibility_role(ui::Role role);
struct AccessibilityNode {
    std::string role, label; std::array<double, 4> bounds; std::span<const ui::NodeId> children;
    ui::AccessibilityMetadata metadata; std::vector<ui::ProjectedAccessNode> fragments;
};
[[nodiscard]] std::string json_quote(std::string_view value);
[[nodiscard]] std::string accessibility_tree_json(std::span<const ui::NodeId> roots,
                                                  const std::function<AccessibilityNode(ui::NodeId)>& read);
struct SpringSample { double a, b, c, d, tx, ty, opacity; };
class CompositeSpring {
public:
    bool set_frequency(float frequency);
    bool set_target(ui::Composite value);
    bool step(double seconds);
    [[nodiscard]] SpringSample sample() const;
    [[nodiscard]] const ui::Composite& target() const { return target_; }
    static void validate_timestep(double seconds);
private:
    ui::Composite target_{1, 0, 0, 1, 0, 0, 1, 0, 0}; float frequency_ = 0;
    std::array<double, 7> displacement_{}, velocity_{}; bool active_ = false;
};
} // namespace kova::ui_host::apple_common
