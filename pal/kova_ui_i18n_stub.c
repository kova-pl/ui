/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* C99 fallback stub for `pal/kova_ui_i18n_abi.h` when native i18n is disabled. */

#include "pal/kova_ui_i18n_abi.h"

int32_t kova_ui_i18n_locale_canonicalize(
    const uint8_t* tag,
    size_t tag_len,
    uint8_t* out_buf,
    size_t out_cap,
    size_t* out_len) {
    (void)tag;
    (void)tag_len;
    (void)out_buf;
    (void)out_cap;
    (void)out_len;
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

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
    size_t* out_region_len) {
    (void)tag;
    (void)tag_len;
    (void)out_lang;
    (void)lang_cap;
    (void)out_lang_len;
    (void)out_script;
    (void)script_cap;
    (void)out_script_len;
    (void)out_region;
    (void)region_cap;
    (void)out_region_len;
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

int32_t kova_ui_i18n_segmenter_new(
    uint32_t break_kind,
    const uint8_t* locale_tag,
    size_t locale_len,
    kova_ui_i18n_segmenter_t** out_seg) {
    (void)break_kind;
    (void)locale_tag;
    (void)locale_len;
    if (out_seg != NULL) {
        *out_seg = NULL;
    }
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

int32_t kova_ui_i18n_segmenter_breaks(
    const kova_ui_i18n_segmenter_t* seg,
    const uint8_t* text,
    size_t text_len,
    uint32_t* out_offsets,
    size_t out_cap,
    size_t* out_count) {
    (void)seg;
    (void)text;
    (void)text_len;
    (void)out_offsets;
    (void)out_cap;
    (void)out_count;
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

void kova_ui_i18n_segmenter_free(kova_ui_i18n_segmenter_t* seg) {
    (void)seg;
}

int32_t kova_ui_i18n_collator_new(
    const uint8_t* locale_tag,
    size_t locale_len,
    kova_ui_i18n_collator_t** out_col) {
    (void)locale_tag;
    (void)locale_len;
    if (out_col != NULL) {
        *out_col = NULL;
    }
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

int32_t kova_ui_i18n_collator_compare(
    const kova_ui_i18n_collator_t* col,
    const uint8_t* a,
    size_t a_len,
    const uint8_t* b,
    size_t b_len,
    int32_t* out_order) {
    (void)col;
    (void)a;
    (void)a_len;
    (void)b;
    (void)b_len;
    (void)out_order;
    return KOVA_UI_I18N_ERR_UNAVAILABLE;
}

void kova_ui_i18n_collator_free(kova_ui_i18n_collator_t* col) {
    (void)col;
}
