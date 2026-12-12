#pragma once
#include "kova/pal/kova_render_pal.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
namespace kova::pal::tape {
struct Reader {
    const uint8_t* p;
    size_t left;
    const uint8_t* take(size_t n) {
        if (n > left) return nullptr;
        const auto start = p;
        p += n; left -= n;
        return start;
    }
    bool word(uint32_t& v) {
        const auto bytes = take(4);
        if (!bytes) return false;
        std::memcpy(&v, bytes, 4);
        return true;
    }
    bool command(unsigned& op, unsigned& flags, float (&v)[7], const float* slots, size_t count) {
        uint32_t hdr;
        if (!word(hdr)) return false;
        op = hdr & 255;
        flags = hdr >> 24;
        const unsigned argc = (hdr >> 8) & 255, mask = (hdr >> 16) & 255;
        constexpr uint8_t arity[]{0,2,2,4,6,5,7,4,5,0,0,0,2,1,2,6,4,4,1,5,7,5,7,1,1,0,3,6,4,4,0};
        if (op >= sizeof(arity) || argc != arity[op] || (mask >> argc)) return false;
        for (unsigned i = 0; i < argc; ++i) {
            uint32_t w;
            if (!word(w)) return false;
            if (mask & (1u << i)) {
                if (!slots || !w || w > count) return false;
                v[i] = slots[w-1];
            } else v[i] = std::bit_cast<float>(w);
            if (!std::isfinite(v[i])) return false;
        }
        return true;
    }
};
// Convert straight RGBA to premultiplied BGRA and back.
inline uint32_t premul(const uint8_t* p) {
    const uint32_t a = p[3];
    auto c = [a](unsigned v) { return (v * a + 127) / 255; };
    return (a << 24) | (c(p[0]) << 16) | (c(p[1]) << 8) | c(p[2]);
}
inline void write_damage(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
                         const uint32_t* pixels, const kova_ui_rect_c_t* clips, size_t count) {
    auto limit = [](double f, uint32_t n) { return uint32_t(std::clamp(f, 0., double(n))); };
    for (size_t i = 0; i < std::max<size_t>(1, count); ++i) {
        auto c = count ? clips[i] : kova_ui_rect_c_t{0,0,float(width),float(height)};
        if (!(c.w > 0 && c.h > 0) || !std::isfinite(c.x+c.w) || !std::isfinite(c.y+c.h)) continue;
        auto x1 = limit(std::ceil(c.x+c.w),width), y1 = limit(std::ceil(c.y+c.h),height);
        for (auto y = limit(c.y,height); y < y1; ++y) {
            for (auto x = limit(c.x,width); x < x1; ++x) {
                uint32_t p = pixels[size_t(y)*width+x], a = p >> 24;
                auto dst = rgba + size_t(y)*stride + x*4;
                for (int k=0; k<3; ++k) {
                    auto channel = (p >> (16-k*8)) & 255;
                    dst[k] = a ? uint8_t(std::min(255u, (channel*255+a/2)/a)) : 0;
                }
                dst[3] = uint8_t(a);
            }
        }
    }
}
} // namespace kova::pal::tape
