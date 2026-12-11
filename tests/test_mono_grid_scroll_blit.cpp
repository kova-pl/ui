#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/pal/kova_render_pal.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(std::string("mono_grid_scroll_blit check failed: ") + msg);
}

struct RowModel {
    std::string text;
    uint32_t fg_rgba8 = 0xE6EDF3FFu;
    uint32_t bg_rgba8 = 0x161B22FFu;
    uint8_t style_flags = 0;
    bool has_cjk = false;
    bool has_selection = false;
    bool has_cursor = false;
    uint16_t cursor_col = 0;
};

struct GridBatchStorage {
    std::vector<kova_mono_bg_span_c_t> bg_spans;
    std::vector<kova_mono_glyph_inst_c_t> glyphs;
    std::vector<uint64_t> dirty_words;
    kova_mono_grid_batch_c_t batch{};
};

void build_batch(const std::vector<RowModel>& model, uint32_t cols, float pad, float cell_w, float cell_h,
                 float baseline, uint32_t def_bg, bool full_clear, const std::vector<uint32_t>& dirty_rows,
                 GridBatchStorage& out) {
    out.bg_spans.clear();
    out.glyphs.clear();
    const uint32_t rows = static_cast<uint32_t>(model.size());
    const uint32_t words = (rows + 63u) / 64u;
    out.dirty_words.assign(words, 0ull);
    if (!full_clear) {
        for (uint32_t r : dirty_rows) {
            if (r < rows) out.dirty_words[r >> 6u] |= (1ull << (r & 63u));
        }
    }
    auto row_included = [&](uint32_t r) -> bool {
        if (full_clear) return true;
        return ((out.dirty_words[r >> 6u] >> (r & 63u)) & 1ull) != 0ull;
    };
    for (uint32_t r = 0; r < rows; ++r) {
        if (!row_included(r)) continue;
        const auto& rm = model[r];
        if (rm.bg_rgba8 != def_bg) {
            out.bg_spans.push_back({static_cast<uint16_t>(r), 0u, static_cast<uint16_t>(std::min<uint32_t>(cols, 24u)),
                                    0u, rm.bg_rgba8, 0.0f});
        }
        if (rm.has_selection) {
            out.bg_spans.push_back({static_cast<uint16_t>(r), 4u, 12u, 1u, 0x388BFD66u, 0.0f});
        }
        if (rm.has_cursor) {
            out.bg_spans.push_back({static_cast<uint16_t>(r), rm.cursor_col, 1u, 2u, 0x58A6FFCCu, 2.0f});
        }
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(rm.text.size(), cols));
        for (uint32_t c = 0; c < n; ++c) {
            const uint8_t ch = static_cast<uint8_t>(rm.text[c]);
            if (ch == ' ') continue;
            out.glyphs.push_back({static_cast<uint32_t>(ch), static_cast<uint16_t>(c), static_cast<uint16_t>(r),
                                  rm.fg_rgba8, 1u, rm.style_flags, 0u});
        }
        if (rm.has_cjk && cols >= 40) {
            static constexpr uint32_t kCjk[4] = {0x4F60u, 0x597Du, 0x7EC8u, 0x7AEFu};
            for (uint32_t k = 0; k < 4; ++k) {
                out.glyphs.push_back({kCjk[k], static_cast<uint16_t>(30u + k * 2u), static_cast<uint16_t>(r),
                                      0x7EE787FFu, 2u, 0u, 0u});
            }
        }
    }
    out.batch = {};
    out.batch.cols = cols;
    out.batch.rows = rows;
    out.batch.padding_px = pad;
    out.batch.cell_w_px = cell_w;
    out.batch.cell_h_px = cell_h;
    out.batch.baseline_px = baseline;
    out.batch.default_bg_rgba8 = def_bg;
    out.batch.full_clear = full_clear;
    out.batch.dirty_row_bitset = full_clear ? nullptr : out.dirty_words.data();
    out.batch.dirty_bitset_words = full_clear ? 0u : words;
    out.batch.bg_spans = out.bg_spans.empty() ? nullptr : out.bg_spans.data();
    out.batch.bg_span_count = static_cast<uint32_t>(out.bg_spans.size());
    out.batch.glyphs = out.glyphs.empty() ? nullptr : out.glyphs.data();
    out.batch.glyph_count = static_cast<uint32_t>(out.glyphs.size());
}

RowModel make_row(uint32_t seq, uint32_t cols) {
    RowModel rm{};
    char buf[256];
    const int n = std::snprintf(buf, sizeof(buf), "[line=%05u] kova::render_pal::scroll_blit_test 0123456789abcdef", seq);
    rm.text.assign(buf, static_cast<size_t>(std::max(0, n)));
    if (rm.text.size() > cols) rm.text.resize(cols);
    const uint32_t palette[4] = {0xE6EDF3FFu, 0x58A6FFFFu, 0x7EE787FFu, 0xFFA657FFu};
    rm.fg_rgba8 = palette[seq & 3u];
    rm.bg_rgba8 = (seq % 3u == 0u) ? 0x161B22FFu : 0x0D1117FFu;
    rm.style_flags = static_cast<uint8_t>((seq % 5u == 0u) ? 1u : ((seq % 7u == 0u) ? 4u : ((seq % 11u == 0u) ? 8u : 0u)));
    rm.has_cjk = (seq % 6u == 0u);
    rm.has_selection = (seq % 9u == 0u);
    return rm;
}

void verify_textures_equal(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t scrolled,
                           kova_gpu_texture_handle_c_t reference, std::vector<uint8_t>& buf_a,
                           std::vector<uint8_t>& buf_b, const char* label) {
    check(kova_gpu_texture_readback_rgba(dev, scrolled, buf_a.data(), buf_a.size()), "readback scrolled");
    check(kova_gpu_texture_readback_rgba(dev, reference, buf_b.data(), buf_b.size()), "readback reference");
    check(std::memcmp(buf_a.data(), buf_b.data(), buf_a.size()) == 0, label);
}

void test_pipeline_caps() {
    kova_mono_grid_pipeline_caps_c_t caps{};
    kova_pal_mono_grid_query_pipeline_caps(&caps);
    check(caps.abi_version == KOVA_MONO_GRID_PIPELINE_ABI_VERSION, "pipeline ABI version matches");
    check(caps.supports_ring_scroll_blit, "ring scroll-blit capability advertised");
    check(caps.max_atlas_dim_px >= 1024u, "valid max atlas dimension");
}

void test_scroll_blit_pixel_exactness() {
    constexpr uint32_t kCols = 80;
    constexpr uint32_t kRows = 24;
    constexpr float kPad = 8.0f;
    constexpr float kCellW = 10.0f;
    constexpr float kCellH = 20.0f;
    constexpr float kBaseline = 15.0f;
    constexpr uint32_t kDefBg = 0x0D1117FFu;
    constexpr uint32_t kTexW = static_cast<uint32_t>(kPad * 2.0f + kCols * kCellW);
    constexpr uint32_t kTexH = static_cast<uint32_t>(kPad * 2.0f + kRows * kCellH);

    kova_ui_host_t* host = kova_ui_host_create(static_cast<float>(kTexW), static_cast<float>(kTexH));
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_pal_mono_font_t* font = kova_pal_mono_font_create("monospace", 14.0f, 1.0f);
    check(host && dev && font, "init host/dev/font");

    kova_gpu_texture_handle_c_t tex_scroll{}, tex_ref{};
    check(kova_gpu_texture_create(dev, kTexW, kTexH, &tex_scroll), "create scrolled texture");
    check(kova_gpu_texture_create(dev, kTexW, kTexH, &tex_ref), "create reference texture");

    std::vector<uint8_t> buf_a(static_cast<size_t>(kTexW) * kTexH * 4u);
    std::vector<uint8_t> buf_b(static_cast<size_t>(kTexW) * kTexH * 4u);
    std::vector<RowModel> model(kRows);
    uint32_t seq = 1;
    for (uint32_t r = 0; r < kRows; ++r) model[r] = make_row(seq++, kCols);
    model[kRows - 1].has_cursor = true;
    model[kRows - 1].cursor_col = 18;

    GridBatchStorage storage_scroll, storage_ref;
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_scroll);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_scroll, font, &storage_scroll.batch), "initial full draw");
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &storage_scroll.batch), "initial ref draw");
    verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, "initial full frame matches");

    auto apply_scroll_step = [&](int32_t delta, uint32_t vp_start, uint32_t vp_rows, const char* label) {
        const uint32_t vp_end = vp_start + vp_rows;
        std::vector<uint32_t> dirty;
        if (delta > 0) {
            const uint32_t d = static_cast<uint32_t>(delta);
            /* If old cursor was on bottom row of band, it shifts up to vp_end - 1 - d -> clear it there too. */
            for (uint32_t r = vp_start; r + d < vp_end; ++r) {
                model[r] = model[r + d];
                if (model[r].has_cursor) {
                    model[r].has_cursor = false;
                    dirty.push_back(r);
                }
            }
            for (uint32_t r = vp_end - d; r < vp_end; ++r) {
                model[r] = make_row(seq++, kCols);
                dirty.push_back(r);
            }
            model[vp_end - 1].has_cursor = true;
            model[vp_end - 1].cursor_col = static_cast<uint16_t>((seq * 3u) % 40u);
        } else if (delta < 0) {
            const uint32_t d = static_cast<uint32_t>(-delta);
            for (uint32_t r = vp_end; r-- > vp_start + d; ) {
                model[r] = model[r - d];
                if (model[r].has_cursor) {
                    model[r].has_cursor = false;
                    dirty.push_back(r);
                }
            }
            for (uint32_t r = vp_start; r < vp_start + d; ++r) {
                model[r] = make_row(seq++, kCols);
                dirty.push_back(r);
            }
            model[vp_start].has_cursor = true;
            model[vp_start].cursor_col = static_cast<uint16_t>((seq * 5u) % 40u);
        }
        build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, false, dirty, storage_scroll);
        if (vp_start == 0 && vp_rows == kRows) {
            check(kova_pal_scroll_blit_mono_grid_to_texture(dev, tex_scroll, font, &storage_scroll.batch, delta), label);
        } else {
            kova_mono_grid_scroll_c_t sc{delta, vp_start, vp_rows, 0u};
            check(kova_pal_draw_mono_grid_to_texture_scroll(dev, tex_scroll, font, &storage_scroll.batch, &sc), label);
        }
        build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_ref);
        check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &storage_ref.batch), "ref redraw");
        verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, label);
    };

    /* 1. Full viewport scroll UP by 1, 3, 7 and DOWN by 1, 3, 5. */
    apply_scroll_step(1, 0, kRows, "scroll UP 1");
    apply_scroll_step(3, 0, kRows, "scroll UP 3");
    apply_scroll_step(7, 0, kRows, "scroll UP 7");
    apply_scroll_step(-1, 0, kRows, "scroll DOWN 1");
    apply_scroll_step(-3, 0, kRows, "scroll DOWN 3");
    apply_scroll_step(-5, 0, kRows, "scroll DOWN 5");

    /* 2. Multi-revolution ring wrap: 120 consecutive 1-row scrolls (= 5 full revolutions). */
    for (int i = 0; i < 120; ++i) {
        std::vector<uint32_t> dirty;
        for (uint32_t r = 0; r + 1 < kRows; ++r) {
            model[r] = model[r + 1];
            if (model[r].has_cursor) { model[r].has_cursor = false; dirty.push_back(r); }
        }
        model[kRows - 1] = make_row(seq++, kCols);
        model[kRows - 1].has_cursor = true;
        model[kRows - 1].cursor_col = static_cast<uint16_t>(i % 40);
        dirty.push_back(kRows - 1);
        build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, false, dirty, storage_scroll);
        check(kova_pal_scroll_blit_mono_grid_to_texture(dev, tex_scroll, font, &storage_scroll.batch, 1), "wrap scroll");
    }
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_ref);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &storage_ref.batch), "wrap ref redraw");
    verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, "120-frame ring wrap matches byte-for-byte");

    /* 3. Subsequent non-scroll incremental update on an active ring-scrolled texture. */
    model[5] = make_row(seq++, kCols);
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, false, {5u}, storage_scroll);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_scroll, font, &storage_scroll.batch), "non-scroll incremental");
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_ref);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &storage_ref.batch), "non-scroll ref");
    verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, "non-scroll update on ring texture matches");

    /* 4. PNG encode interop on active ring-scrolled texture (read-only linearize). */
    const size_t png_a_len = kova_gpu_texture_encode_png(dev, tex_scroll, nullptr, 0);
    const size_t png_b_len = kova_gpu_texture_encode_png(dev, tex_ref, nullptr, 0);
    check(png_a_len > 64 && png_a_len == png_b_len, "ring-scrolled PNG length matches reference");
    std::vector<uint8_t> png_a(png_a_len), png_b(png_b_len);
    check(kova_gpu_texture_encode_png(dev, tex_scroll, png_a.data(), png_a.size()) == png_a_len, "encode scrolled PNG");
    check(kova_gpu_texture_encode_png(dev, tex_ref, png_b.data(), png_b.size()) == png_b_len, "encode ref PNG");
    check(std::memcmp(png_a.data(), png_b.data(), png_a_len) == 0, "ring-scrolled PNG bytes identical to reference");

    /* 5. Sub-viewport DECSTBM scroll region (pinned header rows 0..2, footer rows 19..23). */
    apply_scroll_step(2, 3, 16, "sub-viewport scroll UP 2");
    apply_scroll_step(-3, 3, 16, "sub-viewport scroll DOWN 3");
    apply_scroll_step(1, 3, 16, "sub-viewport scroll UP 1");

    /* 6. 2D draw interop (materializes ring cleanly) -> still byte-for-byte identical. */
    check(kova_render_2d_fill_rounded_rect(dev, tex_scroll, {16.0f, 16.0f, 48.0f, 24.0f}, 4.0f, {255, 80, 60, 200}), "2d rect scrolled");
    check(kova_render_2d_fill_rounded_rect(dev, tex_ref, {16.0f, 16.0f, 48.0f, 24.0f}, 4.0f, {255, 80, 60, 200}), "2d rect ref");
    verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, "2D overlay after ring scroll matches");

    /* 7. Raw RGBA surface scroll-blit (linear memmove path). */
    std::vector<uint8_t> raw_scroll(static_cast<size_t>(kTexW) * kTexH * 4u, 0);
    std::vector<uint8_t> raw_ref(static_cast<size_t>(kTexW) * kTexH * 4u, 0);
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_ref);
    check(kova_pal_draw_mono_grid_rgba(raw_scroll.data(), kTexW, kTexH, kTexW * 4u, font, &storage_ref.batch), "raw init");
    std::vector<uint32_t> raw_dirty;
    for (uint32_t r = 0; r + 2 < kRows; ++r) {
        model[r] = model[r + 2];
        if (model[r].has_cursor) { model[r].has_cursor = false; raw_dirty.push_back(r); }
    }
    model[kRows - 2] = make_row(seq++, kCols);
    model[kRows - 1] = make_row(seq++, kCols);
    raw_dirty.push_back(kRows - 2);
    raw_dirty.push_back(kRows - 1);
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, false, raw_dirty, storage_scroll);
    kova_mono_grid_scroll_c_t raw_sc{2, 0u, kRows, 0u};
    check(kova_pal_draw_mono_grid_rgba_scroll(raw_scroll.data(), kTexW, kTexH, kTexW * 4u, font, &storage_scroll.batch, &raw_sc), "raw scroll UP 2");
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, storage_ref);
    check(kova_pal_draw_mono_grid_rgba(raw_ref.data(), kTexW, kTexH, kTexW * 4u, font, &storage_ref.batch), "raw ref");
    check(std::memcmp(raw_scroll.data(), raw_ref.data(), raw_scroll.size()) == 0, "raw RGBA scroll-blit matches byte-for-byte");

    kova_pal_mono_font_destroy(font);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

void test_4k_2x_scroll_perf_gate() {
    /* Exact bench_terminal_warp.cpp render_4k_2x_scroll geometry: 240x80 @ 2x = 3864x2744 (42.4 MB RGBA8). */
    constexpr uint32_t kCols = 240;
    constexpr uint32_t kRows = 80;
    constexpr float kPad = 12.0f;
    constexpr float kCellW = 16.0f;
    constexpr float kCellH = 34.0f;
    constexpr float kBaseline = 26.0f;
    constexpr uint32_t kDefBg = 0x0D1117FFu;
    constexpr uint32_t kTexW = static_cast<uint32_t>(kPad * 2.0f + kCols * kCellW); /* 3864 */
    constexpr uint32_t kTexH = static_cast<uint32_t>(kPad * 2.0f + kRows * kCellH); /* 2744 */

    kova_ui_host_t* host = kova_ui_host_create(static_cast<float>(kTexW), static_cast<float>(kTexH));
    kova_gpu_device_t* dev = kova_gpu_device_create_for_host(host);
    kova_pal_mono_font_t* font = kova_pal_mono_font_create("monospace", 14.0f, 2.0f);
    check(host && dev && font, "4K 2x init host/dev/font");

    kova_gpu_texture_handle_c_t tex_scroll{}, tex_ref{};
    check(kova_gpu_texture_create(dev, kTexW, kTexH, &tex_scroll), "create 4K 2x scroll texture");
    check(kova_gpu_texture_create(dev, kTexW, kTexH, &tex_ref), "create 4K 2x ref texture");

    std::vector<RowModel> model(kRows);
    uint32_t seq = 1;
    for (uint32_t r = 0; r < kRows; ++r) {
        model[r] = make_row(seq++, kCols);
        model[r].text += " kova::terminal::4k_2x_scroll_blit_line_0123456789abcdef_0123456789abcdef";
        model[r].has_cjk = false;
    }
    model[kRows - 1].has_cursor = true;
    model[kRows - 1].cursor_col = 12;

    GridBatchStorage st_init;
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, st_init);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_scroll, font, &st_init.batch), "4K 2x initial draw");

    /* Pre-build dirty batches for 1-row scrolling (warmup + timed frames). */
    constexpr int kWarmup = 10;
    constexpr int kFrames = 60;
    std::vector<double> samples_ms;
    samples_ms.reserve(kFrames);
    GridBatchStorage st_step;

    for (int f = 0; f < kWarmup + kFrames; ++f) {
        for (uint32_t r = 0; r + 1 < kRows; ++r) model[r] = model[r + 1];
        model[kRows - 2].has_cursor = false;
        model[kRows - 1] = make_row(seq++, kCols);
        model[kRows - 1].text += " kova::terminal::4k_2x_scroll_blit_line_0123456789abcdef_0123456789abcdef";
        model[kRows - 1].has_cjk = false;
        model[kRows - 1].has_cursor = true;
        model[kRows - 1].cursor_col = static_cast<uint16_t>(f % 40);
        build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, false, {kRows - 2u, kRows - 1u}, st_step);

        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = kova_pal_scroll_blit_mono_grid_to_texture(dev, tex_scroll, font, &st_step.batch, 1);
        const auto t1 = std::chrono::steady_clock::now();
        check(ok, "4K 2x scroll-blit step");
        if (f >= kWarmup) {
            samples_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
    }

    /* Verify byte-for-byte identity on the 42.4 MB 4K 2x frame after 70 scrolled frames! */
    GridBatchStorage st_ref;
    build_batch(model, kCols, kPad, kCellW, kCellH, kBaseline, kDefBg, true, {}, st_ref);
    check(kova_pal_draw_mono_grid_to_texture(dev, tex_ref, font, &st_ref.batch), "4K 2x ref redraw");
    std::vector<uint8_t> buf_a(static_cast<size_t>(kTexW) * kTexH * 4u);
    std::vector<uint8_t> buf_b(static_cast<size_t>(kTexW) * kTexH * 4u);
    verify_textures_equal(dev, tex_scroll, tex_ref, buf_a, buf_b, "4K 2x 70-frame scroll matches byte-for-byte");

    std::sort(samples_ms.begin(), samples_ms.end());
    const double median_ms = samples_ms[samples_ms.size() / 2];
    const double p95_ms = samples_ms[(samples_ms.size() * 95) / 100];
    double sum = 0.0;
    for (double v : samples_ms) sum += v;
    const double mean_ms = sum / static_cast<double>(samples_ms.size());
    std::printf("4K 2x (240x80 @ 2x, %ux%u = %.1f MiB) 1-row Scroll-Blit: median=%.3f ms/frame, p95=%.3f ms, mean=%.3f ms (%.0f FPS, gate <= 0.350 ms)\n",
                kTexW, kTexH, static_cast<double>(buf_a.size()) / (1024.0 * 1024.0),
                median_ms, p95_ms, mean_ms, median_ms > 0.0 ? (1000.0 / median_ms) : 0.0);
    check(median_ms <= 0.35, "4K 2x 1-row scroll-blit exceeded 0.35 ms/frame gate");

    kova_pal_mono_font_destroy(font);
    kova_gpu_device_destroy(dev);
    kova_ui_host_destroy(host);
}

} // namespace

int main() {
    test_pipeline_caps();
    test_scroll_blit_pixel_exactness();
    test_4k_2x_scroll_perf_gate();
    std::puts("PASS: Mono-Grid Scroll-Blit pixel-exactness & 4K 2x perf gate passed");
    return 0;
}
