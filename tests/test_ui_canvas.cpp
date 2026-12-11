#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"
#include "kova/pal/kova_sys_pal.h"

#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(msg);
}

void push_u32(std::vector<uint8_t>& b, uint32_t v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b.insert(b.end(), p, p + 4);
}

void push_f32(std::vector<uint8_t>& b, float v) {
    push_u32(b, std::bit_cast<uint32_t>(v));
}

void emit_op(std::vector<uint8_t>& b, uint8_t op, uint8_t argc, uint8_t amask, uint8_t flags = 0) {
    push_u32(b, uint32_t(op) | (uint32_t(argc) << 8) | (uint32_t(amask) << 16) | (uint32_t(flags) << 24));
}

// Oracle-M (KOV-1505): 3-Band Ring-Seam Clipping on O(1) Ring-Scrolled MonoGrid Texture
// Verifies that overlaying a RenderTape vector badge across the wrapped ring seam
// produces pixel-exact output WITHOUT calling materialize_texture_ring (std::rotate).
void test_oracle_m_three_band_ring_seam_tape_overlay() {
    kova_ui_host_t* host = kova_ui_host_create(240.0f, 160.0f);
    check(host != nullptr, "create host");
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    check(dev != nullptr, "create gpu device");

    kova_gpu_texture_handle_c_t tex{};
    check(kova_gpu_texture_create(dev, 120, 80, &tex), "create 120x80 texture");
    kova_pal_mono_font_t* font = kova_pal_mono_font_create("monospace", 13.0f, 1.0f);
    check(font != nullptr, "create mono font");
    float cw = 0, ch = 0, base = 0;
    kova_pal_mono_font_metrics(font, &cw, &ch, &base);

    kova_mono_grid_batch_c_t batch{};
    batch.cols = 12;
    batch.rows = 4;
    batch.cell_w_px = 10.0f;
    batch.cell_h_px = 20.0f;
    batch.baseline_px = 15.0f;
    batch.default_bg_rgba8 = 0x102030ffu;
    batch.full_clear = true;
    check(kova_pal_draw_mono_grid_to_texture(dev, tex, font, &batch), "initial mono grid draw");

    // Scroll by +1 row -> activates ring_origin_y = 20px (seam at logical y = 60px!)
    batch.full_clear = false;
    uint64_t dirty_last = 1ull << 3;
    batch.dirty_row_bitset = &dirty_last;
    batch.dirty_bitset_words = 1;
    kova_mono_grid_scroll_c_t sc{1, 0, 4, 0};
    check(kova_pal_draw_mono_grid_to_texture_scroll(dev, tex, font, &batch, &sc), "ring scroll +1 row");
    check(kova_pal_texture_is_ring_active(dev, tex), "ring buffer must be active after scroll");

    // Record a RenderTape green rect spanning y=[48, 72] right across the ring seam y=60!
    std::vector<uint8_t> tape;
    emit_op(tape, 0, 0, 0); // OP_BEGIN_PATH
    emit_op(tape, 7, 4, 0); // OP_RECT(20, 48, 40, 24)
    push_f32(tape, 20.0f); push_f32(tape, 48.0f); push_f32(tape, 40.0f); push_f32(tape, 24.0f);
    emit_op(tape, 16, 4, 0); // OP_FILL_COLOR(0, 1, 0, 1)
    push_f32(tape, 0.0f); push_f32(tape, 1.0f); push_f32(tape, 0.0f); push_f32(tape, 1.0f);
    emit_op(tape, 24, 1, 0); // OP_FILL
    push_f32(tape, 0.0f);

    kova_ui_rect_c_t clip{18.0f, 46.0f, 44.0f, 28.0f};
    check(kova_pal_render_tape_submit_to_texture(dev, tex, tape.data(), tape.size(), nullptr, 0, &clip, 1, false),
          "submit tape across ring seam");
    check(kova_pal_texture_is_ring_active(dev, tex),
          "3-band ring-seam clipping MUST NOT materialize/rotate the ring buffer");

    std::vector<uint8_t> linear(120u * 80u * 4u, 0);
    check(kova_gpu_texture_readback_rgba(dev, tex, linear.data(), linear.size()), "readback linear rgba");
    auto px_at = [&](int x, int y) -> uint32_t {
        const uint8_t* p = linear.data() + (size_t(y) * 120u + size_t(x)) * 4u;
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    };
    // Both above seam (y=52) and below seam (y=68) must be crisp green, while untouched background stays 0x102030ff!
    check(px_at(30, 52) == 0x00ff00ffu, "pixel above ring seam must be green");
    check(px_at(30, 68) == 0x00ff00ffu, "pixel below ring seam must be green");
    check(px_at(10, 10) == 0x102030ffu, "untouched mono grid background preserved");

    kova_pal_mono_font_destroy(font);
    kova_gpu_texture_release(dev, tex);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

void test_render_tape_pal_and_image_codecs() {
    std::vector<uint8_t> rgba(16u * 16u * 4u, 0);
    std::vector<uint8_t> tape;
    emit_op(tape, 12, 2, 1); // OP_TRANSLATE(slot 1, 2.0)
    push_u32(tape, 1u); push_f32(tape, 2.0f);
    emit_op(tape, 7, 4, 0);  // OP_RECT(0, 0, 6, 6)
    push_f32(tape, 0.0f); push_f32(tape, 0.0f); push_f32(tape, 6.0f); push_f32(tape, 6.0f);
    emit_op(tape, 16, 4, 0); // OP_FILL_COLOR(1, 0, 0, 1)
    push_f32(tape, 1.0f); push_f32(tape, 0.0f); push_f32(tape, 0.0f); push_f32(tape, 1.0f);
    emit_op(tape, 24, 1, 0);
    push_f32(tape, 0.0f);

    float slot = 4.0f;
    check(kova_pal_render_tape_replay_rgba(rgba.data(), 16, 16, 64, tape.data(), tape.size(), &slot, 1, nullptr, 0, true),
          "stateless RenderTape replay");
    const uint8_t* hit = rgba.data() + (4u * 16u + 6u) * 4u;
    check(hit[0] == 255 && hit[1] == 0 && hit[2] == 0 && hit[3] == 255, "animated translated red rect");

    // Malformed truncated tape must fail closed
    check(!kova_pal_render_tape_replay_rgba(rgba.data(), 16, 16, 64, tape.data(), tape.size() - 1, &slot, 1, nullptr, 0, false),
          "truncated tape rejected");

    // PNG encode + decode roundtrip
    size_t png_len = 0;
    uint8_t* png = kova_pal_encode_png_rgba(rgba.data(), 16, 16, &png_len);
    check(png != nullptr && png_len > 8, "encode PNG");
    uint32_t dw = 0, dh = 0;
    uint8_t* dec_png = kova_pal_decode_image_rgba(png, png_len, &dw, &dh);
    kova_pal_free(png);
    check(dec_png != nullptr && dw == 16 && dh == 16, "decode PNG");
    check(std::memcmp(dec_png, rgba.data(), rgba.size()) == 0, "PNG lossless roundtrip");
    std::free(dec_png);

#if KOVA_UI_HAS_WEBP
    size_t webp_len = 0;
    uint8_t* webp = kova_pal_encode_webp_rgba(rgba.data(), 16, 16, &webp_len);
    check(webp != nullptr && webp_len > 12, "encode lossless WebP");
    uint8_t* dec_webp = kova_pal_decode_image_rgba(webp, webp_len, &dw, &dh);
    std::free(webp);
    check(dec_webp != nullptr && dw == 16 && dh == 16, "decode WebP");
    check(std::memcmp(dec_webp, rgba.data(), rgba.size()) == 0, "WebP lossless roundtrip");
    std::free(dec_webp);
#endif
}

} // namespace

int main() {
    test_oracle_m_three_band_ring_seam_tape_overlay();
    test_render_tape_pal_and_image_codecs();
    return 0;
}
