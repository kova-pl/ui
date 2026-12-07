#include "workbench_layout.hpp"

#include "../view_backend/utf8.hpp"

#include <charconv>

namespace kova::ui {
namespace {
using namespace workbench;
using view_backend::detail::valid_utf8;

bool utf8_boundary(std::string_view text, size_t offset) {
    return offset == text.size() || (offset < text.size() && (uint8_t(text[offset]) & 0xc0) != 0x80);
}

constexpr size_t chunk_bytes = 2048;

struct Chunk {
    using Ptr = std::unique_ptr<Chunk>;
    std::string text;
    std::vector<size_t> line_breaks;
    uint64_t priority;
    Ptr left, right;
    size_t bytes, breaks, columns = 0, own_columns = 0;

    Chunk(std::string_view content, uint64_t priority)
        : text(content), priority(priority), bytes(content.size()), breaks(0) {
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\n') line_breaks.push_back(i);
            own_columns += glyph_columns(text[i]);
        }
        breaks = line_breaks.size();
        columns = own_columns;
    }
    static size_t size(const Ptr& node) { return node ? node->bytes : 0; }
    static size_t lines(const Ptr& node) { return node ? node->breaks : 0; }
    static size_t width(const Ptr& node) { return node ? node->columns : 0; }

    void update() {
        bytes = text.size() + size(left) + size(right);
        breaks = line_breaks.size() + lines(left) + lines(right);
        columns = own_columns + width(left) + width(right);
    }
};

using Chunks = Chunk::Ptr;

Chunks join(Chunks a, Chunks b) {
    if (!a) return b;
    if (!b) return a;
    if (a->priority >= b->priority) {
        a->right = join(std::move(a->right), std::move(b));
        a->update();
        return a;
    }
    b->left = join(std::move(a), std::move(b->left));
    b->update();
    return b;
}

// Keep the prefix in tree and return the suffix. Allocate new boundary
// chunks before detaching any nodes so allocation failure preserves the tree.
Chunks cut(Chunks& tree, size_t offset) {
    if (!offset) return std::move(tree);
    if (offset == Chunk::size(tree)) return {};
    const auto left = Chunk::size(tree->left);
    const auto end = left + tree->text.size();
    if (offset < left) {
        auto suffix = cut(tree->left, offset);
        suffix.swap(tree->left);
        tree->update();
        tree.swap(suffix);
        return suffix;
    }
    if (offset > end) {
        auto suffix = cut(tree->right, offset - end);
        tree->update();
        return suffix;
    }
    if (offset == left) {
        auto suffix = std::move(tree);
        tree = std::move(suffix->left);
        suffix->update();
        return suffix;
    }
    if (offset == end) {
        auto suffix = std::move(tree->right);
        tree->update();
        return suffix;
    }
    const auto text = std::string_view(tree->text);
    auto before = std::make_unique<Chunk>(text.substr(0, offset - left), tree->priority);
    auto after = std::make_unique<Chunk>(text.substr(offset - left), tree->priority);
    before->left = std::move(tree->left);
    after->right = std::move(tree->right);
    before->update();
    after->update();
    tree = std::move(before);
    return after;
}

void append_slice(const Chunks& tree, size_t start, size_t end, std::string& out) {
    if (start == end) return;
    const auto left = Chunk::size(tree->left);
    const auto own_end = left + tree->text.size();
    if (start < left) append_slice(tree->left, start, std::min(end, left), out);
    if (start < own_end && end > left)
        out.append(tree->text, std::max(start, left) - left, std::min(end, own_end) - std::max(start, left));
    if (end > own_end) append_slice(tree->right, std::max(start, own_end) - own_end, end - own_end, out);
}

char byte_at(const Chunks& tree, size_t offset) {
    for (auto* chunk = tree.get();;) {
        const auto left = Chunk::size(chunk->left);
        if (offset < left) {
            chunk = chunk->left.get();
        } else {
            offset -= left;
            if (offset < chunk->text.size()) return chunk->text[offset];
            offset -= chunk->text.size();
            chunk = chunk->right.get();
        }
    }
}

size_t column_at(const Chunks& tree, size_t byte) {
    size_t column = 0;
    for (auto* chunk = tree.get(); chunk && byte;) {
        const auto left = Chunk::size(chunk->left);
        if (byte < left) {
            chunk = chunk->left.get();
            continue;
        }
        column += Chunk::width(chunk->left);
        byte -= left;
        if (byte < chunk->text.size()) {
            column += text_columns(std::string_view(chunk->text).substr(0, byte));
            break;
        }
        column += chunk->own_columns;
        byte -= chunk->text.size();
        chunk = chunk->right.get();
    }
    return column;
}

TextPosition position_at_column(const Chunks& tree, size_t target) {
    size_t byte = 0, column = 0;
    for (auto* chunk = tree.get(); chunk;) {
        const auto left = Chunk::width(chunk->left);
        if (target - column < left) {
            chunk = chunk->left.get();
            continue;
        }
        byte += Chunk::size(chunk->left);
        column += left;
        if (target - column < chunk->own_columns) {
            const auto local = workbench::position_at_column(chunk->text, target - column);
            return {byte + local.byte, column + local.column};
        }
        byte += chunk->text.size();
        column += chunk->own_columns;
        chunk = chunk->right.get();
    }
    return {byte, column};
}
}

struct TextRope::Impl {
    Chunks root;
    uint64_t sequence = 0;

    uint64_t priority() {
        // SplitMix64 keeps priorities independent of edit locality.
        uint64_t value = (sequence += 0x9e3779b97f4a7c15ULL);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    }

    Chunks build(std::string_view text) {
        Chunks result;
        while (!text.empty()) {
            auto length = std::min(text.size(), chunk_bytes);
            while (!utf8_boundary(text, length)) --length;
            auto chunk = std::make_unique<Chunk>(text.substr(0, length), priority());
            result = join(std::move(result), std::move(chunk));
            text.remove_prefix(length);
        }
        return result;
    }
};

TextRope::TextRope(std::string_view text) : impl_(std::make_unique<Impl>()) {
    if (!valid_utf8(text)) throw std::invalid_argument("invalid UTF-8 document");
    impl_->root = impl_->build(text);
}

TextRope::~TextRope() = default;
size_t TextRope::size() const noexcept { return Chunk::size(impl_->root); }
size_t TextRope::line_count() const noexcept { return Chunk::lines(impl_->root) + 1; }

size_t TextRope::line_start(size_t line) const {
    if (line == 0) return 0;
    if (line >= line_count()) throw std::out_of_range("document line");
    size_t offset = 0;
    for (auto* chunk = impl_->root.get();;) {
        const auto left = Chunk::lines(chunk->left);
        if (line <= left) {
            chunk = chunk->left.get();
        } else {
            line -= left;
            offset += Chunk::size(chunk->left);
            if (line <= chunk->line_breaks.size()) return offset + chunk->line_breaks[line - 1] + 1;
            line -= chunk->line_breaks.size();
            offset += chunk->text.size();
            chunk = chunk->right.get();
        }
    }
}

size_t TextRope::line_at(size_t offset) const {
    if (offset > size()) throw std::out_of_range("document offset");
    size_t line = 0;
    for (auto* chunk = impl_->root.get(); chunk;) {
        const auto left = Chunk::size(chunk->left);
        if (offset < left) {
            chunk = chunk->left.get();
        } else {
            offset -= left;
            line += Chunk::lines(chunk->left);
            if (offset <= chunk->text.size()) {
                line += std::lower_bound(chunk->line_breaks.begin(), chunk->line_breaks.end(), offset)
                        - chunk->line_breaks.begin();
                break;
            }
            offset -= chunk->text.size();
            line += chunk->line_breaks.size();
            chunk = chunk->right.get();
        }
    }
    return line;
}

bool TextRope::is_boundary(size_t offset) const {
    return offset == size() || (offset < size() && (uint8_t(byte_at(impl_->root, offset)) & 0xc0) != 0x80);
}

std::string TextRope::slice(TextRange range) const {
    if (range.end < range.begin || range.end > size()) throw std::out_of_range("document range");
    std::string out;
    out.reserve(range.end - range.begin);
    append_slice(impl_->root, range.begin, range.end, out);
    return out;
}

std::string TextRope::line(size_t line) const {
    const auto start = line_start(line);
    const bool terminated = line + 1 < line_count();
    auto text = slice({start, terminated ? line_start(line + 1) - 1 : size()});
    if (terminated && text.ends_with('\r')) text.pop_back();
    return text;
}

bool TextRope::replace(TextRange range, std::string_view text) {
    if (range.end < range.begin || !is_boundary(range.begin) || !is_boundary(range.end) ||
        !valid_utf8(text)) return false;
    if (text.size() > std::numeric_limits<size_t>::max() - (size() - (range.end - range.begin)))
        return false;
    auto replacement = impl_->build(text);
    auto& root = impl_->root;
    auto suffix = cut(root, range.end);
    try {
        auto removed = cut(root, range.begin);
        root = join(join(std::move(root), std::move(replacement)), std::move(suffix));
    } catch (...) {
        root = join(std::move(root), std::move(suffix));
        throw;
    }
    return true;
}

TextRange EditorSelection::range() const noexcept { return {std::min(anchor, cursor), std::max(anchor, cursor)}; }

namespace {
constexpr float gutter_padding = 12;
constexpr uint32_t editor_text = 0x172033ff, gutter_text = 0x526078ff;
constexpr uint32_t selected_bg = 0xcfe3ffff, preedit_bg = 0xe9ddffff;

struct EditorLine {
    NodeId node, gutter, body, caret, content;
    std::optional<size_t> index;
    bool horizontal_window = false;
    WorkbenchRange columns;
    size_t first_column = 0;
};

struct Preedit {
    TextRange range;
    std::unique_ptr<TextRope> text;
    size_t caret = 0;
};

struct LinePiece {
    const Chunks* tree;
    TextRange bytes;
};

// A displayed line can splice in composition text without copying either
// offscreen side of the original line.
struct DisplayLine {
    std::span<const LinePiece> pieces;

    TextPosition position(size_t target) const {
        size_t byte = 0, column = 0;
        for (const auto& piece : pieces) {
            const auto first = column_at(*piece.tree, piece.bytes.begin);
            const auto width = column_at(*piece.tree, piece.bytes.end) - first;
            if (target - column < width) {
                const auto p = position_at_column(*piece.tree, first + (target - column));
                return {byte + p.byte - piece.bytes.begin, column + p.column - first};
            }
            byte += piece.bytes.end - piece.bytes.begin;
            column += width;
        }
        return {byte, column};
    }

    std::string slice(size_t begin, size_t end) const {
        std::string result;
        result.reserve(end - begin);
        size_t offset = 0;
        for (const auto& piece : pieces) {
            const auto length = piece.bytes.end - piece.bytes.begin;
            const auto first = std::clamp(begin, offset, offset + length) - offset + piece.bytes.begin;
            const auto last = std::clamp(end, offset, offset + length) - offset + piece.bytes.begin;
            append_slice(*piece.tree, first, last, result);
            offset += length;
        }
        return result;
    }
};

float fitted_font(float line_height) { return std::min(14.0f, line_height * 0.75f); }
}

struct CodeEditor::Impl {
    SimWindow& window;
    Viewport viewport;
    TextRope text;
    float line_height;
    float mono_advance;
    NodeId root = kNoNode;
    double x = 0, y = 0;
    WorkbenchRange lines;
    EditorSelection selection;
    std::optional<Preedit> preedit;
    SyntaxHighlighter highlighter;
    std::vector<EditorLine> mounted;
    std::vector<TextSpanRun> spans_scratch;

    Impl(SimWindow& window, Viewport viewport, std::string_view text, float height)
        : window(window), viewport(viewport), text(text), line_height(height),
          mono_advance(mono_column_advance(fitted_font(height))) {}
    ~Impl() { unmount(window, root); }

    [[nodiscard]] float advance(std::string_view text, FontToken font) const {
        return window.measure_text(text, font, fitted_font(line_height),
                                   std::numeric_limits<float>::infinity()).w;
    }
    void render();
    void render_line(EditorLine& row, size_t line, float width, WorkbenchRange columns);
    void invalidate_lines() {
        for (auto& line : mounted) line.index.reset();
    }
};

CodeEditor::CodeEditor(SimWindow& window, NodeId parent, Viewport viewport, std::string_view text,
                       float line_height)
    : impl_(std::make_unique<Impl>(window, viewport, text, line_height)) {
    validate_viewport(viewport);
    validate_extent(line_height);
    auto& editor = *impl_;
    editor.root = mount(window, parent, PrimitiveKind::Scroll, Role::TextBox, box(viewport.w, viewport.h),
                        {}, "Code editor");
    window.on(editor.root, EventKind::Scroll, [this](SimWindow&, const SimEvent& event) {
        scroll_to(impl_->x + event.dx, impl_->y + event.dy);
    });
    editor.render();
}
CodeEditor::~CodeEditor() = default;

void CodeEditor::Impl::render() {
    y = scroll_offset(y, double(text.line_count()) * line_height, viewport.h);
    x = std::isnan(x) ? 0.0 : std::clamp(x, 0.0, double(std::numeric_limits<float>::max()));
    const auto previous = lines;
    lines = fixed_window(text.line_count(), line_height, y, viewport.h);
    auto style = box(viewport.w, viewport.h);
    style.composite.scroll_y = lines.size() ? static_cast<float>(y - double(lines.begin) * line_height) : 0;
    patch(window, root, style);
    char num_buf[24];
    const auto [num_end, num_ec] = std::to_chars(num_buf, num_buf + sizeof(num_buf), text.line_count());
    const std::string_view numbers(num_buf, static_cast<size_t>(num_end - num_buf));
    const float gutter_width = std::min(viewport.w, gutter_padding + advance(numbers, FontToken::TabularNums));
    const float body_width = viewport.w - gutter_width;
    const auto columns = text_window(x, body_width, mono_advance);
    while (mounted.size() < lines.size()) {
        EditorLine row{};
        row.node = mount(window, root, PrimitiveKind::View, Role::Row, {});
        row.gutter = mount(window, row.node, PrimitiveKind::Text, Role::Text, {});
        row.body = mount(window, row.node, PrimitiveKind::Scroll, Role::Group, {});
        row.caret = mount(window, row.body, PrimitiveKind::Overlay, Role::None, {});
        row.content = mount(window, row.body, PrimitiveKind::Text, Role::Text, {});
        mounted.push_back(std::move(row));
    }
    const bool reordered = align_rows(mounted, previous, lines);
    while (mounted.size() > lines.size()) {
        window.remove_node(mounted.back().node);
        mounted.pop_back();
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        auto& row = mounted[i];
        const auto line = lines.begin + i;
        patch(window, row.node, box(viewport.w, line_height, Direction::Row));
        if (row.index != line || window.layout().node_base_style(row.gutter).width != gutter_width ||
            (row.horizontal_window && row.columns != columns))
            render_line(row, line, gutter_width, columns);
        auto body_style = box(body_width, line_height, Direction::Row);
        body_style.composite.scroll_x = static_cast<float>(x - double(row.first_column) * mono_advance);
        patch(window, row.body, body_style);
    }
    if (reordered) order_rows(window, root, mounted);
}

void CodeEditor::Impl::render_line(EditorLine& row, size_t line, float gutter_width, WorkbenchRange columns) {
    auto gutter = box(gutter_width, line_height);
    gutter.font_token = static_cast<uint32_t>(FontToken::TabularNums);
    gutter.font_size = fitted_font(line_height);
    gutter.paint.bg = 0xf1f5f9ff;
    gutter.paint.color = gutter_text;
    gutter.padding.left = std::min(gutter_padding / 2, gutter_width);
    patch(window, row.gutter, gutter);
    char line_buf[24];
    const auto [line_end, line_ec] = std::to_chars(line_buf, line_buf + sizeof(line_buf), line + 1);
    window.set_text(row.gutter, std::string_view(line_buf, static_cast<size_t>(line_end - line_buf)));

    const auto start = text.line_start(line);
    const bool terminated = line + 1 < text.line_count();
    auto original_end = terminated ? text.line_start(line + 1) - 1 : text.size();
    const auto& tree = text.impl_->root;
    if (terminated && original_end > start && byte_at(tree, original_end - 1) == '\r') --original_end;
    const auto local = [&](size_t value) { return std::clamp(value, start, original_end) - start; };
    auto selected = TextRange{local(selection.range().begin), local(selection.range().end)};
    const bool show_preedit = preedit && text.line_at(preedit->range.begin) == line;
    bool show_caret = show_preedit || (!preedit && text.line_at(selection.cursor) == line);
    size_t caret = local(selection.cursor);
    size_t length = original_end - start;
    std::array<LinePiece, 3> pieces{{{&tree, {start, original_end}}, {}, {}}};
    DisplayLine display{std::span(pieces).first(1)};
    if (show_preedit) {
        const auto begin = local(preedit->range.begin);
        const auto end = local(preedit->range.end);
        const auto insert = preedit->text->size();
        pieces = {{{&tree, {start, start + begin}}, {&preedit->text->impl_->root, {0, insert}},
                   {&tree, {start + end, original_end}}}};
        display.pieces = pieces;
        length = length - (end - begin) + insert;
        selected = {begin, begin + insert};
        caret = begin + preedit->caret;
    }
    const bool horizontal_window = length > inline_text_bytes;
    const auto first = horizontal_window ? display.position(columns.begin) : TextPosition{0, 0};
    const auto end_byte = horizontal_window ? display.position(columns.end).byte : length;
    const auto content = display.slice(first.byte, end_byte);
    auto tokens = highlighter && !show_preedit && (!horizontal_window || !content.empty())
        ? highlighter(line, content) : std::vector<SyntaxSpan>{};
    selected = {std::clamp(selected.begin, first.byte, end_byte) - first.byte,
                std::clamp(selected.end, first.byte, end_byte) - first.byte};
    show_caret = show_caret && caret >= first.byte && caret <= end_byte;
    caret = std::clamp(caret, first.byte, end_byte) - first.byte;

    // Zero-scratch O(k) linear-sweep interval merger (mirrors x/ui/workbench/editor_state.kova).
    auto& spans = spans_scratch;
    spans.clear();
    const size_t line_bytes = content.size();
    size_t tok = 0;
    size_t prev_token_end = 0;
    size_t prev = 0;
    while (prev < line_bytes) {
        while (tok < tokens.size()) {
            const auto range = tokens[tok].bytes;
            if (range.begin < prev_token_end || range.begin >= range.end || range.end > line_bytes ||
                !utf8_boundary(content, range.begin) || !utf8_boundary(content, range.end)) {
                ++tok;
            } else if (range.end <= prev) {
                prev_token_end = range.end;
                ++tok;
            } else {
                break;
            }
        }
        size_t next = line_bytes;
        if (selected.begin > prev && selected.begin < next) next = selected.begin;
        if (selected.end > prev && selected.end < next) next = selected.end;
        if (tok < tokens.size()) {
            const auto active = tokens[tok].bytes;
            if (active.begin > prev && active.begin < next) next = active.begin;
            if (active.end > prev && active.end < next) next = active.end;
        }
        const uint32_t fg_color =
            (tok < tokens.size() && tokens[tok].bytes.begin <= prev && tokens[tok].bytes.end >= next)
                ? tokens[tok].color
                : editor_text;
        const uint32_t bg_color =
            (prev >= selected.begin && prev < selected.end)
                ? (show_preedit ? preedit_bg : selected_bg)
                : 0;
        if (fg_color != editor_text || bg_color != 0) {
            spans.push_back(TextSpanRun{
                static_cast<uint32_t>(prev),
                static_cast<uint32_t>(next),
                fg_color != editor_text ? fg_color : 0,
                bg_color,
                show_preedit && bg_color == preedit_bg ? 1u : 0u,
            });
        }
        prev = next;
    }

    const double line_width = content.empty() ? 0.0
        : (horizontal_window ? double(text_columns(content)) * mono_advance
                             : double(advance(content, FontToken::Mono)) + 0.001);
    auto content_style = box(static_cast<float>(line_width), line_height);
    content_style.font_token = static_cast<uint32_t>(FontToken::Mono);
    content_style.font_size = fitted_font(line_height);
    content_style.paint.color = editor_text;
    content_style.paint.bg = 0;
    patch(window, row.content, content_style);
    window.set_text(row.content, content);
    window.set_text_spans(row.content, spans);

    float caret_x = 0;
    if (show_caret && caret > 0) {
        const auto prefix = std::string_view(content).substr(0, caret);
        caret_x = horizontal_window
            ? static_cast<float>(double(text_columns(prefix)) * mono_advance)
            : advance(prefix, FontToken::Mono);
    }
    auto caret_style = positioned({caret_x, 0, show_caret ? 1.0f : 0.0f, line_height});
    caret_style.paint.bg = editor_text;
    patch(window, row.caret, caret_style);
    row.index = line;
    row.columns = columns;
    row.horizontal_window = horizontal_window;
    row.first_column = first.column;
}

void CodeEditor::resize(Viewport viewport) {
    validate_viewport(viewport);
    impl_->viewport = viewport;
    impl_->render();
}

void CodeEditor::scroll_to(double x, double y) {
    impl_->x = x;
    impl_->y = y;
    impl_->render();
}

void CodeEditor::highlight_with(SyntaxHighlighter highlighter) {
    impl_->highlighter = std::move(highlighter);
    impl_->invalidate_lines();
    impl_->render();
}

const TextRope& CodeEditor::buffer() const noexcept { return impl_->text; }
EditorSelection CodeEditor::selection() const noexcept { return impl_->selection; }

bool CodeEditor::set_selection(EditorSelection selection) {
    auto& editor = *impl_;
    if (editor.preedit || !editor.text.is_boundary(selection.anchor) ||
        !editor.text.is_boundary(selection.cursor)) return false;
    editor.selection = selection;
    editor.invalidate_lines();
    editor.render();
    return true;
}

bool CodeEditor::edit(TextRange range, std::string_view text) {
    auto& editor = *impl_;
    if (editor.preedit || !editor.text.replace(range, text)) return false;
    const auto cursor = range.begin + text.size();
    editor.selection = {cursor, cursor};
    editor.invalidate_lines();
    editor.render();
    return true;
}

bool CodeEditor::insert_text(std::string_view text) { return edit(selection().range(), text); }

bool CodeEditor::begin_composition() {
    if (impl_->preedit) return false;
    impl_->preedit = Preedit{selection().range(), std::make_unique<TextRope>(), 0};
    impl_->invalidate_lines();
    impl_->render();
    return true;
}

bool CodeEditor::update_composition(std::string_view text, std::optional<size_t> caret) {
    if (!impl_->preedit || text.find_first_of("\r\n") != text.npos || !valid_utf8(text) ||
        !utf8_boundary(text, caret.value_or(text.size()))) return false;
    impl_->preedit->text = std::make_unique<TextRope>(text);
    impl_->preedit->caret = caret.value_or(text.size());
    impl_->invalidate_lines();
    impl_->render();
    return true;
}

bool CodeEditor::commit_composition(std::string_view text) {
    auto& editor = *impl_;
    if (!editor.preedit || !editor.text.replace(editor.preedit->range, text)) return false;
    const auto cursor = editor.preedit->range.begin + text.size();
    editor.preedit.reset();
    editor.selection = {cursor, cursor};
    editor.invalidate_lines();
    editor.render();
    return true;
}

bool CodeEditor::cancel_composition() {
    if (!impl_->preedit) return false;
    impl_->preedit.reset();
    impl_->invalidate_lines();
    impl_->render();
    return true;
}

bool CodeEditor::composing() const noexcept { return impl_->preedit.has_value(); }
WorkbenchRange CodeEditor::visible_lines() const noexcept { return impl_->lines; }
NodeId CodeEditor::node() const noexcept { return impl_->root; }

} // namespace kova::ui
