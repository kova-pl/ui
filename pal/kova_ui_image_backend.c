/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Pure C99 image codec backend implementing pal/kova_ui_image_abi.h.
 * Supports PNG (libspng or libpng), JPEG (libjpeg-turbo), WebP (libwebp),
 * AVIF (ISO-BMFF probe + dav1d AV1 frame decode), and SVG header probe. */

#include "pal/kova_ui_image_abi.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(KOVA_UI_IMG_HAS_SPNG) && KOVA_UI_IMG_HAS_SPNG
#include <spng.h>
#elif defined(KOVA_UI_IMG_HAS_LIBPNG) && KOVA_UI_IMG_HAS_LIBPNG
#include <png.h>
#endif

#if defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG
#include <turbojpeg.h>
#endif

#if defined(KOVA_UI_IMG_HAS_WEBP) && KOVA_UI_IMG_HAS_WEBP
#include <webp/decode.h>
#endif

#if defined(KOVA_UI_IMG_HAS_DAV1D) && KOVA_UI_IMG_HAS_DAV1D
#include <dav1d/dav1d.h>
#endif

/* -------------------------------------------------------------------------
 * Overflow-safe dimension & byte utilities
 * ------------------------------------------------------------------------- */

static uint32_t read_be16(const uint8_t* p) {
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

static uint32_t read_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t* p) {
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static uint64_t read_be_n(const uint8_t* p, uint8_t n) {
    uint64_t v = 0;
    for (uint8_t i = 0; i < n; ++i) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

#if (defined(KOVA_UI_IMG_HAS_SPNG) && KOVA_UI_IMG_HAS_SPNG) || \
    (defined(KOVA_UI_IMG_HAS_LIBPNG) && KOVA_UI_IMG_HAS_LIBPNG) || \
    (defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG) || \
    (defined(KOVA_UI_IMG_HAS_WEBP) && KOVA_UI_IMG_HAS_WEBP) || \
    (defined(KOVA_UI_IMG_HAS_DAV1D) && KOVA_UI_IMG_HAS_DAV1D)
static bool checked_rgba_bytes(
    uint64_t w,
    uint64_t h,
    size_t* out_bytes,
    uint32_t* out_stride
) {
    if (w == 0 || h == 0 || w > KOVA_UI_IMG_MAX_DIM || h > KOVA_UI_IMG_MAX_DIM) {
        return false;
    }
    uint64_t pixels = w * h;
    if (pixels > KOVA_UI_IMG_MAX_PIXELS) {
        return false;
    }
    uint64_t stride = w * 4ull;
    uint64_t bytes = pixels * 4ull;
    if (stride > (uint64_t)INT_MAX || stride > UINT32_MAX ||
        bytes > (uint64_t)SIZE_MAX || bytes > UINT32_MAX) {
        return false;
    }
    if (out_bytes) *out_bytes = (size_t)bytes;
    if (out_stride) *out_stride = (uint32_t)stride;
    return true;
}
#endif

static uint32_t pixel_format_bpp(uint32_t pixfmt) {
    switch (pixfmt) {
        case KOVA_UI_PIX_RGBA8: return 4u;
        case KOVA_UI_PIX_RGB8:  return 3u;
        case KOVA_UI_PIX_BGRA8: return 4u;
        default: return 0u;
    }
}

static int32_t validate_input_image(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint32_t* out_bpp
) {
    if (!pixels) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    uint32_t bpp = pixel_format_bpp(pixel_format);
    if (bpp == 0u) {
        return KOVA_UI_IMG_ERR_UNSUPPORTED_PIXFMT;
    }
    if (width == 0 || height == 0 ||
        width > KOVA_UI_IMG_MAX_DIM || height > KOVA_UI_IMG_MAX_DIM) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint64_t total_px = (uint64_t)width * (uint64_t)height;
    if (total_px > KOVA_UI_IMG_MAX_PIXELS) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint64_t min_stride = (uint64_t)width * (uint64_t)bpp;
    if ((uint64_t)stride < min_stride) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    /* Last row only needs min_stride bytes; preceding (height - 1) rows advance by stride. */
    uint64_t needed = (uint64_t)(height - 1u) * (uint64_t)stride + min_stride;
    if (needed > (uint64_t)pixels_len) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    if (out_bpp) *out_bpp = bpp;
    return KOVA_UI_IMG_OK;
}

/* Converts RGBA8/RGB8/BGRA8 with arbitrary stride into tightly packed RGBA8 or RGB8. */
static uint8_t* pack_pixels(
    const uint8_t* src,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t src_fmt,
    bool dst_rgba
) {
    uint32_t dst_bpp = dst_rgba ? 4u : 3u;
    size_t out_len = (size_t)width * (size_t)height * (size_t)dst_bpp;
    uint8_t* out = (uint8_t*)malloc(out_len);
    if (!out) return NULL;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* srow = src + (size_t)y * (size_t)stride;
        uint8_t* drow = out + (size_t)y * (size_t)width * (size_t)dst_bpp;
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t r = 0, g = 0, b = 0, a = 255;
            if (src_fmt == KOVA_UI_PIX_RGBA8) {
                r = srow[x * 4u + 0u];
                g = srow[x * 4u + 1u];
                b = srow[x * 4u + 2u];
                a = srow[x * 4u + 3u];
            } else if (src_fmt == KOVA_UI_PIX_BGRA8) {
                b = srow[x * 4u + 0u];
                g = srow[x * 4u + 1u];
                r = srow[x * 4u + 2u];
                a = srow[x * 4u + 3u];
            } else { /* RGB8 */
                r = srow[x * 3u + 0u];
                g = srow[x * 3u + 1u];
                b = srow[x * 3u + 2u];
                a = 255u;
            }
            if (dst_rgba) {
                drow[x * 4u + 0u] = r;
                drow[x * 4u + 1u] = g;
                drow[x * 4u + 2u] = b;
                drow[x * 4u + 3u] = a;
            } else {
                drow[x * 3u + 0u] = r;
                drow[x * 3u + 1u] = g;
                drow[x * 3u + 2u] = b;
            }
        }
    }
    return out;
}

/* -------------------------------------------------------------------------
 * Format detection helpers
 * ------------------------------------------------------------------------- */

static bool is_png(const uint8_t* data, size_t len) {
    static const uint8_t sig[8] = {137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u};
    return len >= 8u && memcmp(data, sig, 8u) == 0;
}

static bool is_jpeg(const uint8_t* data, size_t len) {
    return len >= 3u && data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu;
}

static bool is_webp(const uint8_t* data, size_t len) {
    return len >= 12u &&
           memcmp(data, "RIFF", 4u) == 0 &&
           memcmp(data + 8u, "WEBP", 4u) == 0;
}

static bool is_avif(const uint8_t* data, size_t len) {
    if (len < 16u) return false;
    uint32_t box_size = read_be32(data);
    if (memcmp(data + 4u, "ftyp", 4u) != 0) return false;
    if (box_size < 16u || box_size > len) return false;
    /* Check major brand */
    if (memcmp(data + 8u, "avif", 4u) == 0 || memcmp(data + 8u, "avis", 4u) == 0) {
        return true;
    }
    /* Check compatible brands list starting at offset 16 */
    for (size_t off = 16u; off + 4u <= box_size; off += 4u) {
        if (memcmp(data + off, "avif", 4u) == 0 || memcmp(data + off, "avis", 4u) == 0) {
            return true;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------
 * SVG header probe (pure C99)
 * ------------------------------------------------------------------------- */

static bool match_ci_prefix(const uint8_t* p, size_t rem, const char* kw) {
    size_t klen = strlen(kw);
    if (rem < klen) return false;
    for (size_t i = 0; i < klen; ++i) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)kw[i])) {
            return false;
        }
    }
    return true;
}

static size_t skip_ws(const uint8_t* data, size_t len, size_t pos) {
    while (pos < len && (data[pos] == ' ' || data[pos] == '\t' ||
                         data[pos] == '\r' || data[pos] == '\n')) {
        pos++;
    }
    return pos;
}

static bool find_svg_tag(const uint8_t* data, size_t len, size_t* out_tag_start, size_t* out_tag_end) {
    size_t pos = 0;
    if (len >= 3u && data[0] == 0xEFu && data[1] == 0xBBu && data[2] == 0xBFu) {
        pos = 3u;
    }
    size_t scan_limit = len < 4096u ? len : 4096u;
    int guard = 0;
    while (pos < scan_limit && guard++ < 64) {
        pos = skip_ws(data, scan_limit, pos);
        if (pos >= scan_limit || data[pos] != '<') {
            return false;
        }
        if (match_ci_prefix(data + pos, scan_limit - pos, "<?")) {
            /* XML processing instruction */
            pos += 2u;
            while (pos + 1u < scan_limit && !(data[pos] == '?' && data[pos + 1u] == '>')) {
                pos++;
            }
            if (pos + 1u >= scan_limit) return false;
            pos += 2u;
            continue;
        }
        if (match_ci_prefix(data + pos, scan_limit - pos, "<!--")) {
            pos += 4u;
            while (pos + 2u < scan_limit &&
                   !(data[pos] == '-' && data[pos + 1u] == '-' && data[pos + 2u] == '>')) {
                pos++;
            }
            if (pos + 2u >= scan_limit) return false;
            pos += 3u;
            continue;
        }
        if (match_ci_prefix(data + pos, scan_limit - pos, "<!DOCTYPE")) {
            pos += 9u;
            int depth = 1;
            while (pos < scan_limit && depth > 0) {
                if (data[pos] == '<') depth++;
                else if (data[pos] == '>') depth--;
                pos++;
            }
            continue;
        }
        if (match_ci_prefix(data + pos, scan_limit - pos, "<svg")) {
            size_t next = pos + 4u;
            if (next < scan_limit &&
                (isspace((unsigned char)data[next]) || data[next] == '>' || data[next] == '/')) {
                size_t end = next;
                while (end < scan_limit && data[end] != '>') {
                    end++;
                }
                if (end < scan_limit) {
                    *out_tag_start = pos;
                    *out_tag_end = end;
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}

static bool parse_ascii_double(const char* s, const char** out_end, double* out_val) {
    const char* p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    bool neg = false;
    if (*p == '-') { neg = true; p++; }
    else if (*p == '+') { p++; }

    double val = 0.0;
    bool has_digits = false;
    while (*p >= '0' && *p <= '9') {
        has_digits = true;
        val = val * 10.0 + (double)(*p - '0');
        p++;
    }
    if (*p == '.') {
        p++;
        double frac = 0.1;
        while (*p >= '0' && *p <= '9') {
            has_digits = true;
            val += (double)(*p - '0') * frac;
            frac *= 0.1;
            p++;
        }
    }
    if (!has_digits) return false;
    if (*p == 'e' || *p == 'E') {
        const char* ep = p + 1;
        bool eneg = false;
        if (*ep == '-') { eneg = true; ep++; }
        else if (*ep == '+') { ep++; }
        int exp_val = 0;
        bool has_exp = false;
        while (*ep >= '0' && *ep <= '9') {
            has_exp = true;
            if (exp_val < 308) exp_val = exp_val * 10 + (*ep - '0');
            ep++;
        }
        if (has_exp) {
            p = ep;
            double scale = 1.0;
            for (int i = 0; i < exp_val; ++i) scale *= 10.0;
            val = eneg ? (val / scale) : (val * scale);
        }
    }
    if (neg) val = -val;
    if (!isfinite(val)) return false;
    if (out_end) *out_end = p;
    *out_val = val;
    return true;
}

/* Quote-aware SVG start-tag attribute finder (skips tag name and quoted attribute values). */
static bool find_svg_attr_value(
    const uint8_t* tag,
    size_t tag_len,
    const char* attr_name,
    size_t* out_val_start,
    size_t* out_val_len
) {
    size_t alen = strlen(attr_name);
    size_t pos = 0;
    /* Skip opening "<svg" tag name */
    while (pos < tag_len && !isspace((unsigned char)tag[pos])) pos++;
    while (pos < tag_len) {
        while (pos < tag_len && isspace((unsigned char)tag[pos])) pos++;
        if (pos >= tag_len || tag[pos] == '/' || tag[pos] == '>') break;
        size_t name_start = pos;
        while (pos < tag_len && !isspace((unsigned char)tag[pos]) &&
               tag[pos] != '=' && tag[pos] != '/' && tag[pos] != '>') {
            pos++;
        }
        size_t name_len = pos - name_start;
        while (pos < tag_len && isspace((unsigned char)tag[pos])) pos++;
        if (pos >= tag_len || tag[pos] != '=') {
            /* Boolean attribute without value */
            continue;
        }
        pos++; /* skip '=' */
        while (pos < tag_len && isspace((unsigned char)tag[pos])) pos++;
        if (pos >= tag_len || (tag[pos] != '"' && tag[pos] != '\'')) {
            while (pos < tag_len && !isspace((unsigned char)tag[pos]) && tag[pos] != '>') pos++;
            continue;
        }
        uint8_t quote = tag[pos++];
        size_t val_start = pos;
        while (pos < tag_len && tag[pos] != quote) pos++;
        if (pos >= tag_len) return false; /* unclosed quote */
        size_t val_len = pos - val_start;
        pos++; /* skip closing quote */

        if (name_len == alen && match_ci_prefix(tag + name_start, name_len, attr_name)) {
            *out_val_start = val_start;
            *out_val_len = val_len;
            return true;
        }
    }
    return false;
}

static bool parse_svg_attr_double(
    const uint8_t* tag,
    size_t tag_len,
    const char* attr_name,
    double* out_val
) {
    size_t val_start = 0, val_len = 0;
    if (!find_svg_attr_value(tag, tag_len, attr_name, &val_start, &val_len)) {
        return false;
    }
    if (val_len == 0 || val_len >= 64u) return false;
    char buf[64];
    memcpy(buf, tag + val_start, val_len);
    buf[val_len] = '\0';
    const char* endp = NULL;
    double v = 0.0;
    if (!parse_ascii_double(buf, &endp, &v) || v <= 0.0) return false;
    while (*endp == ' ' || *endp == '\t') endp++;
    /* Ignore percentage dimensions so viewBox can supply intrinsic size. */
    if (*endp == '%') return false;
    *out_val = v;
    return true;
}

static bool parse_svg_viewbox(
    const uint8_t* tag,
    size_t tag_len,
    double* out_w,
    double* out_h
) {
    size_t val_start = 0, val_len = 0;
    if (!find_svg_attr_value(tag, tag_len, "viewBox", &val_start, &val_len)) {
        return false;
    }
    if (val_len == 0 || val_len >= 128u) return false;
    char buf[128];
    memcpy(buf, tag + val_start, val_len);
    buf[val_len] = '\0';
    for (size_t k = 0; k < val_len; ++k) {
        if (buf[k] == ',') buf[k] = ' ';
    }
    double nums[4] = {0.0, 0.0, 0.0, 0.0};
    const char* cur = buf;
    for (int n = 0; n < 4; ++n) {
        const char* next = NULL;
        if (!parse_ascii_double(cur, &next, &nums[n])) return false;
        cur = next;
    }
    if (nums[2] <= 0.0 || nums[3] <= 0.0) return false;
    *out_w = nums[2];
    *out_h = nums[3];
    return true;
}

static int32_t probe_svg(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
    size_t start = 0, end = 0;
    if (!find_svg_tag(data, len, &start, &end)) {
        return KOVA_UI_IMG_ERR_UNSUPPORTED_FORMAT;
    }
    double w = 0.0, h = 0.0;
    bool has_w = parse_svg_attr_double(data + start, end - start, "width", &w);
    bool has_h = parse_svg_attr_double(data + start, end - start, "height", &h);
    if (!has_w || !has_h) {
        double vw = 0.0, vh = 0.0;
        if (parse_svg_viewbox(data + start, end - start, &vw, &vh)) {
            if (!has_w) w = vw;
            if (!has_h) h = vh;
        }
    }
    uint32_t uw = (w > 0.0 && w <= (double)KOVA_UI_IMG_MAX_DIM) ? (uint32_t)ceil(w) : 0u;
    uint32_t uh = (h > 0.0 && h <= (double)KOVA_UI_IMG_MAX_DIM) ? (uint32_t)ceil(h) : 0u;
    out_info->width = uw;
    out_info->height = uh;
    out_info->format = KOVA_UI_IMG_FMT_SVG;
    out_info->has_alpha = 1u;
    return KOVA_UI_IMG_OK;
}

/* -------------------------------------------------------------------------
 * PNG probe / decode / encode (libspng preferred, libpng fallback)
 * ------------------------------------------------------------------------- */

static int32_t probe_png(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
    if (len < 29u) return KOVA_UI_IMG_ERR_INVALID_DATA;
    /* IHDR chunk starts at offset 8: 4-byte length (13), "IHDR", 13 bytes payload */
    uint32_t ihdr_len = read_be32(data + 8u);
    if (ihdr_len < 13u || memcmp(data + 12u, "IHDR", 4u) != 0) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    uint32_t w = read_be32(data + 16u);
    uint32_t h = read_be32(data + 20u);
    uint8_t color_type = data[25u];
    if (w == 0 || h == 0) return KOVA_UI_IMG_ERR_INVALID_DATA;
    if (w > KOVA_UI_IMG_MAX_DIM || h > KOVA_UI_IMG_MAX_DIM) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    bool has_alpha = (color_type == 4u || color_type == 6u);
    /* Also scan chunks for tRNS before IDAT if palette/gray/rgb */
    if (!has_alpha) {
        size_t off = 8u;
        while (off <= len && len - off >= 12u) {
            uint32_t clen = read_be32(data + off);
            const uint8_t* ctype = data + off + 4u;
            if (memcmp(ctype, "tRNS", 4u) == 0) {
                has_alpha = true;
                break;
            }
            if (memcmp(ctype, "IDAT", 4u) == 0 || memcmp(ctype, "IEND", 4u) == 0) {
                break;
            }
            if ((uint64_t)clen > (uint64_t)(len - off - 12u)) break;
            off += (size_t)12u + (size_t)clen;
        }
    }
    out_info->width = w;
    out_info->height = h;
    out_info->format = KOVA_UI_IMG_FMT_PNG;
    out_info->has_alpha = has_alpha ? 1u : 0u;
    return KOVA_UI_IMG_OK;
}

static int32_t decode_png(const uint8_t* data, size_t len, kova_ui_image_buffer_t* out_buf) {
#if defined(KOVA_UI_IMG_HAS_SPNG) && KOVA_UI_IMG_HAS_SPNG
    spng_ctx* ctx = spng_ctx_new(0);
    if (!ctx) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    spng_set_image_limits(ctx, KOVA_UI_IMG_MAX_DIM, KOVA_UI_IMG_MAX_DIM);
    if (spng_set_png_buffer(ctx, data, len) != 0) {
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    struct spng_ihdr ihdr;
    if (spng_get_ihdr(ctx, &ihdr) != 0) {
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    size_t nb = 0;
    uint32_t stride = 0;
    if (!checked_rgba_bytes(ihdr.width, ihdr.height, &nb, &stride)) {
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint8_t* out = (uint8_t*)malloc(nb);
    if (!out) {
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    if (spng_decode_image(ctx, out, nb, SPNG_FMT_RGBA8, SPNG_DECODE_TRNS) != 0) {
        free(out);
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    spng_ctx_free(ctx);
    out_buf->data = out;
    out_buf->len = nb;
    out_buf->width = ihdr.width;
    out_buf->height = ihdr.height;
    out_buf->stride = stride;
    out_buf->pixel_format = KOVA_UI_PIX_RGBA8;
    return KOVA_UI_IMG_OK;
#elif defined(KOVA_UI_IMG_HAS_LIBPNG) && KOVA_UI_IMG_HAS_LIBPNG
    png_image image;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, data, len)) {
        png_image_free(&image);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    image.format = PNG_FORMAT_RGBA;
    size_t nb = 0;
    uint32_t stride = 0;
    if (!checked_rgba_bytes(image.width, image.height, &nb, &stride)) {
        png_image_free(&image);
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint8_t* out = (uint8_t*)malloc(nb);
    if (!out) {
        png_image_free(&image);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    if (!png_image_finish_read(&image, NULL, out, (png_int_32)stride, NULL)) {
        png_image_free(&image);
        free(out);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    uint32_t w = image.width;
    uint32_t h = image.height;
    png_image_free(&image);
    out_buf->data = out;
    out_buf->len = nb;
    out_buf->width = w;
    out_buf->height = h;
    out_buf->stride = stride;
    out_buf->pixel_format = KOVA_UI_PIX_RGBA8;
    return KOVA_UI_IMG_OK;
#else
    (void)data; (void)len; (void)out_buf;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

static int32_t encode_png_impl(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t** out_data,
    size_t* out_len
) {
    uint32_t bpp = 0;
    int32_t rc = validate_input_image(pixels, pixels_len, width, height, stride, pixel_format, &bpp);
    if (rc != KOVA_UI_IMG_OK) return rc;

    bool has_alpha = (pixel_format != KOVA_UI_PIX_RGB8);
    uint8_t* packed = pack_pixels(pixels, width, height, stride, pixel_format, has_alpha);
    if (!packed) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;

#if defined(KOVA_UI_IMG_HAS_SPNG) && KOVA_UI_IMG_HAS_SPNG
    spng_ctx* ctx = spng_ctx_new(SPNG_CTX_ENCODER);
    if (!ctx) {
        free(packed);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    spng_set_option(ctx, SPNG_ENCODE_TO_BUFFER, 1);
    struct spng_ihdr ihdr;
    memset(&ihdr, 0, sizeof(ihdr));
    ihdr.width = width;
    ihdr.height = height;
    ihdr.bit_depth = 8;
    ihdr.color_type = has_alpha ? SPNG_COLOR_TYPE_TRUECOLOR_ALPHA : SPNG_COLOR_TYPE_TRUECOLOR;
    if (spng_set_ihdr(ctx, &ihdr) != 0) {
        spng_ctx_free(ctx);
        free(packed);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    size_t packed_len = (size_t)width * (size_t)height * (has_alpha ? 4u : 3u);
    int err = spng_encode_image(ctx, packed, packed_len, SPNG_FMT_PNG, SPNG_ENCODE_FINALIZE);
    free(packed);
    if (err != 0) {
        spng_ctx_free(ctx);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    size_t png_len = 0;
    int buf_err = 0;
    void* png_buf = spng_get_png_buffer(ctx, &png_len, &buf_err);
    spng_ctx_free(ctx);
    if (!png_buf || buf_err != 0 || png_len == 0) {
        free(png_buf);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    *out_data = (uint8_t*)png_buf;
    *out_len = png_len;
    return KOVA_UI_IMG_OK;
#elif defined(KOVA_UI_IMG_HAS_LIBPNG) && KOVA_UI_IMG_HAS_LIBPNG
    png_image image;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    image.width = width;
    image.height = height;
    image.format = has_alpha ? PNG_FORMAT_RGBA : PNG_FORMAT_RGB;
    png_int_32 packed_stride = (png_int_32)(width * (has_alpha ? 4u : 3u));

    png_alloc_size_t mem_bytes = 0;
    if (!png_image_write_to_memory(&image, NULL, &mem_bytes, 0, packed, packed_stride, NULL) ||
        mem_bytes == 0) {
        png_image_free(&image);
        free(packed);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    uint8_t* out = (uint8_t*)malloc((size_t)mem_bytes);
    if (!out) {
        png_image_free(&image);
        free(packed);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    png_alloc_size_t actual_bytes = mem_bytes;
    if (!png_image_write_to_memory(&image, out, &actual_bytes, 0, packed, packed_stride, NULL)) {
        png_image_free(&image);
        free(out);
        free(packed);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    png_image_free(&image);
    free(packed);
    *out_data = out;
    *out_len = (size_t)actual_bytes;
    return KOVA_UI_IMG_OK;
#else
    free(packed);
    (void)out_data; (void)out_len;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

/* -------------------------------------------------------------------------
 * JPEG probe / decode / encode (libjpeg-turbo)
 * ------------------------------------------------------------------------- */

#if !(defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG)
static int32_t probe_jpeg_sof_fallback(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
    size_t pos = 2u;
    while (pos + 4u <= len) {
        while (pos < len && data[pos] != 0xFFu) pos++;
        while (pos < len && data[pos] == 0xFFu) pos++;
        if (pos >= len) break;
        uint8_t marker = data[pos++];
        if (marker == 0xD9u || marker == 0xDAu) break; /* EOI / SOS */
        if (marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u)) continue;
        if (pos + 2u > len) break;
        uint32_t seg_len = read_be16(data + pos);
        if (seg_len < 2u || pos + seg_len > len) break;
        bool is_sof = (marker >= 0xC0u && marker <= 0xCFu &&
                       marker != 0xC4u && marker != 0xC8u && marker != 0xCCu);
        if (is_sof && seg_len >= 7u) {
            uint32_t h = read_be16(data + pos + 3u);
            uint32_t w = read_be16(data + pos + 5u);
            if (w == 0 || h == 0) return KOVA_UI_IMG_ERR_INVALID_DATA;
            if (w > KOVA_UI_IMG_MAX_DIM || h > KOVA_UI_IMG_MAX_DIM) {
                return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
            }
            out_info->width = w;
            out_info->height = h;
            out_info->format = KOVA_UI_IMG_FMT_JPEG;
            out_info->has_alpha = 0u;
            return KOVA_UI_IMG_OK;
        }
        pos += seg_len;
    }
    return KOVA_UI_IMG_ERR_INVALID_DATA;
}
#endif

static int32_t probe_jpeg(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
#if defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG
    if (len > (size_t)ULONG_MAX) return KOVA_UI_IMG_ERR_INVALID_DATA;
    tjhandle h = tjInitDecompress();
    if (!h) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    int w = 0, ht = 0, subsamp = 0, colorspace = 0;
    int rc = tjDecompressHeader3(h, data, (unsigned long)len, &w, &ht, &subsamp, &colorspace);
    tjDestroy(h);
    if (rc != 0 || w <= 0 || ht <= 0) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    if ((uint32_t)w > KOVA_UI_IMG_MAX_DIM || (uint32_t)ht > KOVA_UI_IMG_MAX_DIM) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    out_info->width = (uint32_t)w;
    out_info->height = (uint32_t)ht;
    out_info->format = KOVA_UI_IMG_FMT_JPEG;
    out_info->has_alpha = 0u;
    return KOVA_UI_IMG_OK;
#else
    return probe_jpeg_sof_fallback(data, len, out_info);
#endif
}

static int32_t decode_jpeg(const uint8_t* data, size_t len, kova_ui_image_buffer_t* out_buf) {
#if defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG
    if (len > (size_t)ULONG_MAX) return KOVA_UI_IMG_ERR_INVALID_DATA;
    tjhandle h = tjInitDecompress();
    if (!h) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    int w = 0, ht = 0, subsamp = 0, colorspace = 0;
    if (tjDecompressHeader3(h, data, (unsigned long)len, &w, &ht, &subsamp, &colorspace) != 0 ||
        w <= 0 || ht <= 0) {
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    size_t nb = 0;
    uint32_t stride = 0;
    if (!checked_rgba_bytes((uint64_t)w, (uint64_t)ht, &nb, &stride)) {
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint8_t* out = (uint8_t*)malloc(nb);
    if (!out) {
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    if (tjDecompress2(h, data, (unsigned long)len, out, w, (int)stride, ht, TJPF_RGBA, TJFLAG_ACCURATEDCT) != 0) {
        free(out);
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    tjDestroy(h);
    out_buf->data = out;
    out_buf->len = nb;
    out_buf->width = (uint32_t)w;
    out_buf->height = (uint32_t)ht;
    out_buf->stride = stride;
    out_buf->pixel_format = KOVA_UI_PIX_RGBA8;
    return KOVA_UI_IMG_OK;
#else
    (void)data; (void)len; (void)out_buf;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

static int32_t encode_jpeg_impl(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t quality,
    uint8_t** out_data,
    size_t* out_len
) {
    uint32_t bpp = 0;
    int32_t rc = validate_input_image(pixels, pixels_len, width, height, stride, pixel_format, &bpp);
    if (rc != KOVA_UI_IMG_OK) return rc;

#if defined(KOVA_UI_IMG_HAS_TURBOJPEG) && KOVA_UI_IMG_HAS_TURBOJPEG
    int q = (int)quality;
    if (q < 1) q = 1;
    if (q > 100) q = 100;

    int tj_fmt = TJPF_RGBA;
    if (pixel_format == KOVA_UI_PIX_RGB8) tj_fmt = TJPF_RGB;
    else if (pixel_format == KOVA_UI_PIX_BGRA8) tj_fmt = TJPF_BGRA;

    if (stride > (uint32_t)INT_MAX) return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;

    tjhandle h = tjInitCompress();
    if (!h) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;

    unsigned char* jpeg_buf = NULL;
    unsigned long jpeg_size = 0;
    int subsamp = (q >= 95) ? TJSAMP_444 : TJSAMP_420;
    if (tjCompress2(h, pixels, (int)width, (int)stride, (int)height, tj_fmt,
                    &jpeg_buf, &jpeg_size, subsamp, q, TJFLAG_ACCURATEDCT) != 0 ||
        !jpeg_buf || jpeg_size == 0) {
        if (jpeg_buf) tjFree(jpeg_buf);
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_ENCODE_FAILED;
    }
    uint8_t* out = (uint8_t*)malloc((size_t)jpeg_size);
    if (!out) {
        tjFree(jpeg_buf);
        tjDestroy(h);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }
    memcpy(out, jpeg_buf, (size_t)jpeg_size);
    tjFree(jpeg_buf);
    tjDestroy(h);
    *out_data = out;
    *out_len = (size_t)jpeg_size;
    return KOVA_UI_IMG_OK;
#else
    (void)quality; (void)out_data; (void)out_len;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

/* -------------------------------------------------------------------------
 * WebP probe / decode (libwebp)
 * ------------------------------------------------------------------------- */

static int32_t probe_webp(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
#if defined(KOVA_UI_IMG_HAS_WEBP) && KOVA_UI_IMG_HAS_WEBP
    WebPBitstreamFeatures features;
    if (WebPGetFeatures(data, len, &features) != VP8_STATUS_OK ||
        features.width <= 0 || features.height <= 0) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    if ((uint32_t)features.width > KOVA_UI_IMG_MAX_DIM ||
        (uint32_t)features.height > KOVA_UI_IMG_MAX_DIM) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    out_info->width = (uint32_t)features.width;
    out_info->height = (uint32_t)features.height;
    out_info->format = KOVA_UI_IMG_FMT_WEBP;
    out_info->has_alpha = features.has_alpha ? 1u : 0u;
    return KOVA_UI_IMG_OK;
#else
    (void)data; (void)len; (void)out_info;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

static int32_t decode_webp(const uint8_t* data, size_t len, kova_ui_image_buffer_t* out_buf) {
#if defined(KOVA_UI_IMG_HAS_WEBP) && KOVA_UI_IMG_HAS_WEBP
    int w = 0, ht = 0;
    if (!WebPGetInfo(data, len, &w, &ht) || w <= 0 || ht <= 0) {
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    size_t nb = 0;
    uint32_t stride = 0;
    if (!checked_rgba_bytes((uint64_t)w, (uint64_t)ht, &nb, &stride)) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    uint8_t* out = (uint8_t*)malloc(nb);
    if (!out) return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    if (!WebPDecodeRGBAInto(data, len, out, nb, (int)stride)) {
        free(out);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    out_buf->data = out;
    out_buf->len = nb;
    out_buf->width = (uint32_t)w;
    out_buf->height = (uint32_t)ht;
    out_buf->stride = stride;
    out_buf->pixel_format = KOVA_UI_PIX_RGBA8;
    return KOVA_UI_IMG_OK;
#else
    (void)data; (void)len; (void)out_buf;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
#endif
}

/* -------------------------------------------------------------------------
 * AVIF ISO-BMFF container parser + optional dav1d AV1 frame decode
 * ------------------------------------------------------------------------- */

typedef struct avif_extent_t {
    uint64_t offset;
    uint64_t length;
} avif_extent_t;

typedef struct avif_parsed_t {
    uint32_t width;
    uint32_t height;
    bool has_ispe;
    bool has_alpha_auxc;
    uint32_t alpha_auxc_prop_idx; /* 1-based index in ipco */
    bool has_alpha;
    uint32_t primary_item_id;
    bool has_primary_id;
    uint32_t alpha_item_id;
    bool has_alpha_id;
    /* Primary item payload slice (contiguous single-extent or idat-relative) */
    uint8_t primary_construction_method;
    uint64_t primary_offset;
    uint64_t primary_length;
    bool has_primary_loc;
    uint8_t alpha_construction_method;
    uint64_t alpha_offset;
    uint64_t alpha_length;
    bool has_alpha_loc;
    uint64_t idat_offset;
    uint64_t idat_length;
    bool has_idat;
} avif_parsed_t;

static bool next_bmff_box(
    const uint8_t* buf,
    size_t buf_len,
    size_t* cursor,
    uint8_t out_type[4],
    size_t* out_payload_off,
    size_t* out_payload_len
) {
    if (*cursor > buf_len || buf_len - *cursor < 8u) return false;
    uint64_t rem = (uint64_t)(buf_len - *cursor);
    uint64_t size = read_be32(buf + *cursor);
    memcpy(out_type, buf + *cursor + 4u, 4u);
    size_t hdr = 8u;
    if (size == 1u) {
        if (rem < 16u) return false;
        size = read_be64(buf + *cursor + 8u);
        hdr = 16u;
    } else if (size == 0u) {
        size = rem;
    }
    if (size < (uint64_t)hdr || size > rem) {
        return false;
    }
    *out_payload_off = *cursor + hdr;
    *out_payload_len = (size_t)(size - (uint64_t)hdr);
    *cursor += (size_t)size;
    return true;
}

static void parse_avif_ipco(const uint8_t* payload, size_t plen, avif_parsed_t* st) {
    size_t cur = 0;
    uint8_t btype[4];
    size_t boff = 0, blen = 0;
    uint32_t prop_idx = 0;
    while (next_bmff_box(payload, plen, &cur, btype, &boff, &blen)) {
        prop_idx++;
        if (memcmp(btype, "ispe", 4u) == 0 && blen >= 12u) {
            /* FullBox: 4 bytes version/flags, 4 bytes width, 4 bytes height */
            uint32_t w = read_be32(payload + boff + 4u);
            uint32_t h = read_be32(payload + boff + 8u);
            if (w > 0 && h > 0 && (!st->has_ispe || w > st->width || h > st->height)) {
                st->width = w;
                st->height = h;
                st->has_ispe = true;
            }
        } else if (memcmp(btype, "auxC", 4u) == 0 && blen > 4u) {
            /* Match exact AVIF/HEIF alpha auxiliary URN */
            static const char k_alpha_urn[] = "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha";
            size_t ulen = sizeof(k_alpha_urn) - 1u;
            if (blen >= 4u + ulen &&
                memcmp(payload + boff + 4u, k_alpha_urn, ulen) == 0 &&
                (blen == 4u + ulen || payload[boff + 4u + ulen] == '\0')) {
                st->has_alpha_auxc = true;
                st->alpha_auxc_prop_idx = prop_idx;
                st->has_alpha = true;
            }
        }
    }
}

static bool ipma_item_has_prop(
    const uint8_t* payload,
    size_t plen,
    uint32_t target_item_id,
    uint32_t target_prop_idx
) {
    if (plen < 8u || target_prop_idx == 0u) return false;
    uint8_t version = payload[0];
    uint32_t flags = ((uint32_t)payload[1] << 16) | ((uint32_t)payload[2] << 8) | (uint32_t)payload[3];
    bool large_prop = (flags & 1u) != 0u;
    uint32_t entry_count = read_be32(payload + 4u);
    size_t pos = 8u;
    for (uint32_t i = 0; i < entry_count && pos < plen; ++i) {
        uint32_t item_id = 0;
        if (version < 1u) {
            if (plen - pos < 2u) return false;
            item_id = read_be16(payload + pos);
            pos += 2u;
        } else {
            if (plen - pos < 4u) return false;
            item_id = read_be32(payload + pos);
            pos += 4u;
        }
        if (plen - pos < 1u) return false;
        uint8_t assoc_count = payload[pos++];
        for (uint8_t a = 0; a < assoc_count; ++a) {
            uint32_t pidx = 0;
            if (large_prop) {
                if (plen - pos < 2u) return false;
                pidx = read_be16(payload + pos) & 0x7FFFu;
                pos += 2u;
            } else {
                if (plen - pos < 1u) return false;
                pidx = (uint32_t)(payload[pos++] & 0x7Fu);
            }
            if (item_id == target_item_id && pidx == target_prop_idx) {
                return true;
            }
        }
    }
    return false;
}

static void parse_avif_iloc(const uint8_t* payload, size_t plen, avif_parsed_t* st) {
    if (plen < 8u) return;
    uint8_t version = payload[0];
    uint8_t offset_size = (payload[4] >> 4) & 0x0Fu;
    uint8_t length_size = payload[4] & 0x0Fu;
    uint8_t base_offset_size = (payload[5] >> 4) & 0x0Fu;
    uint8_t index_size = (version == 1u || version == 2u) ? (payload[5] & 0x0Fu) : 0u;
    if (offset_size > 8u || length_size > 8u || base_offset_size > 8u || index_size > 8u) {
        return;
    }
    size_t pos = 6u;
    uint32_t item_count = 0;
    if (version < 2u) {
        if (pos + 2u > plen) return;
        item_count = read_be16(payload + pos);
        pos += 2u;
    } else if (version == 2u) {
        if (pos + 4u > plen) return;
        item_count = read_be32(payload + pos);
        pos += 4u;
    } else {
        return;
    }

    for (uint32_t i = 0; i < item_count && pos < plen; ++i) {
        uint32_t item_id = 0;
        if (version < 2u) {
            if (pos + 2u > plen) return;
            item_id = read_be16(payload + pos);
            pos += 2u;
        } else {
            if (pos + 4u > plen) return;
            item_id = read_be32(payload + pos);
            pos += 4u;
        }
        uint8_t construction_method = 0;
        if (version == 1u || version == 2u) {
            if (pos + 2u > plen) return;
            construction_method = payload[pos + 1u] & 0x0Fu;
            pos += 2u;
        }
        if (pos + 2u + base_offset_size + 2u > plen) return;
        pos += 2u; /* data_reference_index */
        uint64_t base_offset = read_be_n(payload + pos, base_offset_size);
        pos += base_offset_size;
        uint32_t extent_count = read_be16(payload + pos);
        pos += 2u;

        bool matched_primary = (st->has_primary_id && item_id == st->primary_item_id) ||
                               (!st->has_primary_id && i == 0);
        bool matched_alpha = (st->has_alpha_id && item_id == st->alpha_item_id);

        size_t step = (size_t)index_size + (size_t)offset_size + (size_t)length_size;
        if (step == 0u && extent_count > 1u) {
            return;
        }
        for (uint32_t e = 0; e < extent_count; ++e) {
            if (plen - pos < step) return;
            pos += index_size;
            uint64_t ext_off = read_be_n(payload + pos, offset_size);
            pos += offset_size;
            uint64_t ext_len = read_be_n(payload + pos, length_size);
            pos += length_size;
            if (e == 0 && extent_count == 1u) {
                if (base_offset > UINT64_MAX - ext_off) {
                    return;
                }
                if (matched_primary && !st->has_primary_loc) {
                    st->primary_construction_method = construction_method;
                    st->primary_offset = base_offset + ext_off;
                    st->primary_length = ext_len;
                    st->has_primary_loc = true;
                } else if (matched_alpha && !st->has_alpha_loc) {
                    st->alpha_construction_method = construction_method;
                    st->alpha_offset = base_offset + ext_off;
                    st->alpha_length = ext_len;
                    st->has_alpha_loc = true;
                }
            }
        }
    }
}

static void parse_avif_meta(const uint8_t* payload, size_t plen, avif_parsed_t* st) {
    if (plen < 4u) return; /* FullBox version/flags */
    /* First pass: pitm, iprp (ipco + ipma), idat; defer iref & iloc so pitm/ipma are known. */
    size_t cur = 4u;
    uint8_t btype[4];
    size_t boff = 0, blen = 0;
    size_t iloc_off = 0, iloc_len = 0;
    bool found_iloc = false;
    size_t iref_off = 0, iref_len = 0;
    bool found_iref = false;
    size_t ipma_off = 0, ipma_len = 0;
    bool found_ipma = false;

    while (next_bmff_box(payload, plen, &cur, btype, &boff, &blen)) {
        if (memcmp(btype, "pitm", 4u) == 0 && blen >= 6u) {
            uint8_t ver = payload[boff];
            if (ver == 0 && blen >= 6u) {
                st->primary_item_id = read_be16(payload + boff + 4u);
                st->has_primary_id = true;
            } else if (ver != 0 && blen >= 8u) {
                st->primary_item_id = read_be32(payload + boff + 4u);
                st->has_primary_id = true;
            }
        } else if (memcmp(btype, "iprp", 4u) == 0) {
            size_t icur = 0;
            uint8_t itype[4];
            size_t ioff = 0, ilen = 0;
            while (next_bmff_box(payload + boff, blen, &icur, itype, &ioff, &ilen)) {
                if (memcmp(itype, "ipco", 4u) == 0) {
                    parse_avif_ipco(payload + boff + ioff, ilen, st);
                } else if (memcmp(itype, "ipma", 4u) == 0 && !found_ipma) {
                    ipma_off = boff + ioff;
                    ipma_len = ilen;
                    found_ipma = true;
                }
            }
        } else if (memcmp(btype, "iref", 4u) == 0 && blen >= 4u) {
            iref_off = boff;
            iref_len = blen;
            found_iref = true;
        } else if (memcmp(btype, "idat", 4u) == 0) {
            st->idat_offset = boff;
            st->idat_length = blen;
            st->has_idat = true;
        } else if (memcmp(btype, "iloc", 4u) == 0) {
            iloc_off = boff;
            iloc_len = blen;
            found_iloc = true;
        }
    }

    /* Resolve auxiliary alpha item only when auxC alpha URN exists and references primary item. */
    if (found_iref && st->has_alpha_auxc) {
        uint8_t ver = payload[iref_off];
        size_t rcur = 4u;
        uint8_t rtype[4];
        size_t roff = 0, rlen = 0;
        while (next_bmff_box(payload + iref_off, iref_len, &rcur, rtype, &roff, &rlen)) {
            if (memcmp(rtype, "auxl", 4u) == 0) {
                const uint8_t* rp = payload + iref_off + roff;
                uint32_t from_id = 0;
                uint16_t ref_count = 0;
                bool refs_primary = false;
                if (ver == 0 && rlen >= 6u) {
                    from_id = read_be16(rp);
                    ref_count = (uint16_t)read_be16(rp + 2u);
                    for (uint16_t ri = 0; ri < ref_count && 4u + (size_t)(ri + 1u) * 2u <= rlen; ++ri) {
                        uint32_t to_id = read_be16(rp + 4u + (size_t)ri * 2u);
                        if (!st->has_primary_id || to_id == st->primary_item_id) {
                            refs_primary = true;
                            break;
                        }
                    }
                } else if (ver != 0 && rlen >= 10u) {
                    from_id = read_be32(rp);
                    ref_count = (uint16_t)read_be16(rp + 4u);
                    for (uint16_t ri = 0; ri < ref_count && 6u + (size_t)(ri + 1u) * 4u <= rlen; ++ri) {
                        uint32_t to_id = read_be32(rp + 6u + (size_t)ri * 4u);
                        if (!st->has_primary_id || to_id == st->primary_item_id) {
                            refs_primary = true;
                            break;
                        }
                    }
                }
                if (refs_primary &&
                    (!found_ipma || ipma_item_has_prop(payload + ipma_off, ipma_len, from_id, st->alpha_auxc_prop_idx))) {
                    st->alpha_item_id = from_id;
                    st->has_alpha_id = true;
                    break;
                }
            }
        }
    }

    if (found_iloc) {
        parse_avif_iloc(payload + iloc_off, iloc_len, st);
    }
}

static bool parse_avif_container(const uint8_t* data, size_t len, avif_parsed_t* st) {
    memset(st, 0, sizeof(*st));
    size_t cur = 0;
    uint8_t btype[4];
    size_t boff = 0, blen = 0;
    while (next_bmff_box(data, len, &cur, btype, &boff, &blen)) {
        if (memcmp(btype, "meta", 4u) == 0) {
            parse_avif_meta(data + boff, blen, st);
            /* Translate idat offset to file-relative offset */
            if (st->has_idat) {
                st->idat_offset += boff;
            }
            break;
        }
    }
    return st->has_ispe;
}

static int32_t probe_avif(const uint8_t* data, size_t len, kova_ui_image_info_t* out_info) {
    avif_parsed_t st;
    if (!parse_avif_container(data, len, &st)) {
        return KOVA_UI_IMG_ERR_INVALID_DATA;
    }
    if (st.width == 0 || st.height == 0) return KOVA_UI_IMG_ERR_INVALID_DATA;
    if (st.width > KOVA_UI_IMG_MAX_DIM || st.height > KOVA_UI_IMG_MAX_DIM) {
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }
    out_info->width = st.width;
    out_info->height = st.height;
    out_info->format = KOVA_UI_IMG_FMT_AVIF;
    out_info->has_alpha = st.has_alpha ? 1u : 0u;
    return KOVA_UI_IMG_OK;
}

#if defined(KOVA_UI_IMG_HAS_DAV1D) && KOVA_UI_IMG_HAS_DAV1D
static void dav1d_noop_free(const uint8_t* buf, void* cookie) {
    (void)buf;
    (void)cookie;
}

static uint8_t clamp_u8(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 255.0) return 255u;
    return (uint8_t)(v + 0.5);
}

static int32_t decode_av1_obu_single_frame(
    const uint8_t* obu,
    size_t obu_len,
    Dav1dPicture* out_pic
) {
    memset(out_pic, 0, sizeof(*out_pic));
    Dav1dSettings settings;
    dav1d_default_settings(&settings);
    settings.n_threads = 1;
    settings.max_frame_delay = 1;
    settings.frame_size_limit = (unsigned)KOVA_UI_IMG_MAX_PIXELS;

    Dav1dContext* ctx = NULL;
    if (dav1d_open(&ctx, &settings) < 0 || !ctx) {
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }

    Dav1dData ddata;
    memset(&ddata, 0, sizeof(ddata));
    if (dav1d_data_wrap(&ddata, obu, obu_len, dav1d_noop_free, NULL) < 0) {
        dav1d_close(&ctx);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }

    int got_pic = 0;
    int sres = dav1d_send_data(ctx, &ddata);
    if (sres < 0 && sres != DAV1D_ERR(EAGAIN)) {
        dav1d_data_unref(&ddata);
        dav1d_close(&ctx);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    for (int iter = 0; iter < 16; ++iter) {
        int gres = dav1d_get_picture(ctx, out_pic);
        if (gres == 0) {
            got_pic = 1;
            break;
        }
        if (gres != DAV1D_ERR(EAGAIN)) {
            break;
        }
        if (ddata.sz > 0) {
            sres = dav1d_send_data(ctx, &ddata);
            if (sres < 0 && sres != DAV1D_ERR(EAGAIN)) break;
        } else {
            /* Drain buffered frame */
            gres = dav1d_get_picture(ctx, out_pic);
            if (gres == 0) {
                got_pic = 1;
            }
            break;
        }
    }
    if (ddata.sz > 0) {
        dav1d_data_unref(&ddata);
    }
    dav1d_close(&ctx);
    return got_pic ? KOVA_UI_IMG_OK : KOVA_UI_IMG_ERR_DECODE_FAILED;
}

static uint16_t read_plane_sample(const void* plane, ptrdiff_t stride, int x, int y, int bpc) {
    const uint8_t* row = (const uint8_t*)plane + (ptrdiff_t)y * stride;
    if (bpc <= 8) {
        return (uint16_t)row[x];
    }
    uint16_t v = 0;
    memcpy(&v, row + (size_t)x * sizeof(uint16_t), sizeof(v));
    return v;
}

static int32_t decode_avif(const uint8_t* data, size_t len, kova_ui_image_buffer_t* out_buf) {
    avif_parsed_t st;
    if (!parse_avif_container(data, len, &st) || !st.has_primary_loc) {
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    uint64_t primary_off = st.primary_offset;
    if (st.primary_construction_method == 1u) {
        if (!st.has_idat ||
            primary_off > st.idat_length ||
            st.primary_length > st.idat_length - primary_off ||
            st.idat_offset > UINT64_MAX - primary_off) {
            return KOVA_UI_IMG_ERR_DECODE_FAILED;
        }
        primary_off += st.idat_offset;
    } else if (st.primary_construction_method != 0u) {
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    if (st.primary_length == 0 || primary_off > (uint64_t)len ||
        st.primary_length > (uint64_t)len - primary_off) {
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }

    Dav1dPicture pic;
    int32_t rc = decode_av1_obu_single_frame(
        data + (size_t)primary_off, (size_t)st.primary_length, &pic);
    if (rc != KOVA_UI_IMG_OK) {
        return rc;
    }

    int w = pic.p.w;
    int h = pic.p.h;
    int bpc = pic.p.bpc;
    bool valid_layout = (pic.p.layout == DAV1D_PIXEL_LAYOUT_I400 ||
                         pic.p.layout == DAV1D_PIXEL_LAYOUT_I420 ||
                         pic.p.layout == DAV1D_PIXEL_LAYOUT_I422 ||
                         pic.p.layout == DAV1D_PIXEL_LAYOUT_I444);
    bool mono = (pic.p.layout == DAV1D_PIXEL_LAYOUT_I400);
    if (!valid_layout || !pic.data[0] || (!mono && (!pic.data[1] || !pic.data[2]))) {
        dav1d_picture_unref(&pic);
        return KOVA_UI_IMG_ERR_DECODE_FAILED;
    }
    size_t nb = 0;
    uint32_t stride = 0;
    if (w <= 0 || h <= 0 || (bpc != 8 && bpc != 10 && bpc != 12) ||
        !checked_rgba_bytes((uint64_t)w, (uint64_t)h, &nb, &stride)) {
        dav1d_picture_unref(&pic);
        return KOVA_UI_IMG_ERR_DIMENSION_LIMIT;
    }

    uint8_t* out = (uint8_t*)malloc(nb);
    if (!out) {
        dav1d_picture_unref(&pic);
        return KOVA_UI_IMG_ERR_OUT_OF_MEMORY;
    }

    double max_val = (double)((1 << bpc) - 1);
    double half_val = (double)(1 << (bpc - 1));
    bool full_range = (pic.seq_hdr && pic.seq_hdr->color_range != 0);
    int mc = pic.seq_hdr ? (int)pic.seq_hdr->mtrx : (int)DAV1D_MC_BT709;

    /* Default to BT.709 coefficients unless explicitly BT.601 */
    double kr = 0.2126, kb = 0.0722;
    if (mc == DAV1D_MC_BT601 || mc == DAV1D_MC_BT470BG) {
        kr = 0.299; kb = 0.114;
    } else if (mc == DAV1D_MC_BT2020_NCL) {
        kr = 0.2627; kb = 0.0593;
    }
    double kg = 1.0 - kr - kb;

    int ss_x = (pic.p.layout == DAV1D_PIXEL_LAYOUT_I420 || pic.p.layout == DAV1D_PIXEL_LAYOUT_I422) ? 1 : 0;
    int ss_y = (pic.p.layout == DAV1D_PIXEL_LAYOUT_I420) ? 1 : 0;

    for (int y = 0; y < h; ++y) {
        uint8_t* drow = out + (size_t)y * (size_t)stride;
        for (int x = 0; x < w; ++x) {
            double y_raw = (double)read_plane_sample(pic.data[0], pic.stride[0], x, y, bpc);
            double yn = full_range
                ? (y_raw / max_val)
                : ((y_raw - (16.0 * (double)(1 << (bpc - 8)))) / (219.0 * (double)(1 << (bpc - 8))));
            double r, g, b;
            if (mono) {
                r = g = b = yn * 255.0;
            } else {
                int cx = x >> ss_x;
                int cy = y >> ss_y;
                double u_raw = (double)read_plane_sample(pic.data[1], pic.stride[1], cx, cy, bpc);
                double v_raw = (double)read_plane_sample(pic.data[2], pic.stride[1], cx, cy, bpc);
                if (mc == DAV1D_MC_IDENTITY) {
                    /* GBR identity coding */
                    g = (y_raw / max_val) * 255.0;
                    b = (u_raw / max_val) * 255.0;
                    r = (v_raw / max_val) * 255.0;
                } else {
                    double cb = full_range
                        ? ((u_raw - half_val) / max_val)
                        : ((u_raw - half_val) / (224.0 * (double)(1 << (bpc - 8))));
                    double cr = full_range
                        ? ((v_raw - half_val) / max_val)
                        : ((v_raw - half_val) / (224.0 * (double)(1 << (bpc - 8))));
                    r = (yn + 2.0 * (1.0 - kr) * cr) * 255.0;
                    b = (yn + 2.0 * (1.0 - kb) * cb) * 255.0;
                    g = (yn - (2.0 * kr * (1.0 - kr) / kg) * cr - (2.0 * kb * (1.0 - kb) / kg) * cb) * 255.0;
                }
            }
            drow[x * 4 + 0] = clamp_u8(r);
            drow[x * 4 + 1] = clamp_u8(g);
            drow[x * 4 + 2] = clamp_u8(b);
            drow[x * 4 + 3] = 255u;
        }
    }
    dav1d_picture_unref(&pic);

    /* Optional alpha auxiliary item */
    if (st.has_alpha_loc && st.alpha_length > 0) {
        uint64_t alpha_off = st.alpha_offset;
        bool alpha_ok = false;
        if (st.alpha_construction_method == 0u && alpha_off <= (uint64_t)len &&
            st.alpha_length <= (uint64_t)len - alpha_off) {
            alpha_ok = true;
        } else if (st.alpha_construction_method == 1u && st.has_idat &&
                   alpha_off <= st.idat_length &&
                   st.alpha_length <= st.idat_length - alpha_off &&
                   st.idat_offset <= UINT64_MAX - alpha_off) {
            alpha_off += st.idat_offset;
            alpha_ok = (alpha_off <= (uint64_t)len && st.alpha_length <= (uint64_t)len - alpha_off);
        }
        if (alpha_ok) {
            Dav1dPicture apic;
            if (decode_av1_obu_single_frame(data + (size_t)alpha_off, (size_t)st.alpha_length, &apic) == KOVA_UI_IMG_OK) {
                if (apic.data[0] && apic.p.w == w && apic.p.h == h &&
                    (apic.p.bpc == 8 || apic.p.bpc == 10 || apic.p.bpc == 12)) {
                    double amax = (double)((1 << apic.p.bpc) - 1);
                    for (int y = 0; y < h; ++y) {
                        uint8_t* drow = out + (size_t)y * (size_t)stride;
                        for (int x = 0; x < w; ++x) {
                            uint16_t a = read_plane_sample(apic.data[0], apic.stride[0], x, y, apic.p.bpc);
                            drow[x * 4 + 3] = clamp_u8(((double)a / amax) * 255.0);
                        }
                    }
                }
                dav1d_picture_unref(&apic);
            }
        }
    }

    out_buf->data = out;
    out_buf->len = nb;
    out_buf->width = (uint32_t)w;
    out_buf->height = (uint32_t)h;
    out_buf->stride = stride;
    out_buf->pixel_format = KOVA_UI_PIX_RGBA8;
    return KOVA_UI_IMG_OK;
}
#else
static int32_t decode_avif(const uint8_t* data, size_t len, kova_ui_image_buffer_t* out_buf) {
    (void)data; (void)len; (void)out_buf;
    return KOVA_UI_IMG_ERR_UNAVAILABLE;
}
#endif

/* -------------------------------------------------------------------------
 * Public C99 ABI implementation
 * ------------------------------------------------------------------------- */

int32_t kova_ui_image_probe(
    const uint8_t* data,
    size_t len,
    kova_ui_image_info_t* out_info
) {
    if (!out_info) return KOVA_UI_IMG_ERR_INVALID_DATA;
    memset(out_info, 0, sizeof(*out_info));
    if (!data || len < 4u) return KOVA_UI_IMG_ERR_INVALID_DATA;

    if (is_png(data, len))  return probe_png(data, len, out_info);
    if (is_jpeg(data, len)) return probe_jpeg(data, len, out_info);
    if (is_webp(data, len)) return probe_webp(data, len, out_info);
    if (is_avif(data, len)) return probe_avif(data, len, out_info);
    return probe_svg(data, len, out_info);
}

int32_t kova_ui_image_decode(
    const uint8_t* data,
    size_t len,
    kova_ui_image_buffer_t* out_buf
) {
    if (!out_buf) return KOVA_UI_IMG_ERR_INVALID_DATA;
    memset(out_buf, 0, sizeof(*out_buf));
    if (!data || len < 4u) return KOVA_UI_IMG_ERR_INVALID_DATA;

    if (is_png(data, len))  return decode_png(data, len, out_buf);
    if (is_jpeg(data, len)) return decode_jpeg(data, len, out_buf);
    if (is_webp(data, len)) return decode_webp(data, len, out_buf);
    if (is_avif(data, len)) return decode_avif(data, len, out_buf);
    return KOVA_UI_IMG_ERR_UNSUPPORTED_FORMAT;
}

int32_t kova_ui_image_encode_png(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t** out_data,
    size_t* out_len
) {
    if (!out_data || !out_len) return KOVA_UI_IMG_ERR_INVALID_DATA;
    *out_data = NULL;
    *out_len = 0;
    return encode_png_impl(pixels, pixels_len, width, height, stride, pixel_format, out_data, out_len);
}

int32_t kova_ui_image_encode_jpeg(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t quality,
    uint8_t** out_data,
    size_t* out_len
) {
    if (!out_data || !out_len) return KOVA_UI_IMG_ERR_INVALID_DATA;
    *out_data = NULL;
    *out_len = 0;
    return encode_jpeg_impl(pixels, pixels_len, width, height, stride, pixel_format, quality, out_data, out_len);
}

void kova_ui_image_free(uint8_t* ptr) {
    free(ptr);
}
