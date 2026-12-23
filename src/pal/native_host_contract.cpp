#include "kova/ui_host/desktop_host_c_abi.h"
#include <atomic>
static_assert(sizeof(kova_desktop_event_c_t) == 84);
static_assert(offsetof(kova_desktop_event_c_t, utf8_bytes) == 52);

extern "C" void kova_ui_hatch_clear(uintptr_t);
struct HatchList { uintptr_t head = 0; ~HatchList() { if (head) kova_ui_hatch_clear(head); } };
extern "C" uintptr_t* kova_pal_hatch_head() { thread_local HatchList list; return &list.head; }
extern "C" int64_t kova_pal_hatch_id() {
    static std::atomic<int64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}
