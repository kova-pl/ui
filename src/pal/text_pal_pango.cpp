#include "kova/pal/kova_render_pal.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include <pango/pangocairo.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
extern "C" {
uint32_t kova_uax_codepoint_props(uint32_t cp);
uint8_t kova_uax_segment_u16(const uint16_t* u16_ptr, uint32_t u16_len, uint8_t* out_gbrk, uint8_t* out_lbrk,
                             uint8_t* out_bidi_lv, uint8_t* out_orig_bidi);
void kova_uax_reorder_line_visual(const uint8_t* para_levels, const uint8_t* orig_bidi, uint8_t para_level,
                                  uint32_t line_u16_start, uint32_t line_u16_end, const uint32_t* cluster_u16_starts,
                                  uint32_t cluster_count, uint8_t* out_cluster_levels, int32_t* out_visual_order);
}
namespace { constexpr float kPS = PANGO_SCALE;
struct SpanIn { uint32_t s = 0, e = 0, tok = 0; float sz = 14.f; uint32_t wt = 400, fl = 0; };
struct BoxIn { uint32_t off = 0; float w = 0, asc = 0, desc = 0; }; struct Seg { uint32_t bs, be, u16s, u16e, span, box; };
struct Clus { uint32_t bs, be, u16s, u16e, span, box; bool nl, sp, brk; }; constexpr uint32_t kNo = UINT32_MAX;
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline float rdf(const uint8_t* p) { return std::bit_cast<float>(rd32(p)); }
inline void wr32(std::vector<uint8_t>& b, uint32_t v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + 4); }
inline void wrf(std::vector<uint8_t>& b, float v) { wr32(b, std::bit_cast<uint32_t>(v)); }
bool next_u8_cp(const uint8_t* s, size_t len, size_t& i, uint32_t& cp) {
    if (i >= len) return false;
    const uint8_t b0 = s[i++]; if (b0 < 0x80u) { cp = b0; return true; }
    if ((b0 & 0xe0u) == 0xc0u && i < len && (s[i] & 0xc0u) == 0x80u) {
        cp = ((uint32_t(b0 & 0x1fu) << 6) | uint32_t(s[i++] & 0x3fu)); return cp >= 0x80u; }
    if ((b0 & 0xf0u) == 0xe0u && i + 1 < len && (s[i] & 0xc0u) == 0x80u && (s[i + 1] & 0xc0u) == 0x80u) {
        cp = (uint32_t(b0 & 0x0fu) << 12) | (uint32_t(s[i] & 0x3fu) << 6) | uint32_t(s[i + 1] & 0x3fu); i += 2;
        return cp >= 0x800u && !(cp >= 0xd800u && cp <= 0xdfffu); }
    if ((b0 & 0xf8u) == 0xf0u && i + 2 < len && (s[i] & 0xc0u) == 0x80u && (s[i + 1] & 0xc0u) == 0x80u && (s[i + 2] & 0xc0u) == 0x80u) {
        cp = (uint32_t(b0 & 0x07u) << 18) | (uint32_t(s[i] & 0x3fu) << 12) | (uint32_t(s[i + 1] & 0x3fu) << 6) | uint32_t(s[i + 2] & 0x3fu);
        i += 3; return cp >= 0x10000u && cp <= 0x10ffffu; }
    return false; }
int pu(float v) { return std::isfinite(v) ? static_cast<int>(std::clamp(double{v} * kPS, -double{G_MAXINT}, double{G_MAXINT})) : 0; }
std::atomic<int32_t> g_test_fail_copy_pod_after{-1};
std::atomic<bool> g_test_fail_font_create{false};
struct TlsPango { PangoFontMap* fm = nullptr; cairo_surface_t* surf = nullptr; cairo_t* cr = nullptr;
    ~TlsPango() { if (cr) cairo_destroy(cr); if (surf) cairo_surface_destroy(surf); if (fm) g_object_unref(fm); } };
TlsPango& tl_pango() { static thread_local TlsPango t; return t; }
PangoLayout* tl_layout(PangoDirection dir = PANGO_DIRECTION_NEUTRAL) {
    if (g_test_fail_font_create.load(std::memory_order_relaxed)) return nullptr;
    auto& t = tl_pango(); if (!t.fm) t.fm = pango_cairo_font_map_new(); if (!t.fm) return nullptr;
    PangoContext* ctx = pango_font_map_create_context(t.fm); if (!ctx) return nullptr;
    pango_context_set_round_glyph_positions(ctx, FALSE); if (dir != PANGO_DIRECTION_NEUTRAL) pango_context_set_base_dir(ctx, dir);
    { char loc[64]{}; size_t loc_len = kova_pal_text_get_locale(loc, sizeof(loc));
      if (loc_len > 0 && loc_len < sizeof(loc)) pango_context_set_language(ctx, pango_language_from_string(loc)); }
    PangoLayout* lay = pango_layout_new(ctx); g_object_unref(ctx);
    if (dir != PANGO_DIRECTION_NEUTRAL) pango_layout_set_auto_dir(lay, FALSE); return lay; } cairo_t* tl_outline_cr() {
    auto& t = tl_pango(); if (!t.cr) { if (!t.surf) t.surf = cairo_recording_surface_create(CAIRO_CONTENT_ALPHA, nullptr);
        if (t.surf) { t.cr = cairo_create(t.surf); auto* opt = cairo_font_options_create(); cairo_font_options_set_hint_style(opt, CAIRO_HINT_STYLE_NONE);
            cairo_font_options_set_hint_metrics(opt, CAIRO_HINT_METRICS_OFF); cairo_set_font_options(t.cr, opt); cairo_font_options_destroy(opt); } } return t.cr; }
void add_pango_style(PangoAttrList* al, const SpanIn& s, uint32_t bs, uint32_t be) {
    auto ins = [&](PangoAttribute* a) { a->start_index = bs; a->end_index = be; pango_attr_list_insert(al, a); };
    ins(pango_attr_family_new(s.tok == 4 ? "monospace" : "sans-serif")); ins(pango_attr_size_new_absolute(pu(s.sz)));
    ins(pango_attr_weight_new(static_cast<PangoWeight>(s.wt))); if (s.fl & 1u) ins(pango_attr_style_new(PANGO_STYLE_ITALIC));
    if (s.fl & 2u) ins(pango_attr_strikethrough_new(TRUE)); if (s.fl & 4u) ins(pango_attr_font_features_new("tnum=1,kern=0")); }
void capture_path_block(cairo_t* cr, uint32_t span_idx, float ox, float oy, float xs, std::vector<uint8_t>& out) {
    cairo_path_t* path = cairo_copy_path(cr); cairo_new_path(cr);
    if (!path || path->status != CAIRO_STATUS_SUCCESS || path->num_data <= 2) { if (path) cairo_path_destroy(path); return; }
    std::vector<uint8_t> elems; uint32_t cnt = 0; for (int i = 0; i < path->num_data; i += path->data[i].header.length) {
        const auto& h = path->data[i].header;
        uint8_t verb = h.type == CAIRO_PATH_MOVE_TO ? 0 : (h.type == CAIRO_PATH_LINE_TO ? 1 : (h.type == CAIRO_PATH_CURVE_TO ? 2 : 3));
        elems.push_back(verb); for (int n = 1; n < h.length; ++n) {
            wrf(elems, ox + static_cast<float>(path->data[i + n].point.x) * xs);
            wrf(elems, oy + static_cast<float>(path->data[i + n].point.y)); } ++cnt; } cairo_path_destroy(path);
    if (cnt > 0 && span_idx != kNo) { wr32(out, span_idx); wr32(out, cnt); out.insert(out.end(), elems.begin(), elems.end()); } }
float sim_adv(std::string_view sv, uint32_t tok, float sz) { if (sv.empty()) return 0.f;
    const float u = (tok == 4u) ? (sz * 0.6f) : (sz * 0.5f); size_t off = 0; uint32_t cp = 0;
    if (!next_u8_cp(reinterpret_cast<const uint8_t*>(sv.data()), sv.size(), off, cp)) return u;
    return (kova_uax_codepoint_props(cp) & 1u) ? sz : u; }
template <class T> bool copy_pod(T*& dst, const std::vector<T>& v) {
    if (v.empty()) { dst = nullptr; return true; }
    int32_t fa = g_test_fail_copy_pod_after.load(std::memory_order_relaxed);
    if (fa >= 0) { g_test_fail_copy_pod_after.store(fa == 0 ? -1 : fa - 1, std::memory_order_relaxed); if (fa == 0) return false; }
    auto* p = static_cast<T*>(std::calloc(v.size(), sizeof(T))); if (!p) return false;
    std::memcpy(p, v.data(), v.size() * sizeof(T)); dst = p; return true; }
bool publish_shaped(kova_pal_shaped_paragraph_c_t* out, float bw, float bh, const std::vector<kova_pal_line_metrics_c_t>& lines,
                    const std::vector<kova_pal_cluster_cell_c_t>& cells, const std::vector<kova_ui_rect_c_t>& boxes, const std::vector<uint8_t>& outlines) {
    if (lines.size() > UINT32_MAX || cells.size() > UINT32_MAX || boxes.size() > UINT32_MAX || outlines.size() > UINT32_MAX ||
        !copy_pod(out->lines, lines) || !copy_pod(out->cells, cells) || !copy_pod(out->boxes, boxes) || !copy_pod(out->outline_bytes, outlines)) {
        kova_pal_shaped_paragraph_free(out); return false; }
    out->bounds_w = bw; out->bounds_h = bh; out->line_count = uint32_t(lines.size()); out->cell_count = uint32_t(cells.size());
    out->box_count = uint32_t(boxes.size()); out->outline_byte_len = uint32_t(outlines.size()); return true; }
} // namespace
extern "C" { void kova_pal_shaped_paragraph_free(kova_pal_shaped_paragraph_c_t* s) { if (!s) return;
    std::free(s->lines); std::free(s->cells); std::free(s->boxes); std::free(s->outline_bytes); std::memset(s, 0, sizeof(*s)); }
void kova_pal_text_test_fail_alloc_after(int32_t countdown) {
    g_test_fail_copy_pod_after.store(countdown, std::memory_order_relaxed);
}
void kova_pal_text_test_fail_font_create(uint32_t enable) {
    g_test_fail_font_create.store(enable != 0, std::memory_order_relaxed);
}
bool kova_pal_shape_paragraph(const uint8_t* utf8_raw, size_t utf8_len, const uint8_t* spans_le, size_t span_cnt,
    const uint8_t* boxes_le, size_t box_cnt, float max_w, uint32_t deterministic, kova_pal_shaped_paragraph_c_t* out) {
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));
    if ((utf8_len && !utf8_raw) || (span_cnt && !spans_le) || (box_cnt && !boxes_le) || utf8_len > INT32_MAX || std::isnan(max_w) || max_w < 0.f) return false;
    std::vector<SpanIn> spans(span_cnt);
    for (size_t i = 0; i < span_cnt; ++i) { const uint8_t* p = spans_le + i * 24;
        spans[i] = {rd32(p), rd32(p + 4), rd32(p + 8), rdf(p + 12), rd32(p + 16), rd32(p + 20)};
        if (!std::isfinite(spans[i].sz) || spans[i].sz <= 0.f) return false; } std::vector<BoxIn> boxes(box_cnt);
    for (size_t i = 0; i < box_cnt; ++i) { const uint8_t* p = boxes_le + i * 16;
        boxes[i] = {rd32(p), rdf(p + 4), rdf(p + 8), rdf(p + 12)};
        if (!std::isfinite(boxes[i].w) || !std::isfinite(boxes[i].asc) || !std::isfinite(boxes[i].desc) || boxes[i].w < 0.f || boxes[i].asc < 0.f || boxes[i].desc < 0.f) return false; }
    auto style_of = [&](uint32_t idx) -> SpanIn { return idx < spans.size() ? spans[idx] : SpanIn{}; };
    struct Pos { uint32_t byte, span, box; }; std::string u8; std::u16string u16; std::vector<Pos> pos; std::vector<uint32_t> orig_off;
    uint32_t orig = 0, si = 0, bi = 0, off = 0; auto append = [&](uint32_t cp, const char* b, size_t bl, uint32_t st, uint32_t bx) {
        Pos ps{static_cast<uint32_t>(u8.size()), st, bx}; u8.append(b, bl); pos.push_back(ps); orig_off.push_back(orig);
        if (cp <= 0xffffu) u16.push_back(static_cast<char16_t>(cp));
        else { cp -= 0x10000u; u16.push_back(char16_t(0xd800u + (cp >> 10))); u16.push_back(char16_t(0xdc00u + (cp & 0x3ffu))); pos.push_back(ps); orig_off.push_back(orig + 1); }
    }; while (true) { while (si < spans.size() && spans[si].e <= off) ++si;
        const uint32_t st = (si < spans.size() && spans[si].s <= off) ? si : kNo;
        while (bi < boxes.size() && boxes[bi].off == off) { append(0xfffcu, "\xef\xbf\xbc", 3, st, bi); ++bi; }
        if (off == utf8_len) break; size_t next_off = off; uint32_t cp = 0;
        if (!next_u8_cp(utf8_raw, utf8_len, next_off, cp)) return false; const size_t bl = next_off - off;
        append(cp, reinterpret_cast<const char*>(utf8_raw + off), bl, st, kNo);
        orig += (cp > 0xffffu) ? 2u : 1u; off = static_cast<uint32_t>(next_off); }
    pos.push_back({static_cast<uint32_t>(u8.size()), kNo, kNo}); orig_off.push_back(orig); std::vector<Seg> segs;
    for (uint32_t s = 0; s < u16.size();) { const auto ps = pos[s]; uint32_t e = s + 1;
        if (ps.box == kNo) while (e < u16.size() && pos[e].box == kNo && pos[e].span == ps.span) ++e;
        segs.push_back({ps.byte, pos[e].byte, s, e, ps.span, ps.box}); s = e; }
    const uint32_t n16 = static_cast<uint32_t>(u16.size());
    std::vector<uint8_t> gbrk(n16 + 1, 0), lbrk(n16 + 1, 0);
    std::vector<uint8_t> para_lv(deterministic && n16 ? n16 : 1, 0), orig_bidi(deterministic && n16 ? n16 : 1, 0);
    const uint8_t para_level = kova_uax_segment_u16(
        reinterpret_cast<const uint16_t*>(u16.data()), n16, gbrk.data(), lbrk.data(),
        deterministic ? para_lv.data() : nullptr, deterministic ? orig_bidi.data() : nullptr);
    std::vector<Clus> clus; clus.reserve(n16); uint32_t cs = 0;
    for (uint32_t e = 1; e <= n16; ++e) { if (!gbrk[e]) continue; do {
            uint32_t nx = cs + 1; if (pos[cs].box == kNo) while (nx < e && pos[nx].box == kNo) ++nx;
            const auto ps = pos[cs]; const char16_t ch = u16[cs];
            const bool nl = ch == u'\n' || ch == u'\r' || ch == u'\v' || ch == u'\f' ||
                            ch == u'\u0085' || ch == u'\u2028' || ch == u'\u2029' || (ch >= 0x1cu && ch <= 0x1eu);
            clus.push_back({ps.byte, pos[nx].byte, cs, nx, ps.span, ps.box, nl, ch == u' ' || ch == u'\u200b', lbrk[cs] != 0}); cs = nx;
        } while (cs < e); }
    std::vector<kova_pal_line_metrics_c_t> lines; std::vector<kova_pal_cluster_cell_c_t> cells;
    std::vector<kova_ui_rect_c_t> box_rects(boxes.size()); std::vector<uint8_t> outlines; float bw = 0.f, bh = 0.f;
    auto add_cell = [&](const Clus& c, float lead, float trail, float asc, float desc) {
        const uint32_t li = static_cast<uint32_t>(lines.size() - 1); if (c.box != kNo) {
            const auto& b = boxes[c.box]; asc = b.asc; desc = b.desc;
            box_rects[c.box] = {std::min(lead, trail), lines.back().baseline - b.asc, b.w, b.asc + b.desc}; }
        cells.push_back({orig_off[c.u16s], orig_off[c.u16e], li, lead, trail, asc, desc}); }; if (!deterministic) {
        PangoLayout* lay = tl_layout(); if (!lay) return false; cairo_t* cr = tl_outline_cr(); if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) { g_object_unref(lay); return false; } PangoAttrList* al = pango_attr_list_new();
        pango_layout_set_text(lay, u8.data(), static_cast<int>(u8.size()));
        pango_layout_set_width(lay, std::isfinite(max_w) ? pu(max_w) : -1); pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR);
        for (const auto& sg : segs) { add_pango_style(al, style_of(sg.span), sg.bs, sg.be); if (sg.box != kNo) {
                const auto& b = boxes[sg.box]; PangoRectangle r{0, -pu(b.asc), pu(b.w), pu(b.asc + b.desc)}, emp{};
                auto* sh = pango_attr_shape_new(&emp, &r); sh->start_index = sg.bs; sh->end_index = sg.be; pango_attr_list_insert(al, sh);
            } } pango_layout_set_attributes(lay, al); pango_attr_list_unref(al);
        PangoLayoutIter* it = pango_layout_get_iter(lay); size_t ci = 0; PangoLayoutLine* prev = nullptr; do {
            auto* ln = pango_layout_iter_get_line_readonly(it); const float base = pango_layout_iter_get_baseline(it) / kPS;
            if (ln != prev) { prev = ln; PangoRectangle lr{}; pango_layout_iter_get_line_extents(it, nullptr, &lr);
                uint32_t s16 = ci < clus.size() ? orig_off[clus[ci].u16s] : orig;
                lines.push_back({s16, s16, base, base - lr.y / kPS, std::max(0.f, (lr.y + lr.height) / kPS - base), lr.width / kPS});
                while (ci < clus.size() && clus[ci].bs < static_cast<uint32_t>(ln->start_index + ln->length)) { if (!clus[ci].nl) {
                        PangoRectangle cr_box{}; pango_layout_index_to_pos(lay, static_cast<int>(clus[ci].bs), &cr_box);
                        add_cell(clus[ci], cr_box.x / kPS, (cr_box.x + cr_box.width) / kPS,
                                 std::max(0.f, base - cr_box.y / kPS), std::max(0.f, (cr_box.y + cr_box.height) / kPS - base));
                        lines.back().utf16_end = orig_off[clus[ci].u16e]; } ++ci; }
                if (ci < clus.size() && clus[ci].nl && clus[ci].bs == static_cast<uint32_t>(ln->start_index + ln->length)) ++ci;
                bw = std::max(bw, lr.width / kPS); bh = (lr.y + lr.height) / kPS; } auto* run = pango_layout_iter_get_run_readonly(it);
            if (!run || !run->item->analysis.font) continue;
            auto sgit = std::upper_bound(segs.begin(), segs.end(), run->item->offset, [](int o, const Seg& v) { return o < static_cast<int>(v.be); });
            if (sgit == segs.end() || sgit->box != kNo) continue;
            PangoRectangle lgr{}; pango_layout_iter_get_run_extents(it, nullptr, &lgr);
            cairo_move_to(cr, lgr.x / kPS, base); pango_cairo_glyph_string_path(cr, run->item->analysis.font, run->glyphs);
            if (style_of(sgit->span).fl & 2u) { auto* m = pango_font_get_metrics(run->item->analysis.font, nullptr);
                cairo_rectangle(cr, lgr.x / kPS, base - pango_font_metrics_get_strikethrough_position(m) / kPS, lgr.width / kPS, pango_font_metrics_get_strikethrough_thickness(m) / kPS);
                pango_font_metrics_unref(m); } capture_path_block(cr, sgit->span, 0.f, 0.f, 1.f, outlines);
        } while (pango_layout_iter_next_run(it)); pango_layout_iter_free(it); g_object_unref(lay); } else {
        if (g_test_fail_font_create.load(std::memory_order_relaxed)) return false; cairo_t* cr = tl_outline_cr(); if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) return false;
        struct CM { float adv, asc, desc; uint32_t sb, se; }; std::vector<CM> cms; size_t sgi = 0; for (const auto& c : clus) {
            if (c.box != kNo) cms.push_back({boxes[c.box].w, boxes[c.box].asc, boxes[c.box].desc, 0, 0}); else {
                const auto st = style_of(c.span); float adv = sim_adv(std::string_view(u8).substr(c.bs, c.be - c.bs), st.tok, st.sz);
                while (sgi < segs.size() && segs[sgi].be <= c.bs) ++sgi; size_t ei = sgi; float msz = st.sz;
                for (; ei < segs.size() && segs[ei].bs < c.be; ++ei) msz = std::max(msz, style_of(segs[ei].span).sz);
                cms.push_back({adv, msz * 0.9f, msz * 0.3f, static_cast<uint32_t>(sgi), static_cast<uint32_t>(ei)}); } }
        auto emit_line = [&](size_t f, size_t e, uint32_t e_off, float lw) { float asc = 0, desc = 0;
            for (size_t i = f; i < e; ++i) { asc = std::max(asc, cms[i].asc); desc = std::max(desc, cms[i].desc); }
            if (f == e) { auto st = style_of(f < clus.size() ? clus[f].span : kNo); asc = st.sz * 0.9f; desc = st.sz * 0.3f; }
            const uint32_t s_off = f < clus.size() ? orig_off[clus[f].u16s] : orig;
            const float base = bh + asc; lines.push_back({s_off, e_off, base, asc, desc, lw}); bw = std::max(bw, lw); bh += asc + desc;
            if (f == e) return; const uint32_t ls16 = clus[f].u16s, le16 = clus[e - 1].u16e;
            const size_t n = e - f; std::vector<uint32_t> cstarts(n);
            for (size_t i = f; i < e; ++i) cstarts[i - f] = clus[i].u16s;
            std::vector<uint8_t> lv(n, para_level); std::vector<int32_t> vo(n, 0); std::vector<float> lefts(n);
            kova_uax_reorder_line_visual(para_lv.data(), orig_bidi.data(), para_level, ls16, le16,
                                         cstarts.data(), static_cast<uint32_t>(n), lv.data(), vo.data());
            size_t ve = e; while (ve > f && clus[ve - 1].sp) --ve;
            float x = 0.f; if (ve != f) for (int32_t lg : vo) { if (f + lg < ve) break; x -= cms[f + lg].adv; }
            for (int32_t lg : vo) {
                const size_t i = f + static_cast<size_t>(lg); lefts[lg] = x; const bool rtl = (lv[lg] & 1) != 0;
                const auto& cm = cms[i]; const auto& c = clus[i]; if (cm.adv > 0.f && cm.se > cm.sb) {
                    PangoLayout* gl = tl_layout(rtl ? PANGO_DIRECTION_RTL : PANGO_DIRECTION_LTR); if (!gl) { x += cm.adv; continue; }
                    PangoAttrList* al = pango_attr_list_new(); if (cm.se - cm.sb == 1) {
                        add_pango_style(al, style_of(c.span), 0, c.be - c.bs);
                        pango_layout_set_text(gl, u8.data() + c.bs, static_cast<int>(c.be - c.bs));
                        pango_layout_set_attributes(gl, al); int pw = 0; pango_layout_get_size(gl, &pw, nullptr); if (pw > 0) {
                            cairo_move_to(cr, 0, -pango_layout_get_baseline(gl) / kPS); pango_cairo_layout_path(cr, gl);
                            capture_path_block(cr, c.span, x, base, cm.adv / (pw / kPS), outlines); } } else {
                        std::string gt; std::vector<uint32_t> ends; for (uint32_t k = cm.sb; k < cm.se; ++k) {
                            const uint32_t s0 = static_cast<uint32_t>(gt.size()), fr = std::max(c.bs, segs[k].bs), to = std::min(c.be, segs[k].be);
                            gt.append(u8, fr, to - fr); if (to != c.be) gt += "\xcd\x8f";
                            const uint32_t e0 = static_cast<uint32_t>(gt.size()); ends.push_back(e0);
                            add_pango_style(al, style_of(segs[k].span), s0, e0);
                            auto* mk = pango_attr_foreground_new(segs[k].span & 0xffff, segs[k].span >> 16, 0); mk->start_index = s0; mk->end_index = e0; pango_attr_list_insert(al, mk);
                        } pango_layout_set_text(gl, gt.data(), static_cast<int>(gt.size())); pango_layout_set_attributes(gl, al);
                        int pw = 0; pango_layout_get_size(gl, &pw, nullptr); if (pw > 0) {
                            PangoLayoutIter* it = pango_layout_get_iter(gl); do {
                                auto* run = pango_layout_iter_get_run_readonly(it); if (!run || !run->item->analysis.font) continue;
                                if (run->item->offset < 0) continue; auto eit = std::upper_bound(ends.begin(), ends.end(), static_cast<uint32_t>(run->item->offset));
                                if (eit == ends.end()) continue; const uint32_t sp = segs[cm.sb + (eit - ends.begin())].span;
                                PangoRectangle ink{}, lg_r{}; pango_layout_iter_get_run_extents(it, &ink, &lg_r); float rx = lg_r.x / kPS;
                                if (lg_r.width == 0 && ink.width > 0 && (ink.x >= pw || ink.x + ink.width <= 0)) rx += (pw * 0.5f - (ink.x + ink.width * 0.5f)) / kPS;
                                cairo_move_to(cr, rx, 0); pango_cairo_glyph_string_path(cr, run->item->analysis.font, run->glyphs);
                                capture_path_block(cr, sp, x, base, cm.adv / (pw / kPS), outlines);
                            } while (pango_layout_iter_next_run(it)); pango_layout_iter_free(it); } }
                    pango_attr_list_unref(al); g_object_unref(gl); } x += cm.adv; } for (size_t i = f; i < e; ++i) {
                const float l = lefts[i - f], r = l + cms[i].adv; const bool rtl = (lv[i - f] & 1) != 0;
                add_cell(clus[i], rtl ? r : l, rtl ? l : r, cms[i].asc, cms[i].desc); } };
        auto cstart = [&](size_t idx) { return idx == clus.size() ? orig : orig_off[clus[idx].u16s]; };
        auto wrap_range = [&](size_t f, size_t e) { if (f == e) emit_line(f, e, cstart(e), 0.f); while (f < e) {
                float x = 0, vis = 0, bw0 = 0; size_t cur = f, lb0 = f; for (; cur < e; ++cur) {
                    if (cur > f && clus[cur].brk && vis <= max_w) { lb0 = cur; bw0 = vis; }
                    const float nx = x + cms[cur].adv; if (cur > f && !clus[cur].sp && nx > max_w) break;
                    x = nx; if (!clus[cur].sp) vis = x; } const bool sb = cur < e && lb0 > f; const size_t lim = sb ? lb0 : cur;
                emit_line(f, lim, cstart(lim), sb ? bw0 : vis); f = lim; } }; size_t f = 0;
        for (size_t i = 0; i < clus.size(); ++i) if (clus[i].nl) { wrap_range(f, i); f = i + 1; } wrap_range(f, clus.size());
    }
    return publish_shaped(out, bw, bh, lines, cells, box_rects, outlines); } bool kova_pal_measure_canvas_text(const uint8_t* utf8, size_t utf8_len, const uint8_t* fam_u8, size_t fam_len,
    float font_size, uint32_t tabular_nums, float* out_w, float* out_asc, float* out_desc) {
    if (!out_w || !out_asc || !out_desc || (utf8_len && !utf8) || (fam_len && !fam_u8) ||
        utf8_len > INT32_MAX || fam_len > INT32_MAX || !std::isfinite(font_size) || font_size <= 0.f) return false;
    for (size_t i = 0; i < utf8_len;) { uint32_t cp = 0; if (!next_u8_cp(utf8, utf8_len, i, cp)) return false; }
    for (size_t i = 0; i < fam_len;) { uint32_t cp = 0; if (!next_u8_cp(fam_u8, fam_len, i, cp)) return false; }
    PangoLayout* lay = tl_layout(); if (!lay) return false;
    auto* desc = pango_font_description_new(); if (!desc) { g_object_unref(lay); return false; }
    std::string fam(reinterpret_cast<const char*>(fam_u8 ? fam_u8 : reinterpret_cast<const uint8_t*>("")), fam_len);
    pango_font_description_set_family(desc, fam.empty() ? "sans-serif" : fam.c_str());
    pango_font_description_set_absolute_size(desc, pu(font_size));
    pango_layout_set_font_description(lay, desc); pango_font_description_free(desc); pango_layout_set_single_paragraph_mode(lay, TRUE);
    pango_layout_set_text(lay, utf8 ? reinterpret_cast<const char*>(utf8) : "", static_cast<int>(utf8_len)); if (tabular_nums) {
        auto* al = pango_attr_list_new(); pango_attr_list_insert(al, pango_attr_font_features_new("tnum=1"));
        pango_layout_set_attributes(lay, al); pango_attr_list_unref(al); } int w = 0, h = 0; pango_layout_get_size(lay, &w, &h);
    double extra = 0.0; if (tabular_nums && utf8_len > 0) { PangoLayoutIter* it = pango_layout_get_iter(lay); do {
            const auto* run = pango_layout_iter_get_run_readonly(it); if (!run) continue; int dw = -1;
            for (int i = 0; i < run->glyphs->num_glyphs; ++i) { const auto& g = run->glyphs->glyphs[i];
                const size_t o = size_t(run->item->offset) + run->glyphs->log_clusters[i];
                if (!g.attr.is_cluster_start || o >= utf8_len || utf8[o] < '0' || utf8[o] > '9') continue; if (dw < 0) {
                    auto* gs = pango_glyph_string_new(); dw = 0;
                    for (char d = '0'; d <= '9'; ++d) { pango_shape(&d, 1, &run->item->analysis, gs); dw = std::max(dw, pango_glyph_string_get_width(gs)); }
                    pango_glyph_string_free(gs); } extra += (dw - g.geometry.width); } } while (pango_layout_iter_next_run(it));
        pango_layout_iter_free(it); } const float base = pango_layout_get_baseline(lay) / kPS;
    *out_w = static_cast<float>((w + extra) / kPS); *out_asc = base; *out_desc = std::max(0.f, h / kPS - base); g_object_unref(lay);
    return true; } } // extern "C"
#endif
