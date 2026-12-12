#include "kova/pal/kova_render_pal.h"
#if defined(_WIN32)
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace {
inline bool rd_u32(const uint8_t*& p, const uint8_t* end, uint32_t& out) {
    if (static_cast<size_t>(end - p) < 4) return false;
    std::memcpy(&out, p, 4); p += 4; return true;
}
} // namespace

extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || width == 0 || height == 0 || stride < width * 4u || (!tape_bytes && tape_len > 0)) return false;
    if (clear_clips) {
        if (clip_rects && clip_count > 0) {
            for (size_t i = 0; i < clip_count; ++i) {
                int x0 = std::max(0, int(std::floor(clip_rects[i].x))), y0 = std::max(0, int(std::floor(clip_rects[i].y)));
                int x1 = std::min(int(width), int(std::ceil(clip_rects[i].x + clip_rects[i].w)));
                int y1 = std::min(int(height), int(std::ceil(clip_rects[i].y + clip_rects[i].h)));
                for (int y = y0; y < y1; ++y) if (x1 > x0) std::memset(rgba + size_t(y) * stride + size_t(x0) * 4u, 0, size_t(x1 - x0) * 4u);
            }
        } else for (uint32_t y = 0; y < height; ++y) std::memset(rgba + size_t(y) * stride, 0, size_t(width) * 4u);
    }
    double tx = 0, ty = 0, rx = 0, ry = 0, rw = 0, rh = 0, cr = 0, cg = 0, cb = 0, ca = 1;
    const uint8_t* p = tape_bytes; const uint8_t* end = tape_bytes + tape_len;
    while (p < end) {
        uint32_t hdr = 0; if (!rd_u32(p, end, hdr)) return false;
        const uint8_t op = hdr & 0xffu, argc = (hdr >> 8) & 0xffu, amask = (hdr >> 16) & 0xffu;
        if (argc > 7 || size_t(end - p) < size_t(argc) * 4u) return false;
        double v[7]{};
        for (uint8_t i = 0; i < argc; ++i) {
            uint32_t w = 0; rd_u32(p, end, w);
            if (amask & (1u << i)) { if (w == 0 || w > slot_count) return false; v[i] = anim_slots[w - 1]; }
            else v[i] = std::bit_cast<float>(w);
        }
        if (op == 7 || op == 8) { rx = v[0] + tx; ry = v[1] + ty; rw = v[2]; rh = v[3]; }
        else if (op == 12) { tx += v[0]; ty += v[1]; }
        else if (op == 16) { cr = v[0]; cg = v[1]; cb = v[2]; ca = v[3]; }
        else if (op == 24 && rw > 0 && rh > 0) {
            int x0 = std::max(0, int(std::floor(rx))), y0 = std::max(0, int(std::floor(ry)));
            int x1 = std::min(int(width), int(std::ceil(rx + rw))), y1 = std::min(int(height), int(std::ceil(ry + rh)));
            uint8_t r8 = uint8_t(std::clamp(cr, 0., 1.) * 255 + .5), g8 = uint8_t(std::clamp(cg, 0., 1.) * 255 + .5);
            uint8_t b8 = uint8_t(std::clamp(cb, 0., 1.) * 255 + .5), a8 = uint8_t(std::clamp(ca, 0., 1.) * 255 + .5);
            for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
                uint8_t* d = rgba + size_t(y) * stride + size_t(x) * 4u; d[0] = r8; d[1] = g8; d[2] = b8; d[3] = a8;
            }
        } else if (op == 26) {
            uint32_t tl = 0, fl = 0; if (!rd_u32(p, end, tl) || !rd_u32(p, end, fl) || size_t(end - p) < size_t(tl) + fl) return false;
            p += size_t(tl) + fl;
        } else if (op == 27) {
            uint32_t bl = 0; if (!rd_u32(p, end, bl) || size_t(end - p) < bl) return false;
            p += bl;
        } else if (op == 28) {
            uint32_t bw = 0, bh = 0; if (!rd_u32(p, end, bw) || !rd_u32(p, end, bh) || size_t(end - p) < size_t(bw) * bh * 4u) return false;
            p += size_t(bw) * bh * 4u;
        }
    }
    return true;
}
#endif
