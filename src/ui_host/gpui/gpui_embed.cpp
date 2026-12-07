#include "kova/ui_host/gpui_embed.hpp"

#include "kova/ui/layout_pipeline.hpp"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace kova::ui_host {
namespace {

using namespace ui;

void require(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}

template <class... Numbers>
bool finite(Numbers... values) { return (std::isfinite(values) && ...); }

bool valid(Bounds rect) {
    return finite(rect.x, rect.y, rect.w, rect.h, rect.x + rect.w, rect.y + rect.h) &&
           rect.w >= 0 && rect.h >= 0;
}

Bounds intersect(Bounds a, Bounds b) {
    const auto x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    return {x, y, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - x),
                  std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - y)};
}

bool contains(Bounds r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

constexpr Composite identity{1, 0, 0, 1, 0, 0, 1, 0, 0};

Composite combine(Composite p, Composite c) {
    return {p.a * c.a + p.c * c.b, p.b * c.a + p.d * c.b,
            p.a * c.c + p.c * c.d, p.b * c.c + p.d * c.d,
            p.a * c.tx + p.c * c.ty + p.tx, p.b * c.tx + p.d * c.ty + p.ty,
            p.opacity * c.opacity, 0, 0};
}

Bounds transformed(Bounds bounds, Composite world) {
    const auto project = [](float origin, float a, float b) {
        const auto low = std::min(0.0f, a) + std::min(0.0f, b);
        const auto high = std::max(0.0f, a) + std::max(0.0f, b);
        return std::pair{origin + low, high - low};
    };
    const auto [x, w] = project(world.tx, world.a * bounds.w, world.c * bounds.h);
    const auto [y, h] = project(world.ty, world.b * bounds.w, world.d * bounds.h);
    return {x, y, w, h};
}

std::optional<std::pair<float, float>> local_point(Composite world, float x, float y) {
    const double a = world.a, b = world.b, c = world.c, d = world.d;
    const double determinant = a * d - b * c;
    if (!determinant) return {};
    const double dx = double(x) - world.tx, dy = double(y) - world.ty;
    const auto lx = static_cast<float>((d * dx - c * dy) / determinant);
    const auto ly = static_cast<float>((a * dy - b * dx) / determinant);
    if (!finite(lx, ly)) return {};
    return std::pair{lx, ly};
}

bool clips_children(PrimitiveKind primitive) {
    return primitive == PrimitiveKind::Scroll || primitive == PrimitiveKind::VirtualList;
}

struct Node {
    NodeId parent = kNoNode;
    std::vector<NodeId> children;
    uint32_t depth = 0;
    uint64_t generation = 0;
    PrimitiveKind primitive = PrimitiveKind::View;
    Role role = Role::None;
    Bounds bounds{};
    Composite composite = identity;
    Paint paint{};
    float border_width = 0;
    std::string name;
    std::string text;
    float font_size = 14;
    uint32_t font_token = 0;
    std::vector<CanvasOp> canvas;
    std::shared_ptr<const GpuView> texture;

    bool focusable() const {
        return primitive == PrimitiveKind::Input || role == Role::TextBox ||
               role == Role::Button || role == Role::Option || role == Role::Link || role == Role::ListItem;
    }
};

struct Scene {
    NodeId root = kNoNode;
    uint64_t next_generation = 1;
    std::unordered_map<NodeId, Node> nodes;

    Node& get(NodeId id) {
        const auto it = nodes.find(id);
        require(it != nodes.end(), "unknown GPUI node");
        return it->second;
    }

    void insert(NodeId id, KovaMountPlacement placement) {
        if (!placement.parent) {
            require(!root && !placement.before, "invalid GPUI root insertion");
            root = id;
            return;
        }
        auto& children = get(placement.parent).children;
        const auto before = std::ranges::find(children, placement.before);
        require(!placement.before || before != children.end(), "unknown GPUI placement sibling");
        children.insert(before, id);
    }

    void remove(NodeId id, std::vector<NodeId>& retired) {
        const auto parent = get(id).parent;
        if (parent) std::erase(get(parent).children, id);
        else root = kNoNode;
        const auto remove_subtree = [&](const auto& self, NodeId current) -> void {
            const auto it = nodes.find(current);
            retired.push_back(current);
            for (const auto child : it->second.children) self(self, child);
            nodes.erase(it);
        };
        remove_subtree(remove_subtree, id);
    }

    void topology(const KovaMountOp& op, MountBatch batch, std::vector<NodeId>& retired) {
        const auto id = op.node_id;
        using enum MountOpcode;
        switch (static_cast<MountOpcode>(op.opcode)) {
        case CreateNode: {
            const auto& create = op.payload.create;
            require(id && !nodes.contains(id), "duplicate or zero GPUI node ID");
            require(create.primitive <= static_cast<uint8_t>(PrimitiveKind::Overlay) &&
                    valid_role(static_cast<Role>(create.role)), "invalid GPUI node kind");
            (void)batch.string(create.name);
            const auto parent = create.placement.parent;
            const auto depth = parent ? get(parent).depth + 1 : 1;
            require(depth <= view_backend::kMaxViewDepth, "GPUI tree exceeds maximum depth");
            insert(id, create.placement);
            nodes.emplace(id, Node{.parent = parent, .depth = depth, .generation = next_generation++,
                                   .primitive = static_cast<PrimitiveKind>(create.primitive),
                                   .role = static_cast<Role>(create.role),
                                   .name = std::string(batch.string(create.name))});
            break;
        }
        case RemoveNode:
            remove(id, retired);
            break;
        case MoveNode: {
            const auto& placement = op.payload.move;
            require(placement.parent && placement.parent == get(id).parent && id != placement.before,
                    "invalid GPUI move");
            std::erase(get(placement.parent).children, id);
            insert(id, placement);
            break;
        }
        default:
            throw std::invalid_argument("not a GPUI topology operation");
        }
    }
};

bool is_topology(uint8_t opcode) { return opcode <= KOVA_MOUNT_MOVE_NODE; }

struct PropertyUpdate {
    KovaMountOp op;
    std::string text;
};

PropertyUpdate prepare(const KovaMountOp& op, MountBatch batch) {
    PropertyUpdate update{op, {}};
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case SetComposite: {
        const auto& c = op.payload.composite;
        require(finite(c.a, c.b, c.c, c.d, c.tx, c.ty, c.opacity, c.scroll_x, c.scroll_y),
                "invalid GPUI composite");
        break;
    }
    case SetPaint:
        require(finite(op.payload.paint.radius) && op.payload.paint.radius >= 0, "invalid GPUI paint");
        break;
    case SetBounds:
        require(valid(op.payload.bounds.rect) && finite(op.payload.bounds.border_width) &&
                op.payload.bounds.border_width >= 0, "invalid GPUI node bounds");
        break;
    case SetText: {
        const auto& t = op.payload.text;
        require(finite(t.font_size) && t.font_size > 0, "invalid GPUI font size");
        update.text = batch.string(t.text);
        break;
    }
    case SetRepaintLayer:
        require(op.payload.repaint_layer <= 1, "invalid GPUI repaint layer flag");
        break;
    case SetName:
        update.text = batch.string(op.payload.name);
        break;
    default:
        throw std::invalid_argument("unknown GPUI mount opcode");
    }
    return update;
}

void apply_update(Node& node, PropertyUpdate&& update) noexcept {
    const auto& op = update.op;
    using enum MountOpcode;
    switch (static_cast<MountOpcode>(op.opcode)) {
    case SetComposite: node.composite = op.payload.composite; break;
    case SetPaint: node.paint = op.payload.paint; break;
    case SetBounds:
        node.bounds = op.payload.bounds.rect;
        node.border_width = op.payload.bounds.border_width;
        break;
    case SetText:
        node.text.swap(update.text);
        node.font_size = op.payload.text.font_size;
        node.font_token = op.payload.text.font_token;
        break;
    case SetName:
        node.name.swap(update.text);
        break;
    default:
        break;
    }
}

class ScopedFlag {
public:
    explicit ScopedFlag(bool& flag) : flag_(flag) { flag_ = true; }
    ~ScopedFlag() { flag_ = false; }
private:
    bool& flag_;
};

} // namespace

struct GpuiEmbedSurface::Impl {
    Scene scene;
    Bounds bounds{};
    KovaGpuiInput input{};
    NodeId focused = kNoNode;
    struct Capture {
        NodeId node;
        uint64_t generation;
        Composite transform;
        float x, y;
        float local_x, local_y;
    };
    std::unordered_map<uint32_t, Capture> captures;
    std::unordered_set<uint32_t> retired_pointers;
    struct Region {
        KovaGpuiPaintContext paint;
        bool visible;
    };
    std::vector<Region> regions;
    std::unordered_map<NodeId, size_t> region_index;
    bool geometry_dirty = true, painting = false;
    std::unordered_map<NodeId, AgentHandle> mounts;
    std::mutex approval_mutex;
    std::optional<std::string> approval;
    std::unique_ptr<GpuiAgentBridge> agent;

    void check_mutation() const { require(!painting, "GPUI painter cannot mutate the active frame"); }

    void retire(NodeId id) {
        if (focused == id) focused = kNoNode;
        std::vector<std::pair<uint32_t, Capture>> cancelled;
        for (auto it = captures.begin(); it != captures.end();) {
            if (it->second.node == id) {
                cancelled.push_back(*it);
                it = captures.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& [pointer_id, capture] : cancelled) {
            retired_pointers.insert(pointer_id);
            if (!input.pointer) continue;
            KovaGpuiPointerEvent event{.kind = KOVA_GPUI_POINTER_CANCEL, .pointer_id = pointer_id,
                                      .x = capture.x, .y = capture.y};
            input.pointer(input.context, id, &event, capture.local_x, capture.local_y);
        }
        if (const auto mount = mounts.find(id); mount != mounts.end()) {
            agent->unmount(mount->second);
            mounts.erase(mount);
        }
        std::erase_if(mounts, [&](const auto& mount) { return !agent->is_live(mount.second); });
    }

    void compute_regions() {
        if (!geometry_dirty) return;
        regions.clear();
        region_index.clear();
        const auto visit = [&](const auto& self, NodeId id, Composite origin, Bounds clip) -> void {
            const auto& node = scene.nodes.at(id);
            auto local = node.composite;
            local.tx += node.bounds.x;
            local.ty += node.bounds.y;
            local.opacity = std::clamp(local.opacity, 0.0f, 1.0f);
            const auto world = combine(origin, local);
            const Bounds area{0, 0, node.bounds.w, node.bounds.h};
            const auto rect = transformed(area, world);
            if (!valid(rect) || world.opacity <= 0 || clip.w <= 0 || clip.h <= 0) return;
            const auto visible = intersect(clip, rect);
            region_index.emplace(id, regions.size());
            regions.push_back({{id, rect, clip, area, world}, visible.w > 0 && visible.h > 0});

            const auto child_clip = clips_children(node.primitive) ? visible : clip;
            const auto scrolled = combine(world, {1, 0, 0, 1, -local.scroll_x, -local.scroll_y, 1, 0, 0});
            for (auto child : node.children)
                if (scene.nodes.at(child).primitive != PrimitiveKind::Overlay)
                    self(self, child, scrolled, child_clip);
            for (auto child : node.children)
                if (scene.nodes.at(child).primitive == PrimitiveKind::Overlay)
                    self(self, child, scrolled, child_clip);
        };
        if (scene.root) visit(visit, scene.root, {1, 0, 0, 1, bounds.x, bounds.y, 1, 0, 0}, bounds);
        geometry_dirty = false;
    }

    const Region* hit(float x, float y) const {
        for (auto it = regions.rbegin(); it != regions.rend(); ++it) {
            const auto& ctx = it->paint;
            if (!it->visible || !contains(ctx.clip, x, y) || !contains(ctx.bounds, x, y)) continue;
            const auto point = local_point(ctx.transform, x, y);
            if (point && contains(ctx.local_bounds, point->first, point->second)) return &*it;
        }
        return nullptr;
    }
};

GpuiEmbedSurface::GpuiEmbedSurface() : impl_(std::make_unique<Impl>()) {}
GpuiEmbedSurface::~GpuiEmbedSurface() = default;

void GpuiEmbedSurface::set_bounds(Bounds bounds) {
    impl_->check_mutation();
    require(valid(bounds), "invalid GPUI element bounds");
    if (impl_->bounds == bounds) return;
    impl_->bounds = bounds;
    impl_->geometry_dirty = true;
}

Bounds GpuiEmbedSurface::bounds() const noexcept { return impl_->bounds; }

void GpuiEmbedSurface::apply(MountBatch batch) {
    auto& s = *impl_;
    s.check_mutation();
    if (!batch.size()) return;
    bool structural = false, geometry = false;
    for (uint32_t i = 0; i < batch.size(); ++i) {
        const auto opcode = batch.op(i).opcode;
        structural |= is_topology(opcode);
        geometry |= opcode == KOVA_MOUNT_SET_COMPOSITE || opcode == KOVA_MOUNT_SET_BOUNDS;
    }
    if (structural) {
        // O(delta) two-phase validation overlay: validates every structural and property
        // operation against a sparse delta map before mutating s.scene in place, avoiding
        // cloning the entire Scene map on incremental tree edits.
        struct StagedNode {
            NodeId parent = kNoNode;
            uint32_t depth = 1;
            std::vector<NodeId> children;
        };
        NodeId staged_root = s.scene.root;
        std::unordered_map<NodeId, StagedNode> overlay;
        std::unordered_set<NodeId> removed_ids;
        overlay.reserve(batch.size());

        const auto exists = [&](NodeId id) -> bool {
            if (!id || removed_ids.contains(id)) return false;
            return overlay.contains(id) || s.scene.nodes.contains(id);
        };
        const auto get_staged = [&](NodeId id) -> StagedNode& {
            require(exists(id), "unknown GPUI node");
            auto it = overlay.find(id);
            if (it != overlay.end()) return it->second;
            const auto& base = s.scene.nodes.at(id);
            return overlay.emplace(id, StagedNode{base.parent, base.depth, base.children}).first->second;
        };
        const auto stage_insert = [&](NodeId id, KovaMountPlacement placement) {
            if (!placement.parent) {
                require(!staged_root && !placement.before, "invalid GPUI root insertion");
                staged_root = id;
                return;
            }
            auto& children = get_staged(placement.parent).children;
            const auto before = std::ranges::find(children, placement.before);
            require(!placement.before || before != children.end(), "unknown GPUI placement sibling");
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
                    kids = s.scene.nodes.at(cur).children;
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
                    require(id && !exists(id), "duplicate or zero GPUI node ID");
                    require(create.primitive <= static_cast<uint8_t>(PrimitiveKind::Overlay) &&
                            valid_role(static_cast<Role>(create.role)), "invalid GPUI node kind");
                    (void)batch.string(create.name);
                    const auto parent = create.placement.parent;
                    const auto depth = parent ? get_staged(parent).depth + 1 : 1;
                    require(depth <= view_backend::kMaxViewDepth, "GPUI tree exceeds maximum depth");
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
                            id != placement.before, "invalid GPUI move");
                    std::erase(get_staged(placement.parent).children, id);
                    stage_insert(id, placement);
                    break;
                }
                default:
                    throw std::invalid_argument("not a GPUI topology operation");
                }
            } else {
                require(exists(op.node_id), "unknown GPUI node");
                staged_props.push_back(prepare(op, batch));
            }
        }

        // Phase 2: All operations validated; apply in place to s.scene.
        std::vector<NodeId> retired;
        size_t prop_cursor = 0;
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            if (is_topology(op.opcode)) {
                s.scene.topology(op, batch, retired);
            } else {
                apply_update(s.scene.get(op.node_id), std::move(staged_props[prop_cursor++]));
            }
        }
        s.geometry_dirty = true;
        for (auto id : retired) s.retire(id);
    } else {
        // Property-only batches prepare the touched properties in order.
        // No unrelated node or cached geometry is copied for a paint update.
        std::vector<std::pair<Node*, PropertyUpdate>> prepared;
        prepared.reserve(batch.size());
        for (uint32_t i = 0; i < batch.size(); ++i) {
            const auto op = batch.op(i);
            auto& node = s.scene.get(op.node_id);
            prepared.emplace_back(&node, prepare(op, batch));
        }
        for (auto& [node, update] : prepared) apply_update(*node, std::move(update));
        s.geometry_dirty |= geometry;
    }
}

void GpuiEmbedSurface::set_canvas(NodeId id, std::span<const CanvasOp> ops) {
    impl_->check_mutation();
    auto& node = impl_->scene.get(id);
    require(node.primitive == PrimitiveKind::Canvas, "GPUI canvas operations require a Canvas node");
    for (const auto& op : ops) {
        require(op.kind <= KOVA_GPUI_CANVAS_FILL_ELLIPSE && finite(op.stroke_width) && op.stroke_width >= 0 &&
                (op.kind == KOVA_GPUI_CANVAS_LINE ?
                    finite(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.rect.x + op.rect.w, op.rect.y + op.rect.h)
                    : valid(op.rect)), "invalid GPUI canvas operation");
    }
    std::vector<CanvasOp> next;
    if (!ops.empty()) next.assign(ops.begin(), ops.end());
    node.canvas.swap(next);
}

void GpuiEmbedSurface::set_texture(NodeId id, GpuView texture) {
    auto& s = *impl_;
    s.check_mutation();
    auto& node = s.scene.get(id);
    if (!texture.handle) {
        node.texture.reset();
        return;
    }
    require(texture.kind <= KOVA_GPUI_TEXTURE_WGPU && texture.width && texture.height &&
            bool(texture.retain) == bool(texture.release), "invalid GPUI texture");
    const auto generation = node.generation;
    struct RetainedTexture {
        GpuView value;
        explicit RetainedTexture(GpuView texture) : value(texture) {
            if (value.retain) value.retain(value.owner);
        }
        ~RetainedTexture() {
            if (value.release) value.release(value.owner);
        }
    };
    const auto owner = std::make_shared<RetainedTexture>(texture);
    const auto current = s.scene.nodes.find(id);
    if (current == s.scene.nodes.end() || current->second.generation != generation) return;
    current->second.texture = std::shared_ptr<const GpuView>(owner, &owner->value);
}

void GpuiEmbedSurface::paint(const KovaGpuiPainter& painter) {
    auto& s = *impl_;
    s.check_mutation();
    const ScopedFlag during_paint(s.painting);
    s.compute_regions();
    for (const auto& region : s.regions) {
        if (!region.visible) continue;
        const auto& context = region.paint;
        const auto& node = s.scene.nodes.at(context.node);
        if (painter.box && (node.paint.bg || node.border_width || node.paint.shadow || node.paint.backdrop))
            painter.box(painter.context, &context, &node.paint, node.border_width);
        if (painter.canvas && !node.canvas.empty())
            painter.canvas(painter.context, &context, node.canvas.data(), node.canvas.size());
        if (painter.texture && node.texture) painter.texture(painter.context, &context, node.texture.get());
        if (painter.text && !node.text.empty()) {
            const KovaGpuiText text{node.text.data(), node.text.size(), node.font_token, node.font_size, node.paint.color};
            painter.text(painter.context, &context, &text);
        }
    }
    if (painter.approval) {
        std::optional<std::string> message;
        {
            std::lock_guard lock(s.approval_mutex);
            message = s.approval;
        }
        if (message) painter.approval(painter.context, s.bounds, message->data(), message->size());
    }
}

void GpuiEmbedSurface::set_input(KovaGpuiInput input) {
    impl_->check_mutation();
    impl_->input = input;
    impl_->captures.clear();
    impl_->retired_pointers.clear();
}

NodeId GpuiEmbedSurface::hit_test(float x, float y) {
    if (!finite(x, y)) return kNoNode;
    impl_->compute_regions();
    const auto* hit = impl_->hit(x, y);
    return hit ? hit->paint.node : kNoNode;
}

bool GpuiEmbedSurface::focus(NodeId node) {
    auto& s = *impl_;
    s.check_mutation();
    if (node && !s.scene.nodes.contains(node)) return false;
    s.focused = node;
    if (!node) s.captures.clear();
    return true;
}

NodeId GpuiEmbedSurface::focused_node() const noexcept { return impl_->focused; }

bool GpuiEmbedSurface::pointer(const KovaGpuiPointerEvent& event) {
    auto& s = *impl_;
    s.check_mutation();
    require(event.kind <= KOVA_GPUI_POINTER_CANCEL && finite(event.x, event.y, event.dx, event.dy),
            "invalid GPUI pointer event");
    const auto input = s.input;
    if (!input.pointer) return false;
    s.compute_regions();
    if ((event.kind == KOVA_GPUI_POINTER_UP || event.kind == KOVA_GPUI_POINTER_CANCEL) &&
        s.retired_pointers.erase(event.pointer_id)) return true;
    if (event.kind == KOVA_GPUI_POINTER_DOWN) s.retired_pointers.erase(event.pointer_id);
    const auto captured = s.captures.find(event.pointer_id);
    std::optional<Impl::Capture> capture;
    if (captured != s.captures.end()) capture = captured->second;
    const bool capture_event = event.kind == KOVA_GPUI_POINTER_MOVE || event.kind == KOVA_GPUI_POINTER_UP ||
                               event.kind == KOVA_GPUI_POINTER_CANCEL;
    const Impl::Region* region = nullptr;
    std::optional<Composite> lost_capture;
    if (capture_event && capture) {
        const auto it = s.region_index.find(capture->node);
        if (it != s.region_index.end()) region = &s.regions[it->second];
        else lost_capture = capture->transform;
        if (event.kind != KOVA_GPUI_POINTER_MOVE || lost_capture) s.captures.erase(event.pointer_id);
    } else if (event.kind != KOVA_GPUI_POINTER_CANCEL) {
        region = s.hit(event.x, event.y);
    }
    if (!region && !lost_capture) return false;
    const auto id = region ? region->paint.node : capture->node;
    const auto transform = region ? region->paint.transform : *lost_capture;
    const auto local = local_point(transform, event.x, event.y);
    if (!local) return false;
    const auto old_focus = s.focused;
    const auto generation = s.scene.nodes.at(id).generation;
    auto delivered = event;
    if (!region) delivered.kind = KOVA_GPUI_POINTER_CANCEL;
    const bool handled = input.pointer(input.context, id, &delivered, local->first, local->second) != 0;
    const auto current = s.scene.nodes.find(id);
    if (handled && event.kind == KOVA_GPUI_POINTER_DOWN &&
        current != s.scene.nodes.end() && current->second.generation == generation) {
        s.captures[event.pointer_id] = {id, generation, transform, event.x, event.y, local->first, local->second};
        if (s.focused == old_focus) {
            for (auto node = id; node != kNoNode; node = s.scene.nodes.at(node).parent) {
                if (!s.scene.nodes.at(node).focusable()) continue;
                s.focused = node;
                break;
            }
        }
    } else if (handled && event.kind == KOVA_GPUI_POINTER_MOVE && region) {
        const auto active = s.captures.find(event.pointer_id);
        if (active != s.captures.end() && current != s.scene.nodes.end() &&
            current->second.generation == generation) {
            active->second.transform = transform;
            active->second.x = event.x;
            active->second.y = event.y;
            active->second.local_x = local->first;
            active->second.local_y = local->second;
        }
    }
    return handled;
}

bool GpuiEmbedSurface::key(const KovaGpuiKeyEvent& event) {
    auto& s = *impl_;
    s.check_mutation();
    require(event.kind <= KOVA_GPUI_IME_COMMIT && (!event.key_len || event.key) &&
            (!event.text_len || event.text) && event.repeat <= 1, "invalid GPUI key event");
    const auto input = s.input;
    return s.focused && input.key && input.key(input.context, s.focused, &event) != 0;
}

GpuiAgentBridge& GpuiEmbedSurface::install_agent_bridge(std::string_view hir, std::string_view sidecar,
                                                       AgentHost host) {
    auto& s = *impl_;
    s.check_mutation();
    require(!s.agent, "GPUI surface already has an agent bridge");
    if (host.allow) {
        host.allow = [&s, allow = std::move(host.allow)](
            const AgentInvocation& call, std::string_view prompt, AgentHost::Time expiry, std::stop_token stop) {
            {
                std::lock_guard lock(s.approval_mutex);
                s.approval = prompt.empty() ? (call.reveal ? "Open this section?" : "Run this action?") : prompt;
            }
            struct Reset {
                Impl& state;
                ~Reset() {
                    std::lock_guard lock(state.approval_mutex);
                    state.approval.reset();
                }
            } reset{s};
            return allow(call, prompt, expiry, stop);
        };
    }
    s.agent = std::make_unique<GpuiAgentBridge>(hir, sidecar, std::move(host));
    return *s.agent;
}

GpuiAgentBridge* GpuiEmbedSurface::agent_bridge() noexcept { return impl_->agent.get(); }

AgentHandle GpuiEmbedSurface::mount_agent_node(NodeId node, AgentMount mount) {
    auto& s = *impl_;
    s.check_mutation();
    require(s.agent && s.scene.nodes.contains(node) && !s.mounts.contains(node),
            "agent mount requires a GPUI node with no existing binding");
    auto it = s.mounts.try_emplace(node).first;
    try {
        it->second = s.agent->mount(std::move(mount));
    } catch (...) {
        s.mounts.erase(it);
        throw;
    }
    return it->second;
}

} // namespace kova::ui_host

struct KovaGpuiView {
    kova::ui_host::GpuiEmbedSurface surface;
};

namespace kova::ui_host {

GpuiEmbedSurface& gpui_embed_surface(KovaGpuiView& view) noexcept { return view.surface; }

} // namespace kova::ui_host

namespace {

template <class Work>
int guarded(KovaGpuiView* view, Work work) noexcept {
    if (!view) return KOVA_GPUI_INVALID;
    try {
        if constexpr (std::is_same_v<decltype(work(view->surface)), bool>)
            return work(view->surface) ? KOVA_GPUI_OK : KOVA_GPUI_UNHANDLED;
        else {
            work(view->surface);
            return KOVA_GPUI_OK;
        }
    } catch (const std::invalid_argument&) {
        return KOVA_GPUI_INVALID;
    } catch (const std::out_of_range&) {
        return KOVA_GPUI_INVALID;
    } catch (...) {
        return KOVA_GPUI_ERROR;
    }
}

template <class Read>
int agent_json(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context, Read read) {
    if (!sink) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& surface) {
        auto* bridge = surface.agent_bridge();
        if (!bridge) return false;
        const auto json = read(*bridge);
        sink(context, json.data(), json.size());
        return true;
    });
}

} // namespace

extern "C" {

KovaGpuiView* kova_gpui_view_create(uint32_t abi_version) {
    if (abi_version != KOVA_GPUI_ABI_VERSION) return nullptr;
    try { return new KovaGpuiView; }
    catch (...) { return nullptr; }
}

void kova_gpui_view_destroy(KovaGpuiView* view) { delete view; }

int kova_gpui_view_set_bounds(KovaGpuiView* view, KovaUiRect bounds) {
    return guarded(view, [&](auto& s) { s.set_bounds(bounds); });
}

int kova_gpui_view_apply(KovaGpuiView* view, const void* batch, size_t len) {
    if (!batch && len) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) {
        if (len) s.apply(kova::ui::MountBatch({static_cast<const std::byte*>(batch), len}));
    });
}

int kova_gpui_view_set_canvas(KovaGpuiView* view, uint32_t node, const KovaGpuiCanvasOp* ops, size_t count) {
    if (!ops && count) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { s.set_canvas(node, {ops, count}); });
}

int kova_gpui_view_set_texture(KovaGpuiView* view, uint32_t node, const KovaGpuiTexture* texture) {
    return guarded(view, [&](auto& s) { s.set_texture(node, texture ? *texture : KovaGpuiTexture{}); });
}

int kova_gpui_view_paint(KovaGpuiView* view, const KovaGpuiPainter* painter) {
    if (!painter) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { s.paint(*painter); });
}

int kova_gpui_view_set_input(KovaGpuiView* view, const KovaGpuiInput* input) {
    return guarded(view, [&](auto& s) { s.set_input(input ? *input : KovaGpuiInput{}); });
}

int kova_gpui_view_focus(KovaGpuiView* view, uint32_t node) {
    return guarded(view, [&](auto& s) { return s.focus(node); });
}

uint32_t kova_gpui_view_focused_node(const KovaGpuiView* view) {
    return view ? view->surface.focused_node() : 0;
}

int kova_gpui_view_pointer(KovaGpuiView* view, const KovaGpuiPointerEvent* event) {
    if (!event) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { return s.pointer(*event); });
}

int kova_gpui_view_key(KovaGpuiView* view, const KovaGpuiKeyEvent* event) {
    if (!event) return KOVA_GPUI_INVALID;
    return guarded(view, [&](auto& s) { return s.key(*event); });
}

int kova_gpui_view_snapshot(KovaGpuiView* view, KovaGpuiJsonSink sink, void* context) {
    return agent_json(view, sink, context, [](auto& bridge) { return bridge.snapshot(); });
}

int kova_gpui_view_query(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context) {
    if (!json) return KOVA_GPUI_INVALID;
    return agent_json(view, sink, context, [&](auto& bridge) { return bridge.query(std::string_view(json, len)); });
}

int kova_gpui_view_act(KovaGpuiView* view, const char* json, size_t len, KovaGpuiJsonSink sink, void* context) {
    if (!json) return KOVA_GPUI_INVALID;
    return agent_json(view, sink, context, [&](auto& bridge) { return bridge.act(std::string_view(json, len)); });
}

} // extern "C"
