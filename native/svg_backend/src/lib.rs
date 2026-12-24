// SPDX-License-Identifier: Apache-2.0 OR MIT

use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;

use resvg::tiny_skia::{Pixmap, Transform};
use resvg::usvg::{ImageHrefResolver, Options, Resolvers, Tree};

pub const KOVA_UI_SVG_OK: i32 = 0;
pub const KOVA_UI_SVG_ERR_INVALID_DATA: i32 = -1;
pub const KOVA_UI_SVG_ERR_INVALID_DIMENSIONS: i32 = -2;
pub const KOVA_UI_SVG_ERR_RENDER_FAILED: i32 = -3;
pub const KOVA_UI_SVG_ERR_OUT_OF_MEMORY: i32 = -4;
pub const KOVA_UI_SVG_ERR_UNAVAILABLE: i32 = -5;
pub const KOVA_UI_SVG_ERR_PANIC: i32 = -6;

const MAX_INPUT_BYTES: usize = 32 * 1024 * 1024;
const MAX_RENDER_DIM: u32 = 16_384;
const MAX_RENDER_PIXELS: u64 = 64 * 1024 * 1024;

#[allow(non_camel_case_types)]
pub struct kova_ui_svg_doc {
    tree: Tree,
}

#[inline]
fn unpremultiply_rgba8(src: &[u8], dst: &mut Vec<u8>) {
    for px in src.chunks_exact(4) {
        let r = px[0];
        let g = px[1];
        let b = px[2];
        let a = px[3];
        if a == 0 {
            dst.extend_from_slice(&[0, 0, 0, 0]);
        } else if a == 255 {
            dst.extend_from_slice(&[r, g, b, 255]);
        } else {
            let a_u32 = a as u32;
            let half = a_u32 / 2;
            let ur = (((r as u32) * 255 + half) / a_u32).min(255) as u8;
            let ug = (((g as u32) * 255 + half) / a_u32).min(255) as u8;
            let ub = (((b as u32) * 255 + half) / a_u32).min(255) as u8;
            dst.extend_from_slice(&[ur, ug, ub, a]);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_svg_parse(
    data: *const u8,
    len: usize,
    out_doc: *mut *mut kova_ui_svg_doc,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if out_doc.is_null() {
            return KOVA_UI_SVG_ERR_INVALID_DATA;
        }
        *out_doc = ptr::null_mut();

        if data.is_null() || len == 0 || len > MAX_INPUT_BYTES {
            return KOVA_UI_SVG_ERR_INVALID_DATA;
        }

        let bytes = std::slice::from_raw_parts(data, len);
        let options = Options::default();
        let resolvers = Resolvers {
            image_href: ImageHrefResolver {
                resolve_data: ImageHrefResolver::default_data_resolver(),
                resolve_string: Box::new(|_, _, _| None),
            },
        };
        match Tree::from_data(bytes, &options, &resolvers) {
            Ok(tree) => {
                let doc = Box::new(kova_ui_svg_doc { tree });
                *out_doc = Box::into_raw(doc);
                KOVA_UI_SVG_OK
            }
            Err(_) => KOVA_UI_SVG_ERR_INVALID_DATA,
        }
    }))
    .unwrap_or(KOVA_UI_SVG_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_svg_get_size(
    doc: *const kova_ui_svg_doc,
    out_width: *mut f32,
    out_height: *mut f32,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if !out_width.is_null() {
            *out_width = 0.0;
        }
        if !out_height.is_null() {
            *out_height = 0.0;
        }
        if doc.is_null() {
            return KOVA_UI_SVG_ERR_INVALID_DATA;
        }

        let size = (*doc).tree.size();
        if !out_width.is_null() {
            *out_width = size.width();
        }
        if !out_height.is_null() {
            *out_height = size.height();
        }
        KOVA_UI_SVG_OK
    }))
    .unwrap_or(KOVA_UI_SVG_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_svg_render_rgba(
    doc: *const kova_ui_svg_doc,
    width: u32,
    height: u32,
    out_pixels: *mut *mut u8,
    out_len: *mut usize,
) -> i32 {
    catch_unwind(AssertUnwindSafe(|| {
        if !out_pixels.is_null() {
            *out_pixels = ptr::null_mut();
        }
        if !out_len.is_null() {
            *out_len = 0;
        }
        if doc.is_null() || out_pixels.is_null() || out_len.is_null() {
            return KOVA_UI_SVG_ERR_INVALID_DATA;
        }

        let pixel_count = (width as u64).saturating_mul(height as u64);
        if width == 0
            || height == 0
            || width > MAX_RENDER_DIM
            || height > MAX_RENDER_DIM
            || pixel_count > MAX_RENDER_PIXELS
        {
            return KOVA_UI_SVG_ERR_INVALID_DIMENSIONS;
        }

        let tree = &(*doc).tree;
        let size = tree.size();
        let tree_w = size.width();
        let tree_h = size.height();
        if !tree_w.is_finite() || !tree_h.is_finite() || tree_w <= 0.0 || tree_h <= 0.0 {
            return KOVA_UI_SVG_ERR_INVALID_DIMENSIONS;
        }

        let sx = width as f32 / tree_w;
        let sy = height as f32 / tree_h;
        if !sx.is_finite() || !sy.is_finite() || sx <= 0.0 || sy <= 0.0 {
            return KOVA_UI_SVG_ERR_INVALID_DIMENSIONS;
        }

        let Some(mut pixmap) = Pixmap::new(width, height) else {
            return KOVA_UI_SVG_ERR_OUT_OF_MEMORY;
        };

        let transform = Transform::from_scale(sx, sy);
        resvg::render(tree, transform, &mut pixmap.as_mut());

        let src = pixmap.data();
        let byte_len = match pixel_count
            .checked_mul(4)
            .and_then(|n| usize::try_from(n).ok())
        {
            Some(n) if n == src.len() => n,
            _ => return KOVA_UI_SVG_ERR_RENDER_FAILED,
        };

        let mut straight = Vec::new();
        if straight.try_reserve_exact(byte_len).is_err() {
            return KOVA_UI_SVG_ERR_OUT_OF_MEMORY;
        }
        unpremultiply_rgba8(src, &mut straight);

        let boxed: Box<[u8]> = straight.into_boxed_slice();
        let final_len = boxed.len();
        let raw_ptr = Box::into_raw(boxed) as *mut u8;
        *out_pixels = raw_ptr;
        *out_len = final_len;
        KOVA_UI_SVG_OK
    }))
    .unwrap_or(KOVA_UI_SVG_ERR_PANIC)
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_svg_free(doc: *mut kova_ui_svg_doc) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !doc.is_null() {
            drop(Box::from_raw(doc));
        }
    }));
}

#[no_mangle]
pub unsafe extern "C" fn kova_ui_svg_free_pixels(pixels: *mut u8, len: usize) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if !pixels.is_null() && len > 0 {
            let slice_ptr = ptr::slice_from_raw_parts_mut(pixels, len);
            drop(Box::from_raw(slice_ptr));
        }
    }));
}

#[cfg(test)]
mod tests {
    use super::*;

    const SAMPLE_SVG: &[u8] = br#"<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20" viewBox="0 0 20 20">
        <rect x="0" y="0" width="10" height="20" fill="rgb(255, 0, 0)"/>
        <rect x="10" y="0" width="10" height="20" fill="rgb(0, 0, 255)" fill-opacity="0.5"/>
    </svg>"#;

    #[test]
    fn parse_valid_svg_and_query_size() {
        let mut doc: *mut kova_ui_svg_doc = ptr::null_mut();
        let rc = unsafe { kova_ui_svg_parse(SAMPLE_SVG.as_ptr(), SAMPLE_SVG.len(), &mut doc) };
        assert_eq!(rc, KOVA_UI_SVG_OK);
        assert!(!doc.is_null());

        let mut w = 0.0_f32;
        let mut h = 0.0_f32;
        let rc_size = unsafe { kova_ui_svg_get_size(doc, &mut w, &mut h) };
        assert_eq!(rc_size, KOVA_UI_SVG_OK);
        assert_eq!(w, 20.0);
        assert_eq!(h, 20.0);

        // Also allow null output pointers individually.
        let mut w_only = 0.0_f32;
        assert_eq!(
            unsafe { kova_ui_svg_get_size(doc, &mut w_only, ptr::null_mut()) },
            KOVA_UI_SVG_OK
        );
        assert_eq!(w_only, 20.0);

        unsafe { kova_ui_svg_free(doc) };
    }

    #[test]
    fn reject_invalid_svg_and_null_inputs() {
        let mut doc: *mut kova_ui_svg_doc = ptr::null_mut();
        let bad = b"not an svg document at all";
        let rc = unsafe { kova_ui_svg_parse(bad.as_ptr(), bad.len(), &mut doc) };
        assert_eq!(rc, KOVA_UI_SVG_ERR_INVALID_DATA);
        assert!(doc.is_null());

        assert_eq!(
            unsafe { kova_ui_svg_parse(ptr::null(), 10, &mut doc) },
            KOVA_UI_SVG_ERR_INVALID_DATA
        );
        assert_eq!(
            unsafe { kova_ui_svg_parse(SAMPLE_SVG.as_ptr(), 0, &mut doc) },
            KOVA_UI_SVG_ERR_INVALID_DATA
        );
        assert_eq!(
            unsafe { kova_ui_svg_parse(SAMPLE_SVG.as_ptr(), SAMPLE_SVG.len(), ptr::null_mut()) },
            KOVA_UI_SVG_ERR_INVALID_DATA
        );

        let mut w = 1.0_f32;
        let mut h = 1.0_f32;
        assert_eq!(
            unsafe { kova_ui_svg_get_size(ptr::null(), &mut w, &mut h) },
            KOVA_UI_SVG_ERR_INVALID_DATA
        );
        assert_eq!(w, 0.0);
        assert_eq!(h, 0.0);

        // Null frees must be safe no-ops.
        unsafe {
            kova_ui_svg_free(ptr::null_mut());
            kova_ui_svg_free_pixels(ptr::null_mut(), 0);
            kova_ui_svg_free_pixels(ptr::null_mut(), 16);
        }
    }

    #[test]
    fn render_20x20_red_and_semitransparent_blue_exact_straight_rgba8() {
        let mut doc: *mut kova_ui_svg_doc = ptr::null_mut();
        assert_eq!(
            unsafe { kova_ui_svg_parse(SAMPLE_SVG.as_ptr(), SAMPLE_SVG.len(), &mut doc) },
            KOVA_UI_SVG_OK
        );

        let mut pixels: *mut u8 = ptr::null_mut();
        let mut len: usize = 0;
        let rc = unsafe { kova_ui_svg_render_rgba(doc, 20, 20, &mut pixels, &mut len) };
        assert_eq!(rc, KOVA_UI_SVG_OK);
        assert!(!pixels.is_null());
        assert_eq!(len, 20 * 20 * 4);

        let buf = unsafe { std::slice::from_raw_parts(pixels, len) };

        // Left half (x=5, y=10): opaque red -> straight RGBA (255, 0, 0, 255).
        let red_off = (10 * 20 + 5) * 4;
        assert_eq!(&buf[red_off..red_off + 4], &[255, 0, 0, 255]);

        // Right half (x=15, y=10): semi-transparent blue (fill-opacity=0.5)
        // Premultiplied blue is (0, 0, 128, 128); unpremultiplied straight RGBA is (0, 0, 255, 128).
        let blue_off = (10 * 20 + 15) * 4;
        assert_eq!(&buf[blue_off..blue_off + 4], &[0, 0, 255, 128]);

        unsafe {
            kova_ui_svg_free_pixels(pixels, len);
            kova_ui_svg_free(doc);
        }
    }

    #[test]
    fn render_rejects_invalid_dimensions() {
        let mut doc: *mut kova_ui_svg_doc = ptr::null_mut();
        assert_eq!(
            unsafe { kova_ui_svg_parse(SAMPLE_SVG.as_ptr(), SAMPLE_SVG.len(), &mut doc) },
            KOVA_UI_SVG_OK
        );

        let mut pixels: *mut u8 = ptr::null_mut();
        let mut len: usize = 123;

        // 0x0 rejected
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 0, 0, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );
        assert!(pixels.is_null());
        assert_eq!(len, 0);

        // 0 width or 0 height rejected
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 0, 20, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 20, 0, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );

        // > 16384 rejected
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 16_385, 1, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 1, 16_385, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );

        // > 64M pixels rejected (e.g. 16384 * 4097 = 67,125,248 > 67,108,864)
        assert_eq!(
            unsafe { kova_ui_svg_render_rgba(doc, 16_384, 4_097, &mut pixels, &mut len) },
            KOVA_UI_SVG_ERR_INVALID_DIMENSIONS
        );

        unsafe { kova_ui_svg_free(doc) };
    }

    #[test]
    fn unpremultiply_rounding_exactness() {
        // Test transparent, opaque, and intermediate alpha values.
        let src = [
            0u8, 0, 0, 0, // transparent
            10, 20, 30, 255, // opaque
            0, 50, 100, 128, // straight (0, 100, 199 or 200): (50*255+64)/128=100, (100*255+64)/128=199
            1, 0, 0, 1, // a=1, c=1 -> (255 + 0) / 1 = 255
        ];
        let mut dst = Vec::new();
        unpremultiply_rgba8(&src, &mut dst);
        assert_eq!(
            dst,
            vec![
                0, 0, 0, 0, //
                10, 20, 30, 255, //
                0, 100, 199, 128, //
                255, 0, 0, 1, //
            ]
        );
    }
}
