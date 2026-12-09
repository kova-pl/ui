#include "kova/ui_host/host_scene_core.hpp"

#include <algorithm>
#include <cmath>
#include <ostream>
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
    PropertyUpdate update{op, {}, {}};
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case SetComposite:
        require(HostSceneCore::valid_composite(op.payload.composite), "invalid host composite");
        break;
    case SetPaint:
        require(HostSceneCore::valid_paint(op.payload.paint), "invalid host paint");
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

CanvasColor rgba_to_canvas(uint32_t rgba, float opacity) noexcept {
    return {
        float((rgba >> 24) & 0xff) / 255.0f,
        float((rgba >> 16) & 0xff) / 255.0f,
        float((rgba >> 8) & 0xff) / 255.0f,
        (float(rgba & 0xff) / 255.0f) * std::clamp(opacity, 0.0f, 1.0f),
    };
}

} // namespace

bool HostSceneCore::valid_viewport(Viewport viewport) noexcept {
    return finite(viewport.w, viewport.h) && viewport.w >= 0 && viewport.h >= 0;
}

bool HostSceneCore::valid_rect(Rect rect) noexcept {
    return finite(rect.x, rect.y, rect.w, rect.h, rect.x + rect.w, rect.y + rect.h) &&
           rect.w >= 0 && rect.h >= 0;
}

bool HostSceneCore::valid_composite(const Composite& c) noexcept {
    return finite(c.a, c.b, c.c, c.d, c.tx, c.ty, c.opacity, c.scroll_x, c.scroll_y);
}

bool HostSceneCore::valid_paint(const Paint& paint) noexcept {
    return finite(paint.radius) && paint.radius >= 0;
}

view_backend::DirtyTier HostSceneCore::dirty_tier_for(uint8_t opcode) {
    using enum MountOpcode;
    using view_backend::DirtyTier;
    switch (static_cast<MountOpcode>(opcode)) {
    case CreateNode:
    case RemoveNode:
    case MoveNode:
        return DirtyTier::DIRTY_TREE;
    case SetBounds:
    case SetText:
        return DirtyTier::DIRTY_LAYOUT;
    case SetPaint:
    case SetRepaintLayer:
    case SetName:
    case SetTextSpans:
        return DirtyTier::DIRTY_PAINT;
    case SetComposite:
        return DirtyTier::DIRTY_COMPOSITE;
    }
    throw std::invalid_argument("unknown MountBatch opcode");
}

void HostSceneCore::write_json_string(std::ostream& out, std::string_view value) {
    out << '"';
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
        if (byte < 32) {
            out << "\\u00" << hex[byte >> 4] << hex[byte & 15];
        } else {
            if (byte == '"' || byte == '\\') out << '\\';
            out << static_cast<char>(byte);
        }
    }
    out << '"';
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
    auto* ptr = nodes_.find_ptr(id);
    require(ptr != nullptr, "unknown host scene node");
    return *ptr;
}

const HostSceneNode& HostSceneCore::get(NodeId id) const {
    const auto* ptr = nodes_.find_ptr(id);
    require(ptr != nullptr, "unknown host scene node");
    return *ptr;
}

void HostSceneCore::clear() noexcept {
    root_ = kNoNode;
    next_generation_ = 1;
    nodes_.clear();
    regions_.clear();
    for (const NodeId id : region_dense_touched_) {
        if (id < region_dense_index_.size()) region_dense_index_[id] = 0;
    }
    region_dense_touched_.clear();
    region_sparse_index_.clear();
    indexed_viewport_ = {};
    grid_ready_ = false;
    grid_entries_.clear();
    geometry_dirty_ = true;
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
        auto* node = nodes_.find_ptr(current);
        if (!node) return;
        retired.push_back(current);
        const auto children = std::move(node->children);
        for (const auto child : children) self(self, child);
        nodes_.erase(current);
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

void HostSceneCore::rebuild_spatial_grid(Rect viewport_bounds) {
    indexed_viewport_ = viewport_bounds;
    grid_offsets_.fill(0);
    grid_ready_ = false;
    if (viewport_bounds.w <= 0 || viewport_bounds.h <= 0 || regions_.empty()) return;

    const float inv_w = float(kGridDim) / viewport_bounds.w;
    const float inv_h = float(kGridDim) / viewport_bounds.h;

    const auto cell_span = [&](Rect vis) -> std::pair<std::pair<int, int>, std::pair<int, int>> {
        const int gx0 = std::clamp(static_cast<int>((vis.x - viewport_bounds.x) * inv_w), 0, kGridDim - 1);
        const int gx1 = std::clamp(
            static_cast<int>(std::nextafter(vis.x + vis.w - viewport_bounds.x, -INFINITY) * inv_w),
            gx0, kGridDim - 1);
        const int gy0 = std::clamp(static_cast<int>((vis.y - viewport_bounds.y) * inv_h), 0, kGridDim - 1);
        const int gy1 = std::clamp(
            static_cast<int>(std::nextafter(vis.y + vis.h - viewport_bounds.y, -INFINITY) * inv_h),
            gy0, kGridDim - 1);
        return {{gx0, gx1}, {gy0, gy1}};
    };

    for (const auto& reg : regions_) {
        if (!reg.visible) continue;
        const Rect vis = intersect_rect(intersect_rect(reg.clip, reg.bounds), viewport_bounds);
        if (vis.w <= 0 || vis.h <= 0) continue;
        const auto [xs, ys] = cell_span(vis);
        for (int gy = ys.first; gy <= ys.second; ++gy) {
            for (int gx = xs.first; gx <= xs.second; ++gx) {
                ++grid_offsets_[static_cast<size_t>(gy * kGridDim + gx) + 1];
            }
        }
    }

    for (size_t c = 0; c < kGridCells; ++c) {
        grid_offsets_[c + 1] += grid_offsets_[c];
        grid_cursors_[c] = grid_offsets_[c];
    }

    grid_entries_.resize(grid_offsets_[kGridCells]);
    for (uint32_t idx = 0; idx < static_cast<uint32_t>(regions_.size()); ++idx) {
        const auto& reg = regions_[idx];
        if (!reg.visible) continue;
        const Rect vis = intersect_rect(intersect_rect(reg.clip, reg.bounds), viewport_bounds);
        if (vis.w <= 0 || vis.h <= 0) continue;
        const auto [xs, ys] = cell_span(vis);
        for (int gy = ys.first; gy <= ys.second; ++gy) {
            for (int gx = xs.first; gx <= xs.second; ++gx) {
                const size_t cell = static_cast<size_t>(gy * kGridDim + gx);
                grid_entries_[grid_cursors_[cell]++] = idx;
            }
        }
    }
    grid_ready_ = true;
}

void HostSceneCore::compute_regions(Rect viewport_bounds) {
    if (!geometry_dirty_ && viewport_bounds == indexed_viewport_) return;
    regions_.clear();
    for (const auto touched : region_dense_touched_) {
        if (touched < region_dense_index_.size()) region_dense_index_[touched] = 0;
    }
    region_dense_touched_.clear();
    region_sparse_index_.clear();

    const auto record_region = [&](NodeId id, size_t index) {
        if (id < HostNodeTable::kFastIdLimit) [[likely]] {
            if (id >= region_dense_index_.size()) region_dense_index_.resize(id + 1, 0);
            region_dense_index_[id] = static_cast<uint32_t>(index + 1);
            region_dense_touched_.push_back(id);
        } else {
            region_sparse_index_.emplace(id, index);
        }
    };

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
        record_region(id, regions_.size());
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
    rebuild_spatial_grid(viewport_bounds);
    geometry_dirty_ = false;
}

const HostRegion* HostSceneCore::find_region(NodeId id) const noexcept {
    if (id < HostNodeTable::kFastIdLimit) [[likely]] {
        if (id >= region_dense_index_.size()) return nullptr;
        const uint32_t slot = region_dense_index_[id];
        return slot ? &regions_[slot - 1] : nullptr;
    }
    const auto it = region_sparse_index_.find(id);
    if (it == region_sparse_index_.end()) return nullptr;
    return &regions_[it->second];
}

const HostRegion* HostSceneCore::hit_test(float x, float y) const noexcept {
    if (!std::isfinite(x) || !std::isfinite(y)) return nullptr;
    if (grid_ready_) {
        if (!rect_contains(indexed_viewport_, x, y)) return nullptr;
        const int gx = std::clamp(
            static_cast<int>((x - indexed_viewport_.x) * (float(kGridDim) / indexed_viewport_.w)),
            0, kGridDim - 1);
        const int gy = std::clamp(
            static_cast<int>((y - indexed_viewport_.y) * (float(kGridDim) / indexed_viewport_.h)),
            0, kGridDim - 1);
        const size_t cell = static_cast<size_t>(gy * kGridDim + gx);
        const uint32_t begin = grid_offsets_[cell];
        const uint32_t end = grid_offsets_[cell + 1];
        for (uint32_t k = end; k > begin; --k) {
            const auto& reg = regions_[grid_entries_[k - 1]];
            if (!rect_contains(reg.clip, x, y) || !rect_contains(reg.bounds, x, y)) continue;
            const auto point = local_point(reg.transform, x, y);
            if (point && rect_contains(reg.local_bounds, point->first, point->second)) return &reg;
        }
        return nullptr;
    }
    for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
        if (!it->visible || !rect_contains(it->clip, x, y) || !rect_contains(it->bounds, x, y))
            continue;
        const auto point = local_point(it->transform, x, y);
        if (point && rect_contains(it->local_bounds, point->first, point->second)) return &*it;
    }
    return nullptr;
}

void HostSceneCore::rasterize(CanvasRecorder& recorder, Rect viewport_bounds) {
    compute_regions(viewport_bounds);
    for (const auto& region : regions_) {
        if (!region.visible) continue;
        const auto* node_ptr = nodes_.find_ptr(region.node);
        if (!node_ptr) continue;
        const auto& node = *node_ptr;
        const float opacity = std::clamp(region.transform.opacity, 0.0f, 1.0f);
        if (opacity <= 0.0f) continue;

        recorder.save();
        recorder.begin_path();
        recorder.rect(region.clip.x, region.clip.y, region.clip.w, region.clip.h);
        recorder.clip();
        recorder.transform(region.transform.a, region.transform.b, region.transform.c,
                           region.transform.d, region.transform.tx, region.transform.ty);

        if ((node.paint.bg & 0xffu) != 0) {
            recorder.begin_path();
            if (node.paint.radius > 0) {
                recorder.rounded_rect(0, 0, region.local_bounds.w, region.local_bounds.h,
                                      node.paint.radius);
            } else {
                recorder.rect(0, 0, region.local_bounds.w, region.local_bounds.h);
            }
            recorder.set_fill_color(rgba_to_canvas(node.paint.bg, opacity));
            if ((node.paint.shadow & 0xffu) != 0) {
                recorder.set_shadow(rgba_to_canvas(node.paint.shadow, opacity), 0, 2, 6);
            }
            recorder.fill();
            if ((node.paint.shadow & 0xffu) != 0) {
                recorder.set_shadow({0, 0, 0, 0}, 0, 0, 0);
            }
        }

        if (node.border_width > 0 && (node.paint.border_color & 0xffu) != 0) {
            const float half = node.border_width * 0.5f;
            const float bw = std::max(0.0f, region.local_bounds.w - node.border_width);
            const float bh = std::max(0.0f, region.local_bounds.h - node.border_width);
            recorder.begin_path();
            if (node.paint.radius > 0) {
                recorder.rounded_rect(half, half, bw, bh, std::max(0.0f, node.paint.radius - half));
            } else {
                recorder.rect(half, half, bw, bh);
            }
            recorder.set_stroke_width(node.border_width);
            recorder.set_stroke_color(rgba_to_canvas(node.paint.border_color, opacity));
            recorder.stroke();
        }

        if (!node.text.empty()) {
            const bool mono = node.font_token == static_cast<uint32_t>(FontToken::Mono);
            const bool tabular = node.font_token == static_cast<uint32_t>(FontToken::TabularNums);
            const CanvasFont font{mono ? "monospace" : "sans-serif", node.font_size, tabular};
            const auto metrics = measure_text(node.text, font);
            const float baseline_y =
                std::max(metrics.ascent, (region.local_bounds.h + metrics.ascent - metrics.descent) * 0.5f);
            const uint32_t base_fg = node.paint.color ? node.paint.color : 0x172033ff;
            recorder.draw_text_spans(node.text, 0.0f, baseline_y, font, node.text_spans, base_fg,
                                     opacity);
        }

        recorder.restore();
    }
}

} // namespace kova::ui_host
