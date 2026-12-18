#include "kova/pal/kova_render_pal.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include <pango/pangocairo.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <vector>
namespace { constexpr double kPi = std::numbers::pi; struct Color4 { double r = 0, g = 0, b = 0, a = 1; };
struct Shadow4 { Color4 c{0, 0, 0, 0}; double dx = 0, dy = 0, blur = 0; };
struct Paint { Color4 c{0, 0, 0, 1}; std::shared_ptr<cairo_pattern_t> grad; cairo_matrix_t grad_m{}; };
struct ReplayState { Paint fill, stroke; Shadow4 shadow; cairo_matrix_t m{1, 0, 0, 1, 0, 0}; bool valid = true; };
struct Cursor { double cx = 0, cy = 0, sx = 0, sy = 0; bool has_c = false, has_s = false; };
inline bool rd_u32(const uint8_t*& p, const uint8_t* end, uint32_t& out) { if (static_cast<size_t>(end - p) < 4) return false;
    std::memcpy(&out, p, 4); p += 4; return true; } inline Color4 clamp_c(const double* v) {
    return {std::clamp(v[0], 0., 1.), std::clamp(v[1], 0., 1.), std::clamp(v[2], 0., 1.), std::clamp(v[3], 0., 1.)}; }
void track_c(cairo_t* cr, Cursor& cur, double x, double y) {
    cairo_matrix_t m; cairo_get_matrix(cr, &m); cairo_matrix_transform_point(&m, &x, &y); cur.cx = x; cur.cy = y; cur.has_c = true; }
void track_m(cairo_t* cr, Cursor& cur, double x, double y) {
    track_c(cr, cur, x, y); cur.sx = cur.cx; cur.sy = cur.cy; cur.has_s = true; }
bool cur_user(cairo_t* cr, const Cursor& cur, double& x, double& y) {
    if (cur.has_c) { x = cur.cx; y = cur.cy; cairo_device_to_user(cr, &x, &y); return true; }
    if (!cairo_has_current_point(cr)) return false; cairo_get_current_point(cr, &x, &y); return true; }
void apply_mul(cairo_t* cr, ReplayState& st, const cairo_matrix_t& adj) {
    cairo_matrix_multiply(&st.m, &adj, &st.m); cairo_matrix_t inv = st.m;
    st.valid = cairo_matrix_invert(&inv) == CAIRO_STATUS_SUCCESS && std::isfinite(inv.xx) && std::isfinite(inv.yy);
    if (st.valid) cairo_set_matrix(cr, &st.m); else cairo_identity_matrix(cr); } void set_paint(cairo_t* cr, const Paint& pt) {
    if (!pt.grad) { cairo_set_source_rgba(cr, pt.c.r, pt.c.g, pt.c.b, pt.c.a); return; }
    cairo_matrix_t cur; cairo_get_matrix(cr, &cur);
    cairo_set_matrix(cr, &pt.grad_m); cairo_set_source(cr, pt.grad.get()); cairo_set_matrix(cr, &cur); }
void emit_draw(cairo_t* cr, bool stroke, const Paint& pt, const Shadow4& sh, const cairo_pattern_t* bmp_pat = nullptr, const cairo_matrix_t* bmp_m = nullptr) {
    auto do_op = [&] { if (stroke) cairo_stroke_preserve(cr); else cairo_fill_preserve(cr); };
    if (sh.c.a > 0.0 && (sh.dx != 0.0 || sh.dy != 0.0 || sh.blur > 0.0)) {
        cairo_save(cr); cairo_identity_matrix(cr); cairo_translate(cr, sh.dx, sh.dy);
        cairo_set_source_rgba(cr, sh.c.r, sh.c.g, sh.c.b, sh.c.a * (sh.blur > 0 ? 0.6 : 1.0)); do_op(); cairo_restore(cr); }
    if (bmp_pat && bmp_m) { cairo_matrix_t cur; cairo_get_matrix(cr, &cur);
        cairo_set_matrix(cr, bmp_m); cairo_set_source(cr, const_cast<cairo_pattern_t*>(bmp_pat)); cairo_set_matrix(cr, &cur);
    } else set_paint(cr, pt); do_op(); }
void unpremul_to_rgba(const uint8_t* bgra, int src_stride, uint8_t* rgba, uint32_t dst_stride, int x0, int y0, int x1, int y1) {
    for (int y = y0; y < y1; ++y) { const auto* srow = reinterpret_cast<const uint32_t*>(bgra + size_t(y) * src_stride);
        uint8_t* drow = rgba + size_t(y) * dst_stride; for (int x = x0; x < x1; ++x) { const uint32_t px = srow[x], a = px >> 24;
            uint8_t* d = drow + size_t(x) * 4u; if (a == 0) { d[0] = d[1] = d[2] = d[3] = 0; }
            else if (a == 255) { d[0] = (px >> 16) & 0xff; d[1] = (px >> 8) & 0xff; d[2] = px & 0xff; d[3] = 255; } else {
                d[0] = uint8_t(std::min(255u, (((px >> 16) & 0xffu) * 255u + a / 2u) / a));
                d[1] = uint8_t(std::min(255u, (((px >> 8) & 0xffu) * 255u + a / 2u) / a));
                d[2] = uint8_t(std::min(255u, ((px & 0xffu) * 255u + a / 2u) / a)); d[3] = uint8_t(a); } } } }
void premul_from_rgba(const uint8_t* rgba, uint32_t src_stride, uint8_t* bgra, int dst_stride, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y) { const uint8_t* srow = rgba + size_t(y) * src_stride;
        auto* drow = reinterpret_cast<uint32_t*>(bgra + size_t(y) * dst_stride); for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* s = srow + size_t(x) * 4u; const uint32_t a = s[3]; if (a == 0) drow[x] = 0;
            else if (a == 255) drow[x] = 0xff000000u | (uint32_t(s[0]) << 16) | (uint32_t(s[1]) << 8) | uint32_t(s[2]);
            else drow[x] = (a << 24) | (((uint32_t(s[0]) * a + 127u) / 255u) << 16) | (((uint32_t(s[1]) * a + 127u) / 255u) << 8) | ((uint32_t(s[2]) * a + 127u) / 255u);
        } } } } // namespace
extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || !width || !height || width > uint32_t(INT32_MAX) || height > uint32_t(INT32_MAX) || width > stride / 4u || (!tape_bytes && tape_len > 0) || (!clip_rects && clip_count > 0)) return false;
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(width), int(height));
    const int cstride = surf ? cairo_image_surface_get_stride(surf) : 0; uint8_t* cdata = surf ? cairo_image_surface_get_data(surf) : nullptr;
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS || !cdata || cstride < 0 || uint32_t(cstride) < width * 4u) { if (surf) cairo_surface_destroy(surf); return false; }
    premul_from_rgba(rgba, stride, cdata, cstride, width, height); cairo_surface_mark_dirty(surf);
    cairo_t* cr = cairo_create(surf); if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) { if (cr) cairo_destroy(cr); cairo_surface_destroy(surf); return false; } cairo_set_tolerance(cr, 0.01); if (clip_rects && clip_count > 0) { cairo_new_path(cr);
        for (size_t i = 0; i < clip_count; ++i) cairo_rectangle(cr, clip_rects[i].x, clip_rects[i].y, clip_rects[i].w, clip_rects[i].h);
        cairo_clip(cr); }
    if (clear_clips) { cairo_save(cr); cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR); cairo_paint(cr); cairo_restore(cr); }
    ReplayState st; Cursor cur; cairo_get_matrix(cr, &st.m); cairo_set_line_width(cr, 1.0); std::vector<ReplayState> stack;
    struct MaskFrame { ReplayState saved; Paint pt; size_t depth; }; std::vector<MaskFrame> masks; Paint* active_grad = nullptr;
    const uint8_t* p = tape_bytes; const uint8_t* end = tape_bytes + tape_len; bool ok = true; while (p < end && ok) {
        uint32_t hdr = 0; if (!rd_u32(p, end, hdr)) { ok = false; break; }
        const uint8_t op = hdr & 0xffu, argc = (hdr >> 8) & 0xffu, amask = (hdr >> 16) & 0xffu, fl = (hdr >> 24) & 0xffu;
        if (argc > 7 || size_t(end - p) < size_t(argc) * 4u) { ok = false; break; } double v[7]{}; for (uint8_t i = 0; i < argc; ++i) {
            uint32_t w = 0; rd_u32(p, end, w); if (amask & (1u << i)) {
                if (w == 0 || w > slot_count || !std::isfinite(anim_slots[w - 1])) { ok = false; break; } v[i] = anim_slots[w - 1];
            } else v[i] = std::bit_cast<float>(w); } if (!ok) break; if (op != 21) active_grad = nullptr;
        if (op >= 1 && op <= 9 && !st.valid && op != 9) continue; cairo_matrix_t adj; switch (op) {
        case 0: cairo_new_path(cr); cur = {}; break; case 1: cairo_move_to(cr, v[0], v[1]); track_m(cr, cur, v[0], v[1]); break;
        case 2: cairo_line_to(cr, v[0], v[1]); track_c(cr, cur, v[0], v[1]); break; case 3: {
            double x = v[0], y = v[1]; if (!cur_user(cr, cur, x, y)) { cairo_move_to(cr, v[0], v[1]); track_m(cr, cur, v[0], v[1]); }
            cairo_curve_to(cr, x + (v[0] - x) * (2. / 3), y + (v[1] - y) * (2. / 3), v[2] + (v[0] - v[2]) * (2. / 3), v[3] + (v[1] - v[3]) * (2. / 3), v[2], v[3]);
            track_c(cr, cur, v[2], v[3]); break; }
        case 4: if (!cur.has_c) track_m(cr, cur, v[0], v[1]); cairo_curve_to(cr, v[0], v[1], v[2], v[3], v[4], v[5]); track_c(cr, cur, v[4], v[5]); break;
        case 5: {
            double x0, y0; if (!cur_user(cr, cur, x0, y0)) { cairo_move_to(cr, v[0], v[1]); track_m(cr, cur, v[0], v[1]); break; }
            double ux = x0 - v[0], uy = y0 - v[1], vx = v[2] - v[0], vy = v[3] - v[1];
            double ul = std::hypot(ux, uy), vl = std::hypot(vx, vy);
            if (ul == 0 || vl == 0 || v[4] <= 0) { cairo_line_to(cr, v[0], v[1]); track_c(cr, cur, v[0], v[1]); break; }
            ux /= ul; uy /= ul; vx /= vl; vy /= vl; const double crx = ux * vy - uy * vx;
            if (std::abs(crx) < 1e-12) { cairo_line_to(cr, v[0], v[1]); track_c(cr, cur, v[0], v[1]); break; }
            const double dist = v[4] * (1 + ux * vx + uy * vy) / std::abs(crx), dir = std::copysign(1., crx);
            const double cx = v[0] + ux * dist - dir * uy * v[4], cy = v[1] + uy * dist + dir * ux * v[4];
            const double a0 = std::atan2(-dir * ux, dir * uy), a1 = std::atan2(dir * vx, -dir * vy);
            if (crx < 0) cairo_arc(cr, cx, cy, v[4], a0, a1); else cairo_arc_negative(cr, cx, cy, v[4], a0, a1);
            track_c(cr, cur, cx + v[4] * std::cos(a1), cy + v[4] * std::sin(a1)); break; } case 6: {
            double x1 = 0, y1 = 0; cur_user(cr, cur, x1, y1); double rx = std::abs(v[0]), ry = std::abs(v[1]);
            if (x1 == v[5] && y1 == v[6]) break;
            if (rx == 0 || ry == 0) { cairo_line_to(cr, v[5], v[6]); track_c(cr, cur, v[5], v[6]); break; }
            double cs = std::cos(v[2]), sn = std::sin(v[2]), dx = (x1 - v[5]) * .5, dy = (y1 - v[6]) * .5;
            double x = (cs * dx + sn * dy) / rx, y = (-sn * dx + cs * dy) / ry, l = std::hypot(x, y);
            if (l > 1) { rx *= l; ry *= l; x /= l; y /= l; l = 1; }
            double dir = ((v[3] != 0) == (v[4] != 0)) ? -1. : 1., f = dir * std::sqrt(std::max(0., 1 - l * l));
            double u = f * (y / l), w = -f * (x / l), cx = cs * rx * u - sn * ry * w + (x1 + v[5]) * .5, cy = sn * rx * u + cs * ry * w + (y1 + v[6]) * .5;
            cairo_save(cr); cairo_translate(cr, cx, cy); cairo_rotate(cr, v[2]); cairo_scale(cr, rx, ry);
            if (v[4] != 0) cairo_arc(cr, 0, 0, 1, std::atan2(y - w, x - u), std::atan2(-y - w, -x - u));
            else cairo_arc_negative(cr, 0, 0, 1, std::atan2(y - w, x - u), std::atan2(-y - w, -x - u));
            cairo_restore(cr); track_c(cr, cur, v[5], v[6]); break; }
        case 7: cairo_rectangle(cr, v[0], v[1], v[2], v[3]); track_m(cr, cur, v[0], v[1]); break; case 8: {
            double r = std::clamp(v[4], 0., std::min(std::abs(v[2]), std::abs(v[3])) * .5);
            if (r == 0) { cairo_rectangle(cr, v[0], v[1], v[2], v[3]); track_m(cr, cur, v[0], v[1]); } else {
                double sx = std::copysign(1., v[2]), sy = std::copysign(1., v[3]), aw = std::abs(v[2]), ah = std::abs(v[3]);
                cairo_save(cr); cairo_translate(cr, v[0], v[1]); cairo_scale(cr, sx, sy); cairo_new_sub_path(cr);
                cairo_arc(cr, aw - r, r, r, -kPi / 2, 0); cairo_arc(cr, aw - r, ah - r, r, 0, kPi / 2);
                cairo_arc(cr, r, ah - r, r, kPi / 2, kPi); cairo_arc(cr, r, r, r, kPi, 3 * kPi / 2);
                cairo_close_path(cr); cairo_restore(cr); track_m(cr, cur, v[0] + sx * (aw - r), v[1]); } break; }
        case 9: cairo_close_path(cr); if (cur.has_s) { cur.cx = cur.sx; cur.cy = cur.sy; cur.has_c = true; } break;
        case 10: stack.push_back(st); cairo_save(cr); break;
        case 11: if (!masks.empty() && masks.back().depth == stack.size()) { ok = false; break; }
                 if (!stack.empty()) { st = std::move(stack.back()); stack.pop_back(); cairo_restore(cr); } break;
        case 12: cairo_matrix_init_translate(&adj, v[0], v[1]); apply_mul(cr, st, adj); break;
        case 13: cairo_matrix_init_rotate(&adj, v[0]); apply_mul(cr, st, adj); break;
        case 14: cairo_matrix_init_scale(&adj, v[0], v[1]); apply_mul(cr, st, adj); break;
        case 15: cairo_matrix_init(&adj, v[0], v[1], v[2], v[3], v[4], v[5]); apply_mul(cr, st, adj); break;
        case 16: st.fill = {clamp_c(v), nullptr, {}}; break; case 17: st.stroke = {clamp_c(v), nullptr, {}}; break;
        case 18: cairo_set_line_width(cr, std::max(0., v[0])); break; case 19: case 20: {
            active_grad = (v[0] == 0.0) ? &st.fill : &st.stroke;
            cairo_pattern_t* pat = op == 19 ? cairo_pattern_create_linear(v[1], v[2], v[3], v[4])
                                            : cairo_pattern_create_radial(v[1], v[2], std::max(0., v[3]), v[4], v[5], std::max(0., v[6]));
            active_grad->grad = {pat, cairo_pattern_destroy}; cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
            cairo_get_matrix(cr, &active_grad->grad_m); break; }
        case 21: if (!active_grad || !active_grad->grad) { ok = false; break; }
                 { auto c = clamp_c(v + 1); cairo_pattern_add_color_stop_rgba(active_grad->grad.get(), std::clamp(v[0], 0., 1.), c.r, c.g, c.b, c.a); } break;
        case 22: st.shadow = {clamp_c(v), v[4], v[5], std::max(0., v[6])}; break;
        case 23: cairo_set_fill_rule(cr, (fl & 1) || v[0] != 0 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING); cairo_clip_preserve(cr); break;
        case 24: cairo_set_fill_rule(cr, (fl & 1) || v[0] != 0 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING); emit_draw(cr, false, st.fill, st.shadow); break;
        case 25: if (st.valid && cairo_get_line_width(cr) > 0) emit_draw(cr, true, st.stroke, st.shadow); break; case 26: {
            uint32_t tl = 0, flen = 0; if (!rd_u32(p, end, tl) || !rd_u32(p, end, flen) || size_t(end - p) < size_t(tl) + flen) { ok = false; break; }
            std::string txt(reinterpret_cast<const char*>(p), tl); p += tl;
            std::string fam(reinterpret_cast<const char*>(p), flen); p += flen; if (!st.valid || v[2] <= 0 || txt.empty()) break;
            cairo_path_t* sv = cairo_copy_path(cr); cairo_new_path(cr);
            cairo_save(cr); cairo_identity_matrix(cr); PangoLayout* lay = pango_cairo_create_layout(cr); cairo_restore(cr);
            auto* d = pango_font_description_new(); pango_font_description_set_family(d, fam.empty() ? "sans-serif" : fam.c_str());
            pango_font_description_set_absolute_size(d, v[2] * PANGO_SCALE); pango_layout_set_font_description(lay, d); pango_font_description_free(d);
            pango_layout_set_single_paragraph_mode(lay, TRUE); pango_layout_set_text(lay, txt.data(), int(txt.size()));
            if (fl & 1) { auto* al = pango_attr_list_new(); pango_attr_list_insert(al, pango_attr_font_features_new("tnum=1")); pango_layout_set_attributes(lay, al); pango_attr_list_unref(al); }
            cairo_move_to(cr, v[0], v[1] - double(pango_layout_get_baseline(lay)) / PANGO_SCALE);
            pango_cairo_layout_path(cr, lay); g_object_unref(lay);
            cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING); emit_draw(cr, false, st.fill, st.shadow);
            cairo_new_path(cr); cairo_append_path(cr, sv); cairo_path_destroy(sv); break; } case 27: {
            uint32_t blen = 0; if (!rd_u32(p, end, blen) || size_t(end - p) < blen) { ok = false; break; }
            const uint8_t* bp = p; const uint8_t* bend = p + blen; p += blen; if (!st.valid || blen == 0) break;
            cairo_path_t* sv = cairo_copy_path(cr); cairo_save(cr); cairo_new_path(cr); cairo_translate(cr, v[0], v[1]);
            while (bp < bend) { const uint8_t vb = *bp++; const int nf = vb == 0 || vb == 1 ? 2 : (vb == 2 ? 6 : 0);
                if (size_t(bend - bp) < size_t(nf) * 4u) { ok = false; break; }
                float pts[6]{}; if (nf > 0) { std::memcpy(pts, bp, size_t(nf) * 4u); bp += size_t(nf) * 4u; }
                if (vb == 0) cairo_move_to(cr, pts[0], pts[1]); else if (vb == 1) cairo_line_to(cr, pts[0], pts[1]);
                else if (vb == 2) cairo_curve_to(cr, pts[0], pts[1], pts[2], pts[3], pts[4], pts[5]); else cairo_close_path(cr); }
            cairo_set_matrix(cr, &st.m); cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
            Paint ink{clamp_c(v + 2), nullptr, {}}; emit_draw(cr, false, ink, st.shadow);
            cairo_restore(cr); cairo_new_path(cr); cairo_append_path(cr, sv); cairo_path_destroy(sv); break; } case 28: {
            uint32_t bw = 0, bh = 0; if (!rd_u32(p, end, bw) || !rd_u32(p, end, bh) || !bw || !bh || bw > uint32_t(INT32_MAX) / 4u || bh > uint32_t(INT32_MAX) || bw > size_t(end - p) / 4u / bh) { ok = false; break; }
            const uint32_t bsrc_stride = bw * 4u; const size_t nb = size_t(bsrc_stride) * bh; const uint8_t* px = p; p += nb;
            if (!st.valid || v[2] <= 0 || v[3] <= 0) break;
            cairo_surface_t* bs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(bw), int(bh));
            uint8_t* bdata = bs ? cairo_image_surface_get_data(bs) : nullptr; const int bstride = bs ? cairo_image_surface_get_stride(bs) : 0;
            if (!bs || cairo_surface_status(bs) != CAIRO_STATUS_SUCCESS || !bdata || bstride < 0 || uint32_t(bstride) < bsrc_stride) { if (bs) cairo_surface_destroy(bs); ok = false; break; }
            premul_from_rgba(px, bsrc_stride, bdata, bstride, bw, bh); cairo_surface_mark_dirty(bs);
            cairo_pattern_t* pat = cairo_pattern_create_for_surface(bs); if (!pat || cairo_pattern_status(pat) != CAIRO_STATUS_SUCCESS) { if (pat) cairo_pattern_destroy(pat); cairo_surface_destroy(bs); ok = false; break; }
            cairo_path_t* sv = cairo_copy_path(cr); cairo_save(cr); cairo_new_path(cr); cairo_rectangle(cr, v[0], v[1], v[2], v[3]);
            cairo_translate(cr, v[0], v[1]); cairo_scale(cr, v[2] / bw, v[3] / bh); cairo_matrix_t bm; cairo_get_matrix(cr, &bm);
            cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD); cairo_set_matrix(cr, &st.m); emit_draw(cr, false, st.fill, st.shadow, pat, &bm);
            cairo_pattern_destroy(pat); cairo_surface_destroy(bs); cairo_restore(cr); cairo_new_path(cr); cairo_append_path(cr, sv); cairo_path_destroy(sv); break; } case 29: {
            if (masks.size() >= 16) { ok = false; break; }
            masks.push_back({st, {}, stack.size()}); cairo_push_group(cr); cairo_reset_clip(cr); active_grad = &masks.back().pt;
            cairo_pattern_t* pat = cairo_pattern_create_linear(v[0], v[1], v[2], v[3]);
            active_grad->grad = {pat, cairo_pattern_destroy}; cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
            cairo_get_matrix(cr, &active_grad->grad_m); break; } case 30: {
            if (masks.empty() || masks.back().depth != stack.size()) { ok = false; break; }
            auto mf = std::move(masks.back()); masks.pop_back(); st = std::move(mf.saved); cairo_pattern_t* grp = cairo_pop_group(cr);
            if (st.valid && mf.pt.grad) { cairo_save(cr); cairo_set_source(cr, grp); cairo_mask(cr, mf.pt.grad.get()); cairo_restore(cr); }
            cairo_pattern_destroy(grp); break; } default: ok = false; break; } } if (!masks.empty()) ok = false;
    cairo_surface_flush(surf); if (ok) { if (clip_rects && clip_count > 0) { for (size_t i = 0; i < clip_count; ++i) {
                int x0 = std::max(0, int(std::floor(clip_rects[i].x))), y0 = std::max(0, int(std::floor(clip_rects[i].y)));
                int x1 = std::min(int(width), int(std::ceil(clip_rects[i].x + clip_rects[i].w)));
                int y1 = std::min(int(height), int(std::ceil(clip_rects[i].y + clip_rects[i].h)));
                if (x1 > x0 && y1 > y0) unpremul_to_rgba(cdata, cstride, rgba, stride, x0, y0, x1, y1); }
        } else unpremul_to_rgba(cdata, cstride, rgba, stride, 0, 0, int(width), int(height)); }
    cairo_destroy(cr); cairo_surface_destroy(surf); return ok; }
#endif
