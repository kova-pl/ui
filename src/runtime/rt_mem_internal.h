#pragma once

#include "kova/runtime/rt_alloc.h"
#include "kova/runtime/rt_mem.h"
#define KOVA_RT_WASM_INTERNAL
#include "kova/runtime/rt_wasm.h"

#if !defined(__wasm__)
#include "kova/runtime/rt_internal.h"
#include <stdlib.h>
#include <string.h>
#endif

#if defined(KOVA_WASM_MINIMAL) && !defined(__wasm_atomics__)
#define KOVA_WASM_LEAN_MEM 1
#endif

#define ARENA_ALIGNMENT 64
#define ARENA_BYTE_ALIGNMENT 16
#define ALIGN_TO(value, alignment) (((value) + (alignment) - 1) & ~((alignment) - 1))
#define ARENA_START ALIGN_TO(sizeof(kova_chunk_hdr_t), ARENA_ALIGNMENT)
#define SLAB_START ARENA_START
#define ARENA_LARGE_THRESHOLD (60 * 1024)

static inline bool kova_mem_arena_contains(const kova_chunk_hdr_t* hdr, const void* ptr) {
    uintptr_t offset = (uintptr_t)ptr - (uintptr_t)hdr;
    return offset >= ARENA_START && offset < (uintptr_t)hdr->used_bytes;
}

#if defined(KOVA_WASM_LEAN_MEM)
bool kova_mem_arena_owns(const kova_chunk_mgr_t* mgr, const void* ptr);
void kova_mem_arena_freeze(kova_chunk_mgr_t* mgr);
void kova_mem_arena_adopt(kova_chunk_mgr_t* dst, kova_chunk_mgr_t* src);
#else
enum chunk_state { CHUNK_LEASED, CHUNK_CACHED, CHUNK_FROZEN, CHUNK_FROZEN_RETURNED };
enum chunk_kind { CHUNK_RAW, CHUNK_ARENA, CHUNK_ARENA_LARGE, CHUNK_SLAB, CHUNK_LOCAL_GC };
enum arena_state {
    ARENA_PRIVATE, ARENA_PRIVATE_BUSY, ARENA_SHARED, ARENA_SHARED_BUSY,
    ARENA_RETIRED_CACHED, ARENA_RETIRED_SHARED
};
enum { ARENA_BOUND = 1, ARENA_PINNED = 2 };

typedef struct kova_pool_slab kova_pool_slab_t;
typedef struct arena_lease arena_lease_t;
typedef struct kova_chunk_record {
    void* base;
#if defined(__wasm__)
    size_t pages;
#endif
    kova_chunk_pool_t* pool;
    enum chunk_state state;
    enum chunk_kind kind;
    kova_pool_slab_t* slab;
    struct kova_chunk_record* hash_next;
    struct kova_chunk_record** hash_link;
    struct kova_chunk_record* pool_next;
    struct kova_chunk_record** pool_link;
    struct kova_chunk_record* arena_next;
    struct kova_chunk_record* arena_prev;
    KOVA_RT_ATOMIC(unsigned int) binding;
    arena_lease_t* arena;
    arena_lease_t* origin;
    int8_t* legacy_borrows;
} chunk_record_t;

typedef struct {
    chunk_record_t* first;
    chunk_record_t* last;
    size_t count;
} chunk_chain_t;

struct arena_lease {
    chunk_chain_t available;
    chunk_chain_t oversized;
    kova_chunk_mgr_stats_t stats;
    KOVA_RT_ATOMIC(int) state;
    /* Shared chunks keep the combined manager and lease alive after dispose. */
    size_t refs;
};

typedef struct {
    kova_chunk_mgr_t public;
    arena_lease_t lease;
    chunk_record_t* current;
    uint64_t owner_id;
    uint32_t island_flags;
    bool modal;
} arena_mgr_t;

#define ARENA_CACHE_CAP 8
#define ARENA_CACHE_HOT_CHUNKS 4
#define ARENA_ID_BATCH 256

typedef struct arena_cache {
    struct arena_cache* next;
    chunk_record_t* chunks[ARENA_CACHE_CAP];
    arena_mgr_t* managers[ARENA_CACHE_CAP];
    KOVA_RT_ATOMIC(unsigned int) chunk_count;
    unsigned manager_count;
    KOVA_RT_ATOMIC(uint64_t) reused;
    uint64_t next_id;
    unsigned ids_left;
} arena_cache_t;

extern kova_chunk_pool_t kova_mem_global_chunks;
extern chunk_chain_t kova_mem_cached_arena_chunks;
extern arena_cache_t* kova_mem_arena_caches;

void kova_mem_lock_chunks(void);
void kova_mem_unlock_chunks(void);
bool kova_mem_sanitize_enabled(void);
uint64_t kova_mem_next_id(void);
arena_cache_t* kova_mem_current_cache(void);
chunk_record_t* kova_mem_find_chunk(const void* base);
chunk_record_t* kova_mem_acquire_chunk(kova_chunk_pool_t* pool);
void kova_mem_release_chunk(chunk_record_t* entry, bool advise_reclaim);
void kova_mem_detach_chunk(chunk_record_t* entry);
void kova_mem_delete_chunk(chunk_record_t* entry);
void kova_mem_delete_first_chunk(chunk_chain_t* chain);
void kova_mem_chain_splice(chunk_chain_t* dst, chunk_chain_t* src);
void kova_mem_release_arena_lease(arena_lease_t* lease);
kova_chunk_mgr_t* kova_mem_create_chunk_mgr(int64_t budget_bytes, bool modal);
bool kova_mem_is_arena_chunk(const chunk_record_t* entry);
enum arena_state kova_mem_admit_arena(arena_lease_t* lease);
void kova_mem_leave_arena(arena_lease_t* lease, enum arena_state state);
void kova_mem_publish_arena(arena_lease_t* lease, enum arena_state state);
bool kova_mem_admit_arena_ref(chunk_record_t* entry, const void* ptr, const uint64_t* generation,
                     bool ending, enum arena_state* admitted);
void kova_mem_adjust_arena_borrows(chunk_record_t* entry, int delta, enum arena_state state);
#endif

static inline bool island_require_frozen(const kova_island_t* island) {
    if (kova_island_is_frozen(island)) return true;
    kova_trap(KOVA_RT_TRAP_TEXT("operation requires a frozen island"));
    return false;
}

static inline bool kova_mem_island_require_unpinned(uint32_t pin_depth) {
    if (!pin_depth) return true;
    kova_trap(KOVA_RT_TRAP_TEXT("operation requires an unpinned island"));
    return false;
}

static inline void kova_mem_island_pin_mut(uint32_t* depth, uint64_t* pinned_fiber, uint64_t fiber_id) {
    if (*depth && *pinned_fiber != fiber_id) {
        kova_trap(KOVA_RT_TRAP_TEXT("mutable island is pinned by another fiber"));
        return;
    }
    if (*depth == UINT32_MAX) {
        kova_trap(KOVA_RT_TRAP_TEXT("mutable island pin overflow"));
        return;
    }
    *pinned_fiber = fiber_id;
    ++*depth;
}

static inline bool kova_mem_island_unpin_mut(uint32_t* depth, uint64_t* pinned_fiber, uint64_t fiber_id) {
    if (!*depth || *pinned_fiber != fiber_id) {
        kova_trap(KOVA_RT_TRAP_TEXT("invalid mutable island unpin"));
        return false;
    }
    if (--*depth == 0) {
        *pinned_fiber = 0;
        return true;
    }
    return false;
}

static inline size_t island_import_index(kova_island_t* const* imports, size_t count, uint64_t id) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (imports[mid]->mgr_id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline bool island_reserve_imports(kova_island_t*** imports, size_t count, size_t* capacity, size_t extra) {
    const size_t limit = SIZE_MAX / sizeof(**imports);
    if (extra > limit - count) return false;
    size_t need = count + extra;
    if (need <= *capacity) return true;
    size_t cap = *capacity < 4 ? 4 : *capacity;
    while (cap < need) cap = cap > limit / 2 ? need : cap * 2;
    kova_island_t** resized = realloc(*imports, cap * sizeof(*resized));
    if (!resized) return false;
    *imports = resized;
    *capacity = cap;
    return true;
}

static inline const void* kova_mem_island_import_frozen(kova_island_t*** imports, size_t* count, size_t* capacity,
                                        kova_island_t* src) {
    if (!island_require_frozen(src)) return NULL;
    size_t pos = island_import_index(*imports, *count, src->mgr_id);
    if (pos == *count || (*imports)[pos] != src) {
        if (!island_reserve_imports(imports, *count, capacity, 1)) {
            kova_trap(KOVA_RT_TRAP_TEXT("island import allocation failed"));
            return NULL;
        }
        if (!kova_island_retain_frozen(src)) return NULL;
        memmove(*imports + pos + 1, *imports + pos, (*count - pos) * sizeof(**imports));
        (*imports)[pos] = src;
        ++*count;
    }
    return src->root;
}
#if !defined(KOVA_WASM_LEAN_MEM)
void kova_mem_island_drop_ref(kova_island_t* island, kova_island_t** pending);
void kova_mem_island_reclaim(kova_island_t* pending);
#endif
