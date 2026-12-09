#pragma once

#include "kova/ui/sim_window.hpp"

namespace kova::ui {

struct WorkbenchRange {
    size_t begin = 0, end = 0;
    [[nodiscard]] size_t size() const noexcept { return end - begin; }
    bool operator==(const WorkbenchRange&) const = default;
};

using TableRowKey = uint64_t;

struct TableSort {
    size_t column;
    bool ascending = true;
    bool operator==(const TableSort&) const = default;
};

struct TableColumn {
    std::string title;
    float width = 120;
    bool sortable = true;
};

// The provider defines the current row order and supplies cells on demand.
// Keys identify the same logical row across sorting and source updates.
class TableDataSource {
public:
    virtual ~TableDataSource() = default;
    [[nodiscard]] virtual size_t row_count() const = 0;
    [[nodiscard]] virtual TableRowKey row_key(size_t row) const = 0;
    [[nodiscard]] virtual std::string cell(size_t row, size_t column) const = 0;
    // Optional zero-allocation path writing directly into a caller-reused string buffer.
    virtual void cell_into(size_t row, size_t column, std::string& out) const {
        out = cell(row, column);
    }
    [[nodiscard]] virtual std::string label(size_t row) const { return cell(row, 0); }
    // Return true after publishing a new order. Remote sources can publish
    // later and the caller can then refresh the table.
    virtual bool sort(TableSort order) { (void)order; return false; }
};

enum class TableSelection { Replace, Toggle, Extend };

class DataTable {
public:
    // The window and source outlive the table. Mutations run on the UI thread.
    DataTable(SimWindow& window, NodeId parent, TableDataSource& source,
              std::vector<TableColumn> columns, Viewport viewport,
              float row_height = 24, float header_height = 24);
    ~DataTable();
    DataTable(const DataTable&) = delete;
    DataTable& operator=(const DataTable&) = delete;

    void resize(Viewport viewport);
    void scroll_to(double x, double y);
    void refresh();
    bool resize_column(size_t column, float width);
    bool sort_by(size_t column);
    void select(size_t row, TableSelection mode = TableSelection::Replace);
    void clear_selection();
    [[nodiscard]] bool selected(size_t row) const;
    // Can be used as the backing read for AgentMount::virtual_page.
    [[nodiscard]] AgentVirtualPage page(size_t from, size_t limit, uint32_t template_id,
                                        uint32_t structural_slot_id) const;
    [[nodiscard]] NodeId node() const noexcept;
    [[nodiscard]] NodeId header() const noexcept;
    [[nodiscard]] NodeId body() const noexcept;
    [[nodiscard]] WorkbenchRange visible_rows() const noexcept;
    [[nodiscard]] WorkbenchRange visible_columns() const noexcept;
    [[nodiscard]] size_t mounted_row_count() const noexcept;
    [[nodiscard]] std::optional<TableSort> sort_order() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using DockPaneId = uint64_t;
using DockTabId = uint64_t;
using DockContent = std::function<void(SimWindow&, NodeId)>;

enum class DockDrop { Into, Left, Right, Top, Bottom };

struct DockSplit {
    DockPaneId sash, group;
};

struct DockFocusHooks {
    std::function<NodeId()> current;
    std::function<void(NodeId)> request;
};

class DockArea {
public:
    DockArea(SimWindow& window, NodeId parent, Viewport viewport, DockFocusHooks focus = {});
    ~DockArea();
    DockArea(const DockArea&) = delete;
    DockArea& operator=(const DockArea&) = delete;

    void resize(Viewport viewport);
    [[nodiscard]] DockPaneId root_group() const noexcept;
    // Row splits allocate left/right panes, Column splits top/bottom panes.
    std::optional<DockSplit> split(DockPaneId group, Direction axis, bool before = false,
                                   float first_fraction = 0.5f);
    bool resize_sash(DockPaneId sash, float first_fraction);
    bool drag_sash(DockPaneId sash, float delta);
    // Mounts the content once per group placement. Keep application state in
    // the caller so it survives moves between groups.
    // Mutating this dock from its content callback is disabled until mounting finishes.
    DockTabId add_tab(DockPaneId group, std::string title, DockContent content = {});
    bool activate(DockTabId tab, bool restore_focus = true);
    bool close(DockTabId tab);
    bool close_group(DockPaneId group);
    bool move(DockTabId tab, DockPaneId group, std::optional<DockTabId> before = {});
    bool begin_drag(DockTabId tab);
    void cancel_drag() noexcept;
    bool drop(DockPaneId group, DockDrop target = DockDrop::Into);

    [[nodiscard]] std::optional<DockTabId> active_tab(DockPaneId group) const;
    [[nodiscard]] std::optional<DockPaneId> group_of(DockTabId tab) const;
    [[nodiscard]] NodeId tab_panel(DockTabId tab) const;
    [[nodiscard]] NodeId sash_node(DockPaneId sash) const;
    [[nodiscard]] NodeId node() const noexcept;
    [[nodiscard]] size_t pane_count() const noexcept;
    [[nodiscard]] size_t tab_count() const noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

struct TextRange {
    size_t begin = 0, end = 0;
    bool operator==(const TextRange&) const = default;
};

// Line numbers and UTF-8 byte offsets are zero-based. A trailing LF
// leaves an empty final line. Replacements require code-point boundaries.
class TextRope {
public:
    explicit TextRope(std::string_view text = {});
    ~TextRope();
    TextRope(const TextRope&) = delete;
    TextRope& operator=(const TextRope&) = delete;

    [[nodiscard]] size_t size() const noexcept;
    [[nodiscard]] size_t line_count() const noexcept;
    [[nodiscard]] size_t line_start(size_t line) const;
    [[nodiscard]] size_t line_at(size_t offset) const;
    [[nodiscard]] bool is_boundary(size_t offset) const;
    [[nodiscard]] std::string slice(TextRange range) const;
    [[nodiscard]] std::string line(size_t line) const;
    bool replace(TextRange range, std::string_view text);

private:
    friend class CodeEditor;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct EditorSelection {
    size_t anchor = 0, cursor = 0;
    [[nodiscard]] TextRange range() const noexcept;
    bool operator==(const EditorSelection&) const = default;
};

struct SyntaxSpan {
    TextRange bytes; // Byte offsets relative to the line.
    uint32_t color;  // Packed RRGGBBAA.
};

// The highlighter returns ordered, disjoint spans at UTF-8 boundaries in the
// supplied text. Long lines may supply a viewport-sized UTF-8 fragment.
// It is called only for visible lines and may consult its own language state.
using SyntaxHighlighter = std::function<std::vector<SyntaxSpan>(size_t, std::string_view)>;

class CodeEditor {
public:
    CodeEditor(SimWindow& window, NodeId parent, Viewport viewport,
               std::string_view text = {}, float line_height = 20);
    ~CodeEditor();
    CodeEditor(const CodeEditor&) = delete;
    CodeEditor& operator=(const CodeEditor&) = delete;

    void resize(Viewport viewport);
    void scroll_to(double x, double y);
    void highlight_with(SyntaxHighlighter highlighter);
    [[nodiscard]] const TextRope& buffer() const noexcept;
    [[nodiscard]] EditorSelection selection() const noexcept;
    bool set_selection(EditorSelection selection);
    bool edit(TextRange range, std::string_view text);
    bool insert_text(std::string_view text);
    bool begin_composition();
    bool update_composition(std::string_view preedit, std::optional<size_t> caret = {});
    bool commit_composition(std::string_view text);
    bool cancel_composition();
    [[nodiscard]] bool composing() const noexcept;
    [[nodiscard]] WorkbenchRange visible_lines() const noexcept;
    [[nodiscard]] NodeId node() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class DiffMode { Unified, SideBySide };
enum class DiffRowKind { HunkHeader, Context, Removed, Added, Modified };
enum class DiffLineEnding { None, LF, CRLF };

struct DiffHunk {
    WorkbenchRange before, after;
    WorkbenchRange unified, side_by_side;
};

struct DiffLine {
    size_t number; // One-based source line number.
    std::string_view text; // Borrowed from the DiffModel.
    std::vector<TextRange> changed_words;
    DiffLineEnding ending = DiffLineEnding::None;
    bool show_ending = false;
};

struct DiffRow {
    DiffRowKind kind;
    size_t hunk;
    std::optional<DiffLine> before, after;
    std::string_view heading;
};

// Construct once per document revision. Copies share immutable data.
class DiffModel {
public:
    DiffModel(std::string_view before, std::string_view after, size_t context_lines = 3);
    [[nodiscard]] std::span<const DiffHunk> hunks() const noexcept;
    [[nodiscard]] size_t row_count(DiffMode mode) const noexcept;
    // Inline spans are calculated on demand for the requested row.
    [[nodiscard]] DiffRow row(DiffMode mode, size_t index) const;

private:
    friend class DiffView;
    [[nodiscard]] size_t row_in_other_mode(DiffMode mode, size_t index) const;
    struct Impl;
    std::shared_ptr<const Impl> impl_;
};

class DiffView {
public:
    DiffView(SimWindow& window, NodeId parent, Viewport viewport, DiffModel model,
             DiffMode mode = DiffMode::Unified, float line_height = 20);
    ~DiffView();
    DiffView(const DiffView&) = delete;
    DiffView& operator=(const DiffView&) = delete;

    void resize(Viewport viewport);
    void set_model(DiffModel model);
    void set_mode(DiffMode mode);
    void scroll_to(double y, double x = 0);
    [[nodiscard]] DiffMode mode() const noexcept;
    [[nodiscard]] WorkbenchRange visible_rows() const noexcept;
    [[nodiscard]] NodeId node() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace kova::ui
