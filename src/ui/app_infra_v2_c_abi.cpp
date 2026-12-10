#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/ui/prepared_text.hpp"

#include <pango/pangocairo.h>
#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

void copy_str_safe(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::min(cap - 1, std::strlen(src));
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

uint64_t fnv1a_64(std::string_view sv) {
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : sv) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

struct LayoutEnvKey {
    uint32_t font_size_q6 = 0;
    uint32_t dpi_q6 = 0;
    uint64_t locale_hash = 0;
    uint32_t width_q2 = 0;
    uint64_t text_hash = 0;
    bool operator==(const LayoutEnvKey&) const = default;
};

struct LayoutEnvKeyHash {
    size_t operator()(const LayoutEnvKey& k) const noexcept {
        size_t h = static_cast<size_t>(k.text_hash);
        h ^= static_cast<size_t>(k.locale_hash + 0x9e3779b9 + (h << 6) + (h >> 2));
        h ^= static_cast<size_t>(k.font_size_q6 * 2654435761u);
        h ^= static_cast<size_t>(k.dpi_q6 * 2246822519u);
        h ^= static_cast<size_t>(k.width_q2 * 3266489917u);
        return h;
    }
};

} // namespace

struct kova_text_layout_engine {
    kova::ui::ShapedParagraphCache paragraph_cache{256, kova::ui::TextBackend::Native};
    std::unordered_map<LayoutEnvKey, kova::ui::ShapedParagraphHandle, LayoutEnvKeyHash> env_cache;
    uint64_t env_hits = 0;
    uint64_t env_misses = 0;
};

extern "C" {

bool kova_font_discover_system_families(kova_font_discovery_report_c_t* out_report) {
    if (!out_report) return false;
    std::memset(out_report, 0, sizeof(*out_report));

    PangoFontMap* fm = pango_cairo_font_map_get_default();
    if (!fm) return false;

    PangoFontFamily** families = nullptr;
    int n_families = 0;
    pango_font_map_list_families(fm, &families, &n_families);
    if (n_families <= 0 || !families) {
        g_free(families);
        return false;
    }

    out_report->total_families = static_cast<uint32_t>(n_families);
    for (int i = 0; i < n_families; ++i) {
        const char* name = pango_font_family_get_name(families[i]);
        const bool is_mono = pango_font_family_is_monospace(families[i]) != FALSE;
        if (is_mono) {
            out_report->monospace_families += 1;
            if (out_report->primary_monospace[0] == '\0' && name) {
                copy_str_safe(out_report->primary_monospace, sizeof(out_report->primary_monospace), name);
            }
        } else if (out_report->primary_sans[0] == '\0' && name) {
            copy_str_safe(out_report->primary_sans, sizeof(out_report->primary_sans), name);
        }
    }
    if (out_report->primary_monospace[0] == '\0') {
        copy_str_safe(out_report->primary_monospace, sizeof(out_report->primary_monospace), "monospace");
    }
    if (out_report->primary_sans[0] == '\0') {
        copy_str_safe(out_report->primary_sans, sizeof(out_report->primary_sans), "sans-serif");
    }
    g_free(families);
    return true;
}

bool kova_unicode_analyze_utf8(const char* utf8_text, size_t utf8_len,
                               kova_unicode_analysis_c_t* out_analysis) {
    if (!out_analysis || (!utf8_text && utf8_len > 0)) return false;
    std::memset(out_analysis, 0, sizeof(*out_analysis));
    if (utf8_len == 0) return true;

    UErrorCode status = U_ZERO_ERROR;
    int32_t u16_len = 0;
    u_strFromUTF8(nullptr, 0, &u16_len, utf8_text, static_cast<int32_t>(utf8_len), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return false;

    status = U_ZERO_ERROR;
    std::vector<UChar> u16(static_cast<size_t>(u16_len) + 1, 0);
    u_strFromUTF8(u16.data(), u16_len + 1, nullptr, utf8_text, static_cast<int32_t>(utf8_len), &status);
    if (U_FAILURE(status)) return false;

    // 1. UAX #29 Grapheme Clusters via ICU ubrk_open(UBRK_CHARACTER)
    status = U_ZERO_ERROR;
    UBreakIterator* char_brk = ubrk_open(UBRK_CHARACTER, "en_US", u16.data(), u16_len, &status);
    if (U_SUCCESS(status) && char_brk) {
        int32_t pos = ubrk_first(char_brk);
        while ((pos = ubrk_next(char_brk)) != UBRK_DONE) {
            out_analysis->grapheme_clusters_uax29 += 1;
        }
        ubrk_close(char_brk);
    }

    // 2. UAX #14 Line Break opportunities via ICU ubrk_open(UBRK_LINE)
    status = U_ZERO_ERROR;
    UBreakIterator* line_brk = ubrk_open(UBRK_LINE, "zh_CN", u16.data(), u16_len, &status);
    if (U_SUCCESS(status) && line_brk) {
        int32_t pos = ubrk_first(line_brk);
        while ((pos = ubrk_next(line_brk)) != UBRK_DONE) {
            out_analysis->line_break_ops_uax14 += 1;
        }
        ubrk_close(line_brk);
    }

    // 3. UAX #9 Bidi Visual Runs via ICU ubidi_open
    status = U_ZERO_ERROR;
    UBiDi* bidi = ubidi_open();
    if (bidi) {
        ubidi_setPara(bidi, u16.data(), u16_len, UBIDI_DEFAULT_LTR, nullptr, &status);
        if (U_SUCCESS(status)) {
            const int32_t runs = ubidi_countRuns(bidi, &status);
            if (U_SUCCESS(status) && runs > 0) {
                out_analysis->bidi_visual_runs_uax9 = static_cast<uint32_t>(runs);
                for (int32_t r = 0; r < runs; ++r) {
                    int32_t logical_start = 0, run_len = 0;
                    const UBiDiDirection dir = ubidi_getVisualRun(bidi, r, &logical_start, &run_len);
                    if (dir == UBIDI_RTL) out_analysis->has_rtl_runs = true;
                }
            }
        }
        ubidi_close(bidi);
    }
    return true;
}

kova_text_layout_engine_t* kova_text_layout_engine_create(void) {
    return new kova_text_layout_engine();
}

void kova_text_layout_engine_destroy(kova_text_layout_engine_t* eng) {
    delete eng;
}

bool kova_text_layout_compute_ime_geometry(
    kova_text_layout_engine_t* eng,
    const char* utf8_text,
    size_t utf8_len,
    float font_size_px,
    float dpi_scale,
    const char* locale_tag,
    float max_width_px,
    uint32_t caret_utf16_offset,
    uint32_t sel_utf16_start,
    uint32_t sel_utf16_end,
    float scroll_x,
    float scroll_y,
    kova_ui_rect_c_t node_world_bounds,
    kova_ui_rect_c_t viewport_bounds,
    kova_text_ime_geometry_c_t* out_geom) {
    if (!eng || !out_geom || (!utf8_text && utf8_len > 0) || font_size_px <= 0.0f || dpi_scale <= 0.0f) {
        return false;
    }
    std::memset(out_geom, 0, sizeof(*out_geom));

    const std::string_view text_sv(utf8_text ? utf8_text : "", utf8_len);
    const std::string_view loc_sv(locale_tag ? locale_tag : "en-US");
    const uint32_t sz_q6 = static_cast<uint32_t>(font_size_px * 64.0f + 0.5f);
    const uint32_t dpi_q6 = static_cast<uint32_t>(dpi_scale * 64.0f + 0.5f);
    const uint32_t width_q2 = (std::isfinite(max_width_px) && max_width_px > 0.0f)
        ? static_cast<uint32_t>(max_width_px * 4.0f)
        : 0xffffffffu;

    const LayoutEnvKey key{sz_q6, dpi_q6, fnv1a_64(loc_sv), width_q2, fnv1a_64(text_sv)};
    kova::ui::ShapedParagraphHandle para;
    const auto it = eng->env_cache.find(key);
    if (it != eng->env_cache.end()) {
        eng->env_hits += 1;
        para = it->second;
    } else {
        eng->env_misses += 1;
        kova::ui::TextSpan span{};
        span.byte_range = {0u, static_cast<uint32_t>(utf8_len)};
        span.font_size = font_size_px;
        const float wrap_w = (max_width_px > 0.0f) ? max_width_px
                                                   : std::numeric_limits<float>::infinity();
        para = eng->paragraph_cache.shape(text_sv, std::span<const kova::ui::TextSpan>(&span, 1), {}, wrap_w);
        eng->env_cache.emplace(key, para);
    }

    if (!para) return false;
    const auto b = para->bounds();
    out_geom->paragraph_bounds = {0.0f, 0.0f, b.w, b.h};
    out_geom->line_count = static_cast<uint32_t>(para->lines().size());

    const auto caret = para->caret_metrics(caret_utf16_offset, false);
    out_geom->caret_rect = {caret.rect.x, caret.rect.y, std::max(1.0f, caret.rect.w), caret.rect.h};

    if (sel_utf16_end > sel_utf16_start) {
        const auto rects = para->selection_rects(sel_utf16_start, sel_utf16_end);
        out_geom->selection_rect_count = static_cast<uint32_t>(rects.size());
    }

    // Scrolled viewport-clamped IME candidate anchor
    float ax = node_world_bounds.x - scroll_x + out_geom->caret_rect.x;
    float ay = node_world_bounds.y - scroll_y + out_geom->caret_rect.y + out_geom->caret_rect.h;
    if (viewport_bounds.w > 2.0f && viewport_bounds.h > 2.0f) {
        ax = std::clamp(ax, viewport_bounds.x, viewport_bounds.x + viewport_bounds.w - 2.0f);
        ay = std::clamp(ay, viewport_bounds.y, viewport_bounds.y + viewport_bounds.h - 2.0f);
    }
    out_geom->ime_candidate_anchor = {ax, ay, out_geom->caret_rect.w, out_geom->caret_rect.h};
    out_geom->cache_hits = eng->env_hits;
    out_geom->cache_misses = eng->env_misses;
    return true;
}

bool kova_hit_test_inverse_transformed(
    kova_transform2d_c_t xf,
    kova_ui_rect_c_t local_bounds,
    kova_ui_rect_c_t ancestor_world_clip,
    float world_x,
    float world_y,
    float* out_local_x,
    float* out_local_y) {
    if (world_x < ancestor_world_clip.x || world_y < ancestor_world_clip.y ||
        world_x >= ancestor_world_clip.x + ancestor_world_clip.w ||
        world_y >= ancestor_world_clip.y + ancestor_world_clip.h) {
        return false;
    }
    const float det = xf.m00 * xf.m11 - xf.m01 * xf.m10;
    if (std::fabs(det) < 1e-5f) return false;
    const float dx = world_x - xf.tx;
    const float dy = world_y - xf.ty;
    const float inv_det = 1.0f / det;
    const float lx = (xf.m11 * dx - xf.m01 * dy) * inv_det;
    const float ly = (-xf.m10 * dx + xf.m00 * dy) * inv_det;
    if (lx < local_bounds.x || ly < local_bounds.y ||
        lx >= local_bounds.x + local_bounds.w || ly >= local_bounds.y + local_bounds.h) {
        return false;
    }
    if (out_local_x) *out_local_x = lx;
    if (out_local_y) *out_local_y = ly;
    return true;
}

} // extern "C"
