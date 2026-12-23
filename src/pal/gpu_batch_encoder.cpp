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
} // namespace kova::ui
