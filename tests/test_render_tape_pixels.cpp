#include "kova/pal/detail/render_tape.hpp"
#include "kova/ffi/kova_app_infra_abi.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>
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
#endif
}
