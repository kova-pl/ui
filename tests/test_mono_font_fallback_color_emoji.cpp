#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("mono_font_fallback_color_emoji check failed: ") + msg);
    }
}

struct CellPixelStats {
    uint32_t non_bg_pixels = 0;
    uint32_t colored_pixels = 0;
    uint64_t fnv_hash = 14695981039346656037ull;
};

CellPixelStats inspect_cell_rect(const std::vector<uint8_t>& rgba,
                                 uint32_t img_w,
                                 uint32_t img_h,
                                 int x0,
                                 int y0,
                                 int x1,
                                 int y1,
                                 uint8_t bg_r,
                                 uint8_t bg_g,
                                 uint8_t bg_b) {
    CellPixelStats st{};
    x0 = std::max(0, x0);
    y0 = std::max(0, y0);
    x1 = std::min(static_cast<int>(img_w), x1);
    y1 = std::min(static_cast<int>(img_h), y1);
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t off = (static_cast<size_t>(y) * img_w + static_cast<size_t>(x)) * 4u;
            const uint8_t r = rgba[off + 0];
            const uint8_t g = rgba[off + 1];
            const uint8_t b = rgba[off + 2];
            if (r != bg_r || g != bg_g || b != bg_b) {
                st.non_bg_pixels++;
                if (std::abs(static_cast<int>(r) - static_cast<int>(g)) > 8 ||
                    std::abs(static_cast<int>(g) - static_cast<int>(b)) > 8 ||
                    std::abs(static_cast<int>(r) - static_cast<int>(b)) > 8) {
                    st.colored_pixels++;
                }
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
    kova_pal_mono_font_t* font =
        kova_pal_mono_font_create_fallback("Cascadia Mono", user_fb, 2, 16.0f, 1.0f);
    check(font != nullptr, "create_fallback non-null");

    const uint32_t n = kova_pal_mono_font_fallback_count(font);
    check(n >= 4u, "fallback chain has user entries + OS defaults");

    char name0[128]{};
    char name1[128]{};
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

    const uint32_t cols = 32;
    const uint32_t rows = 4;
    const float pad = 4.0f;
    const uint32_t img_w = static_cast<uint32_t>(std::ceil(pad * 2.0f + cols * cell_w));
    const uint32_t img_h = static_cast<uint32_t>(std::ceil(pad * 2.0f + rows * cell_h));
    std::vector<uint8_t> rgba(static_cast<size_t>(img_w) * img_h * 4u, 0u);

    /* Neutral dark gray background (R==G==B==0x10) and neutral white foreground (R==G==B==0xFF)
     * so ANY non-grayscale pixel (|R-G|>8 || |G-B|>8 || |R-B|>8) proves real color emoji RGBA8 rendering! */
    const uint32_t def_bg = 0x101010FFu;
    const uint32_t white_fg = 0xFFFFFFFFu;
    const uint32_t green_fg = 0x40E060FFu;

    std::vector<kova_mono_glyph_inst_c_t> glyphs;
    /* Row 0: 😀 (col 2..3), 🚀 (col 6..7), 🔥 (col 10..11), leaving guard cells empty at cols 1,4,5,8,9,12 */
    const uint32_t emojis[3] = {0x1F600u, 0x1F680u, 0x1F525u};
    const uint16_t emoji_cols[3] = {2u, 6u, 10u};
    for (int i = 0; i < 3; ++i) {
        glyphs.push_back({emojis[i], emoji_cols[i], 0u, white_fg, 2u, 0u, 0u});
    }
    /* Row 1: 你好世界 (C02 CJK crisp non-tofu check) */
    const uint32_t cjk[4] = {0x4F60u, 0x597Du, 0x4E16u, 0x754Cu};
    for (int i = 0; i < 4; ++i) {
        glyphs.push_back({cjk[i], static_cast<uint16_t>(2 + i * 2), 1u, green_fg, 2u, 0u, 0u});
    }
    /* Row 2: ASCII "Hello" */
    const char* ascii = "Hello";
    for (int i = 0; ascii[i] != '\0'; ++i) {
        glyphs.push_back({static_cast<uint32_t>(ascii[i]), static_cast<uint16_t>(2 + i), 2u, white_fg, 1u, 0u, 0u});
    }

    kova_mono_grid_batch_c_t batch{};
    batch.cols = cols;
    batch.rows = rows;
    batch.padding_px = pad;
    batch.cell_w_px = cell_w;
    batch.cell_h_px = cell_h;
    batch.baseline_px = baseline;
    batch.default_bg_rgba8 = def_bg;
    batch.full_clear = true;
    batch.glyphs = glyphs.data();
    batch.glyph_count = static_cast<uint32_t>(glyphs.size());

    check(kova_pal_draw_mono_grid_rgba(rgba.data(), img_w, img_h, img_w * 4u, font, &batch),
          "draw_mono_grid_rgba succeeded");

    /* Verify each emoji rendered real non-monochrome color pixels AND did not overflow guard cells */
    const int row0_y0 = static_cast<int>(std::floor(pad));
    const int row0_y1 = static_cast<int>(std::ceil(pad + cell_h));
    for (int i = 0; i < 3; ++i) {
        const int ex0 = static_cast<int>(std::floor(pad + emoji_cols[i] * cell_w));
        const int ex1 = static_cast<int>(std::ceil(pad + (emoji_cols[i] + 2u) * cell_w));
        const auto est = inspect_cell_rect(rgba, img_w, img_h, ex0, row0_y0, ex1, row0_y1, 0x10u, 0x10u, 0x10u);
        check(est.non_bg_pixels > 20u, "emoji has visible pixels");
        check(est.colored_pixels > 10u, "emoji has real non-monochrome RGB color pixels");

        /* Guard cell to the left (col - 1) and right (col + 2) must remain 100% pure background */
        const int lx0 = static_cast<int>(std::floor(pad + (emoji_cols[i] - 1u) * cell_w));
        const int lx1 = static_cast<int>(std::floor(pad + emoji_cols[i] * cell_w));
        const auto lst = inspect_cell_rect(rgba, img_w, img_h, lx0, row0_y0, lx1, row0_y1, 0x10u, 0x10u, 0x10u);
        check(lst.non_bg_pixels == 0u, "emoji did not overflow left guard cell");

        const int rx0 = static_cast<int>(std::ceil(pad + (emoji_cols[i] + 2u) * cell_w));
        const int rx1 = static_cast<int>(std::floor(pad + (emoji_cols[i] + 3u) * cell_w));
        const auto rst = inspect_cell_rect(rgba, img_w, img_h, rx0, row0_y0, rx1, row0_y1, 0x10u, 0x10u, 0x10u);
        check(rst.non_bg_pixels == 0u, "emoji did not overflow right guard cell");
    }

    /* Verify CJK 你好世界 rendered distinct, crisp non-tofu glyphs */
    const int row1_y0 = static_cast<int>(std::floor(pad + cell_h));
    const int row1_y1 = static_cast<int>(std::ceil(pad + 2.0f * cell_h));
    uint64_t cjk_hashes[4]{};
    for (int i = 0; i < 4; ++i) {
        const int cx0 = static_cast<int>(std::floor(pad + (2 + i * 2) * cell_w));
        const int cx1 = static_cast<int>(std::ceil(pad + (4 + i * 2) * cell_w));
        const auto cst = inspect_cell_rect(rgba, img_w, img_h, cx0, row1_y0, cx1, row1_y1, 0x10u, 0x10u, 0x10u);
        check(cst.non_bg_pixels > 15u, "CJK character has visible pixels");
        cjk_hashes[i] = cst.fnv_hash;
    }
    check(cjk_hashes[0] != cjk_hashes[1] && cjk_hashes[1] != cjk_hashes[2] && cjk_hashes[2] != cjk_hashes[3],
          "CJK characters have distinct glyph bitmaps (not identical tofu boxes)");

    /* Verify ASCII "Hello" remains crisp grayscale (R == G == B) */
    const int row2_y0 = static_cast<int>(std::floor(pad + 2.0f * cell_h));
    const int row2_y1 = static_cast<int>(std::ceil(pad + 3.0f * cell_h));
    const auto ast = inspect_cell_rect(rgba, img_w, img_h,
                                       static_cast<int>(std::floor(pad + 2.0f * cell_w)), row2_y0,
                                       static_cast<int>(std::ceil(pad + 7.0f * cell_w)), row2_y1,
                                       0x10u, 0x10u, 0x10u);
    check(ast.non_bg_pixels > 20u, "ASCII text rendered");
    check(ast.colored_pixels == 0u, "ASCII text uses A8 grayscale atlas");

    kova_pal_mono_font_destroy(font);
}

}  // namespace

int main() {
    try {
        test_pipeline_caps_and_fallback_chain();
        test_color_emoji_and_cjk_rasterization(1.0f);
        test_color_emoji_and_cjk_rasterization(2.0f);
        std::printf("PASS: test_mono_font_fallback_color_emoji (1.0x + 2.0x HiDPI, color emoji + CJK + fallback chain)\n");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FAIL: %s\n", ex.what());
        return 1;
    }
}
