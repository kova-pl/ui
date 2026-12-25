#include "kova/ui/gpu_batch.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <tuple>

namespace kova::ui {
namespace {
using Kind = GpuPrimitiveKind;
float pad(const GpuBatchInstance& a) {
    return a.kind == Kind::BoxShadow ? std::max(a.blur, 0.f) : 0.f;
}

bool can_pass(const GpuBatchInstance& a, const GpuBatchInstance& b) {
    if (std::tie(a.kind, a.texture) >= std::tie(b.kind, b.texture)) return false;
    const auto [x,y,w,h] = a.rect;
    const auto [u,v,s,t] = b.rect;
    float p = pad(a) + pad(b);
    return x+w+p <= u || u+s+p <= x || y+h+p <= v || v+t+p <= y;
}

// Half-open bounds tested at pixel centers.
BatchScissor intersect(BatchScissor s, BatchRect r) {
    auto edge = [](float x, uint32_t lo, uint32_t hi) {
        return uint32_t(std::clamp(std::ceil(double(x) - .5), double(lo), double(hi)));
    };
    s.left = edge(r.x, s.left, s.right);
    s.top = edge(r.y, s.top, s.bottom);
    s.right = edge(r.x+r.w, s.left, s.right);
    s.bottom = edge(r.y+r.h, s.top, s.bottom);
    return s;
}
} // namespace

GpuBatchBuffer GpuBatchEncoder::finish(uint32_t width, uint32_t height, bool sort_state) {
    if (input_.size() > UINT32_MAX) throw std::length_error("GPU instance limit");
    instances_.clear();
    commands_.clear();
    std::vector<BatchScissor> stack{{0, 0, width, height}};
    uint32_t first = 0, switches = 0;
    auto flush = [&] {
        while (first < instances_.size()) {
            const auto& a = instances_[first];
            uint32_t end = first + 1;
            while (end < instances_.size() && instances_[end].kind == a.kind &&
                   instances_[end].texture == a.texture) ++end;
            if (!commands_.empty() && commands_.back().kind != a.kind) ++switches;
            commands_.push_back({a.kind, a.texture, first, end-first, stack.back()});
            first = end;
        }
    };
    for (const auto& a : input_) {
        if (a.kind == Kind::ClipPush || a.kind == Kind::ClipPop) {
            flush();
            if (a.kind == Kind::ClipPush) stack.push_back(intersect(stack.back(), a.rect));
            else if (stack.size() > 1) stack.pop_back();
            continue;
        }
        if (a.rect.w <= 0 || a.rect.h <= 0) continue;
        instances_.push_back(a);
        // Stable insertion stops at the first painter-order dependency.
        auto j = instances_.size()-1;
        while (sort_state && j > first && can_pass(a, instances_[j-1])) {
            instances_[j] = instances_[j-1];
            --j;
        }
        instances_[j] = a;
    }
    flush();
    return {instances_.data(), commands_.data(), uint32_t(instances_.size()),
            uint32_t(commands_.size()), switches};
}

namespace {
float sat(float x) { return std::clamp(x, 0.f, 1.f); }

float distance_to_rect(const GpuBatchInstance& a, float u, float v) {
    float hx = a.rect.w*.5f, hy = a.rect.h*.5f;
    float radius = a.radii[v < hy ? (u < hx ? 0 : 1) : (u < hx ? 3 : 2)];
    float r = std::clamp(radius, 0.f, std::min(hx, hy));
    float x = std::abs(u-hx)-hx+r, y = std::abs(v-hy)-hy+r;
    float dx = std::max(0.f,x), dy = std::max(0.f,y);
    return std::sqrt(dx*dx+dy*dy) + std::min(0.f,std::max(x,y)) - r;
}

uint32_t sample(std::span<const BatchTexture> textures, const GpuBatchInstance& a,
                float u, float v) {
    if (a.texture >= textures.size()) return 0;
    const auto& t = textures[a.texture];
    if (!t.width || !t.height || t.pixels.size()/t.width < t.height) return 0;
    auto texel = [](float p, float lo, float hi, uint32_t n) {
        return std::min(size_t(sat(lo+(hi-lo)*p)*n), size_t(n-1));
    };
    return t.pixels[texel(v,a.uv.v0,a.uv.v1,t.height)*t.width +
                    texel(u,a.uv.u0,a.uv.u1,t.width)];
}

float channel(uint32_t c, unsigned shift) { return float((c >> shift) & 255)/255.f; }

uint32_t shade(const GpuBatchInstance& a, float x, float y, uint32_t dst,
               std::span<const BatchTexture> textures) {
    float u = x/a.rect.w, v = y/a.rect.h;
    float d = distance_to_rect(a,x,y);
    float coverage = sat(.5f-d);
    if (a.kind == Kind::Border) coverage -= sat(.5f-d-std::max(a.stroke,0.f));
    if (a.kind == Kind::BoxShadow && a.blur > 0) coverage = sat(.5f-d/(2*a.blur));
    float t = a.kind == Kind::LinearGradient ? u : 0.f;
    uint32_t tex = 0xffffffff;
    if (a.kind == Kind::ImageQuad || a.kind == Kind::LayerComposite || a.kind == Kind::GlyphQuad)
        tex = sample(textures,a,u,v);
    auto tint = [&](unsigned shift) {
        float c = channel(a.color,shift);
        return c + (channel(a.end_color,shift)-c)*t;
    };
    float opacity = tint(0)*coverage;
    float alpha = opacity*channel(tex,0);
    uint32_t out = 0;
    for (unsigned s : {0,8,16,24}) {
        float src = alpha;
        if (s) {
            float rgb = a.kind == Kind::GlyphQuad ? 1.f : channel(tex,s);
            src = tint(s)*rgb*(a.kind == Kind::LayerComposite ? opacity : alpha);
        }
        float value = src + channel(dst,s)*(1-alpha);
        out |= uint32_t(sat(value)*255+.5f) << s;
    }
    return out;
}
} // namespace

std::vector<uint32_t> CpuBatchRasterizer::render(GpuBatchBuffer buffer, uint32_t width,
        uint32_t height, std::span<const BatchTexture> textures) {
    std::vector<uint32_t> pixels(size_t(width)*height);
    GpuBatchEncoder::dispatch(buffer, [&](const auto& cmd, auto items) {
        for (const auto& a : items) {
            const auto [x,y,w,h] = a.rect;
            if (w <= 0 || h <= 0) continue;
            float p = pad(a);
            auto b = intersect(cmd.scissor, {x-p,y-p,w+2*p,h+2*p});
            for (auto j = b.top; j < std::min(height,b.bottom); ++j) {
                for (auto i = b.left; i < std::min(width,b.right); ++i) {
                    auto& dst = pixels[size_t(j)*width+i];
                    dst = shade(a,i+.5f-x,j+.5f-y,dst,textures);
                }
            }
        }
    });
    return pixels;
}

std::string_view wgsl_batch_shader_source() {
    return R"shader(// Bind a nearest clamp-to-edge sampler. Blend One, OneMinusSrcAlpha.
struct Instance {
    rect: vec4f, radii: vec4f, uv: vec4f, state: vec4u, params: vec4f,
}
@group(0) @binding(0) var<storage, read> items: array<Instance>;
@group(0) @binding(1) var<uniform> viewport: vec2f;
@group(0) @binding(2) var atlas: texture_2d<f32>;
@group(0) @binding(3) var nearestSampler: sampler;

struct Vertex {
    @builtin(position) pos: vec4f,
    @location(0) @interpolate(flat) id: u32,
}
@vertex fn batch_vertex(@builtin(vertex_index) vid: u32,
                        @builtin(instance_index) iid: u32) -> Vertex {
    let corners = array<vec2f,6>(vec2f(0,0),vec2f(1,0),vec2f(0,1),
                                vec2f(0,1),vec2f(1,0),vec2f(1,1));
    let a = items[iid];
    let pad = select(0.0, max(0.0,a.params.y), a.state.x == 2u);
    let p = a.rect.xy - pad + corners[vid] * (a.rect.zw + 2.0*pad);
    return Vertex(vec4f(p/viewport * vec2f(2,-2) + vec2f(-1,1),0,1), iid);
}

fn rgba(c: u32) -> vec4f {
    return unpack4x8unorm(c).wzyx;
}
@fragment fn batch_fragment(in: Vertex) -> @location(0) vec4f {
    let a = items[in.id];
    let k = a.state.x;
    let local = in.pos.xy - a.rect.xy;
    let halfSize = a.rect.zw * 0.5;
    let p = local - halfSize;
    let top = select(a.radii.x,a.radii.y,p.x >= 0.0);
    let bottom = select(a.radii.w,a.radii.z,p.x >= 0.0);
    let r = clamp(select(top,bottom,p.y >= 0.0),0.0,min(halfSize.x,halfSize.y));
    let q = abs(p) - halfSize + r;
    let d = length(max(q,vec2f(0))) + min(0.0,max(q.x,q.y)) - r;
    var coverage = saturate(0.5-d);
    if k == 1u { coverage -= saturate(0.5-d-max(0.0,a.params.x)); }
    if k == 2u && a.params.y > 0.0 { coverage = saturate(0.5-d/(2.0*a.params.y)); }
    let f = local / a.rect.zw;
    var c = rgba(a.state.z);
    if k == 3u { c = mix(c,rgba(a.state.w),f.x); }
    if k == 4u || k == 5u || k == 8u {
        let uv = mix(a.uv.xy,a.uv.zw,f);
        let tex = textureSampleLevel(atlas,nearestSampler,uv,0.0);
        if k == 8u { return tex * vec4f(c.rgb,1) * c.a * coverage; }
        if k == 4u { c.a *= tex.a; } else { c *= tex; }
    }
    return vec4f(c.rgb,1) * c.a * coverage;
}
)shader";
}

std::string_view msl_batch_shader_source() {
    return R"shader(#include <metal_stdlib>
using namespace metal;
// Bind instances to both stages. Blend One, OneMinusSourceAlpha.
struct Instance {
    float4 rect, radii, uv;
    uint4 state;
    float4 params;
};
struct Vertex {
    float4 pos [[position]];
    uint id [[flat]];
};
vertex Vertex batch_vertex(uint vid [[vertex_id]], uint iid [[instance_id]],
                           device const Instance* items [[buffer(0)]],
                           constant float2& viewport [[buffer(1)]]) {
    constexpr float2 corners[] = {{0,0},{1,0},{0,1},{0,1},{1,0},{1,1}};
    Instance a = items[iid];
    float pad = a.state.x == 2 ? max(0.f,a.params.y) : 0.f;
    float2 p = a.rect.xy - pad + corners[vid] * (a.rect.zw + 2*pad);
    return {float4(p/viewport * float2(2,-2) + float2(-1,1),0,1), iid};
}
float4 rgba(uint c) {
    return float4((uint4(c) >> uint4(24,16,8,0)) & 255u) / 255.f;
}
fragment float4 batch_fragment(Vertex in [[stage_in]],
                               device const Instance* items [[buffer(0)]],
                               texture2d<float> atlas [[texture(0)]]) {
    Instance a = items[in.id];
    uint k = a.state.x;
    float2 local = in.pos.xy - a.rect.xy;
    float2 halfSize = a.rect.zw * .5f;
    float2 p = local - halfSize;
    float top = p.x < 0 ? a.radii.x : a.radii.y;
    float bottom = p.x < 0 ? a.radii.w : a.radii.z;
    float r = clamp(p.y < 0 ? top : bottom,0.f,min(halfSize.x,halfSize.y));
    float2 q = abs(p) - halfSize + r;
    float d = length(max(q,0.f)) + min(0.f,max(q.x,q.y)) - r;
    float coverage = saturate(.5f-d);
    if (k == 1) coverage -= saturate(.5f-d-max(0.f,a.params.x));
    if (k == 2 && a.params.y > 0) coverage = saturate(.5f-d/(2*a.params.y));
    float2 f = local / a.rect.zw;
    float4 c = rgba(a.state.z);
    if (k == 3) c = mix(c,rgba(a.state.w),f.x);
    if (k == 4 || k == 5 || k == 8) {
        constexpr sampler nearestSampler(coord::normalized,address::clamp_to_edge,filter::nearest);
        float4 tex = atlas.sample(nearestSampler,mix(a.uv.xy,a.uv.zw,f),level(0.f));
        if (k == 8) return tex * float4(c.rgb,1) * c.a * coverage;
        if (k == 4) c.a *= tex.a; else c *= tex;
    }
    return float4(c.rgb,1) * c.a * coverage;
}
)shader";
}
} // namespace kova::ui
