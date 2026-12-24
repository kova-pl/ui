#include "kova/pal/kova_render_pal.h"
#if !defined(_WIN32) && !defined(__APPLE__)
#include <pango/pangocairo.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <numbers>
#include <string>
#include <vector>
namespace {
std::atomic<int> g_test_fail_stage{0};
template <class T, auto Fn> struct ScopedRef {
    T ref = nullptr;
    explicit ScopedRef(T r = nullptr) : ref(r) {}
    ~ScopedRef() { if (ref) Fn(ref); }
    ScopedRef(const ScopedRef&) = delete;
    ScopedRef& operator=(const ScopedRef&) = delete;
    explicit operator bool() const { return ref != nullptr; }
};
constexpr double kPi = std::numbers::pi; struct Color4 { double r = 0, g = 0, b = 0, a = 1; };
struct Shadow4 { Color4 c{0, 0, 0, 0}; double dx = 0, dy = 0, blur = 0; };
struct Paint { Color4 c{0, 0, 0, 1}; std::shared_ptr<cairo_pattern_t> grad; cairo_matrix_t grad_m{}; };
struct ReplayState { Paint fill, stroke; Shadow4 shadow; cairo_matrix_t m{1, 0, 0, 1, 0, 0}; bool valid = true; };
struct Cursor { double cx = 0, cy = 0, sx = 0, sy = 0; bool has_c = false, has_s = false; };
inline bool rd_u32(const uint8_t*& p, const uint8_t* end, uint32_t& out) { if (static_cast<size_t>(end - p) < 4) return false;
    std::memcpy(&out, p, 4); p += 4; return true; }
inline bool validate_outline(const uint8_t* bp, const uint8_t* bend) {
    while (bp < bend) {
        const uint8_t vb = *bp++;
        if (vb > 3) return false;
        const int nf = (vb <= 1) ? 2 : (vb == 2 ? 6 : 0);
        if (size_t(bend - bp) < size_t(nf) * 4u) return false;
        for (int k = 0; k < nf; ++k) {
            float pt = 0;
            std::memcpy(&pt, bp, 4);
            bp += 4;
            if (!std::isfinite(pt)) return false;
        }
    }
    return true;
}
inline Color4 clamp_c(const double* v) {
    return {std::clamp(v[0], 0., 1.), std::clamp(v[1], 0., 1.), std::clamp(v[2], 0., 1.), std::clamp(v[3], 0., 1.)}; }
void track_c(cairo_t* cr, Cursor& cur, double x, double y) {
    cairo_matrix_t m; cairo_get_matrix(cr, &m); cairo_matrix_transform_point(&m, &x, &y); cur.cx = x; cur.cy = y; cur.has_c = true; }
void track_m(cairo_t* cr, Cursor& cur, double x, double y) {
    track_c(cr, cur, x, y); cur.sx = cur.cx; cur.sy = cur.cy; cur.has_s = true; }
bool cur_user(cairo_t* cr, const Cursor& cur, double& x, double& y) {
    if (cur.has_c) { x = cur.cx; y = cur.cy; cairo_device_to_user(cr, &x, &y); return true; }
    if (!cairo_has_current_point(cr)) return false;
    cairo_get_current_point(cr, &x, &y); return true; }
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
void unpremul_to_rgba(const uint8_t* bgra, int src_stride, uint8_t* rgba, uint32_t dst_stride, int x0, int y0, int x1, int y1, int bx0, int by0) {
    for (int y = y0; y < y1; ++y) { const auto* srow = reinterpret_cast<const uint32_t*>(bgra + size_t(y - by0) * src_stride);
        uint8_t* drow = rgba + size_t(y) * dst_stride; for (int x = x0; x < x1; ++x) { const uint32_t px = srow[x - bx0], a = px >> 24;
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
extern "C" void kova_pal_render_tape_set_test_fail_stage(int stage) {
    g_test_fail_stage.store(stage, std::memory_order_relaxed);
}
extern "C" bool kova_pal_render_tape_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) try {
    if (!rgba || !width || !height || width > uint32_t(INT32_MAX) || height > uint32_t(INT32_MAX) || width > stride / 4u || (!tape_bytes && tape_len > 0) || (!anim_slots && slot_count > 0) || (!clip_rects && clip_count > 0)) return false;
    auto clamp_i = [](double val, uint32_t lim) { return int(std::clamp(val, 0.0, double(lim))); };
    int bx0 = 0, by0 = 0, bx1 = int(width), by1 = int(height); bool all_int_clips = true;
    if (clip_rects && clip_count > 0) { bx0 = int(width); by0 = int(height); bx1 = 0; by1 = 0;
        for (size_t i = 0; i < clip_count; ++i) { const auto& c = clip_rects[i]; const double x_end = double(c.x) + double(c.w), y_end = double(c.y) + double(c.h);
            if (!(c.w > 0 && c.h > 0) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(x_end) || !std::isfinite(y_end)) continue;
            const int x0 = clamp_i(std::floor(double(c.x)), width), y0 = clamp_i(std::floor(double(c.y)), height), x1 = clamp_i(std::ceil(x_end), width), y1 = clamp_i(std::ceil(y_end), height);
            if (x1 > x0 && y1 > y0) { bx0 = std::min(bx0, x0); by0 = std::min(by0, y0); bx1 = std::max(bx1, x1); by1 = std::max(by1, y1);
                if (std::floor(double(c.x)) != double(c.x) || std::floor(double(c.y)) != double(c.y) || std::floor(x_end) != x_end || std::floor(y_end) != y_end) all_int_clips = false; } }
    }
    const bool empty_clip = (bx1 <= bx0 || by1 <= by0);
    if (empty_clip && tape_len == 0) return true;
    const uint32_t sw = empty_clip ? 1u : uint32_t(bx1 - bx0), sh = empty_clip ? 1u : uint32_t(by1 - by0);
    ScopedRef<cairo_surface_t*, cairo_surface_destroy> surf(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(sw), int(sh)));
    const int cstride = surf ? cairo_image_surface_get_stride(surf.ref) : 0; uint8_t* cdata = surf ? cairo_image_surface_get_data(surf.ref) : nullptr;
    if (!surf || cairo_surface_status(surf.ref) != CAIRO_STATUS_SUCCESS || !cdata || cstride < 0 || uint32_t(cstride) < sw * 4u) return false;
    if (!empty_clip && (!clear_clips || !all_int_clips)) { premul_from_rgba(rgba + size_t(by0) * stride + size_t(bx0) * 4u, stride, cdata, cstride, sw, sh); cairo_surface_mark_dirty(surf.ref); }
    if (!empty_clip) cairo_surface_set_device_offset(surf.ref, -double(bx0), -double(by0));
    ScopedRef<cairo_t*, cairo_destroy> cr(cairo_create(surf.ref));
    if (!cr || cairo_status(cr.ref) != CAIRO_STATUS_SUCCESS) return false;
    cairo_set_tolerance(cr.ref, 0.01);
    if (empty_clip) { cairo_new_path(cr.ref); cairo_clip(cr.ref); }
    else if (clip_rects && clip_count > 0) { cairo_new_path(cr.ref);
        for (size_t i = 0; i < clip_count; ++i) { const auto& c = clip_rects[i]; const double x_end = double(c.x) + double(c.w), y_end = double(c.y) + double(c.h);
            if (c.w > 0 && c.h > 0 && std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(x_end) && std::isfinite(y_end)) cairo_rectangle(cr.ref, c.x, c.y, c.w, c.h); }
        cairo_clip(cr.ref); }
    if (!empty_clip && clear_clips && !all_int_clips) { cairo_save(cr.ref); cairo_set_operator(cr.ref, CAIRO_OPERATOR_CLEAR); cairo_paint(cr.ref); cairo_restore(cr.ref); }
    ReplayState st; Cursor cur; cairo_get_matrix(cr.ref, &st.m); cairo_set_line_width(cr.ref, 1.0); std::vector<ReplayState> stack;
    struct MaskFrame { ReplayState saved; Paint pt; size_t depth; }; std::vector<MaskFrame> masks; Paint* active_grad = nullptr;
    constexpr uint8_t kArity[31] = {0,2,2,4,6,5,7,4,5,0,0,0,2,1,2,6,4,4,1,5,7,5,7,1,1,0,3,6,4,4,0};
    const uint8_t* p = tape_bytes; const uint8_t* end = tape_bytes + tape_len; bool ok = true; while (p < end && ok) {
        uint32_t hdr = 0; if (!rd_u32(p, end, hdr)) { ok = false; break; }
        const uint8_t op = hdr & 0xffu, argc = (hdr >> 8) & 0xffu, amask = (hdr >> 16) & 0xffu, fl = (hdr >> 24) & 0xffu;
        const bool argc_ok = (op <= 30) && ((op == 23 || op == 24) ? (argc <= 1) : (argc == kArity[op]));
        if (!argc_ok || (fl & 0x10u) != 0 || (amask >> argc) != 0 || size_t(end - p) < size_t(argc) * 4u) { ok = false; break; }
        double v[7]{}; for (uint8_t i = 0; i < argc; ++i) {
            uint32_t w = 0; rd_u32(p, end, w); if (amask & (1u << i)) {
                if (!anim_slots || w == 0 || w > slot_count) { ok = false; break; } v[i] = anim_slots[w - 1];
            } else v[i] = std::bit_cast<float>(w);
            if (!std::isfinite(v[i])) { ok = false; break; } } if (!ok) break; if (op != 21) active_grad = nullptr;
        if (op >= 1 && op <= 9 && !st.valid && op != 9) continue;
        cairo_matrix_t adj; switch (op) {
        case 0: cairo_new_path(cr.ref); cur = {}; break; case 1: cairo_move_to(cr.ref, v[0], v[1]); track_m(cr.ref, cur, v[0], v[1]); break;
        case 2: cairo_line_to(cr.ref, v[0], v[1]); track_c(cr.ref, cur, v[0], v[1]); break; case 3: {
            double x = v[0], y = v[1]; if (!cur_user(cr.ref, cur, x, y)) { cairo_move_to(cr.ref, v[0], v[1]); track_m(cr.ref, cur, v[0], v[1]); }
            cairo_curve_to(cr.ref, x + (v[0] - x) * (2. / 3), y + (v[1] - y) * (2. / 3), v[2] + (v[0] - v[2]) * (2. / 3), v[3] + (v[1] - v[3]) * (2. / 3), v[2], v[3]);
            track_c(cr.ref, cur, v[2], v[3]); break; }
        case 4: if (!cur.has_c) track_m(cr.ref, cur, v[0], v[1]); cairo_curve_to(cr.ref, v[0], v[1], v[2], v[3], v[4], v[5]); track_c(cr.ref, cur, v[4], v[5]); break;
        case 5: {
            double x0, y0; if (!cur_user(cr.ref, cur, x0, y0)) { cairo_move_to(cr.ref, v[0], v[1]); track_m(cr.ref, cur, v[0], v[1]); break; }
            double ux = x0 - v[0], uy = y0 - v[1], vx = v[2] - v[0], vy = v[3] - v[1];
            double ul = std::hypot(ux, uy), vl = std::hypot(vx, vy);
            if (ul == 0 || vl == 0 || v[4] <= 0) { cairo_line_to(cr.ref, v[0], v[1]); track_c(cr.ref, cur, v[0], v[1]); break; }
            ux /= ul; uy /= ul; vx /= vl; vy /= vl; const double crx = ux * vy - uy * vx;
            if (std::abs(crx) < 1e-12) { cairo_line_to(cr.ref, v[0], v[1]); track_c(cr.ref, cur, v[0], v[1]); break; }
            const double dist = v[4] * (1 + ux * vx + uy * vy) / std::abs(crx), dir = std::copysign(1., crx);
            const double cx = v[0] + ux * dist - dir * uy * v[4], cy = v[1] + uy * dist + dir * ux * v[4];
            const double a0 = std::atan2(-dir * ux, dir * uy), a1 = std::atan2(dir * vx, -dir * vy);
            if (crx < 0) cairo_arc(cr.ref, cx, cy, v[4], a0, a1); else cairo_arc_negative(cr.ref, cx, cy, v[4], a0, a1);
            track_c(cr.ref, cur, cx + v[4] * std::cos(a1), cy + v[4] * std::sin(a1)); break; } case 6: {
            double x1 = 0, y1 = 0; cur_user(cr.ref, cur, x1, y1); double rx = std::abs(v[0]), ry = std::abs(v[1]);
            if (x1 == v[5] && y1 == v[6]) break;
            if (rx == 0 || ry == 0) { cairo_line_to(cr.ref, v[5], v[6]); track_c(cr.ref, cur, v[5], v[6]); break; }
            double cs = std::cos(v[2]), sn = std::sin(v[2]), dx = (x1 - v[5]) * .5, dy = (y1 - v[6]) * .5;
            double x = (cs * dx + sn * dy) / rx, y = (-sn * dx + cs * dy) / ry, l = std::hypot(x, y);
            if (l > 1) { rx *= l; ry *= l; x /= l; y /= l; l = 1; }
            double dir = ((v[3] != 0) == (v[4] != 0)) ? -1. : 1., f = dir * std::sqrt(std::max(0., 1 - l * l));
            double u = f * (y / l), w = -f * (x / l), cx = cs * rx * u - sn * ry * w + (x1 + v[5]) * .5, cy = sn * rx * u + cs * ry * w + (y1 + v[6]) * .5;
            cairo_save(cr.ref); cairo_translate(cr.ref, cx, cy); cairo_rotate(cr.ref, v[2]); cairo_scale(cr.ref, rx, ry);
            if (v[4] != 0) cairo_arc(cr.ref, 0, 0, 1, std::atan2(y - w, x - u), std::atan2(-y - w, -x - u));
            else cairo_arc_negative(cr.ref, 0, 0, 1, std::atan2(y - w, x - u), std::atan2(-y - w, -x - u));
            cairo_restore(cr.ref); track_c(cr.ref, cur, v[5], v[6]); break; }
        case 7: cairo_rectangle(cr.ref, v[0], v[1], v[2], v[3]); track_m(cr.ref, cur, v[0], v[1]); break; case 8: {
            double r = std::clamp(v[4], 0., std::min(std::abs(v[2]), std::abs(v[3])) * .5);
            if (r == 0) { cairo_rectangle(cr.ref, v[0], v[1], v[2], v[3]); track_m(cr.ref, cur, v[0], v[1]); } else {
                double sx = std::copysign(1., v[2]), sy = std::copysign(1., v[3]), aw = std::abs(v[2]), ah = std::abs(v[3]);
                cairo_save(cr.ref); cairo_translate(cr.ref, v[0], v[1]); cairo_scale(cr.ref, sx, sy); cairo_new_sub_path(cr.ref);
                cairo_arc(cr.ref, aw - r, r, r, -kPi / 2, 0); cairo_arc(cr.ref, aw - r, ah - r, r, 0, kPi / 2);
                cairo_arc(cr.ref, r, ah - r, r, kPi / 2, kPi); cairo_arc(cr.ref, r, r, r, kPi, 3 * kPi / 2);
                cairo_close_path(cr.ref); cairo_restore(cr.ref); track_m(cr.ref, cur, v[0] + sx * (aw - r), v[1]); } break; }
        case 9: cairo_close_path(cr.ref); if (cur.has_s) { cur.cx = cur.sx; cur.cy = cur.sy; cur.has_c = true; } break;
        case 10: stack.push_back(st); cairo_save(cr.ref); break;
        case 11: if (!masks.empty() && masks.back().depth == stack.size()) { ok = false; break; }
                 if (!stack.empty()) { st = std::move(stack.back()); stack.pop_back(); cairo_restore(cr.ref); } break;
        case 12: cairo_matrix_init_translate(&adj, v[0], v[1]); apply_mul(cr.ref, st, adj); break;
        case 13: cairo_matrix_init_rotate(&adj, v[0]); apply_mul(cr.ref, st, adj); break;
        case 14: cairo_matrix_init_scale(&adj, v[0], v[1]); apply_mul(cr.ref, st, adj); break;
        case 15: cairo_matrix_init(&adj, v[0], v[1], v[2], v[3], v[4], v[5]); apply_mul(cr.ref, st, adj); break;
        case 16: st.fill = {clamp_c(v), nullptr, {}}; break; case 17: st.stroke = {clamp_c(v), nullptr, {}}; break;
        case 18: cairo_set_line_width(cr.ref, std::max(0., v[0])); break; case 19: case 20: {
            active_grad = (v[0] == 0.0) ? &st.fill : &st.stroke;
            cairo_pattern_t* pat = op == 19 ? cairo_pattern_create_linear(v[1], v[2], v[3], v[4])
                                            : cairo_pattern_create_radial(v[1], v[2], std::max(0., v[3]), v[4], v[5], std::max(0., v[6]));
            if (!pat || cairo_pattern_status(pat) != CAIRO_STATUS_SUCCESS) { if (pat) cairo_pattern_destroy(pat); ok = false; break; }
            active_grad->grad = {pat, cairo_pattern_destroy}; cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
            cairo_get_matrix(cr.ref, &active_grad->grad_m); break; }
        case 21: if (!active_grad || !active_grad->grad) { ok = false; break; }
                 { auto c = clamp_c(v + 1); cairo_pattern_add_color_stop_rgba(active_grad->grad.get(), std::clamp(v[0], 0., 1.), c.r, c.g, c.b, c.a); } break;
        case 22: st.shadow = {clamp_c(v), v[4], v[5], std::max(0., v[6])}; break;
        case 23: cairo_set_fill_rule(cr.ref, (fl & 1) || v[0] != 0 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING); cairo_clip_preserve(cr.ref); break;
        case 24: cairo_set_fill_rule(cr.ref, (fl & 1) || v[0] != 0 ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING); emit_draw(cr.ref, false, st.fill, st.shadow); break;
        case 25: if (st.valid && cairo_get_line_width(cr.ref) > 0) emit_draw(cr.ref, true, st.stroke, st.shadow); break; case 26: {
            uint32_t tl = 0, flen = 0; if (!rd_u32(p, end, tl) || !rd_u32(p, end, flen) || size_t(end - p) < size_t(tl) + size_t(flen)) { ok = false; break; }
            std::string txt(reinterpret_cast<const char*>(p), tl); p += tl;
            std::string fam(reinterpret_cast<const char*>(p), flen); p += flen;
            if (txt.size() > size_t(INT32_MAX) || v[2] >= double(INT32_MAX) / PANGO_SCALE ||
                (!txt.empty() && !g_utf8_validate(txt.data(), gssize(txt.size()), nullptr))) { ok = false; break; }
            if (!st.valid || v[2] <= 0 || txt.empty()) break;
            const int fail_stage = g_test_fail_stage.load(std::memory_order_relaxed);
            if (fail_stage == 4) throw std::bad_alloc();
            ScopedRef<cairo_path_t*, cairo_path_destroy> sv(fail_stage == 3 ? nullptr : cairo_copy_path(cr.ref));
            if (!sv || sv.ref->status != CAIRO_STATUS_SUCCESS) { ok = false; break; }
            cairo_new_path(cr.ref);
            cairo_save(cr.ref); cairo_identity_matrix(cr.ref);
            ScopedRef<PangoLayout*, g_object_unref> lay(fail_stage == 2 ? nullptr : pango_cairo_create_layout(cr.ref));
            cairo_restore(cr.ref);
            if (!lay) { cairo_append_path(cr.ref, sv.ref); ok = false; break; }
            ScopedRef<PangoFontDescription*, pango_font_description_free> d(fail_stage == 1 ? nullptr : pango_font_description_new());
            if (!d) { cairo_append_path(cr.ref, sv.ref); ok = false; break; }
            const bool fam_ok = !fam.empty() && fam.find('\0') == std::string::npos && g_utf8_validate(fam.data(), gssize(fam.size()), nullptr);
            pango_font_description_set_family(d.ref, fam_ok ? fam.c_str() : "sans-serif");
            pango_font_description_set_absolute_size(d.ref, v[2] * PANGO_SCALE);
            pango_layout_set_font_description(lay.ref, d.ref);
            pango_layout_set_single_paragraph_mode(lay.ref, TRUE); pango_layout_set_text(lay.ref, txt.data(), int(txt.size()));
            if (fl & 1) {
                ScopedRef<PangoAttrList*, pango_attr_list_unref> al(pango_attr_list_new());
                PangoAttribute* attr = pango_attr_font_features_new("tnum=1");
                if (!al || !attr) { if (attr) pango_attribute_destroy(attr); cairo_append_path(cr.ref, sv.ref); ok = false; break; }
                pango_attr_list_insert(al.ref, attr); pango_layout_set_attributes(lay.ref, al.ref);
            }
            cairo_move_to(cr.ref, v[0], v[1] - double(pango_layout_get_baseline(lay.ref)) / PANGO_SCALE);
            pango_cairo_layout_path(cr.ref, lay.ref);
            cairo_set_fill_rule(cr.ref, CAIRO_FILL_RULE_WINDING); emit_draw(cr.ref, false, st.fill, st.shadow);
            cairo_new_path(cr.ref); cairo_append_path(cr.ref, sv.ref);
            if (cairo_status(cr.ref) != CAIRO_STATUS_SUCCESS) ok = false;
            break; } case 27: {
            uint32_t blen = 0; if (!rd_u32(p, end, blen) || size_t(end - p) < blen) { ok = false; break; }
            const uint8_t* bp = p; const uint8_t* bend = p + blen; p += blen;
            if (!validate_outline(bp, bend)) { ok = false; break; }
            if (!st.valid || blen == 0) break;
            ScopedRef<cairo_path_t*, cairo_path_destroy> sv(cairo_copy_path(cr.ref));
            if (!sv || sv.ref->status != CAIRO_STATUS_SUCCESS) { ok = false; break; }
            cairo_save(cr.ref); cairo_new_path(cr.ref); cairo_translate(cr.ref, v[0], v[1]);
            while (bp < bend) { const uint8_t vb = *bp++; const int nf = vb == 0 || vb == 1 ? 2 : (vb == 2 ? 6 : 0);
                float pts[6]{}; if (nf > 0) { std::memcpy(pts, bp, size_t(nf) * 4u); bp += size_t(nf) * 4u; }
                if (vb == 0) cairo_move_to(cr.ref, pts[0], pts[1]); else if (vb == 1) cairo_line_to(cr.ref, pts[0], pts[1]);
                else if (vb == 2) cairo_curve_to(cr.ref, pts[0], pts[1], pts[2], pts[3], pts[4], pts[5]); else cairo_close_path(cr.ref); }
            cairo_set_matrix(cr.ref, &st.m); cairo_set_fill_rule(cr.ref, CAIRO_FILL_RULE_WINDING);
            Paint ink{clamp_c(v + 2), nullptr, {}}; emit_draw(cr.ref, false, ink, st.shadow);
            cairo_restore(cr.ref); cairo_new_path(cr.ref); cairo_append_path(cr.ref, sv.ref); break; } case 28: {
            uint32_t bw = 0, bh = 0; if (!rd_u32(p, end, bw) || !rd_u32(p, end, bh) || !bw || !bh || bw > uint32_t(INT32_MAX) / 4u || bh > uint32_t(INT32_MAX) || bw > size_t(end - p) / 4u / bh) { ok = false; break; }
            const uint32_t bsrc_stride = bw * 4u; const size_t nb = size_t(bsrc_stride) * bh; const uint8_t* px = p; p += nb; if (!st.valid || v[2] <= 0 || v[3] <= 0) break;
            ScopedRef<cairo_surface_t*, cairo_surface_destroy> bs(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(bw), int(bh)));
            uint8_t* bdata = bs ? cairo_image_surface_get_data(bs.ref) : nullptr; const int bstride = bs ? cairo_image_surface_get_stride(bs.ref) : 0;
            if (!bs || cairo_surface_status(bs.ref) != CAIRO_STATUS_SUCCESS || !bdata || bstride < 0 || uint32_t(bstride) < bsrc_stride) { ok = false; break; }
            premul_from_rgba(px, bsrc_stride, bdata, bstride, bw, bh); cairo_surface_mark_dirty(bs.ref);
            ScopedRef<cairo_pattern_t*, cairo_pattern_destroy> pat(cairo_pattern_create_for_surface(bs.ref));
            if (!pat || cairo_pattern_status(pat.ref) != CAIRO_STATUS_SUCCESS) { ok = false; break; }
            ScopedRef<cairo_path_t*, cairo_path_destroy> sv(cairo_copy_path(cr.ref));
            if (!sv || sv.ref->status != CAIRO_STATUS_SUCCESS) { ok = false; break; }
            cairo_save(cr.ref); cairo_new_path(cr.ref); cairo_rectangle(cr.ref, v[0], v[1], v[2], v[3]);
            cairo_translate(cr.ref, v[0], v[1]); cairo_scale(cr.ref, v[2] / bw, v[3] / bh); cairo_matrix_t bm; cairo_get_matrix(cr.ref, &bm);
            cairo_pattern_set_extend(pat.ref, CAIRO_EXTEND_PAD); cairo_set_matrix(cr.ref, &st.m); emit_draw(cr.ref, false, st.fill, st.shadow, pat.ref, &bm);
            cairo_restore(cr.ref); cairo_new_path(cr.ref); cairo_append_path(cr.ref, sv.ref); break; } case 29: {
            if (masks.size() >= 16) { ok = false; break; }
            cairo_pattern_t* pat = cairo_pattern_create_linear(v[0], v[1], v[2], v[3]);
            if (!pat || cairo_pattern_status(pat) != CAIRO_STATUS_SUCCESS) { if (pat) cairo_pattern_destroy(pat); ok = false; break; }
            masks.push_back({st, {}, stack.size()}); cairo_push_group(cr.ref); cairo_reset_clip(cr.ref); active_grad = &masks.back().pt;
            active_grad->grad = {pat, cairo_pattern_destroy}; cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
            cairo_get_matrix(cr.ref, &active_grad->grad_m); break; } case 30: {
            if (masks.empty() || masks.back().depth != stack.size()) { ok = false; break; }
            auto mf = std::move(masks.back()); masks.pop_back(); st = std::move(mf.saved);
            ScopedRef<cairo_pattern_t*, cairo_pattern_destroy> grp(cairo_pop_group(cr.ref));
            if (!grp || cairo_pattern_status(grp.ref) != CAIRO_STATUS_SUCCESS) { ok = false; break; }
            if (st.valid && mf.pt.grad) { cairo_save(cr.ref); cairo_set_source(cr.ref, grp.ref); cairo_mask(cr.ref, mf.pt.grad.get()); cairo_restore(cr.ref); }
            break; } default: ok = false; break; } }
    if (!masks.empty() || cairo_status(cr.ref) != CAIRO_STATUS_SUCCESS || cairo_surface_status(surf.ref) != CAIRO_STATUS_SUCCESS) ok = false;
    cairo_surface_flush(surf.ref); if (ok && !empty_clip) { if (clip_rects && clip_count > 0) {
            for (size_t i = 0; i < clip_count; ++i) { const auto& c = clip_rects[i]; const double x_end = double(c.x) + double(c.w), y_end = double(c.y) + double(c.h);
                if (!(c.w > 0 && c.h > 0) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(x_end) || !std::isfinite(y_end)) continue;
                const int x0 = clamp_i(std::floor(double(c.x)), width), y0 = clamp_i(std::floor(double(c.y)), height), x1 = clamp_i(std::ceil(x_end), width), y1 = clamp_i(std::ceil(y_end), height);
                if (x1 > x0 && y1 > y0) unpremul_to_rgba(cdata, cstride, rgba, stride, x0, y0, x1, y1, bx0, by0); }
        } else unpremul_to_rgba(cdata, cstride, rgba, stride, 0, 0, int(width), int(height), 0, 0); }
    return ok;
} catch (...) { return false; }
#endif
