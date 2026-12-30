#include "kova/pal/kova_render_pal.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>

extern "C" {
void kova_pal_text_test_fail_alloc_after(int32_t countdown);
void kova_pal_text_test_fail_font_create(uint32_t enable);
}

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

static void check_zeroed_and_free(kova_pal_shaped_paragraph_c_t& out) {
    CHECK(out.bounds_w == 0.f && out.bounds_h == 0.f);
    CHECK(out.line_count == 0 && out.cell_count == 0 && out.box_count == 0 && out.outline_byte_len == 0);
    CHECK(out.lines == nullptr && out.cells == nullptr && out.boxes == nullptr && out.outline_bytes == nullptr);
    kova_pal_shaped_paragraph_free(&out);
}

static void poison_shaped(kova_pal_shaped_paragraph_c_t& out) {
    std::memset(&out, 0xA5, sizeof(out));
}

struct ScopedFaultReset {
    ~ScopedFaultReset() {
        kova_pal_text_test_fail_alloc_after(-1);
        kova_pal_text_test_fail_font_create(0);
    }
};

struct Span { uint32_t start, end, token; float size; uint32_t weight, flags; };
struct Box { uint32_t offset; float width, ascent, descent; };

struct Shape : kova_pal_shaped_paragraph_c_t {
    Shape(const char* text, bool fixed = false, const Span* spans = nullptr, size_t count = 1,
          const Box* box = nullptr, float width = 500) {
        Span style{0, uint32_t(std::strlen(text)), 0, 16, 400, 0};
        CHECK(kova_pal_shape_paragraph(reinterpret_cast<const uint8_t*>(text), std::strlen(text),
            reinterpret_cast<const uint8_t*>(spans ? spans : &style), count,
            reinterpret_cast<const uint8_t*>(box), box ? 1 : 0, width, fixed, this));
    }
    ~Shape() { kova_pal_shaped_paragraph_free(this); }

    float advances(const char* label, unsigned expected) const {
        CHECK(line_count == 1 && cell_count == expected);
        float sum = 0;
        std::printf("%s", label);
        for (unsigned i = 0; i < cell_count; ++i) {
            float advance = cells[i].trailing_x - cells[i].leading_x;
            CHECK(advance > 0);
            std::printf(" %.12g", advance);
            sum += advance;
        }
        std::printf(" total %.12g\n", sum);
        CHECK(std::abs(sum - bounds_w) < 0.01f);
        return sum;
    }

    struct Bar {
        unsigned span;
        float left, right;
        bool found = false;
    };

    unsigned path_spans(bool single = false, Bar* bar = nullptr, unsigned* contours = nullptr) const {
        unsigned mask = 0;
        size_t i = 0;
        while (i < outline_byte_len) {
            CHECK(!single || !i);
            CHECK(i + 8 <= outline_byte_len);
            uint32_t header[2];
            std::memcpy(header, outline_bytes+i, 8);
            CHECK(header[0] < 32 && header[1] > 0);
            mask |= 1u << header[0];
            i += 8;
            for (unsigned j = 0; j < header[1]; ++j) {
                CHECK(i < outline_byte_len);
                unsigned op = outline_bytes[i++];
                CHECK(op <= 3);
                if (op == 3 && contours) ++*contours;
                if (bar && header[0] == bar->span && op == 0 && header[1]-j >= 5 &&
                    i+36 <= outline_byte_len && outline_bytes[i+8] == 1 && outline_bytes[i+17] == 1 &&
                    outline_bytes[i+26] == 1 && outline_bytes[i+35] == 3) {
                    float xy[8];
                    for (unsigned k = 0; k < 4; ++k) std::memcpy(xy+2*k, outline_bytes+i+9*k, 8);
                    if (std::abs(xy[0]-bar->left) < 0.01f && std::abs(xy[2]-bar->right) < 0.01f &&
                        xy[0] == xy[6] && xy[2] == xy[4] && xy[1] == xy[3] && xy[5] == xy[7] &&
                        xy[1] > lines[0].baseline-lines[0].ascent && xy[1] < xy[5] && xy[5] < lines[0].baseline) {
                        std::printf("strike span %u x=[%.9g,%.9g] y=[%.9g,%.9g] baseline=%.9g\n",
                                    header[0], xy[0], xy[2], xy[1], xy[5], lines[0].baseline);
                        bar->found = true;
                    }
                }
                i += op == 3 ? 0 : op == 2 ? 24 : 8;
            }
        }
        CHECK(i == outline_byte_len);
        return mask;
    }
};

int main() {
    Shape narrow("iii"), wide("MMM"), cjk("中文");
    float a = narrow.advances("iii", 3), b = wide.advances("MMM", 3), c = cjk.advances("中文", 2);
    CHECK(b > a && c != a && b != c);
    CHECK(narrow.path_spans() == 1 && narrow.outline_byte_len > 64);
    CHECK(Shape("iii", true).bounds_w == 24 && Shape("MMM", true).bounds_w == 24);
    CHECK(Shape("中文", true).bounds_w == 32 && Shape("😀", true).cells[0].utf16_end == 2);

#ifdef _WIN32
    auto measure = [](const char* text) {
        float w, ascent, descent;
        CHECK(kova_pal_measure_canvas_text(reinterpret_cast<const uint8_t*>(text), std::strlen(text),
            reinterpret_cast<const uint8_t*>("Segoe UI"), 8, 16, 0, &w, &ascent, &descent));
        CHECK(ascent > 0 && descent >= 0);
        return w;
    };
    CHECK(measure("") == 0 && measure("iii ") > measure("iii"));
    CHECK(measure("MMM") > measure("iii") && std::abs(measure("中文") - c) < 0.01f);
    float w, ascent, descent;
    const uint8_t invalid[] = {0xff};
    CHECK(!kova_pal_measure_canvas_text(invalid, 1, nullptr, 0, 16, 0, &w, &ascent, &descent));
#endif

    Span digits{0,3,0,16,400,4};
    Shape ones("111", false, &digits), eights("888", false, &digits);
    CHECK(std::abs(ones.advances("tabular 111", 3) - eights.advances("tabular 888", 3)) < 0.01f);

    Span strike{0,3,0,16,400,2};
    Shape struck("MMM", false, &strike);
    unsigned plain_count = 0, strike_count = 0;
    Shape::Bar bar{0, 0, wide.bounds_w};
    wide.path_spans(true, nullptr, &plain_count);
    struck.path_spans(true, &bar, &strike_count);
    std::printf("MMM contours plain=%u struck=%u\n", plain_count, strike_count);
    CHECK(bar.found && strike_count == plain_count + 1);
    Span styled[] = {{0,1,0,16,400,0}, {1,4,0,16,400,2}};
    Shape second("iMMM", false, styled, 2);
    Shape::Bar partial{1, second.cells[1].leading_x, second.bounds_w};
    CHECK(second.path_spans(false, &partial) == 3 && partial.found);

#ifdef __APPLE__
    Shape emoji("😀"), spaces(" \t\n\u200b");
    unsigned emoji_contours = 0;
    CHECK(emoji.cell_count == 1 && emoji.cells[0].utf16_end == 2 && emoji.bounds_w > 0);
    CHECK(emoji.path_spans(true, nullptr, &emoji_contours) == 1 && emoji_contours >= 2);
    CHECK(spaces.outline_byte_len == 0);
    std::printf("emoji contours=%u advance=%.9g whitespace bytes=%u\n",
                emoji_contours, emoji.bounds_w, spaces.outline_byte_len);
#endif

    Span spans[] = {{0,8,0,12,400,0}, {8,9,0,30,700,0}};
    Box box{8,9,12,2};
    Shape mixed("中😀MM", false, spans, 2, &box);
    CHECK(mixed.cell_count == 5 && mixed.box_count == 1);
    CHECK(mixed.cells[1].utf16_start == 1 && mixed.cells[1].utf16_end == 3);
    CHECK(mixed.cells[3].utf16_start == 4 && mixed.cells[3].utf16_end == 4);
    CHECK(mixed.cells[4].utf16_end == 5 && mixed.cells[4].ascent > mixed.cells[2].ascent);
    CHECK(mixed.path_spans() == 3);
    Span same[] = {{0,1,0,16,400,0}, {1,2,0,16,400,0}};
    CHECK(Shape("AB", false, same, 2).path_spans() == 3);
    Shape wrapped("MMM", false, nullptr, 1, nullptr, b/2);
    CHECK(wrapped.line_count > 1 && wrapped.path_spans(true) == 1);
    CHECK(Shape("A\n").line_count == 2 && Shape("").line_count == 1);

    // Deterministic inline box UTF-8 byte offset -> UTF-16 code-unit index tests.
    {
        auto shape_det = [](const char* text, const Box* boxes, size_t box_count,
                            kova_pal_shaped_paragraph_c_t& out) {
            const size_t len = std::strlen(text);
            const Span style{0, static_cast<uint32_t>(len), 0, 16.f, 400, 0};
            return kova_pal_shape_paragraph(
                reinterpret_cast<const uint8_t*>(text), len,
                reinterpret_cast<const uint8_t*>(&style), 1,
                reinterpret_cast<const uint8_t*>(boxes), box_count,
                500.f, 1u, &out);
        };

        // 1. Chinese ("中文", 6 UTF-8 bytes, 2 UTF-16 units) with mid and end inline boxes.
        {
            const Box cjk_boxes[] = {{3, 10.f, 12.f, 2.f}, {6, 8.f, 12.f, 2.f}};
            kova_pal_shaped_paragraph_c_t out{};
            CHECK(shape_det("中文", cjk_boxes, 2, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 2);
            CHECK(out.cell_count == 4 && out.box_count == 2);
            CHECK(out.cells[0].utf16_start == 0 && out.cells[0].utf16_end == 1);
            CHECK(out.cells[1].utf16_start == 1 && out.cells[1].utf16_end == 1);
            CHECK(out.cells[2].utf16_start == 1 && out.cells[2].utf16_end == 2);
            CHECK(out.cells[3].utf16_start == 2 && out.cells[3].utf16_end == 2);
            CHECK(std::abs(out.boxes[0].x - 16.f) < 0.01f && std::abs(out.boxes[0].w - 10.f) < 0.01f &&
                  std::abs(out.boxes[0].h - 14.f) < 0.01f);
            CHECK(std::abs(out.boxes[1].x - 42.f) < 0.01f && std::abs(out.boxes[1].w - 8.f) < 0.01f &&
                  std::abs(out.boxes[1].h - 14.f) < 0.01f);
            CHECK(std::abs(out.bounds_w - 50.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);
        }

        // 2. Emoji surrogate pair ("😀A", 5 UTF-8 bytes, 3 UTF-16 units) with boxes after emoji and at end.
        {
            const Box emoji_boxes[] = {{4, 10.f, 12.f, 2.f}, {5, 6.f, 12.f, 2.f}};
            kova_pal_shaped_paragraph_c_t out{};
            CHECK(shape_det("😀A", emoji_boxes, 2, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 3);
            CHECK(out.cell_count == 4 && out.box_count == 2);
            CHECK(out.cells[0].utf16_start == 0 && out.cells[0].utf16_end == 2);
            CHECK(out.cells[1].utf16_start == 2 && out.cells[1].utf16_end == 2);
            CHECK(out.cells[2].utf16_start == 2 && out.cells[2].utf16_end == 3);
            CHECK(out.cells[3].utf16_start == 3 && out.cells[3].utf16_end == 3);
            CHECK(std::abs(out.boxes[0].x - 16.f) < 0.01f && std::abs(out.boxes[0].w - 10.f) < 0.01f);
            CHECK(std::abs(out.boxes[1].x - 34.f) < 0.01f && std::abs(out.boxes[1].w - 6.f) < 0.01f);
            CHECK(std::abs(out.bounds_w - 40.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);
        }

        // 3. Mixed ASCII, Chinese, and Emoji ("A中😀B", 9 UTF-8 bytes, 5 UTF-16 units).
        {
            const Box mixed_boxes[] = {{4, 10.f, 12.f, 2.f}, {8, 7.f, 12.f, 2.f}};
            kova_pal_shaped_paragraph_c_t out{};
            CHECK(shape_det("A中😀B", mixed_boxes, 2, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 5);
            CHECK(out.cell_count == 6 && out.box_count == 2);
            CHECK(out.cells[0].utf16_start == 0 && out.cells[0].utf16_end == 1);
            CHECK(out.cells[1].utf16_start == 1 && out.cells[1].utf16_end == 2);
            CHECK(out.cells[2].utf16_start == 2 && out.cells[2].utf16_end == 2);
            CHECK(out.cells[3].utf16_start == 2 && out.cells[3].utf16_end == 4);
            CHECK(out.cells[4].utf16_start == 4 && out.cells[4].utf16_end == 4);
            CHECK(out.cells[5].utf16_start == 4 && out.cells[5].utf16_end == 5);
            CHECK(std::abs(out.boxes[0].x - 24.f) < 0.01f && std::abs(out.boxes[0].w - 10.f) < 0.01f);
            CHECK(std::abs(out.boxes[1].x - 50.f) < 0.01f && std::abs(out.boxes[1].w - 7.f) < 0.01f);
            CHECK(std::abs(out.bounds_w - 65.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);
        }

        // 4. Deterministic counterpart of mixed "中😀MM" with box at UTF-8 offset 8 -> UTF-16 index 4.
        {
            const Box det_box{8, 9.f, 12.f, 2.f};
            kova_pal_shaped_paragraph_c_t out{};
            CHECK(shape_det("中😀MM", &det_box, 1, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 5);
            CHECK(out.cell_count == 5 && out.box_count == 1);
            CHECK(out.cells[1].utf16_start == 1 && out.cells[1].utf16_end == 3);
            CHECK(out.cells[3].utf16_start == 4 && out.cells[3].utf16_end == 4);
            CHECK(out.cells[4].utf16_start == 4 && out.cells[4].utf16_end == 5);
            CHECK(std::abs(out.boxes[0].x - 40.f) < 0.01f && std::abs(out.boxes[0].w - 9.f) < 0.01f);
            CHECK(std::abs(out.bounds_w - 57.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);
        }

        // 5. Consecutive inline boxes at the same non-ASCII UTF-8 offset and empty string offset == 0.
        {
            const Box same_off[] = {{4, 10.f, 12.f, 2.f}, {4, 6.f, 12.f, 2.f}};
            kova_pal_shaped_paragraph_c_t out{};
            CHECK(shape_det("😀A", same_off, 2, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 3);
            CHECK(out.cell_count == 4 && out.box_count == 2);
            CHECK(out.cells[1].utf16_start == 2 && out.cells[1].utf16_end == 2);
            CHECK(out.cells[2].utf16_start == 2 && out.cells[2].utf16_end == 2);
            CHECK(out.cells[3].utf16_start == 2 && out.cells[3].utf16_end == 3);
            CHECK(std::abs(out.boxes[0].x - 16.f) < 0.01f && std::abs(out.boxes[1].x - 26.f) < 0.01f);
            CHECK(std::abs(out.bounds_w - 40.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);

            const Box empty_box{0, 10.f, 12.f, 2.f};
            CHECK(shape_det("", &empty_box, 1, out));
            CHECK(out.line_count == 1 && out.lines[0].utf16_start == 0 && out.lines[0].utf16_end == 0);
            CHECK(out.cell_count == 1 && out.box_count == 1);
            CHECK(out.cells[0].utf16_start == 0 && out.cells[0].utf16_end == 0);
            CHECK(std::abs(out.boxes[0].x) < 0.01f && std::abs(out.boxes[0].w - 10.f) < 0.01f &&
                  std::abs(out.bounds_w - 10.f) < 0.01f);
            kova_pal_shaped_paragraph_free(&out);
        }

#if defined(_WIN32) || defined(__APPLE__)
        // 6. Reject mid-UTF-8, mid-surrogate, out-of-range, and unsorted box offsets.
        {
            kova_pal_shaped_paragraph_c_t out{};
            for (uint32_t bad_off : {1u, 2u, 4u, 7u}) {
                const Box bad{bad_off, 10.f, 12.f, 2.f};
                poison_shaped(out);
                CHECK(!shape_det("中文", &bad, 1, out));
                check_zeroed_and_free(out);
            }
            for (uint32_t bad_off : {1u, 2u, 3u, 6u}) {
                const Box bad{bad_off, 10.f, 12.f, 2.f};
                poison_shaped(out);
                CHECK(!shape_det("😀A", &bad, 1, out));
                check_zeroed_and_free(out);
            }
            const Box unsorted[] = {{4, 10.f, 12.f, 2.f}, {1, 10.f, 12.f, 2.f}};
            poison_shaped(out);
            CHECK(!shape_det("A中B", unsorted, 2, out));
            check_zeroed_and_free(out);
        }
#endif
    }

    // Input validation, font creation failure, and per-array OOM injection tests.
    {
        ScopedFaultReset fault_reset;
        const auto* ab = reinterpret_cast<const uint8_t*>("AB");
        const auto* fam = reinterpret_cast<const uint8_t*>("sans-serif");
        const Span valid_span{0, 2, 0, 16.f, 400, 0};
        const Box valid_box{1, 9.f, 12.f, 2.f};
        const float bad_sizes[] = {
            0.f, -1.f, -16.f,
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(),
        };

        // 1. Null pointer + non-zero length and invalid font sizes in canvas text measurement.
        float mw = 0.f, masc = 0.f, mdesc = 0.f;
        CHECK(!kova_pal_measure_canvas_text(nullptr, 1, fam, 10, 16.f, 0, &mw, &masc, &mdesc));
        CHECK(!kova_pal_measure_canvas_text(ab, 2, nullptr, 1, 16.f, 0, &mw, &masc, &mdesc));
        CHECK(!kova_pal_measure_canvas_text(ab, 2, fam, 10, 16.f, 0, nullptr, &masc, &mdesc));
        CHECK(!kova_pal_measure_canvas_text(ab, 2, fam, 10, 16.f, 0, &mw, nullptr, &mdesc));
        CHECK(!kova_pal_measure_canvas_text(ab, 2, fam, 10, 16.f, 0, &mw, &masc, nullptr));
        const uint8_t bad_utf8[] = {0xff};
        CHECK(!kova_pal_measure_canvas_text(bad_utf8, 1, nullptr, 0, 16.f, 0, &mw, &masc, &mdesc));
        CHECK(!kova_pal_measure_canvas_text(ab, 2, bad_utf8, 1, 16.f, 0, &mw, &masc, &mdesc));
        for (float sz : bad_sizes) {
            CHECK(!kova_pal_measure_canvas_text(ab, 2, fam, 10, sz, 0, &mw, &masc, &mdesc));
        }
        CHECK(kova_pal_measure_canvas_text(nullptr, 0, nullptr, 0, 16.f, 0, &mw, &masc, &mdesc));
        CHECK(mw == 0.f && masc > 0.f && mdesc >= 0.f);

        // 2. Null pointer + non-zero length and invalid font sizes in paragraph shaping.
        CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 0, 500.f, 0, nullptr));
        CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 0, 500.f, 1, nullptr));
        for (uint32_t det : {0u, 1u}) {
            kova_pal_shaped_paragraph_c_t out{};

            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(nullptr, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 0, 500.f, det, &out));
            check_zeroed_and_free(out);

            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(ab, 2, nullptr, 1, nullptr, 0, 500.f, det, &out));
            check_zeroed_and_free(out);

            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 1, 500.f, det, &out));
            check_zeroed_and_free(out);

            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 0, -1.f, det, &out));
            check_zeroed_and_free(out);

            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1, nullptr, 0,
                                            std::numeric_limits<float>::quiet_NaN(), det, &out));
            check_zeroed_and_free(out);

            for (float bv : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                             -std::numeric_limits<float>::infinity(), -1.f}) {
                for (Box bad_b : {Box{1, bv, 12.f, 2.f}, Box{1, 9.f, bv, 2.f}, Box{1, 9.f, 12.f, bv}}) {
                    poison_shaped(out);
                    CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1,
                                                    reinterpret_cast<const uint8_t*>(&bad_b), 1, 500.f, det, &out));
                    check_zeroed_and_free(out);
                }
            }
            for (float sz : bad_sizes) {
                Span bad_single{0, 2, 0, sz, 400, 0};
                poison_shaped(out);
                CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&bad_single), 1, nullptr, 0, 500.f, det, &out));
                check_zeroed_and_free(out);

                Span bad_second[] = {{0, 1, 0, 16.f, 400, 0}, {1, 2, 0, sz, 400, 0}};
                poison_shaped(out);
                CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(bad_second), 2, nullptr, 0, 500.f, det, &out));
                check_zeroed_and_free(out);
            }
        }

        // 3. Font creation failure handling.
        kova_pal_text_test_fail_font_create(1);
        CHECK(!kova_pal_measure_canvas_text(ab, 2, fam, 10, 16.f, 0, &mw, &masc, &mdesc));
        for (uint32_t det : {0u, 1u}) {
            kova_pal_shaped_paragraph_c_t out{};
            poison_shaped(out);
            CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1,
                                            reinterpret_cast<const uint8_t*>(&valid_box), 1, 500.f, det, &out));
            check_zeroed_and_free(out);
        }
        kova_pal_text_test_fail_font_create(0);
        CHECK(kova_pal_measure_canvas_text(ab, 2, fam, 10, 16.f, 0, &mw, &masc, &mdesc));
        CHECK(mw > 0.f && masc > 0.f && mdesc >= 0.f);

        // 4. Per-output-array OOM injection (lines=0, cells=1, boxes=2, outline_bytes=3).
        for (uint32_t det : {0u, 1u}) {
            kova_pal_shaped_paragraph_c_t baseline{};
            CHECK(kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1,
                                           reinterpret_cast<const uint8_t*>(&valid_box), 1, 500.f, det, &baseline));
            CHECK(baseline.line_count > 0 && baseline.lines != nullptr);
            CHECK(baseline.cell_count > 0 && baseline.cells != nullptr);
            CHECK(baseline.box_count > 0 && baseline.boxes != nullptr);
            CHECK(baseline.outline_byte_len > 0 && baseline.outline_bytes != nullptr);
            kova_pal_shaped_paragraph_free(&baseline);

            for (int32_t fail_idx = 0; fail_idx < 4; ++fail_idx) {
                kova_pal_shaped_paragraph_c_t out{};
                poison_shaped(out);
                kova_pal_text_test_fail_alloc_after(fail_idx);
                CHECK(!kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1,
                                                reinterpret_cast<const uint8_t*>(&valid_box), 1, 500.f, det, &out));
                check_zeroed_and_free(out);
            }

            kova_pal_shaped_paragraph_c_t ok{};
            poison_shaped(ok);
            kova_pal_text_test_fail_alloc_after(4);
            CHECK(kova_pal_shape_paragraph(ab, 2, reinterpret_cast<const uint8_t*>(&valid_span), 1,
                                           reinterpret_cast<const uint8_t*>(&valid_box), 1, 500.f, det, &ok));
            CHECK(ok.line_count > 0 && ok.lines != nullptr);
            CHECK(ok.cell_count > 0 && ok.cells != nullptr);
            CHECK(ok.box_count > 0 && ok.boxes != nullptr);
            CHECK(ok.outline_byte_len > 0 && ok.outline_bytes != nullptr);
            kova_pal_shaped_paragraph_free(&ok);
            kova_pal_text_test_fail_alloc_after(-1);
        }
    }

    // Active BCP-47 locale roundtrip and Han-variant shaping checks.
    {
        struct ScopedLocaleReset {
            ~ScopedLocaleReset() { kova_pal_text_set_locale("", 0); }
        } reset_loc;
        char loc_buf[64]{};
        kova_pal_text_set_locale("zh_CN", 5);
        CHECK(kova_pal_text_get_locale(loc_buf, sizeof(loc_buf)) == 5 && std::strcmp(loc_buf, "zh-CN") == 0);
        kova_pal_text_set_locale("zh-TW", 5);
        CHECK(kova_pal_text_get_locale(loc_buf, sizeof(loc_buf)) == 5 && std::strcmp(loc_buf, "zh-TW") == 0);
        kova_pal_text_set_locale("ja-JP", 5);
        CHECK(kova_pal_text_get_locale(loc_buf, sizeof(loc_buf)) == 5 && std::strcmp(loc_buf, "ja-JP") == 0);
        const char han[] = "\xe7\x9b\xb4\xe9\xaa\xa8\xe6\xb5\xb7\xe5\xa4\x8d\xe7\x94\xbb"; // 直骨海复画
        for (const char* tag : {"zh-CN", "ja-JP"}) {
            kova_pal_text_set_locale(tag, std::strlen(tag));
            Shape s(han);
            CHECK(s.line_count >= 1 && s.cell_count == 5 && s.bounds_w > 0.f && s.bounds_h > 0.f);
            CHECK(s.outline_byte_len > 0);
        }
        kova_pal_text_set_locale(nullptr, 0);
        CHECK(kova_pal_text_get_locale(loc_buf, sizeof(loc_buf)) == 0 && loc_buf[0] == '\0');
    }
}
