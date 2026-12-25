#include "kova/ui/gpu_batch.hpp"

#include <cstdlib>
#include <cstdio>

using namespace kova::ui;
using Kind = GpuPrimitiveKind;
#define check(ok) do { if (!(ok)) { std::fprintf(stderr, "failed %s\n", #ok); std::abort(); } } while (false)

static GpuBatchInstance item(Kind kind, BatchRect rect, uint32_t color = 0xffffffff) {
    return {rect, {}, {0,0,1,1}, kind, 0, color, 0xffffffff, 1, 0, {}};
}

static void batching() {
    GpuBatchEncoder e;
    e.push(item(Kind::Border, {0,0,1,1}));
    e.push(item(Kind::RoundedRect, {1,0,1,1}));
    e.push(item(Kind::Border, {2,0,1,1}));
    check(e.finish(4,4,false).draw_call_count == 3);
    auto b = e.finish(4,4);
    check(b.draw_call_count == 2 && b.pipeline_switches == 1 && b.instance_count == 3);
    check(b.instances[0].kind == Kind::RoundedRect && b.commands[1].count == 2);
    e.clear();
    e.push(item(Kind::ClipPush, {1,1,3,3}));
    e.push(item(Kind::ClipPush, {0,0,2,2}));
    e.push(item(Kind::ImageQuad, {0,0,4,4}));
    e.push(item(Kind::RoundedRect, {0,0,4,4}));
    e.push(item(Kind::ClipPop, {}));
    e.push(item(Kind::RoundedRect, {0,0,4,4}));
    unsigned draws = 0;
    e.dispatch(e.finish(4,4), [&](auto& cmd, auto instances) {
        check(instances.size() == 1 && cmd.scissor.left == 1);
        check(cmd.scissor.bottom == (draws == 2 ? 4 : 2));
        check(cmd.kind == (draws == 0 ? Kind::ImageQuad : Kind::RoundedRect));
        ++draws;
    });
    check(draws == 3);
}

static void raster() {
    GpuBatchEncoder e;
    const uint32_t atlas[] = {0xff0000ff,0x00000080,0x00800080};
    const BatchTexture textures[] = {{3,1,atlas}};
    auto render = [&](bool sort = true) {
        return CpuBatchRasterizer::render(e.finish(6,4,sort),6,4,textures);
    };
    e.push(item(Kind::LinearGradient, {0,0,2,1}, 0x000000ff));
    auto glyph = item(Kind::GlyphQuad, {2,0,1,1}, 0x00ff00ff);
    glyph.uv = {1.f/3,0,2.f/3,1};
    e.push(glyph);
    auto image = item(Kind::ImageQuad, {3,0,1,1});
    image.uv.u1 = 1.f/3;
    e.push(image);
    auto layer = item(Kind::LayerComposite, {4,0,1,1});
    layer.uv.u0 = 2.f/3;
    e.push(layer);
    e.push(item(Kind::RoundedRect, {0,1,6,3}, 0x0000ffff));
    e.push(item(Kind::ClipPush, {1,1,1,1}));
    e.push(item(Kind::RoundedRect, {0,0,6,4}, 0xff000080));
    e.push(item(Kind::ClipPop, {}));
    auto p = render();
    check(p == render(false));
    check(p[0] == 0x404040ff && p[1] == 0xbfbfbfff);
    check(p[2] == 0x00800080 && p[3] == 0xff0000ff && p[4] == 0x00800080);
    check(p[6] == 0x0000ffff && p[7] == 0x80007fff && p[8] == 0x0000ffff);
    e.clear();
    auto border = item(Kind::Border, {0,0,4,4});
    border.radii[0] = 2;
    e.push(border);
    p = render();
    check(p[0] == 0x61616161 && p[3] == 0xffffffff && p[8] == 0);
    e.clear();
    auto shadow = item(Kind::BoxShadow, {1,1,3,3});
    shadow.blur = 1;
    auto empty = shadow;
    empty.rect.w = 0;
    e.push(empty);
    check(e.finish(6,4).instance_count == 0);
    e.push(shadow);
    p = render();
    check(p[6] == 0x40404040 && p[7] == 0xbfbfbfbf && p[14] == 0xffffffff);
}

// Shared four-pixel golden with the headless Kova suite.
static void texture_order() {
    const uint32_t red[] = {0xff0000ff}, blue[] = {0x0000ffff};
    const BatchTexture slots[] = {{1,1,red}, {1,1,blue}};
    GpuBatchEncoder e;
    auto image = item(Kind::ImageQuad, {0,0,1,1});
    image.texture = 1;
    e.push(image);
    e.push(item(Kind::ImageQuad, {1,0,1,1}));
    image.rect.x = 2;
    e.push(image);
    e.push(item(Kind::RoundedRect, {2,0,1,1}, 0xff000080));
    e.push(item(Kind::ClipPush, {1,0,3,1}));
    e.push(item(Kind::ClipPush, {0,0,2,1}));
    e.push(item(Kind::RoundedRect, {0,0,4,1}, 0x00ff00ff));
    e.push(item(Kind::ClipPop, {}));
    e.push(item(Kind::RoundedRect, {3,0,1,1}));
    e.push(item(Kind::ClipPop, {}));
    auto b = e.finish(4,1);
    check(b.commands[0].texture == 0 && b.commands[1].count == 2);
    check(b.draw_call_count == 5 && b.pipeline_switches == 1);
    const std::vector<uint32_t> expected{0x0000ffff,0x00ff00ff,0x80007fff,0xffffffff};
    check(CpuBatchRasterizer::render(b,4,1,slots) == expected);
}

int main() {
    texture_order();
    batching();
    for (auto source : {wgsl_batch_shader_source(), msl_batch_shader_source()}) {
        for (auto token : {"batch_vertex", "batch_fragment", "radii", "coverage", "nearestSampler"})
            check(source.find(token) != source.npos);
    }
    check(wgsl_batch_shader_source().find("@builtin(instance_index)") != std::string_view::npos);
    check(msl_batch_shader_source().find("[[instance_id]]") != std::string_view::npos);
    raster();
}
