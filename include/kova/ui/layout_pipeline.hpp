#pragma once

#include "kova/ui/virtual_accessibility.hpp"
#include "kova/ui/prepared_text.hpp"
#include "kova/ui/shader_view.hpp"
#include "kova/view_backend/view_hir.hpp"
#include "kova/view_backend/grid_style.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <new>
#include <string_view>
#include <unordered_map>

namespace kova::ui {

struct CanvasTape;

using view_backend::BOUNDARY_RELAYOUT_RIGID;
using view_backend::BOUNDARY_REPAINT_LAYER;
using view_backend::DirtyTier;
using view_backend::PrimitiveKind;

using Paint = KovaMountPaint;

// The simulator pins its Unicode data instead of consulting the host ICU/Pango
// version. Keeping these constants public makes layout digests reproducible
// when the surrounding toolchain changes.
struct SimFontMetrics {
    static constexpr std::string_view unicode_version = "15.1.0";
    static constexpr uint32_t uax14_revision = 51;
    static constexpr float line_height_ratio = 1.2f;
    static constexpr float latin_advance_ratio = 0.5f;
    static constexpr float mono_advance_ratio = 0.6f;

    [[nodiscard]] static ShapedText measure(std::string_view text, uint32_t font_token,
                                            float font_size, float max_width_px);
    [[nodiscard]] static bool is_east_asian_wide(uint32_t scalar) noexcept;
};

// A bounded paragraph-measurement cache around a host shaper. The cache key is
// deliberately independent of paint state: text content, font token, font size
// and the exact maximum line width, plus numeric formatting for prepared runs.
// Host callbacks run outside the cache lock.
// invalidate() advances a generation so late results cannot be retained.
class TextMeasureBridge {
public:
    explicit TextMeasureBridge(size_t capacity = 256, TextMeasure host_measure = nullptr,
                               TextBackend backend = TextBackend::Deterministic);
    ~TextMeasureBridge();
    TextMeasureBridge(const TextMeasureBridge&) = delete;
    TextMeasureBridge& operator=(const TextMeasureBridge&) = delete;

    [[nodiscard]] ShapedText measure(std::string_view text, uint32_t font_token,
                                     float font_size, float max_width_px);
    void invalidate();
    [[nodiscard]] uint64_t generation() const noexcept;
    [[nodiscard]] size_t capacity() const noexcept;
    [[nodiscard]] size_t size() const noexcept;
    [[nodiscard]] uint64_t cache_hits() const noexcept;
    [[nodiscard]] uint64_t cache_misses() const noexcept;
    [[nodiscard]] uint64_t evictions() const noexcept;
    [[nodiscard]] uint64_t measurement_calls() const noexcept;

private:
    friend class LayoutPipeline;
    struct Result {
        ShapedText bounds;
        PreparedTextHandle prepared;
    };
    [[nodiscard]] Result lookup(std::string_view text, TextFingerprint content, uint32_t font_token,
                                float font_size, float max_width_px, FontVariantNumeric numeric);
    [[nodiscard]] uint64_t generation_relaxed() const noexcept;
    [[nodiscard]] bool enabled_relaxed() const noexcept;
    void add_hits(uint64_t count) noexcept;
    void recycle_if_unique(PreparedTextHandle&& handle) noexcept;
    void ensure_min_capacity(size_t min_capacity);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class Display : uint8_t { Stack, Flex, Grid };
enum class Direction : uint8_t { Row, Column, RowReverse, ColumnReverse };
enum class FlexWrap : uint8_t { NoWrap, Wrap, WrapReverse };
enum class Align : uint8_t { Stretch, Start, Center, End, Baseline, Auto };
enum class Justify : uint8_t { Start, Center, End, SpaceBetween, SpaceAround, SpaceEvenly };
enum class ScrollAxis : uint8_t { X, Y };

enum class AlignContent : uint8_t { Stretch, Start, Center, End, SpaceBetween, SpaceAround, SpaceEvenly };
// Values match x.ui.FontToken and the MountBatch text record.
enum class FontToken : uint32_t { Body, Caption, TitleMd, TitleLg, Mono, TabularNums };

struct Viewport {
    float w, h;
    bool operator==(const Viewport&) const = default;
};

struct Edges {
    float top = 0, right = 0, bottom = 0, left = 0;
    static constexpr Edges all(float amount) noexcept { return {amount, amount, amount, amount}; }
    bool operator==(const Edges&) const = default;
};

using SafeAreaInsets = Edges;

struct KeyboardInset {
    float bottom = 0;
    bool operator==(const KeyboardInset&) const = default;
};

struct LayoutEnvironment {
    SafeAreaInsets safe_area;
    KeyboardInset keyboard;
    bool operator==(const LayoutEnvironment&) const = default;
};

using view_backend::GridUnit;
using view_backend::GridTrack;
using view_backend::GridPlacement;

struct Style {
    // Negative extents are auto. Overlay offsets are relative to its parent.
    float width = -1, height = -1;
    float min_width = 0, min_height = 0, max_width = -1, max_height = -1;
    float flex = 0, gap = 0, border_width = 0;
    // Stack preserves the original Kova defaults. Flex uses CSS defaults.
    Display display = Display::Stack;
    float flex_grow = 0, flex_shrink = -1, flex_basis = -1;
    float row_gap = -1, column_gap = -1;
    int32_t order = 0;
    FlexWrap flex_wrap = FlexWrap::NoWrap;
    Align align_self = Align::Auto;
    AlignContent align_content = AlignContent::Stretch;
    std::vector<GridTrack> grid_template_columns, grid_template_rows;
    GridPlacement grid_column, grid_row;
    bool use_safe_area = false, use_keyboard_inset = false;
    Edges padding, margin;
    float overlay_x = 0, overlay_y = 0;
    Direction direction = Direction::Column;
    Align align = Align::Stretch;
    Justify justify = Justify::Start;
    bool sized_by_parent = false;
    bool repaint_boundary = false;
    bool window_drag = false;
    uint32_t font_token = 0;
    float font_size = 14;
    FontVariantNumeric font_variant_numeric = FontVariantNumeric::Normal;
    Composite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
    Paint paint{};
    bool operator==(const Style&) const = default;
};

// Immutable, pre-validated style archetype shared across nodes via copy-on-write.
// Nodes bound to an archetype read layout metrics through a single pointer while
// keeping hot Paint and Composite state inline so paint/scroll mutations never detach.
class StyleArchetype {
public:
    explicit StyleArchetype(Style style);
    [[nodiscard]] static std::shared_ptr<const StyleArchetype> create(Style style);
    [[nodiscard]] const Style& style() const noexcept { return style_; }

private:
    Style style_;
};

using StyleArchetypePtr = std::shared_ptr<const StyleArchetype>;

struct NodeSpec {
    PrimitiveKind primitive = PrimitiveKind::View;
    Style style;
    Role role = Role::None;
    std::string name;
    std::string text;
    uint32_t structural_slot_id = 0;
    uint8_t boundary_flags = 0;
    AccessibilityMetadata accessibility;
    VirtualAccessibilityProvider virtual_accessibility;
    StyleArchetypePtr style_archetype = nullptr;
};

struct Hitbox {
    NodeId node_id = kNoNode;
    Rect rect{};
    uint32_t z_index = 0; // Paint order within the parent. Overlays follow in-flow siblings.
};

struct TextSpanRun {
    uint32_t byte_begin = 0;
    uint32_t byte_end = 0;
    uint32_t color = 0; // 0 = inherit node paint.color
    uint32_t bg = 0;    // 0 = transparent / inherit node paint.bg
    uint32_t flags = 0; // reserved style/preedit flags

    bool operator==(const TextSpanRun&) const noexcept = default;
};

struct RetainedNode {
    PrimitiveKind primitive = PrimitiveKind::View;
    Style style;
    Role role = Role::None;
    std::string name;
    std::string text;
    uint32_t structural_slot_id = 0;
    uint8_t boundary_flags = 0;
    AccessibilityMetadata accessibility;
    NodeId parent = kNoNode, first_child = kNoNode, next_sibling = kNoNode;
    Rect bounds{}; // Parent-local layout bounds.
    Hitbox hitbox;
    bool inactive = false;
};

struct FrameTrace {
    size_t mount_ops = 0;
    size_t relayout_nodes = 0;
    size_t repaint_layers = 0;
    size_t composite_ops = 0;
    size_t heap_allocs = 0; // Frame-owned heap allocations. Storage grows between commits.
};

class LayoutPipeline {
public:
    // Non-zero quantum axes round padding and border insets up to whole
    // terminal cells before intrinsic layout and painting metrics diverge.
    // Native layout gets its metrics from the prepared runs it mounts.
    explicit LayoutPipeline(Viewport viewport, size_t text_cache_capacity = 256,
                            TextMeasure measure = nullptr,
                            TextBackend backend = TextBackend::Deterministic,
                            Viewport quantum = {});
    explicit LayoutPipeline(Viewport viewport, size_t text_cache_capacity, TextMeasure measure,
                            Viewport quantum);
    ~LayoutPipeline();
    LayoutPipeline(const LayoutPipeline&) = delete;
    LayoutPipeline& operator=(const LayoutPipeline&) = delete;

    static void validate_style(const Style& style);
    [[nodiscard]] static size_t hot_node_size() noexcept;
    NodeId create_node(NodeId parent, NodeSpec spec, NodeId before = kNoNode);
    void remove_node(NodeId id);
    // Reconcile the complete order of existing child IDs (stable keys).
    // Use create_node/remove_node for insertions/removals.
    void reorder_children(NodeId parent, std::span<const NodeId> order);
    void set_style(NodeId id, Style style);
    void set_style_archetype(NodeId id, const StyleArchetypePtr& archetype);
    [[nodiscard]] bool is_style_shared(NodeId id) const;
    void set_paint(NodeId id, Paint paint);
    // Accept an offset already applied by the host and update prepaint geometry.
    // Feedback for a retired node is ignored while the host catches up.
    void sync_scroll_offset(NodeId id, ScrollAxis axis, float offset);
    void set_text(NodeId id, std::string_view text);
    void set_text_prehashed(NodeId id, std::string_view text, TextFingerprint content);
    // Attach inline styled text spans to a Text node without spawning child nodes.
    // Spans are stored in ColdNodePayload so plain Text nodes incur zero hot-path overhead.
    void set_text_spans(NodeId id, std::span<const TextSpanRun> spans);
    [[nodiscard]] std::span<const TextSpanRun> node_text_spans(NodeId id) const;
    // Canvas commands are retained independently of layout and mount ABI.
    void set_canvas_tape(NodeId id, CanvasTape tape);
    // The view remains valid until the tape is replaced or the node is removed.
    [[nodiscard]] CanvasTape canvas_tape(NodeId id) const;
    void set_shader(NodeId id, std::unique_ptr<ShaderView> shader);
    [[nodiscard]] ShaderView* shader(NodeId id);
    [[nodiscard]] const ShaderView* shader(NodeId id) const;
    void set_name(NodeId id, std::string_view name);
    void set_virtual_accessibility(NodeId id, VirtualAccessibilityProvider provider);
    [[nodiscard]] const std::shared_ptr<VirtualAccessibilityScene>& virtual_accessibility() const noexcept {
        return accessibility_;
    }
    void set_subtree_inactive(NodeId id, bool inactive);
    void resize(Viewport viewport);
    void set_environment(LayoutEnvironment environment);
    void mark_dirty(NodeId id, DirtyTier tier);

    [[nodiscard]] MountBatch commit();
    [[nodiscard]] MountBatch last_batch() const {
        if (trace_frame_ == 0) return {};
        const auto batch = arena_.last_batch();
        return MountBatch{batch.bytes(), batch.prepared_texts(), committed_accessibility_};
    }
    [[nodiscard]] const FrameTrace& trace() const noexcept { return trace_; }
    void clear_trace() noexcept;
    [[nodiscard]] bool visited_in_last_layout(NodeId id) const;
    [[nodiscard]] bool has_layout_overflow() const noexcept { return overflow_count_ != 0; }
    [[nodiscard]] bool has_overlapping_hitboxes() const noexcept {
        if (lazy_prepaint_pending_) flush_deferred_prepaint();
        return overlap_count_ != 0;
    }
    [[nodiscard]] NodeId root() const noexcept { return root_; }
    [[nodiscard]] NodeId hit_test(float x, float y) const;
    [[nodiscard]] const RetainedNode& node(NodeId id) const;
    [[nodiscard]] Rect node_bounds(NodeId id) const;
    [[nodiscard]] const Style& node_base_style(NodeId id) const;
    [[nodiscard]] const Paint& node_paint(NodeId id) const;
    [[nodiscard]] const Composite& node_composite(NodeId id) const;
    [[nodiscard]] std::string_view node_text(NodeId id) const;
    [[nodiscard]] NodeId node_parent(NodeId id) const;
    [[nodiscard]] bool node_style_equals(NodeId id, const Style& style) const;
    [[nodiscard]] bool contains(NodeId id) const;
    [[nodiscard]] const ShapedTextCache& text_cache() const noexcept { return text_cache_; }
    [[nodiscard]] const TextMeasureBridge& text_measure_bridge() const noexcept { return measure_bridge_; }
    [[nodiscard]] TextMeasureBridge& text_measure_bridge() noexcept { return measure_bridge_; }
    [[nodiscard]] ShapedText measure_text(std::string_view text, FontToken font,
                                         float size, float width);

private:
    friend class SimWindow;

    struct ColdNodePayload {
        std::unique_ptr<Style> owned_style;
        std::string name;
        std::string role_description;
        std::vector<std::byte> canvas_bytes;
        std::unique_ptr<ShaderView> shader;
        std::vector<TextSpanRun> text_spans;

        [[nodiscard]] bool empty() const noexcept {
            return !owned_style && name.empty() && role_description.empty() &&
                   canvas_bytes.empty() && !shader && text_spans.empty();
        }
    };

    struct Node {
        const Style* base_style = nullptr;
        std::string text;
        PreparedTextHandle prepared;
        TextFingerprint fingerprint{};
        Composite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
        mutable Composite world{};
        Paint paint{};
        Rect bounds{};
        mutable Rect hitbox_rect{};
        mutable Rect clip{};
        Rect text_box{};
        Viewport measured{}, measure_offer{}, measure_forced{};
        NodeId parent = kNoNode, first_child = kNoNode, last_child = kNoNode;
        NodeId next_sibling = kNoNode, prev_sibling = kNoNode, repaint_layer = kNoNode;
        uint32_t layout_frame = 0, paint_frame = 0, prepaint_frame = 0;
        mutable uint32_t overlap_frame = 0;
        uint32_t measure_frame = 0;
        uint32_t structural_slot_id = 0, hitbox_z = 0, paint_order = 0;
        float sent_border_width = 0;
        uint16_t depth = 1;
        PrimitiveKind primitive = PrimitiveKind::View;
        Role role = Role::None;
        uint8_t declared_boundaries = 0;
        uint8_t boundary_flags = 0;
        uint8_t pending = 0;
        uint8_t scroll_changes = KOVA_MOUNT_SCROLL_X_CHANGED | KOVA_MOUNT_SCROLL_Y_CHANGED;
        uint8_t heading_level = 0; // 0 = unset, 1..6 = heading level.
        bool removed : 1 = false;
        bool mounted : 1 = false;
        bool text_dirty : 1 = true;
        bool bounds_dirty : 1 = true;
        bool layer_dirty : 1 = true;
        bool paint_dirty : 1 = true;
        bool overflow : 1 = false;
        mutable bool overlap : 1 = false;
        bool text_overflow : 1 = false;
        mutable bool composite_visible : 1 = true;
        bool inactive : 1 = false;
        mutable bool inactive_in_tree : 1 = false;
        bool name_dirty : 1 = false;
        bool has_virtual_accessibility : 1 = false;
        bool has_shader : 1 = false;
        bool has_cold : 1 = false;
        bool hir_owned : 1 = false;
        bool subtree_dirty_this_frame : 1 = false;
        mutable bool ever_prepainted : 1 = false;
        mutable bool children_prepaint_dirty : 1 = false;
        mutable bool in_deferred_prepaint : 1 = false;
        bool layout_deferred : 1 = false;
        bool has_deferred_layout_children : 1 = false;
        mutable bool retained_fast_dirty : 1 = true;
        mutable bool retained_full_dirty : 1 = true;
    };

    struct FlexItem {
        NodeId id;
        size_t index;
        float base = 0, main = 0, cross = 0, baseline = 0;
        float factor = 0, violation = 0;
        bool frozen = false;
    };
    struct FlexLine {
        size_t first, end;
        float main = 0, cross = 0, baseline = 0;
    };

    struct GridItem {
        NodeId id;
        size_t index;
        size_t column, row, columns, rows;
        bool placed = false;
    };

    struct TreeChange {
        MountOpcode opcode;
        NodeId id;
        KovaMountPlacement placement;
    };

    class NodeTable {
    public:
        static constexpr size_t kPageBits = 8;
        static constexpr size_t kPageSize = size_t{1} << kPageBits;
        static constexpr size_t kPageMask = kPageSize - 1;

        NodeTable() = default;
        ~NodeTable() = default;
        NodeTable(const NodeTable&) = delete;
        NodeTable& operator=(const NodeTable&) = delete;

        void reserve_for_count(size_t total_id_limit) {
            const size_t pages_needed = (total_id_limit + kPageSize) >> kPageBits;
            if (pages_needed > pages_.capacity()) pages_.reserve(pages_needed);
        }

        [[nodiscard]] Node* find_ptr(NodeId id) noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            const size_t slot = id & kPageMask;
            if (!(page->hot_occupied[slot >> 6] & (uint64_t{1} << (slot & 63)))) return nullptr;
            return page->hot_ptr(slot);
        }
        [[nodiscard]] const Node* find_ptr(NodeId id) const noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            const auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            const size_t slot = id & kPageMask;
            if (!(page->hot_occupied[slot >> 6] & (uint64_t{1} << (slot & 63)))) return nullptr;
            return page->hot_ptr(slot);
        }
        [[nodiscard]] Node& at(NodeId id) {
            if (auto* p = find_ptr(id)) return *p;
            throw std::out_of_range("unknown UI node");
        }
        [[nodiscard]] const Node& at(NodeId id) const {
            if (const auto* p = find_ptr(id)) return *p;
            throw std::out_of_range("unknown UI node");
        }
        Node& emplace(NodeId id) {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            auto& page = pages_[page_idx];
            if (!page) page = free_page_ ? std::move(free_page_) : std::make_unique<Page>();
            const size_t slot = id & kPageMask;
            const uint64_t mask = uint64_t{1} << (slot & 63);
            if (!(page->hot_occupied[slot >> 6] & mask)) {
                std::construct_at(page->hot_ptr(slot));
                page->hot_occupied[slot >> 6] |= mask;
                ++page->live;
                ++size_;
            }
            return *page->hot_ptr(slot);
        }
        [[nodiscard]] RetainedNode& ensure_retained(NodeId id) const {
            auto* page = pages_[id >> kPageBits].get();
            const size_t slot = id & kPageMask;
            const uint64_t mask = uint64_t{1} << (slot & 63);
            if (!(page->retained_constructed[slot >> 6] & mask)) {
                std::construct_at(page->retained_ptr(slot));
                page->retained_constructed[slot >> 6] |= mask;
            }
            return *page->retained_ptr(slot);
        }
        void erase(NodeId id) noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return;
            auto& page = pages_[page_idx];
            if (!page) return;
            const size_t slot = id & kPageMask;
            const uint64_t mask = uint64_t{1} << (slot & 63);
            if (!(page->hot_occupied[slot >> 6] & mask)) return;
            std::destroy_at(page->hot_ptr(slot));
            page->hot_occupied[slot >> 6] &= ~mask;
            if (page->retained_constructed[slot >> 6] & mask) {
                std::destroy_at(page->retained_ptr(slot));
                page->retained_constructed[slot >> 6] &= ~mask;
            }
            --size_;
            if (--page->live == 0) free_page_ = std::move(page);
        }
        void reset_frame_stamps() noexcept {
            for (auto& page : pages_) {
                if (!page || page->live == 0) continue;
                for (size_t w = 0; w < 4; ++w) {
                    uint64_t bits = page->hot_occupied[w];
                    while (bits) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(bits));
                        bits &= bits - 1;
                        auto* n = page->hot_ptr((w << 6) | b);
                        n->layout_frame = n->paint_frame = n->prepaint_frame =
                            n->overlap_frame = n->measure_frame = 0;
                    }
                }
            }
        }
        [[nodiscard]] size_t size() const noexcept { return size_; }

    private:
        struct HotStorage {
            alignas(Node) unsigned char bytes[sizeof(Node)];
        };
        struct RetainedStorage {
            alignas(RetainedNode) unsigned char bytes[sizeof(RetainedNode)];
        };
        struct Page {
            uint32_t live = 0;
            std::array<uint64_t, 4> hot_occupied{};
            mutable std::array<uint64_t, 4> retained_constructed{};
            HotStorage hot[kPageSize];
            mutable RetainedStorage retained[kPageSize];

            Page() noexcept {}
            ~Page() {
                if (live == 0) return;
                for (size_t w = 0; w < 4; ++w) {
                    uint64_t hbits = hot_occupied[w];
                    while (hbits) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(hbits));
                        hbits &= hbits - 1;
                        std::destroy_at(hot_ptr((w << 6) | b));
                    }
                    uint64_t rbits = retained_constructed[w];
                    while (rbits) {
                        const unsigned b = static_cast<unsigned>(std::countr_zero(rbits));
                        rbits &= rbits - 1;
                        std::destroy_at(retained_ptr((w << 6) | b));
                    }
                }
            }
            Node* hot_ptr(size_t idx) noexcept { return std::launder(reinterpret_cast<Node*>(hot[idx].bytes)); }
            const Node* hot_ptr(size_t idx) const noexcept {
                return std::launder(reinterpret_cast<const Node*>(hot[idx].bytes));
            }
            RetainedNode* retained_ptr(size_t idx) const noexcept {
                return std::launder(reinterpret_cast<RetainedNode*>(retained[idx].bytes));
            }
        };
        std::vector<std::unique_ptr<Page>> pages_;
        std::unique_ptr<Page> free_page_;
        size_t size_ = 0;
    };

    struct CommitTextMru {
        static constexpr size_t kSets = 128;
        static constexpr size_t kWays = 2;
        static constexpr size_t kSlots = kSets * kWays;
        struct Slot {
            uint32_t stamp = 0;
            uint32_t font_token = 0;
            uint32_t font_size_bits = 0;
            uint32_t width_bits = 0;
            FontVariantNumeric numeric = FontVariantNumeric::Normal;
            uint8_t age = 0;
            bool in_prepared_list = false;
            TextFingerprint content{};
            const std::string* node_text = nullptr;
            TextMeasureBridge::Result result{};
        };
        std::vector<Slot> slots;
        std::vector<uint16_t> prepared_slots;
        uint32_t stamp = 0;
        bool active = false;
        uint64_t generation = 0;
        uint64_t pending_hits = 0;

        void advance_stamp() noexcept {
            if (++stamp == 0) {
                for (auto& slot : slots) slot.stamp = 0;
                stamp = 1;
            }
        }
    };

    NodeId create_hir_node(NodeId parent, NodeId before, PrimitiveKind primitive, Role role,
                           uint8_t heading_level, uint32_t structural_slot_id, uint8_t boundary_flags,
                           const StyleArchetypePtr& archetype, std::unique_ptr<Style> custom_style,
                           Paint paint, const Composite& composite, std::string name, std::string text,
                           std::string role_description, VirtualAccessibilityProvider virtual_a11y);
    [[nodiscard]] bool is_hir_node(NodeId id) const noexcept {
        const auto* n = nodes_.find_ptr(id);
        return n && !n->removed && n->hir_owned;
    }
    [[nodiscard]] Style effective_style(NodeId id) const;
    [[nodiscard]] const Style* retain_archetype(const StyleArchetypePtr& archetype);
    ColdNodePayload& ensure_cold(NodeId id, Node& n);
    [[nodiscard]] const ColdNodePayload* find_cold(NodeId id, const Node& n) const noexcept;
    void maybe_prune_cold(NodeId id, Node& n) noexcept;
    [[nodiscard]] std::string_view node_name(NodeId id, const Node& n) const noexcept;
    [[nodiscard]] std::string_view node_role_description(NodeId id, const Node& n) const noexcept;
    void update_shader_geometry(NodeId id, const Node& n) noexcept;

    Node& require_node(NodeId id);
    const Node& require_node(NodeId id) const;
    Node& get(NodeId id) { return nodes_.at(id); }
    const Node& get(NodeId id) const { return nodes_.at(id); }
    void reserve_frame(size_t nodes, size_t strings, size_t tree_changes);
    void reserve_node_removals(size_t count);
    void link(NodeId id, NodeId parent, NodeId before);
    void unlink(NodeId id);
    void retire_subtree(NodeId id);
    void queue(NodeId id, DirtyTier tier);
    bool definite_extent(const Node& node, bool width) const;
    bool relayout_stops_here(const Node& node) const;
    uint8_t boundaries(const Node& node) const;
    void schedule_prepaint(NodeId id);
    void update_layers(NodeId id, NodeId inherited);
    void repaint(NodeId id);
    void emit(NodeId id, MountOpcode opcode);
    void emit_tree(const TreeChange& change);
    bool layout(NodeId id, Rect rect);
    Viewport layout_flex(NodeId id, Rect inner, bool arrange, bool definite_main, bool definite_cross);
    Viewport layout_grid(NodeId id, Rect inner, bool arrange, bool definite_width, bool definite_height);
    Edges effective_padding(const Style& style) const;
    float flex_baseline(NodeId id, float width, float height);
    void layout_child(NodeId id, Rect rect, uint32_t z, bool ordered);
    void materialize_visible_deferred_children(NodeId scroll_id);
    void layout_overlays(NodeId id, Rect inner, uint32_t z, bool ordered);
    [[nodiscard]] TextMeasureBridge::Result measure_text(const Node& node, float width);
    void update_prepared_text(Node& node, Rect inner);
    Viewport measure(NodeId id, Viewport available, Viewport forced = {-1, -1});
    void prepaint(NodeId id);
    void prepaint(NodeId id, const Composite& parent, Rect clip, bool parent_visible, bool parent_inactive);
    void mark_ancestors_subtree_dirty(NodeId id);
    void mark_self_and_ancestors_subtree_dirty(NodeId id);
    void flush_deferred_prepaint() const noexcept;
    void prepaint_deferred_subtree(NodeId id, const Composite& parent, Rect clip,
                                   bool parent_visible, bool parent_inactive) const noexcept;
    [[nodiscard]] bool has_deferred_prepaint_ancestor(const Node& n) const noexcept;
    [[nodiscard]] Rect node_hitbox_rect(NodeId id) const;
    void schedule_overlap(NodeId id) const;
    void check_overlap(NodeId id) const;
    bool covered(NodeId id, uint8_t flags) const;
    [[nodiscard]] NodeId hit_test_tree(NodeId id, float x, float y) const noexcept;
    void rebuild_hit_grid() const;

    struct SpatialHitGrid {
        static constexpr int kDim = 32;
        static constexpr size_t kCellCount = static_cast<size_t>(kDim * kDim);
        struct Entry {
            NodeId id;
            float min_x, min_y, max_x, max_y;
        };
        struct CellSpan {
            uint8_t gx0, gx1, gy0, gy1;
        };
        struct OrderedChild {
            uint32_t z;
            uint32_t index;
            NodeId id;
        };
        bool valid = false;
        float inv_cell_w = 0;
        float inv_cell_h = 0;
        float max_x = -1;
        float max_y = -1;
        std::array<uint32_t, kCellCount + 1> cell_offsets{};
        std::array<uint32_t, kCellCount> cell_cursors{};
        std::vector<Entry> entries;
        std::vector<CellSpan> spans;
        std::vector<uint32_t> cell_items;
        std::vector<OrderedChild> child_scratch;
    };

    class FrameMemory final : public std::pmr::memory_resource {
    public:
        size_t allocations = 0;

    private:
        void* do_allocate(size_t bytes, size_t alignment) override;
        void do_deallocate(void* p, size_t bytes, size_t alignment) override;
        bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
            return this == &other;
        }
    };

    Viewport viewport_;
    LayoutEnvironment environment_;
    Viewport quantum_;
    NodeId root_ = kNoNode, next_id_ = 1;
    Style default_style_{};
    NodeTable nodes_;
    std::unordered_map<NodeId, ColdNodePayload> cold_nodes_;
    std::vector<StyleArchetypePtr> archetypes_;
    std::unordered_map<const StyleArchetype*, const Style*> archetype_index_;
    CommitTextMru commit_mru_;
    mutable SpatialHitGrid hit_grid_;
    size_t reserved_nodes_ = 0, reserved_strings_ = 0, reserved_tree_changes_ = 0;
    mutable FrameMemory frame_memory_;
    std::array<std::pmr::vector<NodeId>, 4> dirty_;
    std::pmr::vector<TreeChange> tree_changes_{&frame_memory_};
    std::pmr::vector<NodeId> retired_{&frame_memory_}, prepaint_{&frame_memory_};
    std::pmr::vector<NodeId> subtree_dirty_marked_{&frame_memory_};
    mutable std::pmr::vector<NodeId> overlap_{&frame_memory_};
    mutable std::pmr::vector<Rect> overlap_rects_{&frame_memory_};
    mutable std::vector<NodeId> deferred_prepaint_roots_;
    size_t active_geometry_observers_ = 0;
    mutable bool lazy_prepaint_pending_ = false;
    std::pmr::vector<FlexItem> flex_items_{&frame_memory_};
    std::pmr::vector<GridItem> grid_items_{&frame_memory_};
    std::pmr::vector<FlexLine> flex_lines_{&frame_memory_};
    FrameArena arena_{4096, &frame_memory_};
    PreparedTextCache text_cache_;
    TextMeasureBridge measure_bridge_;
    TextBackend text_backend_;
    FrameTrace trace_;
    std::shared_ptr<VirtualAccessibilityScene> accessibility_ = std::make_shared<VirtualAccessibilityScene>();
    std::shared_ptr<VirtualAccessibilityScene> committed_accessibility_;
    uint32_t frame_ = 0;
    uint64_t trace_frame_ = 0;
    size_t string_bytes_ = 0, overflow_count_ = 0, text_node_count_ = 0;
    mutable size_t overlap_count_ = 0;
    bool auto_scale_text_cache_ = false;
};

} // namespace kova::ui
