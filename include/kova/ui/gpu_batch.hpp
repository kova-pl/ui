#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kova::ui {
enum class GpuPrimitiveKind : uint32_t {
    RoundedRect, Border, BoxShadow, LinearGradient, GlyphQuad, ImageQuad,
    ClipPush, ClipPop, LayerComposite
};

struct BatchRect { float x, y, w, h; };
struct BatchUv { float u0, v0, u1, v1; };

// Storage layout shared with both shader modules. Pixel coordinates, TL/TR/BR/BL
// radii, straight 0xRRGGBBAA colors. Shadow rect is the offset caster.
struct alignas(16) GpuBatchInstance {
    BatchRect rect;
    float radii[4];
    BatchUv uv;
    GpuPrimitiveKind kind;
    uint32_t texture, color, end_color;
    float stroke, blur, reserved[2];
};

struct BatchScissor { uint32_t left, top, right, bottom; };
struct GpuBatchCommand {
    GpuPrimitiveKind kind;
    uint32_t texture, first, count;
    BatchScissor scissor;
};

// Borrowed until the next finish() or destruction of the encoder.
struct GpuBatchBuffer {
    const GpuBatchInstance* instances;
    const GpuBatchCommand* commands;
    uint32_t instance_count, draw_call_count, pipeline_switches;
};
static_assert(sizeof(GpuBatchInstance) == 80 && sizeof(GpuBatchCommand) == 32);
static_assert(std::is_trivial_v<GpuBatchInstance> && std::is_standard_layout_v<GpuBatchInstance>);
static_assert(std::is_trivial_v<GpuBatchCommand> && std::is_trivial_v<GpuBatchBuffer>);

class GpuBatchEncoder {
public:
    void push(GpuBatchInstance item) { input_.push_back(item); }
    void clear() { input_.clear(); }
    GpuBatchBuffer finish(uint32_t width, uint32_t height, bool sort_state = true);

    // Bind state and scissor once, then draw six vertices per instance.
    template<class Draw>
    static void dispatch(GpuBatchBuffer buffer, Draw&& draw) {
        for (uint32_t i = 0; i < buffer.draw_call_count; ++i) {
            const auto& cmd = buffer.commands[i];
            draw(cmd, std::span(buffer.instances + cmd.first, cmd.count));
        }
    }
private:
    std::vector<GpuBatchInstance> input_, instances_;
    std::vector<GpuBatchCommand> commands_;
};

// Texture slots are indexed by instance.texture. Nearest, clamp-to-edge.
// Glyphs use alpha, images use straight RGBA, layers use premultiplied RGBA.
struct BatchTexture {
    uint32_t width, height;
    std::span<const uint32_t> pixels;
};

class CpuBatchRasterizer {
public:
    // Transparent clear, premultiplied 0xRRGGBBAA result.
    static std::vector<uint32_t> render(GpuBatchBuffer buffer, uint32_t width, uint32_t height,
                                        std::span<const BatchTexture> textures = {});
};
std::string_view wgsl_batch_shader_source();
std::string_view msl_batch_shader_source();
} // namespace kova::ui
