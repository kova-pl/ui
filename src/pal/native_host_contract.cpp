#include "kova/ui_host/desktop_host_c_abi.h"
#include "kova/pal/kova_scene_pal.h"
#include <atomic>
#include <unordered_map>

namespace {

static_assert(sizeof(kova_desktop_event_c_t) == 84,
              "desktop event ABI must remain stable while native hosts are reduced");
static_assert(offsetof(kova_desktop_event_c_t, utf8_bytes) == 52,
              "desktop event text payload offset changed");

} // namespace

namespace {
// IDs are unique across UI threads. Native pointers never leave their owner thread.
std::atomic<int64_t> next_hatch_id{1};
struct NativeView { uint64_t pointer; uint32_t kind; };
thread_local std::unordered_map<int64_t, NativeView> views;
thread_local std::unordered_map<int64_t, int64_t> leases;
}

extern "C" int64_t kova_ui_hatch_publish(uint64_t pointer, uint32_t kind) {
    if (!pointer || kind < 1 || kind > 4) return 0;
    const auto key = next_hatch_id.fetch_add(1, std::memory_order_relaxed);
    try {
        return views.emplace(key, NativeView{pointer, kind}).second ? key : 0;
    } catch (...) { return 0; }
}

extern "C" bool kova_ui_hatch_revoke(int64_t key) {
    return views.erase(key) != 0;
}

extern "C" int64_t kova_ui_hatch_acquire(int64_t key, uint32_t kind) {
    const auto view = views.find(key);
    if (view == views.end() || view->second.kind != kind) return 0;
    const auto lease = next_hatch_id.fetch_add(1, std::memory_order_relaxed);
    try {
        return leases.emplace(lease, key).second ? lease : 0;
    } catch (...) { return 0; }
}

extern "C" uint64_t kova_ui_hatch_resolve(int64_t lease, uint32_t kind) {
    const auto entry = leases.find(lease);
    if (entry == leases.end()) return 0;
    // Recheck the generation so revocation invalidates even an outstanding lease.
    const auto view = views.find(entry->second);
    return view != views.end() && view->second.kind == kind ? view->second.pointer : 0;
}

extern "C" void kova_ui_hatch_release(int64_t lease) {
    leases.erase(lease);
}
