// SPDX-License-Identifier: Apache-2.0 OR MIT

use std::cmp::Ordering;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;

use icu_collator::options::CollatorOptions;
use icu_collator::{Collator, CollatorBorrowed, CollatorPreferences};
use icu_locale::{Locale, LocaleCanonicalizer};
use icu_segmenter::options::{LineBreakOptions, SentenceBreakOptions, WordBreakOptions};
use icu_segmenter::{
    GraphemeClusterSegmenter, GraphemeClusterSegmenterBorrowed, LineSegmenter,
    LineSegmenterBorrowed, SentenceSegmenter, SentenceSegmenterBorrowed, WordSegmenter,
    WordSegmenterBorrowed,
};

pub const KOVA_UI_I18N_OK: i32 = 0;
pub const KOVA_UI_I18N_ERR_INVALID_LOCALE: i32 = -1;
pub const KOVA_UI_I18N_ERR_INVALID_ARGUMENT: i32 = -2;
pub const KOVA_UI_I18N_ERR_INVALID_UTF8: i32 = -3;
pub const KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL: i32 = -4;
pub const KOVA_UI_I18N_ERR_OUT_OF_MEMORY: i32 = -5;
pub const KOVA_UI_I18N_ERR_UNAVAILABLE: i32 = -6;
pub const KOVA_UI_I18N_ERR_PANIC: i32 = -7;

pub const KOVA_UI_I18N_BREAK_GRAPHEME: u32 = 0;
pub const KOVA_UI_I18N_BREAK_WORD: u32 = 1;
pub const KOVA_UI_I18N_BREAK_LINE: u32 = 2;
pub const KOVA_UI_I18N_BREAK_SENTENCE: u32 = 3;

pub const KOVA_UI_I18N_ORDER_LESS: i32 = -1;
pub const KOVA_UI_I18N_ORDER_EQUAL: i32 = 0;
pub const KOVA_UI_I18N_ORDER_GREATER: i32 = 1;

enum SegmenterInner {
    Grapheme(GraphemeClusterSegmenterBorrowed<'static>),
    WordBorrowed(WordSegmenterBorrowed<'static>),
    WordOwned(WordSegmenter),
    Line(LineSegmenterBorrowed<'static>),
    SentenceBorrowed(SentenceSegmenterBorrowed<'static>),
    SentenceOwned(SentenceSegmenter),
}

#[allow(non_camel_case_types)]
pub struct kova_ui_i18n_segmenter {
    inner: SegmenterInner,
}

#[allow(non_camel_case_types)]
pub struct kova_ui_i18n_collator {
    inner: CollatorBorrowed<'static>,
}

unsafe fn read_utf8<'a>(ptr: *const u8, len: usize) -> Result<&'a str, i32> {
    if len == 0 {
        return Ok("");
    }
    if ptr.is_null() || len > isize::MAX as usize {
        return Err(KOVA_UI_I18N_ERR_INVALID_ARGUMENT);
    }
    let bytes = slice::from_raw_parts(ptr, len);
    std::str::from_utf8(bytes).map_err(|_| KOVA_UI_I18N_ERR_INVALID_UTF8)
}

fn parse_and_canonicalize_locale(tag: &str) -> Result<Locale, i32> {
    if tag.is_empty() {
        return Err(KOVA_UI_I18N_ERR_INVALID_LOCALE);
    }
    // ICU4X 2.x dropped direct `_` separator parsing; normalize legacy POSIX/UTS-35
    // underscores to BCP-47 hyphens before parsing.
    let mut loc = if tag.contains('_') {
        let normalized = tag.replace('_', "-");
        Locale::try_from_str(&normalized)
    } else {
        Locale::try_from_str(tag)
    }
    .map_err(|_| KOVA_UI_I18N_ERR_INVALID_LOCALE)?;
    let canonicalizer = LocaleCanonicalizer::new_extended();
    let _ = canonicalizer.canonicalize(&mut loc);
    Ok(loc)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_locale_canonicalize(
    tag: *const u8,
    tag_len: usize,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if out_len.is_null() {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        let tag_str = match read_utf8(tag, tag_len) {
            Ok(s) => s,
            Err(code) => return code,
        };
        let loc = match parse_and_canonicalize_locale(tag_str) {
            Ok(l) => l,
            Err(code) => return code,
        };

        let canonical = loc.to_string();
        let bytes = canonical.as_bytes();
        *out_len = bytes.len();

        if out_buf.is_null() || out_cap < bytes.len() {
            return KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL;
        }
        if !bytes.is_empty() {
            ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf, bytes.len());
        }
        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_locale_parts(
    tag: *const u8,
    tag_len: usize,
    out_lang: *mut u8,
    lang_cap: usize,
    out_lang_len: *mut usize,
    out_script: *mut u8,
    script_cap: usize,
    out_script_len: *mut usize,
    out_region: *mut u8,
    region_cap: usize,
    out_region_len: *mut usize,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        let tag_str = match read_utf8(tag, tag_len) {
            Ok(s) => s,
            Err(code) => return code,
        };
        let loc = match parse_and_canonicalize_locale(tag_str) {
            Ok(l) => l,
            Err(code) => return code,
        };

        let lang = loc.id.language.as_str().as_bytes();
        let script = loc
            .id
            .script
            .as_ref()
            .map(|s| s.as_str())
            .unwrap_or("")
            .as_bytes();
        let region = loc
            .id
            .region
            .as_ref()
            .map(|r| r.as_str())
            .unwrap_or("")
            .as_bytes();

        if !out_lang_len.is_null() {
            *out_lang_len = lang.len();
        }
        if !out_script_len.is_null() {
            *out_script_len = script.len();
        }
        if !out_region_len.is_null() {
            *out_region_len = region.len();
        }

        let parts = [
            (lang, out_lang, lang_cap, out_lang_len),
            (script, out_script, script_cap, out_script_len),
            (region, out_region, region_cap, out_region_len),
        ];

        for (bytes, buf, cap, len_ptr) in parts {
            let requested = !buf.is_null() || !len_ptr.is_null();
            if requested && !bytes.is_empty() && (buf.is_null() || cap < bytes.len()) {
                return KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL;
            }
        }

        for (bytes, buf, _cap, _len_ptr) in parts {
            if !bytes.is_empty() && !buf.is_null() {
                ptr::copy_nonoverlapping(bytes.as_ptr(), buf, bytes.len());
            }
        }

        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_segmenter_new(
    break_kind: u32,
    locale_tag: *const u8,
    locale_len: usize,
    out_seg: *mut *mut kova_ui_i18n_segmenter,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if out_seg.is_null() {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        *out_seg = ptr::null_mut();

        let locale = if locale_len > 0 {
            let tag_str = match read_utf8(locale_tag, locale_len) {
                Ok(s) => s,
                Err(code) => return code,
            };
            match parse_and_canonicalize_locale(tag_str) {
                Ok(loc) => Some(loc),
                Err(code) => return code,
            }
        } else {
            None
        };

        let inner = match break_kind {
            KOVA_UI_I18N_BREAK_GRAPHEME => {
                SegmenterInner::Grapheme(GraphemeClusterSegmenter::new())
            }
            KOVA_UI_I18N_BREAK_WORD => {
                if let Some(ref loc) = locale {
                    let mut opts = WordBreakOptions::default();
                    opts.content_locale = Some(&loc.id);
                    match WordSegmenter::try_new_auto(opts) {
                        Ok(seg) => SegmenterInner::WordOwned(seg),
                        Err(_) => return KOVA_UI_I18N_ERR_UNAVAILABLE,
                    }
                } else {
                    SegmenterInner::WordBorrowed(WordSegmenter::new_auto(Default::default()))
                }
            }
            KOVA_UI_I18N_BREAK_LINE => {
                let mut opts = LineBreakOptions::default();
                opts.content_locale = locale.as_ref().map(|loc| &loc.id);
                SegmenterInner::Line(LineSegmenter::new_auto(opts))
            }
            KOVA_UI_I18N_BREAK_SENTENCE => {
                if let Some(ref loc) = locale {
                    let mut opts = SentenceBreakOptions::default();
                    opts.content_locale = Some(&loc.id);
                    match SentenceSegmenter::try_new(opts) {
                        Ok(seg) => SegmenterInner::SentenceOwned(seg),
                        Err(_) => return KOVA_UI_I18N_ERR_UNAVAILABLE,
                    }
                } else {
                    SegmenterInner::SentenceBorrowed(SentenceSegmenter::new(Default::default()))
                }
            }
            _ => return KOVA_UI_I18N_ERR_INVALID_ARGUMENT,
        };

        let handle = Box::new(kova_ui_i18n_segmenter { inner });
        *out_seg = Box::into_raw(handle);
        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_segmenter_breaks(
    seg: *const kova_ui_i18n_segmenter,
    text: *const u8,
    text_len: usize,
    out_offsets: *mut u32,
    out_cap: usize,
    out_count: *mut usize,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if seg.is_null() || out_count.is_null() {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        if text_len == 0 {
            *out_count = 0;
            return KOVA_UI_I18N_OK;
        }
        if text_len > u32::MAX as usize {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        let text_str = match read_utf8(text, text_len) {
            Ok(s) => s,
            Err(code) => return code,
        };

        let seg_ref = &*seg;
        let offsets: Vec<u32> = match &seg_ref.inner {
            SegmenterInner::Grapheme(s) => s.segment_str(text_str).map(|o| o as u32).collect(),
            SegmenterInner::WordBorrowed(s) => s.segment_str(text_str).map(|o| o as u32).collect(),
            SegmenterInner::WordOwned(s) => s
                .as_borrowed()
                .segment_str(text_str)
                .map(|o| o as u32)
                .collect(),
            SegmenterInner::Line(s) => s.segment_str(text_str).map(|o| o as u32).collect(),
            SegmenterInner::SentenceBorrowed(s) => {
                s.segment_str(text_str).map(|o| o as u32).collect()
            }
            SegmenterInner::SentenceOwned(s) => s
                .as_borrowed()
                .segment_str(text_str)
                .map(|o| o as u32)
                .collect(),
        };

        *out_count = offsets.len();
        if out_offsets.is_null() || out_cap < offsets.len() {
            return KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL;
        }
        if !offsets.is_empty() {
            ptr::copy_nonoverlapping(offsets.as_ptr(), out_offsets, offsets.len());
        }
        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_segmenter_free(seg: *mut kova_ui_i18n_segmenter) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !seg.is_null() {
            drop(Box::from_raw(seg));
        }
    }));
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_collator_new(
    locale_tag: *const u8,
    locale_len: usize,
    out_col: *mut *mut kova_ui_i18n_collator,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if out_col.is_null() {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        *out_col = ptr::null_mut();

        let prefs: CollatorPreferences = if locale_len > 0 {
            let tag_str = match read_utf8(locale_tag, locale_len) {
                Ok(s) => s,
                Err(code) => return code,
            };
            match parse_and_canonicalize_locale(tag_str) {
                Ok(loc) => loc.into(),
                Err(code) => return code,
            }
        } else {
            CollatorPreferences::default()
        };

        let inner = match Collator::try_new(prefs, CollatorOptions::default()) {
            Ok(col) => col,
            Err(_) => return KOVA_UI_I18N_ERR_UNAVAILABLE,
        };

        let handle = Box::new(kova_ui_i18n_collator { inner });
        *out_col = Box::into_raw(handle);
        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_collator_compare(
    col: *const kova_ui_i18n_collator,
    a: *const u8,
    a_len: usize,
    b: *const u8,
    b_len: usize,
    out_order: *mut i32,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if col.is_null() || out_order.is_null() {
            return KOVA_UI_I18N_ERR_INVALID_ARGUMENT;
        }
        let a_str = match read_utf8(a, a_len) {
            Ok(s) => s,
            Err(code) => return code,
        };
        let b_str = match read_utf8(b, b_len) {
            Ok(s) => s,
            Err(code) => return code,
        };

        let ord = (&*col).inner.compare(a_str, b_str);
        *out_order = match ord {
            Ordering::Less => KOVA_UI_I18N_ORDER_LESS,
            Ordering::Equal => KOVA_UI_I18N_ORDER_EQUAL,
            Ordering::Greater => KOVA_UI_I18N_ORDER_GREATER,
        };
        KOVA_UI_I18N_OK
    }))
    .unwrap_or(KOVA_UI_I18N_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_i18n_collator_free(col: *mut kova_ui_i18n_collator) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !col.is_null() {
            drop(Box::from_raw(col));
        }
    }));
}

#[cfg(test)]
mod tests {
    use super::*;

    fn canonicalize_helper(tag: &str) -> Result<String, i32> {
        let mut needed: usize = 0;
        let rc = unsafe {
            kova_ui_i18n_locale_canonicalize(
                tag.as_ptr(),
                tag.len(),
                ptr::null_mut(),
                0,
                &mut needed,
            )
        };
        if rc != KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL {
            return Err(rc);
        }
        let mut buf = vec![0u8; needed];
        let mut written: usize = 0;
        let rc2 = unsafe {
            kova_ui_i18n_locale_canonicalize(
                tag.as_ptr(),
                tag.len(),
                buf.as_mut_ptr(),
                buf.len(),
                &mut written,
            )
        };
        if rc2 != KOVA_UI_I18N_OK {
            return Err(rc2);
        }
        assert_eq!(written, needed);
        Ok(String::from_utf8(buf).expect("valid utf8"))
    }

    fn segment_helper(break_kind: u32, locale: Option<&str>, text: &str) -> Vec<u32> {
        let mut seg: *mut kova_ui_i18n_segmenter = ptr::null_mut();
        let (loc_ptr, loc_len) = match locale {
            Some(l) => (l.as_ptr(), l.len()),
            None => (ptr::null(), 0),
        };
        let rc = unsafe { kova_ui_i18n_segmenter_new(break_kind, loc_ptr, loc_len, &mut seg) };
        assert_eq!(rc, KOVA_UI_I18N_OK);
        assert!(!seg.is_null());

        let mut count: usize = 0;
        let rc_size = unsafe {
            kova_ui_i18n_segmenter_breaks(
                seg,
                text.as_ptr(),
                text.len(),
                ptr::null_mut(),
                0,
                &mut count,
            )
        };
        if text.is_empty() {
            assert_eq!(rc_size, KOVA_UI_I18N_OK);
            assert_eq!(count, 0);
            unsafe { kova_ui_i18n_segmenter_free(seg) };
            return Vec::new();
        }
        assert_eq!(rc_size, KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL);

        let mut offsets = vec![0u32; count];
        let mut count2: usize = 0;
        let rc_fill = unsafe {
            kova_ui_i18n_segmenter_breaks(
                seg,
                text.as_ptr(),
                text.len(),
                offsets.as_mut_ptr(),
                offsets.len(),
                &mut count2,
            )
        };
        assert_eq!(rc_fill, KOVA_UI_I18N_OK);
        assert_eq!(count2, count);

        unsafe { kova_ui_i18n_segmenter_free(seg) };
        offsets
    }

    fn collate_helper(locale: Option<&str>, a: &str, b: &str) -> i32 {
        let mut col: *mut kova_ui_i18n_collator = ptr::null_mut();
        let (loc_ptr, loc_len) = match locale {
            Some(l) => (l.as_ptr(), l.len()),
            None => (ptr::null(), 0),
        };
        let rc = unsafe { kova_ui_i18n_collator_new(loc_ptr, loc_len, &mut col) };
        assert_eq!(rc, KOVA_UI_I18N_OK);
        assert!(!col.is_null());

        let mut order: i32 = 99;
        let rc_cmp = unsafe {
            kova_ui_i18n_collator_compare(col, a.as_ptr(), a.len(), b.as_ptr(), b.len(), &mut order)
        };
        assert_eq!(rc_cmp, KOVA_UI_I18N_OK);

        unsafe { kova_ui_i18n_collator_free(col) };
        order
    }

    #[test]
    fn test_locale_canonicalize() {
        assert_eq!(canonicalize_helper("en_us").unwrap(), "en-US");
        assert_eq!(canonicalize_helper("zh_hans_cn").unwrap(), "zh-Hans-CN");
        assert_eq!(
            canonicalize_helper("!!!"),
            Err(KOVA_UI_I18N_ERR_INVALID_LOCALE)
        );
        assert_eq!(
            canonicalize_helper(""),
            Err(KOVA_UI_I18N_ERR_INVALID_LOCALE)
        );
    }

    #[test]
    fn test_locale_parts() {
        let tag = "zh_hans_cn";
        let mut lang_len = 0usize;
        let mut script_len = 0usize;
        let mut region_len = 0usize;
        let rc = unsafe {
            kova_ui_i18n_locale_parts(
                tag.as_ptr(),
                tag.len(),
                ptr::null_mut(),
                0,
                &mut lang_len,
                ptr::null_mut(),
                0,
                &mut script_len,
                ptr::null_mut(),
                0,
                &mut region_len,
            )
        };
        assert_eq!(rc, KOVA_UI_I18N_ERR_BUFFER_TOO_SMALL);
        assert_eq!((lang_len, script_len, region_len), (2, 4, 2));

        let mut lang = vec![0u8; lang_len];
        let mut script = vec![0u8; script_len];
        let mut region = vec![0u8; region_len];
        let rc2 = unsafe {
            kova_ui_i18n_locale_parts(
                tag.as_ptr(),
                tag.len(),
                lang.as_mut_ptr(),
                lang.len(),
                &mut lang_len,
                script.as_mut_ptr(),
                script.len(),
                &mut script_len,
                region.as_mut_ptr(),
                region.len(),
                &mut region_len,
            )
        };
        assert_eq!(rc2, KOVA_UI_I18N_OK);
        assert_eq!(lang, b"zh");
        assert_eq!(script, b"Hans");
        assert_eq!(region, b"CN");

        // Locale without script should succeed with script_len == 0 even if out_script is null.
        let tag_en = "en_us";
        let mut lang2 = [0u8; 8];
        let mut region2 = [0u8; 8];
        let rc3 = unsafe {
            kova_ui_i18n_locale_parts(
                tag_en.as_ptr(),
                tag_en.len(),
                lang2.as_mut_ptr(),
                lang2.len(),
                &mut lang_len,
                ptr::null_mut(),
                0,
                &mut script_len,
                region2.as_mut_ptr(),
                region2.len(),
                &mut region_len,
            )
        };
        assert_eq!(rc3, KOVA_UI_I18N_OK);
        assert_eq!(&lang2[..lang_len], b"en");
        assert_eq!(script_len, 0);
        assert_eq!(&region2[..region_len], b"US");
    }

    #[test]
    fn test_grapheme_segmentation() {
        let zwj_family = "👨‍👩‍👧‍👦";
        assert_eq!(zwj_family.len(), 25);
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_GRAPHEME, None, zwj_family),
            vec![0, 25]
        );

        let combining = "e\u{0301}";
        assert_eq!(combining.len(), 3);
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_GRAPHEME, None, combining),
            vec![0, 3]
        );

        assert_eq!(segment_helper(KOVA_UI_I18N_BREAK_GRAPHEME, None, ""), vec![]);
    }

    #[test]
    fn test_word_segmentation() {
        let en = "Hello, world!";
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_WORD, Some("en-US"), en),
            vec![0, 5, 6, 7, 12, 13]
        );

        let zh = "你好世界";
        let zh_breaks = segment_helper(KOVA_UI_I18N_BREAK_WORD, Some("zh-CN"), zh);
        assert_eq!(zh_breaks.first().copied(), Some(0));
        assert_eq!(zh_breaks.last().copied(), Some(zh.len() as u32));
        // CJK dictionary segmentation splits "你好" (6 bytes) and "世界" (6 bytes).
        assert_eq!(zh_breaks, vec![0, 6, 12]);
    }

    #[test]
    fn test_line_segmentation() {
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_LINE, Some("en-US"), "Hello world"),
            vec![0, 6, 11]
        );
    }

    #[test]
    fn test_sentence_segmentation() {
        let text = "Hello world. How are you?";
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_SENTENCE, Some("en-US"), text),
            vec![0, 13, 25]
        );

        // Greek treats ';' as a sentence-ending question mark.
        let greek_punct = "hello; world";
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_SENTENCE, Some("el"), greek_punct),
            vec![0, 7, 12]
        );
        assert_eq!(
            segment_helper(KOVA_UI_I18N_BREAK_SENTENCE, Some("en"), greek_punct),
            vec![0, 12]
        );
    }

    #[test]
    fn test_locale_aware_collation() {
        // Swedish orders 'z' < 'ö'
        assert_eq!(
            collate_helper(Some("sv-SE"), "z", "ö"),
            KOVA_UI_I18N_ORDER_LESS
        );
        // German orders 'ö' < 'z'
        assert_eq!(
            collate_helper(Some("de-DE"), "ö", "z"),
            KOVA_UI_I18N_ORDER_LESS
        );
        assert_eq!(
            collate_helper(Some("de-DE"), "z", "ö"),
            KOVA_UI_I18N_ORDER_GREATER
        );
        // Root locale (empty tag) equality check
        assert_eq!(collate_helper(None, "abc", "abc"), KOVA_UI_I18N_ORDER_EQUAL);
    }

    #[test]
    fn test_error_handling() {
        // Invalid UTF-8
        let bad_utf8 = [0xffu8, 0xfeu8];
        let mut needed = 0usize;
        let rc = unsafe {
            kova_ui_i18n_locale_canonicalize(
                bad_utf8.as_ptr(),
                bad_utf8.len(),
                ptr::null_mut(),
                0,
                &mut needed,
            )
        };
        assert_eq!(rc, KOVA_UI_I18N_ERR_INVALID_UTF8);

        // Invalid locale in segmenter_new and collator_new
        let mut seg: *mut kova_ui_i18n_segmenter = ptr::null_mut();
        let bad_loc = b"!!!";
        let rc_seg = unsafe {
            kova_ui_i18n_segmenter_new(
                KOVA_UI_I18N_BREAK_WORD,
                bad_loc.as_ptr(),
                bad_loc.len(),
                &mut seg,
            )
        };
        assert_eq!(rc_seg, KOVA_UI_I18N_ERR_INVALID_LOCALE);
        assert!(seg.is_null());

        let mut col: *mut kova_ui_i18n_collator = ptr::null_mut();
        let rc_col =
            unsafe { kova_ui_i18n_collator_new(bad_loc.as_ptr(), bad_loc.len(), &mut col) };
        assert_eq!(rc_col, KOVA_UI_I18N_ERR_INVALID_LOCALE);
        assert!(col.is_null());

        // Null free is a no-op
        unsafe {
            kova_ui_i18n_segmenter_free(ptr::null_mut());
            kova_ui_i18n_collator_free(ptr::null_mut());
        }
    }
}
