/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Private C99 ABI seam for backend-agnostic SVG rasterization.
 * Public callers MUST NOT depend on any underlying SVG library or vendor names. */

#ifndef KOVA_UI_SVG_ABI_H
#define KOVA_UI_SVG_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_UI_SVG_OK                      0
#define KOVA_UI_SVG_ERR_INVALID_DATA       -1
#define KOVA_UI_SVG_ERR_INVALID_DIMENSIONS -2
#define KOVA_UI_SVG_ERR_RENDER_FAILED      -3
#define KOVA_UI_SVG_ERR_OUT_OF_MEMORY      -4
#define KOVA_UI_SVG_ERR_UNAVAILABLE        -5
#define KOVA_UI_SVG_ERR_PANIC              -6

#define KOVA_UI_SVG_MAX_INPUT_BYTES (32u * 1024u * 1024u)
#define KOVA_UI_SVG_MAX_DIM         16384u
#define KOVA_UI_SVG_MAX_PIXELS      (64ull * 1024ull * 1024ull)

typedef struct kova_ui_svg_doc kova_ui_svg_doc_t;

/* Parses UTF-8 SVG (or compressed SVGZ) bytes into an opaque document handle.
 * Caller owns *out_doc and must release it with kova_ui_svg_free(). */
int32_t kova_ui_svg_parse(
    const uint8_t* data,
    size_t len,
    kova_ui_svg_doc_t** out_doc);

/* Queries the intrinsic viewport dimensions of a parsed SVG document. */
int32_t kova_ui_svg_get_size(
    const kova_ui_svg_doc_t* doc,
    float* out_width,
    float* out_height);

/* Rasterizes a parsed SVG document into tightly packed straight (unpremultiplied)
 * RGBA8 pixels of dimensions width x height (length = width * height * 4).
 * Caller owns *out_pixels and must release it with kova_ui_svg_free_pixels(). */
int32_t kova_ui_svg_render_rgba(
    const kova_ui_svg_doc_t* doc,
    uint32_t width,
    uint32_t height,
    uint8_t** out_pixels,
    size_t* out_len);

/* Releases a parsed SVG document handle returned by kova_ui_svg_parse().
 * Passing NULL is a safe no-op. */
void kova_ui_svg_free(kova_ui_svg_doc_t* doc);

/* Releases a pixel buffer returned by kova_ui_svg_render_rgba().
 * Passing NULL or len == 0 is a safe no-op. */
void kova_ui_svg_free_pixels(uint8_t* pixels, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* KOVA_UI_SVG_ABI_H */
