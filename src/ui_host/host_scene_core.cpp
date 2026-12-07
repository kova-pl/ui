#include "kova/ui_host/host_scene_core.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_set>

namespace kova::ui_host {
namespace {

using namespace ui;

void require(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}

template <class... Numbers>
bool finite(Numbers... values) noexcept {
    return (std::isfinite(values) && ...);
}

bool is_topology(uint8_t opcode) noexcept { return opcode <= KOVA_MOUNT_MOVE_NODE; }

struct PropertyUpdate {
    KovaMountOp op;
    std::string text;
    std::vector<ui::TextSpanRun> spans;
};

PropertyUpdate prepare_property(const KovaMountOp& op, MountBatch batch) {
    PropertyUpdate update{op, {}};
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case SetComposite: {
        const auto& c = op.payload.composite;
        require(finite(c.a, c.b, c.c, c.d, c.tx, c.ty, c.opacity, c.scroll_x, c.scroll_y),
                "invalid host composite");
        break;
    }
    case SetPaint:
        require(finite(op.payload.paint.radius) && op.payload.paint.radius >= 0,
                "invalid host paint");
        break;
    case SetBounds:
        require(HostSceneCore::valid_rect(op.payload.bounds.rect) &&
                    finite(op.payload.bounds.border_width) &&
                    op.payload.bounds.border_width >= 0,
                "invalid host node bounds");
        break;
    case SetText: {
        const auto& t = op.payload.text;
        require(finite(t.font_size) && t.font_size > 0, "invalid host font size");
        update.text = batch.string(t.text);
        break;
    }
    case SetRepaintLayer:
        require(op.payload.repaint_layer <= 1, "invalid host repaint layer flag");
        break;
    case SetName:
        update.text = batch.string(op.payload.name);
        break;
    case SetTextSpans:
        update.spans = batch.text_spans(op.payload.text_spans);
        break;
    default:
        throw std::invalid_argument("unknown host mount opcode");
    }
    return update;
}

void apply_property(HostSceneNode& node, PropertyUpdate&& update) noexcept {
    const auto& op = update.op;
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case SetComposite:
        node.composite = op.payload.composite;
        break;
    case SetPaint:
        node.paint = op.payload.paint;
        break;
    case SetBounds:
        node.bounds = op.payload.bounds.rect;
        node.border_width = op.payload.bounds.border_width;
        break;
    case SetText:
        node.text.swap(update.text);
        node.font_size = op.payload.text.font_size;
        node.font_token = op.payload.text.font_token;
        break;
    case SetRepaintLayer:
        node.repaint_layer = op.payload.repaint_layer != 0;
        break;
    case SetName:
        node.name.swap(update.text);
        break;
    case SetTextSpans:
        node.text_spans.swap(update.spans);
        break;
    default:
        break;
    }
}

} // namespace

bool HostSceneCore::valid_rect(Rect rect) noexcept {
    return finite(rect.x, rect.y, rect.w, rect.h, rect.x + rect.w, rect.y + rect.h) &&
           rect.w >= 0 && rect.h >= 0;
}

Rect HostSceneCore::intersect_rect(Rect a, Rect b) noexcept {
    const auto x = std::max(a.x, b.x);
    const auto y = std::max(a.y, b.y);
    return {x, y, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - x),
            std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - y)};
}

bool HostSceneCore::rect_contains(Rect rect, float x, float y) noexcept {
    return x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h;
}

Composite HostSceneCore::combine_composite(Composite p, Composite c) noexcept {
    return {p.a * c.a + p.c * c.b, p.b * c.a + p.d * c.b,
            p.a * c.c + p.c * c.d, p.b * c.c + p.d * c.d,
            p.a * c.tx + p.c * c.ty + p.tx, p.b * c.tx + p.d * c.ty + p.ty,
            p.opacity * c.opacity, 0, 0};
}

Rect HostSceneCore::transform_rect(Rect bounds, Composite world) noexcept {
    const auto project = [](float origin, float a, float b) {
        const auto low = std::min(0.0f, a) + std::min(0.0f, b);
        const auto high = std::max(0.0f, a) + std::max(0.0f, b);
        return std::pair{origin + low, high - low};
    };
    const auto [x, w] = project(world.tx, world.a * bounds.w, world.c * bounds.h);
    const auto [y, h] = project(world.ty, world.b * bounds.w, world.d * bounds.h);
    return {x, y, w, h};
}

std::optional<std::pair<float, float>> HostSceneCore::local_point(
    Composite world, float x, float y) noexcept {
    const double a = world.a, b = world.b, c = world.c, d = world.d;
    const double determinant = a * d - b * c;
    if (!determinant) return {};
    const double dx = double(x) - world.tx, dy = double(y) - world.ty;
    const auto lx = static_cast<float>((d * dx - c * dy) / determinant);
    const auto ly = static_cast<float>((a * dy - b * dx) / determinant);
    if (!finite(lx, ly)) return {};
    return std::pair{lx, ly};
}

bool HostSceneCore::clips_children(PrimitiveKind primitive) noexcept {
    return primitive == PrimitiveKind::Scroll || primitive == PrimitiveKind::VirtualList;
}

HostSceneNode& HostSceneCore::get(NodeId id) {
    const auto it = nodes_.find(id);
    require(it != nodes_.end(), "unknown host scene node");
    return it->second;
}

const HostSceneNode& HostSceneCore::get(NodeId id) const {
    const auto it = nodes_.find(id);
    require(it != nodes_.end(), "unknown host scene node");
    return it->second;
}

void HostSceneCore::insert_node(NodeId id, KovaMountPlacement placement) {
    if (!placement.parent) {
        require(!root_ && !placement.before, "invalid host root insertion");
        root_ = id;
        return;
    }
    auto& children = get(placement.parent).children;
    const auto before = std::ranges::find(children, placement.before);
    require(!placement.before || before != children.end(), "unknown host placement sibling");
    children.insert(before, id);
}

void HostSceneCore::remove_node(NodeId id, std::vector<NodeId>& retired) {
    const auto parent = get(id).parent;
    if (parent) std::erase(get(parent).children, id);
    else root_ = kNoNode;
    const auto remove_subtree = [&](const auto& self, NodeId current) -> void {
        const auto it = nodes_.find(current);
        retired.push_back(current);
        for (const auto child : it->second.children) self(self, child);
        nodes_.erase(it);
    };
    remove_subtree(remove_subtree, id);
}

void HostSceneCore::apply_topology(const KovaMountOp& op, MountBatch batch,
                                   std::vector<NodeId>& retired) {
    const auto id = op.node_id;
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case CreateNode: {
        const auto& create = op.payload.create;
        require(id && !nodes_.contains(id), "duplicate or zero host node ID");
        require(create.primitive <= static_cast<uint8_t>(PrimitiveKind::Overlay) &&
                    valid_role(static_cast<Role>(create.role)),
                "invalid host node kind");
        (void)batch.string(create.name);
        const auto parent = create.placement.parent;
        const auto depth = parent ? get(parent).depth + 1 : 1;
        require(depth <= view_backend::kMaxViewDepth, "host tree exceeds maximum depth");
        insert_node(id, create.placement);
        nodes_.emplace(id, HostSceneNode{
                               .parent = parent,
                               .depth = depth,
                               .generation = next_generation_++,
                               .primitive = static_cast<PrimitiveKind>(create.primitive),
                               .role = static_cast<Role>(create.role),
                               .name = std::string(batch.string(create.name)),
                           });
        break;
    }
    case RemoveNode:
        remove_node(id, retired);
        break;
    case MoveNode: {
        const auto& placement = op.payload.move;
        require(placement.parent && placement.parent == get(id).parent && id != placement.before,
                "invalid host move");
        std::erase(get(placement.parent).children, id);
        insert_node(id, placement);
        break;
    }
    default:
        throw std::invalid_argument("not a host topology operation");
    }
}

HostApplyResult HostSceneCore::apply(MountBatch batch) {
    HostApplyResult result{};
    if (!batch.size()) return result;

    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto opcode = batch.op(i).opcode;
        result.structural |= is_topology(opcode);
        result.geometry_changed |=
            opcode == KOVA_MOUNT_SET_COMPOSITE || opcode == KOVA_MOUNT_SET_BOUNDS;
    }

    if (result.structural) {
        struct StagedNode {
            NodeId parent = kNoNode;
            uint32_t depth = 1;
            std::vector<NodeId> children;
        };
        NodeId staged_root = root_;
        std::unordered_map<NodeId, StagedNode> overlay;
        std::unordered_set<NodeId> removed_ids;
        overlay.reserve(batch.size());

        const auto exists = [&](NodeId id) -> bool {
            if (!id || removed_ids.contains(id)) return false;
            return overlay.contains(id) || nodes_.contains(id);
        };
        const auto get_staged = [&](NodeId id) -> StagedNode& {
            require(exists(id), "unknown host scene node");
            auto it = overlay.find(id);
            if (it != overlay.end()) return it->second;
            const auto& base = nodes_.at(id);
            return overlay.emplace(id, StagedNode{base.parent, base.depth, base.children})
                .first->second;
        };
        const auto stage_insert = [&](NodeId id, KovaMountPlacement placement) {
            if (!placement.parent) {
                require(!staged_root && !placement.before, "invalid host root insertion");
                staged_root = id;
                return;
            }
            auto& children = get_staged(placement.parent).children;
            const auto before = std::ranges::find(children, placement.before);
            require(!placement.before || before != children.end(),
                    "unknown host placement sibling");
            children.insert(before, id);
        };
        const auto stage_remove = [&](NodeId id) {
            const auto parent = get_staged(id).parent;
            if (parent) std::erase(get_staged(parent).children, id);
            else staged_root = kNoNode;
            const auto mark_subtree = [&](const auto& self, NodeId cur) -> void {
                std::vector<NodeId> kids;
                if (auto it = overlay.find(cur); it != overlay.end()) {
                    kids = std::move(it->second.children);
                    overlay.erase(it);
                } else {
                    kids = nodes_.at(cur).children;
                }
                removed_ids.insert(cur);
                for (NodeId c : kids) self(self, c);
            };
            mark_subtree(mark_subtree, id);
        };

        std::vector<PropertyUpdate> staged_props;
        staged_props.reserve(batch.size());
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            if (is_topology(op.opcode)) {
                const auto id = op.node_id;
                using enum MountOpcode;
                switch (static_cast<MountOpcode>(op.opcode)) {
                case CreateNode: {
                    const auto& create = op.payload.create;
                    require(id && !exists(id), "duplicate or zero host node ID");
                    require(create.primitive <= static_cast<uint8_t>(PrimitiveKind::Overlay) &&
                                valid_role(static_cast<Role>(create.role)),
                            "invalid host node kind");
                    (void)batch.string(create.name);
                    const auto parent = create.placement.parent;
                    const auto depth = parent ? get_staged(parent).depth + 1 : 1;
                    require(depth <= view_backend::kMaxViewDepth,
                            "host tree exceeds maximum depth");
                    stage_insert(id, create.placement);
                    removed_ids.erase(id);
                    overlay.emplace(id, StagedNode{parent, depth, {}});
                    break;
                }
                case RemoveNode:
                    stage_remove(id);
                    break;
                case MoveNode: {
                    const auto& placement = op.payload.move;
                    require(placement.parent && placement.parent == get_staged(id).parent &&
                                id != placement.before,
                            "invalid host move");
                    std::erase(get_staged(placement.parent).children, id);
                    stage_insert(id, placement);
                    break;
                }
                default:
                    throw std::invalid_argument("not a host topology operation");
                }
            } else {
                require(exists(op.node_id), "unknown host scene node");
                staged_props.push_back(prepare_property(op, batch));
            }
        }

        size_t prop_cursor = 0;
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            if (is_topology(op.opcode)) {
                apply_topology(op, batch, result.retired);
            } else {
                apply_property(get(op.node_id), std::move(staged_props[prop_cursor++]));
            }
        }
        geometry_dirty_ = true;
        result.geometry_changed = true;
    } else {
        std::vector<std::pair<HostSceneNode*, PropertyUpdate>> prepared;
        prepared.reserve(batch.size());
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            auto& node = get(op.node_id);
            prepared.emplace_back(&node, prepare_property(op, batch));
        }
        for (auto& [node, update] : prepared) apply_property(*node, std::move(update));
        geometry_dirty_ |= result.geometry_changed;
    }

    return result;
}

void HostSceneCore::compute_regions(Rect viewport_bounds) {
    if (!geometry_dirty_) return;
    regions_.clear();
    region_index_.clear();
    const auto visit = [&](const auto& self, NodeId id, Composite origin, Rect clip) -> void {
        const auto& node = nodes_.at(id);
        auto local = node.composite;
        local.tx += node.bounds.x;
        local.ty += node.bounds.y;
        local.opacity = std::clamp(local.opacity, 0.0f, 1.0f);
        const auto world = combine_composite(origin, local);
        const Rect area{0, 0, node.bounds.w, node.bounds.h};
        const auto rect = transform_rect(area, world);
        if (!valid_rect(rect) || world.opacity <= 0 || clip.w <= 0 || clip.h <= 0) return;
        const auto visible = intersect_rect(clip, rect);
        region_index_.emplace(id, regions_.size());
        regions_.push_back(HostRegion{id, rect, clip, area, world, visible.w > 0 && visible.h > 0});

        const auto child_clip = clips_children(node.primitive) ? visible : clip;
        const auto scrolled =
            combine_composite(world, {1, 0, 0, 1, -local.scroll_x, -local.scroll_y, 1, 0, 0});
        for (auto child : node.children) {
            if (nodes_.at(child).primitive != PrimitiveKind::Overlay)
                self(self, child, scrolled, child_clip);
        }
        for (auto child : node.children) {
            if (nodes_.at(child).primitive == PrimitiveKind::Overlay)
                self(self, child, scrolled, child_clip);
        }
    };
    if (root_) {
        visit(visit, root_, {1, 0, 0, 1, viewport_bounds.x, viewport_bounds.y, 1, 0, 0},
              viewport_bounds);
    }
    geometry_dirty_ = false;
}

const HostRegion* HostSceneCore::find_region(NodeId id) const noexcept {
    const auto it = region_index_.find(id);
    if (it == region_index_.end()) return nullptr;
    return &regions_[it->second];
}

const HostRegion* HostSceneCore::hit_test(float x, float y) const noexcept {
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
        if (!it->visible || !rect_contains(it->clip, x, y) || !rect_contains(it->bounds, x, y))
            continue;
        const auto point = local_point(it->transform, x, y);
        if (point && rect_contains(it->local_bounds, point->first, point->second)) return &*it;
    }
    return nullptr;
}

} // namespace kova::ui_host
