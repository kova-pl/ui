#pragma once

#include "kova/ui/canvas.hpp"
#include "kova/ui/layout_pipeline.hpp"

#include <array>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace kova::ui_host {

struct HostSceneNode {
    ui::NodeId parent = ui::kNoNode;
    std::vector<ui::NodeId> children;
    uint32_t depth = 0;
    uint64_t generation = 0;
    ui::PrimitiveKind primitive = ui::PrimitiveKind::View;
    ui::Role role = ui::Role::None;
    ui::Rect bounds{};
    ui::Composite composite{1, 0, 0, 1, 0, 0, 1, 0, 0};
    ui::Paint paint{};
    float border_width = 0;
    std::string name;
    std::string text;
    std::vector<ui::TextSpanRun> text_spans;
    float font_size = 14;
    uint32_t font_token = 0;
    bool repaint_layer = false;

    [[nodiscard]] bool focusable() const noexcept {
        return primitive == ui::PrimitiveKind::Input || role == ui::Role::TextBox ||
               role == ui::Role::Button || role == ui::Role::Option ||
               role == ui::Role::Link || role == ui::Role::ListItem;
    }
};

// O(1) paged flat node storage indexed directly by NodeId for IDs below kFastIdLimit,
// with a cold sparse map fallback for synthetic extreme IDs. Pointers to slots within
// allocated pages remain stable across page additions.
class HostNodeTable {
public:
    static constexpr uint32_t kPageShift = 10;
    static constexpr uint32_t kPageSize = 1u << kPageShift; // 1024 slots/page
    static constexpr uint32_t kPageMask = kPageSize - 1u;
    static constexpr uint32_t kFastIdLimit = 1u << 20;      // 1,048,576 fast direct IDs

    [[nodiscard]] size_t size() const noexcept { return count_; }
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }

    [[nodiscard]] HostSceneNode* find_ptr(ui::NodeId id) noexcept {
        if (id == ui::kNoNode) return nullptr;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return nullptr;
            auto& page = *pages_[page_idx];
            const uint32_t slot = id & kPageMask;
            return page.live[slot] ? &page.slots[slot] : nullptr;
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] const HostSceneNode* find_ptr(ui::NodeId id) const noexcept {
        if (id == ui::kNoNode) return nullptr;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return nullptr;
            const auto& page = *pages_[page_idx];
            const uint32_t slot = id & kPageMask;
            return page.live[slot] ? &page.slots[slot] : nullptr;
        }
        const auto it = sparse_.find(id);
        return it == sparse_.end() ? nullptr : &it->second;
    }

    [[nodiscard]] bool contains(ui::NodeId id) const noexcept { return find_ptr(id) != nullptr; }

    [[nodiscard]] HostSceneNode& at(ui::NodeId id) {
        auto* ptr = find_ptr(id);
        if (!ptr) throw std::out_of_range("HostNodeTable::at: unknown node");
        return *ptr;
    }

    [[nodiscard]] const HostSceneNode& at(ui::NodeId id) const {
        const auto* ptr = find_ptr(id);
        if (!ptr) throw std::out_of_range("HostNodeTable::at: unknown node");
        return *ptr;
    }

    HostSceneNode& emplace(ui::NodeId id, HostSceneNode&& value) {
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size()) pages_.resize(page_idx + 1);
            if (!pages_[page_idx]) pages_[page_idx] = std::make_unique<Page>();
            auto& page = *pages_[page_idx];
            const uint32_t slot = id & kPageMask;
            if (!page.live[slot]) {
                page.live[slot] = 1;
                ++count_;
            }
            page.slots[slot] = std::move(value);
            return page.slots[slot];
        }
        auto [it, inserted] = sparse_.insert_or_assign(id, std::move(value));
        if (inserted) ++count_;
        return it->second;
    }

    bool erase(ui::NodeId id) noexcept {
        if (id == ui::kNoNode) return false;
        if (id < kFastIdLimit) [[likely]] {
            const uint32_t page_idx = id >> kPageShift;
            if (page_idx >= pages_.size() || !pages_[page_idx]) return false;
            auto& page = *pages_[page_idx];
            const uint32_t slot = id & kPageMask;
            if (!page.live[slot]) return false;
            page.live[slot] = 0;
            page.slots[slot] = HostSceneNode{};
            --count_;
            return true;
        }
        if (sparse_.erase(id)) {
            --count_;
            return true;
        }
        return false;
    }

private:
    struct Page {
        std::array<HostSceneNode, kPageSize> slots{};
        std::array<uint8_t, kPageSize> live{};
    };
    std::vector<std::unique_ptr<Page>> pages_;
    std::unordered_map<ui::NodeId, HostSceneNode> sparse_;
    size_t count_ = 0;
};

struct HostRegion {
    ui::NodeId node = ui::kNoNode;
    ui::Rect bounds{};
    ui::Rect clip{};
    ui::Rect local_bounds{};
    ui::Composite transform{1, 0, 0, 1, 0, 0, 1, 0, 0};
    bool visible = false;
};

struct HostApplyResult {
    std::vector<ui::NodeId> retired;
    bool structural = false;
    bool geometry_changed = false;
};

// Shared, platform-agnostic shadow scene core for native/embedded UI hosts.
// Provides O(1) paged flat node lookup, O(delta) two-phase atomic MountBatch
// validation and commit, world transform/clip region calculation, a 16x16 CSR
// spatial grid index for O(1) hit testing, and deterministic Canvas2D rasterization.
class HostSceneCore {
public:
    static constexpr int kGridDim = 16;
    static constexpr size_t kGridCells = static_cast<size_t>(kGridDim * kGridDim);

    [[nodiscard]] static bool valid_viewport(ui::Viewport viewport) noexcept;
    [[nodiscard]] static bool valid_rect(ui::Rect rect) noexcept;
    [[nodiscard]] static bool valid_composite(const ui::Composite& composite) noexcept;
    [[nodiscard]] static bool valid_paint(const ui::Paint& paint) noexcept;
    [[nodiscard]] static view_backend::DirtyTier dirty_tier_for(uint8_t opcode);
    static void write_json_string(std::ostream& out, std::string_view value);

    [[nodiscard]] static ui::Rect intersect_rect(ui::Rect a, ui::Rect b) noexcept;
    [[nodiscard]] static bool rect_contains(ui::Rect rect, float x, float y) noexcept;
    [[nodiscard]] static ui::Composite combine_composite(ui::Composite parent, ui::Composite child) noexcept;
    [[nodiscard]] static ui::Rect transform_rect(ui::Rect bounds, ui::Composite world) noexcept;
    [[nodiscard]] static std::optional<std::pair<float, float>> local_point(
        ui::Composite world, float x, float y) noexcept;
    [[nodiscard]] static bool clips_children(ui::PrimitiveKind primitive) noexcept;

    [[nodiscard]] ui::NodeId root() const noexcept { return root_; }
    [[nodiscard]] const HostNodeTable& nodes() const noexcept { return nodes_; }
    [[nodiscard]] HostNodeTable& nodes() noexcept { return nodes_; }
    [[nodiscard]] bool contains(ui::NodeId id) const noexcept { return nodes_.contains(id); }
    [[nodiscard]] HostSceneNode* find_ptr(ui::NodeId id) noexcept { return nodes_.find_ptr(id); }
    [[nodiscard]] const HostSceneNode* find_ptr(ui::NodeId id) const noexcept { return nodes_.find_ptr(id); }
    [[nodiscard]] HostSceneNode& get(ui::NodeId id);
    [[nodiscard]] const HostSceneNode& get(ui::NodeId id) const;

    // Atomically validate and apply a MountBatch using an O(delta) sparse overlay.
    // Throws std::invalid_argument on malformed operations without mutating state.
    HostApplyResult apply(ui::MountBatch batch);

    void mark_geometry_dirty() noexcept { geometry_dirty_ = true; }
    [[nodiscard]] bool geometry_dirty() const noexcept { return geometry_dirty_; }

    // Recompute flattened paint/hit regions and the 16x16 CSR spatial grid index.
    void compute_regions(ui::Rect viewport_bounds);

    [[nodiscard]] const std::vector<HostRegion>& regions() const noexcept { return regions_; }
    [[nodiscard]] const HostRegion* find_region(ui::NodeId id) const noexcept;
    [[nodiscard]] const HostRegion* hit_test(float x, float y) const noexcept;

    // Software-rasterize the current HostSceneCore (boxes, borders, clips, transforms,
    // and inline TextSpanRun rich text) into a CanvasRecorder for offscreen rendering.
    void rasterize(ui::CanvasRecorder& recorder, ui::Rect viewport_bounds);

private:
    void insert_node(ui::NodeId id, KovaMountPlacement placement);
    void remove_node(ui::NodeId id, std::vector<ui::NodeId>& retired);
    void apply_topology(const KovaMountOp& op, ui::MountBatch batch, std::vector<ui::NodeId>& retired);
    void rebuild_spatial_grid(ui::Rect viewport_bounds);

    ui::NodeId root_ = ui::kNoNode;
    uint64_t next_generation_ = 1;
    HostNodeTable nodes_;
    std::vector<HostRegion> regions_;
    std::vector<uint32_t> region_dense_index_; // id -> region index + 1 for id < kFastIdLimit
    std::vector<ui::NodeId> region_dense_touched_;
    std::unordered_map<ui::NodeId, size_t> region_sparse_index_;

    ui::Rect indexed_viewport_{};
    bool grid_ready_ = false;
    std::array<uint32_t, kGridCells + 1> grid_offsets_{};
    std::vector<uint32_t> grid_entries_;
    std::array<uint32_t, kGridCells> grid_cursors_{};
    bool geometry_dirty_ = true;
};

} // namespace kova::ui_host
