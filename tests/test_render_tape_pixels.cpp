#include "kova/pal/detail/render_tape.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>
using namespace kova::pal::tape;
#if !defined(_WIN32)
extern "C" void kova_pal_render_tape_set_test_fail_stage(int stage);
#endif
int main() {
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
        {28 | 4 << 8,0,0,f(8),f(8),0x80000001u,1u},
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

    // Invalid UTF-8 font family name must use explicit fallback and match default font pixels.
    const uint8_t bad_utf8_fam[]{0xff, 0xfe, 0x80};
    const auto fallback_text = make_text_tape("A", 1, nullptr, 0, 16.f, false);
    const auto bad_utf8_text = make_text_tape("A", 1, bad_utf8_fam, sizeof(bad_utf8_fam), 16.f, false);
    if (!draw(fallback_text.data(), fallback_text.size())) return 23;
    const auto expected_fallback = image;
    if (!draw(bad_utf8_text.data(), bad_utf8_text.size()) || image != expected_fallback) return 24;

    // Non-finite font size must fail without modifying rgba.
    const auto inf_font_text = make_text_tape("A", 1, nullptr, 0, std::numeric_limits<float>::infinity(), true);
    if (!reject_untouched(inf_font_text.data(), inf_font_text.size())) return 25;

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
