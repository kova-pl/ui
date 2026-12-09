#define KOVA_RT_WASM_INTERNAL
#include "kova/runtime/rt_wasm.h"
#include "rt_stackless_internal.h"

#if !defined(__wasm__)
#include "kova/runtime/rt_internal.h"
#include <stdlib.h>
#include <string.h>
#endif

#if !defined(KOVA_WASM_BACKTRACE_ONLY)
static KOVA_RT_ATOMIC(int64_t) g_frame_live;
static KOVA_RT_ATOMIC(int64_t) g_frame_peak;

static void sl_global_frame_add(size_t bytes) {
    int64_t live = kova_rt_atomic_add(&g_frame_live, (int64_t)bytes, memory_order_acq_rel) +
                   (int64_t)bytes;
    int64_t peak = kova_rt_atomic_load(&g_frame_peak, memory_order_relaxed);
    while (live > peak &&
           !kova_rt_atomic_cas_weak(&g_frame_peak, &peak, live,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
    }
}

static void sl_global_frame_sub(size_t bytes) {
    kova_rt_atomic_sub(&g_frame_live, (int64_t)bytes, memory_order_acq_rel);
}

static size_t sl_align16(size_t value) {
    if (value == 0) return 16;
    return (value + 15u) & ~(size_t)15u;
}

#define SLAB_HEADER_SIZE ((sizeof(kova_async_slab_chunk_t) + 15u) & ~(size_t)15u)

static void sl_budget_trap(void) {
    char message[640] = "async frame budget exceeded: ";
    const size_t prefix = sizeof("async frame budget exceeded: ") - 1;
    if (kova_async_backtrace_format(message + prefix, sizeof(message) - prefix) == 0) {
        message[prefix - 2] = '\0';
    }
    kova_rt_fatal_trap(message);
}

static uint8_t* slab_chunk_data(kova_async_slab_chunk_t* chunk) {
    return (uint8_t*)chunk + SLAB_HEADER_SIZE;
}

static kova_async_slab_chunk_t* slab_new_chunk(size_t capacity) {
    const size_t header = SLAB_HEADER_SIZE;
    kova_async_slab_chunk_t* chunk = (kova_async_slab_chunk_t*)malloc(header + capacity);
    if (!chunk) kova_rt_fatal_trap("async frame alloc failed");
    chunk->prev = NULL;
    chunk->capacity = capacity;
    chunk->used = 0;
    return chunk;
}

KOVA_WASM_ABI void kova_async_slab_init(kova_async_slab_t* slab, size_t limit) {
    if (!slab) return;
    slab->current = NULL;
    slab->limit = limit ? limit : KOVA_ASYNC_FRAME_LIMIT;
    slab->live = 0;
    slab->peak = 0;
}

KOVA_WASM_ABI void kova_async_slab_destroy(kova_async_slab_t* slab) {
    if (!slab) return;
    kova_async_slab_chunk_t* chunk = slab->current;
    while (chunk) {
        kova_async_slab_chunk_t* prev = chunk->prev;
        sl_global_frame_sub(chunk->capacity);
        free(chunk);
        chunk = prev;
    }
    slab->current = NULL;
    slab->live = 0;
}

KOVA_WASM_ABI void* kova_async_slab_alloc(kova_async_slab_t* slab, size_t bytes) {
    if (!slab) return malloc(bytes ? bytes : 1);
    if (bytes > SIZE_MAX - 15u) {
        sl_budget_trap();
        return NULL;
    }
    const size_t need = sl_align16(bytes);
    kova_async_slab_chunk_t* chunk = slab->current;
    if (chunk && chunk->capacity - chunk->used >= need) {
        void* result = slab_chunk_data(chunk) + chunk->used;
        chunk->used += need;
        return result;
    }

    size_t capacity = chunk ? chunk->capacity : (size_t)KOVA_ASYNC_FRAME_INITIAL / 2u;
    if (capacity <= SIZE_MAX / 2u) capacity *= 2u;
    if (capacity < need) capacity = need;
    if (slab->live > slab->limit || capacity > slab->limit - slab->live ||
        capacity > SIZE_MAX - SLAB_HEADER_SIZE) {
        sl_budget_trap();
        return NULL;
    }

    kova_async_slab_chunk_t* next = slab_new_chunk(capacity);
    next->prev = chunk;
    slab->current = next;
    slab->live += capacity;
    if (slab->live > slab->peak) slab->peak = slab->live;
    sl_global_frame_add(capacity);
    void* result = slab_chunk_data(next) + next->used;
    next->used += need;
    return result;
}

KOVA_WASM_ABI void kova_async_slab_free(kova_async_slab_t* slab, void* ptr, size_t bytes) {
    if (!slab || !ptr || bytes > SIZE_MAX - 15u) return;
    const size_t need = sl_align16(bytes);
    kova_async_slab_chunk_t* chunk = slab->current;
    if (!chunk || chunk->used < need) return;
    if ((uint8_t*)ptr != slab_chunk_data(chunk) + (chunk->used - need)) return;
    chunk->used -= need;
    while (chunk->used == 0 && chunk->prev) {
        kova_async_slab_chunk_t* prev = chunk->prev;
        slab->current = prev;
        slab->live -= chunk->capacity;
        sl_global_frame_sub(chunk->capacity);
        free(chunk);
        chunk = prev;
    }
}


#if !defined(KOVA_WASM_MINIMAL)
void kova_async_slab_read_stats(kova_sl_stats_t* stats) {
    stats->frame_bytes_live = kova_rt_atomic_load(&g_frame_live, memory_order_relaxed);
    stats->frame_bytes_peak = kova_rt_atomic_load(&g_frame_peak, memory_order_relaxed);
}
#endif
#endif

#if defined(KOVA_WASM_MINIMAL) && !defined(KOVA_WASM_BACKTRACE_ONLY)
/* Standalone debug links override the weak frame hooks. In shared modules,
 * the debug hooks access the frame head owned by the micro-core. */
KOVA_WASM_ABI void kova_async_frame_push(kova_async_frame_hdr_t* hdr, const char* fn_name, uint32_t frame_size) {
    if (!hdr) return;
    hdr->fn_name = fn_name ? fn_name : "?";
    hdr->suspend_point = 0;
    hdr->frame_size = frame_size;
    hdr->parent = kova_wasm_swap_frame_head(hdr);
}

KOVA_WASM_ABI void kova_async_frame_set_point(kova_async_frame_hdr_t* hdr, uint32_t point) {
    if (hdr) hdr->suspend_point = point;
}

KOVA_WASM_ABI void kova_async_frame_pop(kova_async_frame_hdr_t* hdr) {
    if (!hdr) return;
    kova_async_frame_hdr_t* head = kova_wasm_swap_frame_head(NULL);
    kova_async_frame_hdr_t** link = &head;
    while (*link && *link != hdr) link = &(*link)->parent;
    if (*link == hdr) *link = hdr->parent;
    kova_wasm_swap_frame_head(head);
}
#endif

KOVA_WASM_ABI size_t kova_async_backtrace_format(char* out, size_t capacity) {
    if (!out || capacity == 0) return 0;
    out[0] = '\0';
#if defined(__wasm__)
    kova_async_frame_hdr_t* hdr = kova_wasm_swap_frame_head(NULL);
    kova_wasm_swap_frame_head(hdr);
#else
    kova_async_frame_hdr_t** slot = kova_async_frame_slot();
    kova_async_frame_hdr_t* hdr = slot ? *slot : NULL;
#endif
    size_t used = 0;
    const char suffix[] = "@suspend#";
    while (hdr) {
        char digits[10];
        size_t digit_count = 0;
        if (hdr->parent) {
            uint32_t point = hdr->suspend_point;
            do {
                digits[sizeof(digits) - 1 - digit_count++] = (char)('0' + point % 10);
                point /= 10;
            } while (point);
        }
        size_t suffix_len = hdr->parent ? sizeof(suffix) - 1 : 0;
        size_t separator_len = used ? sizeof(" -> ") - 1 : 0;
        size_t name_len = strlen(hdr->fn_name);
        size_t extra = suffix_len + separator_len + digit_count;
        if (extra >= capacity - used || name_len >= capacity - used - extra) break;
        if (separator_len) {
            memcpy(out + used, " -> ", separator_len);
            used += separator_len;
        }
        memcpy(out + used, hdr->fn_name, name_len);
        used += name_len;
        if (suffix_len) {
            memcpy(out + used, suffix, suffix_len);
            used += suffix_len;
            memcpy(out + used, digits + sizeof(digits) - digit_count, digit_count);
            used += digit_count;
        }
        out[used] = '\0';
        hdr = hdr->parent;
    }
    return used;
}


#if !defined(KOVA_WASM_BACKTRACE_ONLY)
static KOVA_RT_ATOMIC(uint64_t) audit_live_bytes;
static KOVA_RT_ATOMIC(int64_t) audit_live_handles;
static KOVA_RT_ATOMIC(uint64_t) audit_alloc_total;

/* 0 is disarmed, 1 records a hit, and larger values encode the countdown
 * plus two. One atomic transition records the hit and ends injection. */
static KOVA_RT_ATOMIC(uint64_t) audit_oom_state;

KOVA_WASM_ABI int64_t kova_rt_audit_live_bytes(void) {
    return (int64_t)kova_rt_atomic_load(&audit_live_bytes, memory_order_relaxed);
}

KOVA_WASM_ABI int64_t kova_rt_audit_live_handles(void) {
    return kova_rt_atomic_load(&audit_live_handles, memory_order_relaxed);
}

KOVA_WASM_ABI int64_t kova_rt_audit_alloc_total(void) {
    return (int64_t)kova_rt_atomic_load(&audit_alloc_total, memory_order_relaxed);
}

KOVA_WASM_ABI void kova_rt_audit_oom_arm(int64_t fail_after_allocs) {
    uint64_t countdown = fail_after_allocs > 0 ? (uint64_t)fail_after_allocs : 0;
    kova_rt_atomic_store(&audit_oom_state, countdown + 2, memory_order_release);
}

KOVA_WASM_ABI void kova_rt_audit_oom_disarm(void) {
    uint64_t state = kova_rt_atomic_load(&audit_oom_state, memory_order_relaxed);
    while (state >= 2 &&
           !kova_rt_atomic_cas_weak(&audit_oom_state, &state, 0,
                                    memory_order_acq_rel, memory_order_relaxed)) {}
}

KOVA_WASM_ABI int64_t kova_rt_audit_oom_hits(void) {
    return kova_rt_atomic_load(&audit_oom_state, memory_order_relaxed) == 1;
}

bool kova_rt_audit_allow_alloc(void) {
    kova_rt_atomic_add(&audit_alloc_total, 1, memory_order_relaxed);
    uint64_t state = kova_rt_atomic_load(&audit_oom_state, memory_order_relaxed);
    while (state >= 2) {
        if (kova_rt_atomic_cas_weak(&audit_oom_state, &state, state - 1,
                                    memory_order_acq_rel, memory_order_relaxed)) return state > 2;
    }
    return true;
}

void kova_rt_audit_resize(size_t old_size, size_t new_size) {
    kova_rt_atomic_add(&audit_live_bytes, (uint64_t)new_size - (uint64_t)old_size,
                       memory_order_relaxed);
}

void kova_rt_audit_change_handles(int delta) {
    kova_rt_atomic_add(&audit_live_handles, delta, memory_order_relaxed);
}
#endif
