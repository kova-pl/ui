#include "kova/ui/shader_view.hpp"

#include <algorithm>
#include <cmath>

namespace kova::ui {

bool ShaderClip::contains(float x, float y) const noexcept {
    const auto [left, top, width, height] = local_bounds;
    if (!(x >= left && y >= top && x < left + width && y < top + height)) return false;
    const auto radius = corner_radius;
    if (radius <= 0) return true;
    const auto dx = std::max(0.0f, radius - std::min(x - left, left + width - x)) / radius;
    const auto dy = std::max(0.0f, radius - std::min(y - top, top + height - y)) / radius;
    const auto xx = dx * dx, yy = dy * dy;
    return xx * xx + yy * yy <= 1;
}

ShaderView::ShaderView(std::string source)
    : source_(std::move(source)), validation_(view_backend::validate_wgsl(source_)) {
    if (!validation_) throw std::invalid_argument(validation_.error->message);
    uniforms_.resize(validation_.uniform_size);
}

ShaderView::ShaderView(std::string source, std::span<const std::byte> packed_uniforms)
    : ShaderView(std::move(source)) {
    if (packed_uniforms.size() != uniforms_.size())
        throw std::invalid_argument("packed shader uniforms have the wrong size");
    std::ranges::copy(packed_uniforms, uniforms_.begin());
}

void ShaderView::set_uniform(std::string_view name, const ShaderUniformValue& value, uint32_t index) {
    if (view_backend::write_shader_uniform(validation_.uniforms, uniforms_, name, index, value))
        dirty_ = true;
}

void ShaderView::set_geometry(Rect bounds, Rect visible, float radius) noexcept {
    if (clip_.local_bounds.w != bounds.w || clip_.local_bounds.h != bounds.h) dirty_ = true;
    clip_ = {bounds, visible, std::clamp(radius, 0.0f, std::max(0.0f, std::min(bounds.w, bounds.h) * 0.5f))};
}

bool ShaderView::drawable() const noexcept {
    return visible_ && clip_.visible_world.w > 0 && clip_.visible_world.h > 0
        && clip_.local_bounds.w > 0 && clip_.local_bounds.h > 0;
}

bool ShaderView::needs_continuous_redraw() const noexcept { return drawable() && !is_static(); }

bool ShaderView::needs_frame() const noexcept { return drawable() && (dirty_ || !is_static()); }

void ShaderView::composite(NodeId node, ShaderCompositor& compositor, float time, float scale) {
    if (!(scale > 0) || !std::isfinite(scale) || !std::isfinite(time))
        throw std::invalid_argument("invalid shader frame time or scale");
    compositor.paint_background(node);
    if (drawable()) {
        if (needs_frame() || scale_ != scale) {
            const auto bounds = clip_.local_bounds;
            const ShaderFrame frame{source_, uniforms_, {{bounds.w, bounds.h}, time, scale}};
            if (compositor.render_shader(node, frame)) {
                dirty_ = false;
                scale_ = scale;
                has_frame_ = true;
            }
        }
        if (has_frame_) compositor.paint_shader(node, clip_);
    }
    compositor.paint_children(node);
}

} // namespace kova::ui
