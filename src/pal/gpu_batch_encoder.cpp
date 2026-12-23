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
} // namespace kova::ui
