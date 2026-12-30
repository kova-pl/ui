#include "kova/pal/kova_render_pal.h"
#include "kova/pal/kova_sys_pal.h"
#include "kova/ffi/kova_app_infra_abi.h"
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite_1.h>
#include <wincodec.h>
#include <wrl/client.h>
#ifdef DrawText
#undef DrawText
#endif
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#if KOVA_UI_HAS_WEBP
#include <webp/encode.h>
#endif
#else
#include <cairo.h>
#include <hb.h>
#include <pango/pangocairo.h>
#if KOVA_UI_HAS_WEBP
#include <webp/encode.h>
#endif
#endif
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace { std::mutex g_host_device_mutex; std::unordered_set<const kova_ui_host_t*> g_registered_hosts; struct TextureRecord {
uint32_t generation = 1; uint32_t device_epoch = 1; uint32_t width = 0; uint32_t height = 0; bool alive = false; std::vector<uint8_t> rgba;
uint32_t ring_origin_y = 0; uint32_t ring_band_y0 = 0; uint32_t ring_band_y1 = 0; bool ring_active = false; }; struct RingRowMap {
uint32_t origin_y = 0; uint32_t band_y0 = 0; uint32_t band_y1 = 0; uint32_t band_h = 0; bool active = false;
inline int phys_y(int y) const noexcept { if (!active || y < static_cast<int>(band_y0) || y >= static_cast<int>(band_y1)) return y;
uint32_t rel = static_cast<uint32_t>(y) - band_y0 + origin_y; if (rel >= band_h) rel -= band_h;
return static_cast<int>(band_y0 + rel); } }; inline void reset_texture_ring(TextureRecord* rec) noexcept { if (!rec) return;
rec->ring_origin_y = 0; rec->ring_band_y0 = 0; rec->ring_band_y1 = 0; rec->ring_active = false; }
inline void materialize_texture_ring(TextureRecord* rec) {
if (!rec || !rec->ring_active || rec->ring_origin_y == 0) { reset_texture_ring(rec); return; }
const size_t row_bytes = static_cast<size_t>(rec->width) * 4u; if (rec->ring_band_y0 < rec->ring_band_y1 && rec->ring_band_y1 <= rec->height &&
rec->ring_origin_y < (rec->ring_band_y1 - rec->ring_band_y0)) {
uint8_t* band_begin = rec->rgba.data() + static_cast<size_t>(rec->ring_band_y0) * row_bytes;
uint8_t* band_mid = band_begin + static_cast<size_t>(rec->ring_origin_y) * row_bytes;
uint8_t* band_end = rec->rgba.data() + static_cast<size_t>(rec->ring_band_y1) * row_bytes;
std::rotate(band_begin, band_mid, band_end); } reset_texture_ring(rec); }
inline void readback_texture_linear(const TextureRecord* rec, uint8_t* out_rgba) { if (!rec->ring_active || rec->ring_origin_y == 0 ||
rec->ring_band_y0 >= rec->ring_band_y1 || rec->ring_band_y1 > rec->height) { std::memcpy(out_rgba, rec->rgba.data(), rec->rgba.size()); return; }
const size_t row_bytes = static_cast<size_t>(rec->width) * 4u; const uint32_t y0 = rec->ring_band_y0;
const uint32_t y1 = rec->ring_band_y1; const uint32_t band_h = y1 - y0; const uint32_t orig = rec->ring_origin_y % band_h;
if (y0 > 0) { std::memcpy(out_rgba, rec->rgba.data(), static_cast<size_t>(y0) * row_bytes); }
const uint32_t upper_rows = band_h - orig; std::memcpy(out_rgba + static_cast<size_t>(y0) * row_bytes,
rec->rgba.data() + static_cast<size_t>(y0 + orig) * row_bytes, static_cast<size_t>(upper_rows) * row_bytes);
if (orig > 0) { std::memcpy(out_rgba + static_cast<size_t>(y0 + upper_rows) * row_bytes,
rec->rgba.data() + static_cast<size_t>(y0) * row_bytes, static_cast<size_t>(orig) * row_bytes); }
if (y1 < rec->height) { std::memcpy(out_rgba + static_cast<size_t>(y1) * row_bytes,
rec->rgba.data() + static_cast<size_t>(y1) * row_bytes, static_cast<size_t>(rec->height - y1) * row_bytes); }
} struct SurfaceSlotRecord { uint32_t slot_id = 0; uint32_t host_kind = KOVA_HOST_MACOS_APPKIT;
uint32_t ownership_mode = KOVA_SURFACE_SHARED_TEXTURE; kova_ui_rect_c_t logical_bounds{}; kova_ui_rect_c_t scissor_clip{};
float dpi_scale = 1.0f; float opacity = 1.0f; uint32_t pixel_width = 0; uint32_t pixel_height = 0; kova_gpu_texture_handle_c_t texture{};
bool alive = false; }; inline void copy_cstr(char* dst, size_t cap, const char* src) { if (!dst || cap == 0) return;
if (!src) { dst[0] = '\0'; return; } const size_t n = std::min(cap - 1, std::strlen(src)); std::memcpy(dst, src, n); dst[n] = '\0'; }
inline uint32_t hash_str32(std::string_view sv) { uint32_t h = 2166136261u; for (unsigned char c : sv) { h ^= c; h *= 16777619u; } return h;
} inline uint64_t fnv1a_64(std::string_view sv) { uint64_t h = 14695981039346656037ull;
for (unsigned char c : sv) { h ^= c; h *= 1099511628211ull; } return h; } inline uint32_t quantize_q6(float v) {
if (!std::isfinite(v) || v <= 0.0f) return 0u;
const double scaled = static_cast<double>(v) * 64.0 + 0.5;
if (!std::isfinite(scaled) || scaled >= static_cast<double>(std::numeric_limits<uint32_t>::max())) return std::numeric_limits<uint32_t>::max();
return static_cast<uint32_t>(scaled); }
inline bool is_finite_rect(kova_ui_rect_c_t r) noexcept { return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.w) && std::isfinite(r.h) && std::isfinite(r.x + r.w) && std::isfinite(r.y + r.h); }
inline bool checked_rgba_dims(uint32_t w, uint32_t h, size_t& pixels, size_t& bytes) noexcept { constexpr uint32_t kMax = static_cast<uint32_t>(std::numeric_limits<int>::max()); if (w == 0 || h == 0 || w > kMax || h > kMax) return false; const size_t sw = w, sh = h; if (sw > std::numeric_limits<size_t>::max() / sh) return false; pixels = sw * sh; if (pixels > std::numeric_limits<size_t>::max() / 4u) return false; bytes = pixels * 4u; return true; }
inline int clamp_dim_i(double v, uint32_t lim) noexcept { return static_cast<int>(std::clamp(v, 0.0, static_cast<double>(lim))); } inline bool clamp_clip_rect(kova_ui_rect_c_t c, uint32_t w, uint32_t h, kova_ui_rect_c_t& out) noexcept { if (!(c.w > 0.0f && c.h > 0.0f) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.w) || !std::isfinite(c.h)) return false; const double xe = static_cast<double>(c.x) + c.w, ye = static_cast<double>(c.y) + c.h; if (!std::isfinite(xe) || !std::isfinite(ye)) return false; const double x0 = std::clamp(static_cast<double>(c.x), 0.0, static_cast<double>(w)), y0 = std::clamp(static_cast<double>(c.y), 0.0, static_cast<double>(h)), x1 = std::clamp(xe, 0.0, static_cast<double>(w)), y1 = std::clamp(ye, 0.0, static_cast<double>(h)); const float cw = static_cast<float>(x1 - x0), ch = static_cast<float>(y1 - y0); if (!(cw > 0.0f && ch > 0.0f)) return false; out = {static_cast<float>(x0), static_cast<float>(y0), cw, ch}; return true; } inline bool clip_to_int_bounds(kova_ui_rect_c_t c, uint32_t w, uint32_t h, int& x0, int& y0, int& x1, int& y1) noexcept { if (!clamp_clip_rect(c, w, h, c)) return false; x0 = clamp_dim_i(std::floor(static_cast<double>(c.x)), w); y0 = clamp_dim_i(std::floor(static_cast<double>(c.y)), h); x1 = clamp_dim_i(std::ceil(static_cast<double>(c.x) + c.w), w); y1 = clamp_dim_i(std::ceil(static_cast<double>(c.y) + c.h), h); return x1 > x0 && y1 > y0; }
inline bool compute_backing_pixel_dim(float logical_extent, float dpi_scale, uint32_t& out_px) noexcept {
if (!std::isfinite(logical_extent) || !std::isfinite(dpi_scale) ||
logical_extent <= 0.0f || dpi_scale <= 0.0f || dpi_scale > 8.0f) return false;
const double scaled = static_cast<double>(logical_extent) * static_cast<double>(dpi_scale) + 0.5;
if (!std::isfinite(scaled) || scaled < 0.0 || scaled >= 4294967296.0) return false;
out_px = std::max(1u, static_cast<uint32_t>(scaled)); return true; } inline uint32_t pack_rgba_native(kova_ui_rgba_c_t c) {
uint32_t word = 0; const uint8_t bytes[4] = {c.r, c.g, c.b, c.a}; std::memcpy(&word, bytes, 4); return word; }
inline kova_ui_rgba_c_t unpack_rgba8_be(uint32_t rgba8) { return { static_cast<uint8_t>((rgba8 >> 24) & 0xffu),
static_cast<uint8_t>((rgba8 >> 16) & 0xffu), static_cast<uint8_t>((rgba8 >> 8) & 0xffu), static_cast<uint8_t>(rgba8 & 0xffu), }; }
inline void blend_pixel_fast(uint8_t* dst, kova_ui_rgba_c_t src, uint32_t cov255 = 255u) {
const uint32_t sa = (static_cast<uint32_t>(src.a) * cov255 + 127u) / 255u; if (sa == 0u) return; if (sa >= 255u) {
dst[0] = src.r; dst[1] = src.g; dst[2] = src.b; dst[3] = 255u; return; } const uint32_t da = dst[3]; const uint32_t inv_sa = 255u - sa;
if (da == 255u) { dst[0] = static_cast<uint8_t>((src.r * sa + dst[0] * inv_sa + 127u) / 255u);
dst[1] = static_cast<uint8_t>((src.g * sa + dst[1] * inv_sa + 127u) / 255u);
dst[2] = static_cast<uint8_t>((src.b * sa + dst[2] * inv_sa + 127u) / 255u); return; }
const uint32_t out_a = sa + (da * inv_sa + 127u) / 255u; if (out_a == 0u) { dst[0] = dst[1] = dst[2] = dst[3] = 0; return; }
const uint32_t d_weight = (da * inv_sa + 127u) / 255u;
dst[0] = static_cast<uint8_t>(std::min(255u, (src.r * sa + dst[0] * d_weight + out_a / 2u) / out_a));
dst[1] = static_cast<uint8_t>(std::min(255u, (src.g * sa + dst[1] * d_weight + out_a / 2u) / out_a));
dst[2] = static_cast<uint8_t>(std::min(255u, (src.b * sa + dst[2] * d_weight + out_a / 2u) / out_a));
dst[3] = static_cast<uint8_t>(std::min(255u, out_a)); } inline void fill_rect_span_ring(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride,
int x0, int y0, int x1, int y1, kova_ui_rgba_c_t col, const RingRowMap& ring) { x0 = std::max(0, x0); y0 = std::max(0, y0);
x1 = std::min(static_cast<int>(width), x1); y1 = std::min(static_cast<int>(height), y1); if (x1 <= x0 || y1 <= y0 || col.a == 0) return;
const size_t count = static_cast<size_t>(x1 - x0); if (col.a == 255u) { const uint32_t word = pack_rgba_native(col);
for (int y = y0; y < y1; ++y) { const int py = ring.phys_y(y); if (py < 0 || py >= static_cast<int>(height)) continue; auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(py) * stride) + x0;
std::fill_n(row, count, word); } } else { for (int y = y0; y < y1; ++y) { const int py = ring.phys_y(y); if (py < 0 || py >= static_cast<int>(height)) continue;
uint8_t* p = base + static_cast<size_t>(py) * stride + static_cast<size_t>(x0) * 4u; for (size_t i = 0; i < count; ++i, p += 4) {
blend_pixel_fast(p, col, 255u); } } } } inline void fill_rect_span_copy_ring(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride,
int x0, int y0, int x1, int y1, kova_ui_rgba_c_t col, const RingRowMap& ring) { x0 = std::max(0, x0); y0 = std::max(0, y0);
x1 = std::min(static_cast<int>(width), x1); y1 = std::min(static_cast<int>(height), y1); if (x1 <= x0 || y1 <= y0) return;
const size_t count = static_cast<size_t>(x1 - x0); const uint32_t word = pack_rgba_native(col);
for (int y = y0; y < y1; ++y) { const int py = ring.phys_y(y); if (py < 0 || py >= static_cast<int>(height)) continue;
auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(py) * stride) + x0;
std::fill_n(row, count, word); } } inline void fill_rect_span_fast(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride, int x0, int y0, int x1, int y1, kova_ui_rgba_c_t col) { RingRowMap identity{};
fill_rect_span_ring(base, width, height, stride, x0, y0, x1, y1, col, identity); } float rounded_rect_sdf(float px, float py, kova_ui_rect_c_t r, float radius) {
const float cx = r.x + r.w * 0.5f; const float cy = r.y + r.h * 0.5f; const float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
const float hx = std::max(0.0f, r.w * 0.5f - rad); const float hy = std::max(0.0f, r.h * 0.5f - rad);
const float dx = std::fabs(px - cx) - hx; const float dy = std::fabs(py - cy) - hy; const float ox = std::max(dx, 0.0f);
const float oy = std::max(dy, 0.0f); const float outside = (ox > 0.0f && oy > 0.0f) ? std::sqrt(ox * ox + oy * oy) : (ox + oy);
const float inside = std::min(std::max(dx, dy), 0.0f); return outside + inside - rad; } void fill_rounded_rect_on_buffer_ring(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride,
kova_ui_rect_c_t rect, float radius, kova_ui_rgba_c_t color, const RingRowMap& ring) { if (!is_finite_rect(rect) || !std::isfinite(radius) || rect.w <= 0.0f || rect.h <= 0.0f || color.a == 0) return;
if (radius <= 0.05f) { fill_rect_span_ring(base, width, height, stride, clamp_dim_i(std::floor(static_cast<double>(rect.x) + 0.001), width),
clamp_dim_i(std::floor(static_cast<double>(rect.y) + 0.001), height), clamp_dim_i(std::ceil(static_cast<double>(rect.x) + rect.w - 0.001), width),
clamp_dim_i(std::ceil(static_cast<double>(rect.y) + rect.h - 0.001), height), color, ring); return; } const float rad = std::clamp(radius, 0.0f, std::min(rect.w, rect.h) * 0.5f);
const int x0 = clamp_dim_i(std::floor(static_cast<double>(rect.x)), width); const int y0 = clamp_dim_i(std::floor(static_cast<double>(rect.y)), height);
const int x1 = clamp_dim_i(std::ceil(static_cast<double>(rect.x) + rect.w), width);
const int y1 = clamp_dim_i(std::ceil(static_cast<double>(rect.y) + rect.h), height);
const int inner_y0 = std::clamp(clamp_dim_i(std::ceil(static_cast<double>(rect.y) + rad + 0.5), height), y0, y1);
const int inner_y1 = std::clamp(clamp_dim_i(std::floor(static_cast<double>(rect.y) + rect.h - rad - 0.5), height), inner_y0, y1);
const int inner_x0 = std::clamp(clamp_dim_i(std::ceil(static_cast<double>(rect.x) + 0.5), width), x0, x1);
const int inner_x1 = std::clamp(clamp_dim_i(std::floor(static_cast<double>(rect.x) + rect.w - 0.5), width), inner_x0, x1);
auto draw_sdf_rows = [&](int ry0, int ry1) { for (int y = ry0; y < ry1; ++y) { const int py = ring.phys_y(y); if (py < 0 || py >= static_cast<int>(height)) continue; uint8_t* row = base + static_cast<size_t>(py) * stride;
for (int x = x0; x < x1; ++x) { const float sdf = rounded_rect_sdf(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, rect, rad);
const float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f); if (cov > 0.0f) {
blend_pixel_fast(row + static_cast<size_t>(x) * 4u, color, static_cast<uint32_t>(cov * 255.0f + 0.5f)); } } } };
draw_sdf_rows(y0, inner_y0); if (inner_y1 > inner_y0) { if (inner_x1 > inner_x0) fill_rect_span_ring(base, width, height, stride, inner_x0, inner_y0, inner_x1, inner_y1, color, ring);
for (int y = inner_y0; y < inner_y1; ++y) { const int py = ring.phys_y(y); if (py < 0 || py >= static_cast<int>(height)) continue; uint8_t* row = base + static_cast<size_t>(py) * stride; for (int x = x0; x < inner_x0; ++x) {
const float cov = std::clamp(0.5f - rounded_rect_sdf(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, rect, rad), 0.0f, 1.0f);
if (cov > 0.0f) blend_pixel_fast(row + static_cast<size_t>(x) * 4u, color, static_cast<uint32_t>(cov * 255.0f + 0.5f)); }
for (int x = inner_x1; x < x1; ++x) {
const float cov = std::clamp(0.5f - rounded_rect_sdf(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, rect, rad), 0.0f, 1.0f);
if (cov > 0.0f) blend_pixel_fast(row + static_cast<size_t>(x) * 4u, color, static_cast<uint32_t>(cov * 255.0f + 0.5f)); } }
} draw_sdf_rows(inner_y1, y1); } void fill_rounded_rect_on_buffer(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride, kova_ui_rect_c_t rect, float radius, kova_ui_rgba_c_t color) { RingRowMap identity{};
fill_rounded_rect_on_buffer_ring(base, width, height, stride, rect, radius, color, identity); } void blit_rgba_on_buffer_ring(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride,
kova_ui_rect_c_t dst_rect, const uint8_t* rgba_pixels, uint32_t img_w, uint32_t img_h, const RingRowMap& ring) {
if (!rgba_pixels || img_w == 0 || img_h == 0 || !is_finite_rect(dst_rect) || dst_rect.w <= 0.0f || dst_rect.h <= 0.0f) return;
const int x0 = clamp_dim_i(std::floor(static_cast<double>(dst_rect.x)), width); const int y0 = clamp_dim_i(std::floor(static_cast<double>(dst_rect.y)), height);
const int x1 = clamp_dim_i(std::ceil(static_cast<double>(dst_rect.x) + dst_rect.w), width);
const int y1 = clamp_dim_i(std::ceil(static_cast<double>(dst_rect.y) + dst_rect.h), height); for (int y = y0; y < y1; ++y) {
const float v = ((static_cast<float>(y) + 0.5f) - dst_rect.y) / dst_rect.h; if (!(v >= 0.0f && v < 1.0f)) continue;
const uint32_t sy = std::min(img_h - 1, static_cast<uint32_t>(v * static_cast<float>(img_h))); const int py = ring.phys_y(y);
uint8_t* drow = base + static_cast<size_t>(py) * stride; const uint8_t* srow = rgba_pixels + static_cast<size_t>(sy) * img_w * 4u;
for (int x = x0; x < x1; ++x) { const float u = ((static_cast<float>(x) + 0.5f) - dst_rect.x) / dst_rect.w;
if (!(u >= 0.0f && u < 1.0f)) continue; const uint32_t sx = std::min(img_w - 1, static_cast<uint32_t>(u * static_cast<float>(img_w)));
const uint8_t* sp = srow + static_cast<size_t>(sx) * 4u;
blend_pixel_fast(drow + static_cast<size_t>(x) * 4u, {sp[0], sp[1], sp[2], sp[3]}, 255u); } } }
void blit_rgba_on_buffer(uint8_t* base, uint32_t width, uint32_t height, uint32_t stride,
kova_ui_rect_c_t dst_rect, const uint8_t* rgba_pixels, uint32_t img_w, uint32_t img_h) { RingRowMap identity{};
blit_rgba_on_buffer_ring(base, width, height, stride, dst_rect, rgba_pixels, img_w, img_h, identity); }
std::vector<uint8_t> encode_rgba_to_png(const uint8_t* rgba, uint32_t width, uint32_t height) { size_t len = 0;
uint8_t* p = kova_pal_encode_png_rgba(rgba, width, height, &len); if (!p) return {}; std::vector<uint8_t> out(p, p + len); kova_pal_free(p);
return out; } size_t encode_utf8_cp(uint32_t cp, char out[5]) { if (cp < 0x80u) { out[0] = static_cast<char>(cp); out[1] = 0; return 1; }
if (cp < 0x800u) { out[0] = static_cast<char>(0xc0u | (cp >> 6)); out[1] = static_cast<char>(0x80u | (cp & 0x3fu)); out[2] = 0; return 2; }
if (cp < 0x10000u) { out[0] = static_cast<char>(0xe0u | (cp >> 12)); out[1] = static_cast<char>(0x80u | ((cp >> 6) & 0x3fu));
out[2] = static_cast<char>(0x80u | (cp & 0x3fu)); out[3] = 0; return 3; } out[0] = static_cast<char>(0xf0u | (cp >> 18));
out[1] = static_cast<char>(0x80u | ((cp >> 12) & 0x3fu)); out[2] = static_cast<char>(0x80u | ((cp >> 6) & 0x3fu));
out[3] = static_cast<char>(0x80u | (cp & 0x3fu)); out[4] = 0; return 4; } } struct kova_pal_surface { uint8_t* rgba = nullptr;
uint32_t width = 0; uint32_t height = 0; uint32_t stride = 0; }; struct MonoCachedGlyph { uint32_t slab_offset = 0; uint16_t w = 0;
uint16_t h = 0; int16_t bearing_x = 0; int16_t bearing_y = 0; uint16_t glyph_id = 0; bool valid = false; bool empty = false;
bool is_color = false; };
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
struct MonoFallbackFontEntry { std::wstring family; Microsoft::WRL::ComPtr<IDWriteFontFace> faces[4]; bool is_color_emoji = false; };
#endif
struct kova_pal_mono_font { std::string family; std::vector<std::string> fallback_chain; float font_px = 14.0f; float dpi_scale = 1.0f;
float cell_w_px = 8.0f; float cell_h_px = 18.0f; float baseline_px = 14.0f; MonoCachedGlyph ascii_glyph[4][128]{};
std::unordered_map<uint64_t, MonoCachedGlyph> cp_cache; std::unordered_map<uint64_t, MonoCachedGlyph> cluster_cache;
std::vector<uint8_t> alpha_slab; std::vector<uint8_t> color_slab;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
Microsoft::WRL::ComPtr<IDWriteFactory> dw_factory; Microsoft::WRL::ComPtr<IDWriteFontFace> faces[4];
Microsoft::WRL::ComPtr<IDWriteTextFormat> dw_formats[4]; std::wstring dw_family;
std::vector<MonoFallbackFontEntry> fallback_entries; std::vector<uint8_t> scratch_ct; bool com_initialized = false;
Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory; Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory;
Microsoft::WRL::ComPtr<IWICBitmap> emoji_wic_bmp; Microsoft::WRL::ComPtr<ID2D1RenderTarget> emoji_rt;
Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> emoji_brush; Microsoft::WRL::ComPtr<IDWriteTextFormat> emoji_format;
std::wstring emoji_format_family; uint32_t emoji_bmp_w = 0; uint32_t emoji_bmp_h = 0;
#elif defined(__APPLE__)
CTFontRef ct_fonts[4]{nullptr, nullptr, nullptr, nullptr};
#else
PangoFontMap* font_map = nullptr; PangoContext* pango_ctx = nullptr; PangoFontDescription* descs[4]{nullptr, nullptr, nullptr, nullptr};
PangoAttrList* style_attrs[4]{nullptr, nullptr, nullptr, nullptr}; PangoGlyphString* scratch_gs = nullptr;
cairo_surface_t* scratch_a8 = nullptr; cairo_t* scratch_cr = nullptr; int scratch_w = 0; int scratch_h = 0;
cairo_surface_t* scratch_argb32 = nullptr; cairo_t* scratch_argb32_cr = nullptr; int scratch_argb_w = 0; int scratch_argb_h = 0;
#endif
}; namespace { inline bool ascii_icontains(std::string_view hay, std::string_view needle) noexcept {
if (needle.empty() || hay.size() < needle.size()) return false; for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
bool match = true; for (size_t j = 0; j < needle.size(); ++j) { unsigned char a = static_cast<unsigned char>(hay[i + j]);
unsigned char b = static_cast<unsigned char>(needle[j]); if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + 32u);
if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + 32u); if (a != b) { match = false; break; } }
if (match) return true; } return false; } inline bool is_likely_color_emoji_cp(uint32_t cp) noexcept {
if (cp >= 0x1F000u && cp <= 0x1FAFFu) return true; if (cp >= 0x2600u && cp <= 0x27BFu) return true;
if (cp >= 0x231Au && cp <= 0x23FAu) return true; if (cp == 0x2B50u || cp == 0x2B55u || cp == 0x2934u || cp == 0x2935u) return true;
return false; } inline bool decode_utf8_at(const char* s, size_t len, size_t& pos, uint32_t& out_cp) noexcept {
if (pos >= len) return false; const uint8_t b0 = static_cast<uint8_t>(s[pos]);
if (b0 < 0x80u) { out_cp = b0; pos += 1; return true; } if ((b0 & 0xe0u) == 0xc0u && pos + 1 < len) {
out_cp = ((b0 & 0x1fu) << 6) | (static_cast<uint8_t>(s[pos + 1]) & 0x3fu); pos += 2; return true; }
if ((b0 & 0xf0u) == 0xe0u && pos + 2 < len) { out_cp = ((b0 & 0x0fu) << 12) | ((static_cast<uint8_t>(s[pos + 1]) & 0x3fu) << 6) |
(static_cast<uint8_t>(s[pos + 2]) & 0x3fu); pos += 3; return true; } if ((b0 & 0xf8u) == 0xf0u && pos + 3 < len) {
out_cp = ((b0 & 0x07u) << 18) | ((static_cast<uint8_t>(s[pos + 1]) & 0x3fu) << 12) |
((static_cast<uint8_t>(s[pos + 2]) & 0x3fu) << 6) | (static_cast<uint8_t>(s[pos + 3]) & 0x3fu); pos += 4; return true;
} out_cp = b0; pos += 1; return true; } inline bool utf8_has_emoji_indicator(const char* utf8, size_t len) noexcept {
size_t pos = 0; uint32_t cp = 0; while (decode_utf8_at(utf8, len, pos, cp)) {
if (is_likely_color_emoji_cp(cp) || cp == 0xFE0Fu || cp == 0x200Du ||
(cp >= 0x1F3FBu && cp <= 0x1F3FFu) || (cp >= 0x1F1E6u && cp <= 0x1F1FFu)) { return true; } } return false; }
void build_normalized_fallback_chain(const std::string& primary, const char* const* user_fallbacks, uint32_t user_count,
std::vector<std::string>& out_chain) { out_chain.clear(); auto push_unique = [&](std::string_view name) {
while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.remove_prefix(1);
while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.remove_suffix(1); if (name.empty()) return;
if (name == primary) return; for (const auto& ex : out_chain) { if (ex == name) return; } out_chain.emplace_back(name); };
if (user_fallbacks) { for (uint32_t i = 0; i < user_count; ++i) { if (user_fallbacks[i]) push_unique(user_fallbacks[i]); } }
#if defined(_WIN32)
static constexpr const char* kOsDefaults[] = { "Symbols Nerd Font Mono", "CaskaydiaMono Nerd Font", "JetBrainsMono Nerd Font",
"Microsoft YaHei", "Yu Gothic UI", "Segoe UI Symbol", "Segoe UI Emoji", };
#elif defined(__APPLE__)
static constexpr const char* kOsDefaults[] = { "Symbols Nerd Font Mono", "PingFang SC", "Hiragino Sans", "Apple Symbols", "Apple Color Emoji", };
#else
static constexpr const char* kOsDefaults[] = { "Symbols Nerd Font Mono", "Noto Sans Mono CJK SC", "Noto Sans CJK SC",
"WenQuanYi Micro Hei", "Noto Color Emoji", };
#endif
for (const char* def_fam : kOsDefaults) { push_unique(def_fam); } }
void apply_mono_fallback_chain_platform(kova_pal_mono_font_t* font) { if (!font) return;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
font->fallback_entries.clear(); if (!font->dw_factory) return; Microsoft::WRL::ComPtr<IDWriteFontCollection> sys_fonts;
if (FAILED(font->dw_factory->GetSystemFontCollection(&sys_fonts, FALSE)) || !sys_fonts) return; const DWRITE_FONT_WEIGHT weights[4] = {
DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_BOLD}; const DWRITE_FONT_STYLE styles[4] = {
DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STYLE_ITALIC};
for (const auto& fam_utf8 : font->fallback_chain) { int wlen = MultiByteToWideChar(CP_UTF8, 0, fam_utf8.c_str(), -1, nullptr, 0);
if (wlen <= 1) continue; std::wstring wfam(static_cast<size_t>(wlen - 1), L'\0');
MultiByteToWideChar(CP_UTF8, 0, fam_utf8.c_str(), -1, wfam.data(), wlen); UINT32 fam_idx = 0; BOOL exists = FALSE;
if (FAILED(sys_fonts->FindFamilyName(wfam.c_str(), &fam_idx, &exists)) || !exists) continue;
Microsoft::WRL::ComPtr<IDWriteFontFamily> fam; if (FAILED(sys_fonts->GetFontFamily(fam_idx, &fam)) || !fam) continue;
MonoFallbackFontEntry entry{}; entry.family = wfam; entry.is_color_emoji = ascii_icontains(fam_utf8, "emoji");
for (int s = 0; s < 4; ++s) { Microsoft::WRL::ComPtr<IDWriteFont> dwf;
if (SUCCEEDED(fam->GetFirstMatchingFont(weights[s], DWRITE_FONT_STRETCH_NORMAL, styles[s], &dwf)) && dwf) {
dwf->CreateFontFace(&entry.faces[s]); } } if (entry.faces[0]) { font->fallback_entries.push_back(std::move(entry)); } }
#elif defined(__APPLE__)
const float eff_px = font->font_px * font->dpi_scale;
CFStringRef base_name = CFStringCreateWithCString(nullptr, font->family == "monospace" ? "Menlo" : font->family.c_str(), kCFStringEncodingUTF8);
CTFontRef base = base_name ? CTFontCreateWithName(base_name, eff_px, nullptr) : nullptr; if (base_name) CFRelease(base_name);
if (!base) base = CTFontCreateWithName(CFSTR("Menlo"), eff_px, nullptr);
if (!base) { for (int s = 0; s < 4; ++s) if (font->ct_fonts[s]) { CFRelease(font->ct_fonts[s]); font->ct_fonts[s] = nullptr; } return; }
if (!font->fallback_chain.empty()) if (CFMutableArrayRef casc = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks)) {
for (const auto& fb : font->fallback_chain) if (CFStringRef fbs = CFStringCreateWithCString(nullptr, fb.c_str(), kCFStringEncodingUTF8)) { const void *fk = kCTFontFamilyNameAttribute, *fv = fbs;
if (CFDictionaryRef fa = CFDictionaryCreate(nullptr, &fk, &fv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)) { if (CTFontDescriptorRef fd = CTFontDescriptorCreateWithAttributes(fa)) { CFArrayAppendValue(casc, fd); CFRelease(fd); } CFRelease(fa); } CFRelease(fbs); }
if (CFArrayGetCount(casc) > 0) { const void *ck = kCTFontCascadeListAttribute, *cv = casc; if (CFDictionaryRef ca = CFDictionaryCreate(nullptr, &ck, &cv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)) {
if (CTFontDescriptorRef cd = CTFontDescriptorCreateWithAttributes(ca)) { if (CTFontRef fbb = CTFontCreateCopyWithAttributes(base, eff_px, nullptr, cd)) { CFRelease(base); base = fbb; } CFRelease(cd); } CFRelease(ca); } } CFRelease(casc); }
for (int s = 0; s < 4; ++s) { if (font->ct_fonts[s]) { CFRelease(font->ct_fonts[s]); font->ct_fonts[s] = nullptr; }
CTFontSymbolicTraits tr = ((s & 1) ? kCTFontBoldTrait : 0) | ((s & 2) ? kCTFontItalicTrait : 0); CTFontRef styled = tr ? CTFontCreateCopyWithSymbolicTraits(base, eff_px, nullptr, tr, tr) : nullptr;
font->ct_fonts[s] = styled ? styled : static_cast<CTFontRef>(CFRetain(base)); } CFRelease(base);
#else
std::string combined = font->family; for (const auto& fb : font->fallback_chain) { if (!combined.empty()) combined += ", ";
combined += fb; } const float eff_px = font->font_px * font->dpi_scale; for (int s = 0; s < 4; ++s) {
if (font->style_attrs[s]) { pango_attr_list_unref(font->style_attrs[s]); font->style_attrs[s] = nullptr; }
if (font->descs[s]) { pango_font_description_free(font->descs[s]); font->descs[s] = nullptr; }
PangoFontDescription* d = pango_font_description_new(); pango_font_description_set_family(d, combined.c_str());
pango_font_description_set_absolute_size(d, eff_px * PANGO_SCALE);
pango_font_description_set_weight(d, (s & 1) ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
pango_font_description_set_style(d, (s & 2) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL); font->descs[s] = d;
PangoAttrList* al = pango_attr_list_new(); pango_attr_list_insert(al, pango_attr_font_desc_new(d)); font->style_attrs[s] = al; }
#endif
}
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
std::wstring current_locale_wide_pal() {
    char buf[64]{};
    size_t n = kova_pal_text_get_locale(buf, sizeof(buf));
    if (!n || n >= sizeof(buf)) return {};
    std::wstring w(n, 0);
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buf, int(n), w.data(), int(n));
    if (written <= 0) return {};
    w.resize(written);
    return w;
}
uint32_t current_locale_hash32_pal() {
    char buf[64]{};
    size_t n = kova_pal_text_get_locale(buf, sizeof(buf));
    if (!n || n >= sizeof(buf)) return 0u;
    return hash_str32(std::string_view(buf, n));
}
bool rasterize_color_emoji_d2d(kova_pal_mono_font_t* font, const char* utf8, size_t len, const wchar_t* emoji_family, MonoCachedGlyph& out) {
if (!font || !font->dw_factory || !utf8 || len == 0) return false; if (!font->d2d_factory) {
const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED); if (hr_com == S_OK || hr_com == S_FALSE) font->com_initialized = true;
if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, font->d2d_factory.GetAddressOf())) || !font->d2d_factory) {
return false; } } if (!font->wic_factory) { if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
IID_PPV_ARGS(font->wic_factory.GetAddressOf()))) || !font->wic_factory) { return false; } }
const uint32_t target_w = std::max<uint32_t>(64u, static_cast<uint32_t>(std::ceil(font->cell_w_px * 3.0f)) + 16u);
const uint32_t target_h = std::max<uint32_t>(64u, static_cast<uint32_t>(std::ceil(font->cell_h_px * 2.0f)) + 16u);
if (!font->emoji_rt || font->emoji_bmp_w < target_w || font->emoji_bmp_h < target_h) { font->emoji_brush.Reset();
font->emoji_rt.Reset(); font->emoji_wic_bmp.Reset(); font->emoji_bmp_w = std::max(target_w, font->emoji_bmp_w);
font->emoji_bmp_h = std::max(target_h, font->emoji_bmp_h); if (FAILED(font->wic_factory->CreateBitmap(font->emoji_bmp_w, font->emoji_bmp_h,
GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand, font->emoji_wic_bmp.GetAddressOf())) || !font->emoji_wic_bmp) { return false; }
D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties( D2D1_RENDER_TARGET_TYPE_SOFTWARE,
D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
if (FAILED(font->d2d_factory->CreateWicBitmapRenderTarget(
font->emoji_wic_bmp.Get(), props, font->emoji_rt.GetAddressOf())) || !font->emoji_rt) { return false; }
if (FAILED(font->emoji_rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
font->emoji_brush.GetAddressOf())) || !font->emoji_brush) { return false; } }
const wchar_t* fam = (emoji_family && emoji_family[0] != L'\0') ? emoji_family : L"Segoe UI Emoji";
if (!font->emoji_format || font->emoji_format_family != fam) { font->emoji_format.Reset(); const float eff_px = font->font_px * font->dpi_scale;
const float emoji_em = std::max(8.0f, std::min(eff_px, font->cell_h_px * 0.88f));
if (FAILED(font->dw_factory->CreateTextFormat(fam, nullptr, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
emoji_em, current_locale_wide_pal().c_str(), font->emoji_format.GetAddressOf())) || !font->emoji_format) {
return false; } font->emoji_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); font->emoji_format_family = fam; }
int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), nullptr, 0); if (wlen <= 0) return false;
std::wstring wbuf(static_cast<size_t>(wlen), L'\0');
MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), wbuf.data(), wlen); Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
if (FAILED(font->dw_factory->CreateTextLayout(wbuf.data(), static_cast<UINT32>(wlen), font->emoji_format.Get(),
static_cast<float>(font->emoji_bmp_w), static_cast<float>(font->emoji_bmp_h), &layout)) || !layout) { return false; }
font->emoji_rt->BeginDraw(); font->emoji_rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
font->emoji_rt->DrawTextLayout(D2D1::Point2F(4.0f, 4.0f), layout.Get(), font->emoji_brush.Get(),
D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT); if (FAILED(font->emoji_rt->EndDraw())) return false;
WICRect lock_rect{0, 0, static_cast<INT>(font->emoji_bmp_w), static_cast<INT>(font->emoji_bmp_h)}; Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
if (FAILED(font->emoji_wic_bmp->Lock(&lock_rect, WICBitmapLockRead, &lock)) || !lock) return false; UINT cb_buf = 0, stride = 0;
BYTE* data = nullptr; if (FAILED(lock->GetStride(&stride)) || FAILED(lock->GetDataPointer(&cb_buf, &data)) || !data) return false;
uint32_t min_x = font->emoji_bmp_w, min_y = font->emoji_bmp_h, max_x = 0, max_y = 0; bool has_color = false;
for (uint32_t y = 0; y < font->emoji_bmp_h; ++y) { const uint8_t* row = data + static_cast<size_t>(y) * stride;
for (uint32_t x = 0; x < font->emoji_bmp_w; ++x) { const uint8_t* p = row + static_cast<size_t>(x) * 4u;
const uint8_t a = p[3]; if (a == 0u) continue; if (x < min_x) min_x = x; if (x > max_x) max_x = x;
if (y < min_y) min_y = y; if (y > max_y) max_y = y; if (!has_color && a >= 16u) { const int b = p[0], g = p[1], r = p[2];
if (std::abs(r - g) > 3 || std::abs(g - b) > 3 || std::abs(r - b) > 3) { has_color = true; } } } }
if (min_x > max_x || min_y > max_y || !has_color) return false; const uint32_t src_w = max_x - min_x + 1u;
const uint32_t src_h = max_y - min_y + 1u;
const uint32_t max_w = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(font->cell_w_px * 2.0f)));
const uint32_t max_h = std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(font->cell_h_px))); float scale = 1.0f;
if (src_w > max_w) scale = std::min(scale, static_cast<float>(max_w) / static_cast<float>(src_w));
if (src_h > max_h) scale = std::min(scale, static_cast<float>(max_h) / static_cast<float>(src_h));
const uint16_t dst_w = static_cast<uint16_t>(std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(src_w * scale))));
const uint16_t dst_h = static_cast<uint16_t>(std::max<uint32_t>(1u, static_cast<uint32_t>(std::round(src_h * scale)))); out = {};
out.valid = true; out.empty = false; out.is_color = true; out.w = dst_w; out.h = dst_h;
out.slab_offset = static_cast<uint32_t>(font->color_slab.size());
font->color_slab.resize(out.slab_offset + static_cast<size_t>(dst_w) * dst_h * 4u);
uint8_t* dst = font->color_slab.data() + out.slab_offset; for (uint32_t dy = 0; dy < dst_h; ++dy) {
const uint32_t sy = min_y + std::min(src_h - 1u, static_cast<uint32_t>((static_cast<float>(dy) + 0.5f) / scale));
const uint8_t* srow = data + static_cast<size_t>(sy) * stride; uint8_t* drow = dst + static_cast<size_t>(dy) * dst_w * 4u;
for (uint32_t dx = 0; dx < dst_w; ++dx) {
const uint32_t sx = min_x + std::min(src_w - 1u, static_cast<uint32_t>((static_cast<float>(dx) + 0.5f) / scale));
const uint8_t* sp = srow + static_cast<size_t>(sx) * 4u; const uint32_t a = sp[3];
uint8_t* dp = drow + static_cast<size_t>(dx) * 4u; if (a == 0u) { dp[0] = dp[1] = dp[2] = dp[3] = 0u;
} else if (a == 255u) { dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = 255u; } else {
dp[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(sp[2]) * 255u + a / 2u) / a));
dp[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(sp[1]) * 255u + a / 2u) / a));
dp[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (static_cast<uint32_t>(sp[0]) * 255u + a / 2u) / a));
dp[3] = static_cast<uint8_t>(a); } } } return true; }
#endif
MonoCachedGlyph rasterize_mono_utf8(kova_pal_mono_font_t* font, uint8_t style_idx, const char* utf8, size_t len) {
MonoCachedGlyph entry{}; entry.valid = true; if (len == 0 || (len == 1 && (utf8[0] == ' ' || utf8[0] == '\0'))) { entry.empty = true;
return entry; } const float eff_px = font->font_px * font->dpi_scale;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
auto rasterize_run_to_slab = [&](const DWRITE_GLYPH_RUN& run, uint16_t primary_gid) -> MonoCachedGlyph {
MonoCachedGlyph out{}; out.valid = true; out.glyph_id = primary_gid; Microsoft::WRL::ComPtr<IDWriteGlyphRunAnalysis> analysis;
if (FAILED(font->dw_factory->CreateGlyphRunAnalysis(
&run, 1.0f, nullptr, DWRITE_RENDERING_MODE_NATURAL, DWRITE_MEASURING_MODE_NATURAL, 0.0f, 0.0f, &analysis)) || !analysis) {
out.empty = true; return out; } RECT bounds{}; if (FAILED(analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds)) ||
bounds.right <= bounds.left || bounds.bottom <= bounds.top) { out.empty = true; return out; }
const uint16_t gw = static_cast<uint16_t>(bounds.right - bounds.left);
const uint16_t gh = static_cast<uint16_t>(bounds.bottom - bounds.top); const size_t ct_bytes = static_cast<size_t>(gw) * gh * 3u;
if (font->scratch_ct.size() < ct_bytes) font->scratch_ct.resize(ct_bytes);
if (FAILED(analysis->CreateAlphaTexture(DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds, font->scratch_ct.data(), static_cast<UINT32>(ct_bytes)))) {
out.empty = true; return out; } out.slab_offset = static_cast<uint32_t>(font->alpha_slab.size()); out.w = gw; out.h = gh;
out.bearing_x = static_cast<int16_t>(bounds.left); out.bearing_y = static_cast<int16_t>(bounds.top);
font->alpha_slab.resize(out.slab_offset + static_cast<size_t>(gw) * gh); uint8_t* dst = font->alpha_slab.data() + out.slab_offset;
const uint8_t* ct = font->scratch_ct.data(); for (size_t i = 0, n = static_cast<size_t>(gw) * gh; i < n; ++i) {
dst[i] = static_cast<uint8_t>((static_cast<uint32_t>(ct[i * 3]) + ct[i * 3 + 1] + ct[i * 3 + 2]) / 3u); } return out; };
const uint8_t s = style_idx & 3u; IDWriteFontFace* face = font->faces[s].Get(); const uint8_t b0 = static_cast<uint8_t>(utf8[0]);
const size_t expected_len = (b0 < 0x80u) ? 1u : ((b0 & 0xe0u) == 0xc0u ? 2u : ((b0 & 0xf0u) == 0xe0u ? 3u : 4u));
const wchar_t* preferred_emoji_family = L"Segoe UI Emoji"; for (const auto& fb : font->fallback_entries) {
if (fb.is_color_emoji && !fb.family.empty()) { preferred_emoji_family = fb.family.c_str(); break; } } if (len == expected_len) {
uint32_t cp = b0; if (len == 2) cp = ((b0 & 0x1fu) << 6) | (static_cast<uint8_t>(utf8[1]) & 0x3fu);
else if (len == 3) cp = ((b0 & 0x0fu) << 12) | ((static_cast<uint8_t>(utf8[1]) & 0x3fu) << 6) | (static_cast<uint8_t>(utf8[2]) & 0x3fu);
else if (len == 4) cp = ((b0 & 0x07u) << 18) | ((static_cast<uint8_t>(utf8[1]) & 0x3fu) << 12) | ((static_cast<uint8_t>(utf8[2]) & 0x3fu) << 6) | (static_cast<uint8_t>(utf8[3]) & 0x3fu);
if (cp >= 0x80u && is_likely_color_emoji_cp(cp)) { MonoCachedGlyph color_out{};
if (rasterize_color_emoji_d2d(font, utf8, len, preferred_emoji_family, color_out)) { return color_out; } } if (face) {
UINT16 gid = 0; if (SUCCEEDED(face->GetGlyphIndices(&cp, 1, &gid)) && gid != 0) { FLOAT advance = font->cell_w_px;
DWRITE_GLYPH_OFFSET goff{0.0f, 0.0f}; DWRITE_GLYPH_RUN run{}; run.fontFace = face; run.fontEmSize = eff_px; run.glyphCount = 1;
run.glyphIndices = &gid; run.glyphAdvances = &advance; run.glyphOffsets = &goff; return rasterize_run_to_slab(run, gid); }
} for (const auto& fb : font->fallback_entries) { IDWriteFontFace* fb_face = fb.faces[s] ? fb.faces[s].Get() : fb.faces[0].Get();
if (!fb_face) continue; UINT16 gid = 0; if (SUCCEEDED(fb_face->GetGlyphIndices(&cp, 1, &gid)) && gid != 0) {
if (fb.is_color_emoji) { MonoCachedGlyph color_out{};
if (rasterize_color_emoji_d2d(font, utf8, len, fb.family.c_str(), color_out)) { return color_out; } }
FLOAT advance = font->cell_w_px; DWRITE_GLYPH_OFFSET goff{0.0f, 0.0f}; DWRITE_GLYPH_RUN run{};
run.fontFace = fb_face; run.fontEmSize = eff_px; run.glyphCount = 1;
run.glyphIndices = &gid; run.glyphAdvances = &advance; run.glyphOffsets = &goff; return rasterize_run_to_slab(run, gid); }
} } else if (utf8_has_emoji_indicator(utf8, len)) { MonoCachedGlyph color_out{};
if (rasterize_color_emoji_d2d(font, utf8, len, preferred_emoji_family, color_out)) { return color_out; } } if (font->dw_factory) {
if (!font->dw_formats[s]) { const wchar_t* fam = font->dw_family.empty() ? L"Consolas" : font->dw_family.c_str();
const DWRITE_FONT_WEIGHT w = (s & 1u) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_REGULAR;
const DWRITE_FONT_STYLE st = (s & 2u) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
if (SUCCEEDED(font->dw_factory->CreateTextFormat(fam, nullptr, w, st, DWRITE_FONT_STRETCH_NORMAL, eff_px, current_locale_wide_pal().c_str(), &font->dw_formats[s])) && font->dw_formats[s]) {
font->dw_formats[s]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); } } if (font->dw_formats[s]) {
int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), nullptr, 0); if (wlen > 0) {
std::wstring wbuf(static_cast<size_t>(wlen), L'\0'); MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), wbuf.data(), wlen);
Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
if (SUCCEEDED(font->dw_factory->CreateTextLayout(wbuf.data(), static_cast<UINT32>(wlen), font->dw_formats[s].Get(),
(std::numeric_limits<float>::max)(), (std::numeric_limits<float>::max)(), &layout)) && layout) {
struct FallbackMonoRenderer final : IDWriteTextRenderer { decltype(rasterize_run_to_slab)* fn = nullptr;
MonoCachedGlyph result{}; bool captured = false; HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) || riid == __uuidof(IDWriteTextRenderer)) {
*ppv = this; return S_OK; } *ppv = nullptr; return E_NOINTERFACE; }
ULONG STDMETHODCALLTYPE AddRef() override { return 1; } ULONG STDMETHODCALLTYPE Release() override { return 1; }
HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* d) noexcept override { *d = TRUE; return S_OK; }
HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) noexcept override { *m = {1,0,0,1,0,0}; return S_OK; }
HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* p) noexcept override { *p = 1.0f; return S_OK; }
HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawGlyphRun(void*, FLOAT, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
const DWRITE_GLYPH_RUN_DESCRIPTION*, IUnknown*) noexcept override {
if (!captured && run && run->fontFace && run->glyphCount > 0) { captured = true;
result = (*fn)(*run, run->glyphIndices[0]); } return S_OK; } }; FallbackMonoRenderer renderer{};
renderer.fn = &rasterize_run_to_slab; (void)layout->Draw(nullptr, &renderer, 0.0f, 0.0f);
if (renderer.captured) return renderer.result; } } } } entry.empty = true; return entry;
#elif defined(__APPLE__)
CTFontRef base_ct = font->ct_fonts[style_idx & 3u]; if (!base_ct) { entry.empty = true; return entry; }
CFStringRef cfs = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(utf8), static_cast<CFIndex>(len), kCFStringEncodingUTF8, false);
if (!cfs) { entry.empty = true; return entry; } const void* keys[1] = {kCTFontAttributeName}; const void* vals[1] = {base_ct};
CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(nullptr, cfs, attrs) : nullptr;
CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : nullptr;
if (astr) CFRelease(astr); if (attrs) CFRelease(attrs); CFRelease(cfs); if (!line) { entry.empty = true; return entry; }
CGFloat asc = 0, dsc = 0, lead = 0; const double adv = CTLineGetTypographicBounds(line, &asc, &dsc, &lead);
const int gw = std::max(1, static_cast<int>(std::ceil(std::max(adv, double(font->cell_w_px)))));
const int gh = std::max(1, static_cast<int>(std::ceil(asc + dsc + 2.0)));
const bool try_color = (static_cast<uint8_t>(utf8[0]) >= 0x80u) && utf8_has_emoji_indicator(utf8, len);
if (try_color) { std::vector<uint8_t> pm(size_t(gw) * gh * 4u, 0); CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
CGContextRef ctx = cs ? CGBitmapContextCreate(pm.data(), gw, gh, 8, gw * 4u, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big) : nullptr;
if (ctx) { CGContextSetTextPosition(ctx, 0, dsc + 1.0); CTLineDraw(line, ctx); CGContextRelease(ctx);
entry.is_color = true; entry.w = uint16_t(gw); entry.h = uint16_t(gh); entry.slab_offset = uint32_t(font->color_slab.size());
font->color_slab.resize(entry.slab_offset + pm.size());
for (size_t i = 0; i < pm.size(); i += 4) { uint32_t a = pm[i + 3]; uint8_t* dp = font->color_slab.data() + entry.slab_offset + i;
if (!a) dp[0] = dp[1] = dp[2] = dp[3] = 0; else { dp[0] = uint8_t(std::min(255u, (pm[i] * 255u + a / 2) / a));
dp[1] = uint8_t(std::min(255u, (pm[i + 1] * 255u + a / 2) / a)); dp[2] = uint8_t(std::min(255u, (pm[i + 2] * 255u + a / 2) / a)); dp[3] = uint8_t(a); } }
} else entry.empty = true; if (cs) CGColorSpaceRelease(cs);
} else { std::vector<uint8_t> a8(size_t(gw) * gh, 0);
CGContextRef ctx = CGBitmapContextCreate(a8.data(), gw, gh, 8, gw, nullptr, kCGImageAlphaOnly);
if (ctx) { CGContextSetGrayFillColor(ctx, 1.0, 1.0); CGContextSetTextPosition(ctx, 0, dsc + 1.0); CTLineDraw(line, ctx); CGContextRelease(ctx);
entry.w = uint16_t(gw); entry.h = uint16_t(gh); entry.bearing_x = 0; entry.bearing_y = int16_t(-std::ceil(asc));
entry.slab_offset = uint32_t(font->alpha_slab.size()); font->alpha_slab.insert(font->alpha_slab.end(), a8.begin(), a8.end());
} else entry.empty = true; } CFRelease(line); return entry;
#else
(void)eff_px; PangoAttrList* attrs = font->style_attrs[style_idx & 3u];
GList* items = pango_itemize(font->pango_ctx, utf8, 0, static_cast<int>(len), attrs, nullptr);
if (!items) { entry.empty = true; return entry; } auto* first_item = static_cast<PangoItem*>(items->data);
if (!font->scratch_gs) font->scratch_gs = pango_glyph_string_new(); PangoGlyphString* gs = font->scratch_gs;
pango_shape_full(utf8 + first_item->offset, first_item->length, utf8, static_cast<int>(len), &first_item->analysis, gs);
PangoRectangle ink_rect{}, logical_rect{}; pango_glyph_string_extents(gs, first_item->analysis.font, &ink_rect, &logical_rect);
const int ink_x = PANGO_PIXELS_FLOOR(ink_rect.x); const int ink_y = PANGO_PIXELS_FLOOR(ink_rect.y);
const int ink_x2 = PANGO_PIXELS_CEIL(ink_rect.x + ink_rect.width); const int ink_y2 = PANGO_PIXELS_CEIL(ink_rect.y + ink_rect.height);
const int gw = ink_x2 - ink_x; const int gh = ink_y2 - ink_y; if (gs->num_glyphs <= 0 || gw <= 0 || gh <= 0 || gw > 4096 || gh > 4096) { entry.empty = true;
} else { entry.glyph_id = static_cast<uint16_t>(gs->glyphs[0].glyph & 0xffffu);
const bool try_color = (static_cast<uint8_t>(utf8[0]) >= 0x80u) && utf8_has_emoji_indicator(utf8, len); bool stored_color = false;
if (try_color) { if (!font->scratch_argb32 || gw > font->scratch_argb_w || gh > font->scratch_argb_h) {
if (font->scratch_argb32_cr) cairo_destroy(font->scratch_argb32_cr); if (font->scratch_argb32) cairo_surface_destroy(font->scratch_argb32);
font->scratch_argb_w = std::min(4096, std::max(std::max(64, font->scratch_argb_w * 2), gw));
font->scratch_argb_h = std::min(4096, std::max(std::max(64, font->scratch_argb_h * 2), gh));
font->scratch_argb32 = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, font->scratch_argb_w, font->scratch_argb_h);
font->scratch_argb32_cr = cairo_create(font->scratch_argb32); } cairo_t* cr = font->scratch_argb32_cr; if (font->scratch_argb32 && cr && cairo_surface_status(font->scratch_argb32) == CAIRO_STATUS_SUCCESS && cairo_status(cr) == CAIRO_STATUS_SUCCESS) { cairo_save(cr);
cairo_rectangle(cr, 0.0, 0.0, static_cast<double>(gw), static_cast<double>(gh)); cairo_clip(cr);
cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR); cairo_paint(cr); cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0); cairo_move_to(cr, -static_cast<double>(ink_x), -static_cast<double>(ink_y));
pango_cairo_show_glyph_string(cr, first_item->analysis.font, gs); cairo_restore(cr); cairo_surface_flush(font->scratch_argb32);
const uint8_t* src_argb = cairo_image_surface_get_data(font->scratch_argb32);
const int src_stride = cairo_image_surface_get_stride(font->scratch_argb32); bool has_color = false; const bool argb_ok = cairo_surface_status(font->scratch_argb32) == CAIRO_STATUS_SUCCESS && cairo_status(cr) == CAIRO_STATUS_SUCCESS && src_argb && src_stride >= gw * 4;
for (int ry = 0; argb_ok && ry < gh && !has_color; ++ry) {
const auto* row = reinterpret_cast<const uint32_t*>(src_argb + ry * src_stride); for (int rx = 0; rx < gw; ++rx) {
const uint32_t px = row[rx]; const int a = static_cast<int>((px >> 24) & 0xffu); if (a < 16) continue;
const int r = static_cast<int>((px >> 16) & 0xffu); const int g = static_cast<int>((px >> 8) & 0xffu);
const int b = static_cast<int>(px & 0xffu); if (std::abs(r - g) > 3 || std::abs(g - b) > 3 || std::abs(r - b) > 3) {
has_color = true; break; } } } if (has_color) { entry.is_color = true;
entry.slab_offset = static_cast<uint32_t>(font->color_slab.size()); entry.w = static_cast<uint16_t>(gw);
entry.h = static_cast<uint16_t>(gh); entry.bearing_x = static_cast<int16_t>(ink_x); entry.bearing_y = static_cast<int16_t>(ink_y);
font->color_slab.resize(entry.slab_offset + static_cast<size_t>(gw) * gh * 4u);
uint8_t* dst = font->color_slab.data() + entry.slab_offset; for (int ry = 0; ry < gh; ++ry) {
const auto* srow = reinterpret_cast<const uint32_t*>(src_argb + ry * src_stride);
uint8_t* drow = dst + static_cast<size_t>(ry) * gw * 4u; for (int rx = 0; rx < gw; ++rx) {
const uint32_t px = srow[rx]; const uint32_t a = (px >> 24) & 0xffu; const uint32_t r = (px >> 16) & 0xffu;
const uint32_t g = (px >> 8) & 0xffu; const uint32_t b = px & 0xffu;
uint8_t* dp = drow + static_cast<size_t>(rx) * 4u; if (a == 0u) { dp[0] = dp[1] = dp[2] = dp[3] = 0u;
} else if (a == 255u) { dp[0] = static_cast<uint8_t>(r); dp[1] = static_cast<uint8_t>(g); dp[2] = static_cast<uint8_t>(b); dp[3] = 255u; } else {
dp[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, (r * 255u + a / 2u) / a));
dp[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (g * 255u + a / 2u) / a));
dp[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (b * 255u + a / 2u) / a));
dp[3] = static_cast<uint8_t>(a); } } } stored_color = true; } } } if (!stored_color) {
if (!font->scratch_a8 || gw > font->scratch_w || gh > font->scratch_h) { if (font->scratch_cr) cairo_destroy(font->scratch_cr);
if (font->scratch_a8) cairo_surface_destroy(font->scratch_a8); font->scratch_w = std::min(4096, std::max(std::max(64, font->scratch_w * 2), gw));
font->scratch_h = std::min(4096, std::max(std::max(64, font->scratch_h * 2), gh));
font->scratch_a8 = cairo_image_surface_create(CAIRO_FORMAT_A8, font->scratch_w, font->scratch_h);
font->scratch_cr = cairo_create(font->scratch_a8); } cairo_t* cr = font->scratch_cr; if (!font->scratch_a8 || !cr || cairo_surface_status(font->scratch_a8) != CAIRO_STATUS_SUCCESS || cairo_status(cr) != CAIRO_STATUS_SUCCESS) { entry.empty = true; } else { cairo_save(cr);
cairo_rectangle(cr, 0.0, 0.0, static_cast<double>(gw), static_cast<double>(gh)); cairo_clip(cr);
cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR); cairo_paint(cr); cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0); cairo_move_to(cr, -static_cast<double>(ink_x), -static_cast<double>(ink_y));
pango_cairo_show_glyph_string(cr, first_item->analysis.font, gs); cairo_restore(cr); cairo_surface_flush(font->scratch_a8);
const uint8_t* src_a8 = cairo_image_surface_get_data(font->scratch_a8); const int src_stride = cairo_image_surface_get_stride(font->scratch_a8);
if (cairo_surface_status(font->scratch_a8) != CAIRO_STATUS_SUCCESS || cairo_status(cr) != CAIRO_STATUS_SUCCESS || !src_a8 || src_stride < gw) { entry.empty = true; } else { entry.slab_offset = static_cast<uint32_t>(font->alpha_slab.size()); entry.w = static_cast<uint16_t>(gw); entry.h = static_cast<uint16_t>(gh);
entry.bearing_x = static_cast<int16_t>(ink_x); entry.bearing_y = static_cast<int16_t>(ink_y);
font->alpha_slab.resize(entry.slab_offset + static_cast<size_t>(gw) * gh);
uint8_t* dst = font->alpha_slab.data() + entry.slab_offset; for (int ry = 0; ry < gh; ++ry) {
std::memcpy(dst + static_cast<size_t>(ry) * gw, src_a8 + ry * src_stride, static_cast<size_t>(gw)); } } } } }
for (GList* it = items; it != nullptr; it = it->next) { pango_item_free(static_cast<PangoItem*>(it->data)); } g_list_free(items); return entry;
#endif
} inline bool row_is_dirty(const kova_mono_grid_batch_c_t* batch, uint32_t row) {
if (batch->full_clear || !batch->dirty_row_bitset || batch->dirty_bitset_words == 0) return true; const uint32_t word_idx = row >> 6u;
if (word_idx >= batch->dirty_bitset_words) return false; return ((batch->dirty_row_bitset[word_idx] >> (row & 63u)) & 1ull) != 0ull; } }
struct kova_gpu_device { kova_ui_host_t* host = nullptr; uint32_t device_epoch = 1; bool lost = false; std::string lost_reason;
uint32_t active_textures = 0; std::vector<TextureRecord> textures; uint32_t next_slot_id = 1;
std::map<uint32_t, SurfaceSlotRecord> surface_slots; }; namespace {
TextureRecord* lookup_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t h) {
if (!dev || dev->lost || h.device_epoch != dev->device_epoch || h.slot >= dev->textures.size()) return nullptr;
auto& rec = dev->textures[h.slot]; return (rec.alive && rec.generation == h.generation && rec.device_epoch == h.device_epoch) ? &rec : nullptr; }
const TextureRecord* lookup_texture_const(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t h) {
if (!dev || dev->lost || h.device_epoch != dev->device_epoch || h.slot >= dev->textures.size()) return nullptr;
const auto& rec = dev->textures[h.slot]; return (rec.alive && rec.generation == h.generation && rec.device_epoch == h.device_epoch) ? &rec : nullptr; }
uint32_t invalidate_gpu_device_resources(kova_gpu_device_t* dev) {
if (!dev) return 0u;
uint32_t invalidated = 0u;
for (auto& rec : dev->textures) {
if (rec.alive) { rec.alive = false; rec.generation += 1; rec.rgba.clear(); rec.rgba.shrink_to_fit(); reset_texture_ring(&rec); invalidated += 1u; } }
dev->active_textures = 0u;
for (auto& [_, slot] : dev->surface_slots) slot.alive = false;
return invalidated; } struct AtlasGlyphKey {
uint32_t font_hash = 0; uint32_t glyph_id = 0; uint32_t size_q6 = 0; uint32_t scale_q6 = 0;
bool operator==(const AtlasGlyphKey&) const = default; }; struct AtlasGlyphKeyHash {
size_t operator()(const AtlasGlyphKey& k) const noexcept { size_t h = k.font_hash; h = (h * 1315423911u) ^ k.glyph_id;
h = (h * 2654435761u) ^ k.size_q6; h = (h * 2246822519u) ^ k.scale_q6; return h; } }; struct PackedGlyphVal {
uint32_t x = 0, y = 0, w = 0, h = 0; int32_t bearing_x = 0, bearing_y = 0; };
struct RunCacheKeyView { uint32_t font_hash, size_q6, scale_q6; std::string_view text; };
struct RunCacheKey { uint32_t font_hash = 0, size_q6 = 0, scale_q6 = 0; std::string text; bool operator==(const RunCacheKey&) const = default; };
struct RunCacheKeyHash { using is_transparent = void; static size_t mix(uint32_t f, uint32_t s, uint32_t c, std::string_view t) noexcept { return size_t(fnv1a_64(t)) ^ (size_t(f) * 2654435761u) ^ (size_t(s) << 16) ^ c; }
size_t operator()(const RunCacheKey& k) const noexcept { return mix(k.font_hash, k.size_q6, k.scale_q6, k.text); } size_t operator()(const RunCacheKeyView& k) const noexcept { return mix(k.font_hash, k.size_q6, k.scale_q6, k.text); } };
struct RunCacheKeyEq { using is_transparent = void; bool operator()(const RunCacheKey& a, const RunCacheKey& b) const noexcept { return a == b; }
bool operator()(const RunCacheKey& a, const RunCacheKeyView& b) const noexcept { return a.font_hash == b.font_hash && a.size_q6 == b.size_q6 && a.scale_q6 == b.scale_q6 && a.text == b.text; }
bool operator()(const RunCacheKeyView& a, const RunCacheKey& b) const noexcept { return (*this)(b, a); } }; }
struct kova_glyph_atlas { static constexpr size_t kMaxRunCacheEntries = 512u;
struct RunCacheEntry { std::vector<kova_shaped_glyph_c_t> glyphs; std::list<RunCacheKey>::iterator lru_it; };
uint32_t width = 0, height = 0, cursor_x = 1, cursor_y = 1, shelf_h = 0;
uint64_t cache_hits = 0, cache_misses = 0, missing_glyph_count = 0, upload_epoch = 0; std::vector<uint8_t> alpha;
std::unordered_map<AtlasGlyphKey, PackedGlyphVal, AtlasGlyphKeyHash> map; std::list<RunCacheKey> run_cache_lru;
std::unordered_map<RunCacheKey, RunCacheEntry, RunCacheKeyHash, RunCacheKeyEq> run_cache;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
Microsoft::WRL::ComPtr<IDWriteFactory> dw_factory;
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<IDWriteTextFormat>> dw_format_cache; std::wstring dw_default_mono;
#elif !defined(__APPLE__)
PangoFontMap* font_map = nullptr; PangoContext* pango_ctx = nullptr;
#endif
}; extern "C" { kova_pal_mono_font_t* kova_pal_mono_font_create_fallback( const char* primary_family_utf8,
const char* const* fallback_families_utf8, uint32_t fallback_count, float font_px, float dpi_scale) {
const float eff_px_chk = font_px * dpi_scale; if (!std::isfinite(font_px) || !std::isfinite(dpi_scale) || font_px <= 0.0f || dpi_scale <= 0.0f || !std::isfinite(eff_px_chk) || eff_px_chk <= 0.0f || eff_px_chk > 4096.0f) return nullptr; auto* font = new kova_pal_mono_font();
font->family = (primary_family_utf8 && primary_family_utf8[0] != '\0') ? primary_family_utf8 : "monospace"; font->font_px = font_px; font->dpi_scale = dpi_scale;
font->alpha_slab.reserve(65536); font->color_slab.reserve(16384); const float eff_px = font_px * dpi_scale;
build_normalized_fallback_chain(font->family, fallback_families_utf8, fallback_count, font->fallback_chain);
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
reinterpret_cast<IUnknown**>(font->dw_factory.GetAddressOf())))) { Microsoft::WRL::ComPtr<IDWriteFontCollection> sys_fonts;
font->dw_factory->GetSystemFontCollection(&sys_fonts, FALSE); UINT32 fam_idx = 0; BOOL exists = FALSE; if (sys_fonts) {
int wlen = MultiByteToWideChar(CP_UTF8, 0, font->family.c_str(), -1, nullptr, 0); std::wstring wfam(wlen > 0 ? wlen - 1 : 0, L'\0');
if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, font->family.c_str(), -1, wfam.data(), wlen);
sys_fonts->FindFamilyName(wfam.c_str(), &fam_idx, &exists); if (exists) { font->dw_family = wfam; }
else { sys_fonts->FindFamilyName(L"Cascadia Mono", &fam_idx, &exists); if (exists) font->dw_family = L"Cascadia Mono"; }
if (!exists) { sys_fonts->FindFamilyName(L"Consolas", &fam_idx, &exists); if (exists) font->dw_family = L"Consolas"; } if (exists) { Microsoft::WRL::ComPtr<IDWriteFontFamily> fam;
sys_fonts->GetFontFamily(fam_idx, &fam); if (fam) { const DWRITE_FONT_WEIGHT weights[4] = {
DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_BOLD};
const DWRITE_FONT_STYLE styles[4] = { DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STYLE_NORMAL,
DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STYLE_ITALIC}; for (int s = 0; s < 4; ++s) { Microsoft::WRL::ComPtr<IDWriteFont> dwf;
if (SUCCEEDED(fam->GetFirstMatchingFont(weights[s], DWRITE_FONT_STRETCH_NORMAL, styles[s], &dwf)) && dwf) {
dwf->CreateFontFace(&font->faces[s]); } } } } } if (font->faces[0]) { DWRITE_FONT_METRICS fm{}; font->faces[0]->GetMetrics(&fm);
const float scale = eff_px / static_cast<float>(std::max<UINT16>(1, fm.designUnitsPerEm)); UINT32 m_cp = 'M'; UINT16 m_gid = 0;
font->faces[0]->GetGlyphIndices(&m_cp, 1, &m_gid); DWRITE_GLYPH_METRICS gm{};
if (m_gid && SUCCEEDED(font->faces[0]->GetDesignGlyphMetrics(&m_gid, 1, &gm, FALSE))) {
font->cell_w_px = std::max(4.0f, std::round(gm.advanceWidth * scale)); } else { font->cell_w_px = std::max(4.0f, std::round(eff_px * 0.6f));
} font->baseline_px = std::ceil(fm.ascent * scale);
font->cell_h_px = std::max(8.0f, font->baseline_px + std::ceil((fm.descent + fm.lineGap) * scale)); } apply_mono_fallback_chain_platform(font); }
#elif defined(__APPLE__)
apply_mono_fallback_chain_platform(font);
if (font->ct_fonts[0]) { UniChar ch = '0'; CGGlyph gl = 0; CGSize adv{}; CTFontGetGlyphsForCharacters(font->ct_fonts[0], &ch, &gl, 1);
CTFontGetAdvancesForGlyphs(font->ct_fonts[0], kCTFontOrientationHorizontal, &gl, &adv, 1);
font->cell_w_px = std::max(4.0f, std::round(float(adv.width > 0 ? adv.width : eff_px * 0.6f)));
font->baseline_px = std::max(6.0f, std::ceil(float(CTFontGetAscent(font->ct_fonts[0]))));
font->cell_h_px = std::max(8.0f, font->baseline_px + std::ceil(float(CTFontGetDescent(font->ct_fonts[0]) + CTFontGetLeading(font->ct_fonts[0])))); }
#else
font->font_map = pango_cairo_font_map_get_default(); font->pango_ctx = pango_font_map_create_context(font->font_map);
apply_mono_fallback_chain_platform(font); font->scratch_gs = pango_glyph_string_new(); font->scratch_w = 64; font->scratch_h = 64;
font->scratch_a8 = cairo_image_surface_create(CAIRO_FORMAT_A8, font->scratch_w, font->scratch_h);
font->scratch_cr = cairo_create(font->scratch_a8);
// Measure the primary face alone so fixed-size emoji fallbacks cannot set the ASCII grid.
PangoFontDescription* primary = pango_font_description_copy(font->descs[0]);
pango_font_description_set_family(primary, font->family.c_str());
PangoFont* pf = pango_font_map_load_font(font->font_map, font->pango_ctx, primary);
pango_font_description_free(primary); if (pf) {
PangoFontMetrics* pm = pango_font_get_metrics(pf, nullptr); if (pm) {
const float cw = static_cast<float>(pango_font_metrics_get_approximate_digit_width(pm)) / PANGO_SCALE;
const float asc = static_cast<float>(pango_font_metrics_get_ascent(pm)) / PANGO_SCALE;
const float dsc = static_cast<float>(pango_font_metrics_get_descent(pm)) / PANGO_SCALE;
font->cell_w_px = std::max(4.0f, std::round(cw > 0.0f ? cw : eff_px * 0.6f)); font->baseline_px = std::max(6.0f, std::ceil(asc));
font->cell_h_px = std::max(8.0f, font->baseline_px + std::ceil(dsc)); pango_font_metrics_unref(pm); } g_object_unref(pf); }
#endif
for (uint32_t cp = 0x20u; cp <= 0x7eu; ++cp) { const char ch[2] = {static_cast<char>(cp), '\0'};
font->ascii_glyph[0][cp] = rasterize_mono_utf8(font, 0, ch, 1); font->ascii_glyph[1][cp] = rasterize_mono_utf8(font, 1, ch, 1); } return font; }
kova_pal_mono_font_t* kova_pal_mono_font_create(const char* family_utf8, float font_px, float dpi_scale) {
return kova_pal_mono_font_create_fallback(family_utf8, nullptr, 0, font_px, dpi_scale); }
bool kova_pal_mono_font_set_fallback_chain( kova_pal_mono_font_t* font, const char* const* fallback_families_utf8,
uint32_t fallback_count) { if (!font) return false;
build_normalized_fallback_chain(font->family, fallback_families_utf8, fallback_count, font->fallback_chain);
apply_mono_fallback_chain_platform(font); font->cp_cache.clear(); font->cluster_cache.clear(); font->color_slab.clear();
return true; } uint32_t kova_pal_mono_font_fallback_count(const kova_pal_mono_font_t* font) { if (!font) return 0u;
return static_cast<uint32_t>(font->fallback_chain.size()); } bool kova_pal_mono_font_fallback_name(
const kova_pal_mono_font_t* font, uint32_t index, char* out_utf8, size_t out_cap) {
if (!font || !out_utf8 || out_cap == 0 || index >= font->fallback_chain.size()) return false;
copy_cstr(out_utf8, out_cap, font->fallback_chain[index].c_str()); return true; }
void kova_pal_mono_font_destroy(kova_pal_mono_font_t* font) { if (!font) return;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
font->emoji_brush.Reset(); font->emoji_rt.Reset(); font->emoji_wic_bmp.Reset(); font->emoji_format.Reset(); font->wic_factory.Reset();
font->d2d_factory.Reset(); font->fallback_entries.clear(); const bool uninit_com = font->com_initialized; delete font;
if (uninit_com) CoUninitialize();
#elif defined(__APPLE__)
for (int s = 0; s < 4; ++s) if (font->ct_fonts[s]) CFRelease(font->ct_fonts[s]); delete font;
#else
if (font->scratch_argb32_cr) cairo_destroy(font->scratch_argb32_cr);
if (font->scratch_argb32) cairo_surface_destroy(font->scratch_argb32); if (font->scratch_cr) cairo_destroy(font->scratch_cr);
if (font->scratch_a8) cairo_surface_destroy(font->scratch_a8); if (font->scratch_gs) pango_glyph_string_free(font->scratch_gs);
for (int s = 0; s < 4; ++s) { if (font->style_attrs[s]) pango_attr_list_unref(font->style_attrs[s]);
if (font->descs[s]) pango_font_description_free(font->descs[s]); } if (font->pango_ctx) g_object_unref(font->pango_ctx); delete font;
#endif
} void kova_pal_mono_font_metrics(const kova_pal_mono_font_t* font, float* out_cell_w_px, float* out_cell_h_px,
float* out_baseline_px) { if (!font) return; if (out_cell_w_px) *out_cell_w_px = font->cell_w_px;
if (out_cell_h_px) *out_cell_h_px = font->cell_h_px; if (out_baseline_px) *out_baseline_px = font->baseline_px; }
kova_pal_surface_t* kova_pal_surface_wrap_rgba(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes) {
constexpr uint32_t kMaxDim = static_cast<uint32_t>(std::numeric_limits<int>::max()); if (!rgba_pixels || width_px == 0 || height_px == 0 || width_px > kMaxDim || height_px > kMaxDim || width_px > stride_bytes / 4u) return nullptr; auto* s = new kova_pal_surface();
s->rgba = rgba_pixels; s->width = width_px; s->height = height_px; s->stride = stride_bytes; return s; }
void kova_pal_surface_destroy(kova_pal_surface_t* surface) { delete surface; } static void apply_linear_scroll_memmove(uint8_t* rgba_pixels, uint32_t height_px, uint32_t stride_bytes,
uint32_t band_y0, uint32_t band_y1, int32_t delta_rows, uint32_t cell_h_px) {
if (!rgba_pixels || band_y0 >= band_y1 || band_y1 > height_px || delta_rows == 0 || cell_h_px == 0) return;
const uint32_t band_h = band_y1 - band_y0; const uint64_t abs_rows = delta_rows > 0 ? uint64_t(delta_rows) : uint64_t(-int64_t(delta_rows));
const uint64_t shift_px64 = abs_rows * cell_h_px; if (shift_px64 == 0 || shift_px64 >= band_h) return; const uint32_t shift_px = static_cast<uint32_t>(shift_px64);
const size_t move_bytes = static_cast<size_t>(band_h - shift_px) * stride_bytes; if (delta_rows > 0) {
std::memmove(rgba_pixels + static_cast<size_t>(band_y0) * stride_bytes,
rgba_pixels + static_cast<size_t>(band_y0 + shift_px) * stride_bytes, move_bytes); } else {
std::memmove(rgba_pixels + static_cast<size_t>(band_y0 + shift_px) * stride_bytes,
rgba_pixels + static_cast<size_t>(band_y0) * stride_bytes, move_bytes); } }
static bool draw_mono_grid_impl(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const RingRowMap& ring) {
constexpr uint32_t kMaxDim = static_cast<uint32_t>(std::numeric_limits<int>::max()); if (!rgba_pixels || !font || !batch || width_px == 0 || height_px == 0 || width_px > kMaxDim || height_px > kMaxDim || width_px > stride_bytes / 4u) return false;
const float cell_w = (std::isfinite(batch->cell_w_px) && batch->cell_w_px > 0.0f) ? batch->cell_w_px : font->cell_w_px;
const float cell_h = (std::isfinite(batch->cell_h_px) && batch->cell_h_px > 0.0f) ? batch->cell_h_px : font->cell_h_px;
const float baseline = (std::isfinite(batch->baseline_px) && batch->baseline_px > 0.0f) ? batch->baseline_px : font->baseline_px; const float pad = batch->padding_px; if (!std::isfinite(pad) || !std::isfinite(cell_w) || !std::isfinite(cell_h) || !std::isfinite(baseline) || cell_w <= 0.0f || cell_h <= 0.0f) return false;
const kova_ui_rgba_c_t def_bg = unpack_rgba8_be(batch->default_bg_rgba8);
if (batch->full_clear || !batch->dirty_row_bitset || batch->dirty_bitset_words == 0) {
RingRowMap identity{};
fill_rect_span_copy_ring(rgba_pixels, width_px, height_px, stride_bytes, 0, 0,
static_cast<int>(width_px), static_cast<int>(height_px), def_bg, identity); } else {
for (uint32_t r = 0; r < batch->rows; ++r) { if (!row_is_dirty(batch, r)) continue;
const int y0 = clamp_dim_i(std::floor(static_cast<double>(pad) + static_cast<double>(r) * cell_h), height_px); const int y1 = clamp_dim_i(std::ceil(static_cast<double>(pad) + static_cast<double>(r + 1u) * cell_h), height_px);
fill_rect_span_copy_ring(rgba_pixels, width_px, height_px, stride_bytes, 0, y0, static_cast<int>(width_px), y1, def_bg, ring); } }
/* Single-pass bg_spans: draw layer 0 immediately, collect tiny index lists for layers 1 and 2. */
uint32_t l1_stack[64], l2_stack[64]; uint32_t l1_count = 0, l2_count = 0; std::vector<uint32_t> l1_heap, l2_heap;
auto draw_one_span = [&](const kova_mono_bg_span_c_t& sp) { const float raw_y = pad + static_cast<float>(sp.row) * cell_h;
const kova_ui_rect_c_t r{pad + static_cast<float>(sp.start_col) * cell_w, raw_y, static_cast<float>(sp.span_cols) * cell_w, cell_h};
fill_rounded_rect_on_buffer_ring(rgba_pixels, width_px, height_px, stride_bytes, r, sp.radius_px, unpack_rgba8_be(sp.rgba8), ring); };
if (batch->bg_spans && batch->bg_span_count > 0) { for (uint32_t i = 0; i < batch->bg_span_count; ++i) {
const auto& sp = batch->bg_spans[i]; if (sp.span_cols == 0 || !row_is_dirty(batch, sp.row)) continue; if (sp.layer == 0u) {
draw_one_span(sp); } else if (sp.layer == 1u) { if (l1_count < 64u) l1_stack[l1_count++] = i;
else l1_heap.push_back(i); } else if (sp.layer == 2u) { if (l2_count < 64u) l2_stack[l2_count++] = i;
else l2_heap.push_back(i); } } } if (batch->images) { for (uint32_t i = 0; i < batch->image_count; ++i) {
const auto& im = batch->images[i]; if (im.z_index < 0 && im.rgba_ptr) { blit_rgba_on_buffer_ring(rgba_pixels, width_px, height_px, stride_bytes,
im.dst_px, im.rgba_ptr, im.width_px, im.height_px, ring); } } } if (batch->glyphs) {
for (uint32_t i = 0; i < batch->glyph_count; ++i) { const auto& gl = batch->glyphs[i];
if (!row_is_dirty(batch, gl.row)) continue; const uint8_t style = gl.style_flags & 3u; MonoCachedGlyph cached{};
if (gl.ext_cluster_id == 0 && gl.codepoint < 128u) { cached = font->ascii_glyph[style][gl.codepoint]; if (!cached.valid) {
const char ch[2] = {static_cast<char>(gl.codepoint), '\0'}; cached = rasterize_mono_utf8(font, style, ch, 1);
font->ascii_glyph[style][gl.codepoint] = cached; } } else if (gl.ext_cluster_id == 0) {
const uint64_t key = (static_cast<uint64_t>(style) << 32u) | gl.codepoint; const auto it = font->cp_cache.find(key);
if (it != font->cp_cache.end()) { cached = it->second; } else { char u8[5];
const size_t n = encode_utf8_cp(gl.codepoint, u8); cached = rasterize_mono_utf8(font, style, u8, n); font->cp_cache.emplace(key, cached); }
} else if (batch->ext_utf8_pool && (gl.ext_cluster_id - 1u) < batch->ext_utf8_pool_len) {
const char* cluster = batch->ext_utf8_pool + (gl.ext_cluster_id - 1u);
const size_t max_rem = batch->ext_utf8_pool_len - (gl.ext_cluster_id - 1u);
const size_t clen = strnlen(cluster, max_rem); const uint64_t key = (fnv1a_64({cluster, clen}) << 2u) | style;
const auto it = font->cluster_cache.find(key); if (it != font->cluster_cache.end()) { cached = it->second; } else {
cached = rasterize_mono_utf8(font, style, cluster, clen); font->cluster_cache.emplace(key, cached); } }
kova_ui_rgba_c_t fg = unpack_rgba8_be(gl.fg_rgba8); if ((gl.style_flags & 8u) != 0) {
fg.a = static_cast<uint8_t>((static_cast<uint32_t>(fg.a) * 165u) / 255u); } const double cell_x_d = static_cast<double>(pad) + static_cast<double>(gl.col) * cell_w;
const double cell_y_d = static_cast<double>(pad) + static_cast<double>(gl.row) * cell_h; const double span_w_d = static_cast<double>(std::max<uint8_t>(1, gl.cell_span)) * cell_w;
const int row_y0 = clamp_dim_i(std::floor(cell_y_d), height_px), row_y1 = clamp_dim_i(std::ceil(cell_y_d + cell_h), height_px); if (row_y1 <= row_y0 || cell_x_d + span_w_d + 4096.0 < 0.0 || cell_x_d - 4096.0 > static_cast<double>(width_px)) continue; if (!cached.empty && cached.w > 0 && cached.h > 0) {
if (cached.is_color) { const double scale = std::min(1.0, std::min(span_w_d / static_cast<double>(cached.w), static_cast<double>(cell_h) / static_cast<double>(cached.h)));
const double dw = std::max(1.0, static_cast<double>(cached.w) * scale), dh = std::max(1.0, static_cast<double>(cached.h) * scale);
const double cx0 = cell_x_d + std::max(0.0, (span_w_d - dw) * 0.5), cy0 = cell_y_d + std::max(0.0, (static_cast<double>(cell_h) - dh) * 0.5);
const int clip_x0 = clamp_dim_i(std::floor(cell_x_d), width_px), clip_x1 = clamp_dim_i(std::ceil(cell_x_d + span_w_d), width_px);
const int dx0 = std::max(clip_x0, clamp_dim_i(std::floor(cx0), width_px)), dy0 = std::max(row_y0, clamp_dim_i(std::floor(cy0), height_px));
const int dx1 = std::min(clip_x1, clamp_dim_i(std::ceil(cx0 + dw), width_px)), dy1 = std::min(row_y1, clamp_dim_i(std::ceil(cy0 + dh), height_px));
const uint8_t* cslab = font->color_slab.data() + cached.slab_offset; for (int y = dy0; y < dy1; ++y) {
const double v = ((static_cast<double>(y) + 0.5) - cy0) / dh; if (!(v >= 0.0 && v < 1.0)) continue; const int py = ring.active ? ring.phys_y(y) : y; if (py < 0 || py >= static_cast<int>(height_px)) continue;
const uint32_t sy = std::min<uint32_t>(cached.h - 1u, static_cast<uint32_t>(v * static_cast<double>(cached.h)));
const uint8_t* srow = cslab + static_cast<size_t>(sy) * cached.w * 4u; uint8_t* drow = rgba_pixels + static_cast<size_t>(py) * stride_bytes; for (int x = dx0; x < dx1; ++x) {
const double u = ((static_cast<double>(x) + 0.5) - cx0) / dw; if (!(u >= 0.0 && u < 1.0)) continue;
const uint32_t sx = std::min<uint32_t>(cached.w - 1u, static_cast<uint32_t>(u * static_cast<double>(cached.w)));
const uint8_t* sp = srow + static_cast<size_t>(sx) * 4u; if (sp[3] != 0u) {
blend_pixel_fast(drow + static_cast<size_t>(x) * 4u, {sp[0], sp[1], sp[2], sp[3]}, 255u); } } }
} else { const double gx0_d = std::round(cell_x_d) + cached.bearing_x;
double gy0_d = std::round(cell_y_d + baseline) + cached.bearing_y;
const bool row_unclipped = (std::floor(cell_y_d) >= 0.0 && std::ceil(cell_y_d + cell_h) <= static_cast<double>(height_px));
if (row_unclipped && static_cast<int>(cached.h) <= (row_y1 - row_y0)) {
const double max_gy0 = static_cast<double>(row_y1 - static_cast<int>(cached.h));
if (gy0_d < static_cast<double>(row_y0)) gy0_d = static_cast<double>(row_y0);
else if (gy0_d > max_gy0) gy0_d = max_gy0; }
const int64_t cell_x1 = static_cast<int64_t>(clamp_dim_i(std::ceil(cell_x_d + span_w_d), width_px));
if (gx0_d + cached.w > 0.0 && gx0_d < static_cast<double>(cell_x1) && gy0_d + cached.h > static_cast<double>(row_y0) && gy0_d < static_cast<double>(row_y1)) {
const int64_t gx0 = static_cast<int64_t>(gx0_d), gy0 = static_cast<int64_t>(gy0_d);
const int ry_begin = static_cast<int>(std::max<int64_t>(0, int64_t(row_y0) - gy0)), ry_end = static_cast<int>(std::min<int64_t>(cached.h, int64_t(row_y1) - gy0));
const int rx_begin = static_cast<int>(std::max<int64_t>(0, -gx0)), rx_end = static_cast<int>(std::min<int64_t>(cached.w, cell_x1 - gx0));
if (rx_begin < rx_end && ry_begin < ry_end) { const int dst_x0 = static_cast<int>(gx0 + rx_begin); const uint8_t* slab = font->alpha_slab.data() + cached.slab_offset; const uint32_t fg_a = fg.a;
const uint32_t fg_r = fg.r, fg_g = fg.g, fg_b = fg.b; for (int ry = ry_begin; ry < ry_end; ++ry) {
const int ly = static_cast<int>(gy0 + ry); const int py = ring.active ? ring.phys_y(ly) : ly; if (py < 0 || py >= static_cast<int>(height_px)) continue;
const uint8_t* srow = slab + static_cast<size_t>(ry) * cached.w; uint8_t* drow = rgba_pixels + static_cast<size_t>(py) * stride_bytes + static_cast<size_t>(dst_x0) * 4u;
if (fg_a == 255u) { for (int rx = rx_begin; rx < rx_end; ++rx) { const uint32_t a = srow[rx]; if (a == 0u) continue; uint8_t* p = drow + static_cast<size_t>(rx - rx_begin) * 4u; if (a == 255u) {
p[0] = static_cast<uint8_t>(fg_r); p[1] = static_cast<uint8_t>(fg_g); p[2] = static_cast<uint8_t>(fg_b); p[3] = 255u; } else if (p[3] == 255u) {
const uint32_t inv = 255u - a; p[0] = static_cast<uint8_t>((fg_r * a + p[0] * inv + 128u) >> 8u);
p[1] = static_cast<uint8_t>((fg_g * a + p[1] * inv + 128u) >> 8u);
p[2] = static_cast<uint8_t>((fg_b * a + p[2] * inv + 128u) >> 8u); } else { blend_pixel_fast(p, fg, a);
} } } else { for (int rx = rx_begin; rx < rx_end; ++rx) { const uint8_t a = srow[rx]; if (a != 0) blend_pixel_fast(drow + static_cast<size_t>(rx - rx_begin) * 4u, fg, a); } } } } } } }
if ((gl.style_flags & 4u) != 0) { const double uy_d = std::round(cell_y_d + baseline + 2.0);
if (uy_d >= 0.0 && uy_d < static_cast<double>(height_px)) { const int uy = static_cast<int>(uy_d); const int puy = ring.active ? ring.phys_y(uy) : uy; fill_rect_span_fast(rgba_pixels, width_px, height_px, stride_bytes,
clamp_dim_i(std::floor(cell_x_d), width_px), puy, clamp_dim_i(std::ceil(cell_x_d + span_w_d), width_px), puy + 1, fg); } } } } if (batch->images) {
for (uint32_t i = 0; i < batch->image_count; ++i) { const auto& im = batch->images[i]; if (im.z_index >= 0 && im.rgba_ptr) {
blit_rgba_on_buffer_ring(rgba_pixels, width_px, height_px, stride_bytes, im.dst_px, im.rgba_ptr, im.width_px, im.height_px, ring); } } }
for (uint32_t i = 0; i < l1_count; ++i) draw_one_span(batch->bg_spans[l1_stack[i]]);
for (uint32_t idx : l1_heap) draw_one_span(batch->bg_spans[idx]);
for (uint32_t i = 0; i < l2_count; ++i) draw_one_span(batch->bg_spans[l2_stack[i]]);
for (uint32_t idx : l2_heap) draw_one_span(batch->bg_spans[idx]); return true; }
bool kova_pal_draw_mono_grid_rgba_scroll(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll) {
constexpr uint32_t kMaxDim = static_cast<uint32_t>(std::numeric_limits<int>::max()); if (!rgba_pixels || !font || !batch || width_px == 0 || height_px == 0 || width_px > kMaxDim || height_px > kMaxDim || width_px > stride_bytes / 4u) return false;
const bool is_full = batch->full_clear || !batch->dirty_row_bitset || batch->dirty_bitset_words == 0;
if (!is_full && scroll && scroll->scroll_delta_rows != 0 && batch->rows > 0) {
const float cell_h = (std::isfinite(batch->cell_h_px) && batch->cell_h_px > 0.0f) ? batch->cell_h_px : font->cell_h_px;
const uint32_t vp_start = std::min(scroll->viewport_row_start, batch->rows); const uint32_t vp_max = batch->rows - vp_start;
const uint32_t vp_rows = (scroll->viewport_rows > 0) ? std::min(scroll->viewport_rows, vp_max) : vp_max;
const int64_t abs_d = scroll->scroll_delta_rows >= 0 ? int64_t(scroll->scroll_delta_rows) : -int64_t(scroll->scroll_delta_rows);
if (vp_rows > 0 && abs_d < int64_t(vp_rows) && std::isfinite(batch->padding_px) && std::isfinite(cell_h) && cell_h >= 1.0f && cell_h <= static_cast<float>(height_px)) { const uint32_t cell_h_u = static_cast<uint32_t>(std::round(cell_h));
const uint32_t y0 = static_cast<uint32_t>(clamp_dim_i(std::floor(static_cast<double>(batch->padding_px) + static_cast<double>(vp_start) * cell_h), height_px));
const uint32_t y1 = static_cast<uint32_t>(clamp_dim_i(std::ceil(static_cast<double>(batch->padding_px) + static_cast<double>(vp_start + vp_rows) * cell_h), height_px));
apply_linear_scroll_memmove(rgba_pixels, height_px, stride_bytes, y0, y1, scroll->scroll_delta_rows, cell_h_u); } }
RingRowMap identity{}; return draw_mono_grid_impl(rgba_pixels, width_px, height_px, stride_bytes, font, batch, identity); }
bool kova_pal_draw_mono_grid_rgba(uint8_t* rgba_pixels, uint32_t width_px, uint32_t height_px, uint32_t stride_bytes,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch) {
return kova_pal_draw_mono_grid_rgba_scroll(rgba_pixels, width_px, height_px, stride_bytes, font, batch, nullptr); }
bool kova_pal_draw_mono_grid_scroll(kova_pal_surface_t* surface, kova_pal_mono_font_t* font,
const kova_mono_grid_batch_c_t* batch, const kova_mono_grid_scroll_c_t* scroll) { if (!surface) return false;
return kova_pal_draw_mono_grid_rgba_scroll(surface->rgba, surface->width, surface->height, surface->stride, font, batch, scroll); }
bool kova_pal_draw_mono_grid(kova_pal_surface_t* surface, kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch) {
return kova_pal_draw_mono_grid_scroll(surface, font, batch, nullptr); }
bool kova_pal_draw_mono_grid_to_texture_scroll(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch,
const kova_mono_grid_scroll_c_t* scroll) { auto* rec = lookup_texture(dev, tex); if (!rec || !font || !batch) return false;
const bool is_full = batch->full_clear || !batch->dirty_row_bitset || batch->dirty_bitset_words == 0;
const float cell_h = (std::isfinite(batch->cell_h_px) && batch->cell_h_px > 0.0f) ? batch->cell_h_px : font->cell_h_px; const float pad = batch->padding_px; const bool geom_ok = std::isfinite(pad) && std::isfinite(cell_h);
const bool exact_int_rows = geom_ok && (pad >= 0.0f) && (pad <= static_cast<float>(rec->height)) && (cell_h >= 1.0f) && (cell_h <= static_cast<float>(rec->height)) && (std::fabs(pad - std::round(pad)) < 1e-4f) && (std::fabs(cell_h - std::round(cell_h)) < 1e-4f);
const uint32_t pad_u = exact_int_rows ? static_cast<uint32_t>(std::round(pad)) : 0u;
const uint32_t cell_h_u = (geom_ok && cell_h >= 1.0f && cell_h <= static_cast<float>(rec->height)) ? static_cast<uint32_t>(std::round(cell_h)) : 0u; auto ring_geom_ok = [&](const TextureRecord* r) -> bool { if (!r->ring_active) return true;
if (!exact_int_rows || r->ring_band_y0 >= r->ring_band_y1 || r->ring_band_y1 > r->height || r->ring_band_y0 < pad_u) return false;
return ((r->ring_band_y0 - pad_u) % cell_h_u == 0u) && ((r->ring_band_y1 - r->ring_band_y0) % cell_h_u == 0u) && (r->ring_origin_y % cell_h_u == 0u); }; if (is_full) { reset_texture_ring(rec);
} else if (scroll && scroll->scroll_delta_rows != 0 && batch->rows > 0) {
const uint32_t vp_start = std::min(scroll->viewport_row_start, batch->rows); const uint32_t vp_max = batch->rows - vp_start;
const uint32_t vp_rows = (scroll->viewport_rows > 0) ? std::min(scroll->viewport_rows, vp_max) : vp_max;
const int32_t delta = scroll->scroll_delta_rows; const int64_t abs_d = delta >= 0 ? int64_t(delta) : -int64_t(delta);
if (vp_rows > 0 && abs_d < int64_t(vp_rows)) { const uint64_t band_y0_64 = uint64_t(pad_u) + uint64_t(vp_start) * cell_h_u; const uint64_t band_y1_64 = band_y0_64 + uint64_t(vp_rows) * cell_h_u;
if (exact_int_rows && band_y1_64 <= rec->height) { const uint32_t band_y0 = uint32_t(band_y0_64), band_y1 = uint32_t(band_y1_64); if (rec->ring_active && (rec->ring_band_y0 != band_y0 || rec->ring_band_y1 != band_y1 || !ring_geom_ok(rec))) {
materialize_texture_ring(rec); } const uint32_t band_h = band_y1 - band_y0; if (delta > 0) {
const uint32_t shift_px = uint32_t(uint64_t(abs_d) * cell_h_u % band_h); rec->ring_origin_y = (rec->ring_origin_y + shift_px) % band_h; } else { const uint32_t shift_px = uint32_t(uint64_t(abs_d) * cell_h_u % band_h);
rec->ring_origin_y = (rec->ring_origin_y + band_h - shift_px) % band_h; } rec->ring_band_y0 = band_y0;
rec->ring_band_y1 = band_y1; rec->ring_active = (rec->ring_origin_y != 0u); } else { materialize_texture_ring(rec); if (geom_ok && cell_h_u > 0u) {
const uint32_t y0 = static_cast<uint32_t>(clamp_dim_i(std::floor(static_cast<double>(pad) + static_cast<double>(vp_start) * cell_h), rec->height));
const uint32_t y1 = static_cast<uint32_t>(clamp_dim_i(std::ceil(static_cast<double>(pad) + static_cast<double>(vp_start + vp_rows) * cell_h), rec->height));
apply_linear_scroll_memmove(rec->rgba.data(), rec->height, rec->width * 4u, y0, y1, delta, cell_h_u); } } }
} if (!is_full && rec->ring_active && !ring_geom_ok(rec)) { materialize_texture_ring(rec); } RingRowMap ring{};
if (rec->ring_active && rec->ring_origin_y != 0 && rec->ring_band_y0 < rec->ring_band_y1 && rec->ring_band_y1 <= rec->height) {
ring.origin_y = rec->ring_origin_y; ring.band_y0 = rec->ring_band_y0; ring.band_y1 = rec->ring_band_y1;
ring.band_h = rec->ring_band_y1 - rec->ring_band_y0; ring.active = true; }
return draw_mono_grid_impl(rec->rgba.data(), rec->width, rec->height, rec->width * 4u, font, batch, ring); }
bool kova_pal_scroll_blit_mono_grid_to_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch, int32_t scroll_delta_rows) {
kova_mono_grid_scroll_c_t scroll{scroll_delta_rows, 0u, 0u, 0u};
return kova_pal_draw_mono_grid_to_texture_scroll(dev, tex, font, batch, scroll_delta_rows != 0 ? &scroll : nullptr); }
bool kova_pal_draw_mono_grid_to_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_pal_mono_font_t* font, const kova_mono_grid_batch_c_t* batch) {
return kova_pal_draw_mono_grid_to_texture_scroll(dev, tex, font, batch, nullptr); }
void kova_pal_mono_grid_query_pipeline_caps(kova_mono_grid_pipeline_caps_c_t* out_caps) { if (!out_caps) return;
out_caps->abi_version = KOVA_MONO_GRID_PIPELINE_ABI_VERSION; out_caps->supports_ring_scroll_blit = true;
out_caps->supports_gpu_instanced = false; out_caps->supports_rgba8_color_emoji_atlas = true; out_caps->max_atlas_dim_px = 4096u; }
kova_native_pkg_status_c_t kova_native_pkg_probe_runtime(kova_native_runtime_probe_c_t* out_probe) {
if (!out_probe) return KOVA_PKG_ERR_INVALID_ARG; std::memset(out_probe, 0, sizeof(*out_probe));
out_probe->abi_version = KOVA_APP_INFRA_ABI_VERSION; out_probe->ptr_bytes = static_cast<uint32_t>(sizeof(void*));
out_probe->rect_bytes = static_cast<uint32_t>(sizeof(kova_ui_rect_c_t)); out_probe->rgba_bytes = static_cast<uint32_t>(sizeof(kova_ui_rgba_c_t));
if (out_probe->ptr_bytes != 8 || out_probe->rect_bytes != 16 || out_probe->rgba_bytes != 4) { return KOVA_PKG_ERR_LAYOUT_MISMATCH; }
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
out_probe->harfbuzz_linked = 1u; out_probe->pangocairo_linked = 1u; out_probe->webp_linked = KOVA_UI_HAS_WEBP ? 1u : 0u; out_probe->platform_text_linked = 1u;
copy_cstr(out_probe->harfbuzz_version, sizeof(out_probe->harfbuzz_version), "DirectWrite");
copy_cstr(out_probe->pango_version, sizeof(out_probe->pango_version), "DirectWrite");
copy_cstr(out_probe->cairo_version, sizeof(out_probe->cairo_version), "Direct2D-1.1"); return KOVA_PKG_OK;
#elif defined(__APPLE__)
out_probe->harfbuzz_linked = 1u; out_probe->pangocairo_linked = 1u; out_probe->webp_linked = KOVA_UI_HAS_WEBP ? 1u : 0u; out_probe->platform_text_linked = 1u;
copy_cstr(out_probe->harfbuzz_version, sizeof(out_probe->harfbuzz_version), "CoreText");
copy_cstr(out_probe->pango_version, sizeof(out_probe->pango_version), "CoreText");
copy_cstr(out_probe->cairo_version, sizeof(out_probe->cairo_version), "CoreGraphics"); return KOVA_PKG_OK;
#else
const char* hb_ver = hb_version_string(); const char* pango_ver = pango_version_string(); const char* cairo_ver = cairo_version_string();
out_probe->harfbuzz_linked = (hb_ver && hb_ver[0] != '\0') ? 1u : 0u; out_probe->pangocairo_linked = (pango_ver && cairo_ver) ? 1u : 0u;
#if KOVA_UI_HAS_WEBP
const int webp_ver = WebPGetEncoderVersion(); out_probe->webp_linked = (webp_ver > 0) ? 1u : 0u;
const bool webp_ok = (out_probe->webp_linked != 0u);
#else
out_probe->webp_linked = 0u; const bool webp_ok = true;
#endif
out_probe->platform_text_linked = out_probe->pangocairo_linked;
copy_cstr(out_probe->harfbuzz_version, sizeof(out_probe->harfbuzz_version), hb_ver);
copy_cstr(out_probe->pango_version, sizeof(out_probe->pango_version), pango_ver);
copy_cstr(out_probe->cairo_version, sizeof(out_probe->cairo_version), cairo_ver);
return (out_probe->harfbuzz_linked && out_probe->pangocairo_linked && webp_ok) ? KOVA_PKG_OK : KOVA_PKG_ERR_MISSING_ARTIFACT;
#endif
} kova_gpu_device_t* kova_gpu_device_create_for_host(kova_ui_host_t* host) { if (!host) return nullptr;
std::lock_guard<std::mutex> lock(g_host_device_mutex); if (g_registered_hosts.contains(host)) return nullptr;
g_registered_hosts.insert(host); auto* dev = new kova_gpu_device(); dev->host = host; return dev; }
void kova_gpu_device_destroy(kova_gpu_device_t* dev) { if (!dev) return; { std::lock_guard<std::mutex> lock(g_host_device_mutex);
g_registered_hosts.erase(dev->host); } delete dev; }
uint32_t kova_gpu_device_epoch(const kova_gpu_device_t* dev) { return dev ? dev->device_epoch : 0u; }
uint32_t kova_gpu_device_active_textures(const kova_gpu_device_t* dev) { return dev ? dev->active_textures : 0u; }
bool kova_gpu_device_is_lost(const kova_gpu_device_t* dev) { return dev ? dev->lost : true; }
bool kova_gpu_texture_create(kova_gpu_device_t* dev, uint32_t width, uint32_t height, kova_gpu_texture_handle_c_t* out_tex) {
if (!dev || dev->lost || !out_tex || width == 0 || height == 0 || width > 8192 || height > 8192) return false;
const size_t byte_len = static_cast<size_t>(width) * height * 4u; for (uint32_t i = 0; i < dev->textures.size(); ++i) {
auto& rec = dev->textures[i]; if (!rec.alive) { rec.generation += 1; rec.device_epoch = dev->device_epoch; rec.width = width;
rec.height = height; rec.alive = true; rec.rgba.assign(byte_len, 0); reset_texture_ring(&rec); dev->active_textures += 1;
*out_tex = {i, rec.generation, rec.device_epoch, width, height}; return true; } }
const uint32_t slot = static_cast<uint32_t>(dev->textures.size()); TextureRecord rec; rec.generation = 1;
rec.device_epoch = dev->device_epoch; rec.width = width; rec.height = height; rec.alive = true; rec.rgba.assign(byte_len, 0);
dev->textures.push_back(std::move(rec)); dev->active_textures += 1; *out_tex = {slot, 1, dev->device_epoch, width, height}; return true; }
bool kova_gpu_texture_resize(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t* inout_tex, uint32_t new_width, uint32_t new_height) {
if (!inout_tex || new_width == 0 || new_height == 0 || new_width > 8192 || new_height > 8192) return false;
auto* rec = lookup_texture(dev, *inout_tex); if (!rec) return false; rec->width = new_width; rec->height = new_height;
rec->rgba.assign(static_cast<size_t>(new_width) * new_height * 4u, 0); reset_texture_ring(rec); inout_tex->width = new_width; inout_tex->height = new_height;
return true; } bool kova_gpu_texture_release(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex) {
if (!dev || tex.slot >= dev->textures.size()) return false;
auto& rec = dev->textures[tex.slot];
if (!rec.alive || rec.generation != tex.generation || rec.device_epoch != tex.device_epoch) return false;
rec.alive = false; rec.generation += 1; rec.rgba.clear(); rec.rgba.shrink_to_fit(); reset_texture_ring(&rec);
if (dev->active_textures > 0) dev->active_textures -= 1; return true; }
bool kova_gpu_clear_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, kova_ui_rgba_c_t clear_color) {
auto* rec = lookup_texture(dev, tex); if (!rec) return false; reset_texture_ring(rec); const uint32_t word = pack_rgba_native(clear_color);
std::fill_n(reinterpret_cast<uint32_t*>(rec->rgba.data()), static_cast<size_t>(rec->width) * rec->height, word); return true; }
bool kova_gpu_render_triangle(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, kova_gpu_vertex2d_c_t v0, kova_gpu_vertex2d_c_t v1,
kova_gpu_vertex2d_c_t v2) { auto* rec = lookup_texture(dev, tex); if (!rec) return false;
if (!std::isfinite(v0.x) || !std::isfinite(v0.y) || !std::isfinite(v1.x) || !std::isfinite(v1.y) ||
!std::isfinite(v2.x) || !std::isfinite(v2.y)) return false;
if (rec->ring_active) materialize_texture_ring(rec);
const auto edge = [](float ax, float ay, float bx, float by, float px, float py) -> float {
return (px - ax) * (by - ay) - (py - ay) * (bx - ax); }; const float area = edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
if (!std::isfinite(area) || std::fabs(area) < 1e-4f) return false;
const float min_x_coord = std::max(0.0f, std::min({v0.x, v1.x, v2.x}));
const float max_x_coord = std::min(static_cast<float>(rec->width - 1), std::max({v0.x, v1.x, v2.x}));
const float min_y_coord = std::max(0.0f, std::min({v0.y, v1.y, v2.y}));
const float max_y_coord = std::min(static_cast<float>(rec->height - 1), std::max({v0.y, v1.y, v2.y}));
if (min_x_coord > max_x_coord || min_y_coord > max_y_coord) return true;
const int min_x = static_cast<int>(std::floor(min_x_coord));
const int max_x = static_cast<int>(std::ceil(max_x_coord));
const int min_y = static_cast<int>(std::floor(min_y_coord));
const int max_y = static_cast<int>(std::ceil(max_y_coord));
constexpr float kSubOffsets[4][2] = {{0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}}; for (int y = min_y; y <= max_y; ++y) {
for (int x = min_x; x <= max_x; ++x) { float ar = 0.0f, ag = 0.0f, ab = 0.0f, aa = 0.0f; int hits = 0; for (const auto& off : kSubOffsets) {
const float px = static_cast<float>(x) + off[0], py = static_cast<float>(y) + off[1];
const float w0 = edge(v1.x, v1.y, v2.x, v2.y, px, py) / area; const float w1 = edge(v2.x, v2.y, v0.x, v0.y, px, py) / area;
const float w2 = edge(v0.x, v0.y, v1.x, v1.y, px, py) / area; if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
ar += w0 * v0.color.r + w1 * v1.color.r + w2 * v2.color.r; ag += w0 * v0.color.g + w1 * v1.color.g + w2 * v2.color.g;
ab += w0 * v0.color.b + w1 * v1.color.b + w2 * v2.color.b; aa += w0 * v0.color.a + w1 * v1.color.a + w2 * v2.color.a; ++hits; } }
if (hits > 0) { const float inv = 1.0f / static_cast<float>(hits); const kova_ui_rgba_c_t s{
static_cast<uint8_t>(std::clamp(ar * inv + 0.5f, 0.0f, 255.0f)), static_cast<uint8_t>(std::clamp(ag * inv + 0.5f, 0.0f, 255.0f)),
static_cast<uint8_t>(std::clamp(ab * inv + 0.5f, 0.0f, 255.0f)),
static_cast<uint8_t>(std::clamp((aa * inv) * (hits / 4.0f) + 0.5f, 0.0f, 255.0f)), };
blend_pixel_fast(rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4u, s); } } } return true; }
bool kova_gpu_texture_readback_rgba(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, uint8_t* out_rgba, size_t buf_len) {
const auto* rec = lookup_texture_const(dev, tex); if (!rec || !out_rgba || buf_len < rec->rgba.size()) return false;
readback_texture_linear(rec, out_rgba); return true; }
size_t kova_gpu_texture_encode_png(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex, uint8_t* out_png, size_t buf_cap) {
const auto* rec = lookup_texture_const(dev, tex); if (!rec) return 0; std::vector<uint8_t> linear_tmp;
const uint8_t* src = rec->rgba.data(); if (rec->ring_active && rec->ring_origin_y != 0) { linear_tmp.resize(rec->rgba.size());
readback_texture_linear(rec, linear_tmp.data()); src = linear_tmp.data(); } const auto bytes = encode_rgba_to_png(src, rec->width, rec->height);
if (out_png && buf_cap >= bytes.size() && !bytes.empty()) { std::memcpy(out_png, bytes.data(), bytes.size()); } return bytes.size(); }
uint32_t kova_gpu_simulate_device_lost(kova_gpu_device_t* dev, const char* reason) {
if (!dev) return 0u;
dev->lost = true;
dev->lost_reason = reason ? reason : "driver_reset";
return invalidate_gpu_device_resources(dev); }
uint32_t kova_gpu_recover_device(kova_gpu_device_t* dev) {
if (!dev) return 0u;
if (!dev->lost) return dev->device_epoch;
(void)invalidate_gpu_device_resources(dev);
dev->device_epoch += 1u;
dev->lost = false;
dev->lost_reason.clear();
return dev->device_epoch; } kova_glyph_atlas_t* kova_glyph_atlas_create(uint32_t width, uint32_t height) {
if (width < 64 || height < 64 || width > 4096 || height > 4096) return nullptr; auto* atlas = new kova_glyph_atlas(); atlas->width = width;
atlas->height = height; atlas->alpha.assign(static_cast<size_t>(width) * height, 0);
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
reinterpret_cast<IUnknown**>(atlas->dw_factory.GetAddressOf()))) && atlas->dw_factory) { Microsoft::WRL::ComPtr<IDWriteFontCollection> sys_fonts;
if (SUCCEEDED(atlas->dw_factory->GetSystemFontCollection(&sys_fonts, FALSE)) && sys_fonts) { UINT32 idx = 0; BOOL exists = FALSE;
if (SUCCEEDED(sys_fonts->FindFamilyName(L"Cascadia Mono", &idx, &exists)) && exists) {
atlas->dw_default_mono = L"Cascadia Mono"; } else { atlas->dw_default_mono = L"Consolas"; } } else { atlas->dw_default_mono = L"Consolas"; } }
#elif !defined(__APPLE__)
atlas->font_map = pango_cairo_font_map_new(); atlas->pango_ctx = pango_font_map_create_context(atlas->font_map);
#endif
return atlas; } void kova_glyph_atlas_destroy(kova_glyph_atlas_t* atlas) { if (!atlas) return;
#if !defined(__APPLE__) && !(defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D))
if (atlas->pango_ctx) g_object_unref(atlas->pango_ctx); if (atlas->font_map) g_object_unref(atlas->font_map);
#endif
delete atlas; } static void reset_glyph_atlas_page(kova_glyph_atlas_t* atlas) {
if (!atlas) return;
std::fill(atlas->alpha.begin(), atlas->alpha.end(), static_cast<uint8_t>(0));
atlas->cursor_x = 1u; atlas->cursor_y = 1u; atlas->shelf_h = 0u;
atlas->map.clear(); atlas->run_cache.clear(); atlas->run_cache_lru.clear();
atlas->upload_epoch += 1u; }
static bool try_alloc_atlas_slot(kova_glyph_atlas_t* atlas, uint32_t gw, uint32_t gh, bool allow_reset,
bool& did_reset, uint32_t& out_x, uint32_t& out_y, uint32_t& out_shelf_h) {
did_reset = false;
if (!atlas || gw == 0u || gh == 0u || atlas->width < 3u || atlas->height < 3u ||
gw > atlas->width - 2u || gh > atlas->height - 2u) return false;
uint32_t px = atlas->cursor_x, py = atlas->cursor_y, sh = atlas->shelf_h;
if (px + gw + 1u > atlas->width) { py += sh; px = 1u; sh = 0u; }
if (py + gh + 1u > atlas->height) {
if (!allow_reset) return false;
reset_glyph_atlas_page(atlas);
did_reset = true;
px = atlas->cursor_x; py = atlas->cursor_y; sh = atlas->shelf_h;
if (px + gw + 1u > atlas->width || py + gh + 1u > atlas->height) return false; }
out_x = px; out_y = py; out_shelf_h = sh; return true; }
size_t kova_glyph_atlas_shape_run( kova_glyph_atlas_t* atlas, const char* font_family, float font_size_px, float dpi_scale,
const char* utf8_text, size_t utf8_len, kova_shaped_glyph_c_t* out_glyphs, size_t max_glyphs) {
if (!atlas || !utf8_text || utf8_len == 0 || !std::isfinite(font_size_px) || !std::isfinite(dpi_scale) ||
font_size_px <= 0.0f || dpi_scale <= 0.0f) return 0;
const std::string_view fam_sv = (font_family && font_family[0] != '\0') ? font_family : "sans-serif";
const uint32_t font_hash = hash_str32(fam_sv); const uint32_t size_q6 = quantize_q6(font_size_px);
const uint32_t scale_q6 = quantize_q6(dpi_scale); const RunCacheKeyView rview{font_hash, size_q6, scale_q6, std::string_view(utf8_text, utf8_len)};
const auto rit = atlas->run_cache.find(rview); if (rit != atlas->run_cache.end()) {
atlas->run_cache_lru.splice(atlas->run_cache_lru.begin(), atlas->run_cache_lru, rit->second.lru_it);
const auto& cached = rit->second.glyphs;
for (const auto& cg : cached) { if (cg.is_missing_glyph) atlas->missing_glyph_count += 1;
if (cg.atlas_w > 0 && cg.atlas_h > 0) atlas->cache_hits += 1; } if (out_glyphs) { const size_t ncopy = std::min(max_glyphs, cached.size());
std::memcpy(out_glyphs, cached.data(), ncopy * sizeof(kova_shaped_glyph_c_t)); } return cached.size(); }
std::vector<kova_shaped_glyph_c_t> built;
bool run_cacheable = true;
for (int attempt = 0; attempt < 2; ++attempt) {
built.clear(); run_cacheable = true;
bool allow_reset = (attempt == 0);
bool restart_after_reset = false;
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
if (atlas->dw_factory) { const float effective_px = font_size_px * dpi_scale;
const uint32_t locale_hash = current_locale_hash32_pal();
const uint64_t fmt_key = (static_cast<uint64_t>(font_hash ^ (locale_hash * 0x9e3779b9u)) << 32u) | quantize_q6(effective_px); Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
if (auto fit = atlas->dw_format_cache.find(fmt_key); fit != atlas->dw_format_cache.end()) { fmt = fit->second; } else {
std::wstring wfam; if (fam_sv == "sans-serif" || fam_sv == "system-ui" || fam_sv == "ui-sans-serif") { wfam = L"Segoe UI";
} else if (fam_sv == "serif" || fam_sv == "ui-serif") { wfam = L"Georgia"; } else if (fam_sv == "monospace" || fam_sv == "ui-monospace") {
wfam = atlas->dw_default_mono.empty() ? L"Consolas" : atlas->dw_default_mono; } else {
int wflen = MultiByteToWideChar(CP_UTF8, 0, fam_sv.data(), static_cast<int>(fam_sv.size()), nullptr, 0); if (wflen > 0) {
wfam.resize(static_cast<size_t>(wflen));
MultiByteToWideChar(CP_UTF8, 0, fam_sv.data(), static_cast<int>(fam_sv.size()), wfam.data(), wflen); } else {
wfam = L"Segoe UI"; } } std::wstring locale_w = current_locale_wide_pal();
if (SUCCEEDED(atlas->dw_factory->CreateTextFormat(
wfam.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
DWRITE_FONT_STRETCH_NORMAL, effective_px, locale_w.c_str(), &fmt)) && fmt) { fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
atlas->dw_format_cache.emplace(fmt_key, fmt); } } if (fmt) { std::wstring wtext; std::vector<uint32_t> u16_to_u8;
wtext.reserve(utf8_len); u16_to_u8.reserve(utf8_len + 1); for (size_t pos = 0; pos < utf8_len; ) {
const uint8_t c0 = static_cast<uint8_t>(utf8_text[pos]); uint32_t cp = 0xfffdu; size_t adv = 1; if (c0 < 0x80u) { cp = c0;
} else if ((c0 & 0xe0u) == 0xc0u && pos + 1 < utf8_len) { cp = ((c0 & 0x1fu) << 6) | (static_cast<uint8_t>(utf8_text[pos + 1]) & 0x3fu); adv = 2;
} else if ((c0 & 0xf0u) == 0xe0u && pos + 2 < utf8_len) { cp = ((c0 & 0x0fu) << 12) | ((static_cast<uint8_t>(utf8_text[pos + 1]) & 0x3fu) << 6) |
(static_cast<uint8_t>(utf8_text[pos + 2]) & 0x3fu); adv = 3; } else if ((c0 & 0xf8u) == 0xf0u && pos + 3 < utf8_len) {
cp = ((c0 & 0x07u) << 18) | ((static_cast<uint8_t>(utf8_text[pos + 1]) & 0x3fu) << 12) |
((static_cast<uint8_t>(utf8_text[pos + 2]) & 0x3fu) << 6) | (static_cast<uint8_t>(utf8_text[pos + 3]) & 0x3fu);
adv = 4; } if (cp <= 0xffffu) { wtext.push_back(static_cast<wchar_t>(cp));
u16_to_u8.push_back(static_cast<uint32_t>(pos)); } else if (cp <= 0x10ffffu) { const uint32_t v = cp - 0x10000u;
wtext.push_back(static_cast<wchar_t>(0xd800u | (v >> 10))); u16_to_u8.push_back(static_cast<uint32_t>(pos));
wtext.push_back(static_cast<wchar_t>(0xdc00u | (v & 0x3ffu))); u16_to_u8.push_back(static_cast<uint32_t>(pos)); }
pos += adv; } u16_to_u8.push_back(static_cast<uint32_t>(utf8_len)); Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
if (!wtext.empty() && SUCCEEDED(atlas->dw_factory->CreateTextLayout( wtext.data(), static_cast<UINT32>(wtext.size()), fmt.Get(),
(std::numeric_limits<float>::max)(), (std::numeric_limits<float>::max)(), &layout)) && layout) {
struct AtlasGlyphRunCollector final : IDWriteTextRenderer { kova_glyph_atlas_t* atlas = nullptr; uint32_t font_hash = 0;
uint32_t size_q6 = 0; uint32_t scale_q6 = 0; float dpi_scale = 1.0f; const std::vector<uint32_t>* u16_to_u8 = nullptr;
const std::wstring* wtext = nullptr; std::vector<kova_shaped_glyph_c_t>* out = nullptr;
bool* allow_reset = nullptr; bool* restart_after_reset = nullptr; bool* run_cacheable = nullptr;
HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
riid == __uuidof(IDWriteTextRenderer)) { *ppv = this; return S_OK; } *ppv = nullptr; return E_NOINTERFACE; }
ULONG STDMETHODCALLTYPE AddRef() override { return 1; } ULONG STDMETHODCALLTYPE Release() override { return 1; }
HRESULT STDMETHODCALLTYPE IsPixelSnappingDisabled(void*, BOOL* isDisabled) noexcept override { *isDisabled = TRUE;
return S_OK; } HRESULT STDMETHODCALLTYPE GetCurrentTransform(void*, DWRITE_MATRIX* m) noexcept override {
*m = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}; return S_OK; }
HRESULT STDMETHODCALLTYPE GetPixelsPerDip(void*, FLOAT* ppd) noexcept override { *ppd = 1.0f; return S_OK; }
HRESULT STDMETHODCALLTYPE DrawUnderline(void*, FLOAT, FLOAT, const DWRITE_UNDERLINE*, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawStrikethrough(void*, FLOAT, FLOAT, const DWRITE_STRIKETHROUGH*, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawInlineObject(void*, FLOAT, FLOAT, IDWriteInlineObject*, BOOL, BOOL, IUnknown*) noexcept override { return S_OK; }
HRESULT STDMETHODCALLTYPE DrawGlyphRun( void*, FLOAT, FLOAT, DWRITE_MEASURING_MODE, const DWRITE_GLYPH_RUN* run,
const DWRITE_GLYPH_RUN_DESCRIPTION* desc, IUnknown*) noexcept override {
if (*restart_after_reset || !run || !run->fontFace || run->glyphCount == 0) return S_OK;
const uint32_t face_salt = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(run->fontFace) >> 4u);
const uint32_t run_pos = desc ? desc->textPosition : 0u; const uint32_t run_len = desc ? desc->stringLength : 0u;
const UINT16* cmap = desc ? desc->clusterMap : nullptr; for (UINT32 gi = 0; gi < run->glyphCount; ++gi) {
uint32_t u16_idx = run_pos; if (cmap && run_len > 0) { for (uint32_t ci = 0; ci < run_len; ++ci) {
if (cmap[ci] == gi) { u16_idx = run_pos + ci; break; } } }
const uint32_t cluster_byte = (u16_idx < u16_to_u8->size()) ? (*u16_to_u8)[u16_idx] : 0u;
const wchar_t src_ch = (u16_idx < wtext->size()) ? (*wtext)[u16_idx] : L' ';
const bool is_space = (src_ch == L' ' || src_ch == L'\t' || src_ch == L'\n' || src_ch == L'\r');
const uint16_t gid = run->glyphIndices[gi]; bool is_missing = (gid == 0 && !is_space);
if (is_missing) atlas->missing_glyph_count += 1; PackedGlyphVal packed{}; if (!is_space) {
const AtlasGlyphKey key{font_hash ^ face_salt, gid, size_q6, scale_q6};
if (const auto found = atlas->map.find(key); found != atlas->map.end()) { atlas->cache_hits += 1;
packed = found->second; } else { FLOAT adv = run->glyphAdvances ? run->glyphAdvances[gi] : 0.0f;
DWRITE_GLYPH_OFFSET goff{0.0f, 0.0f}; DWRITE_GLYPH_RUN single{}; single.fontFace = run->fontFace;
single.fontEmSize = run->fontEmSize; single.glyphCount = 1; single.glyphIndices = &gid;
single.glyphAdvances = &adv; single.glyphOffsets = &goff; single.isSideways = run->isSideways;
single.bidiLevel = run->bidiLevel; Microsoft::WRL::ComPtr<IDWriteGlyphRunAnalysis> analysis;
RECT bounds{}; if (SUCCEEDED(atlas->dw_factory->CreateGlyphRunAnalysis( &single, 1.0f, nullptr, DWRITE_RENDERING_MODE_NATURAL,
DWRITE_MEASURING_MODE_NATURAL, 0.0f, 0.0f, &analysis)) && analysis &&
SUCCEEDED(analysis->GetAlphaTextureBounds(DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds)) && bounds.right > bounds.left && bounds.bottom > bounds.top) {
const uint32_t gw = static_cast<uint32_t>(bounds.right - bounds.left); const uint32_t gh = static_cast<uint32_t>(bounds.bottom - bounds.top);
uint32_t px = 0u, py = 0u, sh = 0u; bool did_reset = false;
if (try_alloc_atlas_slot(atlas, gw, gh, *allow_reset, did_reset, px, py, sh)) {
if (did_reset) { *allow_reset = false; if (!out->empty()) { *restart_after_reset = true; return S_OK; } }
std::vector<uint8_t> ct(static_cast<size_t>(gw) * gh * 3u, 0); if (SUCCEEDED(analysis->CreateAlphaTexture(
DWRITE_TEXTURE_CLEARTYPE_3x1, &bounds, ct.data(), static_cast<UINT32>(ct.size())))) { for (uint32_t ry = 0; ry < gh; ++ry) {
uint8_t* dst = atlas->alpha.data() + static_cast<size_t>(py + ry) * atlas->width + px;
const uint8_t* src = ct.data() + static_cast<size_t>(ry) * gw * 3u; for (uint32_t rx = 0; rx < gw; ++rx) { dst[rx] = static_cast<uint8_t>(
(static_cast<uint32_t>(src[rx * 3]) + src[rx * 3 + 1] + src[rx * 3 + 2]) / 3u); } } packed = PackedGlyphVal{px, py, gw, gh, static_cast<int32_t>(bounds.left),
static_cast<int32_t>(bounds.top)}; atlas->cursor_x = px + gw + 1u; atlas->cursor_y = py; atlas->shelf_h = std::max(sh, gh + 1u); atlas->cache_misses += 1;
atlas->upload_epoch += 1; atlas->map.emplace(key, packed); } } }
if (packed.w == 0u || packed.h == 0u) { *run_cacheable = false; if (!is_missing) { is_missing = true; atlas->missing_glyph_count += 1; } } } }
kova_shaped_glyph_c_t g{}; g.glyph_id = gid; g.cluster_byte = cluster_byte;
g.x_advance = (run->glyphAdvances ? run->glyphAdvances[gi] : 0.0f) / dpi_scale;
g.x_offset = (run->glyphOffsets ? run->glyphOffsets[gi].advanceOffset : 0.0f) / dpi_scale;
g.y_offset = (run->glyphOffsets ? -run->glyphOffsets[gi].ascenderOffset : 0.0f) / dpi_scale;
g.atlas_x = packed.x; g.atlas_y = packed.y; g.atlas_w = packed.w; g.atlas_h = packed.h;
g.bearing_x = packed.bearing_x; g.bearing_y = packed.bearing_y; g.is_missing_glyph = is_missing;
out->push_back(g); } return S_OK; } }; AtlasGlyphRunCollector collector{}; collector.atlas = atlas;
collector.font_hash = font_hash; collector.size_q6 = size_q6; collector.scale_q6 = scale_q6;
collector.dpi_scale = dpi_scale; collector.u16_to_u8 = &u16_to_u8; collector.wtext = &wtext; collector.out = &built;
collector.allow_reset = &allow_reset; collector.restart_after_reset = &restart_after_reset; collector.run_cacheable = &run_cacheable;
(void)layout->Draw(nullptr, &collector, 0.0f, 0.0f); } } }
#elif defined(__APPLE__)
const float eff = font_size_px * dpi_scale; const std::string fam_str = (fam_sv == "monospace") ? "Menlo" : std::string(fam_sv);
CFStringRef fn = CFStringCreateWithCString(nullptr, fam_str.c_str(), kCFStringEncodingUTF8); CTFontRef ctf = fn ? CTFontCreateWithName(fn, eff, nullptr) : nullptr; if (fn) CFRelease(fn);
if (!ctf) ctf = CTFontCreateWithName(CFSTR("Helvetica"), eff, nullptr);
for (size_t pos = 0; ctf && pos < utf8_len && !restart_after_reset;) { size_t cpos = pos; uint32_t cp = 0; decode_utf8_at(utf8_text, utf8_len, pos, cp);
UniChar u[2]{}; CFIndex ulen = 1; if (cp <= 0xffffu) u[0] = UniChar(cp); else if (cp <= 0x10ffffu) { uint32_t sv = cp - 0x10000u; u[0] = UniChar(0xd800u + (sv >> 10)); u[1] = UniChar(0xdc00u + (sv & 0x3ffu)); ulen = 2; } else u[0] = 0xfffdu;
CGGlyph gids[2]{0, 0}; bool ok_g = CTFontGetGlyphsForCharacters(ctf, u, gids, ulen); const bool is_space = (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r'); CTFontRef draw_f = ctf, fb_f = nullptr;
if (!ok_g && !is_space) if (CFStringRef cs_cp = CFStringCreateWithCharacters(nullptr, u, ulen)) { fb_f = CTFontCreateForString(ctf, cs_cp, CFRangeMake(0, ulen)); CFRelease(cs_cp); if (fb_f && CTFontGetGlyphsForCharacters(fb_f, u, gids, ulen)) { ok_g = true; draw_f = fb_f; } }
CGGlyph gid = gids[0]; bool is_missing = (!ok_g && !is_space); if (is_missing) atlas->missing_glyph_count += 1; CGSize adv{}; CTFontGetAdvancesForGlyphs(draw_f, kCTFontOrientationHorizontal, &gid, &adv, 1);
uint32_t fb_salt = 0u; if (draw_f != ctf) if (CFStringRef ps = CTFontCopyPostScriptName(draw_f)) { char psb[256]{}; if (CFStringGetCString(ps, psb, sizeof(psb), kCFStringEncodingUTF8)) fb_salt = hash_str32(psb) ^ 0x9e3779b9u; else { const CFIndex need = CFStringGetMaximumSizeForEncoding(CFStringGetLength(ps), kCFStringEncodingUTF8) + 1; std::string dyn(size_t(need > 0 ? need : 1), '\0'); if (CFStringGetCString(ps, dyn.data(), need, kCFStringEncodingUTF8)) fb_salt = hash_str32(dyn.c_str()) ^ 0x9e3779b9u; } CFRelease(ps); }
PackedGlyphVal pk{}; if (!is_space && gid) { AtlasGlyphKey k{font_hash ^ fb_salt, gid, size_q6, scale_q6};
if (auto fd = atlas->map.find(k); fd != atlas->map.end()) { atlas->cache_hits += 1; pk = fd->second; } else { CGRect bb = CTFontGetBoundingRectsForGlyphs(draw_f, kCTFontOrientationHorizontal, &gid, nullptr, 1);
if (std::isfinite(bb.origin.x) && std::isfinite(bb.origin.y) && std::isfinite(bb.size.width) && std::isfinite(bb.size.height) && bb.size.width >= 0.0 && bb.size.height >= 0.0 && std::ceil(bb.size.width) + 4.0 <= double(atlas->width) && std::ceil(bb.size.height) + 4.0 <= double(atlas->height)) {
const uint32_t gw = std::max(1u, uint32_t(std::ceil(bb.size.width)) + 2u), gh = std::max(1u, uint32_t(std::ceil(bb.size.height)) + 2u); uint32_t px = 0u, py = 0u, sh = 0u; bool did_reset = false;
if (try_alloc_atlas_slot(atlas, gw, gh, allow_reset, did_reset, px, py, sh)) { if (did_reset) { allow_reset = false; if (!built.empty()) { restart_after_reset = true; if (fb_f) CFRelease(fb_f); break; } }
std::vector<uint8_t> a8(size_t(gw) * gh, 0); CGContextRef ctx = CGBitmapContextCreate(a8.data(), gw, gh, 8, gw, nullptr, kCGImageAlphaOnly);
if (ctx) { CGContextSetGrayFillColor(ctx, 1, 1); CGPoint pt{-bb.origin.x + 1, -bb.origin.y + 1}; CTFontDrawGlyphs(draw_f, &gid, &pt, 1, ctx); CGContextRelease(ctx);
for (uint32_t ry = 0; ry < gh; ++ry) std::memcpy(atlas->alpha.data() + size_t(py + ry) * atlas->width + px, a8.data() + size_t(ry) * gw, gw);
pk = {px, py, gw, gh, int32_t(std::floor(bb.origin.x)), int32_t(-std::ceil(bb.origin.y + bb.size.height))}; atlas->cursor_x = px + gw + 1u; atlas->cursor_y = py; atlas->shelf_h = std::max(sh, gh + 1u); atlas->cache_misses += 1; atlas->upload_epoch += 1; atlas->map.emplace(k, pk); } } }
if (pk.w == 0u || pk.h == 0u) { run_cacheable = false; if (!is_missing) { is_missing = true; atlas->missing_glyph_count += 1; } } } }
if (fb_f) CFRelease(fb_f); built.push_back({gid, uint32_t(cpos), float(adv.width) / dpi_scale, 0, 0, pk.x, pk.y, pk.w, pk.h, pk.bearing_x, pk.bearing_y, is_missing}); } if (ctf) CFRelease(ctf);
#else
const float effective_px = font_size_px * dpi_scale; PangoFontDescription* desc = pango_font_description_new();
pango_font_description_set_family(desc, std::string(fam_sv).c_str());
pango_font_description_set_absolute_size(desc, effective_px * PANGO_SCALE); PangoAttrList* attrs = pango_attr_list_new();
pango_attr_list_insert(attrs, pango_attr_font_desc_new(desc));
GList* items = pango_itemize(atlas->pango_ctx, utf8_text, 0, static_cast<int>(utf8_len), attrs, nullptr);
for (GList* it = items; it != nullptr; it = it->next) { auto* item = static_cast<PangoItem*>(it->data);
if (!restart_after_reset) {
PangoGlyphString* gs = pango_glyph_string_new();
pango_shape_full(utf8_text + item->offset, item->length, utf8_text, static_cast<int>(utf8_len), &item->analysis, gs);
const uint32_t face_salt = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(item->analysis.font) >> 4u);
for (int gi = 0; gi < gs->num_glyphs; ++gi) { const PangoGlyphInfo& info = gs->glyphs[gi]; const uint32_t raw_glyph = info.glyph;
const bool is_empty = (raw_glyph == PANGO_GLYPH_EMPTY);
bool is_missing = ((raw_glyph & PANGO_GLYPH_UNKNOWN_FLAG) != 0) || (raw_glyph == 0); if (is_missing) atlas->missing_glyph_count += 1;
PackedGlyphVal packed{}; if (!is_empty) { const AtlasGlyphKey key{font_hash ^ face_salt, raw_glyph, size_q6, scale_q6};
const auto found = atlas->map.find(key); if (found != atlas->map.end()) { atlas->cache_hits += 1; packed = found->second; } else {
PangoRectangle ink_rect{}, logical_rect{}; pango_font_get_glyph_extents(item->analysis.font, raw_glyph, &ink_rect, &logical_rect);
const int ink_x = PANGO_PIXELS_FLOOR(ink_rect.x); const int ink_y = PANGO_PIXELS_FLOOR(ink_rect.y);
const uint32_t gw = static_cast<uint32_t>(std::max(1, PANGO_PIXELS_CEIL(ink_rect.x + ink_rect.width) - ink_x));
const uint32_t gh = static_cast<uint32_t>(std::max(1, PANGO_PIXELS_CEIL(ink_rect.y + ink_rect.height) - ink_y));
uint32_t px = 0u, py = 0u, sh = 0u; bool did_reset = false;
if (try_alloc_atlas_slot(atlas, gw, gh, allow_reset, did_reset, px, py, sh)) {
if (did_reset) { allow_reset = false; if (!built.empty()) { restart_after_reset = true; break; } }
cairo_surface_t* tmp = cairo_image_surface_create(CAIRO_FORMAT_A8, static_cast<int>(gw), static_cast<int>(gh));
cairo_t* cr = tmp ? cairo_create(tmp) : nullptr;
if (tmp && cr && cairo_surface_status(tmp) == CAIRO_STATUS_SUCCESS && cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE); cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.0);
cairo_paint(cr); cairo_set_operator(cr, CAIRO_OPERATOR_OVER); cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
PangoGlyphString* single = pango_glyph_string_new(); pango_glyph_string_set_size(single, 1); single->glyphs[0] = info;
single->glyphs[0].geometry.x_offset = 0; single->glyphs[0].geometry.y_offset = 0;
cairo_move_to(cr, -static_cast<double>(ink_x), -static_cast<double>(ink_y)); pango_cairo_show_glyph_string(cr, item->analysis.font, single);
pango_glyph_string_free(single); cairo_surface_flush(tmp); const uint8_t* src_a8 = cairo_image_surface_get_data(tmp);
const int src_stride = cairo_image_surface_get_stride(tmp); if (cairo_surface_status(tmp) == CAIRO_STATUS_SUCCESS && cairo_status(cr) == CAIRO_STATUS_SUCCESS && src_a8 && src_stride >= static_cast<int>(gw)) { for (uint32_t ry = 0; ry < gh; ++ry) {
std::memcpy(atlas->alpha.data() + static_cast<size_t>(py + ry) * atlas->width + px, src_a8 + ry * src_stride, gw); }
packed = PackedGlyphVal{px, py, gw, gh, ink_x, ink_y};
atlas->cursor_x = px + gw + 1u; atlas->cursor_y = py; atlas->shelf_h = std::max(sh, gh + 1u); atlas->cache_misses += 1; atlas->upload_epoch += 1;
atlas->map.emplace(key, packed); } }
if (cr) cairo_destroy(cr); if (tmp) cairo_surface_destroy(tmp); }
if (packed.w == 0u || packed.h == 0u) { run_cacheable = false; if (!is_missing) { is_missing = true; atlas->missing_glyph_count += 1; } } } }
kova_shaped_glyph_c_t g{}; g.glyph_id = raw_glyph;
g.cluster_byte = static_cast<uint32_t>(item->offset + gs->log_clusters[gi]);
g.x_advance = (static_cast<float>(info.geometry.width) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
g.x_offset = (static_cast<float>(info.geometry.x_offset) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
g.y_offset = (static_cast<float>(info.geometry.y_offset) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
g.atlas_x = packed.x; g.atlas_y = packed.y; g.atlas_w = packed.w; g.atlas_h = packed.h;
g.bearing_x = packed.bearing_x; g.bearing_y = packed.bearing_y; g.is_missing_glyph = is_missing; built.push_back(g); }
pango_glyph_string_free(gs); }
pango_item_free(item); } g_list_free(items); pango_attr_list_unref(attrs); pango_font_description_free(desc);
#endif
if (!restart_after_reset) break; }
if (out_glyphs && !built.empty()) { const size_t ncopy = std::min(max_glyphs, built.size());
std::memcpy(out_glyphs, built.data(), ncopy * sizeof(kova_shaped_glyph_c_t)); } const size_t total = built.size();
if (run_cacheable && !built.empty()) {
if (atlas->run_cache.size() >= kova_glyph_atlas::kMaxRunCacheEntries && !atlas->run_cache_lru.empty()) {
atlas->run_cache.erase(atlas->run_cache_lru.back());
atlas->run_cache_lru.pop_back(); }
RunCacheKey rkey{font_hash, size_q6, scale_q6, std::string(utf8_text, utf8_len)}; atlas->run_cache_lru.push_front(rkey);
atlas->run_cache.emplace(std::move(rkey), kova_glyph_atlas::RunCacheEntry{std::move(built), atlas->run_cache_lru.begin()}); }
return total; }
void kova_glyph_atlas_get_stats(const kova_glyph_atlas_t* atlas, kova_glyph_atlas_stats_c_t* out_stats) { if (!atlas || !out_stats) return;
*out_stats = {atlas->width, atlas->height, atlas->cache_hits, atlas->cache_misses, atlas->missing_glyph_count, atlas->upload_epoch}; }
uint8_t kova_glyph_atlas_sample_alpha(const kova_glyph_atlas_t* atlas, uint32_t x, uint32_t y) {
if (!atlas || x >= atlas->width || y >= atlas->height) return 0; return atlas->alpha[static_cast<size_t>(y) * atlas->width + x]; }
uint32_t kova_surface_slot_mount(kova_gpu_device_t* dev, uint32_t host_kind, uint32_t ownership_mode,
kova_ui_rect_c_t logical_bounds, float dpi_scale, float opacity) {
if (!dev || dev->lost || !is_finite_rect(logical_bounds) || logical_bounds.w <= 0.0f || logical_bounds.h <= 0.0f ||
!std::isfinite(dpi_scale) || dpi_scale <= 0.0f || dpi_scale > 8.0f ||
!std::isfinite(opacity) || opacity < 0.0f || opacity > 1.0f) return 0;
uint32_t px_w = 0u, px_h = 0u;
if (!compute_backing_pixel_dim(logical_bounds.w, dpi_scale, px_w) ||
!compute_backing_pixel_dim(logical_bounds.h, dpi_scale, px_h)) return 0;
kova_gpu_texture_handle_c_t tex{};
if (!kova_gpu_texture_create(dev, px_w, px_h, &tex)) return 0; const uint32_t slot_id = dev->next_slot_id++;
dev->surface_slots[slot_id] = {slot_id, host_kind, ownership_mode, logical_bounds, logical_bounds,
dpi_scale, opacity, px_w, px_h, tex, true}; return slot_id; }
bool kova_surface_slot_set_clip_and_opacity(kova_gpu_device_t* dev, uint32_t slot_id, kova_ui_rect_c_t scissor_clip, float opacity) {
if (!dev || dev->lost || !is_finite_rect(scissor_clip) || scissor_clip.w < 0.0f || scissor_clip.h < 0.0f ||
!std::isfinite(opacity) || opacity < 0.0f || opacity > 1.0f) return false;
auto it = dev->surface_slots.find(slot_id);
if (it == dev->surface_slots.end() || !it->second.alive) return false; it->second.scissor_clip = scissor_clip; it->second.opacity = opacity;
return true; } bool kova_surface_slot_move_resize(kova_gpu_device_t* dev, uint32_t slot_id,
kova_ui_rect_c_t logical_bounds, float dpi_scale) {
if (!dev || dev->lost || !is_finite_rect(logical_bounds) || logical_bounds.w <= 0.0f || logical_bounds.h <= 0.0f ||
!std::isfinite(dpi_scale) || dpi_scale <= 0.0f || dpi_scale > 8.0f) return false;
auto it = dev->surface_slots.find(slot_id);
if (it == dev->surface_slots.end() || !it->second.alive) return false;
uint32_t px_w = 0u, px_h = 0u;
if (!compute_backing_pixel_dim(logical_bounds.w, dpi_scale, px_w) ||
!compute_backing_pixel_dim(logical_bounds.h, dpi_scale, px_h)) return false;
if (!kova_gpu_texture_resize(dev, &it->second.texture, px_w, px_h)) return false; it->second.logical_bounds = logical_bounds;
it->second.scissor_clip = logical_bounds; it->second.dpi_scale = dpi_scale; it->second.pixel_width = px_w; it->second.pixel_height = px_h;
return true; } bool kova_surface_slot_get_info(const kova_gpu_device_t* dev, uint32_t slot_id, kova_surface_slot_info_c_t* out_info) {
if (!dev || !out_info) return false; const auto it = dev->surface_slots.find(slot_id); if (it == dev->surface_slots.end()) return false;
const auto& r = it->second; *out_info = {r.slot_id, r.host_kind, r.ownership_mode, r.logical_bounds, r.scissor_clip,
r.dpi_scale, r.opacity, r.pixel_width, r.pixel_height, r.texture, r.alive}; return true; }
bool kova_surface_slot_unmount(kova_gpu_device_t* dev, uint32_t slot_id) { if (!dev) return false;
auto it = dev->surface_slots.find(slot_id); if (it == dev->surface_slots.end() || !it->second.alive) return false;
(void)kova_gpu_texture_release(dev, it->second.texture); it->second.alive = false; return true; }
bool kova_render_2d_fill_rounded_rect(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t rect, float radius, kova_ui_rgba_c_t color) { auto* rec = lookup_texture(dev, tex);
if (!rec || !is_finite_rect(rect) || !std::isfinite(radius) || rect.w <= 0.0f || rect.h <= 0.0f || radius < 0.0f) return false; if (rec->ring_active) materialize_texture_ring(rec);
fill_rounded_rect_on_buffer(rec->rgba.data(), rec->width, rec->height, rec->width * 4u, rect, radius, color); return true; }
bool kova_render_2d_stroke_border(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t rect, float radius, float border_width, kova_ui_rgba_c_t color) { auto* rec = lookup_texture(dev, tex);
if (!rec || !is_finite_rect(rect) || !std::isfinite(radius) || !std::isfinite(border_width) || rect.w <= 0.0f || rect.h <= 0.0f || radius < 0.0f || border_width <= 0.0f) return false;
if (rec->ring_active) materialize_texture_ring(rec); if (radius <= 0.05f) {
const int x0 = std::max(0, static_cast<int>(std::floor(rect.x + 0.001f)));
const int y0 = std::max(0, static_cast<int>(std::floor(rect.y + 0.001f)));
const int x1 = std::min(static_cast<int>(rec->width), static_cast<int>(std::ceil(rect.x + rect.w - 0.001f)));
const int y1 = std::min(static_cast<int>(rec->height), static_cast<int>(std::ceil(rect.y + rect.h - 0.001f)));
const int bw = std::max(1, static_cast<int>(std::round(border_width))); const int top_y1 = std::min(y1, y0 + bw);
const int bot_y0 = std::max(top_y1, y1 - bw); const int left_x1 = std::min(x1, x0 + bw);
const int right_x0 = std::max(left_x1, x1 - bw); const uint32_t stride = rec->width * 4u;
fill_rect_span_fast(rec->rgba.data(), rec->width, rec->height, stride, x0, y0, x1, top_y1, color);
fill_rect_span_fast(rec->rgba.data(), rec->width, rec->height, stride, x0, bot_y0, x1, y1, color);
fill_rect_span_fast(rec->rgba.data(), rec->width, rec->height, stride, x0, top_y1, left_x1, bot_y0, color);
fill_rect_span_fast(rec->rgba.data(), rec->width, rec->height, stride, right_x0, top_y1, x1, bot_y0, color); return true; }
const float half_bw = border_width * 0.5f; const int x0 = std::max(0, static_cast<int>(std::floor(rect.x - half_bw - 1.0f)));
const int y0 = std::max(0, static_cast<int>(std::floor(rect.y - half_bw - 1.0f)));
const int x1 = std::min(static_cast<int>(rec->width), static_cast<int>(std::ceil(rect.x + rect.w + half_bw + 1.0f)));
const int y1 = std::min(static_cast<int>(rec->height), static_cast<int>(std::ceil(rect.y + rect.h + half_bw + 1.0f)));
for (int y = y0; y < y1; ++y) { for (int x = x0; x < x1; ++x) {
const float sdf = rounded_rect_sdf(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, rect, radius);
const float cov = std::clamp(0.5f - (std::fabs(sdf + half_bw) - half_bw), 0.0f, 1.0f); if (cov > 0.0f) {
blend_pixel_fast(rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4u, color, static_cast<uint32_t>(cov * 255.0f + 0.5f)); } }
} return true; } bool kova_render_2d_blit_rgba_image(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_ui_rect_c_t dst_rect, const uint8_t* rgba_pixels, uint32_t img_w, uint32_t img_h) { auto* rec = lookup_texture(dev, tex);
if (!rec || !rgba_pixels || img_w == 0 || img_h == 0 || !is_finite_rect(dst_rect) || dst_rect.w <= 0.0f || dst_rect.h <= 0.0f) return false; RingRowMap ring{};
if (rec->ring_active && rec->ring_origin_y != 0 && rec->ring_band_y0 < rec->ring_band_y1 && rec->ring_band_y1 <= rec->height)
ring = {rec->ring_origin_y, rec->ring_band_y0, rec->ring_band_y1, rec->ring_band_y1 - rec->ring_band_y0, true};
blit_rgba_on_buffer_ring(rec->rgba.data(), rec->width, rec->height, rec->width * 4u, dst_rect, rgba_pixels, img_w, img_h, ring); return true; }
bool kova_render_2d_draw_glyph_run(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
kova_glyph_atlas_t* atlas, const char* font_family, float font_size_px, float x, float y, const char* utf8_text, size_t utf8_len,
kova_ui_rgba_c_t color) { auto* rec = lookup_texture(dev, tex);
if (!rec || !atlas || !utf8_text || utf8_len == 0 || !std::isfinite(font_size_px) || font_size_px <= 0.0f || !std::isfinite(x) || !std::isfinite(y)) return false;
if (rec->ring_active) materialize_texture_ring(rec);
kova_shaped_glyph_c_t stack_buf[64]; std::vector<kova_shaped_glyph_c_t> heap_buf; kova_shaped_glyph_c_t* glyphs = stack_buf;
size_t n = kova_glyph_atlas_shape_run(atlas, font_family, font_size_px, 1.0f, utf8_text, utf8_len, stack_buf, 64); if (n > 64) {
heap_buf.resize(n); glyphs = heap_buf.data();
(void)kova_glyph_atlas_shape_run(atlas, font_family, font_size_px, 1.0f, utf8_text, utf8_len, glyphs, n); } float pen_x = x;
for (size_t i = 0; i < n; ++i) { const auto& g = glyphs[i]; if (g.atlas_w == 0 || g.atlas_h == 0 || g.atlas_x + g.atlas_w > atlas->width || g.atlas_y + g.atlas_h > atlas->height) { pen_x += g.x_advance; continue; }
const int gx0 = static_cast<int>(std::round(pen_x + g.x_offset)) + g.bearing_x; const int gy0 = static_cast<int>(std::round(y + g.y_offset)) + g.bearing_y; for (uint32_t row = 0; row < g.atlas_h; ++row) {
const int py = gy0 + static_cast<int>(row); if (py < 0 || py >= static_cast<int>(rec->height)) continue;
uint8_t* drow = rec->rgba.data() + static_cast<size_t>(py) * rec->width * 4u;
const uint8_t* arow = atlas->alpha.data() + static_cast<size_t>(g.atlas_y + row) * atlas->width + g.atlas_x;
for (uint32_t col = 0; col < g.atlas_w; ++col) { const int px = gx0 + static_cast<int>(col);
if (px >= 0 && px < static_cast<int>(rec->width) && arow[col] > 0) {
blend_pixel_fast(drow + static_cast<size_t>(px) * 4u, color, arow[col]); } } } pen_x += g.x_advance; } return true; }
bool kova_composite_surface_slots_rgba(const kova_gpu_device_t* dev, uint32_t viewport_w, uint32_t viewport_h, kova_ui_rgba_c_t backdrop,
uint8_t* out_rgba, size_t buf_len) { size_t pixels = 0, byte_len = 0;
if (!dev || dev->lost || !out_rgba || !checked_rgba_dims(viewport_w, viewport_h, pixels, byte_len) || buf_len < byte_len) return false;
const uint32_t bg_w = pack_rgba_native(backdrop); for (size_t i = 0; i < pixels; ++i) std::memcpy(out_rgba + i * 4u, &bg_w, 4u); for (const auto& [_, slot] : dev->surface_slots) {
if (!slot.alive || !std::isfinite(slot.opacity) || slot.opacity <= 0.0f || slot.opacity > 1.0f ||
!is_finite_rect(slot.logical_bounds) || !is_finite_rect(slot.scissor_clip) ||
slot.logical_bounds.w <= 0.0f || slot.logical_bounds.h <= 0.0f) continue;
const auto* tex = lookup_texture_const(dev, slot.texture); if (!tex) continue;
const double cx0 = std::max({0.0, static_cast<double>(slot.logical_bounds.x), static_cast<double>(slot.scissor_clip.x)});
const double cy0 = std::max({0.0, static_cast<double>(slot.logical_bounds.y), static_cast<double>(slot.scissor_clip.y)});
const double cx1 = std::min({static_cast<double>(viewport_w), static_cast<double>(slot.logical_bounds.x) + slot.logical_bounds.w,
static_cast<double>(slot.scissor_clip.x) + slot.scissor_clip.w});
const double cy1 = std::min({static_cast<double>(viewport_h), static_cast<double>(slot.logical_bounds.y) + slot.logical_bounds.h,
static_cast<double>(slot.scissor_clip.y) + slot.scissor_clip.h}); if (cx1 <= cx0 || cy1 <= cy0) continue;
const int ix0 = clamp_dim_i(std::floor(cx0), viewport_w), iy0 = clamp_dim_i(std::floor(cy0), viewport_h);
const int ix1 = clamp_dim_i(std::ceil(cx1), viewport_w), iy1 = clamp_dim_i(std::ceil(cy1), viewport_h);
if (ix1 <= ix0 || iy1 <= iy0) continue;
const uint32_t op255 = static_cast<uint32_t>(std::clamp(slot.opacity, 0.0f, 1.0f) * 255.0f + 0.5f); RingRowMap tex_ring{};
if (tex->ring_active && tex->ring_origin_y != 0 && tex->ring_band_y0 < tex->ring_band_y1 && tex->ring_band_y1 <= tex->height) {
tex_ring.origin_y = tex->ring_origin_y; tex_ring.band_y0 = tex->ring_band_y0;
tex_ring.band_y1 = tex->ring_band_y1; tex_ring.band_h = tex->ring_band_y1 - tex->ring_band_y0; tex_ring.active = true; }
for (int py = iy0; py < iy1; ++py) { const float u_y = ((static_cast<float>(py) + 0.5f) - slot.logical_bounds.y) / slot.logical_bounds.h;
if (u_y < 0.0f || u_y >= 1.0f) continue; const uint32_t sy = std::min(tex->height - 1, static_cast<uint32_t>(u_y * tex->height));
const uint32_t phys_sy = static_cast<uint32_t>(tex_ring.phys_y(static_cast<int>(sy)));
for (int px = ix0; px < ix1; ++px) { const float u_x = ((static_cast<float>(px) + 0.5f) - slot.logical_bounds.x) / slot.logical_bounds.w;
if (u_x < 0.0f || u_x >= 1.0f) continue; const uint32_t sx = std::min(tex->width - 1, static_cast<uint32_t>(u_x * tex->width));
const uint8_t* sp = tex->rgba.data() + (static_cast<size_t>(phys_sy) * tex->width + sx) * 4u;
blend_pixel_fast(out_rgba + (static_cast<size_t>(py) * viewport_w + px) * 4u, {sp[0], sp[1], sp[2], sp[3]}, op255); } } } return true; }
size_t kova_composite_surface_slots_png(const kova_gpu_device_t* dev, uint32_t viewport_w, uint32_t viewport_h, kova_ui_rgba_c_t backdrop,
uint8_t* out_png, size_t buf_cap) try { size_t pixels = 0, byte_len = 0; if (!dev || dev->lost || !checked_rgba_dims(viewport_w, viewport_h, pixels, byte_len)) return 0;
const size_t png_stride = 1u + static_cast<size_t>(viewport_w) * 4u; if (viewport_w > static_cast<uint32_t>((std::numeric_limits<int32_t>::max() - 1) / 4) || viewport_h > static_cast<size_t>(std::numeric_limits<int32_t>::max()) / png_stride) return 0;
std::unique_ptr<uint8_t[]> rgba(new (std::nothrow) uint8_t[byte_len]); if (!rgba || !kova_composite_surface_slots_rgba(dev, viewport_w, viewport_h, backdrop, rgba.get(), byte_len)) return 0;
const auto png = encode_rgba_to_png(rgba.get(), viewport_w, viewport_h);
if (out_png && buf_cap >= png.size() && !png.empty()) std::memcpy(out_png, png.data(), png.size()); return png.size(); } catch (...) { return 0; }
bool kova_font_discover_system_families(kova_font_discovery_report_c_t* out_report) { if (!out_report) return false;
std::memset(out_report, 0, sizeof(*out_report));
#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)
Microsoft::WRL::ComPtr<IDWriteFactory> dw; if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false; Microsoft::WRL::ComPtr<IDWriteFontCollection> coll;
if (FAILED(dw->GetSystemFontCollection(&coll, FALSE)) || !coll) return false; const UINT32 count = coll->GetFontFamilyCount();
out_report->total_families = count; std::string first_mono, first_sans;
bool has_cascadia = false, has_consolas = false, has_segoe = false; for (UINT32 i = 0; i < count; ++i) {
Microsoft::WRL::ComPtr<IDWriteFontFamily> fam; if (FAILED(coll->GetFontFamily(i, &fam)) || !fam) continue;
Microsoft::WRL::ComPtr<IDWriteLocalizedStrings> names; std::string fam_utf8; if (SUCCEEDED(fam->GetFamilyNames(&names)) && names) {
UINT32 idx = 0; BOOL exists = FALSE; if (FAILED(names->FindLocaleName(L"en-us", &idx, &exists)) || !exists) idx = 0;
UINT32 nlen = 0; if (SUCCEEDED(names->GetStringLength(idx, &nlen)) && nlen > 0) { std::wstring wname(nlen + 1, L'\0');
if (SUCCEEDED(names->GetString(idx, wname.data(), nlen + 1))) {
int u8len = WideCharToMultiByte(CP_UTF8, 0, wname.c_str(), static_cast<int>(nlen), nullptr, 0, nullptr, nullptr);
if (u8len > 0) { fam_utf8.resize(static_cast<size_t>(u8len));
WideCharToMultiByte(CP_UTF8, 0, wname.c_str(), static_cast<int>(nlen), fam_utf8.data(), u8len, nullptr, nullptr); }
} } } bool is_mono = false; Microsoft::WRL::ComPtr<IDWriteFont> font;
if (SUCCEEDED(fam->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
Microsoft::WRL::ComPtr<IDWriteFont1> font1;
if (SUCCEEDED(font.As(&font1)) && font1) is_mono = (font1->IsMonospacedFont() != FALSE); } if (is_mono) {
out_report->monospace_families += 1; if (first_mono.empty() && !fam_utf8.empty()) first_mono = fam_utf8;
if (fam_utf8 == "Cascadia Mono") has_cascadia = true; else if (fam_utf8 == "Consolas") has_consolas = true; } else {
if (first_sans.empty() && !fam_utf8.empty()) first_sans = fam_utf8; if (fam_utf8 == "Segoe UI") has_segoe = true; } }
copy_cstr(out_report->primary_monospace, sizeof(out_report->primary_monospace),
has_cascadia ? "Cascadia Mono" : (has_consolas ? "Consolas" : (!first_mono.empty() ? first_mono.c_str() : "monospace")));
copy_cstr(out_report->primary_sans, sizeof(out_report->primary_sans),
has_segoe ? "Segoe UI" : (!first_sans.empty() ? first_sans.c_str() : "sans-serif")); return out_report->total_families > 0;
#elif defined(__APPLE__)
CFArrayRef fams = CTFontManagerCopyAvailableFontFamilyNames();
out_report->total_families = fams ? uint32_t(CFArrayGetCount(fams)) : 2u; out_report->monospace_families = 1u; if (fams) CFRelease(fams);
copy_cstr(out_report->primary_monospace, sizeof(out_report->primary_monospace), "Menlo");
copy_cstr(out_report->primary_sans, sizeof(out_report->primary_sans), "Helvetica Neue"); return true;
#else
PangoFontMap* fm = pango_cairo_font_map_get_default(); if (!fm) return false; PangoFontFamily** families = nullptr; int n_families = 0;
pango_font_map_list_families(fm, &families, &n_families); if (n_families <= 0 || !families) { g_free(families); return false; }
out_report->total_families = static_cast<uint32_t>(n_families); for (int i = 0; i < n_families; ++i) {
const char* name = pango_font_family_get_name(families[i]); if (pango_font_family_is_monospace(families[i]) != FALSE) {
out_report->monospace_families += 1; if (out_report->primary_monospace[0] == '\0' && name)
copy_cstr(out_report->primary_monospace, sizeof(out_report->primary_monospace), name);
} else if (out_report->primary_sans[0] == '\0' && name) { copy_cstr(out_report->primary_sans, sizeof(out_report->primary_sans), name); } }
if (!out_report->primary_monospace[0]) copy_cstr(out_report->primary_monospace, sizeof(out_report->primary_monospace), "monospace");
if (!out_report->primary_sans[0]) copy_cstr(out_report->primary_sans, sizeof(out_report->primary_sans), "sans-serif"); g_free(families);
return true;
#endif
} bool kova_pal_texture_is_ring_active(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex) {
const auto* rec = lookup_texture_const(dev, tex); return rec && rec->ring_active && rec->ring_origin_y != 0; }
bool kova_pal_render_tape_submit_to_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots, size_t slot_count,
const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) try { auto* rec = lookup_texture(dev, tex); size_t pixels = 0, total_bytes = 0;
if (!rec || (!tape_bytes && tape_len > 0) || (!anim_slots && slot_count > 0) || (!clip_rects && clip_count > 0) ||
!checked_rgba_dims(rec->width, rec->height, pixels, total_bytes) || rec->width > std::numeric_limits<uint32_t>::max() / 4u || rec->rgba.size() < total_bytes) return false;
const uint32_t w = rec->width, h = rec->height, stride = w * 4u; std::vector<kova_ui_rect_c_t> clamped_clips;
if (clip_count > 0) { clamped_clips.reserve(std::min<size_t>(clip_count, 64u)); for (size_t i = 0; i < clip_count; ++i) { kova_ui_rect_c_t cr{}; if (clamp_clip_rect(clip_rects[i], w, h, cr)) clamped_clips.push_back(cr); } if (clamped_clips.empty()) clamped_clips.push_back({0.f, 0.f, 0.f, 0.f}); }
const kova_ui_rect_c_t* eff_clips = clip_count ? clamped_clips.data() : nullptr; const size_t eff_count = clip_count ? clamped_clips.size() : 0;
if (!rec->ring_active || rec->ring_origin_y == 0 || rec->ring_band_y0 >= rec->ring_band_y1 || rec->ring_band_y1 > h)
return kova_pal_render_tape_replay_rgba(rec->rgba.data(), w, h, stride, tape_bytes, tape_len, anim_slots, slot_count, eff_clips, eff_count, clear_clips);
RingRowMap ring{rec->ring_origin_y, rec->ring_band_y0, rec->ring_band_y1, rec->ring_band_y1 - rec->ring_band_y0, true};
std::unique_ptr<uint8_t[]> scratch(new (std::nothrow) uint8_t[total_bytes]()); if (!scratch) return false;
if (clip_count == 0) { if (!clear_clips) for (int y = 0; y < int(h); ++y) std::memcpy(scratch.get() + size_t(y) * stride, rec->rgba.data() + size_t(ring.phys_y(y)) * stride, stride); }
else { for (size_t i = 0; i < eff_count; ++i) { int x0 = 0, y0 = 0, x1 = 0, y1 = 0; if (!clip_to_int_bounds(eff_clips[i], w, h, x0, y0, x1, y1)) continue; for (int y = y0; y < y1; ++y) std::memcpy(scratch.get() + size_t(y) * stride, rec->rgba.data() + size_t(ring.phys_y(y)) * stride, stride); } }
if (!kova_pal_render_tape_replay_rgba(scratch.get(), w, h, stride, tape_bytes, tape_len, anim_slots, slot_count, eff_clips, eff_count, clear_clips)) return false;
const int b0 = int(ring.band_y0), b1 = int(ring.band_y1), seam = b0 + int(ring.band_h - (ring.origin_y % ring.band_h)); const int bands[4][2] = {{0, b0}, {b0, seam}, {seam, b1}, {b1, int(h)}};
auto copy_back = [&](int x0, int cy0, int x1, int cy1) { if (x1 <= x0 || cy1 <= cy0) return; for (const auto& bd : bands) {
int ry0 = std::max(cy0, bd[0]), ry1 = std::min(cy1, bd[1]); for (int y = ry0; y < ry1; ++y)
std::memcpy(rec->rgba.data() + size_t(ring.phys_y(y)) * stride + size_t(x0) * 4u, scratch.get() + size_t(y) * stride + size_t(x0) * 4u, size_t(x1 - x0) * 4u); } };
if (clip_count == 0) { copy_back(0, 0, int(w), int(h)); } else { for (size_t i = 0; i < eff_count; ++i) { int x0 = 0, cy0 = 0, x1 = 0, cy1 = 0; if (clip_to_int_bounds(eff_clips[i], w, h, x0, cy0, x1, cy1)) copy_back(x0, cy0, x1, cy1); } } return true; } catch (...) { return false; } } // extern "C"
