#include "kova/ffi/kova_app_infra_abi.h"
#include <stdlib.h>
#include <string.h>
#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/ustring.h>

bool kova_unicode_analyze_utf8(const char* utf8_text, size_t utf8_len, kova_unicode_analysis_c_t* out) {
    if (!out || (!utf8_text && utf8_len > 0)) return false;
    memset(out, 0, sizeof(*out));
    if (utf8_len == 0) return true;
    UErrorCode st = U_ZERO_ERROR; int32_t n16 = 0;
    u_strFromUTF8(NULL, 0, &n16, utf8_text, (int32_t)utf8_len, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return false;
    st = U_ZERO_ERROR; UChar stack_u16[256];
    UChar* u16 = (n16 + 1 <= 256) ? stack_u16 : (UChar*)calloc((size_t)n16 + 1u, sizeof(UChar));
    if (!u16) return false;
    u_strFromUTF8(u16, n16 + 1, NULL, utf8_text, (int32_t)utf8_len, &st);
    if (U_SUCCESS(st)) {
        UBreakIterator* cb = ubrk_open(UBRK_CHARACTER, "en_US", u16, n16, &st);
        if (U_SUCCESS(st) && cb) { ubrk_first(cb); while (ubrk_next(cb) != UBRK_DONE) out->grapheme_clusters_uax29++; ubrk_close(cb); }
        st = U_ZERO_ERROR; UBreakIterator* lb = ubrk_open(UBRK_LINE, "zh_CN", u16, n16, &st);
        if (U_SUCCESS(st) && lb) { ubrk_first(lb); while (ubrk_next(lb) != UBRK_DONE) out->line_break_ops_uax14++; ubrk_close(lb); }
        st = U_ZERO_ERROR; UBiDi* bd = ubidi_open();
        if (bd) {
            ubidi_setPara(bd, u16, n16, UBIDI_DEFAULT_LTR, NULL, &st);
            int32_t runs = U_SUCCESS(st) ? ubidi_countRuns(bd, &st) : 0;
            if (U_SUCCESS(st) && runs > 0) {
                out->bidi_visual_runs_uax9 = (uint32_t)runs;
                for (int32_t r = 0; r < runs; ++r) { int32_t ls = 0, rl = 0; if (ubidi_getVisualRun(bd, r, &ls, &rl) == UBIDI_RTL) out->has_rtl_runs = true; }
            }
            ubidi_close(bd);
        }
    }
    if (u16 != stack_u16) free(u16);
    return U_SUCCESS(st);
}
