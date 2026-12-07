#include "workbench_layout.hpp"

#include "../view_backend/utf8.hpp"
#include <charconv>
#include <unordered_map>
#include <unicode/uchar.h>

namespace kova::ui {
namespace {

using namespace workbench;
using Parts = std::span<const std::string_view>;
constexpr size_t no_line = std::numeric_limits<size_t>::max();

std::vector<std::string_view> document_lines(std::string_view text) {
    if (!view_backend::detail::valid_utf8(text)) throw std::invalid_argument("invalid UTF-8 diff input");
    std::vector<std::string_view> result;
    while (!text.empty()) {
        const auto next = text.find('\n');
        const auto length = next == text.npos ? text.size() : next + 1;
        result.push_back(text.substr(0, length));
        text.remove_prefix(length);
    }
    return result;
}

struct SourceLine {
    std::string_view text;
    DiffLineEnding ending;
};

SourceLine split_line_ending(std::string_view text) {
    if (text.ends_with("\r\n")) return {text.substr(0, text.size() - 2), DiffLineEnding::CRLF};
    if (text.ends_with('\n')) return {text.substr(0, text.size() - 1), DiffLineEnding::LF};
    return {text, DiffLineEnding::None};
}

std::string_view line_ending_marker(DiffLineEnding ending) {
    switch (ending) {
    case DiffLineEnding::LF: return " [LF]";
    case DiffLineEnding::CRLF: return " [CRLF]";
    case DiffLineEnding::None: return " [No newline]";
    }
    return {};
}

struct Match {
    size_t before, after;
};

bool small_enough(Parts before, Parts after, size_t limit) {
    return (before.size() + 1) <= limit / (after.size() + 1);
}

// Exact LCS on bounded gaps, also used by the word highlighter.
template<class Emit>
void lcs(Parts before, Parts after, Emit emit) {
    const size_t stride = after.size() + 1;
    std::vector<uint32_t> lengths((before.size() + 1) * stride);
    for (size_t a = before.size(); a-- != 0;) {
        for (size_t b = after.size(); b-- != 0;) {
            const auto cell = a * stride + b;
            lengths[cell] = before[a] == after[b]
                ? 1 + lengths[cell + stride + 1] : std::max(lengths[cell + stride], lengths[cell + 1]);
        }
    }
    for (size_t a = 0, b = 0; a < before.size() && b < after.size();) {
        if (before[a] == after[b]) {
            emit(a++, b++);
        } else if (lengths[(a + 1) * stride + b] >= lengths[a * stride + b + 1]) {
            ++a;
        } else {
            ++b;
        }
    }
}

std::vector<Match> patience_anchors(Parts before, Parts after) {
    struct Occurrence { size_t old_count = 0, new_count = 0, new_index = 0; };
    std::unordered_map<std::string_view, Occurrence> occurrence;
    occurrence.reserve(before.size());
    for (const auto line : before) ++occurrence[line].old_count;
    for (size_t i = 0; i < after.size(); ++i) {
        if (const auto it = occurrence.find(after[i]); it != occurrence.end()) {
            ++it->second.new_count;
            it->second.new_index = i;
        }
    }
    std::vector<Match> candidates;
    std::vector<size_t> tails, predecessors;
    for (size_t i = 0; i < before.size(); ++i) {
        const auto& line = occurrence.at(before[i]);
        if (line.old_count != 1 || line.new_count != 1) continue;
        const auto tail = std::lower_bound(tails.begin(), tails.end(), line.new_index,
            [&](size_t index, size_t target) { return candidates[index].after < target; });
        predecessors.push_back(tail == tails.begin() ? no_line : *std::prev(tail));
        if (tail == tails.end()) tails.push_back(candidates.size());
        else *tail = candidates.size();
        candidates.push_back({i, line.new_index});
    }
    if (tails.empty()) return {};
    std::vector<Match> result(tails.size());
    size_t next = tails.back();
    for (size_t i = result.size(); i-- != 0;) {
        result[i] = candidates[next];
        next = predecessors[next];
    }
    return result;
}

struct MatchRun {
    size_t before, after, count;
};

void line_matches(Parts before, Parts after, size_t old_start, size_t new_start,
                  unsigned depth, std::vector<MatchRun>& runs) {
    const auto emit = [&](size_t a, size_t b, size_t count) {
        if (count == 0) return;
        if (!runs.empty() && runs.back().before + runs.back().count == old_start + a &&
                             runs.back().after + runs.back().count == new_start + b) {
            runs.back().count += count;
        } else {
            runs.push_back({old_start + a, new_start + b, count});
        }
    };
    size_t prefix = 0, suffix = 0;
    while (prefix < before.size() && prefix < after.size() && before[prefix] == after[prefix])
        ++prefix;
    emit(0, 0, prefix);
    auto a = before.subspan(prefix), b = after.subspan(prefix);
    while (suffix < a.size() && suffix < b.size() && a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix])
        ++suffix;
    a = a.first(a.size() - suffix);
    b = b.first(b.size() - suffix);
    if (!a.empty() && !b.empty()) {
        if (small_enough(a, b, 65'536)) {
            lcs(a, b, [&](size_t i, size_t j) { emit(prefix + i, prefix + j, 1); });
        } else if (depth < 12) {
            // Large gaps without unique anchors remain a replacement block.
            const auto anchors = patience_anchors(a, b);
            if (!anchors.empty()) {
                size_t i = 0, j = 0;
                for (const auto& anchor : anchors) {
                    line_matches(a.subspan(i, anchor.before - i), b.subspan(j, anchor.after - j),
                                 old_start + prefix + i, new_start + prefix + j, depth + 1, runs);
                    emit(prefix + anchor.before, prefix + anchor.after, 1);
                    i = anchor.before + 1;
                    j = anchor.after + 1;
                }
                line_matches(a.subspan(i), b.subspan(j), old_start + prefix + i, new_start + prefix + j,
                             depth + 1, runs);
            }
        }
    }
    emit(before.size() - suffix, after.size() - suffix, suffix);
}

struct EditBlock {
    WorkbenchRange before, after;
};

std::vector<EditBlock> edit_blocks(Parts before, Parts after) {
    std::vector<MatchRun> runs;
    line_matches(before, after, 0, 0, 0, runs);
    runs.push_back({before.size(), after.size(), 0});
    std::vector<EditBlock> edits;
    size_t a = 0, b = 0;
    for (const auto& match : runs) {
        if (match.before != a || match.after != b)
            edits.push_back({{a, match.before}, {b, match.after}});
        a = match.before + match.count;
        b = match.after + match.count;
    }
    return edits;
}

enum class WordClass { Word, Space, Punctuation };

WordClass word_class(std::string_view text, size_t& offset) {
    const auto lead = uint8_t(text[offset++]);
    UChar32 scalar = lead;
    if (lead >= 0x80) {
        const int count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        scalar &= 0x7f >> (count + 1);
        for (int i = 0; i < count; ++i) scalar = (scalar << 6) | (uint8_t(text[offset++]) & 0x3f);
    }
    const auto type = u_charType(scalar);
    if (u_isUWhiteSpace(scalar)) return WordClass::Space;
    if (scalar == '_' || u_isalnum(scalar) || type == U_NON_SPACING_MARK ||
        type == U_COMBINING_SPACING_MARK || type == U_ENCLOSING_MARK) return WordClass::Word;
    return WordClass::Punctuation;
}

std::vector<std::string_view> words(std::string_view text) {
    std::vector<std::string_view> result;
    WordClass previous = WordClass::Punctuation;
    for (size_t start = 0, end = 0; end < text.size();) {
        start = end;
        const auto type = word_class(text, end);
        if (start != 0 && type == previous && type != WordClass::Punctuation) {
            const auto last = result.back();
            result.back() = {last.data(), last.size() + end - start};
        } else {
            result.push_back(text.substr(start, end - start));
        }
        previous = type;
    }
    return result;
}

using WordChanges = std::pair<std::vector<TextRange>, std::vector<TextRange>>;

WordChanges word_changes(std::string_view old_text, std::string_view new_text) {
    if (old_text == new_text) return {};
    const auto old_words = words(old_text), new_words = words(new_text);
    Parts a = old_words, b = new_words;
    while (!a.empty() && !b.empty() && a.front() == b.front()) {
        a = a.subspan(1);
        b = b.subspan(1);
    }
    while (!a.empty() && !b.empty() && a.back() == b.back()) {
        a = a.first(a.size() - 1);
        b = b.first(b.size() - 1);
    }
    WordChanges result;
    size_t old_next = 0, new_next = 0;
    const auto append = [](std::vector<TextRange>& changed, std::string_view text,
                           Parts tokens, size_t begin, size_t end) {
        if (begin == end) return;
        const auto first = tokens[begin], last = tokens[end - 1];
        changed.push_back({size_t(first.data() - text.data()),
                           size_t(last.data() - text.data()) + last.size()});
    };
    const auto gap = [&](size_t i, size_t j) {
        append(result.first, old_text, a, old_next, i);
        append(result.second, new_text, b, new_next, j);
        old_next = i + 1;
        new_next = j + 1;
    };
    if (!a.empty() && !b.empty() && small_enough(a, b, 4096)) lcs(a, b, gap);
    gap(a.size(), b.size());
    return result;
}

std::pair<TextRange, TextRange> long_line_change(std::string_view before, std::string_view after) {
    // Long lines get a single changed range between their common prefix and suffix.
    const auto match = std::mismatch(before.begin(), before.end(), after.begin(), after.end()).first;
    size_t start = match - before.begin();
    const auto boundary = [](std::string_view text, size_t byte) {
        return byte == text.size() || glyph_columns(text[byte]) != 0;
    };
    while (start && (!boundary(before, start) || !boundary(after, start))) --start;
    size_t a = before.size(), b = after.size();
    while (a > start && b > start && before[a - 1] == after[b - 1]) {
        --a;
        --b;
    }
    while (!boundary(before, a) || !boundary(after, b)) {
        ++a;
        ++b;
    }
    return {{start, a}, {start, b}};
}

struct LineColumns {
    std::vector<TextPosition> checkpoints{{0, 0}};

    explicit LineColumns(std::string_view line) {
        size_t column = 0;
        for (size_t byte = 0; byte < line.size(); ++byte) {
            const auto width = glyph_columns(line[byte]);
            if (width && byte - checkpoints.back().byte >= 512) checkpoints.push_back({byte, column});
            column += width;
        }
        checkpoints.push_back({line.size(), column});
    }

    TextPosition position(std::string_view line, size_t target) const {
        const auto point = std::prev(std::ranges::upper_bound(checkpoints, target, {}, &TextPosition::column));
        const auto local = position_at_column(line.substr(point->byte), target - point->column);
        return {point->byte + local.byte, point->column + local.column};
    }
};

using LongLines = std::unordered_map<size_t, LineColumns>;

LongLines index_long_lines(Parts lines) {
    LongLines result;
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto text = split_line_ending(lines[i]).text;
        if (text.size() > inline_text_bytes) result.try_emplace(i, text);
    }
    return result;
}

struct IndexedRow {
    DiffRowKind kind;
    size_t hunk;
    size_t before = no_line, after = no_line;
    size_t other_projection = 0;
};

std::string format_range(WorkbenchRange range) {
    return std::to_string(range.begin + (range.size() != 0)) + "," + std::to_string(range.size());
}

} // namespace

struct DiffModel::Impl {
    const std::string before, after;
    const std::vector<std::string_view> old_lines, new_lines;
    const LongLines old_columns, new_columns;
    std::unordered_map<size_t, std::pair<TextRange, TextRange>> long_changes;
    std::vector<DiffHunk> hunks;
    std::vector<std::string> headings;
    std::vector<IndexedRow> unified, split;

    Impl(std::string_view old_text, std::string_view new_text, size_t context)
        : before(old_text), after(new_text), old_lines(document_lines(before)), new_lines(document_lines(after)),
          old_columns(index_long_lines(old_lines)), new_columns(index_long_lines(new_lines)) {
        const auto edits = edit_blocks(old_lines, new_lines);
        for (size_t i = 0; i < edits.size();) {
            size_t end = i + 1;
            while (end < edits.size()) {
                const auto gap = edits[end].before.begin - edits[end - 1].before.end;
                if (gap > context && gap - context > context) break;
                ++end;
            }
            add_hunk(std::span(edits).subspan(i, end - i), context);
            i = end;
        }
    }

    void add_hunk(std::span<const EditBlock> edits, size_t context);
    const std::vector<IndexedRow>& projection(DiffMode mode) const {
        return mode == DiffMode::Unified ? unified : split;
    }
};

void DiffModel::Impl::add_hunk(std::span<const EditBlock> edits, size_t context) {
    const auto& first = edits.front();
    const auto& last = edits.back();
    const auto prefix = std::min({context, first.before.begin, first.after.begin});
    const auto suffix = std::min({context, old_lines.size() - last.before.end, new_lines.size() - last.after.end});
    DiffHunk hunk{{first.before.begin - prefix, last.before.end + suffix},
                  {first.after.begin - prefix, last.after.end + suffix},
                  {unified.size(), 0}, {split.size(), 0}};
    const auto id = hunks.size();
    headings.push_back("@@ -" + format_range(hunk.before) + " +" + format_range(hunk.after) + " @@");
    const auto both = [&](DiffRowKind kind, size_t a = no_line, size_t b = no_line) {
        split.push_back({kind, id, a, b, unified.size()});
        unified.push_back({kind, id, a, b, split.size() - 1});
    };
    both(DiffRowKind::HunkHeader);
    size_t a = hunk.before.begin, b = hunk.after.begin;
    for (const auto& edit : edits) {
        while (a < edit.before.begin) both(DiffRowKind::Context, a++, b++);
        const auto old_count = edit.before.size(), new_count = edit.after.size();
        const auto unified_start = unified.size(), split_start = split.size();
        for (size_t i = 0; i < old_count; ++i)
            unified.push_back({DiffRowKind::Removed, id, a + i, i < new_count ? b + i : no_line, split_start + i});
        for (size_t i = 0; i < new_count; ++i)
            unified.push_back({DiffRowKind::Added, id, i < old_count ? a + i : no_line, b + i, split_start + i});
        for (size_t i = 0; i < std::max(old_count, new_count); ++i) {
            const auto kind = i >= old_count ? DiffRowKind::Added
                : i >= new_count ? DiffRowKind::Removed : DiffRowKind::Modified;
            // Use the before line when both sides exist, otherwise use the after line.
            const auto unified_index = unified_start + i + (i < old_count ? 0 : old_count);
            split.push_back({kind, id, i < old_count ? a + i : no_line,
                             i < new_count ? b + i : no_line, unified_index});
            if (kind == DiffRowKind::Modified &&
                (old_columns.contains(a + i) || new_columns.contains(b + i))) {
                const auto old_text = split_line_ending(old_lines[a + i]).text;
                const auto new_text = split_line_ending(new_lines[b + i]).text;
                long_changes.emplace(a + i, long_line_change(old_text, new_text));
            }
        }
        a = edit.before.end;
        b = edit.after.end;
    }
    while (a < hunk.before.end) both(DiffRowKind::Context, a++, b++);
    hunk.unified.end = unified.size();
    hunk.side_by_side.end = split.size();
    hunks.push_back(hunk);
}

DiffModel::DiffModel(std::string_view before, std::string_view after, size_t context)
    : impl_(std::make_shared<Impl>(before, after, context)) {}

std::span<const DiffHunk> DiffModel::hunks() const noexcept { return impl_->hunks; }

size_t DiffModel::row_count(DiffMode mode) const noexcept { return impl_->projection(mode).size(); }

size_t DiffModel::row_in_other_mode(DiffMode mode, size_t index) const {
    return impl_->projection(mode).at(index).other_projection;
}

DiffRow DiffModel::row(DiffMode mode, size_t index) const {
    const auto& entry = impl_->projection(mode).at(index);
    DiffRow result{entry.kind, entry.hunk, {}, {}, {}};
    if (entry.kind == DiffRowKind::HunkHeader) {
        result.heading = impl_->headings[entry.hunk];
        return result;
    }
    const bool has_before = entry.before != no_line, has_after = entry.after != no_line;
    const auto before = split_line_ending(has_before ? impl_->old_lines[entry.before] : std::string_view{});
    const auto after = split_line_ending(has_after ? impl_->new_lines[entry.after] : std::string_view{});
    const bool paired = has_before && has_after;
    const bool ending_changed = paired && before.ending != after.ending;
    WordChanges spans;
    if (paired && entry.kind != DiffRowKind::Context) {
        if (const auto change = impl_->long_changes.find(entry.before); change != impl_->long_changes.end()) {
            const auto [old_range, new_range] = change->second;
            if (old_range.begin != old_range.end) spans.first.push_back(old_range);
            if (new_range.begin != new_range.end) spans.second.push_back(new_range);
        } else {
            spans = word_changes(before.text, after.text);
        }
    }
    if (has_before && (mode == DiffMode::SideBySide || entry.kind != DiffRowKind::Added))
        result.before = DiffLine{entry.before + 1, before.text, std::move(spans.first), before.ending,
                                 ending_changed || (!paired && before.ending == DiffLineEnding::None)};
    if (has_after && (mode == DiffMode::SideBySide || entry.kind != DiffRowKind::Removed))
        result.after = DiffLine{entry.after + 1, after.text, std::move(spans.second), after.ending,
                                ending_changed || (!paired && after.ending == DiffLineEnding::None)};
    return result;
}

namespace {
constexpr uint32_t fg = 0x172033ff, gutter_fg = 0x526078ff;
constexpr uint32_t add_bg = 0xe7f8edff, add_word = 0xb8edc8ff;
constexpr uint32_t remove_bg = 0xffececff, remove_word = 0xffbfc4ff;

struct DiffPane {
    NodeId node = kNoNode, numbers = kNoNode, content = kNoNode, text_node = kNoNode;
    WorkbenchRange columns;
    size_t first_column = 0;
};

struct MountedDiffRow {
    NodeId node;
    DiffPane left, right;
    std::optional<size_t> index;
    DiffRow row{};
};

}

struct DiffView::Impl {
    SimWindow& window;
    Viewport viewport;
    DiffModel model;
    DiffMode mode;
    float height, font_size, mono_advance;
    double x = 0, y = 0;
    NodeId root = kNoNode;
    WorkbenchRange visible;
    std::optional<size_t> unified_anchor;
    std::vector<MountedDiffRow> mounted;
    std::string line_buf;
    std::string gutter_buf;
    std::vector<TextSpanRun> spans_buf;

    Impl(SimWindow& window, Viewport viewport, DiffModel model, DiffMode mode, float height)
        : window(window), viewport(viewport), model(std::move(model)), mode(mode), height(height),
          font_size(std::min(14.0f, height * 0.75f)), mono_advance(mono_column_advance(font_size)) {}
    ~Impl() { unmount(window, root); }

    void render();
    void invalidate_rows() {
        for (auto& row : mounted) row.index.reset();
    }
    void render_pane(NodeId row, DiffPane& pane, float width, bool rebind,
                     const DiffLine* line, const LineColumns* index,
                     uint32_t background, uint32_t emphasis, std::string_view mark,
                     std::string_view heading = {}, std::optional<size_t> previous = {});
    void render_spans(DiffPane& pane, const DiffLine* line, std::string_view heading,
                      const LineColumns* index, WorkbenchRange columns, uint32_t emphasis);
};

DiffView::DiffView(SimWindow& window, NodeId parent, Viewport viewport,
                   DiffModel model, DiffMode mode, float line_height)
    : impl_(std::make_unique<Impl>(window, viewport, std::move(model), mode, line_height)) {
    validate_viewport(viewport);
    validate_extent(line_height);
    auto& view = *impl_;
    view.root = mount(window, parent, PrimitiveKind::Scroll, Role::List, box(viewport.w, viewport.h), {}, "Diff");
    window.on(view.root, EventKind::Scroll, [this](SimWindow&, const SimEvent& event) {
        scroll_to(impl_->y + event.dy, impl_->x + event.dx);
    });
    view.render();
}

DiffView::~DiffView() = default;

void DiffView::Impl::render_pane(NodeId row, DiffPane& pane, float width, bool rebind,
                                const DiffLine* line, const LineColumns* index,
                                uint32_t background, uint32_t emphasis, std::string_view mark,
                                std::string_view heading, std::optional<size_t> previous) {
    auto style = box(width, height, Direction::Row);
    style.paint.bg = background;
    if (!pane.node) {
        pane.node = mount(window, row, PrimitiveKind::View, Role::Group, style);
        pane.numbers = mount(window, pane.node, PrimitiveKind::Text, Role::Text, {});
        pane.content = mount(window, pane.node, PrimitiveKind::Scroll, Role::Group, {});
        pane.text_node = mount(window, pane.content, PrimitiveKind::Text, Role::Text, {});
    }
    patch(window, pane.node, style);
    const float gutter_width = heading.empty()
        ? std::min(width, previous ? 130.0f : 78.0f) : 0;
    auto number_style = box(gutter_width, height);
    number_style.font_size = font_size;
    number_style.font_token = static_cast<uint32_t>(FontToken::TabularNums);
    number_style.paint.color = gutter_fg;
    patch(window, pane.numbers, number_style);
    if (rebind) {
        gutter_buf.clear();
        if (line) {
            char digits[24];
            if (previous) {
                const auto r = std::to_chars(digits, digits + sizeof(digits), *previous);
                gutter_buf.append(digits, static_cast<size_t>(r.ptr - digits));
                gutter_buf.append("   ", 3);
            }
            gutter_buf.append(mark);
            const auto r = std::to_chars(digits, digits + sizeof(digits), line->number);
            gutter_buf.append(digits, static_cast<size_t>(r.ptr - digits));
        }
        window.set_text(pane.numbers, gutter_buf);
    }
    auto content_style = box(width - gutter_width, height, Direction::Row);
    const auto columns = index ? text_window(x, content_style.width, mono_advance) : WorkbenchRange{};
    if (rebind || pane.columns != columns) render_spans(pane, line, heading, index, columns, emphasis);
    content_style.composite.scroll_x = heading.empty()
        ? static_cast<float>(x - double(pane.first_column) * mono_advance) : 0;
    patch(window, pane.content, content_style);
}

void DiffView::Impl::render_spans(DiffPane& pane, const DiffLine* line, std::string_view heading,
                                 const LineColumns* index, WorkbenchRange columns, uint32_t emphasis) {
    const auto text = line ? line->text : heading;
    const auto first = index ? index->position(text, columns.begin) : TextPosition{0, 0};
    const auto end = index ? index->position(text, columns.end).byte : text.size();
    line_buf.clear();
    spans_buf.clear();
    line_buf.append(text.substr(first.byte, end - first.byte));
    if (line && emphasis != 0) {
        for (const auto& change : line->changed_words) {
            const auto start = std::clamp(change.begin, first.byte, end);
            const auto stop = std::clamp(change.end, first.byte, end);
            if (stop > start) {
                spans_buf.push_back(TextSpanRun{
                    static_cast<uint32_t>(start - first.byte),
                    static_cast<uint32_t>(stop - first.byte),
                    0,
                    emphasis,
                    0,
                });
            }
        }
    }
    if (line && line->show_ending && end == text.size()) {
        const auto marker = line_ending_marker(line->ending);
        if (!marker.empty()) {
            const uint32_t begin = static_cast<uint32_t>(line_buf.size());
            line_buf.append(marker);
            if (emphasis != 0) {
                spans_buf.push_back(TextSpanRun{
                    begin,
                    static_cast<uint32_t>(line_buf.size()),
                    0,
                    emphasis,
                    0,
                });
            }
        }
    }
    const double width = line_buf.empty() ? 0.0
        : (index ? double(text_columns(line_buf)) * mono_advance
                 : double(window.measure_text(line_buf, FontToken::Mono, font_size,
                                              std::numeric_limits<float>::infinity()).w) + 0.001);
    auto span_style = box(static_cast<float>(width), height);
    span_style.font_token = static_cast<uint32_t>(FontToken::Mono);
    span_style.font_size = font_size;
    span_style.paint.color = fg;
    span_style.paint.bg = 0;
    patch(window, pane.text_node, span_style);
    window.set_text(pane.text_node, line_buf);
    window.set_text_spans(pane.text_node, spans_buf);
    pane.columns = columns;
    pane.first_column = first.column;
}

void DiffView::Impl::render() {
    const auto total = model.row_count(mode);
    y = scroll_offset(y, double(total) * height, viewport.h);
    x = std::isnan(x) ? 0.0 : std::clamp(x, 0.0, double(std::numeric_limits<float>::max()));
    const auto previous_visible = visible;
    visible = fixed_window(total, height, y, viewport.h);
    auto style = box(viewport.w, viewport.h);
    style.composite.scroll_y = visible.size() ? static_cast<float>(y - double(visible.begin) * height) : 0;
    patch(window, root, style);
    const auto row_style = box(viewport.w, height, Direction::Row);
    while (mounted.size() < visible.size())
        mounted.push_back({mount(window, root, PrimitiveKind::View, Role::Row, row_style), {}, {}, {}});
    const bool reordered = align_rows(mounted, previous_visible, visible);
    while (mounted.size() > visible.size()) {
        window.remove_node(mounted.back().node);
        mounted.pop_back();
    }
    const auto lookup = [](const LongLines& lines, const DiffLine* line) -> const LineColumns* {
        if (!line || line->text.size() <= inline_text_bytes) return nullptr;
        return &lines.at(line->number - 1);
    };
    for (size_t i = 0; i < visible.size(); ++i) {
        auto& m = mounted[i];
        patch(window, m.node, row_style);
        const auto index = visible.begin + i;
        const bool rebind = m.index != index;
        if (rebind) m.row = model.row(mode, index);
        const auto& row = m.row;
        const auto* before = row.before ? &*row.before : nullptr;
        const auto* after = row.after ? &*row.after : nullptr;
        const auto* old_columns = lookup(model.impl_->old_columns, before);
        const auto* new_columns = lookup(model.impl_->new_columns, after);
        const bool heading = row.kind == DiffRowKind::HunkHeader;
        const bool paired = !heading && mode == DiffMode::SideBySide;
        if (!paired && m.right.node) {
            window.remove_node(m.right.node);
            m.right = {};
        }
        if (heading) {
            render_pane(m.node, m.left, viewport.w, rebind, nullptr, nullptr, 0xe2e8f0ff, 0, {}, row.heading);
        } else if (paired) {
            const auto half = viewport.w / 2;
            const bool changed = row.kind != DiffRowKind::Context;
            render_pane(m.node, m.left, half, rebind, before, old_columns, changed && before ? remove_bg : 0, remove_word, {});
            render_pane(m.node, m.right, viewport.w - half, rebind, after, new_columns, changed && after ? add_bg : 0, add_word, {});
        } else {
            const bool removed = row.kind == DiffRowKind::Removed, added = row.kind == DiffRowKind::Added;
            const auto previous = before && after ? std::optional<size_t>{before->number} : std::nullopt;
            render_pane(m.node, m.left, viewport.w, rebind, after ? after : before, after ? new_columns : old_columns,
                        removed ? remove_bg : added ? add_bg : 0, removed ? remove_word : add_word,
                        removed ? "- " : added ? "+ " : "  ", {}, previous);
        }
        m.index = index;
    }
    if (reordered) order_rows(window, root, mounted);
}

void DiffView::resize(Viewport viewport) {
    validate_viewport(viewport);
    impl_->viewport = viewport;
    impl_->render();
}

void DiffView::set_model(DiffModel model) {
    impl_->invalidate_rows();
    impl_->unified_anchor.reset();
    impl_->model = std::move(model);
    impl_->render();
}

void DiffView::set_mode(DiffMode mode) {
    auto& v = *impl_;
    if (v.mode == mode) return;
    if (v.visible.begin < v.model.row_count(v.mode)) {
        auto row = v.model.row_in_other_mode(v.mode, v.visible.begin);
        if (v.mode == DiffMode::Unified) {
            v.unified_anchor = v.visible.begin;
        } else if (v.unified_anchor &&
                   v.model.row_in_other_mode(DiffMode::Unified, *v.unified_anchor) == v.visible.begin) {
            // A paired row can represent both an added and a removed unified row.
            row = *v.unified_anchor;
        }
        const auto offset = v.y - double(v.visible.begin) * v.height;
        v.y = double(row) * v.height + offset;
    }
    v.mode = mode;
    v.invalidate_rows();
    v.render();
}

void DiffView::scroll_to(double y, double x) {
    impl_->y = y;
    impl_->x = x;
    impl_->render();
}

DiffMode DiffView::mode() const noexcept { return impl_->mode; }
WorkbenchRange DiffView::visible_rows() const noexcept { return impl_->visible; }
NodeId DiffView::node() const noexcept { return impl_->root; }

} // namespace kova::ui
