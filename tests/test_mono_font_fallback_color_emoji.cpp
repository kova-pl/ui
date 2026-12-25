#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <limits>
#include <thread>
#include <vector>

namespace {
void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(std::string("mono_font_fallback_color_emoji check failed: ") + msg);
}

struct CellPixelStats {
    uint32_t non_bg_pixels = 0, colored_pixels = 0;
    uint64_t fnv_hash = 14695981039346656037ull;
};

CellPixelStats inspect_cell_rect(const std::vector<uint8_t>& rgba, uint32_t img_w, uint32_t img_h,
                                 int x0, int y0, int x1, int y1, uint8_t bg_r, uint8_t bg_g, uint8_t bg_b) {
    CellPixelStats st{};
    x0 = std::max(0, x0); y0 = std::max(0, y0);
    x1 = std::min(static_cast<int>(img_w), x1); y1 = std::min(static_cast<int>(img_h), y1);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * img_w + static_cast<size_t>(x)) * 4u;
            const uint8_t r = rgba[off + 0], g = rgba[off + 1], b = rgba[off + 2];
            if (r != bg_r || g != bg_g || b != bg_b) {
                st.non_bg_pixels++;
                if (std::abs(int(r) - int(g)) > 8 || std::abs(int(g) - int(b)) > 8 || std::abs(int(r) - int(b)) > 8)
                    st.colored_pixels++;
            }
            st.fnv_hash ^= r; st.fnv_hash *= 1099511628211ull;
            st.fnv_hash ^= g; st.fnv_hash *= 1099511628211ull;
            st.fnv_hash ^= b; st.fnv_hash *= 1099511628211ull;
        }
    }
    return st;
}

void test_pipeline_caps_and_fallback_chain() {
    kova_mono_grid_pipeline_caps_c_t caps{};
    kova_pal_mono_grid_query_pipeline_caps(&caps);
    check(caps.abi_version == KOVA_MONO_GRID_PIPELINE_ABI_VERSION, "abi_version");
    check(caps.supports_ring_scroll_blit, "supports_ring_scroll_blit");
    check(caps.supports_rgba8_color_emoji_atlas, "supports_rgba8_color_emoji_atlas must be true");
    const char* user_fb[] = {"Symbols Nerd Font Mono", "Custom CJK Mono"};
    kova_pal_mono_font_t* font = kova_pal_mono_font_create_fallback("Cascadia Mono", user_fb, 2, 16.0f, 1.0f);
    check(font != nullptr, "create_fallback non-null");
    check(kova_pal_mono_font_fallback_count(font) >= 4u, "fallback chain has user entries + OS defaults");
    char name0[128]{}, name1[128]{};
    check(kova_pal_mono_font_fallback_name(font, 0, name0, sizeof(name0)), "fallback[0]");
    check(kova_pal_mono_font_fallback_name(font, 1, name1, sizeof(name1)), "fallback[1]");
    check(std::strcmp(name0, "Symbols Nerd Font Mono") == 0, "fallback[0] == Symbols Nerd Font Mono");
    check(std::strcmp(name1, "Custom CJK Mono") == 0, "fallback[1] == Custom CJK Mono");
    const char* updated_fb[] = {"JetBrainsMono Nerd Font"};
    check(kova_pal_mono_font_set_fallback_chain(font, updated_fb, 1), "set_fallback_chain");
    check(kova_pal_mono_font_fallback_name(font, 0, name0, sizeof(name0)), "updated fallback[0]");
    check(std::strcmp(name0, "JetBrainsMono Nerd Font") == 0, "updated fallback[0] matches");
    kova_pal_mono_font_destroy(font);
}

void test_shape_paragraph_input_validation() {
    const auto* txt = reinterpret_cast<const uint8_t*>("abc");
    kova_pal_shaped_paragraph_c_t out{};
    for (uint32_t det : {0u, 1u}) {
        check(!kova_pal_shape_paragraph(nullptr, 1, nullptr, 0, nullptr, 0, 100.f, det, &out), "null utf8 with len>0");
        check(!kova_pal_shape_paragraph(txt, 3, nullptr, 1, nullptr, 0, 100.f, det, &out), "null spans with count>0");
        check(!kova_pal_shape_paragraph(txt, 3, nullptr, 0, nullptr, 1, 100.f, det, &out), "null boxes with count>0");
        check(!kova_pal_shape_paragraph(txt, 3, nullptr, 0, nullptr, 0, 100.f, det, nullptr), "null out");
        check(kova_pal_shape_paragraph(txt, 3, nullptr, 0, nullptr, 0, 100.f, det, &out), "valid utf8 with zero spans/boxes");
        check(out.line_count >= 1u, "valid shaped paragraph has line");
        kova_pal_shaped_paragraph_free(&out);
    }
    // FINDING-2: Non-finite or negative inline box dimensions must return false without UB.
    struct BoxLE { uint32_t off; float w, asc, desc; };
    const float bad_vals[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(), -1.f};
    for (float bv : bad_vals) {
        const BoxLE cases[3] = {{1, bv, 8.f, 2.f}, {1, 8.f, bv, 2.f}, {1, 8.f, 8.f, bv}};
        for (const auto& b : cases) for (uint32_t det : {0u, 1u})
            check(!kova_pal_shape_paragraph(txt, 3, nullptr, 0, reinterpret_cast<const uint8_t*>(&b), 1, 100.f, det, &out), "reject invalid box");
    }
    // FINDING-2: Short-lived threads must release TLS Pango/Cairo resources cleanly (0 bytes leaked under LSan).
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) workers.emplace_back([&] {
        kova_pal_shaped_paragraph_c_t tout{};
        check(kova_pal_shape_paragraph(txt, 3, nullptr, 0, nullptr, 0, 100.f, 0, &tout), "thread shape");
        kova_pal_shaped_paragraph_free(&tout);
        float tw = 0.f, tasc = 0.f, tdesc = 0.f;
        check(kova_pal_measure_canvas_text(txt, 3, nullptr, 0, 14.f, 0, &tw, &tasc, &tdesc), "thread measure");
    });
    for (auto& w : workers) w.join();
    // FINDING-3: Invalid UTF-8 family name must not crash, and non-BMP glyph atlas shaping must resolve.
    if (auto* bad_f = kova_pal_mono_font_create("\xff\xfe", 14.0f, 1.0f)) kova_pal_mono_font_destroy(bad_f);
    if (auto* atlas = kova_glyph_atlas_create(256, 256)) {
        kova_shaped_glyph_c_t g[4]{};
        const size_t n = kova_glyph_atlas_shape_run(atlas, "Helvetica", 14.0f, 1.0f, "\xF0\x9F\x9A\x80", 4, g, 4);
        check(n >= 1u && g[0].glyph_id != 0u, "non-BMP glyph atlas shape");
        kova_glyph_atlas_destroy(atlas);
    }
#if !defined(_WIN32) && !defined(__APPLE__)
    float mw = 0.f, masc = 0.f, mdesc = 0.f;
    check(!kova_pal_measure_canvas_text(nullptr, 1, nullptr, 0, 14.f, 0, &mw, &masc, &mdesc), "measure null utf8");
    check(!kova_pal_measure_canvas_text(txt, 3, nullptr, 1, 14.f, 0, &mw, &masc, &mdesc), "measure null family");
#endif
}

void test_color_emoji_and_cjk_rasterization(float dpi_scale) {
    auto* default_font = kova_pal_mono_font_create(nullptr, 18.0f, dpi_scale);
    check(default_font != nullptr, "default font create");
    float w = 0.0f, h = 0.0f, b = 0.0f;
    kova_pal_mono_font_metrics(default_font, &w, &h, &b);
    kova_pal_mono_font_destroy(default_font);
    check(w >= 4.0f && w <= 27.0f * dpi_scale && h >= 12.0f,
          "fixed-size emoji fallbacks must not distort default monospace cells");
    kova_pal_mono_font_t* font = kova_pal_mono_font_create("Cascadia Mono", 16.0f, dpi_scale);
    check(font != nullptr, "font create");
    float cell_w = 0.0f, cell_h = 0.0f, baseline = 0.0f;
    kova_pal_mono_font_metrics(font, &cell_w, &cell_h, &baseline);
    check(cell_w >= 4.0f && cell_h >= 8.0f && baseline >= 4.0f, "valid font metrics");
    const uint32_t cols = 32, rows = 4;
    const float pad = 4.0f;
    const uint32_t img_w = static_cast<uint32_t>(std::ceil(pad * 2.0f + cols * cell_w));
    const uint32_t img_h = static_cast<uint32_t>(std::ceil(pad * 2.0f + rows * cell_h));
    std::vector<uint8_t> rgba(static_cast<size_t>(img_w) * img_h * 4u, 0u);
    const uint32_t def_bg = 0x101010FFu, white_fg = 0xFFFFFFFFu, green_fg = 0x40E060FFu;
    std::vector<kova_mono_glyph_inst_c_t> glyphs;
    const uint32_t emojis[3] = {0x1F600u, 0x1F680u, 0x1F525u};
    const uint16_t emoji_cols[3] = {2u, 6u, 10u};
    for (int i = 0; i < 3; ++i) glyphs.push_back({emojis[i], emoji_cols[i], 0u, white_fg, 2u, 0u, 0u});
    const uint32_t cjk[4] = {0x4F60u, 0x597Du, 0x4E16u, 0x754Cu};
    for (int i = 0; i < 4; ++i) glyphs.push_back({cjk[i], static_cast<uint16_t>(2 + i * 2), 1u, green_fg, 2u, 0u, 0u});
    const char* ascii = "Hello";
    for (int i = 0; ascii[i] != '\0'; ++i)
        glyphs.push_back({static_cast<uint32_t>(ascii[i]), static_cast<uint16_t>(2 + i), 2u, white_fg, 1u, 0u, 0u});
    kova_mono_grid_batch_c_t batch{};
    batch.cols = cols; batch.rows = rows; batch.padding_px = pad;
    batch.cell_w_px = cell_w; batch.cell_h_px = cell_h; batch.baseline_px = baseline;
    batch.default_bg_rgba8 = def_bg; batch.full_clear = true;
    batch.glyphs = glyphs.data(); batch.glyph_count = static_cast<uint32_t>(glyphs.size());
    check(kova_pal_draw_mono_grid_rgba(rgba.data(), img_w, img_h, img_w * 4u, font, &batch),
          "draw_mono_grid_rgba succeeded");
    const int row0_y0 = int(std::floor(pad)), row0_y1 = int(std::ceil(pad + cell_h));
    for (int i = 0; i < 3; ++i) {
        const int ex0 = int(std::floor(pad + emoji_cols[i] * cell_w));
        const int ex1 = int(std::ceil(pad + (emoji_cols[i] + 2u) * cell_w));
        const auto est = inspect_cell_rect(rgba, img_w, img_h, ex0, row0_y0, ex1, row0_y1, 0x10u, 0x10u, 0x10u);
        check(est.non_bg_pixels > 20u, "emoji has visible pixels");
        check(est.colored_pixels > 10u, "emoji has real non-monochrome RGB color pixels");
        const auto lst = inspect_cell_rect(rgba, img_w, img_h, int(std::floor(pad + (emoji_cols[i] - 1u) * cell_w)),
                                           row0_y0, int(std::floor(pad + emoji_cols[i] * cell_w)), row0_y1, 0x10u, 0x10u, 0x10u);
        check(lst.non_bg_pixels == 0u, "emoji did not overflow left guard cell");
        const auto rst = inspect_cell_rect(rgba, img_w, img_h, int(std::ceil(pad + (emoji_cols[i] + 2u) * cell_w)),
                                           row0_y0, int(std::floor(pad + (emoji_cols[i] + 3u) * cell_w)), row0_y1, 0x10u, 0x10u, 0x10u);
        check(rst.non_bg_pixels == 0u, "emoji did not overflow right guard cell");
    }
    const int row1_y0 = int(std::floor(pad + cell_h)), row1_y1 = int(std::ceil(pad + 2.0f * cell_h));
    uint64_t cjk_hashes[4]{};
    for (int i = 0; i < 4; ++i) {
        const auto cst = inspect_cell_rect(rgba, img_w, img_h, int(std::floor(pad + (2 + i * 2) * cell_w)), row1_y0,
                                           int(std::ceil(pad + (4 + i * 2) * cell_w)), row1_y1, 0x10u, 0x10u, 0x10u);
        check(cst.non_bg_pixels > 15u, "CJK character has visible pixels");
        cjk_hashes[i] = cst.fnv_hash;
    }
    check(cjk_hashes[0] != cjk_hashes[1] && cjk_hashes[1] != cjk_hashes[2] && cjk_hashes[2] != cjk_hashes[3],
          "CJK characters have distinct glyph bitmaps (not identical tofu boxes)");
    const int row2_y0 = int(std::floor(pad + 2.0f * cell_h)), row2_y1 = int(std::ceil(pad + 3.0f * cell_h));
    const auto ast = inspect_cell_rect(rgba, img_w, img_h, int(std::floor(pad + 2.0f * cell_w)), row2_y0,
                                       int(std::ceil(pad + 7.0f * cell_w)), row2_y1, 0x10u, 0x10u, 0x10u);
    check(ast.non_bg_pixels > 20u, "ASCII text rendered");
    check(ast.colored_pixels == 0u, "ASCII text uses A8 grayscale atlas");
    kova_pal_mono_font_destroy(font);
}
}  // namespace

int main() {
    try {
        test_pipeline_caps_and_fallback_chain();
        test_shape_paragraph_input_validation();
        test_color_emoji_and_cjk_rasterization(1.0f);
        test_color_emoji_and_cjk_rasterization(2.0f);
        std::printf("PASS: test_mono_font_fallback_color_emoji (1.0x + 2.0x HiDPI, color emoji + CJK + fallback chain)\n");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL: %s\n", ex.what());
        return 1;
    }
}
