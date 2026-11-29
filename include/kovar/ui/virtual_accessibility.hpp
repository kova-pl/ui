#pragma once

#include "kovar/ui/mount_batch.hpp"

#include <functional>
#include <map>

namespace kovar::ui {

struct VirtualAccessNode {
    std::string stable_key;
    Role role = Role::None;
    std::string label;
    std::string value;
    AccessibilityMetadata metadata;
    Rect bounds_in_surface{};
};

// Called on the UI thread during inspection. Keys must be unique within the
// surface and stable across inspections. Providers read the committed view.
using VirtualAccessibilityProvider = std::function<std::vector<VirtualAccessNode>()>;

struct ProjectedAccessNode {
    VirtualAccessNode descriptor;
    Rect bounds; // Clipped viewport coordinates in logical units.
};

// Committed views retain frame geometry and share provider lifetime and demand
// with the layout. The host executes callbacks on the window's UI thread.
class VirtualAccessibilityScene {
public:
    VirtualAccessibilityScene();
    VirtualAccessibilityScene(const VirtualAccessibilityScene&) = delete;
    VirtualAccessibilityScene& operator=(const VirtualAccessibilityScene&) = delete;
    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] bool empty() const;
    [[nodiscard]] bool contains(NodeId surface) const;
    [[nodiscard]] std::vector<NodeId> surfaces() const;
    void set_active(bool active);
    // Runtimes can publish these transitions into a window-scoped Rx<bool>.
    void on_activity(std::function<void(bool)> handler);
    [[nodiscard]] std::vector<ProjectedAccessNode> project(NodeId surface) const;

private:
    friend class LayoutPipeline;
    struct Geometry {
        Composite transform{};
        Rect clip{};
        bool operator==(const Geometry&) const = default;
    };
    using GeometryMap = std::map<NodeId, Geometry>;
    struct State;

    VirtualAccessibilityScene(std::shared_ptr<State> state, GeometryMap geometry);
    [[nodiscard]] std::shared_ptr<VirtualAccessibilityScene> prepare_snapshot(bool geometry_may_change) const;
    [[nodiscard]] std::shared_ptr<VirtualAccessibilityScene> finish_snapshot(
        std::shared_ptr<VirtualAccessibilityScene> prepared) const;
    void close();
    void set_provider(NodeId surface, VirtualAccessibilityProvider provider);
    void remove_provider(NodeId surface);
    void update_geometry(NodeId surface, Composite transform, Rect clip);

    const std::shared_ptr<State> state_;
    std::optional<GeometryMap> geometry_; // Populated before the snapshot is published.
};

} // namespace kovar::ui
