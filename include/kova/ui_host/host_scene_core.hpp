#pragma once

#include "kova/ui/layout_pipeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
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
// Provides O(delta) two-phase atomic MountBatch validation and commit,
// world transform/clip region calculation (with Overlay z-ordering),
// and inverse-transform spatial hit testing.
class HostSceneCore {
public:
    [[nodiscard]] static bool valid_rect(ui::Rect rect) noexcept;
    [[nodiscard]] static ui::Rect intersect_rect(ui::Rect a, ui::Rect b) noexcept;
    [[nodiscard]] static bool rect_contains(ui::Rect rect, float x, float y) noexcept;
    [[nodiscard]] static ui::Composite combine_composite(ui::Composite parent, ui::Composite child) noexcept;
    [[nodiscard]] static ui::Rect transform_rect(ui::Rect bounds, ui::Composite world) noexcept;
    [[nodiscard]] static std::optional<std::pair<float, float>> local_point(
        ui::Composite world, float x, float y) noexcept;
    [[nodiscard]] static bool clips_children(ui::PrimitiveKind primitive) noexcept;

    [[nodiscard]] ui::NodeId root() const noexcept { return root_; }
    [[nodiscard]] const std::unordered_map<ui::NodeId, HostSceneNode>& nodes() const noexcept {
        return nodes_;
    }
    [[nodiscard]] std::unordered_map<ui::NodeId, HostSceneNode>& nodes() noexcept {
        return nodes_;
    }
    [[nodiscard]] bool contains(ui::NodeId id) const noexcept { return nodes_.contains(id); }
    [[nodiscard]] HostSceneNode& get(ui::NodeId id);
    [[nodiscard]] const HostSceneNode& get(ui::NodeId id) const;

    // Atomically validate and apply a MountBatch using an O(delta) sparse overlay.
    // Throws std::invalid_argument on malformed operations without mutating state.
    HostApplyResult apply(ui::MountBatch batch);

    void mark_geometry_dirty() noexcept { geometry_dirty_ = true; }
    [[nodiscard]] bool geometry_dirty() const noexcept { return geometry_dirty_; }

    // Recompute flattened paint/hit regions when geometry_dirty_ is set.
    void compute_regions(ui::Rect viewport_bounds);

    [[nodiscard]] const std::vector<HostRegion>& regions() const noexcept { return regions_; }
    [[nodiscard]] const HostRegion* find_region(ui::NodeId id) const noexcept;
    [[nodiscard]] const HostRegion* hit_test(float x, float y) const noexcept;

private:
    void insert_node(ui::NodeId id, KovaMountPlacement placement);
    void remove_node(ui::NodeId id, std::vector<ui::NodeId>& retired);
    void apply_topology(const KovaMountOp& op, ui::MountBatch batch, std::vector<ui::NodeId>& retired);

    ui::NodeId root_ = ui::kNoNode;
    uint64_t next_generation_ = 1;
    std::unordered_map<ui::NodeId, HostSceneNode> nodes_;
    std::vector<HostRegion> regions_;
    std::unordered_map<ui::NodeId, size_t> region_index_;
    bool geometry_dirty_ = true;
};

} // namespace kova::ui_host
