#include "kova/pal/detail/render_tape.hpp"
#include "kova/ffi/kova_app_infra_abi.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>
#if !defined(_WIN32)
#include "kova/pal/kova_sys_pal.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#endif
using namespace kova::pal::tape;
#if !defined(_WIN32)
extern "C" void kova_pal_render_tape_set_test_fail_stage(int stage);
#endif

static int test_triangle_with_unrepresentable_coordinates() {
    auto* device = kova_gpu_device_create_for_host(reinterpret_cast<kova_ui_host_t*>(1));
    if (!device) return 1;
    kova_gpu_texture_handle_c_t texture{};
    const bool created = kova_gpu_texture_create(device, 8, 8, &texture);
    const kova_ui_rgba_c_t color{255, 0, 0, 255};
    const bool rendered = created && kova_gpu_render_triangle(
        device, texture, {1e30f, 0.0f, color}, {1e30f, 1.0f, color}, {0.0f, 0.0f, color});
    if (created) kova_gpu_texture_release(device, texture);
    kova_gpu_device_destroy(device);
    return !created || !rendered ? 2 : 0;
}

static int test_triangle_outside_texture_bounds() {
    auto* device = kova_gpu_device_create_for_host(reinterpret_cast<kova_ui_host_t*>(1));
    if (!device) return 1;
    kova_gpu_texture_handle_c_t texture{};
    const bool created = kova_gpu_texture_create(device, 8, 8, &texture);
    const kova_ui_rgba_c_t color{255, 0, 0, 255};
    const auto untouched = [&] {
        std::array<uint8_t, 8 * 8 * 4> pixels{};
        return kova_gpu_texture_readback_rgba(device, texture, pixels.data(), pixels.size()) &&
            std::all_of(pixels.begin(), pixels.end(), [](uint8_t byte) { return byte == 0; });
    };
    const auto render_outside = [&](kova_gpu_vertex2d_c_t v0, kova_gpu_vertex2d_c_t v1,
                                    kova_gpu_vertex2d_c_t v2) {
        if (!kova_gpu_clear_texture(device, texture, {0, 0, 0, 0}) ||
            !kova_gpu_render_triangle(device, texture, v0, v1, v2)) return false;
        return untouched();
    };
    const bool right = created && render_outside(
        {1e30f, 1.0f, color}, {2e30f, 1.0f, color}, {1e30f, 6.0f, color});
    const bool left = right && render_outside(
        {-1e30f, 1.0f, color}, {-2e30f, 1.0f, color}, {-1e30f, 6.0f, color});
    const bool below = left && render_outside(
        {1.0f, -1e30f, color}, {6.0f, -1e30f, color}, {1.0f, -2e30f, color});
    const bool above = below && render_outside(
        {1.0f, 1e30f, color}, {6.0f, 1e30f, color}, {1.0f, 2e30f, color});
    if (created) kova_gpu_texture_release(device, texture);
    kova_gpu_device_destroy(device);
    return above ? 0 : 2;
}

static int test_composite_surface_slots_bounds() {
    auto* device = kova_gpu_device_create_for_host(reinterpret_cast<kova_ui_host_t*>(2));
    if (!device) return 50;
    const kova_ui_rgba_c_t backdrop{11, 22, 33, 255};
    std::array<uint8_t, 64> out{};
    const auto expect_reject = [&](uint32_t w, uint32_t h, size_t buf_len) {
        out.fill(0x5a);
        return !kova_composite_surface_slots_rgba(device, w, h, backdrop, out.data(), buf_len) &&
               std::all_of(out.begin(), out.end(), [](uint8_t b) { return b == 0x5a; });
    };
    bool ok = expect_reject(0x80000000u, 0x80000000u, out.size()) &&
              expect_reject(0x40000001u, 0x40000001u, out.size()) &&
              expect_reject(0xffffffffu, 0xffffffffu, out.size()) &&
              expect_reject(0x80000000u, 1u, std::numeric_limits<size_t>::max()) &&
              expect_reject(1u, 0x80000001u, std::numeric_limits<size_t>::max()) &&
              expect_reject(4u, 4u, 63u) &&
              kova_composite_surface_slots_png(device, 0x80000000u, 0x80000000u, backdrop, out.data(), out.size()) == 0 &&
              kova_composite_surface_slots_png(device, 0x80000000u, 1u, backdrop, out.data(), out.size()) == 0 &&
              kova_composite_surface_slots_png(device, 0x40000001u, 0x40000001u, backdrop, out.data(), out.size()) == 0 &&
              kova_composite_surface_slots_png(device, 0x7fffffffu, 0x7fffffffu, backdrop, out.data(), out.size()) == 0 &&
              kova_composite_surface_slots_png(device, 0x20000000u, 1u, backdrop, out.data(), out.size()) == 0;
    out.fill(0);
    std::array<uint8_t, 65> unaligned{};
    ok = ok && kova_composite_surface_slots_rgba(device, 4u, 4u, backdrop, out.data(), out.size()) &&
         out[0] == 11 && out[1] == 22 && out[2] == 33 && out[3] == 255 &&
         kova_composite_surface_slots_rgba(device, 4u, 4u, backdrop, unaligned.data() + 1, 64u) &&
         unaligned[1] == 11 && unaligned[2] == 22 && unaligned[3] == 33 && unaligned[4] == 255 &&
         unaligned[61] == 11 && unaligned[62] == 22 && unaligned[63] == 33 && unaligned[64] == 255;
    kova_gpu_device_destroy(device);
    return ok ? 0 : 51;
}

static int test_ring_submit_clip_validation_and_parity() {
    auto* device = kova_gpu_device_create_for_host(reinterpret_cast<kova_ui_host_t*>(3));
    if (!device) return 52;
    auto* font = kova_pal_mono_font_create("monospace", 12.0f, 1.0f);
    if (!font) { kova_gpu_device_destroy(device); return 53; }
    kova_gpu_texture_handle_c_t linear_tex{}, ring_tex{};
    const uint32_t kW = 32, kH = 32;
    const bool created = kova_gpu_texture_create(device, kW, kH, &linear_tex) &&
                         kova_gpu_texture_create(device, kW, kH, &ring_tex);
    if (!created) {
        if (linear_tex.width) kova_gpu_texture_release(device, linear_tex);
        if (ring_tex.width) kova_gpu_texture_release(device, ring_tex);
        kova_pal_mono_font_destroy(font);
        kova_gpu_device_destroy(device);
        return 54;
    }
    const kova_ui_rgba_c_t bg{10, 20, 30, 255};
    auto reset_pair = [&]() -> bool {
        if (!kova_gpu_clear_texture(device, linear_tex, bg) || !kova_gpu_clear_texture(device, ring_tex, bg)) return false;
        uint64_t dirty_word = 0;
        kova_mono_grid_batch_c_t batch{};
        batch.rows = 8; batch.cols = 4; batch.cell_w_px = 8.0f; batch.cell_h_px = 4.0f;
        batch.dirty_row_bitset = &dirty_word; batch.dirty_bitset_words = 1; batch.full_clear = false;
        kova_mono_grid_scroll_c_t scroll{2, 0, 8, 0};
        return kova_pal_draw_mono_grid_to_texture_scroll(device, ring_tex, font, &batch, &scroll) &&
               kova_pal_texture_is_ring_active(device, ring_tex) &&
               !kova_pal_texture_is_ring_active(device, linear_tex);
    };
    auto read_tex = [&](kova_gpu_texture_handle_c_t tex) {
        std::vector<uint8_t> buf(kW * kH * 4u, 0);
        kova_gpu_texture_readback_rgba(device, tex, buf.data(), buf.size());
        return buf;
    };
    const auto f = [](float v) { return std::bit_cast<uint32_t>(v); };
    uint32_t red_tape[]{28u | (4u << 8), 0u, 0u, f(32.0f), f(32.0f), 1u, 1u, 0xff0000ffu};
    const auto* tape_ptr = reinterpret_cast<const uint8_t*>(red_tape);
    const size_t tape_len = sizeof(red_tape);
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();
    const float flt_max = std::numeric_limits<float>::max();

    int fail = 0;
    // 1. Null clip_rects with clip_count > 0 must fail on both linear and ring without modifying pixels.
    if (!reset_pair()) fail = 55;
    if (!fail) {
        const auto before = read_tex(ring_tex);
        if (kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, nullptr, 1, true) ||
            kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, nullptr, 1, true) ||
            kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, nullptr, 2, false) ||
            read_tex(linear_tex) != before || read_tex(ring_tex) != before) fail = 56;
    }
    // 2. All-invalid clips (NaN, Inf, negative/zero extent, overflowing bounds) must skip cleanly with parity.
    if (!fail && reset_pair()) {
        const auto before = read_tex(linear_tex);
        const kova_ui_rect_c_t bad_clips[]{
            {qnan, 0.f, 4.f, 4.f},
            {0.f, qnan, 4.f, 4.f},
            {0.f, 0.f, pinf, 4.f},
            {0.f, 0.f, 4.f, ninf},
            {ninf, 0.f, 4.f, 4.f},
            {2.f, 2.f, -4.f, 4.f},
            {2.f, 2.f, 4.f, 0.f},
            {flt_max, 0.f, flt_max, 4.f},
        };
        const bool ok_l = kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, bad_clips, 8, true);
        const bool ok_r = kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, bad_clips, 8, true);
        if (ok_l != ok_r || !ok_r || read_tex(linear_tex) != before || read_tex(ring_tex) != before) fail = 57;
    } else if (!fail) fail = 57;
    // 3. Mixed invalid + clamped out-of-bounds + seam-crossing valid clips must match between ring and non-ring.
    if (!fail && reset_pair()) {
        const kova_ui_rect_c_t mixed_clips[]{
            {qnan, 0.f, 8.f, 8.f},
            {0.f, 0.f, pinf, 8.f},
            {4.f, 20.f, 10.f, 8.f},
            {-100.f, 4.f, 104.f, 6.f},
        };
        const bool ok_l = kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, mixed_clips, 4, false);
        const bool ok_r = kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, mixed_clips, 4, false);
        const auto px_l = read_tex(linear_tex), px_r = read_tex(ring_tex);
        const size_t inside_seam = (24u * kW + 6u) * 4u;
        const size_t inside_left = (6u * kW + 1u) * 4u;
        const size_t outside = (20u * kW + 20u) * 4u;
        if (!ok_l || !ok_r || px_l != px_r ||
            px_r[inside_seam] != 255 || px_r[inside_seam + 1] != 0 ||
            px_r[inside_left] != 255 || px_r[inside_left + 1] != 0 ||
            px_r[outside] != 10 || px_r[outside + 1] != 20 || px_r[outside + 2] != 30) fail = 58;
    } else if (!fail) fail = 58;
    // 4. Huge finite clips covering the texture must clamp safely before int cast and match non-ring.
    const kova_ui_rect_c_t huge_clips[]{
        {-1e15f, -1e15f, 2e15f, 2e15f},
        {-1e20f, -1e20f, 2e20f, 2e20f},
        {-1e38f, -1e38f, 2e38f, 2e38f},
    };
    for (const auto& huge_clip : huge_clips) {
        if (!fail && reset_pair()) {
            const bool ok_l = kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, &huge_clip, 1, true);
            const bool ok_r = kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, &huge_clip, 1, true);
            const auto px_l = read_tex(linear_tex), px_r = read_tex(ring_tex);
            if (!ok_l || !ok_r || px_l != px_r || px_r[0] != 255 || px_r[1] != 0 || px_r[(kW * kH - 1u) * 4u] != 255) fail = 59;
        } else if (!fail) fail = 59;
    }
    // 5. Subpixel clip with both clear_clips=true and clear_clips=false must preserve partial-coverage parity.
    const kova_ui_rect_c_t sub_clip{4.5f, 20.5f, 10.25f, 7.25f};
    for (const bool clr : {true, false}) {
        if (!fail && reset_pair()) {
            const bool ok_l = kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, &sub_clip, 1, clr);
            const bool ok_r = kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, &sub_clip, 1, clr);
            const auto px_l = read_tex(linear_tex), px_r = read_tex(ring_tex);
            const size_t inside = (24u * kW + 8u) * 4u, outside = (10u * kW + 10u) * 4u;
            if (!ok_l || !ok_r || px_l != px_r || px_r[inside] != 255 || px_r[inside + 1] != 0 ||
                px_r[outside] != 10 || px_r[outside + 1] != 20 || px_r[outside + 2] != 30) fail = 61;
        } else if (!fail) fail = 61;
    }
    // 6. Full-frame submit (both nullptr and non-null clip ptr with clip_count == 0) must match between ring and non-ring.
    for (const kova_ui_rect_c_t* ptr : {static_cast<const kova_ui_rect_c_t*>(nullptr), &sub_clip}) {
        for (const bool clr : {false, true}) {
            if (!fail && reset_pair()) {
                const bool ok_l = kova_pal_render_tape_submit_to_texture(device, linear_tex, tape_ptr, tape_len, nullptr, 0, ptr, 0, clr);
                const bool ok_r = kova_pal_render_tape_submit_to_texture(device, ring_tex, tape_ptr, tape_len, nullptr, 0, ptr, 0, clr);
                const auto px_l = read_tex(linear_tex), px_r = read_tex(ring_tex);
                if (!ok_l || !ok_r || px_l != px_r || px_r[0] != 255 || px_r[(kW * kH - 1u) * 4u] != 255) fail = 60;
            } else if (!fail) fail = 60;
        }
    }

    kova_gpu_texture_release(device, linear_tex);
    kova_gpu_texture_release(device, ring_tex);
    kova_pal_mono_font_destroy(font);
    kova_gpu_device_destroy(device);
    return fail;
}

int main() {
    if (const int result = test_triangle_with_unrepresentable_coordinates()) return result;
    if (const int result = test_triangle_outside_texture_bounds()) return result;
    if (const int result = test_composite_surface_slots_bounds()) return result;
    if (const int result = test_ring_submit_clip_validation_and_parity()) return result;
    const auto f = [](float v) { return std::bit_cast<uint32_t>(v); };
    uint32_t bitmap[]{28 | 4 << 8,0,0,f(8),f(8),1,1,0xff0000ff};
    Reader reader{reinterpret_cast<const uint8_t*>(bitmap),sizeof(bitmap)};
    float args[7]{}; unsigned op, flags;
    if (!reader.command(op,flags,args,nullptr,0) || op != 28 || args[2] != 8 || reader.left != 12) return 1;
    Reader short_read{reinterpret_cast<const uint8_t*>(bitmap),19};
    if (short_read.command(op,flags,args,nullptr,0)) return 2;
    uint8_t red[]{255,0,0,128}, out[12]{};
    uint32_t pixels[]{0xffffffff,premul(red)};
    kova_ui_rect_c_t clip{1,0,1,1};
    write_damage(out,2,1,12,pixels,&clip,1);
    if (out[3] || std::memcmp(red,out+4,4) || out[8]) return 3;
    std::array<uint8_t,64*32*4> image{};
    auto draw = [&](const void* data, size_t len, bool clipped = false, bool clear = true) {
        if (clear) image.fill(0);
        return kova_pal_render_tape_replay_rgba(image.data(),64,32,256,static_cast<const uint8_t*>(data),len,
            nullptr,0,clipped ? &clip : nullptr,clipped ? 1 : 0,clear);
    };
    auto reject_untouched = [&](const void* data, size_t len, const float* slots = nullptr, size_t slot_count = 0) {
        image.fill(0x5a);
        return !kova_pal_render_tape_replay_rgba(image.data(),64,32,256,static_cast<const uint8_t*>(data),len,
                   slots,slot_count,nullptr,0,false) &&
               std::all_of(image.begin(),image.end(),[](uint8_t b){ return b == 0x5a; });
    };
#ifdef __APPLE__
    // At 2x, the logical clip [4,8) must cover physical columns [8,16).
    uint32_t scaled[]{14 | 2 << 8, f(2), f(2), 0, 7 | 4 << 8, f(4), 0, f(4), f(8), 23,
                      0, 7 | 4 << 8, 0, 0, f(16), f(8), 24};
    if (!draw(scaled, sizeof(scaled)) || image[7*4+3] || image[8*4+3] != 255 ||
        image[15*4+3] != 255 || image[16*4+3]) return 81;
    // Blur a white edge over black. Only the rounded material may change.
    uint32_t blur[]{7 | 4 << 8, 0, 0, f(64), f(32), 24, 0,
                    16 | 4 << 8, f(1), f(1), f(1), f(1), 7 | 4 << 8, 0, 0, f(32), f(32), 24,
                    32 | 6 << 8, f(24), f(4), f(16), f(20), f(8), f(4), 0x0000ff40};
    if (!draw(blur, sizeof(blur))) return 82;
    const auto* edge = image.data() + (12*64+32)*4;
    if (!edge[0] || edge[0] >= 128 || edge[2] <= edge[0] || edge[3] != 255 ||
        image[(4*64+24)*4] != 255 || image[(28*64+32)*4]) return 83;
    const auto full = image;
    image.fill(0x5a);
    kova_ui_rect_c_t damage{32, 12, 1, 1};
    if (!kova_pal_render_tape_replay_rgba(image.data(), 64, 32, 256,
            reinterpret_cast<const uint8_t*>(blur), sizeof(blur), nullptr, 0, &damage, 1, true) ||
        std::memcmp(edge, full.data() + (12*64+32)*4, 4) || edge[-1] != 0x5a || edge[4] != 0x5a) return 86;
    if (!reject_untouched(blur, sizeof(blur)-1)) return 84;
    blur[std::size(blur)-2] = f(251);
    if (!reject_untouched(blur, sizeof(blur))) return 85;
#endif
    if (!draw(bitmap,sizeof(bitmap),true) || image[3] || image[4]!=255 || image[7]!=255 || image[11]) return 4;
    if (!reject_untouched(bitmap,sizeof(bitmap)-1)) return 5;
    uint32_t semi[]{28 | 4 << 8,0,0,f(2),f(2),1,1,0x800080ff};
    if (!draw(semi,sizeof(semi)) || image[3] < 126 || image[3] > 130 || image[0] < 240 || image[1] < 120 || image[2] > 8) return 11;
    uint32_t bad_dims[][7]{
        {28 | 4 << 8,0,0,f(8),f(8),0x80000000u,0x80000000u},
        {28 | 4 << 8,0,0,f(8),f(8),0x40000001u,1u},
        {28 | 4 << 8,0,0,f(8),f(8),0x40000001u,1u},
        {28 | 4 << 8,0,0,f(8),f(8),0u,1u},
    };
    for (const auto& bad : bad_dims) if (!reject_untouched(bad,sizeof(bad))) return 12;
    image.fill(0x5a);
    if (kova_pal_render_tape_replay_rgba(image.data(),0x80000001u,1,4,reinterpret_cast<const uint8_t*>(bitmap),sizeof(bitmap),nullptr,0,nullptr,0,false) ||
        !std::all_of(image.begin(),image.end(),[](uint8_t b){ return b == 0x5a; })) return 13;
#if !defined(_WIN32) && !defined(__APPLE__)
    std::vector<uint8_t> oversize(7 * 4u + 40000u * 4u, 0xff);
    uint32_t ov_hdr[]{28 | 4 << 8,0,0,f(8),f(8),40000u,1u};
    std::memcpy(oversize.data(),ov_hdr,sizeof(ov_hdr));
    if (!reject_untouched(oversize.data(),oversize.size())) return 14;
#endif
#if !defined(_WIN32)
    auto has_visible = [&] {
        for (size_t i = 3; i < image.size(); i += 4) if (image[i]) return true;
        return false;
    };
    auto append_u32 = [](std::vector<uint8_t>& buf, uint32_t w) {
        const size_t pos = buf.size(); buf.resize(pos + 4); std::memcpy(buf.data() + pos, &w, 4);
    };
    auto append_bytes = [](std::vector<uint8_t>& buf, const void* src, size_t n) {
        const auto* b = static_cast<const uint8_t*>(src); buf.insert(buf.end(), b, b + n);
    };
    auto append_rect_fill = [&](std::vector<uint8_t>& buf) {
        append_u32(buf, 16u | (4u << 8));
        append_u32(buf, f(1.f)); append_u32(buf, f(0.f)); append_u32(buf, f(0.f)); append_u32(buf, f(1.f));
        append_u32(buf, 7u | (4u << 8));
        append_u32(buf, f(0.f)); append_u32(buf, f(0.f)); append_u32(buf, f(8.f)); append_u32(buf, f(8.f));
        append_u32(buf, 24u | (1u << 8)); append_u32(buf, f(0.f));
    };
    auto make_text_tape = [&](const char* txt, size_t tl, const void* fam, size_t flen, float size, bool prefix_draw) {
        std::vector<uint8_t> buf;
        if (prefix_draw) append_rect_fill(buf);
        append_u32(buf, 16u | (4u << 8));
        append_u32(buf, f(1.f)); append_u32(buf, f(1.f)); append_u32(buf, f(1.f)); append_u32(buf, f(1.f));
        append_u32(buf, 26u | (3u << 8));
        append_u32(buf, f(2.f)); append_u32(buf, f(22.f)); append_u32(buf, f(size));
        append_u32(buf, uint32_t(tl)); append_u32(buf, uint32_t(flen));
        if (tl) append_bytes(buf, txt, tl);
        if (flen) append_bytes(buf, fam, flen);
        return buf;
    };

    // Null anim_slots with non-zero slot_count must be rejected without touching rgba.
    if (!reject_untouched(bitmap, sizeof(bitmap), nullptr, 1)) return 15;
    if (!reject_untouched(nullptr, 0, nullptr, 2)) return 16;

    // Animated command with null/out-of-range/non-finite slot after an earlier draw must leave rgba untouched.
    auto make_anim_tape = [&](uint32_t slot_idx) {
        std::vector<uint8_t> buf;
        append_rect_fill(buf);
        append_u32(buf, 16u | (4u << 8) | (1u << 16));
        append_u32(buf, slot_idx); append_u32(buf, f(0.f)); append_u32(buf, f(0.f)); append_u32(buf, f(1.f));
        append_u32(buf, 7u | (4u << 8));
        append_u32(buf, f(0.f)); append_u32(buf, f(0.f)); append_u32(buf, f(4.f)); append_u32(buf, f(4.f));
        append_u32(buf, 24u | (1u << 8)); append_u32(buf, f(0.f));
        return buf;
    };
    const auto anim_slot1 = make_anim_tape(1);
    const auto anim_slot0 = make_anim_tape(0);
    const auto anim_slot2 = make_anim_tape(2);
    const float good_slot[1]{0.5f};
    const float nan_slot[1]{std::numeric_limits<float>::quiet_NaN()};
    if (!reject_untouched(anim_slot1.data(), anim_slot1.size(), nullptr, 0)) return 17;
    if (!reject_untouched(anim_slot1.data(), anim_slot1.size(), nullptr, 1)) return 18;
    if (!reject_untouched(anim_slot0.data(), anim_slot0.size(), good_slot, 1)) return 19;
    if (!reject_untouched(anim_slot2.data(), anim_slot2.size(), good_slot, 1)) return 20;
    if (!reject_untouched(anim_slot1.data(), anim_slot1.size(), nan_slot, 1)) return 21;
    image.fill(0);
    if (!kova_pal_render_tape_replay_rgba(image.data(), 64, 32, 256, anim_slot1.data(), anim_slot1.size(), good_slot, 1, nullptr, 0, true) ||
        image[0] < 120 || image[0] > 135 || image[3] != 255) return 22;

    // Invalid UTF-8 or embedded-NUL font family name must use explicit fallback and match visible default font pixels.
    const uint8_t bad_utf8_fam[]{0xff, 0xfe, 0x80};
    const char nul_fam[]{'A', '\0', 'B'};
    const auto fallback_text = make_text_tape("A", 1, nullptr, 0, 16.f, false);
    const auto bad_utf8_text = make_text_tape("A", 1, bad_utf8_fam, sizeof(bad_utf8_fam), 16.f, false);
    const auto nul_fam_text = make_text_tape("A", 1, nul_fam, sizeof(nul_fam), 16.f, false);
    if (!draw(fallback_text.data(), fallback_text.size()) || !has_visible()) return 23;
    const auto expected_fallback = image;
    if (!draw(bad_utf8_text.data(), bad_utf8_text.size()) || image != expected_fallback) return 24;
    if (!draw(nul_fam_text.data(), nul_fam_text.size()) || image != expected_fallback) return 31;

    // Non-finite or overflowing font size must fail without modifying rgba.
    const auto inf_font_text = make_text_tape("A", 1, nullptr, 0, std::numeric_limits<float>::infinity(), true);
    if (!reject_untouched(inf_font_text.data(), inf_font_text.size())) return 25;
    const auto flt_max_text = make_text_tape("A", 1, nullptr, 0, std::numeric_limits<float>::max(), true);
    if (!reject_untouched(flt_max_text.data(), flt_max_text.size())) return 32;

    // Invalid UTF-8 text payload must fail and preserve rgba (even when font size <= 0).
    const uint8_t bad_utf8_txt[]{0xff, 0xfe};
    const auto bad_txt_tape = make_text_tape(reinterpret_cast<const char*>(bad_utf8_txt), sizeof(bad_utf8_txt), nullptr, 0, 16.f, true);
    if (!reject_untouched(bad_txt_tape.data(), bad_txt_tape.size())) return 33;
    const auto bad_txt_zero = make_text_tape(reinterpret_cast<const char*>(bad_utf8_txt), sizeof(bad_utf8_txt), nullptr, 0, 0.f, true);
    if (!reject_untouched(bad_txt_zero.data(), bad_txt_zero.size())) return 34;

    // Non-finite literal args on non-text commands must fail without modifying rgba.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 7u | (4u << 8)); append_u32(t, f(qnan)); append_u32(t, f(0.f)); append_u32(t, f(4.f)); append_u32(t, f(4.f));
        if (!reject_untouched(t.data(), t.size())) return 35;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 8u | (5u << 8)); append_u32(t, f(0.f)); append_u32(t, f(0.f)); append_u32(t, f(8.f)); append_u32(t, f(8.f)); append_u32(t, f(qnan));
        if (!reject_untouched(t.data(), t.size())) return 36;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 16u | (4u << 8)); append_u32(t, f(qnan)); append_u32(t, f(0.f)); append_u32(t, f(0.f)); append_u32(t, f(1.f));
        if (!reject_untouched(t.data(), t.size())) return 37;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 13u | (1u << 8)); append_u32(t, f(pinf));
        if (!reject_untouched(t.data(), t.size())) return 38;
    }

    // Malformed command headers (bad arity, extra anim mask bit, unresolved color token, unknown op) must fail.
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 7u | (0u << 8)); // OP_RECT with argc=0
        if (!reject_untouched(t.data(), t.size())) return 39;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 7u | (4u << 8) | (16u << 16)); // amask bit outside argc
        append_u32(t, f(0.f)); append_u32(t, f(0.f)); append_u32(t, f(4.f)); append_u32(t, f(4.f));
        if (!reject_untouched(t.data(), t.size())) return 40;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 16u | (4u << 8) | (0x10u << 24)); // unresolved TAPE_FLAG_COLOR_TOKEN
        append_u32(t, f(1.f)); append_u32(t, f(0.f)); append_u32(t, f(0.f)); append_u32(t, f(1.f));
        if (!reject_untouched(t.data(), t.size())) return 41;
    }
    {
        std::vector<uint8_t> t; append_rect_fill(t);
        append_u32(t, 31u); // unknown opcode
        if (!reject_untouched(t.data(), t.size())) return 42;
    }

    // OP_DRAW_PARAGRAPH_SPAN (case 27) invalid verb or non-finite point must fail (even under singular CTM).
    auto make_span_tape = [&](const std::vector<uint8_t>& outline, bool singular_ctm) {
        std::vector<uint8_t> t;
        append_rect_fill(t);
        if (singular_ctm) {
            append_u32(t, 14u | (2u << 8)); append_u32(t, f(0.f)); append_u32(t, f(0.f));
        }
        append_u32(t, 27u | (6u << 8));
        append_u32(t, f(0.f)); append_u32(t, f(0.f));
        append_u32(t, f(1.f)); append_u32(t, f(1.f)); append_u32(t, f(1.f)); append_u32(t, f(1.f));
        append_u32(t, uint32_t(outline.size()));
        append_bytes(t, outline.data(), outline.size());
        return t;
    };
    {
        const auto bad_verb = make_span_tape({4u}, false);
        if (!reject_untouched(bad_verb.data(), bad_verb.size())) return 43;
        const auto bad_verb_singular = make_span_tape({4u}, true);
        if (!reject_untouched(bad_verb_singular.data(), bad_verb_singular.size())) return 44;
        std::vector<uint8_t> nan_outline{0u};
        append_u32(nan_outline, f(qnan)); append_u32(nan_outline, f(1.f));
        const auto nan_span = make_span_tape(nan_outline, false);
        if (!reject_untouched(nan_span.data(), nan_span.size())) return 45;
    }

    // Negative-dimension rounded rect must standardize safely without crashing.
    {
        std::vector<uint8_t> t;
        append_u32(t, 16u | (4u << 8));
        append_u32(t, f(0.f)); append_u32(t, f(1.f)); append_u32(t, f(0.f)); append_u32(t, f(1.f));
        append_u32(t, 8u | (5u << 8));
        append_u32(t, f(12.f)); append_u32(t, f(12.f)); append_u32(t, f(-8.f)); append_u32(t, f(-8.f)); append_u32(t, f(2.f));
        append_u32(t, 24u | (1u << 8)); append_u32(t, f(0.f));
        if (!draw(t.data(), t.size()) || !has_visible()) return 46;
    }

    // Huge finite or non-finite clip_rects must not trigger float-cast-overflow UB.
    {
        const kova_ui_rect_c_t extreme_clips[]{
            {-1e20f, -1e20f, 2e20f, 2e20f},
            {qnan, 0.f, 4.f, 4.f},
            {0.f, 0.f, pinf, 4.f},
            {0.f, 0.f, 4.f, 4.f},
        };
        image.fill(0);
        if (!kova_pal_render_tape_replay_rgba(image.data(), 64, 32, 256,
                reinterpret_cast<const uint8_t*>(bitmap), sizeof(bitmap),
                nullptr, 0, extreme_clips, 4, true) || !has_visible()) return 47;
    }

    // Font creation failure, resource creation failures, and contained exception must return false and preserve rgba.
    struct FailStageReset { ~FailStageReset() { kova_pal_render_tape_set_test_fail_stage(0); } } reset_guard;
    const auto guarded_text = make_text_tape("A", 1, nullptr, 0, 16.f, true);
    for (int stage = 1; stage <= 4; ++stage) {
        kova_pal_render_tape_set_test_fail_stage(stage);
        if (!reject_untouched(guarded_text.data(), guarded_text.size())) return 25 + stage;
    }
    kova_pal_render_tape_set_test_fail_stage(0);
    if (!draw(fallback_text.data(), fallback_text.size()) || image != expected_fallback) return 30;

    // FINDING-1: Dirty-rect replay with shadow + gradient + op 29/30 transparency mask and fractional clip_rects.
    {
        std::vector<uint8_t> rich;
        append_u32(rich, 22u | (7u << 8)); // shadow
        append_u32(rich, f(0.f)); append_u32(rich, f(0.f)); append_u32(rich, f(0.f)); append_u32(rich, f(0.6f));
        append_u32(rich, f(2.f)); append_u32(rich, f(2.f)); append_u32(rich, f(1.f));
        append_u32(rich, 19u | (5u << 8)); // linear gradient fill
        append_u32(rich, f(0.f)); append_u32(rich, f(8.f)); append_u32(rich, f(4.f)); append_u32(rich, f(48.f)); append_u32(rich, f(28.f));
        append_u32(rich, 21u | (5u << 8)); append_u32(rich, f(0.f)); append_u32(rich, f(1.f)); append_u32(rich, f(0.2f)); append_u32(rich, f(0.1f)); append_u32(rich, f(1.f));
        append_u32(rich, 21u | (5u << 8)); append_u32(rich, f(1.f)); append_u32(rich, f(0.1f)); append_u32(rich, f(0.4f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f));
        append_u32(rich, 29u | (4u << 8)); // transparency layer + mask gradient
        append_u32(rich, f(10.f)); append_u32(rich, f(6.f)); append_u32(rich, f(44.f)); append_u32(rich, f(26.f));
        append_u32(rich, 21u | (5u << 8)); append_u32(rich, f(0.f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f));
        append_u32(rich, 21u | (5u << 8)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f)); append_u32(rich, f(1.f)); append_u32(rich, f(0.3f));
        append_u32(rich, 7u | (4u << 8)); append_u32(rich, f(10.f)); append_u32(rich, f(6.f)); append_u32(rich, f(34.f)); append_u32(rich, f(20.f));
        append_u32(rich, 24u | (1u << 8)); append_u32(rich, f(0.f));
        append_u32(rich, 30u); // end transparency layer
        for (bool clr : {true, false}) {
            std::array<uint8_t, 64 * 32 * 4> full{}, sub{};
            full.fill(0x33); sub.fill(0x33);
            const kova_ui_rect_c_t dirty{16.f, 8.f, 24.f, 16.f};
            if (!kova_pal_render_tape_replay_rgba(full.data(), 64, 32, 256, rich.data(), rich.size(), nullptr, 0, nullptr, 0, clr)) return 48;
            if (!kova_pal_render_tape_replay_rgba(sub.data(), 64, 32, 256, rich.data(), rich.size(), nullptr, 0, &dirty, 1, clr)) return 49;
            for (int y = 0; y < 32; ++y) for (int x = 0; x < 64; ++x) {
                const size_t o = (size_t(y) * 64 + x) * 4u;
                const bool in = (x >= 16 && x < 40 && y >= 8 && y < 24);
                for (int c = 0; c < 4; ++c) {
#if defined(__APPLE__)
                    if (in ? (std::abs(int(sub[o + c]) - int(full[o + c])) > (c == 3 ? 1 : 3)) : (sub[o + c] != uint8_t(0x33))) return 50;
#else
                    if (sub[o + c] != (in ? full[o + c] : uint8_t(0x33))) return 50;
#endif
                }
            }
        }
        // Non-integer float clip_rects with clear_clips=true must preserve fractional edge background pixels.
        std::array<uint8_t, 64 * 32 * 4> full_f{}, sub_f{};
        full_f.fill(0x60); sub_f.fill(0x60);
        const kova_ui_rect_c_t frac{10.5f, 6.25f, 12.5f, 10.5f};
        const kova_ui_rect_c_t full_clip{0.f, 0.f, 64.f, 32.f};
        if (!kova_pal_render_tape_replay_rgba(sub_f.data(), 64, 32, 256, rich.data(), rich.size(), nullptr, 0, &frac, 1, true)) return 51;
        // Edge pixel (10, 6) has partial clip coverage, so it must neither be fully cleared to 0 nor untouched 0x60.
        const size_t edge_off = (size_t(6) * 64 + 10) * 4u;
        if (sub_f[edge_off + 3] == 0) return 52;
        if (!kova_pal_render_tape_replay_rgba(full_f.data(), 64, 32, 256, rich.data(), rich.size(), nullptr, 0, &full_clip, 1, true)) return 53;
        for (int y = 7; y < 16; ++y) for (int x = 11; x < 22; ++x) {
            const size_t o = (size_t(y) * 64 + x) * 4u;
#if defined(__APPLE__)
            for (int c = 0; c < 4; ++c) if (std::abs(int(sub_f[o + c]) - int(full_f[o + c])) > (c == 3 ? 1 : 3)) return 54;
#else
            if (std::memcmp(sub_f.data() + o, full_f.data() + o, 4) != 0) return 54;
#endif
        }
    }
    // ISSUE-3: Offscreen / degenerate clip_rects must still validate non-empty tapes and never modify rgba.
    {
        const kova_ui_rect_c_t offscreen{1000.f, 1000.f, 10.f, 10.f};
        const kova_ui_rect_c_t degenerate{0.f, 0.f, 0.f, 0.f};
        auto check_empty_clip = [&](const void* data, size_t len, const float* slots, size_t sc,
                                    const kova_ui_rect_c_t& cr, bool clr, bool expect_ok) {
            image.fill(0x5a);
            const bool ok = kova_pal_render_tape_replay_rgba(image.data(), 64, 32, 256,
                static_cast<const uint8_t*>(data), len, slots, sc, &cr, 1, clr);
            return ok == expect_ok && std::all_of(image.begin(), image.end(), [](uint8_t b) { return b == 0x5a; });
        };
        if (!check_empty_clip(nullptr, 0, nullptr, 0, offscreen, true, true)) return 60;
        if (!check_empty_clip(nullptr, 0, nullptr, 0, degenerate, false, true)) return 61;
        if (!check_empty_clip(bitmap, sizeof(bitmap), nullptr, 0, offscreen, true, true)) return 62;
        if (!check_empty_clip(bitmap, sizeof(bitmap), nullptr, 0, offscreen, false, true)) return 63;
        std::vector<uint8_t> bad_op; append_u32(bad_op, 31u);
        std::vector<uint8_t> unclosed_mask;
        append_u32(unclosed_mask, 29u | (4u << 8));
        append_u32(unclosed_mask, f(0.f)); append_u32(unclosed_mask, f(0.f)); append_u32(unclosed_mask, f(8.f)); append_u32(unclosed_mask, f(8.f));
        for (const auto& cr : {offscreen, degenerate}) {
            if (!check_empty_clip(bad_op.data(), bad_op.size(), nullptr, 0, cr, true, false)) return 64;
            if (!check_empty_clip(bitmap, sizeof(bitmap) - 1, nullptr, 0, cr, false, false)) return 65;
            if (!check_empty_clip(anim_slot2.data(), anim_slot2.size(), good_slot, 1, cr, true, false)) return 66;
            if (!check_empty_clip(bad_txt_tape.data(), bad_txt_tape.size(), nullptr, 0, cr, false, false)) return 67;
            if (!check_empty_clip(unclosed_mask.data(), unclosed_mask.size(), nullptr, 0, cr, true, false)) return 68;
        }
    }
    // FINDING-4: Glyph Atlas transparent cache hit consistency.
    {
        auto* atlas = kova_glyph_atlas_create(256, 256);
        if (!atlas) return 55;
        kova_shaped_glyph_c_t g1[16]{}, g2[16]{};
        const char* txt = "KovaAtlasHit";
        const size_t n1 = kova_glyph_atlas_shape_run(atlas, "sans-serif", 14.f, 1.f, txt, std::strlen(txt), g1, 16);
        kova_glyph_atlas_stats_c_t st1{}, st2{};
        kova_glyph_atlas_get_stats(atlas, &st1);
        const size_t n2 = kova_glyph_atlas_shape_run(atlas, "sans-serif", 14.f, 1.f, txt, std::strlen(txt), g2, 16);
        kova_glyph_atlas_get_stats(atlas, &st2);
        kova_shaped_glyph_c_t fb1[32]{}, fb2[32]{};
        const char* fb_txt = "Atlas\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80";
        const size_t fn1 = kova_glyph_atlas_shape_run(atlas, "sans-serif", 14.f, 1.f, fb_txt, std::strlen(fb_txt), fb1, 32);
        kova_glyph_atlas_stats_c_t st3{}, st4{};
        kova_glyph_atlas_get_stats(atlas, &st3);
        const size_t fn2 = kova_glyph_atlas_shape_run(atlas, "sans-serif", 14.f, 1.f, fb_txt, std::strlen(fb_txt), fb2, 32);
        kova_glyph_atlas_get_stats(atlas, &st4);
        kova_glyph_atlas_destroy(atlas);
        if (n1 == 0 || n1 != n2 || st2.cache_hits <= st1.cache_hits || std::memcmp(g1, g2, n1 * sizeof(g1[0])) != 0) return 56;
        if (fn1 == 0 || fn1 != fn2 || st4.cache_hits <= st3.cache_hits || std::memcmp(fb1, fb2, fn1 * sizeof(fb1[0])) != 0) return 69;
    }
    // FINDING-5 (POSIX): Multi-thread atomic write race & long CRLF env_lines_utf8 in proc_exec_capture.
    {
        const std::string dir = "/tmp/kova_pal_atomic_test_" + std::to_string(long(getpid()));
        const std::string target = dir + "/shared.txt";
        kova_pal_fs_remove_all(dir.c_str());
        std::atomic<bool> all_ok{true};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) threads.emplace_back([&, t] {
            std::string payload(64, char('A' + t));
            for (int i = 0; i < 100; ++i)
                if (!kova_pal_fs_write_atomic(target.c_str(), reinterpret_cast<const uint8_t*>(payload.data()), payload.size())) all_ok.store(false);
        });
        for (auto& th : threads) th.join();
        size_t flen = 0; uint8_t* fdata = kova_pal_fs_read_file(target.c_str(), &flen);
        char* listing = kova_pal_fs_list_dir_lines(dir.c_str());
        const bool content_ok = fdata && flen == 64 && std::all_of(fdata, fdata + flen, [&](uint8_t b) { return b == fdata[0]; });
        const bool no_tmp = listing && std::strstr(listing, ".tmp") == nullptr;
        kova_pal_free(fdata); kova_pal_free(listing); kova_pal_fs_remove_all(dir.c_str());
        if (!all_ok.load() || !content_ok || !no_tmp) return 57;

        std::string long_val(5000, 'Z');
        std::string env_lines = "KOVA_CRLF_TEST=ok\r\nKOVA_LONG_TEST=" + long_val + "\r\n";
        const char* argv[] = {"/bin/sh", "-c", "printf \"%s:%s\" \"$KOVA_CRLF_TEST\" \"$KOVA_LONG_TEST\"", nullptr};
        uint8_t* out_buf = nullptr; size_t out_len = 0;
        const int32_t rc = kova_pal_proc_exec_capture(argv, nullptr, env_lines.c_str(), &out_buf, &out_len, nullptr, nullptr);
        const std::string expected = "ok:" + long_val;
        const bool env_ok = (rc == 0 && out_buf && out_len == expected.size() && std::memcmp(out_buf, expected.data(), expected.size()) == 0);
        kova_pal_free(out_buf);
        if (!env_ok) return 58;
        std::string many_env;
        for (int i = 0; i < 24; ++i) many_env += "KOVA_GROW_" + std::to_string(i) + "=v" + std::to_string(i) + "\n";
        many_env += "KOVA_GROW_0=overridden\r\n";
        const char* argv2[] = {"/bin/sh", "-c", "printf \"%s:%s\" \"$KOVA_GROW_0\" \"$KOVA_GROW_23\"", nullptr};
        out_buf = nullptr; out_len = 0;
        const int32_t rc2 = kova_pal_proc_exec_capture(argv2, nullptr, many_env.c_str(), &out_buf, &out_len, nullptr, nullptr);
        const bool grow_ok = (rc2 == 0 && out_buf && out_len == 14 && std::memcmp(out_buf, "overridden:v23", 14) == 0);
        kova_pal_free(out_buf);
        if (!grow_ok) return 70;
    }
#endif
#if defined(KOVA_UI_CANVAS_D2D)
    auto visible = [&] { for (size_t i=3;i<image.size();i+=4) if (image[i]) return true; return false; };
    uint32_t text[]{26 | 3 << 8, f(2),f(22),f(16),1,0,'A'};
    if (!draw(text,sizeof(text)-3) || !visible()) return 6;
    uint32_t style[]{0,1,0,f(16),400,0};
    kova_pal_shaped_paragraph_c_t shaped{};
    if (!kova_pal_shape_paragraph(reinterpret_cast<const uint8_t*>("O"),1,
        reinterpret_cast<const uint8_t*>(style),1,nullptr,0,64,0,&shaped)) return 7;
    if (!shaped.outline_bytes || shaped.outline_byte_len < 9) return 8;
    uint32_t header[]{27 | 6 << 8,f(1),f(1),0,f(1),0,f(1),shaped.outline_byte_len-8};
    std::vector<uint8_t> path(sizeof(header));
    std::memcpy(path.data(),header,sizeof(header));
    path.insert(path.end(),shaped.outline_bytes+8,shaped.outline_bytes+shaped.outline_byte_len);
    kova_pal_shaped_paragraph_free(&shaped);
    if (path.size() <= sizeof(header)+28 || !draw(path.data(),path.size()) || !visible()) return 9;
    if (draw(path.data(),path.size()-1)) return 10;
    if (!draw(text,sizeof(text)-3) || !visible()) return 59; // FINDING-5: EndDrawGuard recovery after early error return
#endif
}
