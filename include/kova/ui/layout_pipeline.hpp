#pragma once

#include "kova/ui/virtual_accessibility.hpp"
#include "kova/ui/prepared_text.hpp"
#include "kova/ui/shader_view.hpp"
#include "kova/view_backend/view_hir.hpp"
#include "kova/view_backend/grid_style.hpp"

#include <array>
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
    void add_hits(uint64_t count) noexcept;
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
};

struct Hitbox {
    NodeId node_id = kNoNode;
    Rect rect{};
    uint32_t z_index = 0; // Paint order within the parent. Overlays follow in-flow siblings.
};

struct RetainedNode : NodeSpec {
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
    NodeId create_node(NodeId parent, NodeSpec spec, NodeId before = kNoNode);
    void remove_node(NodeId id);
    // Reconcile the complete order of existing child IDs (stable keys).
    // Use create_node/remove_node for insertions/removals.
    void reorder_children(NodeId parent, std::span<const NodeId> order);
    void set_style(NodeId id, Style style);
    void set_paint(NodeId id, Paint paint);
    // Accept an offset already applied by the host and update prepaint geometry.
    // Feedback for a retired node is ignored while the host catches up.
    void sync_scroll_offset(NodeId id, ScrollAxis axis, float offset);
    void set_text(NodeId id, std::string_view text);
    void set_text_prehashed(NodeId id, std::string_view text, TextFingerprint content);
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
    [[nodiscard]] bool has_overlapping_hitboxes() const noexcept { return overlap_count_ != 0; }
    [[nodiscard]] NodeId root() const noexcept { return root_; }
    [[nodiscard]] const RetainedNode& node(NodeId id) const;
    [[nodiscard]] bool contains(NodeId id) const;
    [[nodiscard]] const ShapedTextCache& text_cache() const noexcept { return text_cache_; }
    [[nodiscard]] const TextMeasureBridge& text_measure_bridge() const noexcept { return measure_bridge_; }
    [[nodiscard]] TextMeasureBridge& text_measure_bridge() noexcept { return measure_bridge_; }
    [[nodiscard]] ShapedText measure_text(std::string_view text, FontToken font,
                                         float size, float width);

private:
    friend class SimWindow;

    struct Node : RetainedNode {
        std::vector<std::byte> canvas_bytes;
        uint32_t depth = 1;
        uint8_t declared_boundaries = 0;
        uint8_t pending = 0;
        uint8_t scroll_changes = KOVA_MOUNT_SCROLL_X_CHANGED | KOVA_MOUNT_SCROLL_Y_CHANGED;
        bool removed = false, mounted = false, text_dirty = true, bounds_dirty = true;
        bool layer_dirty = true, paint_dirty = true, overflow = false, overlap = false, text_overflow = false;
        bool composite_visible = true;
        bool inactive_in_tree = false;
        bool name_dirty = false, has_virtual_accessibility = false;
        NodeId last_child = kNoNode, prev_sibling = kNoNode, repaint_layer = kNoNode;
        uint64_t layout_frame = 0, paint_frame = 0, prepaint_frame = 0, overlap_frame = 0;
        uint64_t measure_frame = 0;
        Viewport measured{}, measure_offer{}, measure_forced{};
        PreparedTextHandle prepared;
        Rect text_box{};
        float sent_border_width = 0;
        uint32_t paint_order = 0;
        Rect clip{};
        Composite world{};
        TextFingerprint fingerprint{};
        std::unique_ptr<ShaderView> shader;

        void update_shader_geometry() noexcept;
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

        [[nodiscard]] Node* find_ptr(NodeId id) noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            auto& slot = page->slots[id & kPageMask];
            return slot.occupied ? slot.ptr() : nullptr;
        }
        [[nodiscard]] const Node* find_ptr(NodeId id) const noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return nullptr;
            const auto* page = pages_[page_idx].get();
            if (!page) return nullptr;
            const auto& slot = page->slots[id & kPageMask];
            return slot.occupied ? slot.ptr() : nullptr;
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
            auto& slot = page->slots[id & kPageMask];
            if (!slot.occupied) {
                std::construct_at(slot.ptr());
                slot.occupied = true;
                ++page->live;
                ++size_;
            }
            return *slot.ptr();
        }
        void erase(NodeId id) noexcept {
            const size_t page_idx = id >> kPageBits;
            if (page_idx >= pages_.size()) return;
            auto& page = pages_[page_idx];
            if (!page) return;
            auto& slot = page->slots[id & kPageMask];
            if (!slot.occupied) return;
            std::destroy_at(slot.ptr());
            slot.occupied = false;
            --size_;
            if (--page->live == 0) free_page_ = std::move(page);
        }
        [[nodiscard]] size_t size() const noexcept { return size_; }

    private:
        struct Slot {
            bool occupied = false;
            alignas(Node) unsigned char storage[sizeof(Node)];
            Node* ptr() noexcept { return std::launder(reinterpret_cast<Node*>(storage)); }
            const Node* ptr() const noexcept { return std::launder(reinterpret_cast<const Node*>(storage)); }
        };
        struct Page {
            uint32_t live = 0;
            std::array<Slot, kPageSize> slots;
            Page() noexcept {}
            ~Page() {
                if (live == 0) return;
                for (auto& s : slots) {
                    if (s.occupied) {
                        std::destroy_at(s.ptr());
                        s.occupied = false;
                    }
                }
            }
        };
        std::vector<std::unique_ptr<Page>> pages_;
        std::unique_ptr<Page> free_page_;
        size_t size_ = 0;
    };

    struct CommitTextMru {
        bool active = false;
        bool valid = false;
        uint64_t generation = 0;
        TextFingerprint content{};
        uint32_t font_token = 0;
        uint32_t font_size_bits = 0;
        uint32_t width_bits = 0;
        FontVariantNumeric numeric = FontVariantNumeric::Normal;
        std::string_view text;
        TextMeasureBridge::Result result{};
        uint64_t pending_hits = 0;
    };

    Node& require_node(NodeId id);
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
    void schedule_overlap(NodeId id);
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
    void layout_overlays(NodeId id, Rect inner, uint32_t z, bool ordered);
    [[nodiscard]] TextMeasureBridge::Result measure_text(const Node& node, float width);
    void update_prepared_text(Node& node, Rect inner);
    Viewport measure(NodeId id, Viewport available, Viewport forced = {-1, -1});
    void prepaint(NodeId id);
    void prepaint(NodeId id, const Composite& parent, Rect clip, bool parent_visible, bool parent_inactive);
    void check_overlap(NodeId id);
    bool covered(NodeId id, uint8_t flags) const;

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
    NodeTable nodes_;
    CommitTextMru commit_mru_;
    size_t reserved_nodes_ = 0, reserved_strings_ = 0, reserved_tree_changes_ = 0;
    FrameMemory frame_memory_;
    std::array<std::pmr::vector<NodeId>, 4> dirty_;
    std::pmr::vector<TreeChange> tree_changes_{&frame_memory_};
    std::pmr::vector<NodeId> retired_{&frame_memory_}, prepaint_{&frame_memory_};
    std::pmr::vector<NodeId> overlap_{&frame_memory_}, overlap_scratch_{&frame_memory_};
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
    uint64_t frame_ = 0, trace_frame_ = 0;
    size_t string_bytes_ = 0, overflow_count_ = 0, overlap_count_ = 0;
};

} // namespace kova::ui
