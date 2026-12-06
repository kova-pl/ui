#pragma once

#include "kova/ui/mount_batch.hpp"
#include "kova/view_backend/wgsl.hpp"

namespace kova::ui {

using view_backend::ShaderUniformValue;

struct alignas(16) ShaderBuiltins {
    std::array<float, 2> size;
    float time;
    float scale;
};

static_assert(sizeof(ShaderBuiltins) == 16);

struct ShaderClip {
    Rect local_bounds;
    Rect visible_world; // Intersection with the viewport and ancestor scroll clips.
    float corner_radius;

    // Node-local superellipse. The curve joins the straight edges continuously.
    [[nodiscard]] bool contains(float x, float y) const noexcept;
};

struct ShaderFrame {
    std::string_view source;
    std::span<const std::byte> uniforms;
    ShaderBuiltins kova;
};

// The compositor owns the retained textures and releases them with their nodes.
// Bounds/transforms come from the same retained node used for native painting.
class ShaderCompositor {
public:
    virtual ~ShaderCompositor() = default;
    virtual void paint_background(NodeId node) = 0;
    virtual bool render_shader(NodeId node, const ShaderFrame& frame) = 0;
    virtual void paint_shader(NodeId node, const ShaderClip& clip) = 0;
    virtual void paint_children(NodeId node) = 0;
};

class ShaderView {
public:
    explicit ShaderView(std::string source);
    ShaderView(std::string source, std::span<const std::byte> packed_uniforms);

    [[nodiscard]] bool is_static() const noexcept { return validation_.is_static; }
    [[nodiscard]] bool needs_continuous_redraw() const noexcept;
    [[nodiscard]] bool needs_frame() const noexcept;
    [[nodiscard]] const ShaderClip& clip() const noexcept { return clip_; }
    [[nodiscard]] std::span<const view_backend::ShaderUniform> uniform_layout() const noexcept {
        return validation_.uniforms;
    }

    void set_uniform(std::string_view name, const ShaderUniformValue& value, uint32_t index = 0);
    void set_geometry(Rect local_bounds, Rect visible_world, float corner_radius) noexcept;
    // A host can additionally suspend rendering while a node or window is occluded.
    void set_visible(bool visible) noexcept { visible_ = visible; }
    void invalidate_frame() noexcept { dirty_ = true; has_frame_ = false; }

    // Time is in seconds, size is in logical pixels, and scale is pixels per logical pixel.
    void composite(NodeId node, ShaderCompositor& compositor, float time, float scale);

private:
    [[nodiscard]] bool drawable() const noexcept;

    std::string source_;
    view_backend::WgslValidation validation_;
    std::vector<std::byte> uniforms_;
    ShaderClip clip_{};
    float scale_ = 0;
    bool visible_ = true, dirty_ = true, has_frame_ = false;
};

} // namespace kova::ui
