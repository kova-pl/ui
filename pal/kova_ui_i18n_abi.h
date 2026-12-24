/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Private C99 ABI seam for backend-agnostic internationalization (`x.ui.i18n`).
 * Covers BCP-47 locale canonicalization, Unicode text segmentation, and
 * locale-aware collation without exposing underlying implementation details. */

#ifndef KOVA_UI_I18N_ABI_H
#define KOVA_UI_I18N_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes (int32_t) */
#define KOVA_UI_I18N_OK                    0
#define KOVA_UI_I18N_ERR_INVALID_LOCALE   -1
#define KOVA_UI_I18N_ERR_INVALID_ARGUMENT -2
#define KOVA_UI_I18N_ERR_INVALID_UTF8     -3
#define KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL -4
#define KOVA_UI_I18N_ERR_OUT_OF_MEMORY    -5
#define KOVA_UI_I18N_ERR_UNAVAILABLE      -6
#define KOVA_UI_I18N_ERR_PANIC            -7

/* Break kinds (uint32_t) */
#define KOVA_UI_I18N_BREAK_GRAPHEME 0u
#define KOVA_UI_I18N_BREAK_WORD     1u
#define KOVA_UI_I18N_BREAK_LINE     2u
#define KOVA_UI_I18N_BREAK_SENTENCE 3u

/* Sort orders (int32_t) */
#define KOVA_UI_I18N_ORDER_LESS    -1
#define KOVA_UI_I18N_ORDER_EQUAL    0
#define KOVA_UI_I18N_ORDER_GREATER  1

/* Opaque handles */
typedef struct kova_ui_i18n_segmenter kova_ui_i18n_segmenter_t;
typedef struct kova_ui_i18n_collator kova_ui_i18n_collator_t;

/* Canonicalizes a BCP-47 locale tag into UTF-8 bytes using a two-call buffer pattern.
 * Always writes the required byte length into *out_len when the tag is valid. */
int32_t kova_ui_i18n_locale_canonicalize(
    const uint8_t* tag,
    size_t tag_len,
    uint8_t* out_buf,
    size_t out_cap,
    size_t* out_len);

/* Parses and canonicalizes a BCP-47 locale tag, extracting its language, script,
 * and region subtags into optional caller-provided output buffers.
 * Always writes required lengths to all non-NULL out_*_len pointers on valid input. */
int32_t kova_ui_i18n_locale_parts(
    const uint8_t* tag,
    size_t tag_len,
    uint8_t* out_lang,
    size_t lang_cap,
    size_t* out_lang_len,
    uint8_t* out_script,
    size_t script_cap,
    size_t* out_script_len,
    uint8_t* out_region,
    size_t region_cap,
    size_t* out_region_len);

/* Creates a text segmenter for the specified break kind and optional BCP-47 locale tag.
 * Caller owns *out_seg and must release it with kova_ui_i18n_segmenter_free(). */
int32_t kova_ui_i18n_segmenter_new(
    uint32_t break_kind,
    const uint8_t* locale_tag,
    size_t locale_len,
    kova_ui_i18n_segmenter_t** out_seg);

/* Computes UTF-8 byte boundary offsets for text using a two-call buffer pattern.
 * For empty text (text_len == 0), writes 0 to *out_count and returns KOVA_UI_I18N_OK. */
int32_t kova_ui_i18n_segmenter_breaks(
    const kova_ui_i18n_segmenter_t* seg,
    const uint8_t* text,
    size_t text_len,
    uint32_t* out_offsets,
    size_t out_cap,
    size_t* out_count);

/* Releases a segmenter handle created by kova_ui_i18n_segmenter_new(). NULL is a no-op. */
void kova_ui_i18n_segmenter_free(kova_ui_i18n_segmenter_t* seg);

/* Creates a locale-aware string collator (empty locale_tag selects the root locale).
 * Caller owns *out_col and must release it with kova_ui_i18n_collator_free(). */
int32_t kova_ui_i18n_collator_new(
    const uint8_t* locale_tag,
    size_t locale_len,
    kova_ui_i18n_collator_t** out_col);

/* Compares two UTF-8 strings according to the collator's locale rules.
 * Writes KOVA_UI_I18N_ORDER_LESS, _EQUAL, or _GREATER into *out_order. */
int32_t kova_ui_i18n_collator_compare(
    const kova_ui_i18n_collator_t* col,
    const uint8_t* a,
    size_t a_len,
    const uint8_t* b,
    size_t b_len,
    int32_t* out_order);

/* Releases a collator handle created by kova_ui_i18n_collator_new(). NULL is a no-op. */
void kova_ui_i18n_collator_free(kova_ui_i18n_collator_t* col);

#ifdef __cplusplus
}
#endif

#endif /* KOVA_UI_I18N_ABI_H */
