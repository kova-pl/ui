#include "kova/ui_host/desktop_host_c_abi.h"
#include <mutex>
static_assert(sizeof(kova_desktop_event_c_t) == 84);
static_assert(offsetof(kova_desktop_event_c_t, utf8_bytes) == 52);

extern "C" void kova_ui_hatch_clear(uintptr_t);
struct HatchOwner { ~HatchOwner() { kova_ui_hatch_clear(reinterpret_cast<uintptr_t>(this)); } };
extern "C" uintptr_t kova_pal_hatch_owner() { thread_local HatchOwner owner; return reinterpret_cast<uintptr_t>(&owner); }
static std::mutex hatch_mutex;
extern "C" uintptr_t* kova_pal_hatch_lock() { static uintptr_t head = 0; hatch_mutex.lock(); return &head; }
extern "C" void kova_pal_hatch_unlock() { hatch_mutex.unlock(); }
// Called only while holding hatch_mutex.
extern "C" int64_t kova_pal_hatch_id() { static uint64_t next = 1; return static_cast<int64_t>(next++); }
