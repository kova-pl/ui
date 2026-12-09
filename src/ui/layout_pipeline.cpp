#include "kova/ui/layout_pipeline.hpp"

#include "kova/ui/canvas.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <list>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kova::ui {
namespace {

using enum DirtyTier;
using enum MountOpcode;

constexpr float infinity = std::numeric_limits<float>::infinity();
constexpr uint8_t bit(DirtyTier tier) { return uint8_t{1} << static_cast<unsigned>(tier); }
constexpr uint8_t layout_bits = bit(DIRTY_LAYOUT) | bit(DIRTY_TREE);

bool scrolls(PrimitiveKind kind) {
    return kind == PrimitiveKind::Scroll || kind == PrimitiveKind::VirtualList;
}

bool has_text(PrimitiveKind kind) {
    return kind == PrimitiveKind::Text || kind == PrimitiveKind::Input;
}

FontVariantNumeric text_numeric(const Style& style) noexcept {
    return style.font_variant_numeric == FontVariantNumeric::TabularNums ||
           style.font_token == static_cast<uint32_t>(FontToken::TabularNums)
        ? FontVariantNumeric::TabularNums : FontVariantNumeric::Normal;
}

bool sized_by_parent(PrimitiveKind primitive, const Style& style) noexcept {
    return style.sized_by_parent || scrolls(primitive) || primitive == PrimitiveKind::Overlay;
}

bool same_layout_style(const Style& a, const Style& b) {
    return std::tie(a.width, a.height, a.min_width, a.min_height, a.max_width, a.max_height,
                    a.flex, a.gap, a.border_width, a.display, a.flex_grow, a.flex_shrink, a.flex_basis,
                    a.row_gap, a.column_gap, a.order, a.flex_wrap, a.align_self, a.align_content,
                    a.grid_template_columns, a.grid_template_rows, a.grid_column, a.grid_row,
                    a.use_safe_area, a.use_keyboard_inset, a.padding, a.margin, a.overlay_x, a.overlay_y,
                    a.direction, a.align, a.justify, a.sized_by_parent, a.repaint_boundary, a.window_drag,
                    a.font_token, a.font_size, a.font_variant_numeric) ==
           std::tie(b.width, b.height, b.min_width, b.min_height, b.max_width, b.max_height,
                    b.flex, b.gap, b.border_width, b.display, b.flex_grow, b.flex_shrink, b.flex_basis,
                    b.row_gap, b.column_gap, b.order, b.flex_wrap, b.align_self, b.align_content,
                    b.grid_template_columns, b.grid_template_rows, b.grid_column, b.grid_row,
                    b.use_safe_area, b.use_keyboard_inset, b.padding, b.margin, b.overlay_x, b.overlay_y,
                    b.direction, b.align, b.justify, b.sized_by_parent, b.repaint_boundary, b.window_drag,
                    b.font_token, b.font_size, b.font_variant_numeric);
}

void validate_paint_and_composite(const Paint& paint, const Composite& c) {
    const float numbers[] = {
        c.a, c.b, c.c, c.d, c.tx, c.ty, c.opacity, c.scroll_x, c.scroll_y, paint.radius,
    };
    if (!std::all_of(std::begin(numbers), std::end(numbers), [](float n) { return std::isfinite(n); })) {
        throw std::invalid_argument("invalid UI style");
    }
}

bool same_external_size(const Style& a, const Style& b) {
    return std::tie(a.width, a.height, a.min_width, a.min_height, a.max_width, a.max_height,
                    a.flex, a.sized_by_parent, a.margin, a.overlay_x, a.overlay_y,
                    a.flex_grow, a.flex_shrink, a.flex_basis, a.align_self, a.order, a.grid_column, a.grid_row) ==
           std::tie(b.width, b.height, b.min_width, b.min_height, b.max_width, b.max_height,
                    b.flex, b.sized_by_parent, b.margin, b.overlay_x, b.overlay_y,
                    b.flex_grow, b.flex_shrink, b.flex_basis, b.align_self, b.order, b.grid_column, b.grid_row);
}

void validate_viewport(Viewport v) {
    if (!std::isfinite(v.w) || !std::isfinite(v.h) || v.w < 0 || v.h < 0) {
        throw std::invalid_argument("invalid UI viewport");
    }
}


float limit(float size, float min, float max) {
    min = std::max(0.0f, min);
    return std::clamp(size, min, max < 0 ? infinity : std::max(min, max));
}

Viewport clamp_size(const Style& s, Viewport size) {
    return {limit(size.w, s.min_width, s.max_width), limit(size.h, s.min_height, s.max_height)};
}

float quantize_inset(float value, float unit) {
    if (!(unit > 0) || value == 0) return value;
    return std::ceil(std::min(1e8f, value / unit)) * unit;
}

float border_inset(float border, float unit) {
    if (border <= 0) return 0;
    return unit > 0 ? unit : border;
}

Edges quantized_padding(Edges padding, Viewport quantum) {
    return {quantize_inset(padding.top, quantum.h), quantize_inset(padding.right, quantum.w),
            quantize_inset(padding.bottom, quantum.h), quantize_inset(padding.left, quantum.w)};
}

struct BoxInsets {
    float left, top;
    Viewport total;

    Viewport content_size(Viewport box) const {
        return {std::max(0.0f, box.w - total.w), std::max(0.0f, box.h - total.h)};
    }

    Rect content_rect(Viewport box) const {
        const auto size = content_size(box);
        return {left, top, size.w, size.h};
    }
};

BoxInsets box_insets(Edges padding, float border, Viewport quantum) {
    padding = quantized_padding(padding, quantum);
    const float border_x = border_inset(border, quantum.w);
    const float border_y = border_inset(border, quantum.h);
    return {padding.left + border_x, padding.top + border_y,
            {padding.left + padding.right + 2 * border_x, padding.top + padding.bottom + 2 * border_y}};
}

bool is_row(Direction direction) {
    return direction == Direction::Row || direction == Direction::RowReverse;
}

Align alignment(const Style& parent, const Style& child) {
    return child.align_self == Align::Auto ? parent.align : child.align_self;
}

float row_gap(const Style& style) { return style.row_gap < 0 ? style.gap : style.row_gap; }
float column_gap(const Style& style) { return style.column_gap < 0 ? style.gap : style.column_gap; }

template<class Vector>
struct ScratchScope {
    Vector& vector;
    size_t saved = vector.size();
    ~ScratchScope() { vector.resize(saved); }
};

struct Spacing {
    float start, between;
};

Spacing spacing(Justify distribution, float remaining, size_t count) {
    switch (distribution) {
    case Justify::Start: return {};
    case Justify::Center: return {remaining / 2, 0};
    case Justify::End: return {remaining, 0};
    case Justify::SpaceBetween:
        return {0, count > 1 ? std::max(0.0f, remaining) / static_cast<float>(count - 1) : 0};
    case Justify::SpaceAround:
        if (count > 0 && remaining > 0) {
            const float space = remaining / static_cast<float>(count);
            return {space / 2, space};
        }
        return {};
    case Justify::SpaceEvenly: {
        const float space = std::max(0.0f, remaining) / static_cast<float>(count + 1);
        return {space, space};
    }
    }
    return {};
}

struct GridTrackSize {
    GridTrack track;
    float minimum = 0, preferred = 0, size = 0, offset = 0;
};

std::pmr::vector<GridTrackSize> grid_tracks(std::span<const GridTrack> declared, size_t count,
                                           std::pmr::memory_resource* memory) {
    std::pmr::vector<GridTrackSize> tracks(count, memory);
    for (size_t i = 0; i < declared.size(); ++i) {
        const auto track = declared[i];
        const float size = track.unit == GridUnit::Px ? track.value : 0;
        tracks[i] = {track, size, size, size};
    }
    return tracks;
}

void grid_contribute(std::span<GridTrackSize> span, float gap, float minimum, float preferred) {
    const bool flexible = std::ranges::any_of(span, [](const auto& t) { return t.track.unit == GridUnit::Fr; });
    const auto eligible = flexible ? GridUnit::Fr : GridUnit::Auto;
    const auto contribute = [&](float desired, float GridTrackSize::*member) {
        float spare = desired - static_cast<float>(span.size() - 1) * gap;
        float weight = 0;
        for (const auto& track : span) {
            spare -= track.*member;
            if (track.track.unit == eligible) weight += flexible ? track.track.value : 1;
        }
        if (spare <= 0 || weight == 0) return;
        for (auto& track : span) {
            if (track.track.unit == eligible)
                track.*member += spare * ((flexible ? track.track.value : 1) / weight);
        }
    };
    contribute(minimum, &GridTrackSize::minimum);
    contribute(preferred, &GridTrackSize::preferred);
}

float size_grid_tracks(std::span<GridTrackSize> tracks, float gap, float available, bool definite,
                       bool stretch, Justify justify) {
    float remaining = available - static_cast<float>(tracks.size() - 1) * gap;
    for (auto& track : tracks) {
        track.preferred = std::max(track.minimum, track.preferred);
        track.size = definite ? track.minimum : track.preferred;
        remaining -= track.size;
    }
    if (definite) {
        // Maximize intrinsic tracks before giving the remaining space to fr.
        while (remaining > 0) {
            size_t growing = 0;
            for (const auto& track : tracks)
                growing += track.track.unit == GridUnit::Auto && track.size < track.preferred;
            if (!growing) break;
            const float share = remaining / static_cast<float>(growing);
            float used = 0;
            for (auto& track : tracks) {
                if (track.track.unit != GridUnit::Auto) continue;
                const float next = std::min(track.preferred, track.size + share);
                used += next - track.size;
                track.size = next;
            }
            if (used <= 0) break;
            remaining -= used;
        }
    }

    float flex_fraction = 0;
    if (definite) {
        // Freeze tracks whose minimum exceeds their share and recompute the fr.
        float space = std::max(0.0f, remaining);
        float factors = 0;
        for (const auto& track : tracks) {
            if (track.track.unit != GridUnit::Fr) continue;
            space += track.size;
            factors += track.track.value;
        }
        flex_fraction = space / std::max(1.0f, factors);
        while (factors > 0) {
            float usable = space, active = factors;
            for (const auto& track : tracks) {
                if (track.track.unit != GridUnit::Fr || track.size <= flex_fraction * track.track.value) continue;
                usable -= track.size;
                active -= track.track.value;
            }
            const float fraction = std::max(0.0f, usable) / std::max(1.0f, active);
            if (fraction >= flex_fraction) break;
            flex_fraction = fraction;
        }
    } else {
        for (const auto& track : tracks) {
            if (track.track.unit == GridUnit::Fr)
                flex_fraction = std::max(flex_fraction, track.size / track.track.value);
        }
    }
    for (auto& track : tracks) {
        if (track.track.unit != GridUnit::Fr) continue;
        const float size = std::max(track.size, flex_fraction * track.track.value);
        remaining -= size - track.size;
        track.size = size;
    }

    const auto auto_count = std::ranges::count_if(tracks, [](const auto& t) {
        return t.track.unit == GridUnit::Auto;
    });
    const float extra = stretch && definite && auto_count
        ? std::max(0.0f, remaining) / static_cast<float>(auto_count) : 0;
    const auto distribution = definite && extra == 0 ? spacing(justify, remaining, tracks.size()) : Spacing{};
    float offset = distribution.start;
    for (auto& track : tracks) {
        if (track.track.unit == GridUnit::Auto) track.size += extra;
        track.offset = offset;
        offset += track.size + gap + distribution.between;
    }
    return offset - gap - distribution.between;
}

float grid_span(std::span<const GridTrackSize> tracks, size_t start, size_t count) {
    const auto& end = tracks[start + count - 1];
    return end.offset + end.size - tracks[start].offset;
}

struct Axis {
    bool row;
    float main(Viewport v) const { return row ? v.w : v.h; }
    float cross(Viewport v) const { return row ? v.h : v.w; }
    Viewport size(float main, float cross) const {
        return row ? Viewport{main, cross} : Viewport{cross, main};
    }
    Rect rect(float main, float cross, float extent, float cross_extent) const {
        return row ? Rect{main, cross, extent, cross_extent} : Rect{cross, main, cross_extent, extent};
    }
    float leading(Edges e) const { return row ? e.left : e.top; }
    float trailing(Edges e) const { return row ? e.right : e.bottom; }
    float cross_leading(Edges e) const { return row ? e.top : e.left; }
    float cross_trailing(Edges e) const { return row ? e.bottom : e.right; }
    float min_main(const Style& s) const { return row ? s.min_width : s.min_height; }
    float max_main(const Style& s) const { return row ? s.max_width : s.max_height; }
    float margin(Edges e) const { return leading(e) + trailing(e); }
    float cross_margin(Edges e) const { return cross_leading(e) + cross_trailing(e); }
};

Rect intersection(Rect a, Rect b) {
    const float x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - x),
                  std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - y)};
}

float edge_tolerance(float a, float b) {
    // World transforms and clipping round the same shared edge independently.
    constexpr float rounding = 2 * std::numeric_limits<float>::epsilon();
    return std::max(0.0001f, rounding * std::max(std::abs(a), std::abs(b)));
}

bool separated(float low, float high) {
    return high - low > edge_tolerance(low, high);
}

bool outside(Rect child, Rect parent) {
    return separated(child.x, parent.x) || separated(child.y, parent.y) ||
           separated(parent.x + parent.w, child.x + child.w) ||
           separated(parent.y + parent.h, child.y + child.h);
}

Composite multiply(const Composite& a, const Composite& b) {
    return {a.a * b.a + a.c * b.b, a.b * b.a + a.d * b.b,
            a.a * b.c + a.c * b.d, a.b * b.c + a.d * b.d,
            a.a * b.tx + a.c * b.ty + a.tx, a.b * b.tx + a.d * b.ty + a.ty, 1, 0, 0};
}

Rect transformed(Viewport v, const Composite& m) {
    const float x1 = m.a * v.w, x2 = m.c * v.h, y1 = m.b * v.w, y2 = m.d * v.h;
    const auto [min_x, max_x] = std::minmax({0.0f, x1, x2, x1 + x2});
    const auto [min_y, max_y] = std::minmax({0.0f, y1, y2, y1 + y2});
    return {m.tx + min_x, m.ty + min_y, max_x - min_x, max_y - min_y};
}

constexpr Composite identity{1, 0, 0, 1, 0, 0, 1, 0, 0};


} // namespace

StyleArchetype::StyleArchetype(Style style) : style_(std::move(style)) {
    LayoutPipeline::validate_style(style_);
}

std::shared_ptr<const StyleArchetype> StyleArchetype::create(Style style) {
    return std::make_shared<const StyleArchetype>(std::move(style));
}

size_t LayoutPipeline::hot_node_size() noexcept { return sizeof(Node); }

void LayoutPipeline::validate_style(const Style& s) {
    const float numbers[] = {
        s.width, s.height, s.min_width, s.min_height, s.max_width, s.max_height, s.flex,
        s.gap, s.row_gap, s.column_gap, s.flex_grow, s.flex_shrink, s.flex_basis,
        s.border_width, s.padding.top, s.padding.right, s.padding.bottom,
        s.padding.left, s.margin.top, s.margin.right, s.margin.bottom, s.margin.left,
        s.overlay_x, s.overlay_y, s.font_size, s.composite.a, s.composite.b, s.composite.c,
        s.composite.d, s.composite.tx, s.composite.ty, s.composite.opacity,
        s.composite.scroll_x, s.composite.scroll_y, s.paint.radius,
    };
    if (!std::all_of(std::begin(numbers), std::end(numbers), [](float n) { return std::isfinite(n); }) ||
        s.font_size <= 0 || s.font_variant_numeric > FontVariantNumeric::TabularNums || s.flex < 0 || s.border_width < 0 ||
        s.flex_grow < 0 || s.flex_shrink < -1 || s.flex_basis < -1 ||
        s.row_gap < -1 || s.column_gap < -1 || s.flex_wrap > FlexWrap::WrapReverse ||
        s.direction > Direction::ColumnReverse || s.align > Align::Baseline ||
        s.align_self > Align::Auto || s.align_content > AlignContent::SpaceEvenly ||
        s.display > Display::Grid ||
        s.padding.top < 0 || s.padding.right < 0 || s.padding.bottom < 0 || s.padding.left < 0) {
        throw std::invalid_argument("invalid UI style");
    }
    const auto valid_tracks = [](const auto& tracks) {
        return tracks.size() <= UINT16_MAX && std::ranges::all_of(tracks, [](GridTrack t) {
            return t.unit <= GridUnit::Fr && std::isfinite(t.value) && t.value >= 0 &&
                   (t.unit != GridUnit::Fr || t.value > 0);
        });
    };
    if (!valid_tracks(s.grid_template_columns) || !valid_tracks(s.grid_template_rows) ||
        s.grid_column.span == 0 || s.grid_row.span == 0)
        throw std::invalid_argument("invalid UI grid tracks or span");
}

void* LayoutPipeline::FrameMemory::do_allocate(size_t bytes, size_t alignment) {
    auto* result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    ++allocations;
    return result;
}

void LayoutPipeline::FrameMemory::do_deallocate(void* p, size_t bytes, size_t alignment) {
    std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
}

LayoutPipeline::LayoutPipeline(Viewport viewport, size_t cache_capacity, TextMeasure measure,
                               TextBackend backend, Viewport quantum)
    : viewport_(viewport),
      quantum_(quantum),
      dirty_{std::pmr::vector<NodeId>{&frame_memory_}, std::pmr::vector<NodeId>{&frame_memory_},
             std::pmr::vector<NodeId>{&frame_memory_}, std::pmr::vector<NodeId>{&frame_memory_}},
      text_cache_(cache_capacity, measure, backend),
      measure_bridge_(cache_capacity, backend == TextBackend::Native ? nullptr : measure, backend),
      text_backend_(backend),
      auto_scale_text_cache_(cache_capacity == 256 && measure == nullptr) {
    validate_viewport(viewport);
    if (!std::isfinite(quantum.w) || !std::isfinite(quantum.h) || quantum.w < 0 || quantum.h < 0)
        throw std::invalid_argument("invalid UI layout quantum");
}

LayoutPipeline::LayoutPipeline(Viewport viewport, size_t cache_capacity, TextMeasure measure,
                               Viewport quantum)
    : LayoutPipeline(viewport, cache_capacity, measure, TextBackend::Deterministic, quantum) {}

LayoutPipeline::Node& LayoutPipeline::require_node(NodeId id) {
    auto& n = get(id);
    if (n.removed) throw std::out_of_range("removed UI node");
    return n;
}

const LayoutPipeline::Node& LayoutPipeline::require_node(NodeId id) const {
    const auto& n = get(id);
    if (n.removed) throw std::out_of_range("removed UI node");
    return n;
}

const Style* LayoutPipeline::retain_archetype(const StyleArchetypePtr& archetype) {
    if (!archetype) return &default_style_;
    auto it = archetype_index_.find(archetype.get());
    if (it != archetype_index_.end()) return it->second;
    archetypes_.push_back(archetype);
    const Style* ptr = &archetype->style();
    try {
        archetype_index_.emplace(archetype.get(), ptr);
    } catch (...) {
        archetypes_.pop_back();
        throw;
    }
    return ptr;
}

LayoutPipeline::ColdNodePayload& LayoutPipeline::ensure_cold(NodeId id, Node& n) {
    auto [it, _] = cold_nodes_.try_emplace(id);
    n.has_cold = true;
    return it->second;
}

const LayoutPipeline::ColdNodePayload* LayoutPipeline::find_cold(NodeId id, const Node& n) const noexcept {
    if (!n.has_cold) return nullptr;
    const auto it = cold_nodes_.find(id);
    return it == cold_nodes_.end() ? nullptr : &it->second;
}

void LayoutPipeline::maybe_prune_cold(NodeId id, Node& n) noexcept {
    if (!n.has_cold) return;
    const auto it = cold_nodes_.find(id);
    if (it == cold_nodes_.end()) {
        n.has_cold = false;
        return;
    }
    if (it->second.empty()) {
        cold_nodes_.erase(it);
        n.has_cold = false;
    }
}

std::string_view LayoutPipeline::node_name(NodeId id, const Node& n) const noexcept {
    const auto* cold = find_cold(id, n);
    return cold ? std::string_view(cold->name) : std::string_view{};
}

std::string_view LayoutPipeline::node_role_description(NodeId id, const Node& n) const noexcept {
    const auto* cold = find_cold(id, n);
    return cold ? std::string_view(cold->role_description) : std::string_view{};
}

Style LayoutPipeline::effective_style(NodeId id) const {
    const auto& n = require_node(id);
    Style s = *n.base_style;
    s.paint = n.paint;
    s.composite = n.composite;
    return s;
}

bool LayoutPipeline::is_style_shared(NodeId id) const {
    const auto& n = require_node(id);
    const auto* cold = find_cold(id, n);
    return !cold || !cold->owned_style;
}

bool LayoutPipeline::has_deferred_prepaint_ancestor(const Node& n) const noexcept {
    if (!lazy_prepaint_pending_) return false;
    for (NodeId anc = n.parent; anc != kNoNode; anc = get(anc).parent) {
        if (get(anc).children_prepaint_dirty) return true;
    }
    return false;
}

Rect LayoutPipeline::node_hitbox_rect(NodeId id) const {
    const auto& n = require_node(id);
    if (has_deferred_prepaint_ancestor(n)) flush_deferred_prepaint();
    return n.hitbox_rect;
}

const RetainedNode& LayoutPipeline::node(NodeId id) const {
    const auto& n = require_node(id);
    if (has_deferred_prepaint_ancestor(n)) flush_deferred_prepaint();
    auto& r = nodes_.ensure_retained(id);
    if (n.retained_full_dirty) {
        r.primitive = n.primitive;
        r.style = *n.base_style;
        r.role = n.role;
        r.name.assign(node_name(id, n));
        r.text = n.text;
        r.structural_slot_id = n.structural_slot_id;
        r.accessibility.heading_level =
            n.heading_level ? std::optional<uint8_t>(n.heading_level) : std::nullopt;
        r.accessibility.role_description.assign(node_role_description(id, n));
        n.retained_full_dirty = false;
    }
    if (n.retained_fast_dirty) {
        r.style.paint = n.paint;
        r.style.composite = n.composite;
        r.boundary_flags = n.boundary_flags;
        r.parent = n.parent;
        r.first_child = n.first_child;
        r.next_sibling = n.next_sibling;
        r.bounds = n.bounds;
        r.hitbox = {id, n.hitbox_rect, n.hitbox_z};
        r.inactive = n.inactive;
        n.retained_fast_dirty = false;
    }
    return r;
}

Rect LayoutPipeline::node_bounds(NodeId id) const {
    return require_node(id).bounds;
}

const Style& LayoutPipeline::node_base_style(NodeId id) const {
    return *require_node(id).base_style;
}

const Paint& LayoutPipeline::node_paint(NodeId id) const {
    return require_node(id).paint;
}

const Composite& LayoutPipeline::node_composite(NodeId id) const {
    return require_node(id).composite;
}

std::string_view LayoutPipeline::node_text(NodeId id) const {
    return require_node(id).text;
}

NodeId LayoutPipeline::node_parent(NodeId id) const {
    return require_node(id).parent;
}

bool LayoutPipeline::node_style_equals(NodeId id, const Style& style) const {
    const auto& n = require_node(id);
    return n.paint == style.paint && n.composite == style.composite &&
           same_layout_style(*n.base_style, style);
}

bool LayoutPipeline::contains(NodeId id) const {
    const auto* found = nodes_.find_ptr(id);
    return found && !found->removed;
}

void LayoutPipeline::reserve_frame(size_t nodes, size_t strings, size_t tree_changes) {
    if (nodes <= reserved_nodes_ && strings <= reserved_strings_ && tree_changes <= reserved_tree_changes_) return;
    // Tree ops are budgeted separately.
    constexpr size_t property_ops = 7;
    constexpr size_t max_bytes = UINT32_MAX;
    constexpr size_t header = sizeof(KovaMountBatchHeader), op = sizeof(KovaMountOp);
    if (strings > max_bytes - header || nodes > (max_bytes - header - strings) / (property_ops * op) ||
        tree_changes > (max_bytes - header - strings - nodes * property_ops * op) / op) {
        throw std::length_error("UI frame exceeds MountBatch ABI");
    }
    const auto bytes = header + (nodes * property_ops + tree_changes) * op + strings;
    if (bytes > arena_.capacity()) arena_.reserve(std::max(bytes, std::min(max_bytes, arena_.capacity() * 2)));
    const auto reserve = [](auto& v, size_t count) {
        if (count > v.capacity()) v.reserve(std::max(count, v.capacity() * 2));
    };
    for (auto& queue : dirty_) reserve(queue, nodes);
    for (auto* v : {&retired_, &prepaint_, &subtree_dirty_marked_, &overlap_}) reserve(*v, nodes);
    reserve(overlap_rects_, nodes);
    reserve(tree_changes_, tree_changes);
    reserve(flex_items_, nodes);
    reserve(grid_items_, nodes);
    reserve(flex_lines_, nodes);
    nodes_.reserve_for_count(static_cast<size_t>(next_id_) + nodes);
    reserved_nodes_ = std::max(reserved_nodes_, nodes);
    reserved_strings_ = std::max(reserved_strings_, strings);
    reserved_tree_changes_ = std::max(reserved_tree_changes_, tree_changes);
}

NodeId LayoutPipeline::create_node(NodeId parent, NodeSpec spec, NodeId before) {
    const uint8_t heading_level = spec.accessibility.heading_level.value_or(0);
    validate_accessibility(spec.role, spec.accessibility.heading_level);
    std::unique_ptr<Style> custom_style;
    Paint paint{};
    Composite composite{};
    if (spec.style_archetype) {
        if (spec.style == Style{}) {
            paint = spec.style_archetype->style().paint;
            composite = spec.style_archetype->style().composite;
        } else {
            validate_style(spec.style);
            paint = spec.style.paint;
            composite = spec.style.composite;
            if (!same_layout_style(spec.style, spec.style_archetype->style())) {
                custom_style = std::make_unique<Style>(std::move(spec.style));
            }
        }
    } else {
        validate_style(spec.style);
        paint = spec.style.paint;
        composite = spec.style.composite;
        if (!same_layout_style(spec.style, default_style_)) {
            custom_style = std::make_unique<Style>(std::move(spec.style));
        }
    }
    const NodeId id = create_hir_node(
        parent, before, spec.primitive, spec.role, heading_level, spec.structural_slot_id,
        spec.boundary_flags, spec.style_archetype, std::move(custom_style), paint, composite,
        std::move(spec.name), std::move(spec.text), std::move(spec.accessibility.role_description),
        std::move(spec.virtual_accessibility));
    get(id).hir_owned = false;
    return id;
}

NodeId LayoutPipeline::create_hir_node(
    NodeId parent, NodeId before, PrimitiveKind primitive, Role role, uint8_t heading_level,
    uint32_t structural_slot_id, uint8_t boundary_flags, const StyleArchetypePtr& archetype,
    std::unique_ptr<Style> custom_style, Paint paint, const Composite& composite,
    std::string name, std::string text, std::string role_description,
    VirtualAccessibilityProvider virtual_a11y) {
    if ((parent == kNoNode && (root_ != kNoNode || before != kNoNode)) ||
        (parent != kNoNode && !contains(parent)) ||
        (before != kNoNode && require_node(before).parent != parent)) {
        throw std::invalid_argument("invalid UI node placement");
    }
    if (next_id_ == kNoNode) throw std::length_error("UI node IDs exhausted");
    const uint32_t depth = parent == kNoNode ? 1 : static_cast<uint32_t>(get(parent).depth) + 1;
    if (depth > view_backend::kMaxViewDepth) throw std::length_error("UI tree exceeds maximum depth");
    validate_paint_and_composite(paint, composite);
    const size_t strings = string_bytes_ + name.size() + text.size() + role_description.size();
    reserve_frame(nodes_.size() + 1, strings, tree_changes_.size() + 1);

    const Style* shared_base = custom_style ? nullptr : retain_archetype(archetype);
    const bool needs_cold = custom_style || !name.empty() || !role_description.empty();
    const NodeId id = next_id_;
    if (needs_cold) {
        ColdNodePayload payload;
        payload.owned_style = std::move(custom_style);
        payload.name = std::move(name);
        payload.role_description = std::move(role_description);
        cold_nodes_.insert_or_assign(id, std::move(payload));
    }
    Node* n_ptr = nullptr;
    try {
        n_ptr = &nodes_.emplace(id);
    } catch (...) {
        if (needs_cold) cold_nodes_.erase(id);
        throw;
    }
    auto& n = *n_ptr;
    n.primitive = primitive;
    n.role = role;
    n.heading_level = heading_level;
    n.structural_slot_id = structural_slot_id;
    n.boundary_flags = boundary_flags;
    n.has_cold = needs_cold;
    n.hir_owned = true;
    n.base_style = shared_base ? shared_base : cold_nodes_.at(id).owned_style.get();
    n.paint = paint;
    n.composite = composite;
    n.text = std::move(text);

    if (virtual_a11y) {
        try {
            set_virtual_accessibility(id, std::move(virtual_a11y));
        } catch (...) {
            if (needs_cold) cold_nodes_.erase(id);
            nodes_.erase(id);
            throw;
        }
    }
    ++next_id_;
    n.depth = static_cast<uint16_t>(depth);
    n.declared_boundaries = n.boundary_flags;
    // Older HIR used the rigid flag for every flex child. Derive it from layout instead.
    if (n.base_style->flex > 0) n.declared_boundaries &= ~BOUNDARY_RELAYOUT_RIGID;
    n.fingerprint = TextFingerprint::of(n.text);
    if (has_text(n.primitive)) {
        ++text_node_count_;
        if (auto_scale_text_cache_ && text_node_count_ > 128) {
            const size_t target = std::min<size_t>(4096, text_node_count_ * 4);
            if (target > measure_bridge_.capacity()) measure_bridge_.ensure_min_capacity(target);
        }
    }
    link(id, parent, before);
    n.boundary_flags = boundaries(n);
    string_bytes_ = strings;
    n.repaint_layer = (n.boundary_flags & BOUNDARY_REPAINT_LAYER)
        ? id : (parent == kNoNode ? id : get(parent).repaint_layer);
    tree_changes_.push_back({CreateNode, id, {parent, before}});
    queue(id, DIRTY_PAINT);
    queue(id, DIRTY_COMPOSITE);
    const NodeId dirty_target = parent == kNoNode ? id : parent;
    if (!(get(dirty_target).pending & bit(DIRTY_TREE))) mark_dirty(dirty_target, DIRTY_TREE);
    return id;
}

LayoutPipeline::~LayoutPipeline() {
    // Native hosts can retain the sidecar after the originating scene closes.
    accessibility_->close();
}

void LayoutPipeline::set_virtual_accessibility(NodeId id, VirtualAccessibilityProvider provider) {
    if (lazy_prepaint_pending_) flush_deferred_prepaint();
    auto& node = require_node(id);
    if (provider && node.primitive != PrimitiveKind::Canvas && node.primitive != PrimitiveKind::View) {
        throw std::invalid_argument("virtual accessibility requires a Canvas or View");
    }
    const bool was_attached = node.has_virtual_accessibility;
    const bool attached = bool(provider);
    accessibility_->set_provider(id, std::move(provider));
    node.has_virtual_accessibility = attached;
    if (attached && !was_attached) ++active_geometry_observers_;
    else if (!attached && was_attached) --active_geometry_observers_;
    if (attached) {
        const bool visible = node.composite_visible && !node.inactive_in_tree;
        Composite clean_world = node.world;
        clean_world.scroll_x = clean_world.scroll_y = 0;
        accessibility_->update_geometry(id, clean_world, visible ? node.hitbox_rect : Rect{});
    }
}

void LayoutPipeline::link(NodeId id, NodeId parent, NodeId before) {
    auto& n = get(id);
    n.parent = parent;
    n.retained_fast_dirty = true;
    if (parent == kNoNode) {
        root_ = id;
        return;
    }
    auto& p = get(parent);
    n.prev_sibling = before == kNoNode ? p.last_child : get(before).prev_sibling;
    n.next_sibling = before;
    if (n.prev_sibling != kNoNode) {
        auto& prev = get(n.prev_sibling);
        prev.next_sibling = id;
        prev.retained_fast_dirty = true;
    } else {
        p.first_child = id;
        p.retained_fast_dirty = true;
    }
    if (before != kNoNode) get(before).prev_sibling = id;
    else p.last_child = id;
}

void LayoutPipeline::unlink(NodeId id) {
    auto& n = get(id);
    n.retained_fast_dirty = true;
    if (n.parent == kNoNode) {
        root_ = kNoNode;
        return;
    }
    auto& p = get(n.parent);
    if (n.prev_sibling != kNoNode) {
        auto& prev = get(n.prev_sibling);
        prev.next_sibling = n.next_sibling;
        prev.retained_fast_dirty = true;
    } else {
        p.first_child = n.next_sibling;
        p.retained_fast_dirty = true;
    }
    if (n.next_sibling != kNoNode) get(n.next_sibling).prev_sibling = n.prev_sibling;
    else p.last_child = n.prev_sibling;
}

void LayoutPipeline::retire_subtree(NodeId id) {
    auto& n = get(id);
    for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
        retire_subtree(child);
    }
    if (!n.removed && has_text(n.primitive) && text_node_count_ > 0) --text_node_count_;
    if (n.prepared) measure_bridge_.recycle_if_unique(std::move(n.prepared));
    n.removed = true;
    n.children_prepaint_dirty = false;
    if (n.has_virtual_accessibility) {
        accessibility_->remove_provider(id);
        --active_geometry_observers_;
        n.has_virtual_accessibility = false;
    }
    if (n.has_shader) {
        --active_geometry_observers_;
        n.has_shader = false;
    }
    overflow_count_ -= n.overflow;
    overlap_count_ -= n.overlap;
    retired_.push_back(id);
}

void LayoutPipeline::reserve_node_removals(size_t count) {
    reserve_frame(nodes_.size(), string_bytes_, tree_changes_.size() + count);
}

void LayoutPipeline::remove_node(NodeId id) {
    const NodeId parent = require_node(id).parent;
    reserve_node_removals(1);
    unlink(id);
    retire_subtree(id);
    tree_changes_.push_back({RemoveNode, id, {parent, kNoNode}});
    if (parent != kNoNode) mark_dirty(parent, DIRTY_TREE);
}

void LayoutPipeline::reorder_children(NodeId parent, std::span<const NodeId> order) {
    const auto& p = require_node(parent);
    if (order.empty() && p.first_child == kNoNode) return;
    std::unordered_map<NodeId, size_t> old_positions;
    old_positions.reserve(order.size());
    for (NodeId id = p.first_child; id != kNoNode; id = get(id).next_sibling) {
        const size_t pos = old_positions.size();
        old_positions.emplace(id, pos);
    }
    if (old_positions.size() != order.size()) throw std::invalid_argument("incomplete UI child order");

    std::vector<size_t> positions, tails;
    positions.reserve(order.size());
    tails.reserve(order.size());
    std::vector<size_t> previous(order.size(), order.size());
    for (size_t i = 0; i < order.size(); ++i) {
        auto old = old_positions.find(order[i]);
        if (old == old_positions.end()) throw std::invalid_argument("unknown or duplicate UI child");
        const size_t pos = old->second;
        old_positions.erase(old);
        positions.push_back(pos);
        const auto tail = std::lower_bound(tails.begin(), tails.end(), pos, [&](size_t j, size_t v) {
            return positions[j] < v;
        });
        if (tail != tails.begin()) previous[i] = *(tail - 1);
        if (tail == tails.end()) tails.push_back(i);
        else *tail = i;
    }
    if (tails.size() == order.size()) return;
    reserve_frame(nodes_.size(), string_bytes_, tree_changes_.size() + order.size() - tails.size());
    size_t keep = tails.back();
    NodeId before = kNoNode;
    for (size_t i = order.size(); i-- > 0;) {
        const NodeId id = order[i];
        if (i == keep) {
            keep = previous[i];
        } else {
            unlink(id);
            link(id, parent, before);
            tree_changes_.push_back({MoveNode, id, {parent, before}});
        }
        before = id;
    }
    mark_dirty(parent, DIRTY_TREE);
}

void LayoutPipeline::set_style(NodeId id, Style style) {
    auto& n = require_node(id);
    validate_style(style);
    const bool layout_unchanged = same_layout_style(*n.base_style, style);
    if (layout_unchanged && n.paint == style.paint && n.composite == style.composite) return;

    Style old = *n.base_style;
    old.paint = n.paint;
    old.composite = n.composite;
    const uint8_t old_flags = n.boundary_flags;

    if (!layout_unchanged) {
        if (same_layout_style(style, default_style_)) {
            n.base_style = &default_style_;
            if (n.has_cold) {
                cold_nodes_[id].owned_style.reset();
                maybe_prune_cold(id, n);
            }
        } else {
            auto& cold = ensure_cold(id, n);
            if (cold.owned_style) *cold.owned_style = style;
            else cold.owned_style = std::make_unique<Style>(style);
            n.base_style = cold.owned_style.get();
        }
        n.retained_full_dirty = true;
    }
    n.paint = style.paint;
    n.composite = style.composite;
    n.retained_fast_dirty = true;
    n.boundary_flags = boundaries(n);
    if ((old_flags ^ n.boundary_flags) & BOUNDARY_REPAINT_LAYER) {
        n.layer_dirty = true;
        update_layers(id, n.parent == kNoNode ? id : get(n.parent).repaint_layer);
        queue(id, DIRTY_PAINT);
    }
    if (old.paint != style.paint) {
        if (old.paint.radius != style.paint.radius) update_shader_geometry(id, n);
        mark_dirty(id, DIRTY_PAINT);
    }
    if (old.composite != style.composite) {
        const auto& a = old.composite;
        const auto& b = style.composite;
        if (a.scroll_x != b.scroll_x) n.scroll_changes |= KOVA_MOUNT_SCROLL_X_CHANGED;
        if (a.scroll_y != b.scroll_y) n.scroll_changes |= KOVA_MOUNT_SCROLL_Y_CHANGED;
        if ((a.opacity > 0) != (b.opacity > 0)
            || std::tie(a.a, a.b, a.c, a.d, a.tx, a.ty, a.scroll_x, a.scroll_y) !=
            std::tie(b.a, b.b, b.c, b.d, b.tx, b.ty, b.scroll_x, b.scroll_y)) schedule_prepaint(id);
        if (n.has_deferred_layout_children && (a.scroll_x != b.scroll_x || a.scroll_y != b.scroll_y)) {
            materialize_visible_deferred_children(id);
        }
        queue(id, DIRTY_COMPOSITE);
    }
    if (old.font_token != style.font_token || old.font_size != style.font_size ||
        old.font_variant_numeric != style.font_variant_numeric) n.text_dirty = true;
    const bool external = !same_external_size(old, style);
    old.paint = style.paint;
    old.composite = style.composite;
    old.repaint_boundary = style.repaint_boundary;
    if (old != style) {
        // A boundary's external sizing is negotiated by its parent. Its
        // internal dirtiness still stops at the first rigid ancestor.
        mark_dirty(external && n.parent != kNoNode ? n.parent : id, DIRTY_LAYOUT);
    }
}

void LayoutPipeline::set_style_archetype(NodeId id, const StyleArchetypePtr& archetype) {
    if (!archetype) throw std::invalid_argument("null UI style archetype");
    auto& n = require_node(id);
    const Style& target = archetype->style();
    const Style* next_base = retain_archetype(archetype);
    const bool layout_unchanged = (n.base_style == next_base) || same_layout_style(*n.base_style, target);
    if (layout_unchanged && n.paint == target.paint && n.composite == target.composite) {
        n.base_style = next_base;
        if (n.has_cold) {
            cold_nodes_[id].owned_style.reset();
            maybe_prune_cold(id, n);
        }
        return;
    }
    Style old = *n.base_style;
    old.paint = n.paint;
    old.composite = n.composite;
    const uint8_t old_flags = n.boundary_flags;

    n.base_style = next_base;
    if (n.has_cold) {
        cold_nodes_[id].owned_style.reset();
        maybe_prune_cold(id, n);
    }
    n.paint = target.paint;
    n.composite = target.composite;
    n.retained_full_dirty = true;
    n.retained_fast_dirty = true;
    n.boundary_flags = boundaries(n);
    if ((old_flags ^ n.boundary_flags) & BOUNDARY_REPAINT_LAYER) {
        n.layer_dirty = true;
        update_layers(id, n.parent == kNoNode ? id : get(n.parent).repaint_layer);
        queue(id, DIRTY_PAINT);
    }
    if (old.paint != target.paint) {
        if (old.paint.radius != target.paint.radius) update_shader_geometry(id, n);
        mark_dirty(id, DIRTY_PAINT);
    }
    if (old.composite != target.composite) {
        const auto& a = old.composite;
        const auto& b = target.composite;
        if (a.scroll_x != b.scroll_x) n.scroll_changes |= KOVA_MOUNT_SCROLL_X_CHANGED;
        if (a.scroll_y != b.scroll_y) n.scroll_changes |= KOVA_MOUNT_SCROLL_Y_CHANGED;
        if ((a.opacity > 0) != (b.opacity > 0)
            || std::tie(a.a, a.b, a.c, a.d, a.tx, a.ty, a.scroll_x, a.scroll_y) !=
            std::tie(b.a, b.b, b.c, b.d, b.tx, b.ty, b.scroll_x, b.scroll_y)) schedule_prepaint(id);
        queue(id, DIRTY_COMPOSITE);
    }
    if (old.font_token != target.font_token || old.font_size != target.font_size ||
        old.font_variant_numeric != target.font_variant_numeric) n.text_dirty = true;
    const bool external = !same_external_size(old, target);
    old.paint = target.paint;
    old.composite = target.composite;
    old.repaint_boundary = target.repaint_boundary;
    if (old != target) {
        mark_dirty(external && n.parent != kNoNode ? n.parent : id, DIRTY_LAYOUT);
    }
}

void LayoutPipeline::set_paint(NodeId id, Paint paint) {
    auto& n = require_node(id);
    if (!std::isfinite(paint.radius)) throw std::invalid_argument("invalid UI style");
    if (n.paint == paint) return;
    const bool radius_changed = n.paint.radius != paint.radius;
    n.paint = paint;
    n.retained_fast_dirty = true;
    if (radius_changed) update_shader_geometry(id, n);
    mark_dirty(id, DIRTY_PAINT);
}

void LayoutPipeline::update_shader_geometry(NodeId id, const Node& n) noexcept {
    const auto* cold = find_cold(id, n);
    if (cold && cold->shader) {
        cold->shader->set_geometry({0, 0, n.bounds.w, n.bounds.h},
                                   n.composite_visible ? n.hitbox_rect : Rect{}, n.paint.radius);
    }
}

void LayoutPipeline::set_canvas_tape(NodeId id, CanvasTape tape) {
    auto& n = require_node(id);
    if (n.primitive != PrimitiveKind::Canvas)
        throw std::invalid_argument("canvas tape requires a Canvas node");
    const auto* existing = find_cold(id, n);
    if (existing ? std::ranges::equal(existing->canvas_bytes, tape.bytes) : tape.bytes.empty()) return;
    validate_canvas_tape(tape);
    std::vector<std::byte> bytes(tape.bytes.begin(), tape.bytes.end());
    if (bytes.empty()) {
        if (n.has_cold) {
            cold_nodes_[id].canvas_bytes.clear();
            maybe_prune_cold(id, n);
        }
    } else {
        ensure_cold(id, n).canvas_bytes.swap(bytes);
    }
    mark_dirty(id, DIRTY_PAINT);
}

CanvasTape LayoutPipeline::canvas_tape(NodeId id) const {
    const auto& n = require_node(id);
    if (n.primitive != PrimitiveKind::Canvas)
        throw std::invalid_argument("canvas tape requires a Canvas node");
    const auto* cold = find_cold(id, n);
    if (!cold) return {};
    return {cold->canvas_bytes};
}

void LayoutPipeline::set_shader(NodeId id, std::unique_ptr<ShaderView> shader) {
    if (lazy_prepaint_pending_) flush_deferred_prepaint();
    auto& n = require_node(id);
    const bool was_attached = n.has_shader;
    const bool attached = bool(shader);
    n.has_shader = attached;
    if (attached && !was_attached) ++active_geometry_observers_;
    else if (!attached && was_attached) --active_geometry_observers_;
    if (shader) {
        ensure_cold(id, n).shader = std::move(shader);
        update_shader_geometry(id, n);
    } else if (n.has_cold) {
        cold_nodes_[id].shader.reset();
        maybe_prune_cold(id, n);
    }
    mark_dirty(id, DIRTY_PAINT);
}

ShaderView* LayoutPipeline::shader(NodeId id) {
    auto& n = require_node(id);
    const auto* cold = find_cold(id, n);
    return cold ? cold->shader.get() : nullptr;
}

const ShaderView* LayoutPipeline::shader(NodeId id) const {
    const auto& n = require_node(id);
    const auto* cold = find_cold(id, n);
    return cold ? cold->shader.get() : nullptr;
}

void LayoutPipeline::sync_scroll_offset(NodeId id, ScrollAxis axis, float offset) {
    auto* found = nodes_.find_ptr(id);
    if (!found || found->removed || !scrolls(found->primitive) ||
        !std::isfinite(offset)) return;
    auto& n = *found;
    auto& composite = n.composite;
    const bool horizontal = axis == ScrollAxis::X;
    auto& current = horizontal ? composite.scroll_x : composite.scroll_y;
    const auto changed = horizontal ? KOVA_MOUNT_SCROLL_X_CHANGED : KOVA_MOUNT_SCROLL_Y_CHANGED;
    n.scroll_changes &= ~changed;
    if (current == offset) return;
    current = offset;
    n.retained_fast_dirty = true;
    if (n.has_deferred_layout_children) materialize_visible_deferred_children(id);
    schedule_prepaint(id);
}

void LayoutPipeline::set_text(NodeId id, std::string_view text) {
    auto& n = require_node(id);
    if (n.text == text) return;
    set_text_prehashed(id, text, TextFingerprint::of(text));
}

void LayoutPipeline::set_text_spans(NodeId id, std::span<const TextSpanRun> spans) {
    auto& n = require_node(id);
    const auto* existing = find_cold(id, n);
    const size_t old_bytes = existing ? existing->text_spans.size() * sizeof(TextSpanRun) : 0;
    if (existing) {
        if (existing->text_spans.size() == spans.size() &&
            std::equal(existing->text_spans.begin(), existing->text_spans.end(), spans.begin())) {
            return;
        }
    } else if (spans.empty()) {
        return;
    }
    const size_t new_bytes = spans.size() * sizeof(TextSpanRun);
    const size_t next_strings = string_bytes_ - old_bytes + new_bytes;
    reserve_frame(nodes_.size(), next_strings, tree_changes_.size());
    if (spans.empty()) {
        cold_nodes_[id].text_spans.clear();
        maybe_prune_cold(id, n);
    } else {
        auto& dst = ensure_cold(id, n).text_spans;
        dst.assign(spans.begin(), spans.end());
    }
    string_bytes_ = next_strings;
    n.text_spans_dirty = true;
    mark_dirty(id, DIRTY_PAINT);
}

std::span<const TextSpanRun> LayoutPipeline::node_text_spans(NodeId id) const {
    const auto& n = require_node(id);
    const auto* cold = find_cold(id, n);
    if (!cold) return {};
    return cold->text_spans;
}

void LayoutPipeline::set_text_prehashed(NodeId id, std::string_view text, TextFingerprint content) {
    auto& n = require_node(id);
    if (n.fingerprint == content && n.text == text) return;
    const size_t strings = string_bytes_ - n.text.size() + text.size();
    reserve_frame(nodes_.size(), strings, tree_changes_.size());
    const auto digit = [](char ch) { return ch >= '0' && ch <= '9'; };
    const auto& s = *n.base_style;
    bool same_metrics = n.mounted && has_text(n.primitive) &&
        text_numeric(s) == FontVariantNumeric::TabularNums &&
        std::ranges::equal(n.text, text, [&](char a, char b) { return a == b || (digit(a) && digit(b)); });
    if (same_metrics && n.prepared && text_backend_ == TextBackend::Native) {
        const auto prepare = [&](std::string_view value, TextFingerprint fingerprint, float width) {
            return measure_bridge_.lookup(value, fingerprint, s.font_token, s.font_size, width,
                                          FontVariantNumeric::TabularNums).prepared;
        };
        const auto matches = [](const auto& a, const auto& b) {
            return a->bounds == b->bounds && a->first_baseline == b->first_baseline;
        };
        // Check the fitted text and its intrinsic contribution to parent sizing.
        same_metrics = matches(n.prepared, prepare(text, content, n.text_box.w)) &&
                       matches(prepare(n.text, n.fingerprint, infinity), prepare(text, content, infinity));
    }
    if (n.text.capacity() < text.size()) {
        n.text.reserve(std::max<size_t>(64, std::bit_ceil(text.size())));
    }
    n.text.assign(text);
    string_bytes_ = strings;
    n.fingerprint = content;
    n.text_dirty = true;
    n.retained_full_dirty = true;
    if (same_metrics) queue(id, DIRTY_PAINT);
    else mark_dirty(id, DIRTY_LAYOUT);
}

void LayoutPipeline::set_name(NodeId id, std::string_view name) {
    auto& n = require_node(id);
    const auto current = node_name(id, n);
    if (current == name) return;
    const size_t strings = string_bytes_ - current.size() + name.size();
    reserve_frame(nodes_.size(), strings, tree_changes_.size());
    if (name.empty()) {
        if (n.has_cold) {
            cold_nodes_[id].name.clear();
            maybe_prune_cold(id, n);
        }
    } else {
        auto& dst_name = ensure_cold(id, n).name;
        if (dst_name.capacity() < name.size()) {
            dst_name.reserve(std::max<size_t>(64, std::bit_ceil(name.size())));
        }
        dst_name.assign(name);
    }
    string_bytes_ = strings;
    n.retained_full_dirty = true;
    if (n.mounted) {
        n.name_dirty = true;
        queue(id, DIRTY_PAINT);
    }
}

void LayoutPipeline::resize(Viewport viewport) {
    validate_viewport(viewport);
    if (viewport == viewport_) return;
    viewport_ = viewport;
    if (root_ != kNoNode) queue(root_, DIRTY_LAYOUT);
}

void LayoutPipeline::set_environment(LayoutEnvironment environment) {
    const auto& s = environment.safe_area;
    const float insets[] = {s.top, s.right, s.bottom, s.left, environment.keyboard.bottom};
    if (!std::ranges::all_of(insets, [](float v) { return std::isfinite(v) && v >= 0; }))
        throw std::invalid_argument("invalid UI environment inset");
    if (environment == environment_) return;
    environment_ = environment;
    if (root_ != kNoNode) queue(root_, DIRTY_LAYOUT);
}

Edges LayoutPipeline::effective_padding(const Style& style) const {
    const auto safe = style.use_safe_area ? environment_.safe_area : SafeAreaInsets{};
    const float keyboard = style.use_keyboard_inset ? environment_.keyboard.bottom : 0;
    // Both bottom insets are measured from the viewport's bottom edge.
    return {style.padding.top + safe.top, style.padding.right + safe.right,
            style.padding.bottom + std::max(safe.bottom, keyboard), style.padding.left + safe.left};
}

void LayoutPipeline::set_subtree_inactive(NodeId id, bool inactive) {
    auto& n = require_node(id);
    if (n.inactive == inactive) return;
    n.inactive = inactive;
    n.retained_fast_dirty = true;
    schedule_prepaint(id);
}

void LayoutPipeline::queue(NodeId id, DirtyTier tier) {
    auto& n = get(id);
    if (!(n.pending & bit(tier))) {
        n.pending |= bit(tier);
        dirty_[static_cast<size_t>(tier)].push_back(id);
    }
}

bool LayoutPipeline::definite_extent(const Node& node, bool width) const {
    // Follow inherited constraints back to an explicit extent or the viewport.
    for (const Node* n = &node; n->parent != kNoNode;) {
        const auto& ns = *n->base_style;
        const auto& parent = get(n->parent);
        const auto& ps = *parent.base_style;
        if (ps.display == Display::Grid)
            return (width ? ns.width : ns.height) >= 0;
        const bool main = width == is_row(ps.direction);
        const bool overlay = n->primitive == PrimitiveKind::Overlay;
        const bool unbounded = main && scrolls(parent.primitive) && !overlay;
        const bool flexed = main && ns.flex > 0 && !unbounded && !overlay;
        if (!flexed) {
            if ((width ? ns.width : ns.height) >= 0) return true;
            const bool stretched = !main && ps.flex_wrap == FlexWrap::NoWrap &&
                alignment(ps, ns) == Align::Stretch;
            if (!stretched && !(sized_by_parent(n->primitive, ns) && !unbounded)) return false;
        }
        n = &parent;
    }
    return true; // The root is sized by its style or the viewport.
}

bool LayoutPipeline::relayout_stops_here(const Node& node) const {
    const auto& style = *node.base_style;
    if ((style.width >= 0 && style.height >= 0) || sized_by_parent(node.primitive, style)) return true;
    const bool declared_rigid = (node.declared_boundaries & BOUNDARY_RELAYOUT_RIGID) != 0;
    if (node.parent == kNoNode) return declared_rigid;
    const bool flex = style.flex > 0;
    if (!flex && !declared_rigid) return false;
    const auto& parent = get(node.parent);
    const auto& ps = *parent.base_style;
    if (ps.display == Display::Grid || ps.flex_wrap != FlexWrap::NoWrap) return false;
    const bool row = is_row(ps.direction);
    // A flag inferred at lowering may no longer hold after an alignment or size change.
    const bool cross_solved = (row ? style.height : style.width) >= 0 ||
                              (alignment(ps, style) == Align::Stretch && definite_extent(parent, !row));
    return cross_solved && (flex ? !scrolls(parent.primitive) && definite_extent(parent, row)
                                 : (row ? style.width : style.height) >= 0);
}

uint8_t LayoutPipeline::boundaries(const Node& node) const {
    uint8_t flags = node.declared_boundaries & ~BOUNDARY_RELAYOUT_RIGID;
    if (relayout_stops_here(node)) flags |= BOUNDARY_RELAYOUT_RIGID;
    if (node.base_style->repaint_boundary || scrolls(node.primitive) || node.primitive == PrimitiveKind::Canvas)
        flags |= BOUNDARY_REPAINT_LAYER;
    return flags;
}

void LayoutPipeline::mark_dirty(NodeId id, DirtyTier tier) {
    require_node(id);
    switch (tier) {
    case DIRTY_PAINT:
        get(id).paint_dirty = true;
        [[fallthrough]];
    case DIRTY_COMPOSITE:
        queue(id, tier);
        return;
    case DIRTY_LAYOUT:
    case DIRTY_TREE: {
        const uint8_t mask = bit(tier);
        for (const auto* n = &get(id); n->parent != kNoNode; n = &get(id)) {
            if (n->pending & mask) return;
            if (relayout_stops_here(*n)) break;
            id = n->parent;
        }
        queue(id, tier);
        return;
    }
    }
    throw std::invalid_argument("invalid UI dirty tier");
}

void LayoutPipeline::update_layers(NodeId id, NodeId inherited) {
    auto& n = get(id);
    n.repaint_layer = (n.boundary_flags & BOUNDARY_REPAINT_LAYER) ? id : inherited;
    for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
        update_layers(child, n.repaint_layer);
    }
}

void LayoutPipeline::repaint(NodeId id) {
    auto& layer = get(get(id).repaint_layer);
    if (layer.paint_frame != frame_) {
        layer.paint_frame = frame_;
        ++trace_.repaint_layers;
    }
}

void LayoutPipeline::emit(NodeId id, MountOpcode opcode) {
    auto& n = get(id);
    const auto& s = *n.base_style;
    KovaMountOp op{};
    std::memset(&op, 0, sizeof(op));
    op.opcode = static_cast<uint8_t>(opcode);
    op.node_id = id;
    switch (opcode) {
    case SetComposite:
        op.payload.composite = n.composite;
        op.reserved[0] = KOVA_MOUNT_HAS_SCROLL_FLAGS | n.scroll_changes;
        n.scroll_changes = 0;
        ++trace_.composite_ops;
        break;
    case SetPaint: op.payload.paint = n.paint; break;
    case SetBounds: op.payload.bounds = {n.bounds, s.border_width, n.paint_order}; break;
    case SetText:
        op.payload.text = {arena_.copy_string(n.text), s.font_token, s.font_size,
                           arena_.add_prepared_text(n.prepared), n.text_box.x, n.text_box.y,
                           text_numeric(s) == FontVariantNumeric::TabularNums};
        break;
    case SetName: op.payload.name = arena_.copy_string(node_name(id, n)); break;
    case SetTextSpans: op.payload.text_spans = arena_.copy_text_spans(node_text_spans(id)); break;
    case SetRepaintLayer: op.payload.repaint_layer = (n.boundary_flags & BOUNDARY_REPAINT_LAYER) != 0; break;
    default: throw std::logic_error("invalid UI property operation");
    }
    arena_.push(op);
}

void LayoutPipeline::emit_tree(const TreeChange& change) {
    auto& n = get(change.id);
    KovaMountOp op{};
    std::memset(&op, 0, sizeof(op));
    op.opcode = static_cast<uint8_t>(change.opcode);
    op.node_id = change.id;
    if (change.opcode == CreateNode) {
        n.boundary_flags = boundaries(n);
        n.retained_fast_dirty = true;
        const auto role_desc = node_role_description(change.id, n);
        op.payload.create = {change.placement, n.structural_slot_id, static_cast<uint8_t>(n.primitive),
                             static_cast<uint8_t>(n.role), n.boundary_flags, n.heading_level,
                             arena_.copy_string(node_name(change.id, n)),
                             role_desc.empty() ? KovaMountString{} : arena_.copy_string(role_desc)};
    } else if (change.opcode == MoveNode) {
        op.payload.move = change.placement;
    }
    arena_.push(op);
    if (!n.removed) repaint(change.id);
    else if (change.opcode == RemoveNode && contains(change.placement.parent)) {
        repaint(change.placement.parent);
    }
}

bool LayoutPipeline::covered(NodeId id, uint8_t flags) const {
    for (id = get(id).parent; id != kNoNode; id = get(id).parent) {
        if (get(id).pending & flags) return true;
    }
    return false;
}

Viewport LayoutPipeline::measure(NodeId id, Viewport available, Viewport forced) {
    auto& n = get(id);
    const auto& s = *n.base_style;
    if (has_text(n.primitive) && !sized_by_parent(n.primitive, s) && !std::isnan(available.h)) {
        available.h = infinity;
    }
    if (n.measure_frame == frame_ && n.measure_offer == available && n.measure_forced == forced)
        return n.measured;
    Viewport result{forced.w < 0 ? s.width : forced.w, forced.h < 0 ? s.height : forced.h};
    if (sized_by_parent(n.primitive, s)) {
        if (result.w < 0 && std::isfinite(available.w)) result.w = available.w;
        if (result.h < 0 && std::isfinite(available.h)) result.h = available.h;
    }
    const bool auto_w = result.w < 0, auto_h = result.h < 0;
    if (auto_w || auto_h) {
        const Viewport limit_box = clamp_size(s, {auto_w ? available.w : result.w, auto_h ? available.h : result.h});
        const auto insets = box_insets(effective_padding(s), s.border_width, quantum_);
        const auto inner = insets.content_size(limit_box);
        Viewport content{};
        if (has_text(n.primitive)) {
            const auto shape = measure_text(n, inner.w).bounds;
            content = {shape.w, shape.h};
        } else if (s.display == Display::Grid) {
            content = layout_grid(id, {0, 0, inner.w, inner.h}, false, !auto_w, !auto_h);
        } else if (s.display == Display::Flex || s.flex_wrap != FlexWrap::NoWrap) {
            const bool row = is_row(s.direction);
            content = layout_flex(id, {0, 0, inner.w, inner.h}, false,
                                  row ? !auto_w : !auto_h, row ? !auto_h : !auto_w);
        } else {
            const Axis axis{is_row(s.direction)};
            float main = 0, cross = 0;
            size_t count = 0;
            for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
                const auto& c = get(child);
                if (c.primitive == PrimitiveKind::Overlay) continue;
                const auto& margin = c.base_style->margin;
                const auto size = measure(child, {std::max(0.0f, inner.w - margin.left - margin.right),
                                                  std::max(0.0f, inner.h - margin.top - margin.bottom)});
                main += axis.main(size) + axis.margin(margin);
                cross = std::max(cross, axis.cross(size) + axis.cross_margin(margin));
                ++count;
            }
            if (count > 1) main += static_cast<float>(count - 1) * (axis.row ? column_gap(s) : row_gap(s));
            content = axis.size(main, cross);
        }
        if (auto_w) result.w = content.w + insets.total.w;
        if (auto_h) result.h = content.h + insets.total.h;
    }
    n.measure_frame = frame_;
    n.measure_offer = available;
    n.measure_forced = forced;
    n.measured = clamp_size(s, result);
    return n.measured;
}

TextMeasureBridge::Result LayoutPipeline::measure_text(const Node& n, float width) {
    const auto& s = *n.base_style;
    const auto numeric = text_numeric(s);
    if (commit_mru_.active && std::isfinite(s.font_size) && s.font_size > 0 && !std::isnan(width)) {
        if (commit_mru_.slots.empty()) {
            commit_mru_.slots.resize(CommitTextMru::kSlots);
            commit_mru_.prepared_slots.reserve(CommitTextMru::kSlots);
            if (commit_mru_.stamp == 0) commit_mru_.stamp = 1;
        }
        const float clamped_w = std::max(0.0f, width);
        const uint32_t size_bits = std::bit_cast<uint32_t>(s.font_size);
        const uint32_t w_bits = std::bit_cast<uint32_t>(clamped_w);
        const uint64_t gen = measure_bridge_.generation_relaxed();
        if (gen != commit_mru_.generation) {
            for (const uint16_t idx : commit_mru_.prepared_slots) {
                commit_mru_.slots[idx].in_prepared_list = false;
                commit_mru_.slots[idx].result.prepared.reset();
            }
            commit_mru_.prepared_slots.clear();
            commit_mru_.generation = gen;
            commit_mru_.advance_stamp();
        }
        const uint64_t mix = n.fingerprint.hash ^ (uint64_t{w_bits} * 0x9e3779b97f4a7c15ull) ^
                             (uint64_t{size_bits} << 16) ^ uint64_t{s.font_token} ^
                             (static_cast<uint64_t>(numeric) << 8);
        const size_t base_idx = static_cast<size_t>((mix ^ (mix >> 32)) & (CommitTextMru::kSets - 1)) *
                                CommitTextMru::kWays;
        const uint32_t stamp = commit_mru_.stamp;
        for (size_t way = 0; way < CommitTextMru::kWays; ++way) {
            auto& slot = commit_mru_.slots[base_idx + way];
            if (slot.stamp == stamp &&
                slot.width_bits == w_bits &&
                slot.content == n.fingerprint &&
                slot.font_size_bits == size_bits &&
                slot.font_token == s.font_token &&
                slot.numeric == numeric &&
                (slot.node_text == &n.text || *slot.node_text == n.text)) {
                slot.age = 1;
                commit_mru_.slots[base_idx + (1 - way)].age = 0;
                ++commit_mru_.pending_hits;
                return slot.result;
            }
        }

        auto res = measure_bridge_.lookup(n.text, n.fingerprint, s.font_token, s.font_size, width, numeric);
        const uint64_t post_gen = measure_bridge_.generation_relaxed();
        if (post_gen != commit_mru_.generation) {
            for (const uint16_t idx : commit_mru_.prepared_slots) {
                commit_mru_.slots[idx].in_prepared_list = false;
                commit_mru_.slots[idx].result.prepared.reset();
            }
            commit_mru_.prepared_slots.clear();
            commit_mru_.generation = post_gen;
            commit_mru_.advance_stamp();
        }
        size_t victim_way = 0;
        if (commit_mru_.slots[base_idx].stamp == commit_mru_.stamp) {
            if (commit_mru_.slots[base_idx + 1].stamp != commit_mru_.stamp) {
                victim_way = 1;
            } else {
                victim_way = commit_mru_.slots[base_idx].age <= commit_mru_.slots[base_idx + 1].age ? 0 : 1;
            }
        }
        const size_t slot_idx = base_idx + victim_way;
        auto& dst = commit_mru_.slots[slot_idx];
        dst.stamp = commit_mru_.stamp;
        dst.font_token = s.font_token;
        dst.font_size_bits = size_bits;
        dst.width_bits = w_bits;
        dst.numeric = numeric;
        dst.age = 1;
        commit_mru_.slots[base_idx + (1 - victim_way)].age = 0;
        dst.content = n.fingerprint;
        dst.node_text = &n.text;
        dst.result = res;
        if (dst.result.prepared && !dst.in_prepared_list) {
            dst.in_prepared_list = true;
            commit_mru_.prepared_slots.push_back(static_cast<uint16_t>(slot_idx));
        }
        return res;
    }
    return measure_bridge_.lookup(n.text, n.fingerprint, s.font_token, s.font_size, width, numeric);
}

void LayoutPipeline::update_prepared_text(Node& n, Rect inner) {
    auto [bounds, prepared] = measure_text(n, inner.w);
    if (n.prepared != prepared || n.text_box.x != inner.x || n.text_box.y != inner.y)
        n.text_dirty = true;
    if (n.prepared && n.prepared != prepared) {
        measure_bridge_.recycle_if_unique(std::move(n.prepared));
    }
    n.prepared = std::move(prepared);
    n.text_overflow = outside({inner.x, inner.y, bounds.w, bounds.h}, inner);
    n.text_box = inner;
}

bool LayoutPipeline::layout(NodeId id, Rect rect) {
    mark_self_and_ancestors_subtree_dirty(id);
    auto& n = get(id);
    n.layout_deferred = false;
    const auto& s = *n.base_style;
    n.boundary_flags = boundaries(n);
    n.layout_frame = frame_;
    ++trace_.relayout_nodes;
    const bool bounds_changed = n.bounds != rect;
    const bool old_text_overflow = n.text_overflow;
    if (bounds_changed || n.sent_border_width != s.border_width) n.bounds_dirty = true;
    n.bounds = rect;
    n.retained_fast_dirty = true;
    const auto insets = box_insets(effective_padding(s), s.border_width, quantum_);
    const auto inner = insets.content_rect({rect.w, rect.h});
    if (has_text(n.primitive)) update_prepared_text(n, inner);
    if (n.bounds_dirty) {
        emit(id, SetBounds);
        n.bounds_dirty = false;
        n.sent_border_width = s.border_width;
        repaint(id);
    }
    if (n.text_dirty) {
        if (has_text(n.primitive) || !n.text.empty() || n.mounted) {
            emit(id, SetText);
            repaint(id);
        }
        n.text_dirty = false;
    }
    if (n.first_child == kNoNode) {
        return n.prepaint_frame == 0 || bounds_changed || (n.text_overflow != old_text_overflow);
    }

    if (s.display == Display::Grid) (void)layout_grid(id, inner, true, true, true);
    else (void)layout_flex(id, inner, true, true, true);
    return true;
}

float LayoutPipeline::flex_baseline(NodeId id, float width, float height) {
    const auto& node = get(id);
    if (!has_text(node.primitive) || node.text.empty()) return height;
    const auto& s = *node.base_style;
    const auto insets = box_insets(effective_padding(s), s.border_width, quantum_);
    const auto inner = insets.content_rect({width, height});
    if (text_backend_ == TextBackend::Native) {
        return inner.y + measure_text(node, inner.w).prepared->first_baseline;
    }
    return inner.y + s.font_size * 0.9f;
}

void LayoutPipeline::layout_child(NodeId id, Rect rect, uint32_t z, bool ordered) {
    auto& child = get(id);
    child.hitbox_z = z;
    const uint32_t order = ordered ? z + 1 : 0;
    if (child.paint_order != order) child.bounds_dirty = true;
    child.paint_order = order;
    child.retained_fast_dirty = true;
    (void)layout(id, rect);
}

void LayoutPipeline::materialize_visible_deferred_children(NodeId scroll_id) {
    auto& parent = get(scroll_id);
    if (!parent.has_deferred_layout_children) return;
    const auto& s = *parent.base_style;
    const Axis axis{is_row(s.direction)};
    const auto insets = box_insets(effective_padding(s), s.border_width, quantum_);
    const auto inner = insets.content_rect({parent.bounds.w, parent.bounds.h});
    const float scroll_pos = axis.row ? parent.composite.scroll_x : parent.composite.scroll_y;
    const float view_len = axis.main({inner.w, inner.h});
    const float overscan = std::max(128.0f, view_len * 0.5f);
    const float vis_min = scroll_pos - overscan;
    const float vis_max = scroll_pos + view_len + overscan;
    const float main_origin = axis.main({inner.x, inner.y});

    bool any_remaining = false;
    for (NodeId c = parent.first_child; c != kNoNode; c = get(c).next_sibling) {
        auto& child = get(c);
        if (!child.layout_deferred) continue;
        const float c_start = (axis.row ? child.bounds.x : child.bounds.y) - main_origin;
        const float c_end = c_start + (axis.row ? child.bounds.w : child.bounds.h);
        if (c_end >= vis_min && c_start <= vis_max) {
            child.layout_deferred = false;
            queue(c, DIRTY_LAYOUT);
        } else {
            any_remaining = true;
        }
    }
    parent.has_deferred_layout_children = any_remaining;
}

void LayoutPipeline::layout_overlays(NodeId id, Rect inner, uint32_t z, bool ordered) {
    for (NodeId child = get(id).first_child; child != kNoNode; child = get(child).next_sibling) {
        auto& node = get(child);
        if (node.primitive != PrimitiveKind::Overlay) continue;
        const auto size = measure(child, {inner.w, inner.h});
        const auto& s = *node.base_style;
        layout_child(child, {inner.x + s.overlay_x + s.margin.left, inner.y + s.overlay_y + s.margin.top,
                             size.w, size.h}, z++, ordered);
    }
}

Viewport LayoutPipeline::layout_flex(NodeId id, Rect inner, bool arrange,
                                     bool definite_main, bool definite_cross) {
    const auto& parent = get(id);
    const auto& s = *parent.base_style;
    const Axis axis{is_row(s.direction)};
    const bool css = s.display == Display::Flex;
    const bool wrap = s.flex_wrap != FlexWrap::NoWrap;
    const bool reverse = s.direction == Direction::RowReverse || s.direction == Direction::ColumnReverse;
    const bool wrap_reverse = s.flex_wrap == FlexWrap::WrapReverse;
    const bool scroll = scrolls(parent.primitive);
    const Viewport inside{inner.w, inner.h};
    const float available_main = scroll ? infinity : axis.main(inside);
    const float available_cross = axis.cross(inside);
    const float main_gap = axis.row ? column_gap(s) : row_gap(s);
    const float cross_gap = axis.row ? row_gap(s) : column_gap(s);
    ScratchScope items{flex_items_};
    ScratchScope lines{flex_lines_};

    size_t index = 0;
    bool ordered = false;
    for (NodeId child = parent.first_child; child != kNoNode; child = get(child).next_sibling) {
        const auto& c = get(child);
        if (c.primitive == PrimitiveKind::Overlay) continue;
        flex_items_.push_back({child, index++});
        ordered |= c.base_style->order != 0;
    }
    auto flow = std::span(flex_items_).subspan(items.saved);
    if (ordered) {
        std::sort(flow.begin(), flow.end(), [&](const auto& a, const auto& b) {
            return std::tie(get(a.id).base_style->order, a.index) < std::tie(get(b.id).base_style->order, b.index);
        });
    }

    const auto clamp_main = [&](const Style& child, float value) {
        return limit(value, axis.min_main(child), axis.max_main(child));
    };
    const auto cross_offer = [&](const Style& child) {
        return std::max(0.0f, available_cross - axis.cross_margin(child.margin));
    };
    const auto base = [&](const FlexItem& item) {
        const auto& c = get(item.id);
        const auto& cs = *c.base_style;
        if (cs.flex_basis >= 0) return cs.flex_basis;
        // Stack reserves each flex child's minimum before dividing free space.
        if (cs.flex > 0 && !scroll) return css ? 0.0f : clamp_main(cs, 0);
        const float declared = axis.main({cs.width, cs.height});
        if (declared >= 0) return declared;
        const float offer = css && !sized_by_parent(c.primitive, cs) ? infinity
            : std::max(0.0f, available_main - axis.margin(cs.margin));
        return axis.main(measure(item.id, axis.size(offer, cross_offer(cs))));
    };

    float hypothetical = 0;
    size_t first = 0;
    for (size_t i = 0; i < flow.size(); ++i) {
        auto& item = flow[i];
        const auto& cs = *get(item.id).base_style;
        item.base = base(item);
        item.main = clamp_main(cs, item.base);
        const float outer = item.main + axis.margin(cs.margin);
        if (wrap && i > first && hypothetical + main_gap + outer > available_main) {
            flex_lines_.push_back({first, i, hypothetical});
            first = i;
            hypothetical = 0;
        }
        hypothetical += outer + (i > first ? main_gap : 0);
    }
    if (first < flow.size()) flex_lines_.push_back({first, flow.size(), hypothetical});

    float total_cross = 0, widest = 0;
    for (size_t i = lines.saved; i < flex_lines_.size(); ++i) {
        auto& line = flex_lines_[i];
        auto members = flow.subspan(line.first, line.end - line.first);
        const bool grows = line.main < available_main;
        float fixed = static_cast<float>(members.size() - 1) * main_gap;
        for (auto& item : members) {
            const auto& cs = *get(item.id).base_style;
            item.factor = grows ? cs.flex + cs.flex_grow : (cs.flex_shrink < 0 ? float(css) : cs.flex_shrink);
            item.frozen = !definite_main || scroll || item.factor <= 0 ||
                          (grows ? item.base > item.main : item.base < item.main);
            fixed += axis.margin(cs.margin);
        }
        if (definite_main && !scroll) {
            float initial_free = available_main - fixed;
            for (const auto& item : members) initial_free -= item.frozen ? item.main : item.base;
            while (true) {
                float free = available_main - fixed, factors = 0, weights = 0;
                for (const auto& item : members) {
                    free -= item.frozen ? item.main : item.base;
                    if (!item.frozen) {
                        factors += item.factor;
                        weights += grows ? item.factor : item.factor * item.base;
                    }
                }
                if (weights <= 0) break;
                // The legacy flex shorthand always consumes its share of the
                // container. CSS grow/shrink preserves partial factors.
                if (css && factors < 1 && std::abs(initial_free * factors) < std::abs(free))
                    free = initial_free * factors;
                float violation = 0;
                for (auto& item : members) {
                    if (item.frozen) continue;
                    const float weight = grows ? item.factor : item.factor * item.base;
                    const float target = item.base + free * (weight / weights);
                    item.main = clamp_main(*get(item.id).base_style, target);
                    item.violation = item.main - target;
                    violation += item.violation;
                }
                if (violation == 0) break;
                for (auto& item : members) {
                    if (!item.frozen && item.violation != 0 && (item.violation > 0) == (violation > 0))
                        item.frozen = true;
                }
            }
        } else if (!definite_main && !scroll) {
            // An intrinsic main extent uses the content size of a legacy flex child.
            for (auto& item : members) {
                const auto& cs = *get(item.id).base_style;
                if (cs.flex > 0 && cs.flex_basis < 0)
                    item.main = axis.main(measure(item.id, axis.size(available_main, cross_offer(cs))));
            }
        }

        line.main = fixed;
        float below_baseline = 0;
        for (auto& item : members) {
            const auto& child = get(item.id);
            const auto& cs = *child.base_style;
            line.main += item.main;
            const bool stretches = alignment(s, cs) == Align::Stretch && axis.cross({cs.width, cs.height}) < 0;
            if (!wrap && definite_cross && stretches) {
                item.cross = axis.cross(clamp_size(cs, axis.size(0, cross_offer(cs))));
            } else {
                // Text height in a Stack row must reflect the width it will mount at.
                const bool force_text_width = axis.row && cs.height < 0 && cs.width >= 0 &&
                                              item.main != cs.width && has_text(child.primitive);
                const auto forced = css || force_text_width ? axis.size(item.main, -1) : Viewport{-1, -1};
                item.cross = axis.cross(measure(item.id, axis.size(item.main, cross_offer(cs)), forced));
            }
            if (css && axis.row && alignment(s, cs) == Align::Baseline) {
                item.baseline = flex_baseline(item.id, item.main, item.cross);
                line.baseline = std::max(line.baseline, item.baseline + axis.cross_leading(cs.margin));
                below_baseline = std::max(below_baseline,
                    item.cross - item.baseline + axis.cross_trailing(cs.margin));
            }
            line.cross = std::max(line.cross, item.cross + axis.cross_margin(cs.margin));
        }
        line.cross = std::max(line.cross, line.baseline + below_baseline);
        if (!wrap && definite_cross) line.cross = available_cross;
        widest = std::max(widest, line.main);
        total_cross += line.cross + (i == lines.saved ? 0 : cross_gap);
    }

    if (!arrange) return axis.size(widest, total_cross);
    const size_t line_count = flex_lines_.size() - lines.saved;
    const float free_cross = available_cross - total_cross;
    const float stretch = wrap && line_count && s.align_content == AlignContent::Stretch
        ? std::max(0.0f, free_cross) / static_cast<float>(line_count) : 0;
    const auto cross_spacing = wrap && s.align_content != AlignContent::Stretch
        ? spacing(static_cast<Justify>(static_cast<unsigned>(s.align_content) - 1), free_cross, line_count)
        : Spacing{};
    float cross_position = cross_spacing.start;
    const auto end = flex_lines_.size();
    const float main_origin = axis.main({inner.x, inner.y}), cross_origin = axis.cross({inner.x, inner.y});
    for (size_t i = lines.saved; i < end; ++i) {
        const auto line = flex_lines_[i];
        const float cross_size = line.cross + stretch;
        const float remaining = axis.main(inside) - line.main;
        const auto distribution = spacing(s.justify, css ? remaining : std::max(0.0f, remaining),
                                          line.end - line.first);
        float position = distribution.start;
        for (size_t j = line.first; j < line.end; ++j) {
            const auto item = flow[j];
            auto& child = get(item.id);
            const auto& cs = *child.base_style;
            const Align align = alignment(s, cs);
            const float cross_lead = wrap_reverse ? axis.cross_trailing(cs.margin) : axis.cross_leading(cs.margin);
            const float cross_space = std::max(0.0f, cross_size - axis.cross_margin(cs.margin));
            const float extent = align == Align::Stretch && axis.cross({cs.width, cs.height}) < 0
                ? axis.cross(clamp_size(cs, axis.size(0, cross_space))) : item.cross;
            float cross = cross_position + cross_lead;
            if (align == Align::Center) cross += (cross_space - extent) / 2;
            if (align == Align::End || (align == Align::Baseline && !(css && axis.row)))
                cross += cross_space - extent;
            if (align == Align::Baseline && css && axis.row)
                cross = cross_position + (wrap_reverse ? cross_size - line.baseline - extent + item.baseline
                                                       : line.baseline - item.baseline);
            position += reverse ? axis.trailing(cs.margin) : axis.leading(cs.margin);
            const float main = reverse ? axis.main(inside) - position - item.main : position;
            if (wrap_reverse) cross = available_cross - cross - extent;
            const Rect child_rect = axis.rect(main_origin + main, cross_origin + cross, item.main, extent);
            bool defer_subtree = false;
            if (scroll && !wrap && !reverse && active_geometry_observers_ == 0 &&
                flow.size() > 64 && child.first_child != kNoNode &&
                cs.width >= 0 && cs.height >= 0 &&
                !child.has_virtual_accessibility && !child.has_shader &&
                (child.layout_frame == 0 || child.layout_deferred)) {
                const float scroll_pos = axis.row ? parent.composite.scroll_x : parent.composite.scroll_y;
                const float view_len = axis.main(inside);
                const float overscan = std::max(128.0f, view_len * 0.5f);
                if (main > scroll_pos + view_len + overscan || main + item.main < scroll_pos - overscan) {
                    defer_subtree = true;
                }
            }
            if (defer_subtree) {
                child.hitbox_z = static_cast<uint32_t>(j);
                const uint32_t order = ordered ? static_cast<uint32_t>(j) + 1 : 0;
                if (child.bounds != child_rect || child.paint_order != order ||
                    child.sent_border_width != cs.border_width) {
                    child.bounds = child_rect;
                    child.paint_order = order;
                    child.sent_border_width = cs.border_width;
                    child.bounds_dirty = false;
                    emit(item.id, SetBounds);
                }
                child.layout_deferred = true;
                child.retained_fast_dirty = true;
                get(id).has_deferred_layout_children = true;
            } else {
                layout_child(item.id, child_rect, static_cast<uint32_t>(j), ordered);
            }
            position += item.main + (reverse ? axis.leading(cs.margin) : axis.trailing(cs.margin)) +
                        main_gap + distribution.between;
        }
        cross_position += cross_size + cross_gap + cross_spacing.between;
    }
    layout_overlays(id, inner, static_cast<uint32_t>(flow.size()), ordered);
    return axis.size(widest, total_cross);
}

Viewport LayoutPipeline::layout_grid(NodeId id, Rect inner, bool arrange,
                                     bool definite_width, bool definite_height) {
    const auto& parent = get(id);
    const auto& s = *parent.base_style;
    const float x_gap = column_gap(s), y_gap = row_gap(s);
    ScratchScope scratch{grid_items_};
    constexpr size_t auto_line = std::numeric_limits<size_t>::max();
    const auto start = [](GridPlacement p) { return p.start ? size_t{p.start} - 1 : auto_line; };

    size_t column_count = std::max(size_t{1}, s.grid_template_columns.size());
    size_t row_count = std::max(size_t{1}, s.grid_template_rows.size());
    bool ordered = false;
    for (NodeId child = parent.first_child; child != kNoNode; child = get(child).next_sibling) {
        const auto& node = get(child);
        if (node.primitive == PrimitiveKind::Overlay) continue;
        const auto& cs = *node.base_style;
        const size_t column = start(cs.grid_column), row = start(cs.grid_row);
        grid_items_.push_back({child, grid_items_.size() - scratch.saved, column, row,
                               cs.grid_column.span, cs.grid_row.span,
                               column != auto_line && row != auto_line});
        column_count = std::max(column_count, (column == auto_line ? 0 : column) + cs.grid_column.span);
        if (row != auto_line) row_count = std::max(row_count, row + cs.grid_row.span);
        ordered |= cs.order != 0;
    }
    auto items = std::span(grid_items_).subspan(scratch.saved);
    if (ordered) {
        std::sort(items.begin(), items.end(), [&](const auto& a, const auto& b) {
            return std::tie(get(a.id).base_style->order, a.index) < std::tie(get(b.id).base_style->order, b.index);
        });
    }

    const auto first_collision = [&](const GridItem& item, size_t column, size_t row) -> const GridItem* {
        for (const auto& other : items) {
            if (!other.placed) continue;
            if (row < other.row + other.rows && other.row < row + item.rows &&
                column < other.column + other.columns && other.column < column + item.columns)
                return &other;
        }
        return nullptr;
    };
    const auto place = [&](GridItem& item, size_t column, size_t row) {
        item.column = column;
        item.row = row;
        item.placed = true;
        column_count = std::max(column_count, column + item.columns);
        row_count = std::max(row_count, row + item.rows);
    };

    // Definite rows are placed before the sparse row-major auto-flow cursor.
    for (auto& item : items) {
        if (item.placed || item.row == auto_line) continue;
        size_t column = 0;
        for (const auto& previous : items.first(static_cast<size_t>(&item - items.data()))) {
            if (previous.placed && previous.row == item.row && get(previous.id).base_style->grid_column.start == 0)
                column = std::max(column, previous.column + previous.columns);
        }
        for (const auto* overlap = first_collision(item, column, item.row); overlap;
             overlap = first_collision(item, column, item.row)) {
            column = overlap->column + overlap->columns;
        }
        place(item, column, item.row);
    }

    size_t column = 0, row = 0;
    for (auto& item : items) {
        if (item.placed) continue;
        if (item.column != auto_line) {
            if (item.column < column) ++row;
            column = item.column;
            for (const auto* overlap = first_collision(item, column, row); overlap;
                 overlap = first_collision(item, column, row)) {
                row = overlap->row + overlap->rows;
            }
        } else {
            while (true) {
                if (column + item.columns > column_count) {
                    column = 0;
                    ++row;
                }
                const auto* overlap = first_collision(item, column, row);
                if (!overlap) break;
                column = overlap->column + overlap->columns;
            }
        }
        place(item, column, row);
    }

    auto columns = grid_tracks(s.grid_template_columns, column_count, &frame_memory_);
    auto rows = grid_tracks(s.grid_template_rows, row_count, &frame_memory_);
    const auto width_span = [&](const GridItem& item) {
        return grid_span(columns, item.column, item.columns);
    };
    const auto contribute = [&](bool horizontal) {
        auto tracks = horizontal ? std::span(columns) : std::span(rows);
        const float gap = horizontal ? x_gap : y_gap;
        for (bool single : {true, false}) {
            for (const auto& item : items) {
                const size_t length = horizontal ? item.columns : item.rows;
                if ((length == 1) != single) continue;
                auto span = tracks.subspan(horizontal ? item.column : item.row, length);
                if (std::ranges::all_of(span, [](const auto& t) { return t.track.unit == GridUnit::Px; }))
                    continue;
                const auto& cs = *get(item.id).base_style;
                const float margin_x = cs.margin.left + cs.margin.right;
                if (horizontal) {
                    const auto max = measure(item.id, {infinity, infinity}).w + margin_x;
                    const auto min = measure(item.id, {0, infinity}).w + margin_x;
                    grid_contribute(span, gap, min, max);
                } else {
                    const float offer = std::max(0.0f, width_span(item) - margin_x);
                    const float forced = cs.width < 0 ? offer : -1;
                    const auto height = measure(item.id, {offer, infinity}, {forced, -1}).h +
                                        cs.margin.top + cs.margin.bottom;
                    grid_contribute(span, gap, height, height);
                }
            }
        }
    };
    contribute(true);
    const float width = size_grid_tracks(columns, x_gap, inner.w, definite_width,
                                         s.justify == Justify::Start, s.justify);
    contribute(false);
    const bool stretch = s.align_content == AlignContent::Stretch;
    const auto align_rows = stretch ? Justify::Start
        : static_cast<Justify>(static_cast<unsigned>(s.align_content) - 1);
    const bool definite_rows = definite_height && !scrolls(parent.primitive);
    const float height = size_grid_tracks(rows, y_gap, inner.h, definite_rows, stretch, align_rows);

    if (arrange) {
        uint32_t z = 0;
        for (const auto& item : items) {
            auto& child = get(item.id);
            const auto& cs = *child.base_style;
            const auto align = alignment(s, cs);
            const float available_width = std::max(0.0f, width_span(item) - cs.margin.left - cs.margin.right);
            const float available_height = std::max(0.0f, grid_span(rows, item.row, item.rows) -
                                                             cs.margin.top - cs.margin.bottom);
            const float width = limit(cs.width < 0 ? available_width : cs.width, cs.min_width, cs.max_width);
            const float height = cs.height < 0 && align == Align::Stretch
                ? limit(available_height, cs.min_height, cs.max_height)
                : measure(item.id, {width, available_height}, {width, -1}).h;
            float y = inner.y + rows[item.row].offset + cs.margin.top;
            if (align == Align::Center) y += (available_height - height) / 2;
            if (align == Align::End || align == Align::Baseline) y += available_height - height;
            layout_child(item.id, {inner.x + columns[item.column].offset + cs.margin.left, y, width, height},
                         z++, ordered);
        }
        layout_overlays(id, inner, z, ordered);
    }
    return {width, height};
}

void LayoutPipeline::schedule_prepaint(NodeId id) {
    hit_grid_.valid = false;
    auto& n = get(id);
    if (n.prepaint_frame != frame_ + 1) {
        n.prepaint_frame = frame_ + 1;
        prepaint_.push_back(id);
    }
}

void LayoutPipeline::mark_ancestors_subtree_dirty(NodeId id) {
    for (NodeId p = get(id).parent; p != kNoNode; p = get(p).parent) {
        auto& pn = get(p);
        if (pn.subtree_dirty_this_frame) break;
        pn.subtree_dirty_this_frame = true;
        subtree_dirty_marked_.push_back(p);
    }
}

void LayoutPipeline::mark_self_and_ancestors_subtree_dirty(NodeId id) {
    for (NodeId cur = id; cur != kNoNode; cur = get(cur).parent) {
        auto& cn = get(cur);
        if (cn.subtree_dirty_this_frame) break;
        cn.subtree_dirty_this_frame = true;
        subtree_dirty_marked_.push_back(cur);
    }
}

void LayoutPipeline::schedule_overlap(NodeId id) const {
    const auto& n = get(id);
    if (n.overlap_frame != frame_) {
        n.overlap_frame = frame_;
        overlap_.push_back(id);
    }
}

void LayoutPipeline::prepaint(NodeId id) {
    const auto& n = get(id);
    if (n.parent == kNoNode) {
        prepaint(id, identity, {0, 0, viewport_.w, viewport_.h}, true, false);
    } else {
        const auto& p = get(n.parent);
        const auto origin = multiply(p.world, {1, 0, 0, 1, -p.world.scroll_x, -p.world.scroll_y, 1, 0, 0});
        prepaint(id, origin, p.clip, p.composite_visible, p.inactive_in_tree);
    }
}

void LayoutPipeline::prepaint(NodeId id, const Composite& parent, Rect clip,
                              bool parent_visible, bool parent_inactive) {
    auto& n = get(id);
    auto local = n.composite;
    local.tx += n.bounds.x;
    local.ty += n.bounds.y;
    n.world = multiply(parent, local);
    n.world.scroll_x = local.scroll_x;
    n.world.scroll_y = local.scroll_y;
    const Rect world_box = transformed({n.bounds.w, n.bounds.h}, n.world);
    const Rect visible = intersection(world_box, clip);
    const bool is_scroll = scrolls(n.primitive);
    n.clip = is_scroll ? visible : clip;
    const auto p = n.parent;
    n.composite_visible = parent_visible && local.opacity > 0;
    n.inactive_in_tree = parent_inactive || n.inactive;
    const auto hitbox = n.inactive_in_tree ? Rect{} : visible;
    if (p != kNoNode && hitbox != n.hitbox_rect) schedule_overlap(p);
    n.hitbox_rect = hitbox;
    n.retained_fast_dirty = true;
    if (n.has_virtual_accessibility) {
        Composite clean_world = n.world;
        clean_world.scroll_x = clean_world.scroll_y = 0;
        accessibility_->update_geometry(id, clean_world, n.composite_visible ? hitbox : Rect{});
    }
    update_shader_geometry(id, n);
    const Rect container = p == kNoNode ? Rect{0, 0, viewport_.w, viewport_.h}
                                        : Rect{0, 0, get(p).bounds.w, get(p).bounds.h};
    const bool overflow = n.text_overflow ||
                          ((p == kNoNode || !scrolls(get(p).primitive)) && outside(n.bounds, container));
    overflow_count_ -= n.overflow;
    overflow_count_ += overflow;
    n.overflow = overflow;
    if (n.layout_frame == frame_ && (n.first_child != kNoNode || n.overlap)) schedule_overlap(id);

    if (n.first_child == kNoNode || n.layout_deferred) {
        n.children_prepaint_dirty = false;
        n.ever_prepainted = true;
        return;
    }
    if (active_geometry_observers_ == 0 && n.ever_prepainted && !n.subtree_dirty_this_frame) {
        n.children_prepaint_dirty = true;
        if (!n.in_deferred_prepaint) {
            n.in_deferred_prepaint = true;
            deferred_prepaint_roots_.push_back(id);
        }
        lazy_prepaint_pending_ = true;
        return;
    }
    n.children_prepaint_dirty = false;
    const auto scrolled = multiply(n.world, {1, 0, 0, 1, -local.scroll_x, -local.scroll_y, 1, 0, 0});
    for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
        prepaint(child, scrolled, n.clip, n.composite_visible, n.inactive_in_tree);
    }
    n.ever_prepainted = true;
}

void LayoutPipeline::prepaint_deferred_subtree(NodeId id, const Composite& parent, Rect clip,
                                               bool parent_visible, bool parent_inactive) const noexcept {
    const auto& n = get(id);
    auto local = n.composite;
    local.tx += n.bounds.x;
    local.ty += n.bounds.y;
    n.world = multiply(parent, local);
    n.world.scroll_x = local.scroll_x;
    n.world.scroll_y = local.scroll_y;
    const Rect world_box = transformed({n.bounds.w, n.bounds.h}, n.world);
    const Rect visible = intersection(world_box, clip);
    const bool is_scroll = scrolls(n.primitive);
    n.clip = is_scroll ? visible : clip;
    const auto p = n.parent;
    n.composite_visible = parent_visible && local.opacity > 0;
    n.inactive_in_tree = parent_inactive || n.inactive;
    const auto hitbox = n.inactive_in_tree ? Rect{} : visible;
    if (p != kNoNode && hitbox != n.hitbox_rect) schedule_overlap(p);
    n.hitbox_rect = hitbox;
    n.retained_fast_dirty = true;
    n.children_prepaint_dirty = false;
    n.in_deferred_prepaint = false;
    if (n.first_child == kNoNode) return;
    const auto scrolled = multiply(n.world, {1, 0, 0, 1, -local.scroll_x, -local.scroll_y, 1, 0, 0});
    for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
        prepaint_deferred_subtree(child, scrolled, n.clip, n.composite_visible, n.inactive_in_tree);
    }
}

void LayoutPipeline::flush_deferred_prepaint() const noexcept {
    if (!lazy_prepaint_pending_) return;
    lazy_prepaint_pending_ = false;
    if (deferred_prepaint_roots_.empty()) return;

    // Reset overlap_frame stamps on any parents touched during lazy flush without colliding with commit().
    for (const NodeId r : deferred_prepaint_roots_) {
        const auto* ptr = nodes_.find_ptr(r);
        if (!ptr || ptr->removed || !ptr->children_prepaint_dirty) {
            if (ptr) ptr->in_deferred_prepaint = false;
            continue;
        }
        bool covered_by_deferred_ancestor = false;
        for (NodeId anc = ptr->parent; anc != kNoNode; anc = get(anc).parent) {
            if (get(anc).children_prepaint_dirty) {
                covered_by_deferred_ancestor = true;
                break;
            }
        }
        if (covered_by_deferred_ancestor) continue;
    }

    overlap_.clear();
    for (const NodeId r : deferred_prepaint_roots_) {
        const auto* ptr = nodes_.find_ptr(r);
        if (!ptr || ptr->removed || !ptr->children_prepaint_dirty) {
            if (ptr) ptr->in_deferred_prepaint = false;
            continue;
        }
        bool covered_by_deferred_ancestor = false;
        for (NodeId anc = ptr->parent; anc != kNoNode; anc = get(anc).parent) {
            if (get(anc).children_prepaint_dirty) {
                covered_by_deferred_ancestor = true;
                break;
            }
        }
        if (covered_by_deferred_ancestor) continue;

        ptr->children_prepaint_dirty = false;
        ptr->in_deferred_prepaint = false;
        const auto scrolled = multiply(ptr->world, {1, 0, 0, 1, -ptr->world.scroll_x, -ptr->world.scroll_y, 1, 0, 0});
        for (NodeId child = ptr->first_child; child != kNoNode; child = get(child).next_sibling) {
            prepaint_deferred_subtree(child, scrolled, ptr->clip, ptr->composite_visible, ptr->inactive_in_tree);
        }
    }
    deferred_prepaint_roots_.clear();
    for (const NodeId id : overlap_) {
        if (const auto* ptr = nodes_.find_ptr(id); ptr && !ptr->removed) {
            ptr->overlap_frame = 0;
            check_overlap(id);
        }
    }
    overlap_.clear();
    hit_grid_.valid = false;
}

void LayoutPipeline::check_overlap(NodeId id) const {
    const auto& n = get(id);
    auto& visible = overlap_rects_;
    visible.clear();
    for (NodeId child = n.first_child; child != kNoNode; child = get(child).next_sibling) {
        const auto box = get(child).hitbox_rect;
        if (box.w > 0 && box.h > 0) visible.push_back(box);
    }
    const bool row = n.base_style->direction == Direction::Row;
    bool overlap = false;
    if (visible.size() > 1) {
        if (row) {
            const auto before = [](const Rect& a, const Rect& b) noexcept { return a.x < b.x; };
            if (!std::is_sorted(visible.begin(), visible.end(), before)) {
                std::sort(visible.begin(), visible.end(), before);
            }
            const Rect* data = visible.data();
            const size_t count = visible.size();
            for (size_t i = 0; i < count && !overlap; ++i) {
                const Rect a = data[i];
                const float end = a.x + a.w;
                for (size_t j = i + 1; j < count && separated(data[j].x, end); ++j) {
                    const Rect b = data[j];
                    const float oy0 = std::max(a.y, b.y);
                    const float oy1 = std::min(a.y + a.h, b.y + b.h);
                    if (separated(oy0, oy1)) {
                        const float ox0 = std::max(a.x, b.x);
                        const float ox1 = std::min(end, b.x + b.w);
                        if (separated(ox0, ox1)) {
                            overlap = true;
                            break;
                        }
                    }
                }
            }
        } else {
            const auto before = [](const Rect& a, const Rect& b) noexcept { return a.y < b.y; };
            if (!std::is_sorted(visible.begin(), visible.end(), before)) {
                std::sort(visible.begin(), visible.end(), before);
            }
            const Rect* data = visible.data();
            const size_t count = visible.size();
            for (size_t i = 0; i < count && !overlap; ++i) {
                const Rect a = data[i];
                const float end = a.y + a.h;
                for (size_t j = i + 1; j < count && separated(data[j].y, end); ++j) {
                    const Rect b = data[j];
                    const float ox0 = std::max(a.x, b.x);
                    const float ox1 = std::min(a.x + a.w, b.x + b.w);
                    if (separated(ox0, ox1)) {
                        const float oy0 = std::max(a.y, b.y);
                        const float oy1 = std::min(end, b.y + b.h);
                        if (separated(oy0, oy1)) {
                            overlap = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    overlap_count_ -= n.overlap;
    overlap_count_ += overlap;
    n.overlap = overlap;
}

MountBatch LayoutPipeline::commit() {
    const bool geometry_may_change = !prepaint_.empty() || !dirty_[static_cast<size_t>(DIRTY_TREE)].empty() ||
                                     !dirty_[static_cast<size_t>(DIRTY_LAYOUT)].empty();
    if (geometry_may_change || !tree_changes_.empty() || !dirty_[static_cast<size_t>(DIRTY_COMPOSITE)].empty()) {
        hit_grid_.valid = false;
    }
    // Allocate before emitting ops invalidates the last batch and consumes dirty flags.
    auto accessibility = accessibility_->prepare_snapshot(geometry_may_change);
    const size_t allocations = frame_memory_.allocations;
    struct MruGuard {
        LayoutPipeline& self;
        explicit MruGuard(LayoutPipeline& p) noexcept : self(p) {
            self.commit_mru_.active = self.measure_bridge_.enabled_relaxed();
            self.commit_mru_.pending_hits = 0;
            if (self.commit_mru_.active) {
                self.commit_mru_.generation = self.measure_bridge_.generation_relaxed();
                self.commit_mru_.advance_stamp();
            }
        }
        ~MruGuard() {
            for (const uint16_t idx : self.commit_mru_.prepared_slots) {
                self.commit_mru_.slots[idx].in_prepared_list = false;
                self.commit_mru_.slots[idx].result.prepared.reset();
                self.commit_mru_.slots[idx].stamp = 0;
            }
            self.commit_mru_.prepared_slots.clear();
            if (self.commit_mru_.pending_hits) {
                self.measure_bridge_.add_hits(self.commit_mru_.pending_hits);
                self.commit_mru_.pending_hits = 0;
            }
            self.commit_mru_.active = false;
        }
    } mru_guard{*this};
    if (frame_ >= UINT32_MAX - 2) {
        if (lazy_prepaint_pending_) flush_deferred_prepaint();
        nodes_.reset_frame_stamps();
        frame_ = 0;
        for (NodeId id : prepaint_) get(id).prepaint_frame = 1;
    }
    ++frame_;
    trace_frame_ = frame_;
    trace_ = {};
    for (const auto& change : tree_changes_) {
        emit_tree(change);
        if (!get(change.id).removed) mark_self_and_ancestors_subtree_dirty(change.id);
        if (change.placement.parent != kNoNode && contains(change.placement.parent)) {
            mark_self_and_ancestors_subtree_dirty(change.placement.parent);
        }
    }

    for (auto tier : {DIRTY_TREE, DIRTY_LAYOUT}) {
        for (NodeId id : dirty_[static_cast<size_t>(tier)]) {
            auto& n = get(id);
            if (n.removed || n.layout_frame == frame_ || covered(id, layout_bits)) continue;
            Rect rect = n.bounds;
            if (id == root_) {
                const auto& s = *n.base_style;
                const auto size = clamp_size(s, {s.width < 0 ? viewport_.w - s.margin.left - s.margin.right : s.width,
                                                 s.height < 0 ? viewport_.h - s.margin.top - s.margin.bottom : s.height});
                rect = {s.margin.left, s.margin.top, size.w, size.h};
            }
            const bool need_prepaint = layout(id, rect) || tier == DIRTY_TREE;
            // schedule_prepaint uses next-frame stamps during mutations.
            if (need_prepaint && n.prepaint_frame != frame_) {
                n.prepaint_frame = frame_;
                prepaint_.push_back(id);
            }
        }
    }
    for (NodeId id : prepaint_) {
        if (!get(id).removed) mark_ancestors_subtree_dirty(id);
    }
    if (!deferred_prepaint_roots_.empty()) {
        size_t keep = 0;
        for (size_t i = 0; i < deferred_prepaint_roots_.size(); ++i) {
            const NodeId r = deferred_prepaint_roots_[i];
            auto* rn = nodes_.find_ptr(r);
            if (!rn || rn->removed || !rn->children_prepaint_dirty) {
                if (rn) rn->in_deferred_prepaint = false;
                continue;
            }
            if (rn->subtree_dirty_this_frame || active_geometry_observers_ != 0) {
                rn->in_deferred_prepaint = false;
                if (rn->prepaint_frame != frame_) {
                    rn->prepaint_frame = frame_;
                    prepaint_.push_back(r);
                    mark_ancestors_subtree_dirty(r);
                }
                continue;
            }
            deferred_prepaint_roots_[keep++] = r;
        }
        deferred_prepaint_roots_.resize(keep);
        lazy_prepaint_pending_ = !deferred_prepaint_roots_.empty();
    }
    for (NodeId id : prepaint_) {
        const auto& n = get(id);
        if (n.removed) continue;
        auto parent = n.parent;
        while (parent != kNoNode && get(parent).prepaint_frame != frame_) parent = get(parent).parent;
        if (parent == kNoNode) prepaint(id);
    }
    for (NodeId id : overlap_) check_overlap(id);

    for (NodeId id : dirty_[static_cast<size_t>(DIRTY_PAINT)]) {
        auto& n = get(id);
        if (n.removed) continue;
        bool emitted_text = false;
        if (n.text_dirty && n.layout_frame != frame_ && has_text(n.primitive)) {
            update_prepared_text(n, n.text_box);
            emit(id, SetText);
            n.text_dirty = false;
            emitted_text = true;
        }
        if (n.name_dirty) {
            emit(id, SetName);
            n.name_dirty = false;
        }
        if (n.text_spans_dirty) {
            emit(id, SetTextSpans);
            n.text_spans_dirty = false;
        }
        if (!n.layer_dirty && !n.paint_dirty && !emitted_text) continue;
        if (n.layer_dirty) {
            if (n.mounted || (n.boundary_flags & BOUNDARY_REPAINT_LAYER)) emit(id, SetRepaintLayer);
            n.layer_dirty = false;
        }
        if (n.paint_dirty) {
            emit(id, SetPaint);
            n.paint_dirty = false;
        }
        repaint(id);
        n.mounted = true;
    }
    for (NodeId id : dirty_[static_cast<size_t>(DIRTY_COMPOSITE)]) {
        if (!get(id).removed) emit(id, SetComposite);
    }

    accessibility = accessibility_->finish_snapshot(std::move(accessibility));
    const auto batch = arena_.seal();
    trace_.mount_ops = batch.size();
    for (auto& queue : dirty_) {
        for (NodeId id : queue) get(id).pending = 0;
        queue.clear();
    }
    for (NodeId id : retired_) {
        const auto& n = get(id);
        const auto* cold_retire = find_cold(id, n);
        const size_t retired_span_bytes = cold_retire ? cold_retire->text_spans.size() * sizeof(TextSpanRun) : 0;
        string_bytes_ -= n.text.size() + node_name(id, n).size() + node_role_description(id, n).size() + retired_span_bytes;
        if (n.has_cold) cold_nodes_.erase(id);
        nodes_.erase(id);
    }
    retired_.clear();
    tree_changes_.clear();
    reserved_tree_changes_ = 0;
    for (NodeId id : subtree_dirty_marked_) {
        if (auto* ptr = nodes_.find_ptr(id)) ptr->subtree_dirty_this_frame = false;
    }
    subtree_dirty_marked_.clear();
    prepaint_.clear();
    overlap_.clear();
    trace_.heap_allocs = frame_memory_.allocations - allocations;
    committed_accessibility_ = std::move(accessibility);
    return MountBatch{batch.bytes(), batch.prepared_texts(), committed_accessibility_};
}

void LayoutPipeline::clear_trace() noexcept {
    trace_ = {};
    trace_frame_ = 0;
}

ShapedText LayoutPipeline::measure_text(std::string_view text, FontToken font, float size, float width) {
    return measure_bridge_.measure(text, static_cast<uint32_t>(font), size, width);
}

bool LayoutPipeline::visited_in_last_layout(NodeId id) const {
    return trace_frame_ != 0 && contains(id) && get(id).layout_frame == trace_frame_;
}

NodeId LayoutPipeline::hit_test_tree(NodeId id, float x, float y) const noexcept {
    if (id == kNoNode) return kNoNode;
    const auto* ptr = nodes_.find_ptr(id);
    if (!ptr || ptr->removed) return kNoNode;
    const auto& node = *ptr;
    if (node.inactive || node.composite.opacity <= 0.0f) return kNoNode;
    const auto& box = node.hitbox_rect;
    const bool inside = x >= box.x && y >= box.y && x < box.x + box.w && y < box.y + box.h;
    if (!inside && scrolls(node.primitive)) return kNoNode;
    NodeId top = kNoNode;
    uint32_t rank = 0;
    for (NodeId child = node.first_child; child != kNoNode; child = get(child).next_sibling) {
        const auto child_rank = get(child).hitbox_z;
        if (top != kNoNode && child_rank < rank) continue;
        if (const auto target = hit_test_tree(child, x, y); target != kNoNode) {
            top = target;
            rank = child_rank;
        }
    }
    if (top != kNoNode) return top;
    return inside ? id : kNoNode;
}

void LayoutPipeline::rebuild_hit_grid() const {
    hit_grid_.entries.clear();
    hit_grid_.spans.clear();
    hit_grid_.cell_items.clear();
    hit_grid_.child_scratch.clear();
    hit_grid_.cell_offsets.fill(0);
    hit_grid_.inv_cell_w = 0;
    hit_grid_.inv_cell_h = 0;
    hit_grid_.max_x = -1.0f;
    hit_grid_.max_y = -1.0f;
    if (root_ == kNoNode || viewport_.w <= 0.0f || viewport_.h <= 0.0f) {
        hit_grid_.valid = true;
        return;
    }
    const float inv_w = static_cast<float>(SpatialHitGrid::kDim) / viewport_.w;
    const float inv_h = static_cast<float>(SpatialHitGrid::kDim) / viewport_.h;
    if (!std::isfinite(inv_w) || !std::isfinite(inv_h) || inv_w <= 0.0f || inv_h <= 0.0f) {
        hit_grid_.valid = true;
        return;
    }
    hit_grid_.inv_cell_w = inv_w;
    hit_grid_.inv_cell_h = inv_h;
    if (hit_grid_.entries.capacity() < nodes_.size()) {
        hit_grid_.entries.reserve(nodes_.size());
        hit_grid_.spans.reserve(nodes_.size());
    }

    const auto collect = [&](const auto& self, NodeId id,
                             float s_min_x, float s_min_y, float s_max_x, float s_max_y) -> void {
        if (id == kNoNode) return;
        const auto* ptr = nodes_.find_ptr(id);
        if (!ptr || ptr->removed) return;
        const auto& n = *ptr;
        if (n.inactive || n.composite.opacity <= 0.0f) return;
        const auto& box = n.hitbox_rect;
        const float min_x = std::max(box.x, s_min_x);
        const float min_y = std::max(box.y, s_min_y);
        const float max_x = std::min(box.x + box.w, s_max_x);
        const float max_y = std::min(box.y + box.h, s_max_y);
        const bool inside_possible = (min_x < max_x) && (min_y < max_y);
        const bool is_scroll = scrolls(n.primitive);
        if (!inside_possible && is_scroll) return;

        const float c_min_x = is_scroll ? min_x : s_min_x;
        const float c_min_y = is_scroll ? min_y : s_min_y;
        const float c_max_x = is_scroll ? max_x : s_max_x;
        const float c_max_y = is_scroll ? max_y : s_max_y;

        if (n.first_child != kNoNode) {
            bool monotonic = true;
            uint32_t prev_z = 0;
            bool first = true;
            for (NodeId c = n.first_child; c != kNoNode; c = get(c).next_sibling) {
                const uint32_t cz = get(c).hitbox_z;
                if (!first && cz < prev_z) {
                    monotonic = false;
                    break;
                }
                prev_z = cz;
                first = false;
            }
            if (monotonic) {
                for (NodeId c = n.last_child; c != kNoNode; c = get(c).prev_sibling) {
                    self(self, c, c_min_x, c_min_y, c_max_x, c_max_y);
                }
            } else {
                const size_t saved = hit_grid_.child_scratch.size();
                uint32_t sib_idx = 0;
                for (NodeId c = n.first_child; c != kNoNode; c = get(c).next_sibling) {
                    hit_grid_.child_scratch.push_back({get(c).hitbox_z, sib_idx++, c});
                }
                auto slice = std::span(hit_grid_.child_scratch).subspan(saved);
                std::sort(slice.begin(), slice.end(), [](const auto& a, const auto& b) {
                    return std::tie(a.z, a.index) > std::tie(b.z, b.index);
                });
                const size_t end = hit_grid_.child_scratch.size();
                for (size_t k = saved; k < end; ++k) {
                    const NodeId cid = hit_grid_.child_scratch[k].id;
                    self(self, cid, c_min_x, c_min_y, c_max_x, c_max_y);
                }
                hit_grid_.child_scratch.resize(saved);
            }
        }

        if (inside_possible && max_x > 0.0f && max_y > 0.0f) {
            const float clamped_min_x = std::max(0.0f, min_x);
            const float clamped_min_y = std::max(0.0f, min_y);
            const int gx0 = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(clamped_min_x * inv_w));
            const int gx1 = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(max_x * inv_w));
            const int gy0 = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(clamped_min_y * inv_h));
            const int gy1 = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(max_y * inv_h));
            hit_grid_.entries.push_back({id, min_x, min_y, max_x, max_y});
            hit_grid_.spans.push_back({static_cast<uint8_t>(gx0), static_cast<uint8_t>(gx1),
                                       static_cast<uint8_t>(gy0), static_cast<uint8_t>(gy1)});
            hit_grid_.max_x = std::max(hit_grid_.max_x, max_x);
            hit_grid_.max_y = std::max(hit_grid_.max_y, max_y);
            for (int gy = gy0; gy <= gy1; ++gy) {
                const size_t row_off = static_cast<size_t>(gy * SpatialHitGrid::kDim);
                for (int gx = gx0; gx <= gx1; ++gx) {
                    ++hit_grid_.cell_offsets[row_off + static_cast<size_t>(gx) + 1];
                }
            }
        }
    };

    collect(collect, root_, -infinity, -infinity, infinity, infinity);

    for (size_t c = 0; c < SpatialHitGrid::kCellCount; ++c) {
        hit_grid_.cell_offsets[c + 1] += hit_grid_.cell_offsets[c];
        hit_grid_.cell_cursors[c] = hit_grid_.cell_offsets[c];
    }
    const uint32_t total_refs = hit_grid_.cell_offsets[SpatialHitGrid::kCellCount];
    hit_grid_.cell_items.resize(total_refs);
    for (uint32_t e_idx = 0; e_idx < static_cast<uint32_t>(hit_grid_.spans.size()); ++e_idx) {
        const auto s = hit_grid_.spans[e_idx];
        for (int gy = s.gy0; gy <= s.gy1; ++gy) {
            const size_t row_off = static_cast<size_t>(gy * SpatialHitGrid::kDim);
            for (int gx = s.gx0; gx <= s.gx1; ++gx) {
                const size_t cell = row_off + static_cast<size_t>(gx);
                hit_grid_.cell_items[hit_grid_.cell_cursors[cell]++] = e_idx;
            }
        }
    }
    hit_grid_.valid = true;
}

NodeId LayoutPipeline::hit_test(float x, float y) const {
    if (root_ == kNoNode) return kNoNode;
    if (lazy_prepaint_pending_) flush_deferred_prepaint();
    const bool uncommitted = frame_ == 0 || !tree_changes_.empty() || !prepaint_.empty() ||
                             !dirty_[static_cast<size_t>(DIRTY_TREE)].empty() ||
                             !dirty_[static_cast<size_t>(DIRTY_LAYOUT)].empty() ||
                             !dirty_[static_cast<size_t>(DIRTY_COMPOSITE)].empty();
    if (uncommitted || nodes_.size() <= 32) {
        return hit_test_tree(root_, x, y);
    }
    if (!hit_grid_.valid) rebuild_hit_grid();
    if (hit_grid_.inv_cell_w <= 0.0f || hit_grid_.inv_cell_h <= 0.0f) {
        return hit_test_tree(root_, x, y);
    }
    if (!(x >= 0.0f && y >= 0.0f) || x >= hit_grid_.max_x || y >= hit_grid_.max_y) {
        return kNoNode;
    }
    const int gx = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(x * hit_grid_.inv_cell_w));
    const int gy = std::min(SpatialHitGrid::kDim - 1, static_cast<int>(y * hit_grid_.inv_cell_h));
    const size_t cell = static_cast<size_t>(gy * SpatialHitGrid::kDim + gx);
    const uint32_t begin = hit_grid_.cell_offsets[cell];
    const uint32_t end = hit_grid_.cell_offsets[cell + 1];
    const auto* items = hit_grid_.cell_items.data();
    const auto* entries = hit_grid_.entries.data();
    for (uint32_t i = begin; i < end; ++i) {
        const auto& e = entries[items[i]];
        if (x >= e.min_x && y >= e.min_y && x < e.max_x && y < e.max_y) {
            return e.id;
        }
    }
    return kNoNode;
}

} // namespace kova::ui
