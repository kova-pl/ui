#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/ui/canvas.hpp"

#include <cairo.h>
#include <hb.h>
#include <pango/pangocairo.h>
#include <webp/encode.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

std::mutex g_host_device_mutex;
std::unordered_set<const kova_ui_host_t*> g_registered_hosts;

struct TextureRecord {
    uint32_t generation = 1;
    uint32_t device_epoch = 1;
    uint32_t width = 0;
    uint32_t height = 0;
    bool alive = false;
    std::vector<uint8_t> rgba; // straight RGBA8, width * height * 4
};

struct SurfaceSlotRecord {
    uint32_t slot_id = 0;
    uint32_t host_kind = KOVA_HOST_MACOS_APPKIT;
    uint32_t ownership_mode = KOVA_SURFACE_SHARED_TEXTURE;
    kova_ui_rect_c_t logical_bounds{};
    kova_ui_rect_c_t scissor_clip{};
    float dpi_scale = 1.0f;
    float opacity = 1.0f;
    uint32_t pixel_width = 0;
    uint32_t pixel_height = 0;
    kova_gpu_texture_handle_c_t texture{};
    bool alive = false;
};

void copy_cstr(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t n = std::min(cap - 1, std::strlen(src));
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

uint32_t hash_str32(std::string_view sv) {
    uint32_t h = 2166136261u;
    for (unsigned char c : sv) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

uint32_t quantize_q6(float v) {
    if (v <= 0.0f) return 0;
    return static_cast<uint32_t>(v * 64.0f + 0.5f);
}

void blend_pixel_rgba(uint8_t* dst, kova_ui_rgba_c_t src, float extra_alpha = 1.0f) {
    const float sa = (static_cast<float>(src.a) / 255.0f) * std::clamp(extra_alpha, 0.0f, 1.0f);
    if (sa <= 0.0f) return;
    if (sa >= 0.999f) {
        dst[0] = src.r;
        dst[1] = src.g;
        dst[2] = src.b;
        dst[3] = 255;
        return;
    }
    const float da = static_cast<float>(dst[3]) / 255.0f;
    const float out_a = sa + da * (1.0f - sa);
    if (out_a <= 1e-5f) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    const auto mix = [&](uint8_t s, uint8_t d) -> uint8_t {
        const float sf = static_cast<float>(s) / 255.0f;
        const float df = static_cast<float>(d) / 255.0f;
        const float out = (sf * sa + df * da * (1.0f - sa)) / out_a;
        return static_cast<uint8_t>(std::clamp(out * 255.0f + 0.5f, 0.0f, 255.0f));
    };
    dst[0] = mix(src.r, dst[0]);
    dst[1] = mix(src.g, dst[1]);
    dst[2] = mix(src.b, dst[2]);
    dst[3] = static_cast<uint8_t>(std::clamp(out_a * 255.0f + 0.5f, 0.0f, 255.0f));
}

float rounded_rect_sdf(float px, float py, kova_ui_rect_c_t r, float radius) {
    const float cx = r.x + r.w * 0.5f;
    const float cy = r.y + r.h * 0.5f;
    const float rad = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    const float hx = std::max(0.0f, r.w * 0.5f - rad);
    const float hy = std::max(0.0f, r.h * 0.5f - rad);
    const float dx = std::fabs(px - cx) - hx;
    const float dy = std::fabs(py - cy) - hy;
    const float outside = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f));
    const float inside = std::min(std::max(dx, dy), 0.0f);
    return outside + inside - rad;
}

std::vector<uint8_t> encode_rgba_to_png(const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (!rgba || width == 0 || height == 0) return {};
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, static_cast<int>(width), static_cast<int>(height));
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        return {};
    }
    uint8_t* dst_data = cairo_image_surface_get_data(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* s = rgba + (static_cast<size_t>(y) * width + x) * 4;
            const uint32_t a = s[3];
            const uint32_t r = (s[0] * a + 127u) / 255u;
            const uint32_t g = (s[1] * a + 127u) / 255u;
            const uint32_t b = (s[2] * a + 127u) / 255u;
            const uint32_t argb = (a << 24) | (r << 16) | (g << 8) | b;
            std::memcpy(dst_data + y * stride + x * 4, &argb, sizeof(argb));
        }
    }
    cairo_surface_mark_dirty(surf);

    std::vector<uint8_t> png_bytes;
    const auto writer = [](void* closure, const unsigned char* data, unsigned int len) -> cairo_status_t {
        auto* vec = static_cast<std::vector<uint8_t>*>(closure);
        vec->insert(vec->end(), data, data + len);
        return CAIRO_STATUS_SUCCESS;
    };
    (void)cairo_surface_write_to_png_stream(surf, writer, &png_bytes);
    cairo_surface_destroy(surf);
    return png_bytes;
}

} // namespace

struct kova_gpu_device {
    kova_ui_host_t* host = nullptr;
    uint32_t device_epoch = 1;
    bool lost = false;
    std::string lost_reason;
    uint32_t active_textures = 0;
    std::vector<TextureRecord> textures;
    uint32_t next_slot_id = 1;
    std::map<uint32_t, SurfaceSlotRecord> surface_slots;
};

namespace {

TextureRecord* lookup_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t h) {
    if (!dev || dev->lost || h.device_epoch != dev->device_epoch || h.slot >= dev->textures.size()) {
        return nullptr;
    }
    auto& rec = dev->textures[h.slot];
    if (!rec.alive || rec.generation != h.generation) return nullptr;
    return &rec;
}

const TextureRecord* lookup_texture_const(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t h) {
    if (!dev || dev->lost || h.device_epoch != dev->device_epoch || h.slot >= dev->textures.size()) {
        return nullptr;
    }
    const auto& rec = dev->textures[h.slot];
    if (!rec.alive || rec.generation != h.generation) return nullptr;
    return &rec;
}

struct AtlasGlyphKey {
    uint32_t font_hash = 0;
    uint32_t glyph_id = 0;
    uint32_t size_q6 = 0;
    uint32_t scale_q6 = 0;
    bool operator==(const AtlasGlyphKey&) const = default;
};

struct AtlasGlyphKeyHash {
    size_t operator()(const AtlasGlyphKey& k) const noexcept {
        size_t h = k.font_hash;
        h = (h * 1315423911u) ^ k.glyph_id;
        h = (h * 2654435761u) ^ k.size_q6;
        h = (h * 2246822519u) ^ k.scale_q6;
        return h;
    }
};

struct PackedGlyphVal {
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    int32_t bearing_x = 0;
    int32_t bearing_y = 0;
};

} // namespace

struct kova_glyph_atlas {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t cursor_x = 1;
    uint32_t cursor_y = 1;
    uint32_t shelf_h = 0;
    uint64_t cache_hits = 0;
    uint64_t cache_misses = 0;
    uint64_t missing_glyph_count = 0;
    uint64_t upload_epoch = 0;
    std::vector<uint8_t> alpha;
    std::unordered_map<AtlasGlyphKey, PackedGlyphVal, AtlasGlyphKeyHash> map;
    PangoFontMap* font_map = nullptr;
    PangoContext* pango_ctx = nullptr;
};

extern "C" {

kova_native_pkg_status_c_t kova_native_pkg_probe_runtime(kova_native_runtime_probe_c_t* out_probe) {
    if (!out_probe) return KOVA_PKG_ERR_INVALID_ARG;
    std::memset(out_probe, 0, sizeof(*out_probe));
    out_probe->abi_version = KOVA_APP_INFRA_ABI_VERSION;
    out_probe->ptr_bytes = static_cast<uint32_t>(sizeof(void*));
    out_probe->rect_bytes = static_cast<uint32_t>(sizeof(kova_ui_rect_c_t));
    out_probe->rgba_bytes = static_cast<uint32_t>(sizeof(kova_ui_rgba_c_t));

    if (out_probe->ptr_bytes != 8 || out_probe->rect_bytes != 16 || out_probe->rgba_bytes != 4) {
        return KOVA_PKG_ERR_LAYOUT_MISMATCH;
    }

    const char* hb_ver = hb_version_string();
    const char* pango_ver = pango_version_string();
    const char* cairo_ver = cairo_version_string();
    const int webp_ver = WebPGetEncoderVersion();

    out_probe->harfbuzz_linked = (hb_ver && hb_ver[0] != '\0') ? 1u : 0u;
    out_probe->pangocairo_linked = (pango_ver && cairo_ver) ? 1u : 0u;
    out_probe->webp_linked = (webp_ver > 0) ? 1u : 0u;
    out_probe->platform_text_linked = out_probe->pangocairo_linked;

    copy_cstr(out_probe->harfbuzz_version, sizeof(out_probe->harfbuzz_version), hb_ver);
    copy_cstr(out_probe->pango_version, sizeof(out_probe->pango_version), pango_ver);
    copy_cstr(out_probe->cairo_version, sizeof(out_probe->cairo_version), cairo_ver);

    if (!out_probe->harfbuzz_linked || !out_probe->pangocairo_linked || !out_probe->webp_linked) {
        return KOVA_PKG_ERR_MISSING_ARTIFACT;
    }
    return KOVA_PKG_OK;
}

kova_native_pkg_status_c_t kova_native_pkg_validate_target(
    const char* target_triple,
    uint32_t crt_policy,
    uint32_t expected_symbols,
    uint32_t resolved_symbols,
    bool artifact_present,
    bool invokes_foreign_compiler) {
    if (invokes_foreign_compiler) return KOVA_PKG_ERR_FOREIGN_BUILD_FORBIDDEN;
    if (!target_triple || target_triple[0] == '\0') return KOVA_PKG_ERR_INVALID_ARG;

    const std::string_view triple(target_triple);
    uint32_t required_crt = 0;
    if (triple == "aarch64-apple-darwin") {
        required_crt = KOVA_CRT_APPLE_LIBSYSTEM;
    } else if (triple == "x86_64-unknown-linux-gnu" || triple == "aarch64-unknown-linux-gnu") {
        required_crt = KOVA_CRT_LINUX_GLIBC;
    } else if (triple == "x86_64-pc-windows-msvc" || triple == "aarch64-pc-windows-msvc") {
        required_crt = KOVA_CRT_WINDOWS_MSVC_MD;
    } else {
        return KOVA_PKG_ERR_UNKNOWN_TARGET;
    }

    if (crt_policy != required_crt) return KOVA_PKG_ERR_CRT_MISMATCH;
    if (!artifact_present) return KOVA_PKG_ERR_MISSING_ARTIFACT;
    if (expected_symbols == 0 || resolved_symbols < expected_symbols) return KOVA_PKG_ERR_SYMBOL_MISMATCH;
    return KOVA_PKG_OK;
}

kova_gpu_device_t* kova_gpu_device_create_for_host(kova_ui_host_t* host) {
    if (!host) return nullptr;
    std::lock_guard<std::mutex> lock(g_host_device_mutex);
    if (g_registered_hosts.contains(host)) {
        return nullptr; // Enforce single shared device per host
    }
    g_registered_hosts.insert(host);
    auto* dev = new kova_gpu_device();
    dev->host = host;
    return dev;
}

void kova_gpu_device_destroy(kova_gpu_device_t* dev) {
    if (!dev) return;
    {
        std::lock_guard<std::mutex> lock(g_host_device_mutex);
        g_registered_hosts.erase(dev->host);
    }
    delete dev;
}

uint32_t kova_gpu_device_epoch(const kova_gpu_device_t* dev) {
    return dev ? dev->device_epoch : 0u;
}

uint32_t kova_gpu_device_active_textures(const kova_gpu_device_t* dev) {
    return dev ? dev->active_textures : 0u;
}

bool kova_gpu_device_is_lost(const kova_gpu_device_t* dev) {
    return dev ? dev->lost : true;
}

bool kova_gpu_texture_create(kova_gpu_device_t* dev, uint32_t width, uint32_t height,
                             kova_gpu_texture_handle_c_t* out_tex) {
    if (!dev || dev->lost || !out_tex || width == 0 || height == 0 || width > 8192 || height > 8192) {
        return false;
    }
    const size_t byte_len = static_cast<size_t>(width) * height * 4;
    for (uint32_t i = 0; i < dev->textures.size(); ++i) {
        auto& rec = dev->textures[i];
        if (!rec.alive) {
            rec.generation += 1;
            rec.device_epoch = dev->device_epoch;
            rec.width = width;
            rec.height = height;
            rec.alive = true;
            rec.rgba.assign(byte_len, 0);
            dev->active_textures += 1;
            *out_tex = {i, rec.generation, rec.device_epoch, width, height};
            return true;
        }
    }
    const uint32_t slot = static_cast<uint32_t>(dev->textures.size());
    TextureRecord rec;
    rec.generation = 1;
    rec.device_epoch = dev->device_epoch;
    rec.width = width;
    rec.height = height;
    rec.alive = true;
    rec.rgba.assign(byte_len, 0);
    dev->textures.push_back(std::move(rec));
    dev->active_textures += 1;
    *out_tex = {slot, 1, dev->device_epoch, width, height};
    return true;
}

bool kova_gpu_texture_resize(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t* inout_tex,
                             uint32_t new_width, uint32_t new_height) {
    if (!inout_tex || new_width == 0 || new_height == 0 || new_width > 8192 || new_height > 8192) {
        return false;
    }
    auto* rec = lookup_texture(dev, *inout_tex);
    if (!rec) return false;
    rec->width = new_width;
    rec->height = new_height;
    rec->rgba.assign(static_cast<size_t>(new_width) * new_height * 4, 0);
    inout_tex->width = new_width;
    inout_tex->height = new_height;
    return true;
}

bool kova_gpu_texture_release(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec) return false;
    rec->alive = false;
    rec->generation += 1;
    rec->rgba.clear();
    rec->rgba.shrink_to_fit();
    if (dev->active_textures > 0) dev->active_textures -= 1;
    return true;
}

bool kova_gpu_clear_texture(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                            kova_ui_rgba_c_t clear_color) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec) return false;
    const size_t pixels = static_cast<size_t>(rec->width) * rec->height;
    for (size_t i = 0; i < pixels; ++i) {
        rec->rgba[i * 4 + 0] = clear_color.r;
        rec->rgba[i * 4 + 1] = clear_color.g;
        rec->rgba[i * 4 + 2] = clear_color.b;
        rec->rgba[i * 4 + 3] = clear_color.a;
    }
    return true;
}

bool kova_gpu_render_triangle(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                              kova_gpu_vertex2d_c_t v0, kova_gpu_vertex2d_c_t v1,
                              kova_gpu_vertex2d_c_t v2) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec) return false;

    const auto edge = [](float ax, float ay, float bx, float by, float px, float py) -> float {
        return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
    };
    const float area = edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (std::fabs(area) < 1e-4f) return false;

    const int min_x = std::max(0, static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))));
    const int max_x = std::min(static_cast<int>(rec->width) - 1,
                               static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
    const int min_y = std::max(0, static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))));
    const int max_y = std::min(static_cast<int>(rec->height) - 1,
                               static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))));

    constexpr float kSubOffsets[4][2] = {
        {0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}
    };

    for (int y = min_y; y <= max_y; ++y) {
        for (int x = min_x; x <= max_x; ++x) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            int hits = 0;
            for (const auto& off : kSubOffsets) {
                const float px = static_cast<float>(x) + off[0];
                const float py = static_cast<float>(y) + off[1];
                float w0 = edge(v1.x, v1.y, v2.x, v2.y, px, py) / area;
                float w1 = edge(v2.x, v2.y, v0.x, v0.y, px, py) / area;
                float w2 = edge(v0.x, v0.y, v1.x, v1.y, px, py) / area;
                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                    acc_r += w0 * v0.color.r + w1 * v1.color.r + w2 * v2.color.r;
                    acc_g += w0 * v0.color.g + w1 * v1.color.g + w2 * v2.color.g;
                    acc_b += w0 * v0.color.b + w1 * v1.color.b + w2 * v2.color.b;
                    acc_a += w0 * v0.color.a + w1 * v1.color.a + w2 * v2.color.a;
                    ++hits;
                }
            }
            if (hits > 0) {
                const float inv_hits = 1.0f / static_cast<float>(hits);
                const kova_ui_rgba_c_t sample{
                    static_cast<uint8_t>(std::clamp(acc_r * inv_hits + 0.5f, 0.0f, 255.0f)),
                    static_cast<uint8_t>(std::clamp(acc_g * inv_hits + 0.5f, 0.0f, 255.0f)),
                    static_cast<uint8_t>(std::clamp(acc_b * inv_hits + 0.5f, 0.0f, 255.0f)),
                    static_cast<uint8_t>(std::clamp((acc_a * inv_hits) * (static_cast<float>(hits) / 4.0f) + 0.5f,
                                                    0.0f, 255.0f)),
                };
                uint8_t* dst = rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4;
                blend_pixel_rgba(dst, sample);
            }
        }
    }
    return true;
}

bool kova_gpu_texture_readback_rgba(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                    uint8_t* out_rgba, size_t buf_len) {
    const auto* rec = lookup_texture_const(dev, tex);
    if (!rec || !out_rgba || buf_len < rec->rgba.size()) return false;
    std::memcpy(out_rgba, rec->rgba.data(), rec->rgba.size());
    return true;
}

size_t kova_gpu_texture_encode_png(const kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                   uint8_t* out_png, size_t buf_cap) {
    const auto* rec = lookup_texture_const(dev, tex);
    if (!rec) return 0;
    const auto bytes = encode_rgba_to_png(rec->rgba.data(), rec->width, rec->height);
    if (out_png && buf_cap >= bytes.size() && !bytes.empty()) {
        std::memcpy(out_png, bytes.data(), bytes.size());
    }
    return bytes.size();
}

uint32_t kova_gpu_simulate_device_lost(kova_gpu_device_t* dev, const char* reason) {
    if (!dev) return 0;
    dev->lost = true;
    dev->lost_reason = reason ? reason : "driver_reset";
    const uint32_t invalidated = dev->active_textures;
    for (auto& rec : dev->textures) {
        if (rec.alive) {
            rec.alive = false;
            rec.generation += 1;
            rec.rgba.clear();
        }
    }
    dev->active_textures = 0;
    for (auto& [_, slot] : dev->surface_slots) {
        slot.alive = false;
    }
    return invalidated;
}

uint32_t kova_gpu_recover_device(kova_gpu_device_t* dev) {
    if (!dev) return 0;
    dev->device_epoch += 1;
    dev->lost = false;
    dev->lost_reason.clear();
    return dev->device_epoch;
}

/* -------------------------------------------------------------------------- */
/* KOV-944: HarfBuzz + PangoCairo Shaping & Shelf-Packed Glyph Atlas          */
/* -------------------------------------------------------------------------- */

kova_glyph_atlas_t* kova_glyph_atlas_create(uint32_t width, uint32_t height) {
    if (width < 64 || height < 64 || width > 4096 || height > 4096) return nullptr;
    auto* atlas = new kova_glyph_atlas();
    atlas->width = width;
    atlas->height = height;
    atlas->alpha.assign(static_cast<size_t>(width) * height, 0);
    atlas->font_map = pango_cairo_font_map_new();
    atlas->pango_ctx = pango_font_map_create_context(atlas->font_map);
    return atlas;
}

void kova_glyph_atlas_destroy(kova_glyph_atlas_t* atlas) {
    if (!atlas) return;
    if (atlas->pango_ctx) g_object_unref(atlas->pango_ctx);
    if (atlas->font_map) g_object_unref(atlas->font_map);
    delete atlas;
}

size_t kova_glyph_atlas_shape_run(
    kova_glyph_atlas_t* atlas,
    const char* font_family,
    float font_size_px,
    float dpi_scale,
    const char* utf8_text,
    size_t utf8_len,
    kova_shaped_glyph_c_t* out_glyphs,
    size_t max_glyphs) {
    if (!atlas || !utf8_text || utf8_len == 0 || font_size_px <= 0.0f || dpi_scale <= 0.0f) {
        return 0;
    }
    const std::string family = (font_family && font_family[0] != '\0') ? font_family : "sans-serif";
    const float effective_px = font_size_px * dpi_scale;
    const uint32_t font_hash = hash_str32(family);
    const uint32_t size_q6 = quantize_q6(font_size_px);
    const uint32_t scale_q6 = quantize_q6(dpi_scale);

    PangoFontDescription* desc = pango_font_description_new();
    pango_font_description_set_family(desc, family.c_str());
    pango_font_description_set_absolute_size(desc, effective_px * PANGO_SCALE);

    PangoAttrList* attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_font_desc_new(desc));

    GList* items = pango_itemize(atlas->pango_ctx, utf8_text, 0, static_cast<int>(utf8_len), attrs, nullptr);
    size_t total_emitted = 0;

    for (GList* it = items; it != nullptr; it = it->next) {
        auto* item = static_cast<PangoItem*>(it->data);
        PangoGlyphString* gs = pango_glyph_string_new();
        pango_shape_full(utf8_text + item->offset, item->length,
                         utf8_text, static_cast<int>(utf8_len),
                         &item->analysis, gs);

        for (int gi = 0; gi < gs->num_glyphs; ++gi) {
            const PangoGlyphInfo& info = gs->glyphs[gi];
            const uint32_t raw_glyph = info.glyph;
            const bool is_empty = (raw_glyph == PANGO_GLYPH_EMPTY);
            const bool is_missing = ((raw_glyph & PANGO_GLYPH_UNKNOWN_FLAG) != 0) || (raw_glyph == 0);
            if (is_missing) {
                atlas->missing_glyph_count += 1;
            }

            PackedGlyphVal packed{};
            if (!is_empty) {
                const AtlasGlyphKey key{font_hash ^ hash_str32(std::to_string(reinterpret_cast<uintptr_t>(item->analysis.font))),
                                        raw_glyph, size_q6, scale_q6};
                const auto found = atlas->map.find(key);
                if (found != atlas->map.end()) {
                    atlas->cache_hits += 1;
                    packed = found->second;
                } else {
                    PangoRectangle ink_rect{}, logical_rect{};
                    pango_font_get_glyph_extents(item->analysis.font, raw_glyph, &ink_rect, &logical_rect);
                    const int ink_x = PANGO_PIXELS_FLOOR(ink_rect.x);
                    const int ink_y = PANGO_PIXELS_FLOOR(ink_rect.y);
                    const int ink_x2 = PANGO_PIXELS_CEIL(ink_rect.x + ink_rect.width);
                    const int ink_y2 = PANGO_PIXELS_CEIL(ink_rect.y + ink_rect.height);
                    const uint32_t gw = static_cast<uint32_t>(std::max(1, ink_x2 - ink_x));
                    const uint32_t gh = static_cast<uint32_t>(std::max(1, ink_y2 - ink_y));

                    if (gw + 2 <= atlas->width && gh + 2 <= atlas->height) {
                        if (atlas->cursor_x + gw + 1 > atlas->width) {
                            atlas->cursor_y += atlas->shelf_h;
                            atlas->cursor_x = 1;
                            atlas->shelf_h = 0;
                        }
                        if (atlas->cursor_y + gh + 1 <= atlas->height) {
                            cairo_surface_t* tmp = cairo_image_surface_create(
                                CAIRO_FORMAT_A8, static_cast<int>(gw), static_cast<int>(gh));
                            cairo_t* cr = cairo_create(tmp);
                            cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
                            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.0);
                            cairo_paint(cr);
                            cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
                            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);

                            PangoGlyphString* single = pango_glyph_string_new();
                            pango_glyph_string_set_size(single, 1);
                            single->glyphs[0] = info;
                            single->glyphs[0].geometry.x_offset = 0;
                            single->glyphs[0].geometry.y_offset = 0;

                            cairo_move_to(cr, -static_cast<double>(ink_x), -static_cast<double>(ink_y));
                            pango_cairo_show_glyph_string(cr, item->analysis.font, single);
                            pango_glyph_string_free(single);
                            cairo_surface_flush(tmp);

                            const uint8_t* src_a8 = cairo_image_surface_get_data(tmp);
                            const int src_stride = cairo_image_surface_get_stride(tmp);
                            for (uint32_t ry = 0; ry < gh; ++ry) {
                                std::memcpy(atlas->alpha.data() +
                                                static_cast<size_t>(atlas->cursor_y + ry) * atlas->width +
                                                atlas->cursor_x,
                                            src_a8 + ry * src_stride,
                                            gw);
                            }
                            cairo_destroy(cr);
                            cairo_surface_destroy(tmp);

                            packed = PackedGlyphVal{
                                atlas->cursor_x, atlas->cursor_y, gw, gh, ink_x, ink_y
                            };
                            atlas->cursor_x += gw + 1;
                            atlas->shelf_h = std::max(atlas->shelf_h, gh + 1);
                            atlas->cache_misses += 1;
                            atlas->upload_epoch += 1;
                            atlas->map.emplace(key, packed);
                        }
                    }
                }
            }

            if (out_glyphs && total_emitted < max_glyphs) {
                kova_shaped_glyph_c_t g{};
                g.glyph_id = raw_glyph;
                g.cluster_byte = static_cast<uint32_t>(item->offset + gs->log_clusters[gi]);
                g.x_advance = (static_cast<float>(info.geometry.width) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
                g.x_offset = (static_cast<float>(info.geometry.x_offset) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
                g.y_offset = (static_cast<float>(info.geometry.y_offset) / static_cast<float>(PANGO_SCALE)) / dpi_scale;
                g.atlas_x = packed.x;
                g.atlas_y = packed.y;
                g.atlas_w = packed.w;
                g.atlas_h = packed.h;
                g.bearing_x = packed.bearing_x;
                g.bearing_y = packed.bearing_y;
                g.is_missing_glyph = is_missing;
                out_glyphs[total_emitted] = g;
            }
            ++total_emitted;
        }

        pango_glyph_string_free(gs);
        pango_item_free(item);
    }

    g_list_free(items);
    pango_attr_list_unref(attrs);
    pango_font_description_free(desc);
    return total_emitted;
}

void kova_glyph_atlas_get_stats(const kova_glyph_atlas_t* atlas, kova_glyph_atlas_stats_c_t* out_stats) {
    if (!atlas || !out_stats) return;
    out_stats->atlas_width = atlas->width;
    out_stats->atlas_height = atlas->height;
    out_stats->cache_hits = atlas->cache_hits;
    out_stats->cache_misses = atlas->cache_misses;
    out_stats->missing_glyph_count = atlas->missing_glyph_count;
    out_stats->upload_epoch = atlas->upload_epoch;
}

uint8_t kova_glyph_atlas_sample_alpha(const kova_glyph_atlas_t* atlas, uint32_t x, uint32_t y) {
    if (!atlas || x >= atlas->width || y >= atlas->height) return 0;
    return atlas->alpha[static_cast<size_t>(y) * atlas->width + x];
}

/* -------------------------------------------------------------------------- */
/* KOV-941 / KOV-943 / KOV-949: SurfaceSlot & 2D Embedded Texture Compositing */
/* -------------------------------------------------------------------------- */

void kova_query_host_surface_caps(uint32_t host_kind, uint32_t ownership_mode,
                                  kova_host_surface_caps_c_t* out_caps) {
    if (!out_caps) return;
    const bool shared_or_top = (ownership_mode == KOVA_SURFACE_SHARED_TEXTURE ||
                                ownership_mode == KOVA_SURFACE_SDL3_TOPLEVEL);
    const bool appkit_child = (host_kind == KOVA_HOST_MACOS_APPKIT &&
                               ownership_mode == KOVA_SURFACE_EMBEDDED_CHILD_VIEW);
    const bool full = shared_or_top || appkit_child;
    out_caps->arbitrary_z_order = full;
    out_caps->rounded_clip = full;
    out_caps->native_overlay_above = full;
    out_caps->fractional_dpi = (host_kind != KOVA_HOST_LINUX_GTK4_X11);
}

uint32_t kova_surface_slot_mount(kova_gpu_device_t* dev, uint32_t host_kind, uint32_t ownership_mode,
                                 kova_ui_rect_c_t logical_bounds, float dpi_scale, float opacity) {
    if (!dev || dev->lost || logical_bounds.w <= 0.0f || logical_bounds.h <= 0.0f ||
        dpi_scale <= 0.0f || dpi_scale > 8.0f || opacity < 0.0f || opacity > 1.0f) {
        return 0;
    }
    const uint32_t px_w = std::max(1u, static_cast<uint32_t>(logical_bounds.w * dpi_scale + 0.5f));
    const uint32_t px_h = std::max(1u, static_cast<uint32_t>(logical_bounds.h * dpi_scale + 0.5f));
    kova_gpu_texture_handle_c_t tex{};
    if (!kova_gpu_texture_create(dev, px_w, px_h, &tex)) return 0;

    const uint32_t slot_id = dev->next_slot_id++;
    SurfaceSlotRecord rec;
    rec.slot_id = slot_id;
    rec.host_kind = host_kind;
    rec.ownership_mode = ownership_mode;
    rec.logical_bounds = logical_bounds;
    rec.scissor_clip = logical_bounds;
    rec.dpi_scale = dpi_scale;
    rec.opacity = opacity;
    rec.pixel_width = px_w;
    rec.pixel_height = px_h;
    rec.texture = tex;
    rec.alive = true;
    dev->surface_slots[slot_id] = rec;
    return slot_id;
}

bool kova_surface_slot_set_clip_and_opacity(kova_gpu_device_t* dev, uint32_t slot_id,
                                            kova_ui_rect_c_t scissor_clip, float opacity) {
    if (!dev || dev->lost || opacity < 0.0f || opacity > 1.0f) return false;
    auto it = dev->surface_slots.find(slot_id);
    if (it == dev->surface_slots.end() || !it->second.alive) return false;
    it->second.scissor_clip = scissor_clip;
    it->second.opacity = opacity;
    return true;
}

bool kova_surface_slot_move_resize(kova_gpu_device_t* dev, uint32_t slot_id,
                                   kova_ui_rect_c_t logical_bounds, float dpi_scale) {
    if (!dev || dev->lost || logical_bounds.w <= 0.0f || logical_bounds.h <= 0.0f ||
        dpi_scale <= 0.0f || dpi_scale > 8.0f) {
        return false;
    }
    auto it = dev->surface_slots.find(slot_id);
    if (it == dev->surface_slots.end() || !it->second.alive) return false;
    const uint32_t px_w = std::max(1u, static_cast<uint32_t>(logical_bounds.w * dpi_scale + 0.5f));
    const uint32_t px_h = std::max(1u, static_cast<uint32_t>(logical_bounds.h * dpi_scale + 0.5f));
    if (!kova_gpu_texture_resize(dev, &it->second.texture, px_w, px_h)) return false;
    it->second.logical_bounds = logical_bounds;
    it->second.scissor_clip = logical_bounds;
    it->second.dpi_scale = dpi_scale;
    it->second.pixel_width = px_w;
    it->second.pixel_height = px_h;
    return true;
}

bool kova_surface_slot_get_info(const kova_gpu_device_t* dev, uint32_t slot_id,
                                kova_surface_slot_info_c_t* out_info) {
    if (!dev || !out_info) return false;
    const auto it = dev->surface_slots.find(slot_id);
    if (it == dev->surface_slots.end()) return false;
    const auto& r = it->second;
    *out_info = {
        r.slot_id, r.host_kind, r.ownership_mode, r.logical_bounds, r.scissor_clip,
        r.dpi_scale, r.opacity, r.pixel_width, r.pixel_height, r.texture, r.alive
    };
    return true;
}

bool kova_surface_slot_unmount(kova_gpu_device_t* dev, uint32_t slot_id) {
    if (!dev) return false;
    auto it = dev->surface_slots.find(slot_id);
    if (it == dev->surface_slots.end() || !it->second.alive) return false;
    (void)kova_gpu_texture_release(dev, it->second.texture);
    it->second.alive = false;
    return true;
}

bool kova_render_2d_fill_rounded_rect(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                      kova_ui_rect_c_t rect, float radius, kova_ui_rgba_c_t color) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec || rect.w <= 0.0f || rect.h <= 0.0f) return false;
    const int x0 = std::max(0, static_cast<int>(std::floor(rect.x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(rect.y)));
    const int x1 = std::min(static_cast<int>(rec->width), static_cast<int>(std::ceil(rect.x + rect.w)));
    const int y1 = std::min(static_cast<int>(rec->height), static_cast<int>(std::ceil(rect.y + rect.h)));

    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float sdf = rounded_rect_sdf(static_cast<float>(x) + 0.5f,
                                               static_cast<float>(y) + 0.5f, rect, radius);
            const float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
            if (cov > 0.0f) {
                uint8_t* dst = rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4;
                blend_pixel_rgba(dst, color, cov);
            }
        }
    }
    return true;
}

bool kova_render_2d_stroke_border(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                  kova_ui_rect_c_t rect, float radius, float border_width,
                                  kova_ui_rgba_c_t color) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec || rect.w <= 0.0f || rect.h <= 0.0f || border_width <= 0.0f) return false;
    const float half_bw = border_width * 0.5f;
    const int x0 = std::max(0, static_cast<int>(std::floor(rect.x - half_bw - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(rect.y - half_bw - 1.0f)));
    const int x1 = std::min(static_cast<int>(rec->width), static_cast<int>(std::ceil(rect.x + rect.w + half_bw + 1.0f)));
    const int y1 = std::min(static_cast<int>(rec->height), static_cast<int>(std::ceil(rect.y + rect.h + half_bw + 1.0f)));

    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const float sdf = rounded_rect_sdf(static_cast<float>(x) + 0.5f,
                                               static_cast<float>(y) + 0.5f, rect, radius);
            const float dist_to_stroke = std::fabs(sdf + half_bw) - half_bw;
            const float cov = std::clamp(0.5f - dist_to_stroke, 0.0f, 1.0f);
            if (cov > 0.0f) {
                uint8_t* dst = rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4;
                blend_pixel_rgba(dst, color, cov);
            }
        }
    }
    return true;
}

bool kova_render_2d_blit_rgba_image(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                    kova_ui_rect_c_t dst_rect, const uint8_t* rgba_pixels,
                                    uint32_t img_w, uint32_t img_h) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec || !rgba_pixels || img_w == 0 || img_h == 0 || dst_rect.w <= 0.0f || dst_rect.h <= 0.0f) {
        return false;
    }
    const int x0 = std::max(0, static_cast<int>(std::floor(dst_rect.x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(dst_rect.y)));
    const int x1 = std::min(static_cast<int>(rec->width), static_cast<int>(std::ceil(dst_rect.x + dst_rect.w)));
    const int y1 = std::min(static_cast<int>(rec->height), static_cast<int>(std::ceil(dst_rect.y + dst_rect.h)));

    for (int y = y0; y < y1; ++y) {
        const float v = ((static_cast<float>(y) + 0.5f) - dst_rect.y) / dst_rect.h;
        if (v < 0.0f || v >= 1.0f) continue;
        const uint32_t sy = std::min(img_h - 1, static_cast<uint32_t>(v * static_cast<float>(img_h)));
        for (int x = x0; x < x1; ++x) {
            const float u = ((static_cast<float>(x) + 0.5f) - dst_rect.x) / dst_rect.w;
            if (u < 0.0f || u >= 1.0f) continue;
            const uint32_t sx = std::min(img_w - 1, static_cast<uint32_t>(u * static_cast<float>(img_w)));
            const uint8_t* sp = rgba_pixels + (static_cast<size_t>(sy) * img_w + sx) * 4;
            uint8_t* dp = rec->rgba.data() + (static_cast<size_t>(y) * rec->width + x) * 4;
            blend_pixel_rgba(dp, {sp[0], sp[1], sp[2], sp[3]});
        }
    }
    return true;
}

bool kova_render_2d_draw_glyph_run(kova_gpu_device_t* dev, kova_gpu_texture_handle_c_t tex,
                                   kova_glyph_atlas_t* atlas, const char* font_family,
                                   float font_size_px, float x, float y,
                                   const char* utf8_text, size_t utf8_len,
                                   kova_ui_rgba_c_t color) {
    auto* rec = lookup_texture(dev, tex);
    if (!rec || !atlas || !utf8_text || utf8_len == 0) return false;

    std::vector<kova_shaped_glyph_c_t> glyphs(utf8_len * 2 + 8);
    const size_t n = kova_glyph_atlas_shape_run(
        atlas, font_family, font_size_px, 1.0f, utf8_text, utf8_len, glyphs.data(), glyphs.size());
    if (n > glyphs.size()) {
        glyphs.resize(n);
        (void)kova_glyph_atlas_shape_run(
            atlas, font_family, font_size_px, 1.0f, utf8_text, utf8_len, glyphs.data(), glyphs.size());
    }

    float pen_x = x;
    const float baseline_y = y;
    for (size_t i = 0; i < std::min(n, glyphs.size()); ++i) {
        const auto& g = glyphs[i];
        const int gx0 = static_cast<int>(std::round(pen_x + g.x_offset)) + g.bearing_x;
        const int gy0 = static_cast<int>(std::round(baseline_y + g.y_offset)) + g.bearing_y;
        for (uint32_t row = 0; row < g.atlas_h; ++row) {
            const int py = gy0 + static_cast<int>(row);
            if (py < 0 || py >= static_cast<int>(rec->height)) continue;
            for (uint32_t col = 0; col < g.atlas_w; ++col) {
                const int px = gx0 + static_cast<int>(col);
                if (px < 0 || px >= static_cast<int>(rec->width)) continue;
                const uint8_t alpha = kova_glyph_atlas_sample_alpha(atlas, g.atlas_x + col, g.atlas_y + row);
                if (alpha > 0) {
                    uint8_t* dp = rec->rgba.data() + (static_cast<size_t>(py) * rec->width + px) * 4;
                    blend_pixel_rgba(dp, color, static_cast<float>(alpha) / 255.0f);
                }
            }
        }
        pen_x += g.x_advance;
    }
    return true;
}

bool kova_composite_surface_slots_rgba(const kova_gpu_device_t* dev, uint32_t viewport_w,
                                       uint32_t viewport_h, kova_ui_rgba_c_t backdrop,
                                       uint8_t* out_rgba, size_t buf_len) {
    if (!dev || dev->lost || !out_rgba || viewport_w == 0 || viewport_h == 0) return false;
    const size_t total_bytes = static_cast<size_t>(viewport_w) * viewport_h * 4;
    if (buf_len < total_bytes) return false;

    for (size_t i = 0; i < static_cast<size_t>(viewport_w) * viewport_h; ++i) {
        out_rgba[i * 4 + 0] = backdrop.r;
        out_rgba[i * 4 + 1] = backdrop.g;
        out_rgba[i * 4 + 2] = backdrop.b;
        out_rgba[i * 4 + 3] = backdrop.a;
    }

    for (const auto& [_, slot] : dev->surface_slots) {
        if (!slot.alive || slot.opacity <= 0.0f) continue;
        const auto* tex = lookup_texture_const(dev, slot.texture);
        if (!tex) continue;

        const float clip_x0 = std::max({0.0f, slot.logical_bounds.x, slot.scissor_clip.x});
        const float clip_y0 = std::max({0.0f, slot.logical_bounds.y, slot.scissor_clip.y});
        const float clip_x1 = std::min({static_cast<float>(viewport_w),
                                        slot.logical_bounds.x + slot.logical_bounds.w,
                                        slot.scissor_clip.x + slot.scissor_clip.w});
        const float clip_y1 = std::min({static_cast<float>(viewport_h),
                                        slot.logical_bounds.y + slot.logical_bounds.h,
                                        slot.scissor_clip.y + slot.scissor_clip.h});
        if (clip_x1 <= clip_x0 || clip_y1 <= clip_y0) continue;

        const int ix0 = static_cast<int>(std::floor(clip_x0));
        const int iy0 = static_cast<int>(std::floor(clip_y0));
        const int ix1 = std::min(static_cast<int>(viewport_w), static_cast<int>(std::ceil(clip_x1)));
        const int iy1 = std::min(static_cast<int>(viewport_h), static_cast<int>(std::ceil(clip_y1)));

        for (int py = iy0; py < iy1; ++py) {
            const float u_y = ((static_cast<float>(py) + 0.5f) - slot.logical_bounds.y) / slot.logical_bounds.h;
            if (u_y < 0.0f || u_y >= 1.0f) continue;
            const uint32_t sy = std::min(tex->height - 1, static_cast<uint32_t>(u_y * static_cast<float>(tex->height)));
            for (int px = ix0; px < ix1; ++px) {
                const float u_x = ((static_cast<float>(px) + 0.5f) - slot.logical_bounds.x) / slot.logical_bounds.w;
                if (u_x < 0.0f || u_x >= 1.0f) continue;
                const uint32_t sx = std::min(tex->width - 1, static_cast<uint32_t>(u_x * static_cast<float>(tex->width)));
                const uint8_t* sp = tex->rgba.data() + (static_cast<size_t>(sy) * tex->width + sx) * 4;
                uint8_t* dp = out_rgba + (static_cast<size_t>(py) * viewport_w + px) * 4;
                blend_pixel_rgba(dp, {sp[0], sp[1], sp[2], sp[3]}, slot.opacity);
            }
        }
    }
    return true;
}

size_t kova_composite_surface_slots_png(const kova_gpu_device_t* dev, uint32_t viewport_w,
                                        uint32_t viewport_h, kova_ui_rgba_c_t backdrop,
                                        uint8_t* out_png, size_t buf_cap) {
    if (!dev || viewport_w == 0 || viewport_h == 0) return 0;
    std::vector<uint8_t> rgba(static_cast<size_t>(viewport_w) * viewport_h * 4);
    if (!kova_composite_surface_slots_rgba(dev, viewport_w, viewport_h, backdrop, rgba.data(), rgba.size())) {
        return 0;
    }
    const auto png = encode_rgba_to_png(rgba.data(), viewport_w, viewport_h);
    if (out_png && buf_cap >= png.size() && !png.empty()) {
        std::memcpy(out_png, png.data(), png.size());
    }
    return png.size();
}

} // extern "C"
