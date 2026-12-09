#include "kova/ui/gpu_view.hpp"

#include <atomic>
#include <cassert>
#include <limits>
#include <unordered_map>

namespace kova::ui {
namespace {

struct Entry {
    const HatchRegistry* owner;
    NativeViewKind kind;
    uintptr_t view;
};

struct RegistryState {
    std::unordered_map<int64_t, Entry> views;
    std::unordered_map<int64_t, int64_t> leases;
};

thread_local RegistryState registry;

// Keys and leases share a process-wide generation counter. A key passed to
// the wrong thread or reused after unmount cannot resolve to a different view.
int64_t next_generation() noexcept {
    static std::atomic<int64_t> generation{0};
    auto previous = generation.load(std::memory_order_relaxed);
    do {
        if (previous == std::numeric_limits<int64_t>::max()) return 0;
    } while (!generation.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed));
    return previous + 1;
}

} // namespace

HatchRegistry::~HatchRegistry() { clear(); }

int64_t HatchRegistry::publish(uintptr_t view, NativeViewKind kind) {
    if (!view || owner_ != std::this_thread::get_id()) return 0;
    const auto generation = next_generation();
    if (generation) registry.views.emplace(generation, Entry{this, kind, view});
    return generation;
}

bool HatchRegistry::revoke(int64_t generation) noexcept {
    if (owner_ != std::this_thread::get_id()) return false;
    const auto found = registry.views.find(generation);
    if (found == registry.views.end() || found->second.owner != this) return false;
    registry.views.erase(found);
    return true;
}

void HatchRegistry::clear() noexcept {
    assert(owner_ == std::this_thread::get_id());
    std::erase_if(registry.views, [this](const auto& entry) { return entry.second.owner == this; });
}

int64_t HatchRegistry::acquire(int64_t generation, NativeViewKind kind) noexcept {
    const auto found = registry.views.find(generation);
    if (found == registry.views.end() || found->second.kind != kind) return 0;
    const auto lease = next_generation();
    if (!lease) return 0;
    try {
        registry.leases.emplace(lease, generation);
        return lease;
    } catch (const std::bad_alloc&) {
        return 0;
    }
}

uintptr_t HatchRegistry::resolve(int64_t lease, NativeViewKind kind) noexcept {
    const auto active = registry.leases.find(lease);
    if (active == registry.leases.end()) return 0;
    const auto found = registry.views.find(active->second);
    if (found == registry.views.end() || found->second.kind != kind) return 0;
    return found->second.view;
}

void HatchRegistry::release(int64_t lease) noexcept { registry.leases.erase(lease); }

struct HatchBridge {
    static int64_t acquire(int64_t key, uint32_t kind) noexcept {
        return HatchRegistry::acquire(key, static_cast<NativeViewKind>(kind));
    }
    static uintptr_t resolve(int64_t lease, uint32_t kind) noexcept {
        return HatchRegistry::resolve(lease, static_cast<NativeViewKind>(kind));
    }
    static void release(int64_t lease) noexcept { HatchRegistry::release(lease); }
};

} // namespace kova::ui

extern "C" int64_t kova_ui_hatch_acquire(int64_t key, uint32_t kind) noexcept {
    return kova::ui::HatchBridge::acquire(key, kind);
}

extern "C" uint64_t kova_ui_hatch_resolve(int64_t lease, uint32_t kind) noexcept {
    return kova::ui::HatchBridge::resolve(lease, kind);
}

extern "C" void kova_ui_hatch_release(int64_t lease) noexcept {
    kova::ui::HatchBridge::release(lease);
}
