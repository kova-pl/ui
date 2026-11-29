#include "kovar/ui/virtual_accessibility.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace kovar::ui {

struct VirtualAccessibilityScene::State {
    struct Surface {
        std::shared_ptr<const VirtualAccessibilityProvider> provider;
        Geometry geometry;
    };

    std::mutex mutex;
    std::map<NodeId, Surface> surfaces;
    std::weak_ptr<VirtualAccessibilityScene> committed;
    std::shared_ptr<const std::function<void(bool)>> activity_handler;
    std::atomic<bool> active{false};
    bool closed = false;
    bool projecting = false;
};

VirtualAccessibilityScene::VirtualAccessibilityScene()
    : state_(std::make_shared<State>()) {}

VirtualAccessibilityScene::VirtualAccessibilityScene(std::shared_ptr<State> state, GeometryMap geometry)
    : state_(std::move(state)), geometry_(std::move(geometry)) {}

std::shared_ptr<VirtualAccessibilityScene> VirtualAccessibilityScene::prepare_snapshot(bool geometry_may_change) const {
    const std::lock_guard lock(state_->mutex);
    if (!geometry_may_change || state_->surfaces.empty()) {
        if (auto committed = state_->committed.lock()) return committed;
    }
    GeometryMap geometry;
    for (const auto& [id, surface] : state_->surfaces) {
        geometry.try_emplace(geometry.end(), id);
    }
    return std::shared_ptr<VirtualAccessibilityScene>(
        new VirtualAccessibilityScene(state_, std::move(geometry)));
}

std::shared_ptr<VirtualAccessibilityScene> VirtualAccessibilityScene::finish_snapshot(
    std::shared_ptr<VirtualAccessibilityScene> prepared) const {
    const std::lock_guard lock(state_->mutex);
    if (auto committed = state_->committed.lock()) return committed;
    auto& geometry = *prepared->geometry_;
    // Text measurement can detach providers after the snapshot was allocated.
    for (auto it = geometry.begin(); it != geometry.end();) {
        const auto surface = state_->surfaces.find(it->first);
        if (surface == state_->surfaces.end()) {
            it = geometry.erase(it);
        } else {
            it->second = surface->second.geometry;
            ++it;
        }
    }
    // Providers attached during measurement need a fresh snapshot next frame.
    if (geometry.size() == state_->surfaces.size()) state_->committed = prepared;
    return prepared;
}

bool VirtualAccessibilityScene::active() const noexcept {
    return state_->active.load();
}

bool VirtualAccessibilityScene::empty() const {
    const std::lock_guard lock(state_->mutex);
    if (state_->surfaces.empty()) return true;
    return geometry_ && std::ranges::none_of(*geometry_, [&](const auto& entry) {
        return state_->surfaces.contains(entry.first);
    });
}

bool VirtualAccessibilityScene::contains(NodeId surface) const {
    const std::lock_guard lock(state_->mutex);
    return state_->surfaces.contains(surface) && (!geometry_ || geometry_->contains(surface));
}

std::vector<NodeId> VirtualAccessibilityScene::surfaces() const {
    std::vector<NodeId> ids;
    if (!active()) return ids;
    const std::lock_guard lock(state_->mutex);
    if (!active()) return ids;
    ids.reserve(state_->surfaces.size());
    for (const auto& [id, surface] : state_->surfaces) {
        if (!geometry_ || geometry_->contains(id)) ids.push_back(id);
    }
    return ids;
}

void VirtualAccessibilityScene::set_active(bool enabled) {
    std::shared_ptr<const std::function<void(bool)>> handler;
    {
        const std::lock_guard lock(state_->mutex);
        if (state_->closed || active() == enabled) return;
        state_->active.store(enabled);
        handler = state_->activity_handler;
    }
    if (handler) (*handler)(enabled);
}

void VirtualAccessibilityScene::on_activity(std::function<void(bool)> handler) {
    auto current = handler ? std::make_shared<const std::function<void(bool)>>(std::move(handler)) : nullptr;
    std::shared_ptr<const std::function<void(bool)>> previous;
    bool enabled;
    {
        const std::lock_guard lock(state_->mutex);
        if (state_->closed) return;
        previous = std::exchange(state_->activity_handler, current);
        enabled = active();
    }
    if (current) (*current)(enabled);
}

void VirtualAccessibilityScene::close() {
    decltype(state_->surfaces) retired;
    decltype(state_->activity_handler) handler;
    {
        const std::lock_guard lock(state_->mutex);
        state_->closed = true;
        state_->active.store(false);
        retired.swap(state_->surfaces);
        handler = std::move(state_->activity_handler);
    }
}

void VirtualAccessibilityScene::set_provider(NodeId surface, VirtualAccessibilityProvider provider) {
    if (!provider) {
        remove_provider(surface);
        return;
    }
    auto shared = std::make_shared<const VirtualAccessibilityProvider>(std::move(provider));
    {
        const std::lock_guard lock(state_->mutex);
        const auto [entry, inserted] = state_->surfaces.try_emplace(surface);
        if (inserted) state_->committed.reset();
        shared.swap(entry->second.provider);
    }
}

void VirtualAccessibilityScene::remove_provider(NodeId surface) {
    decltype(state_->surfaces)::node_type retired;
    {
        const std::lock_guard lock(state_->mutex);
        retired = state_->surfaces.extract(surface);
        if (!retired.empty()) state_->committed.reset();
    }
}

void VirtualAccessibilityScene::update_geometry(NodeId surface, Composite transform, Rect clip) {
    const std::lock_guard lock(state_->mutex);
    auto& current = state_->surfaces.at(surface).geometry;
    const Geometry next{transform, clip};
    if (current == next) return;
    current = next;
    state_->committed.reset();
}

std::vector<ProjectedAccessNode> VirtualAccessibilityScene::project(NodeId surface) const {
    if (!active()) return {};
    State::Surface entry;
    {
        const std::lock_guard lock(state_->mutex);
        const auto found = state_->surfaces.find(surface);
        if (!active() || state_->projecting || found == state_->surfaces.end()) return {};
        entry = found->second;
        if (geometry_) {
            const auto committed = geometry_->find(surface);
            if (committed == geometry_->end()) return {};
            entry.geometry = committed->second;
        }
        if (entry.geometry.clip.w <= 0 || entry.geometry.clip.h <= 0) return {};
        state_->projecting = true;
    }
    struct Projection {
        State& state;
        ~Projection() {
            const std::lock_guard lock(state.mutex);
            state.projecting = false;
        }
    } projection{*state_};
    auto descriptors = (*entry.provider)();
    {
        const std::lock_guard lock(state_->mutex);
        const auto found = state_->surfaces.find(surface);
        if (!active() || found == state_->surfaces.end() || found->second.provider != entry.provider) return {};
    }

    std::unordered_set<std::string_view> keys;
    keys.reserve(descriptors.size());
    std::vector<ProjectedAccessNode> result;
    // Validate the whole response before moving strings referenced by the key set.
    for (const auto& descriptor : descriptors) {
        validate_accessibility(descriptor.role, descriptor.metadata.heading_level);
        if (descriptor.stable_key.empty() || !keys.insert(descriptor.stable_key).second) {
            throw std::invalid_argument("virtual accessibility keys must be nonempty and unique per surface");
        }
        const auto [x, y, w, h] = descriptor.bounds_in_surface;
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
            w < 0 || h < 0) {
            throw std::invalid_argument("invalid virtual accessibility bounds");
        }
    }

    const auto& [m, clip] = entry.geometry;
    for (auto& descriptor : descriptors) {
        const auto [x, y, w, h] = descriptor.bounds_in_surface;
        const double left = double(m.a) * x + double(m.c) * y + m.tx;
        const double top = double(m.b) * x + double(m.d) * y + m.ty;
        const double dx = double(m.a) * w, dy = double(m.c) * h;
        const double ux = double(m.b) * w, uy = double(m.d) * h;
        const auto [min_x, max_x] = std::minmax({0.0, dx, dy, dx + dy});
        const auto [min_y, max_y] = std::minmax({0.0, ux, uy, ux + uy});
        const double x0 = std::max(left + min_x, double(clip.x));
        const double y0 = std::max(top + min_y, double(clip.y));
        const double x1 = std::min(left + max_x, double(clip.x) + clip.w);
        const double y1 = std::min(top + max_y, double(clip.y) + clip.h);
        if (x0 < x1 && y0 < y1) {
            result.push_back({std::move(descriptor), {float(x0), float(y0), float(x1 - x0), float(y1 - y0)}});
        }
    }
    return result;
}

} // namespace kovar::ui
