#include "workbench_layout.hpp"

#include <set>

namespace kova::ui {
namespace {
using namespace workbench;

struct MountedHeader {
    NodeId node = kNoNode;
    float width = -1;
    float height = -1;
    std::string title;
};

struct MountedCell {
    NodeId node = kNoNode;
    float width = -1;
    float height = -1;
    std::string text;
};

struct MountedRow {
    NodeId node = kNoNode;
    float width = -1;
    float height = -1;
    uint32_t bg = UINT32_MAX;
    TableRowKey key = 0;
    std::vector<MountedCell> cells;
};
} // namespace

struct DataTable::Impl {
    SimWindow& window;
    TableDataSource& source;
    std::vector<TableColumn> columns;
    Viewport viewport;
    float row_height, header_height;
    NodeId root = kNoNode, header = kNoNode, body = kNoNode;
    double x = 0, y = 0;
    std::vector<double> column_edges;
    WorkbenchRange rows, cols;
    std::vector<MountedHeader> headers;
    std::vector<MountedRow> body_rows;
    std::vector<TableRowKey> row_keys_scratch;
    std::vector<std::string> cells_scratch;
    std::string header_title_scratch;
    Viewport cached_root_viewport{-1, -1};
    float cached_head_height = -1;
    float cached_head_scroll_x = -1;
    float cached_body_height = -1;
    float cached_body_scroll_x = -1;
    float cached_body_scroll_y = -1;
    WorkbenchRange cached_header_cols{1, 0};
    std::optional<TableSort> cached_header_sort;
    uint64_t columns_revision = 1, cached_header_columns_rev = 0;
    std::optional<TableSort> sort;
    std::set<TableRowKey> keys, excluded;
    std::optional<size_t> anchor, cursor;

    Impl(SimWindow& window, TableDataSource& source, std::vector<TableColumn> columns,
         Viewport viewport, float row_height, float header_height)
        : window(window), source(source), columns(std::move(columns)), viewport(viewport),
          row_height(row_height), header_height(header_height) {}
    ~Impl() { unmount(window, root); }

    void index_columns() {
        column_edges.assign(1, 0);
        for (const auto& column : columns) column_edges.push_back(column_edges.back() + column.width);
        ++columns_revision;
    }

    WorkbenchRange column_window(double x, float width) const {
        const auto first = std::upper_bound(column_edges.begin(), column_edges.end(), x) - 1;
        if (width == 0) return {size_t(first - column_edges.begin()), size_t(first - column_edges.begin())};
        const auto last = std::lower_bound(first, column_edges.end(), x + width);
        return {size_t(first - column_edges.begin()),
                std::min(columns.size(), size_t(last - column_edges.begin()))};
    }

    bool in_range(size_t row) const {
        return cursor && row >= std::min(*anchor, *cursor) && row <= std::max(*anchor, *cursor);
    }

    bool selected(size_t row, TableRowKey key) const {
        return keys.contains(key) || (in_range(row) && !excluded.contains(key));
    }

    void paint_row(size_t index) {
        auto& row = body_rows[index];
        const auto logical = rows.begin + index;
        const uint32_t next_bg = selected(logical, row.key) ? 0xdbeafeffu : 0u;
        if (row.bg == next_bg) return;
        auto style = box(row.width, row.height, Direction::Row);
        style.paint.bg = next_bg;
        window.set_style(row.node, style);
        row.bg = next_bg;
    }

    void render(Viewport next_viewport, double next_x, double next_y);
    void render() { render(viewport, x, y); }
    bool sort_by(size_t column);
    void select(size_t row, TableSelection mode);
};

DataTable::DataTable(SimWindow& window, NodeId parent, TableDataSource& source,
                     std::vector<TableColumn> columns, Viewport viewport,
                     float row_height, float header_height)
    : impl_(std::make_unique<Impl>(window, source, std::move(columns), viewport, row_height, header_height)) {
    auto& t = *impl_;
    validate_viewport(viewport);
    validate_extent(row_height);
    validate_extent(header_height);
    for (const auto& column : t.columns) validate_extent(column.width);
    t.index_columns();
    t.root = mount(window, parent, PrimitiveKind::View, Role::Table, box(viewport.w, viewport.h));
    t.cached_root_viewport = viewport;
    t.header = mount(window, t.root, PrimitiveKind::Scroll, Role::Row, {});
    t.body = mount(window, t.root, PrimitiveKind::Scroll, Role::Group, {});
    window.on(t.body, EventKind::Scroll, [this](SimWindow&, const SimEvent& event) {
        scroll_to(impl_->x + event.dx, impl_->y + event.dy);
    });
    t.render();
}

DataTable::~DataTable() = default;

void DataTable::Impl::render(Viewport next_viewport, double next_x, double next_y) {
    const float head = std::min(header_height, next_viewport.h);
    const float body_height = next_viewport.h - head;
    const size_t count = source.row_count();
    next_x = scroll_offset(next_x, column_edges.back(), next_viewport.w);
    next_y = scroll_offset(next_y, double(count) * row_height, body_height);
    const auto next_rows = fixed_window(count, row_height, next_y, body_height);
    const auto next_cols = column_window(next_x, next_viewport.w);

    // Source callbacks can throw. Stage reads into reusable buffers before mutating the mounted tree.
    const size_t row_count_win = next_rows.size();
    const size_t col_count_win = next_cols.size();
    const size_t total_cells = row_count_win * col_count_win;
    row_keys_scratch.clear();
    if (row_keys_scratch.capacity() < row_count_win) row_keys_scratch.reserve(row_count_win);
    if (cells_scratch.size() < total_cells) {
        const size_t old_sz = cells_scratch.size();
        cells_scratch.resize(total_cells);
        for (size_t k = old_sz; k < total_cells; ++k) cells_scratch[k].reserve(64);
    }
    size_t write_idx = 0;
    for (size_t row = next_rows.begin; row < next_rows.end; ++row) {
        row_keys_scratch.push_back(source.row_key(row));
        for (size_t column = next_cols.begin; column < next_cols.end; ++column) {
            source.cell_into(row, column, cells_scratch[write_idx++]);
        }
    }

    const bool viewport_changed = (viewport != next_viewport);
    viewport = next_viewport;
    x = next_x;
    y = next_y;
    rows = next_rows;
    cols = next_cols;

    if (cached_root_viewport != viewport) {
        window.set_style(root, box(viewport.w, viewport.h));
        cached_root_viewport = viewport;
    }

    const float head_scroll_x = static_cast<float>(x - column_edges[cols.begin]);
    if (viewport_changed || cached_head_height != head || cached_head_scroll_x != head_scroll_x) {
        auto head_style = box(viewport.w, head, Direction::Row);
        head_style.paint.bg = 0xf1f5f9ff;
        head_style.composite.scroll_x = head_scroll_x;
        window.set_style(header, head_style);
        cached_head_height = head;
        cached_head_scroll_x = head_scroll_x;
    }

    const float body_scroll_y = rows.size() ? static_cast<float>(y - double(rows.begin) * row_height) : 0.0f;
    if (viewport_changed || cached_body_height != body_height ||
        cached_body_scroll_x != head_scroll_x || cached_body_scroll_y != body_scroll_y) {
        auto body_style = box(viewport.w, body_height);
        body_style.composite.scroll_x = head_scroll_x;
        body_style.composite.scroll_y = body_scroll_y;
        window.set_style(body, body_style);
        cached_body_height = body_height;
        cached_body_scroll_x = head_scroll_x;
        cached_body_scroll_y = body_scroll_y;
    }

    if (cached_header_cols != cols || cached_header_sort != sort ||
        cached_header_columns_rev != columns_revision || headers.size() != col_count_win ||
        (!headers.empty() && headers.front().height != head)) {
        while (headers.size() > col_count_win) {
            window.remove_node(headers.back().node);
            headers.pop_back();
        }
        for (size_t i = 0; i < col_count_win; ++i) {
            const auto column = cols.begin + i;
            const float col_w = columns[column].width;
            if (i == headers.size()) {
                auto style = box(col_w, head);
                style.paint.color = 0x172033ff;
                const NodeId hnode = mount(window, header, PrimitiveKind::Text, Role::ColumnHeader, style);
                headers.push_back({hnode, col_w, head, {}});
                window.on(hnode, EventKind::Click, [this, i](SimWindow&, const SimEvent&) {
                    sort_by(cols.begin + i);
                });
            }
            auto& mh = headers[i];
            if (mh.width != col_w || mh.height != head) {
                auto style = box(col_w, head);
                style.paint.color = 0x172033ff;
                window.set_style(mh.node, style);
                mh.width = col_w;
                mh.height = head;
            }
            header_title_scratch.assign(columns[column].title);
            if (sort && sort->column == column) {
                header_title_scratch += sort->ascending ? " ↑" : " ↓";
            }
            if (mh.title != header_title_scratch) {
                mh.title.assign(header_title_scratch);
                window.set_text(mh.node, mh.title);
                window.set_name(mh.node, mh.title);
            }
        }
        cached_header_cols = cols;
        cached_header_sort = sort;
        cached_header_columns_rev = columns_revision;
    }

    while (body_rows.size() > row_count_win) {
        window.remove_node(body_rows.back().node);
        body_rows.pop_back();
    }
    const float row_width = static_cast<float>(column_edges[cols.end] - column_edges[cols.begin]);
    size_t cell_index = 0;
    for (size_t i = 0; i < row_count_win; ++i) {
        const auto row = rows.begin + i;
        const uint32_t next_bg = selected(row, row_keys_scratch[i]) ? 0xdbeafeffu : 0u;
        if (i == body_rows.size()) {
            auto style = box(row_width, row_height, Direction::Row);
            style.paint.bg = next_bg;
            const auto node = mount(window, body, PrimitiveKind::View, Role::Row, style);
            body_rows.push_back({node, row_width, row_height, next_bg, row_keys_scratch[i], {}});
            window.on(node, EventKind::Click, [this, i](SimWindow&, const SimEvent&) {
                select(rows.begin + i, TableSelection::Replace);
            });
        }
        auto& mounted = body_rows[i];
        mounted.key = row_keys_scratch[i];
        if (mounted.width != row_width || mounted.height != row_height || mounted.bg != next_bg) {
            auto style = box(row_width, row_height, Direction::Row);
            style.paint.bg = next_bg;
            window.set_style(mounted.node, style);
            mounted.width = row_width;
            mounted.height = row_height;
            mounted.bg = next_bg;
        }
        while (mounted.cells.size() > col_count_win) {
            window.remove_node(mounted.cells.back().node);
            mounted.cells.pop_back();
        }
        for (size_t j = 0; j < col_count_win; ++j) {
            const auto column = cols.begin + j;
            const float col_w = columns[column].width;
            const auto& text = cells_scratch[cell_index++];
            if (j == mounted.cells.size()) {
                auto cell_style = box(col_w, row_height);
                cell_style.paint.color = 0x172033ff;
                const NodeId cnode = mount(window, mounted.node, PrimitiveKind::Text, Role::Cell,
                                           cell_style, text, text);
                std::string initial_text;
                initial_text.reserve(std::max<size_t>(64, text.size()));
                initial_text.assign(text);
                mounted.cells.push_back({cnode, col_w, row_height, std::move(initial_text)});
                window.on(cnode, EventKind::Click, [this, i](SimWindow&, const SimEvent&) {
                    select(rows.begin + i, TableSelection::Replace);
                });
                continue;
            }
            auto& mc = mounted.cells[j];
            if (mc.width != col_w || mc.height != row_height) {
                auto cell_style = box(col_w, row_height);
                cell_style.paint.color = 0x172033ff;
                window.set_style(mc.node, cell_style);
                mc.width = col_w;
                mc.height = row_height;
            }
            if (mc.text != text) {
                if (mc.text.capacity() < text.size()) mc.text.reserve(std::max<size_t>(64, std::bit_ceil(text.size())));
                mc.text.assign(text);
                window.set_text(mc.node, mc.text);
                window.set_name(mc.node, mc.text);
            }
        }
    }
}

void DataTable::resize(Viewport viewport) {
    validate_viewport(viewport);
    impl_->render(viewport, impl_->x, impl_->y);
}

void DataTable::scroll_to(double x, double y) {
    impl_->render(impl_->viewport, x, y);
}

void DataTable::refresh() { impl_->render(); }

bool DataTable::resize_column(size_t column, float width) {
    auto& t = *impl_;
    if (column >= t.columns.size() || !std::isfinite(width) || width <= 0) return false;
    t.columns[column].width = width;
    t.index_columns();
    refresh();
    return true;
}

bool DataTable::Impl::sort_by(size_t column) {
    if (column >= columns.size() || !columns[column].sortable) return false;
    const TableSort order{column, !sort || sort->column != column || !sort->ascending};
    if (!source.sort(order)) return false;
    sort = order;
    anchor.reset();
    cursor.reset();
    excluded.clear();
    render();
    return true;
}

void DataTable::Impl::select(size_t row, TableSelection mode) {
    if (row >= source.row_count()) return;
    const auto key = source.row_key(row);
    if (mode == TableSelection::Replace) {
        keys.clear();
        excluded.clear();
        cursor.reset();
        keys.insert(key);
    } else if (mode == TableSelection::Toggle) {
        if (selected(row, key)) {
            keys.erase(key);
            if (in_range(row)) excluded.insert(key);
        } else {
            excluded.erase(key);
            keys.insert(key);
        }
    } else {
        if (!anchor) anchor = row;
        cursor = row;
        excluded.clear();
    }
    if (!cursor) anchor = row;
    for (size_t i = 0; i < rows.size(); ++i) paint_row(i);
}

bool DataTable::sort_by(size_t column) { return impl_->sort_by(column); }

void DataTable::select(size_t row, TableSelection mode) { impl_->select(row, mode); }

void DataTable::clear_selection() {
    auto& t = *impl_;
    t.keys.clear();
    t.excluded.clear();
    t.anchor.reset();
    t.cursor.reset();
    for (size_t i = 0; i < t.rows.size(); ++i) t.paint_row(i);
}

bool DataTable::selected(size_t row) const {
    const auto& t = *impl_;
    return row < t.source.row_count() && t.selected(row, t.source.row_key(row));
}

AgentVirtualPage DataTable::page(size_t from, size_t limit, uint32_t template_id, uint32_t slot) const {
    AgentVirtualPage page;
    auto& source = impl_->source;
    const auto count = source.row_count();
    if (from >= count || limit == 0) return page;
    const auto end = from + std::min(limit, count - from);
    page.rows.reserve(end - from);
    for (size_t i = from; i < end; ++i)
        page.rows.push_back({template_id, slot, source.label(i), {}});
    if (end < count) page.from = end;
    return page;
}

NodeId DataTable::node() const noexcept { return impl_->root; }
NodeId DataTable::header() const noexcept { return impl_->header; }
NodeId DataTable::body() const noexcept { return impl_->body; }
WorkbenchRange DataTable::visible_rows() const noexcept { return impl_->rows; }
WorkbenchRange DataTable::visible_columns() const noexcept { return impl_->cols; }
size_t DataTable::mounted_row_count() const noexcept { return impl_->body_rows.size(); }
std::optional<TableSort> DataTable::sort_order() const noexcept { return impl_->sort; }

} // namespace kova::ui
