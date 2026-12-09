#include "kova/ui/prepared_text.hpp"
#include "prepared_text_platform.hpp"
#include "kova/ui/layout_pipeline.hpp"

#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <pango/pangocairo.h>
#if defined(KOVA_HAVE_GTK4)
#include "prepared_text_pango.hpp"
#endif

#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <future>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <thread>
#include <type_traits>

namespace kova::ui {
namespace {

constexpr float infinity = std::numeric_limits<float>::infinity();

uint32_t width_bucket(float width) {
    // Quarter-pixel buckets, rounded down to fit the narrowest width in the bucket.
    constexpr uint32_t unbounded = std::numeric_limits<uint32_t>::max();
    if (!std::isfinite(width)) return unbounded;
    return static_cast<uint32_t>(std::clamp(double{width} * 4, 0.0, double{unbounded - 1}));
}

float bucket_width(uint32_t bucket) {
    return bucket == UINT32_MAX ? infinity : bucket / 4.0f;
}

float glyph_advance(uint32_t font_token, float font_size) {
    return font_size * (font_token == 4 ? 0.6f : 0.5f);
}

struct Utf8Scalar {
    uint32_t value;
    uint8_t bytes;
};

Utf8Scalar decode_scalar(std::string_view input) {
    const auto lead = static_cast<uint8_t>(input.front());
    if (lead < 0x80) return {lead, 1};
    constexpr Utf8Scalar replacement{0xfffd, 1};
    if (lead < 0xc2 || lead > 0xf4) return replacement;
    const uint8_t length = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (input.size() < length) return replacement;
    uint32_t scalar = lead & (0x7fu >> length);
    for (uint8_t i = 1; i < length; ++i) {
        const auto byte = static_cast<uint8_t>(input[i]);
        if ((byte & 0xc0) != 0x80) return replacement;
        scalar = (scalar << 6) | (byte & 0x3f);
    }
    constexpr uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    if (scalar < minimum[length - 1] || scalar > 0x10ffff ||
        (scalar >= 0xd800 && scalar <= 0xdfff)) return replacement;
    return {scalar, length};
}

} // namespace

bool ShapedTextRun::next(ShapedGlyph& glyph) noexcept {
    while (!done()) {
        const size_t origin = offset_;
        const auto scalar = decode_scalar(text_.substr(offset_));
        offset_ += scalar.bytes;
        if (scalar.value == '\n') {
            ++line_;
            x_ = 0;
            continue;
        }
        const float advance = scalar.value == '\t' ? 4 * advance_ : advance_;
        if (x_ > 0 && x_ + advance > width_) {
            ++line_;
            x_ = 0;
        }
        glyph = {scalar.value, origin, scalar.bytes, x_, static_cast<float>(line_) * line_height_, advance};
        x_ += advance;
        return true;
    }
    return false;
}

size_t ShapedTextRun::read(std::span<ShapedGlyph> output) noexcept {
    size_t count = 0;
    while (count < output.size() && next(output[count])) ++count;
    return count;
}

TextFingerprint TextFingerprint::of(std::string_view text) noexcept {
    uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : text) {
        hash = (hash ^ byte) * 1099511628211ull;
    }
    return {hash, text.size()};
}

PreparedTextCache::PreparedTextCache(size_t capacity, TextMeasure measure, TextBackend backend)
    : entries_(capacity), buckets_(std::max(size_t{1}, capacity) * 2, none), measure_(measure), backend_(backend) {}

size_t PreparedTextCache::bucket(const Key& k) const noexcept {
    uint64_t hash = k.content.hash;
    for (uint64_t part : {uint64_t{k.content.length}, uint64_t{k.font_token},
                          uint64_t{std::bit_cast<uint32_t>(k.font_size)}, uint64_t{k.width_bucket},
                          uint64_t{static_cast<uint8_t>(k.kind)}, uint64_t{static_cast<uint8_t>(k.numeric)}}) {
        hash = (hash ^ part) * 1099511628211ull;
    }
    return hash % buckets_.size();
}

void PreparedTextCache::promote(size_t index) noexcept {
    if (index == newest_) return;
    Entry& e = entries_[index];
    if (e.newer != none) entries_[e.newer].older = e.older;
    if (e.older != none) entries_[e.older].newer = e.newer;
    if (index == oldest_) oldest_ = e.newer;
    e.newer = none;
    e.older = newest_;
    if (newest_ != none) entries_[newest_].newer = index;
    newest_ = index;
    if (oldest_ == none) oldest_ = index;
}

ShapedText PreparedTextCache::measure(std::string_view text, uint32_t font, float size, float width) {
    return measure(text, TextFingerprint::of(text), font, size, width);
}

ShapedText PreparedTextCache::measure(std::string_view text, TextFingerprint content,
                                   uint32_t font, float size, float width) {
    if (!measure_ && backend_ == TextBackend::Native)
        return prepare(text, content, font, size, width, FontVariantNumeric::Normal)->bounds;
    return measure_impl(text, content, font, size, width, measure_);
}

ShapedText PreparedTextCache::measure_impl(std::string_view text, TextFingerprint content,
                                        uint32_t font, float size, float width,
                                        TextMeasure measure) {
    const Key key{content, font, size, width_bucket(width),
                  measure ? Key::Kind::Callback : Key::Kind::Metrics, FontVariantNumeric::Normal};
    if (auto* entry = find(key, {})) return entry->shape;
    const float constraint = bucket_width(key.width_bucket);
    ShapedText shape{};
    if (measure) {
        shape = measure(text, font, size, constraint);
    } else if (!text.empty()) {
        ShapedTextRun run(text, glyph_advance(font, size), size * 1.2f, constraint);
        ShapedGlyph glyph{};
        while (run.next(glyph)) shape.w = std::max(shape.w, glyph.x + glyph.advance);
        shape.lines = run.line_ + 1;
        shape.h = static_cast<float>(shape.lines) * run.line_height_;
    }
    store(key, shape, {}, {});
    return shape;
}

PreparedTextCache::Entry* PreparedTextCache::find(const Key& key, std::string_view text) {
    for (size_t i = buckets_[bucket(key)]; i != none; i = entries_[i].bucket_next) {
        if (entries_[i].key == key && entries_[i].text == text) {
            ++hits_;
            promote(i);
            return &entries_[i];
        }
    }
    ++misses_;
    return nullptr;
}

void PreparedTextCache::store(const Key& key, ShapedText shape, PreparedTextHandle prepared,
                              std::string_view text) {
    if (entries_.empty()) return;
    const auto bucket_id = bucket(key);
    size_t index = size_;
    if (size_ < entries_.size()) {
        ++size_;
    } else {
        index = oldest_;
        size_t* link = &buckets_[bucket(entries_[index].key)];
        while (*link != index) link = &entries_[*link].bucket_next;
        *link = entries_[index].bucket_next;
        auto& old_prep = entries_[index].prepared;
        if (old_prep && old_prep.use_count() == 1 &&
            old_prep->format == PreparedTextFormat::Deterministic && !old_prep->platform_runs &&
            free_prepared_.size() < entries_.size()) {
            auto recycled = std::const_pointer_cast<PreparedText>(std::move(old_prep));
            recycled->bounds = {};
            recycled->first_baseline = 0.0f;
            recycled->glyphs.clear();
            free_prepared_.push_back(std::move(recycled));
        }
    }
    Entry& entry = entries_[index];
    entry.key = key;
    entry.shape = shape;
    entry.prepared = std::move(prepared);
    if (entry.text.capacity() < text.size()) {
        entry.text.reserve(std::max<size_t>(64, std::bit_ceil(text.size())));
    }
    entry.text.assign(text);
    entry.bucket_next = buckets_[bucket_id];
    buckets_[bucket_id] = index;
    promote(index);
}

ShapedTextRun PreparedTextCache::shape(std::string_view text, TextFingerprint content,
                                    uint32_t font, float size, float width) {
    ShapedTextRun run(text, glyph_advance(font, size), size * 1.2f, bucket_width(width_bucket(width)));
    run.bounds_ = measure_impl(text, content, font, size, width, nullptr);
    return run;
}

PreparedTextHandle PreparedTextCache::prepare_fallback(std::string_view text, uint32_t font,
                                                       float size, float width,
                                                       std::shared_ptr<PreparedText> recycled) {
    auto prepared = recycled ? std::move(recycled) : std::make_shared<PreparedText>();
    prepared->bounds = {};
    prepared->first_baseline = 0.0f;
    prepared->glyphs.clear();
    if (text.empty()) return prepared;
    prepared->first_baseline = size * 0.9f;
    ShapedTextRun run(text, glyph_advance(font, size), size * 1.2f, width);
    ShapedGlyph glyph{};
    while (run.next(glyph)) {
        prepared->bounds.w = std::max(prepared->bounds.w, glyph.x + glyph.advance);
        prepared->glyphs.push_back(glyph);
    }
    prepared->bounds.lines = run.line_ + 1;
    prepared->bounds.h = static_cast<float>(run.line_ + 1) * run.line_height_;
    return prepared;
}

PreparedTextHandle PreparedTextCache::prepare(std::string_view text, uint32_t font,
                                              float size, float width, FontVariantNumeric numeric) {
    return prepare(text, TextFingerprint::of(text), font, size, width, numeric);
}

PreparedTextHandle PreparedTextCache::prepare(std::string_view text, TextFingerprint content,
                                              uint32_t font, float size, float width,
                                              FontVariantNumeric numeric) {
    const bool native = backend_ == TextBackend::Native;
    const Key key{content, font, size, native ? std::bit_cast<uint32_t>(width) : width_bucket(width),
                  Key::Kind::Prepared, numeric};
    if (auto* entry = find(key, text)) return entry->prepared;
    const float constraint = native ? width : bucket_width(key.width_bucket);
    std::shared_ptr<PreparedText> recycled;
    if (!native && !free_prepared_.empty()) {
        recycled = std::move(free_prepared_.back());
        free_prepared_.pop_back();
    }
    auto prepared = native
        ? prepare_native_text(text, font, size, constraint, numeric)
        : prepare_fallback(text, font, size, constraint, std::move(recycled));
    store(key, prepared->bounds, prepared, text);
    return prepared;
}

namespace {

class TextEngine {
public:
    template<class Function>
    auto run(Function function) {
        std::packaged_task<std::invoke_result_t<Function>()> job(std::move(function));
        auto result = job.get_future();
        {
            std::lock_guard lock(mutex_);
            jobs_.emplace_back(std::move(job));
        }
        ready_.notify_one();
        return result.get();
    }

    ~TextEngine() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        thread_.join();
    }

private:
    using Job = std::packaged_task<void()>;
    std::mutex mutex_;
    std::condition_variable ready_;
    bool stopping_ = false;
    std::deque<Job> jobs_;
    std::thread thread_{[this] {
        std::unique_lock lock(mutex_);
        while (true) {
            ready_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            auto job = std::move(jobs_.front());
            jobs_.pop_front();
            lock.unlock();
            job();
            lock.lock();
        }
    }};
};

TextEngine& text_engine() {
    static TextEngine engine;
    return engine;
}

} // namespace

#if defined(KOVA_HAVE_GTK4)
PreparedTextHandle prepare_pango_text(std::string_view text, uint32_t font, float size, float width,
                                     FontVariantNumeric numeric) {
    // Pango shaper uses thread-local font maps and layouts, avoiding cross-thread futex ping-pong.
    return shape_pango_text(text, font, size, width, numeric);
}
#endif

PreparedTextHandle prepare_native_text(std::string_view text, uint32_t font, float size, float width,
                                       FontVariantNumeric numeric) {
    if (!std::isfinite(size) || size <= 0 || std::isnan(width) || width < 0)
        throw std::invalid_argument("invalid prepared text dimensions");
#if defined(__APPLE__) || defined(_WIN32)
    if (auto prepared = text_engine().run([=] { return shape_platform_text(text, font, size, width, numeric); }))
        return prepared;
#elif defined(KOVA_HAVE_GTK4)
    if (auto prepared = shape_platform_text(text, font, size, width, numeric))
        return prepared;
#endif
    return PreparedTextCache::prepare_fallback(text, font, size, width);
}

namespace text_detail {
namespace {

bool is_boundary(std::string_view text, size_t offset) {
    return offset == text.size() || (offset < text.size() && (text[offset] & 0xc0) != 0x80);
}

using BreakIterator = std::unique_ptr<UBreakIterator, decltype(&ubrk_close)>;

BreakIterator breaks(UBreakIteratorType type, std::u16string_view text) {
    UErrorCode error = U_ZERO_ERROR;
    BreakIterator result(ubrk_open(type, "root", text.data(), static_cast<int32_t>(text.size()), &error),
                         ubrk_close);
    if (U_FAILURE(error)) throw std::runtime_error("could not segment paragraph");
    return result;
}

} // namespace

ParagraphInput::ParagraphInput(std::string_view text, std::span<const TextSpan> styles,
                               std::span<const InlineBoxSpec> struts, float max_width)
    : spans(styles), boxes(struts), width(max_width) {
    if (std::isnan(width) || width < 0 || text.size() > INT32_MAX || spans.size() > INT32_MAX ||
        boxes.size() > (INT32_MAX - text.size()) / 3)
        throw std::invalid_argument("invalid paragraph dimensions");
    uint32_t last = 0;
    for (const auto& span : spans) {
        const auto [start, end] = span.byte_range;
        if (start < last || end <= start || !is_boundary(text, start) || !is_boundary(text, end) ||
            !std::isfinite(span.font_size) || span.font_size <= 0 || span.weight == 0 || span.weight > 999)
            throw std::invalid_argument("invalid paragraph span");
        last = end;
    }
    last = 0;
    for (const auto& box : boxes) {
        if (box.byte_offset < last || !is_boundary(text, box.byte_offset) ||
            !std::isfinite(box.width) || !std::isfinite(box.ascent + box.descent) ||
            box.width < 0 || box.ascent < 0 || box.descent < 0)
            throw std::invalid_argument("invalid paragraph inline box");
        last = box.byte_offset;
    }

    struct Position { uint32_t byte, span, box; };
    std::vector<Position> positions;
    uint32_t original = 0, span = 0, box = 0;
    const auto append = [&](uint32_t scalar, std::string_view bytes, uint32_t style, uint32_t object) {
        const Position pos{static_cast<uint32_t>(utf8.size()), style, object};
        utf8 += bytes;
        positions.push_back(pos);
        original_offsets.push_back(original);
        if (scalar <= 0xffff) {
            utf16.push_back(static_cast<char16_t>(scalar));
        } else {
            scalar -= 0x10000;
            utf16.push_back(static_cast<char16_t>(0xd800 + (scalar >> 10)));
            utf16.push_back(static_cast<char16_t>(0xdc00 + (scalar & 0x3ff)));
            positions.push_back(pos);
            original_offsets.push_back(original + 1);
        }
    };
    uint32_t offset = 0;
    while (true) {
        while (span < spans.size() && spans[span].byte_range.end <= offset) ++span;
        const uint32_t style = span < spans.size() && spans[span].byte_range.start <= offset ? span : no_index;
        while (box < boxes.size() && boxes[box].byte_offset == offset) {
            append(0xfffc, "\xef\xbf\xbc", style, box);
            ++box;
        }
        if (offset == text.size()) break;
        const auto scalar = decode_scalar(text.substr(offset));
        if (scalar.value == 0xfffd && scalar.bytes == 1)
            throw std::invalid_argument("invalid paragraph UTF-8");
        append(scalar.value, text.substr(offset, scalar.bytes), style, no_index);
        original += scalar.value > 0xffff ? 2 : 1;
        offset += scalar.bytes;
    }
    positions.push_back({static_cast<uint32_t>(utf8.size()), no_index, no_index});
    original_offsets.push_back(original);

    for (uint32_t start = 0; start < utf16.size();) {
        const auto pos = positions[start];
        uint32_t end = start + 1;
        if (pos.box == no_index) {
            while (end < utf16.size() && positions[end].box == no_index && positions[end].span == pos.span)
                ++end;
        }
        segments.push_back({pos.byte, positions[end].byte, start, end, pos.span, pos.box});
        start = end;
    }

    const auto graphemes = breaks(UBRK_CHARACTER, utf16);
    const auto wrap = breaks(UBRK_LINE, utf16);
    std::vector<bool> line_breaks(utf16.size() + 1);
    for (int32_t end = ubrk_next(wrap.get()); end != UBRK_DONE; end = ubrk_next(wrap.get()))
        line_breaks[end] = true;
    uint32_t start = 0;
    for (int32_t end = ubrk_next(graphemes.get()); end != UBRK_DONE; end = ubrk_next(graphemes.get())) {
        // An inline object always owns its own cell, including before an extending mark.
        do {
            uint32_t next = start + 1;
            if (positions[start].box == no_index)
                while (next < static_cast<uint32_t>(end) && positions[next].box == no_index) ++next;
            const auto pos = positions[start];
            clusters.push_back({pos.byte, positions[next].byte, start, next, pos.span, pos.box,
                                u_charDirection(utf16[start]) == U_BLOCK_SEPARATOR ||
                                    std::u16string_view(u"\v\f\u2028").find(utf16[start]) !=
                                        std::u16string_view::npos,
                                utf16[start] == u' ' || utf16[start] == u'\u200b',
                                line_breaks[start]});
            start = next;
        } while (start < static_cast<uint32_t>(end));
    }
}

const TextSpan& ParagraphInput::style(uint32_t span) const noexcept {
    static constexpr TextSpan fallback{};
    return span == no_index ? fallback : spans[span];
}

ParagraphData::ParagraphData(const ParagraphInput& input)
    : boxes(input.boxes.size()), length(input.original_offsets.back()), span_count(input.spans.size()) {}

void ParagraphData::add_cell(const ParagraphInput& input, const Cluster& cluster, float leading,
                             float trailing, float ascent, float descent) {
    const auto line = static_cast<uint32_t>(lines.size() - 1);
    const auto start = input.original_offsets[cluster.utf16_start];
    const auto end = input.original_offsets[cluster.utf16_end];
    if (cluster.box_index != no_index) {
        const auto& box = input.boxes[cluster.box_index];
        ascent = box.ascent;
        descent = box.descent;
        boxes[cluster.box_index] = {std::min(leading, trailing), lines.back().baseline - box.ascent,
                                    box.width, box.ascent + box.descent};
    }
    cells.push_back({start, end, line, leading, trailing, ascent, descent});
}

namespace {

constexpr float pango_scale = PANGO_SCALE;

int pango_units(float value) {
    return static_cast<int>(std::clamp(double{value} * pango_scale, -double{G_MAXINT}, double{G_MAXINT}));
}

auto new_pango_layout(PangoDirection direction = PANGO_DIRECTION_NEUTRAL) {
    // Both deterministic ink and Pango-native layout use this map on the text worker.
    thread_local const std::shared_ptr<PangoFontMap> fonts(pango_cairo_font_map_new(), g_object_unref);
    const std::shared_ptr<PangoContext> context(pango_font_map_create_context(fonts.get()), g_object_unref);
    pango_context_set_round_glyph_positions(context.get(), FALSE);
    if (direction != PANGO_DIRECTION_NEUTRAL) pango_context_set_base_dir(context.get(), direction);
    const std::shared_ptr<PangoLayout> layout(pango_layout_new(context.get()), g_object_unref);
    if (direction != PANGO_DIRECTION_NEUTRAL) pango_layout_set_auto_dir(layout.get(), FALSE);
    return layout;
}

PangoLayout* grapheme_outline_layout(bool rtl) {
    // An isolated neutral grapheme needs the direction resolved on its original line.
    thread_local const auto ltr_layout = new_pango_layout(PANGO_DIRECTION_LTR);
    thread_local const auto rtl_layout = new_pango_layout(PANGO_DIRECTION_RTL);
    return rtl ? rtl_layout.get() : ltr_layout.get();
}

void pango_style(PangoAttrList* attributes, const TextSpan& style, uint32_t start, uint32_t end) {
    const auto add = [&](PangoAttribute* attr) {
        attr->start_index = start;
        attr->end_index = end;
        pango_attr_list_insert(attributes, attr);
    };
    add(pango_attr_family_new(style.font_token == 4 ? "monospace" : "sans-serif"));
    add(pango_attr_size_new_absolute(pango_units(style.font_size)));
    add(pango_attr_weight_new(static_cast<PangoWeight>(style.weight)));
    if (style.italic) add(pango_attr_style_new(PANGO_STYLE_ITALIC));
    if (style.tabular_nums) add(pango_attr_font_features_new("tnum=1,kern=0"));
    if (style.strikethrough) add(pango_attr_strikethrough_new(TRUE));
}

void pango_span_marker(PangoAttrList* attributes, uint32_t span, uint32_t start, uint32_t end) {
    // The marker carries ownership through Pango's paint runs without recording any ink.
    auto* marker = pango_attr_foreground_new(span & 0xffff, span >> 16, 0);
    marker->start_index = start;
    marker->end_index = end;
    pango_attr_list_insert(attributes, marker);
}

auto outline_context() {
    const std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> surface(
        cairo_recording_surface_create(CAIRO_CONTENT_ALPHA, nullptr), cairo_surface_destroy);
    auto* cr = cairo_create(surface.get());
    cairo_font_options_t* options = cairo_font_options_create();
    cairo_font_options_set_hint_style(options, CAIRO_HINT_STYLE_NONE);
    cairo_font_options_set_hint_metrics(options, CAIRO_HINT_METRICS_OFF);
    cairo_set_font_options(cr, options);
    cairo_font_options_destroy(options);
    return std::unique_ptr<cairo_t, decltype(&cairo_destroy)>(cr, cairo_destroy);
}

void append_cairo_outline(cairo_t* cr, TextOutline& outline, float x = 0, float y = 0, float x_scale = 1) {
    const std::unique_ptr<cairo_path_t, decltype(&cairo_path_destroy)> path(cairo_copy_path(cr), cairo_path_destroy);
    if (path->status != CAIRO_STATUS_SUCCESS) throw std::runtime_error("could not capture text outline");
    cairo_new_path(cr);
    if (path->num_data <= 2) return;
    for (int i = 0; i < path->num_data; i += path->data[i].header.length) {
        const auto& header = path->data[i].header;
        TextOutlineElement element;
        switch (header.type) {
        case CAIRO_PATH_MOVE_TO: element.verb = TextOutlineVerb::Move; break;
        case CAIRO_PATH_LINE_TO: element.verb = TextOutlineVerb::Line; break;
        case CAIRO_PATH_CURVE_TO: element.verb = TextOutlineVerb::Cubic; break;
        case CAIRO_PATH_CLOSE_PATH: element.verb = TextOutlineVerb::Close; break;
        }
        for (int n = 1; n < header.length; ++n) {
            element.points[2 * (n - 1)] = x + static_cast<float>(path->data[i + n].point.x) * x_scale;
            element.points[2 * (n - 1) + 1] = y + static_cast<float>(path->data[i + n].point.y);
        }
        outline.elements.push_back(element);
    }
}

void pango_run_path(cairo_t* cr, PangoLayoutRun* run, float x, float baseline, float width, bool strike) {
    cairo_move_to(cr, x, baseline);
    pango_cairo_glyph_string_path(cr, run->item->analysis.font, run->glyphs);
    if (strike) {
        auto* metrics = pango_font_get_metrics(run->item->analysis.font, nullptr);
        cairo_rectangle(cr, x, baseline - pango_font_metrics_get_strikethrough_position(metrics) / pango_scale,
                        width, pango_font_metrics_get_strikethrough_thickness(metrics) / pango_scale);
        pango_font_metrics_unref(metrics);
    }
}

void append_split_grapheme_outlines(std::vector<TextOutline>& target_outlines, const ParagraphInput& input,
                                    const Cluster& cluster, std::span<const Segment> segments, bool rtl,
                                    float x, float baseline, float advance) {
    auto* layout = grapheme_outline_layout(rtl);
    thread_local const auto cr = outline_context();
    const std::unique_ptr<PangoAttrList, decltype(&pango_attr_list_unref)> attrs(
        pango_attr_list_new(), pango_attr_list_unref);
    std::string text;
    std::vector<uint32_t> ends;
    for (const auto& segment : segments) {
        const auto start = static_cast<uint32_t>(text.size());
        const auto from = std::max(cluster.byte_start, segment.byte_start);
        const auto to = std::min(cluster.byte_end, segment.byte_end);
        text.append(input.utf8, from, to - from);
        // CGJ prevents composition across ink boundaries and allows marks to attach to the base.
        if (to != cluster.byte_end) text += "\xcd\x8f";
        if (text.size() > INT32_MAX) throw std::length_error("grapheme is too large to shape");
        const auto end = static_cast<uint32_t>(text.size());
        ends.push_back(end);
        pango_style(attrs.get(), input.style(segment.span_index), start, end);
        pango_span_marker(attrs.get(), segment.span_index, start, end);
    }
    pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
    pango_layout_set_attributes(layout, attrs.get());
    int width = 0;
    pango_layout_get_size(layout, &width, nullptr);
    if (width <= 0) return;

    const std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)> iter(
        pango_layout_get_iter(layout), pango_layout_iter_free);
    do {
        auto* run = pango_layout_iter_get_run_readonly(iter.get());
        if (!run || !run->item->analysis.font) continue;
        const auto end = std::ranges::upper_bound(ends, static_cast<uint32_t>(run->item->offset));
        const auto span = segments[end - ends.begin()].span_index;
        PangoRectangle ink{}, logical{};
        pango_layout_iter_get_run_extents(iter.get(), &ink, &logical);
        float run_x = logical.x / pango_scale;
        // Pango can leave a zero-advance mark at a run edge when its font differs from the base.
        if (logical.width == 0 && ink.width > 0 && (ink.x >= width || ink.x + float(ink.width) <= 0))
            run_x += (width / 2.0f - (ink.x + ink.width / 2.0f)) / pango_scale;
        pango_run_path(cr.get(), run, run_x, 0, logical.width / pango_scale, input.style(span).strikethrough);
        TextOutline outline{span, {}};
        append_cairo_outline(cr.get(), outline, x, baseline, advance / (width / pango_scale));
        if (!outline.elements.empty()) target_outlines.push_back(std::move(outline));
    } while (pango_layout_iter_next_run(iter.get()));
}

} // namespace

void append_grapheme_outline(TextOutline& outline, std::string_view text, const TextSpan& style, bool rtl,
                             float x, float baseline, float advance) {
    if (advance <= 0 || text.empty()) return;
    auto* layout = grapheme_outline_layout(rtl);
    thread_local const auto cr = outline_context();
    const std::unique_ptr<PangoAttrList, decltype(&pango_attr_list_unref)> attrs(
        pango_attr_list_new(), pango_attr_list_unref);
    pango_style(attrs.get(), style, 0, static_cast<uint32_t>(text.size()));
    pango_layout_set_text(layout, text.data(), static_cast<int>(text.size()));
    pango_layout_set_attributes(layout, attrs.get());
    int width = 0;
    pango_layout_get_size(layout, &width, nullptr);
    if (width <= 0) return;
    cairo_move_to(cr.get(), 0, -pango_layout_get_baseline(layout) / pango_scale);
    pango_cairo_layout_path(cr.get(), layout);
    append_cairo_outline(cr.get(), outline, x, baseline, advance / (width / pango_scale));
}

std::shared_ptr<ParagraphData> shape_pango_paragraph(const ParagraphInput& input) {
    auto output = std::make_shared<ParagraphData>(input);
    const auto layout = new_pango_layout();
    const auto cr = outline_context();
    const std::unique_ptr<PangoAttrList, decltype(&pango_attr_list_unref)> attributes(
        pango_attr_list_new(), pango_attr_list_unref);
    const auto* text = input.utf8.data();
    pango_layout_set_text(layout.get(), text, static_cast<int>(input.utf8.size()));
    pango_layout_set_width(layout.get(), std::isfinite(input.width) ? pango_units(input.width) : -1);
    pango_layout_set_wrap(layout.get(), PANGO_WRAP_WORD_CHAR);
    for (const auto& segment : input.segments) {
        pango_style(attributes.get(), input.style(segment.span_index), segment.byte_start, segment.byte_end);
        if (segment.box_index == no_index) {
            pango_span_marker(attributes.get(), segment.span_index, segment.byte_start, segment.byte_end);
            continue;
        }
        const auto& box = input.boxes[segment.box_index];
        const PangoRectangle rect{0, -pango_units(box.ascent), pango_units(box.width),
                                   pango_units(box.ascent + box.descent)};
        const PangoRectangle empty{};
        auto* shape = pango_attr_shape_new(&empty, &rect);
        shape->start_index = segment.byte_start;
        shape->end_index = segment.byte_end;
        pango_attr_list_insert(attributes.get(), shape);
    }
    pango_layout_set_attributes(layout.get(), attributes.get());

    const std::unique_ptr<PangoLayoutIter, decltype(&pango_layout_iter_free)> iter(
        pango_layout_get_iter(layout.get()), pango_layout_iter_free);
    auto cluster = input.clusters.begin();
    auto segment = input.segments.begin();
    PangoLayoutLine* previous = nullptr;
    do {
        auto* line = pango_layout_iter_get_line_readonly(iter.get());
        const float baseline = pango_layout_iter_get_baseline(iter.get()) / pango_scale;
        if (line != previous) {
            previous = line;
            PangoRectangle rect{};
            pango_layout_iter_get_line_extents(iter.get(), nullptr, &rect);
            uint32_t start = cluster != input.clusters.end()
                ? input.original_offsets[cluster->utf16_start] : output->length;
            uint32_t end = start;
            output->lines.push_back({start, end, baseline, baseline - rect.y / pango_scale,
                std::max(0.0f, (static_cast<float>(rect.y) + rect.height) / pango_scale - baseline),
                rect.width / pango_scale});
            while (cluster != input.clusters.end() &&
                   cluster->byte_start < static_cast<uint32_t>(line->start_index + line->length)) {
                if (!cluster->newline) {
                    PangoRectangle cell{};
                    pango_layout_index_to_pos(layout.get(), cluster->byte_start, &cell);
                    output->add_cell(input, *cluster, cell.x / pango_scale,
                        (static_cast<float>(cell.x) + cell.width) / pango_scale,
                        std::max(0.0f, baseline - cell.y / pango_scale),
                        std::max(0.0f, (static_cast<float>(cell.y) + cell.height) / pango_scale - baseline));
                    output->lines.back().utf16_end = input.original_offsets[cluster->utf16_end];
                }
                ++cluster;
            }
            // Pango excludes the paragraph separator from the line byte range.
            if (cluster != input.clusters.end() && cluster->newline &&
                cluster->byte_start == static_cast<uint32_t>(line->start_index + line->length)) ++cluster;
            output->bounds.w = std::max(output->bounds.w, rect.width / pango_scale);
            output->bounds.h = (static_cast<float>(rect.y) + rect.height) / pango_scale;
        }
        auto* run = pango_layout_iter_get_run_readonly(iter.get());
        if (!run || !run->item->analysis.font) continue;
        // Runs are in visual order. Locate the logical segment independently.
        segment = std::upper_bound(input.segments.begin(), input.segments.end(), run->item->offset,
            [](int offset, const Segment& value) { return offset < static_cast<int>(value.byte_end); });
        if (segment == input.segments.end() || segment->box_index != no_index) continue;
        PangoRectangle logical{};
        pango_layout_iter_get_run_extents(iter.get(), nullptr, &logical);
        pango_run_path(cr.get(), run, logical.x / pango_scale, baseline, logical.width / pango_scale,
                       input.style(segment->span_index).strikethrough);
        TextOutline outline{segment->span_index, {}};
        append_cairo_outline(cr.get(), outline);
        if (!outline.elements.empty()) output->outlines.push_back(std::move(outline));
    } while (pango_layout_iter_next_run(iter.get()));
    output->bounds.lines = output->lines.size();
    return output;
}

} // namespace text_detail

namespace {

using text_detail::ParagraphData;
using text_detail::ParagraphInput;

struct SimClusterMetrics {
    float advance = 0;
    float ascent = 0;
    float descent = 0;
    uint32_t seg_begin = 0;
    uint32_t seg_end = 0;
    std::optional<std::vector<TextOutline>> outlines_ltr;
    std::optional<std::vector<TextOutline>> outlines_rtl;
};

std::vector<SimClusterMetrics> build_sim_cluster_metrics(const ParagraphInput& input) {
    std::vector<SimClusterMetrics> metrics;
    metrics.reserve(input.clusters.size());
    size_t seg_idx = 0;
    for (const auto& cluster : input.clusters) {
        if (cluster.box_index != text_detail::no_index) {
            const auto& box = input.boxes[cluster.box_index];
            metrics.push_back({box.width, box.ascent, box.descent, 0, 0, {}, {}});
        } else {
            const auto& style = input.style(cluster.span_index);
            const auto bytes = std::string_view(input.utf8).substr(
                cluster.byte_start, cluster.byte_end - cluster.byte_start);
            // Preserve the pinned simulator advances for each grapheme.
            const auto advance = cluster.space && bytes == " "
                ? glyph_advance(style.font_token, style.font_size)
                : SimFontMetrics::measure(bytes, style.font_token, style.font_size, infinity).w;
            while (input.segments[seg_idx].byte_end <= cluster.byte_start) ++seg_idx;
            size_t end_idx = seg_idx;
            float size = style.font_size;
            for (; end_idx < input.segments.size() && input.segments[end_idx].byte_start < cluster.byte_end; ++end_idx)
                size = std::max(size, input.style(input.segments[end_idx].span_index).font_size);
            metrics.push_back({advance, size * 0.9f, size * 0.3f,
                               static_cast<uint32_t>(seg_idx), static_cast<uint32_t>(end_idx), {}, {}});
        }
    }
    return metrics;
}

void append_translated_outlines(std::vector<TextOutline>& dst, std::span<const TextOutline> origin_outlines,
                                float x, float baseline) {
    for (const auto& src : origin_outlines) {
        TextOutline copy;
        copy.span_index = src.span_index;
        copy.elements.resize(src.elements.size());
        const auto* in = src.elements.data();
        auto* out = copy.elements.data();
        const size_t count = src.elements.size();
        for (size_t k = 0; k < count; ++k) {
            TextOutlineElement el = in[k];
            switch (el.verb) {
            case TextOutlineVerb::Move:
            case TextOutlineVerb::Line:
                el.points[0] = x + el.points[0];
                el.points[1] = baseline + el.points[1];
                break;
            case TextOutlineVerb::Cubic:
                el.points[0] = x + el.points[0];
                el.points[1] = baseline + el.points[1];
                el.points[2] = x + el.points[2];
                el.points[3] = baseline + el.points[3];
                el.points[4] = x + el.points[4];
                el.points[5] = baseline + el.points[5];
                break;
            case TextOutlineVerb::Close:
                break;
            }
            out[k] = el;
        }
        dst.push_back(std::move(copy));
    }
}

std::shared_ptr<ParagraphData> shape_sim_paragraph(const ParagraphInput& input,
                                                   std::vector<SimClusterMetrics>* cached_metrics = nullptr) {
    auto output = std::make_shared<ParagraphData>(input);
    using Bidi = std::unique_ptr<UBiDi, decltype(&ubidi_close)>;
    thread_local Bidi paragraph_bidi(ubidi_open(), ubidi_close);
    thread_local Bidi line_bidi(ubidi_open(), ubidi_close);
    if (!paragraph_bidi || !line_bidi) throw std::bad_alloc();
    if (!input.utf16.empty()) {
        UErrorCode error = U_ZERO_ERROR;
        ubidi_setPara(paragraph_bidi.get(), input.utf16.data(), static_cast<int32_t>(input.utf16.size()),
                      UBIDI_DEFAULT_LTR, nullptr, &error);
        if (U_FAILURE(error)) throw std::runtime_error("could not resolve paragraph bidi levels");
    }

    std::vector<SimClusterMetrics> local_metrics;
    auto& metrics = cached_metrics ? *cached_metrics : local_metrics;
    if (metrics.empty() && !input.clusters.empty()) {
        metrics = build_sim_cluster_metrics(input);
    }
    output->cells.reserve(input.clusters.size());
    output->outlines.reserve(input.clusters.size());

    thread_local std::vector<UBiDiLevel> levels;
    thread_local std::vector<int32_t> visual_order;
    thread_local std::vector<float> left_edges;

    const auto emit = [&](size_t first, size_t end, uint32_t end_offset, float width) {
        float ascent = 0, descent = 0;
        for (size_t i = first; i < end; ++i) {
            ascent = std::max(ascent, metrics[i].ascent);
            descent = std::max(descent, metrics[i].descent);
        }
        if (first == end) {
            const auto& style = input.style(first < input.clusters.size()
                ? input.clusters[first].span_index : text_detail::no_index);
            ascent = style.font_size * 0.9f;
            descent = style.font_size * 0.3f;
        }
        const uint32_t start_offset = first < input.clusters.size()
            ? input.original_offsets[input.clusters[first].utf16_start] : output->length;
        output->lines.push_back({start_offset, end_offset, output->bounds.h + ascent, ascent, descent, width});
        output->bounds.w = std::max(output->bounds.w, width);
        output->bounds.h += ascent + descent;
        if (first == end) return;

        const auto line_start = input.clusters[first].utf16_start;
        const auto line_end = input.clusters[end - 1].utf16_end;
        UErrorCode error = U_ZERO_ERROR;
        ubidi_setLine(paragraph_bidi.get(), line_start, line_end, line_bidi.get(), &error);
        if (U_FAILURE(error)) throw std::runtime_error("could not resolve line bidi levels");
        const size_t line_len = end - first;
        levels.resize(line_len);
        for (size_t i = first; i < end; ++i)
            levels[i - first] = ubidi_getLevelAt(line_bidi.get(), input.clusters[i].utf16_start - line_start);
        visual_order.resize(line_len);
        ubidi_reorderVisual(levels.data(), static_cast<int32_t>(line_len), visual_order.data());

        // Walk whole graphemes in visual order, then emit cells in logical order for offset queries.
        left_edges.resize(line_len);
        auto visible_end = end;
        while (visible_end > first && input.clusters[visible_end - 1].space) --visible_end;
        float x = 0;
        // The reported width excludes trailing spaces, which can sit to the left of RTL ink.
        if (visible_end != first) {
            for (const auto logical : visual_order) {
                if (first + logical < visible_end) break;
                x -= metrics[first + logical].advance;
            }
        }
        const auto baseline = output->lines.back().baseline;
        for (const auto logical : visual_order) {
            const auto i = first + logical;
            auto& m = metrics[i];
            const auto& cluster = input.clusters[i];
            left_edges[logical] = x;
            const bool rtl = (levels[logical] & 1) != 0;
            const uint32_t seg_count = m.seg_end - m.seg_begin;
            if (m.advance > 0 && seg_count > 0) {
                if (cached_metrics) {
                    auto& slot_opt = rtl ? m.outlines_rtl : m.outlines_ltr;
                    if (!slot_opt) {
                        std::vector<TextOutline> origin_outlines;
                        if (seg_count > 1) {
                            const std::span<const text_detail::Segment> seg_span(
                                input.segments.data() + m.seg_begin, seg_count);
                            text_detail::append_split_grapheme_outlines(
                                origin_outlines, input, cluster, seg_span, rtl, 0.0f, 0.0f, m.advance);
                        } else {
                            const auto& style = input.style(cluster.span_index);
                            const auto text = std::string_view(input.utf8).substr(
                                cluster.byte_start, cluster.byte_end - cluster.byte_start);
                            TextOutline outline{cluster.span_index, {}};
                            text_detail::append_grapheme_outline(outline, text, style, rtl, 0.0f, 0.0f, m.advance);
                            if (!outline.elements.empty()) origin_outlines.push_back(std::move(outline));
                        }
                        slot_opt = std::move(origin_outlines);
                    }
                    if (!slot_opt->empty()) {
                        append_translated_outlines(output->outlines, *slot_opt, x, baseline);
                    }
                } else if (seg_count > 1) {
                    const std::span<const text_detail::Segment> seg_span(
                        input.segments.data() + m.seg_begin, seg_count);
                    text_detail::append_split_grapheme_outlines(
                        output->outlines, input, cluster, seg_span, rtl, x, baseline, m.advance);
                } else {
                    const auto& style = input.style(cluster.span_index);
                    const auto text = std::string_view(input.utf8).substr(
                        cluster.byte_start, cluster.byte_end - cluster.byte_start);
                    TextOutline outline{cluster.span_index, {}};
                    text_detail::append_grapheme_outline(outline, text, style, rtl, x, baseline, m.advance);
                    if (!outline.elements.empty()) output->outlines.push_back(std::move(outline));
                }
            }
            x += m.advance;
        }
        for (size_t i = first; i < end; ++i) {
            const auto& m = metrics[i];
            const auto left = left_edges[i - first];
            const auto right = left + m.advance;
            const bool rtl = (levels[i - first] & 1) != 0;
            output->add_cell(input, input.clusters[i], rtl ? right : left, rtl ? left : right,
                             m.ascent, m.descent);
        }
    };
    const auto cluster_start = [&](size_t index) {
        return index == input.clusters.size() ? output->length
            : input.original_offsets[input.clusters[index].utf16_start];
    };
    const auto wrap = [&](size_t first, size_t end) {
        if (first == end) emit(first, end, cluster_start(end), 0);
        while (first < end) {
            float x = 0, visible = 0, break_width = 0;
            size_t cursor = first, last_break = first;
            for (; cursor < end; ++cursor) {
                const auto& cluster = input.clusters[cursor];
                if (cursor > first && cluster.break_before && visible <= input.width) {
                    last_break = cursor;
                    break_width = visible;
                }
                const float next = x + metrics[cursor].advance;
                if (cursor > first && !cluster.space && next > input.width) break;
                x = next;
                if (!cluster.space) visible = x;
            }
            const bool soft_break = cursor < end && last_break > first;
            const size_t limit = soft_break ? last_break : cursor;
            emit(first, limit, cluster_start(limit), soft_break ? break_width : visible);
            first = limit;
        }
    };
    size_t first = 0;
    for (size_t i = 0; i < input.clusters.size(); ++i) {
        if (!input.clusters[i].newline) continue;
        wrap(first, i);
        first = i + 1;
    }
    wrap(first, input.clusters.size());
    output->bounds.lines = output->lines.size();
    return output;
}

CaretMetrics make_caret_metrics(const LineMetrics& line, float x) {
    return {{x, line.baseline - line.ascent, 1, line.ascent + line.descent},
            line.baseline, line.ascent, line.descent};
}

} // namespace

ShapedParagraph::ShapedParagraph(std::shared_ptr<const ParagraphData> data) : data_(std::move(data)) {}

std::span<const LineMetrics> ShapedParagraph::lines() const noexcept { return data_->lines; }

ShapedText ShapedParagraph::bounds() const noexcept { return data_->bounds; }
std::span<const TextOutline> ShapedParagraph::outlines() const noexcept { return data_->outlines; }
size_t ShapedParagraph::span_count() const noexcept { return data_->span_count; }

TextRect ShapedParagraph::inline_box_rect(size_t index) const { return data_->boxes.at(index); }

CaretHit ShapedParagraph::hit_test(float x, float y) const {
    if (!std::isfinite(x) || !std::isfinite(y)) throw std::invalid_argument("invalid paragraph hit point");
    const auto next = std::upper_bound(data_->lines.begin(), data_->lines.end(), y,
        [](float point, const LineMetrics& line) { return point < line.baseline + line.descent; });
    const auto index = static_cast<uint32_t>(std::min<size_t>(next - data_->lines.begin(), lines().size() - 1));
    CaretHit hit{lines()[index].utf16_start, false, index};
    float distance = infinity;
    bool inside_hit = false;
    auto cell = std::lower_bound(data_->cells.begin(), data_->cells.end(), index,
        [](const auto& c, uint32_t line) { return c.line < line; });
    for (; cell != data_->cells.end() && cell->line == index; ++cell) {
        const bool trailing = std::abs(x - cell->trailing) < std::abs(x - cell->leading);
        const float current = std::abs(x - (trailing ? cell->trailing : cell->leading));
        const bool inside = x > std::min(cell->leading, cell->trailing) &&
                            x < std::max(cell->leading, cell->trailing);
        if (current > distance || (current == distance && (!inside || inside_hit))) continue;
        distance = current;
        inside_hit = inside;
        hit = {trailing ? cell->end : cell->start, cell->start == cell->end ? !trailing : trailing, index,
               static_cast<uint32_t>(cell - data_->cells.begin())};
    }
    return hit;
}

CaretMetrics ShapedParagraph::caret_metrics_for_hit(const CaretHit& hit) const {
    if (hit.cell_index < data_->cells.size()) {
        const auto& cell = data_->cells[hit.cell_index];
        const bool trailing = cell.start == cell.end ? !hit.trailing_affinity : hit.trailing_affinity;
        if (cell.line == hit.line_index && (trailing ? cell.end : cell.start) == hit.utf16_offset)
            return make_caret_metrics(lines()[cell.line], trailing ? cell.trailing : cell.leading);
    }
    return caret_metrics_on_line(hit.utf16_offset, hit.trailing_affinity, hit.line_index);
}

CaretMetrics ShapedParagraph::caret_metrics(uint32_t offset, bool trailing) const {
    return caret_metrics_on_line(offset, trailing, UINT32_MAX);
}

CaretMetrics ShapedParagraph::caret_metrics_on_line(uint32_t offset, bool trailing, uint32_t line_index) const {
    offset = std::min(offset, data_->length);
    const auto make = [&](size_t i, float x) {
        return make_caret_metrics(lines()[i], x);
    };
    // At a wrap, a boundary belongs to both lines. Search for the requested
    // edge first, then use the other edge at the ends of the paragraph.
    const auto first = std::lower_bound(data_->cells.begin(), data_->cells.end(), offset,
        [](const auto& cell, uint32_t at) { return cell.end < at; });
    const auto resolve = [&](auto begin, auto end, size_t empty_line,
                             bool at_wrap_start) -> std::optional<CaretMetrics> {
        const text_detail::ParagraphCell* other = nullptr;
        const text_detail::ParagraphCell* preferred = nullptr;
        const text_detail::ParagraphCell* box = nullptr;
        for (auto cell = begin; cell != end && cell->start <= offset; ++cell) {
            if (cell->start < offset && offset < cell->end)
                return make(cell->line, trailing ? cell->trailing : cell->leading);
            if (cell->start == cell->end) {
                if (!box || !trailing) box = &*cell;
                continue;
            }
            if ((trailing ? cell->end : cell->start) == offset) preferred = &*cell;
            else other = &*cell;
        }
        // A box starting a wrapped line shares its offset with the next glyph,
        // whose leading edge can be on the far side of an RTL run.
        if (box && (at_wrap_start || !preferred))
            return make(box->line, trailing ? box->leading : box->trailing);
        if (preferred) return make(preferred->line, trailing ? preferred->trailing : preferred->leading);
        // Empty hard lines can have a caret without a corresponding glyph.
        const auto& line = lines()[empty_line];
        if (line.utf16_start == offset && line.utf16_end == offset) return make(empty_line, 0);
        if (other) return make(other->line, trailing ? other->leading : other->trailing);
        return std::nullopt;
    };
    if (line_index < lines().size()) {
        const auto begin = std::lower_bound(first, data_->cells.end(), line_index,
            [](const auto& cell, uint32_t line) { return cell.line < line; });
        const auto end = std::upper_bound(begin, data_->cells.end(), line_index,
            [](uint32_t line, const auto& cell) { return line < cell.line; });
        const bool at_wrap_start = line_index > 0 && lines()[line_index - 1].utf16_end == offset &&
                                   lines()[line_index].utf16_start == offset;
        if (const auto caret = resolve(begin, end, line_index, at_wrap_start)) return *caret;
    }
    const auto line = std::lower_bound(data_->lines.begin(), data_->lines.end(), offset,
        [](const LineMetrics& value, uint32_t at) { return value.utf16_end < at; });
    const auto i = std::min<size_t>(line - data_->lines.begin(), lines().size() - 1);
    if (const auto caret = resolve(first, data_->cells.end(), i, false)) return *caret;
    return make(i, lines()[i].width);
}

std::vector<TextRect> ShapedParagraph::selection_rects(uint32_t start, uint32_t end) const {
    std::vector<TextRect> result;
    if (start >= end) return result;
    auto cell = std::lower_bound(data_->cells.begin(), data_->cells.end(), start,
        [](const auto& value, uint32_t at) { return value.end <= at; });
    std::vector<TextRect> line_rects;
    const auto flush = [&] {
        std::ranges::sort(line_rects, {}, &TextRect::x);
        const size_t first = result.size();
        for (const auto rect : line_rects) {
            if (result.size() > first && result.back().y == rect.y && result.back().h == rect.h &&
                rect.x <= result.back().x + result.back().w + 0.001f) {
                auto& prev = result.back();
                prev.w = std::max(prev.w, rect.x + rect.w - prev.x);
            } else {
                result.push_back(rect);
            }
        }
        line_rects.clear();
    };
    uint32_t line = 0;
    for (; cell != data_->cells.end() && cell->start < end; ++cell) {
        if (line != cell->line) flush();
        line = cell->line;
        const float width = std::abs(cell->trailing - cell->leading);
        if (width > 0)
            line_rects.push_back({std::min(cell->leading, cell->trailing), lines()[line].baseline - cell->ascent,
                                  width, cell->ascent + cell->descent});
    }
    flush();
    return result;
}

struct ShapedParagraphCache::Impl {
    struct Entry {
        uint64_t hash;
        std::string text;
        std::vector<TextSpan> spans;
        std::vector<InlineBoxSpec> boxes;
        float width;
        ShapedParagraphHandle handle;
    };

    // Width-independent paragraph segmentation, grapheme advances, and origin-normalized
    // outlines survive across max_width changes without re-running ICU break iterators or
    // per-grapheme Pango/Cairo contour extraction.
    struct SourceEntry {
        uint64_t hash;
        std::string text;
        std::vector<TextSpan> spans;
        std::vector<InlineBoxSpec> boxes;
        std::unique_ptr<ParagraphInput> input;
        std::vector<SimClusterMetrics> sim_metrics;
    };

    Impl(size_t limit, TextBackend selected) : capacity(limit), backend(selected) {}

    size_t capacity;
    TextBackend backend;
    uint64_t hits = 0, misses = 0;
    std::list<Entry> lru;
    std::unordered_multimap<uint64_t, std::list<Entry>::iterator> index;
    std::list<SourceEntry> source_lru;
    std::unordered_multimap<uint64_t, std::list<SourceEntry>::iterator> source_index;
};

ShapedParagraphCache::ShapedParagraphCache(size_t capacity, TextBackend backend)
    : impl_(std::make_unique<Impl>(capacity, backend)) {}
ShapedParagraphCache::~ShapedParagraphCache() = default;

uint64_t ShapedParagraphCache::cache_hits() const noexcept { return impl_->hits; }
uint64_t ShapedParagraphCache::cache_misses() const noexcept { return impl_->misses; }

ShapedParagraphHandle ShapedParagraphCache::shape(std::string_view text, std::span<const TextSpan> spans,
                                                 std::span<const InlineBoxSpec> boxes, float width) {
    auto& cache = *impl_;
    const auto hash = TextFingerprint::of(text).hash;
    const auto [first, last] = cache.index.equal_range(hash);
    for (auto match = first; match != last; ++match) {
        const auto entry = match->second;
        if (entry->text != text || entry->width != width || !std::ranges::equal(entry->spans, spans) ||
            !std::ranges::equal(entry->boxes, boxes)) continue;
        ++cache.hits;
        cache.lru.splice(cache.lru.begin(), cache.lru, entry);
        return entry->handle;
    }

    if (cache.capacity == 0) {
        const ParagraphInput input(text, spans, boxes, width);
        ++cache.misses;
        std::shared_ptr<ParagraphData> data;
        if (cache.backend == TextBackend::Deterministic) {
            data = shape_sim_paragraph(input);
        } else {
#if defined(__APPLE__) || defined(_WIN32)
            data = text_engine().run([&] {
                if (auto native = text_detail::shape_platform_paragraph(input)) return native;
                return text_detail::shape_pango_paragraph(input);
            });
#else
            data = text_detail::shape_pango_paragraph(input);
#endif
        }
        return ShapedParagraphHandle(new ShapedParagraph(std::move(data)));
    }

    if (std::isnan(width) || width < 0) {
        throw std::invalid_argument("invalid paragraph dimensions");
    }

    Impl::SourceEntry* source = nullptr;
    const auto [s_first, s_last] = cache.source_index.equal_range(hash);
    for (auto match = s_first; match != s_last; ++match) {
        const auto it = match->second;
        if (it->text != text || !std::ranges::equal(it->spans, spans) ||
            !std::ranges::equal(it->boxes, boxes)) continue;
        cache.source_lru.splice(cache.source_lru.begin(), cache.source_lru, it);
        source = &*it;
        break;
    }

    if (!source) {
        Impl::SourceEntry candidate{
            hash,
            std::string(text),
            {spans.begin(), spans.end()},
            {boxes.begin(), boxes.end()},
            nullptr,
            {},
        };
        candidate.input = std::make_unique<ParagraphInput>(
            candidate.text, candidate.spans, candidate.boxes, width);
        cache.source_lru.push_front(std::move(candidate));
        try {
            cache.source_index.emplace(hash, cache.source_lru.begin());
        } catch (...) {
            cache.source_lru.pop_front();
            throw;
        }
        if (cache.source_lru.size() > cache.capacity) {
            const auto evicted = std::prev(cache.source_lru.end());
            const auto [begin, end] = cache.source_index.equal_range(evicted->hash);
            for (auto it = begin; it != end; ++it) {
                if (it->second != evicted) continue;
                cache.source_index.erase(it);
                break;
            }
            cache.source_lru.pop_back();
        }
        source = &cache.source_lru.front();
    } else {
        source->input->width = width;
    }

    ++cache.misses;
    std::shared_ptr<ParagraphData> data;
    if (cache.backend == TextBackend::Deterministic) {
        data = shape_sim_paragraph(*source->input, &source->sim_metrics);
    } else {
#if defined(__APPLE__) || defined(_WIN32)
        data = text_engine().run([&] {
            if (auto native = text_detail::shape_platform_paragraph(*source->input)) return native;
            return text_detail::shape_pango_paragraph(*source->input);
        });
#else
        data = text_detail::shape_pango_paragraph(*source->input);
#endif
    }
    auto handle = ShapedParagraphHandle(new ShapedParagraph(std::move(data)));

    cache.lru.push_front({hash, std::string(text), {spans.begin(), spans.end()},
                          {boxes.begin(), boxes.end()}, width, handle});
    try {
        cache.index.emplace(hash, cache.lru.begin());
    } catch (...) {
        cache.lru.pop_front();
        throw;
    }
    if (cache.lru.size() > cache.capacity) {
        const auto evicted = std::prev(cache.lru.end());
        const auto [begin, end] = cache.index.equal_range(evicted->hash);
        for (auto it = begin; it != end; ++it) {
            if (it->second != evicted) continue;
            cache.index.erase(it);
            break;
        }
        cache.lru.pop_back();
    }
    return handle;
}

} // namespace kova::ui
