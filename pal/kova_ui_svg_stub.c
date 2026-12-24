/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* C99 fallback stub for the SVG rasterization ABI when native SVG support is disabled. */

#include "kova_ui_svg_abi.h"

int32_t kova_ui_svg_parse(
    const uint8_t* data,
    size_t len,
    kova_ui_svg_doc_t** out_doc) {
    (void)data;
    (void)len;
    if (out_doc != NULL) {
        *out_doc = NULL;
    }
    return KOVA_UI_SVG_ERR_UNAVAILABLE;
}

int32_t kova_ui_svg_get_size(
    const kova_ui_svg_doc_t* doc,
    float* out_width,
    float* out_height) {
    (void)doc;
    if (out_width != NULL) {
        *out_width = 0.0f;
    }
    if (out_height != NULL) {
        *out_height = 0.0f;
    }
    return KOVA_UI_SVG_ERR_UNAVAILABLE;
}

int32_t kova_ui_svg_render_rgba(
    const kova_ui_svg_doc_t* doc,
    uint32_t width,
    uint32_t height,
    uint8_t** out_pixels,
    size_t* out_len) {
    (void)doc;
    (void)width;
    (void)height;
    if (out_pixels != NULL) {
        *out_pixels = NULL;
    }
    if (out_len != NULL) {
        *out_len = 0;
    }
    return KOVA_UI_SVG_ERR_UNAVAILABLE;
}

void kova_ui_svg_free(kova_ui_svg_doc_t* doc) {
    (void)doc;
}

void kova_ui_svg_free_pixels(uint8_t* pixels, size_t len) {
    (void)pixels;
    (void)len;
}
