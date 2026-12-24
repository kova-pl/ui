/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Private C99 ABI seam for backend-agnostic image codecs (`x.ui.image`).
 * Public Kova callers MUST NOT expose or depend on underlying codec library names. */

#ifndef KOVA_UI_IMAGE_ABI_H
#define KOVA_UI_IMAGE_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_UI_IMG_OK                         0
#define KOVA_UI_IMG_ERR_INVALID_DATA          -1
#define KOVA_UI_IMG_ERR_UNSUPPORTED_FORMAT    -2
#define KOVA_UI_IMG_ERR_UNSUPPORTED_PIXFMT    -3
#define KOVA_UI_IMG_ERR_DIMENSION_LIMIT       -4
#define KOVA_UI_IMG_ERR_DECODE_FAILED         -5
#define KOVA_UI_IMG_ERR_ENCODE_FAILED         -6
#define KOVA_UI_IMG_ERR_OUT_OF_MEMORY         -7
#define KOVA_UI_IMG_ERR_UNAVAILABLE           -8

#define KOVA_UI_IMG_FMT_PNG   1u
#define KOVA_UI_IMG_FMT_JPEG  2u
#define KOVA_UI_IMG_FMT_WEBP  3u
#define KOVA_UI_IMG_FMT_AVIF  4u
#define KOVA_UI_IMG_FMT_SVG   5u

#define KOVA_UI_PIX_RGBA8     1u
#define KOVA_UI_PIX_RGB8      2u
#define KOVA_UI_PIX_BGRA8     3u

#define KOVA_UI_IMG_MAX_DIM    16384u
#define KOVA_UI_IMG_MAX_PIXELS (64ull * 1024ull * 1024ull)

typedef struct kova_ui_image_info_t {
    uint32_t width;
    uint32_t height;
    uint32_t format;    /* KOVA_UI_IMG_FMT_* */
    uint8_t  has_alpha; /* 0 or 1 */
    uint8_t  _pad[3];
} kova_ui_image_info_t;

typedef struct kova_ui_image_buffer_t {
    uint8_t* data;
    size_t   len;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pixel_format; /* KOVA_UI_PIX_* */
} kova_ui_image_buffer_t;

/* Probes encoded image bytes without full raster decoding. */
int32_t kova_ui_image_probe(
    const uint8_t* data,
    size_t len,
    kova_ui_image_info_t* out_info);

/* Decodes PNG, JPEG, WebP, or AVIF into tightly packed straight RGBA8 pixels.
 * Caller owns out_buf->data and must release it with kova_ui_image_free(). */
int32_t kova_ui_image_decode(
    const uint8_t* data,
    size_t len,
    kova_ui_image_buffer_t* out_buf);

/* Encodes RGBA8/RGB8/BGRA8 pixels into PNG bytes.
 * Caller owns *out_data and must release it with kova_ui_image_free(). */
int32_t kova_ui_image_encode_png(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t** out_data,
    size_t* out_len);

/* Encodes RGBA8/RGB8/BGRA8 pixels into JPEG bytes (quality clamped to 1..100).
 * Caller owns *out_data and must release it with kova_ui_image_free(). */
int32_t kova_ui_image_encode_jpeg(
    const uint8_t* pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    uint32_t pixel_format,
    uint8_t quality,
    uint8_t** out_data,
    size_t* out_len);

/* Releases any byte buffer allocated by kova_ui_image_* functions. */
void kova_ui_image_free(uint8_t* ptr);

#ifdef __cplusplus
}
#endif

#endif /* KOVA_UI_IMAGE_ABI_H */
