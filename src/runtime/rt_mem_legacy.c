#include "rt_mem_internal.h"

#if defined(_WIN32)
#include <malloc.h>
#endif

static void* kova_aligned_alloc(size_t alignment, size_t size) {
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#elif defined(__wasm__)
    return kova_wasm_aligned_alloc(alignment, size);
#else
    return aligned_alloc(alignment, size);
#endif
}

static void kova_aligned_free(void* ptr) {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

void kova_chunk_pool_init(kova_chunk_pool_t* pool) { memset(pool, 0, sizeof(*pool)); }

void* kova_chunk_pool_acquire_64k(kova_chunk_pool_t* pool) {
    if (!pool) return NULL;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_acquire_chunk(pool);
    void* base = entry ? entry->base : NULL;
    kova_mem_unlock_chunks();
    return base;
}

void kova_chunk_pool_release_64k(kova_chunk_pool_t* pool, void* chunk, bool madv_free) {
    if (!pool || !chunk) return;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_find_chunk(chunk);
    if (entry && entry->pool == pool &&
        (entry->state == CHUNK_LEASED || entry->state == CHUNK_FROZEN)) {
        kova_mem_release_chunk(entry, madv_free);
    }
    kova_mem_unlock_chunks();
}

void kova_chunk_pool_freeze_64k(kova_chunk_pool_t* pool, void* chunk) {
    if (!pool || !chunk) return;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_find_chunk(chunk);
    if (!pool->closed && entry && entry->pool == pool && entry->state == CHUNK_LEASED) {
        entry->state = CHUNK_FROZEN;
        if (pool->frozen_count < KOVA_CHUNK_POOL_CAP) {
            pool->frozen_chunks[pool->frozen_count++] = chunk;
        }
        ++pool->total_frozen;
    }
    kova_mem_unlock_chunks();
}

bool kova_chunk_pool_is_frozen(const kova_chunk_pool_t* pool, const void* chunk) {
    if (!pool || !chunk) return false;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_find_chunk(chunk);
    bool frozen = entry && entry->pool == pool &&
                  (entry->state == CHUNK_FROZEN || entry->state == CHUNK_FROZEN_RETURNED);
    kova_mem_unlock_chunks();
    return frozen;
}

kova_chunk_pool_stats_t kova_chunk_pool_stats(const kova_chunk_pool_t* pool) {
    kova_chunk_pool_stats_t stats = {0};
    if (!pool) return stats;
    kova_mem_lock_chunks();
    stats = (kova_chunk_pool_stats_t){
        pool->checked_out, pool->free_count, pool->closed ? 0 : pool->total_frozen,
        pool->total_allocated, pool->total_reused, pool->lazy_reclaims,
    };
    if (pool == &kova_mem_global_chunks) {
        stats.cached_chunks += kova_mem_cached_arena_chunks.count;
        /* Chunks held by a TLS cache remain indexed and reserved from the pool. */
        for (arena_cache_t* cache = kova_mem_arena_caches; cache; cache = cache->next) {
            unsigned cached = kova_rt_atomic_load(&cache->chunk_count, memory_order_relaxed);
            stats.checked_out -= cached;
            stats.cached_chunks += cached;
            stats.total_reused += kova_rt_atomic_load(&cache->reused, memory_order_relaxed);
        }
    }
    kova_mem_unlock_chunks();
    return stats;
}

kova_chunk_pool_stats_t kova_global_chunk_pool_stats(void) {
    return kova_chunk_pool_stats(&kova_mem_global_chunks);
}

size_t kova_global_chunk_pool_large_count(void) {
    size_t count = 0;
    kova_mem_lock_chunks();
    for (chunk_record_t* entry = kova_mem_global_chunks.owned_chunks; entry; entry = entry->pool_next) {
        if (entry->kind == CHUNK_ARENA_LARGE) ++count;
    }
    kova_mem_unlock_chunks();
    return count;
}

void kova_chunk_pool_reclaim_idle(void) {
    arena_cache_t* cache = kova_mem_current_cache();
    if (cache) {
        unsigned count = kova_rt_atomic_exchange(&cache->chunk_count, 0, memory_order_acq_rel);
        if (count) {
            kova_mem_lock_chunks();
            kova_mem_global_chunks.checked_out -= count;
            for (unsigned i = 0; i < count; ++i) kova_mem_delete_chunk(cache->chunks[i]);
            kova_mem_unlock_chunks();
        }
    }
    kova_mem_lock_chunks();
    while (kova_mem_cached_arena_chunks.first) kova_mem_delete_first_chunk(&kova_mem_cached_arena_chunks);
    kova_mem_unlock_chunks();
}

size_t kova_chunk_pool_cached_count(void) {
    size_t count;
    kova_mem_lock_chunks();
    count = kova_mem_cached_arena_chunks.count;
    for (arena_cache_t* cache = kova_mem_arena_caches; cache; cache = cache->next) {
        count += kova_rt_atomic_load(&cache->chunk_count, memory_order_relaxed);
    }
    kova_mem_unlock_chunks();
    return count;
}

void kova_chunk_pool_destroy(kova_chunk_pool_t* pool) {
    if (!pool) return;
    kova_mem_lock_chunks();
    pool->closed = true;
    chunk_record_t* entry = pool->owned_chunks;
    while (entry) {
        chunk_record_t* next = entry->pool_next;
        if (entry->state == CHUNK_CACHED || entry->state == CHUNK_FROZEN_RETURNED) {
            kova_mem_delete_chunk(entry);
        } else if (entry->state == CHUNK_FROZEN) {
            /* A native I/O owner may still access this address indefinitely. */
            --pool->checked_out;
            kova_mem_detach_chunk(entry);
        }
        entry = next;
    }
    memset(pool->free_chunks, 0, sizeof(pool->free_chunks));
    memset(pool->frozen_chunks, 0, sizeof(pool->frozen_chunks));
    pool->free_count = pool->frozen_count = 0;
    kova_mem_unlock_chunks();
}

bool kova_chunk_validate(kova_managed_ref_t ref) {
    if (!ref.ptr) return false;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_find_chunk(kova_chunk_from_ptr(ref.ptr));
    enum arena_state state;
    bool valid = entry && kova_mem_is_arena_chunk(entry) &&
                 kova_mem_admit_arena_ref(entry, ref.ptr, &ref.generation, false, &state);
    if (valid) kova_mem_leave_arena(entry->arena, state);
    kova_mem_unlock_chunks();
    return valid;
}

typedef struct kova_pool_slot {
    struct kova_pool_slot* next_free;
    kova_pool_slab_t* slab;
    uint64_t generation;
    bool live;
    int8_t borrows;
} pool_slot_t;

struct kova_pool_mgr {
    size_t stride;
    size_t slots_per_slab;
    kova_pool_slab_t* slabs;
    pool_slot_t* free_slots;
    kova_pool_mgr_stats_t stats;
};

struct kova_pool_slab {
    kova_pool_slab_t* next;
    kova_pool_mgr_t* mgr;
    chunk_record_t* entry;
    pool_slot_t slots[];
};

kova_pool_mgr_t* kova_pool_mgr_create(size_t object_size) {
    if (!object_size || object_size > KOVA_CHUNK_SIZE - SLAB_START) return NULL;
    kova_pool_mgr_t* mgr = calloc(1, sizeof(*mgr));
    if (mgr) {
        mgr->stride = ALIGN_TO(object_size, ARENA_ALIGNMENT);
        mgr->slots_per_slab = (KOVA_CHUNK_SIZE - SLAB_START) / mgr->stride;
    }
    return mgr;
}

static bool add_slab(kova_pool_mgr_t* mgr) {
    size_t count = mgr->slots_per_slab;
    kova_pool_slab_t* slab = calloc(1, sizeof(*slab) + count * sizeof(pool_slot_t));
    if (!slab) return false;
    chunk_record_t* entry = kova_mem_acquire_chunk(&kova_mem_global_chunks);
    if (!entry) { free(slab); return false; }
    kova_chunk_hdr_t* hdr = entry->base;
    memset(hdr, 0, sizeof(*hdr));
    hdr->generation = kova_mem_next_id();
    hdr->used_bytes = SLAB_START;
    entry->kind = CHUNK_SLAB;
    entry->slab = slab;
    slab->entry = entry;
    slab->mgr = mgr;
    slab->next = mgr->slabs;
    mgr->slabs = slab;
    for (size_t i = count; i > 0; --i) {
        pool_slot_t* slot = &slab->slots[i - 1];
        slot->slab = slab;
        slot->next_free = mgr->free_slots;
        mgr->free_slots = slot;
    }
    ++mgr->stats.slab_count;
    mgr->stats.capacity += count;
    return true;
}

kova_managed_ref_t kova_pool_mgr_alloc_raw(kova_pool_mgr_t* mgr) {
    kova_managed_ref_t ref = {NULL, 0};
    if (!mgr) return ref;
    kova_mem_lock_chunks();
    if (mgr->free_slots || add_slab(mgr)) {
        pool_slot_t* slot = mgr->free_slots;
        mgr->free_slots = slot->next_free;
        if (slot->generation) ++mgr->stats.total_reused;
        slot->generation = kova_mem_next_id();
        slot->live = true;
        ++mgr->stats.live_objects;
        size_t offset = SLAB_START + (size_t)(slot - slot->slab->slots) * mgr->stride;
        ref = (kova_managed_ref_t){(uint8_t*)slot->slab->entry->base + offset, slot->generation};
    }
    kova_mem_unlock_chunks();
    return ref;
}

static pool_slot_t* slab_slot(kova_pool_slab_t* slab, const void* ptr) {
    uintptr_t offset = (uintptr_t)ptr - (uintptr_t)slab->entry->base;
    if (offset < SLAB_START) return NULL;
    offset -= SLAB_START;
    size_t index = offset / slab->mgr->stride;
    if (index >= slab->mgr->slots_per_slab || offset % slab->mgr->stride) return NULL;
    return &slab->slots[index];
}

static pool_slot_t* live_pool_slot(const kova_pool_mgr_t* mgr, kova_managed_ref_t ref) {
    chunk_record_t* entry = kova_mem_find_chunk(kova_chunk_from_ptr(ref.ptr));
    if (!entry || entry->kind != CHUNK_SLAB || entry->slab->mgr != mgr) return NULL;
    pool_slot_t* slot = slab_slot(entry->slab, ref.ptr);
    return slot && slot->live && slot->generation == ref.generation ? slot : NULL;
}

bool kova_pool_mgr_free_raw(kova_pool_mgr_t* mgr, kova_managed_ref_t ref) {
    if (!mgr || !ref.ptr) return false;
    kova_mem_lock_chunks();
    pool_slot_t* slot = live_pool_slot(mgr, ref);
    bool freed = false;
    if (slot) {
        if (!slot->borrows) {
            if (kova_mem_sanitize_enabled()) memset(ref.ptr, KOVA_MEM_POISON_BYTE, mgr->stride);
            slot->live = false;
            slot->next_free = mgr->free_slots;
            mgr->free_slots = slot;
            --mgr->stats.live_objects;
            freed = true;
        }
    }
    kova_mem_unlock_chunks();
    return freed;
}

bool kova_pool_mgr_validate(const kova_pool_mgr_t* mgr, kova_managed_ref_t ref) {
    if (!mgr || !ref.ptr) return false;
    kova_mem_lock_chunks();
    bool valid = live_pool_slot(mgr, ref) != NULL;
    kova_mem_unlock_chunks();
    return valid;
}

kova_pool_mgr_stats_t kova_pool_mgr_stats(const kova_pool_mgr_t* mgr) {
    kova_pool_mgr_stats_t stats = {0};
    if (!mgr) return stats;
    kova_mem_lock_chunks();
    stats = mgr->stats;
    kova_mem_unlock_chunks();
    return stats;
}

bool kova_pool_mgr_destroy(kova_pool_mgr_t* mgr) {
    if (!mgr) return true;
    kova_mem_lock_chunks();
    if (mgr->stats.active_borrows) {
        kova_mem_unlock_chunks();
        return false;
    }
    while (mgr->slabs) {
        kova_pool_slab_t* slab = mgr->slabs;
        mgr->slabs = slab->next;
        kova_mem_release_chunk(slab->entry, false);
        free(slab);
    }
    kova_mem_unlock_chunks();
    free(mgr);
    return true;
}

static int8_t* borrow_slot(chunk_record_t* entry, const void* ptr, const uint64_t* generation,
                            bool ending, enum arena_state* state) {
    const kova_chunk_hdr_t* hdr = entry->base;
    if (entry->kind == CHUNK_SLAB) {
        pool_slot_t* slot = slab_slot(entry->slab, ptr);
        if (slot && slot->live && (!generation || slot->generation == *generation)) return &slot->borrows;
    } else if (kova_mem_is_arena_chunk(entry) && kova_mem_admit_arena_ref(entry, ptr, generation, ending, state)) {
        if (hdr->island_flags) {
            kova_mem_leave_arena(entry->arena, *state);
            return NULL;
        }
        if (!entry->legacy_borrows && !ending) {
            entry->legacy_borrows = calloc(KOVA_CHUNK_SIZE / ARENA_ALIGNMENT, sizeof(int8_t));
        }
        if (entry->legacy_borrows) {
            size_t index = ((uintptr_t)ptr - (uintptr_t)hdr) / ARENA_ALIGNMENT;
            return &entry->legacy_borrows[index];
        }
        kova_mem_leave_arena(entry->arena, *state);
    }
    return NULL;
}

static bool adjust_borrow(const void* ptr, const uint64_t* generation, bool write, bool ending) {
    if (!ptr) return false;
    kova_mem_lock_chunks();
    chunk_record_t* entry = kova_mem_find_chunk(kova_chunk_from_ptr(ptr));
    bool changed = false;
    enum arena_state state = ARENA_RETIRED_SHARED;
    int8_t* slot = entry ? borrow_slot(entry, ptr, generation, ending, &state) : NULL;
    if (slot) {
        kova_chunk_hdr_t* hdr = entry->base;
        int8_t count = *slot;
        changed = write ? count == (ending ? -1 : 0)
                        : (ending ? count > 0 : count >= 0 && count < INT8_MAX);
        if (changed) {
            int delta = ending ? -1 : 1;
            *slot = write ? (ending ? 0 : -1) : count + delta;
            hdr->active_borrows += delta;
            if (entry->kind == CHUNK_SLAB) {
                if (ending) --entry->slab->mgr->stats.active_borrows;
                else ++entry->slab->mgr->stats.active_borrows;
            } else {
                kova_mem_adjust_arena_borrows(entry, delta, state);
            }
        }
        if (state == ARENA_SHARED_BUSY) kova_mem_leave_arena(entry->arena, state);
    }
    kova_mem_unlock_chunks();
    return changed;
}

bool kova_borrow_read_begin(const void* ptr) { return adjust_borrow(ptr, NULL, false, false); }
void kova_borrow_read_end(const void* ptr) { adjust_borrow(ptr, NULL, false, true); }
bool kova_borrow_write_begin(const void* ptr) { return adjust_borrow(ptr, NULL, true, false); }
void kova_borrow_write_end(const void* ptr) { adjust_borrow(ptr, NULL, true, true); }

bool kova_borrow_read_begin_ref(kova_managed_ref_t ref) {
    return adjust_borrow(ref.ptr, &ref.generation, false, false);
}

bool kova_borrow_write_begin_ref(kova_managed_ref_t ref) {
    return adjust_borrow(ref.ptr, &ref.generation, true, false);
}

static bool is_pow2(size_t x) { return x > 0 && (x & (x - 1)) == 0; }

static void* sys_alloc_fn(void* ctx, kova_layout_t layout, kova_alloc_err_t* err) {
    (void)ctx;
    if (layout.size == 0 || !is_pow2(layout.align)) {
        if (err) *err = KOVA_ALLOC_INVALID_LAYOUT;
        return NULL;
    }
    size_t align = layout.align < sizeof(void*) ? sizeof(void*) : layout.align;
    if (layout.size > SIZE_MAX - (align - 1)) {
        if (err) *err = KOVA_ALLOC_OOM;
        return NULL;
    }
    size_t sz = (layout.size + align - 1) & ~(align - 1);
    void* p = kova_aligned_alloc(align, sz);
    if (!p) {
        if (err) *err = KOVA_ALLOC_OOM;
        return NULL;
    }
    if (err) *err = KOVA_ALLOC_OK;
    return p;
}

static bool sys_try_resize_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size) {
    (void)ctx; (void)align;
    // In-place shrink always succeeds without moving
    return ptr != NULL && new_size <= old_size;
}

static void* sys_realloc_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size, kova_alloc_err_t* err) {
    if (new_size == 0) {
        kova_aligned_free(ptr);
        if (err) *err = KOVA_ALLOC_OK;
        return NULL;
    }
    void* np = sys_alloc_fn(ctx, (kova_layout_t){new_size, align}, err);
    if (!np) return NULL;
    if (ptr) {
        size_t copy_n = old_size < new_size ? old_size : new_size;
        memcpy(np, ptr, copy_n);
        kova_aligned_free(ptr);
    }
    return np;
}

static void sys_free_fn(void* ctx, void* ptr, size_t size, size_t align) {
    (void)ctx; (void)size; (void)align;
    kova_aligned_free(ptr);
}

kova_allocator_t kova_system_allocator(void) {
    kova_allocator_t a = {NULL, sys_alloc_fn, sys_try_resize_fn, sys_realloc_fn, sys_free_fn};
    return a;
}

void kova_fixed_buf_alloc_init(kova_fixed_buf_alloc_t* fba, uint8_t* buf, size_t cap) {
    fba->buf = buf;
    fba->cap = cap;
    fba->offset = 0;
}

void kova_fixed_buf_alloc_reset(kova_fixed_buf_alloc_t* fba) { fba->offset = 0; }

static void* fba_alloc_fn(void* ctx, kova_layout_t layout, kova_alloc_err_t* err) {
    kova_fixed_buf_alloc_t* fba = (kova_fixed_buf_alloc_t*)ctx;
    if (!fba || !fba->buf || layout.size == 0 || !is_pow2(layout.align)) {
        if (err) *err = KOVA_ALLOC_INVALID_LAYOUT;
        return NULL;
    }
    size_t offset = fba->offset;
    uintptr_t address = (uintptr_t)fba->buf + offset;
    size_t padding = (size_t)(0 - address) & (layout.align - 1);
    if (offset > fba->cap || padding > fba->cap - offset ||
        layout.size > fba->cap - offset - padding) {
        if (err) *err = KOVA_ALLOC_OOM;
        return NULL;
    }
    size_t aligned_off = offset + padding;
    fba->offset = aligned_off + layout.size;
    if (err) *err = KOVA_ALLOC_OK;
    return fba->buf + aligned_off;
}

static bool fba_try_resize_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size) {
    (void)ctx; (void)align;
    return ptr != NULL && new_size <= old_size;
}

static void* fba_realloc_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size, kova_alloc_err_t* err) {
    void* np = fba_alloc_fn(ctx, (kova_layout_t){new_size, align}, err);
    if (!np) return NULL;
    if (ptr && old_size > 0) memcpy(np, ptr, old_size < new_size ? old_size : new_size);
    return np;
}

static void fba_free_fn(void* ctx, void* ptr, size_t size, size_t align) {
    (void)ctx; (void)ptr; (void)size; (void)align;
}

kova_allocator_t kova_fixed_buf_allocator(kova_fixed_buf_alloc_t* fba) {
    kova_allocator_t a = {fba, fba_alloc_fn, fba_try_resize_fn, fba_realloc_fn, fba_free_fn};
    return a;
}

void kova_fault_alloc_init(kova_fault_alloc_t* fa, kova_allocator_t inner, size_t fail_after_allocs, size_t max_bytes) {
    memset(fa, 0, sizeof(*fa));
    fa->inner = inner;
    fa->fail_after_allocs = fail_after_allocs;
    fa->max_bytes = max_bytes;
    fa->fail_enabled = true;
}

static void* fault_alloc_fn(void* ctx, kova_layout_t layout, kova_alloc_err_t* err) {
    kova_fault_alloc_t* fa = (kova_fault_alloc_t*)ctx;
    if (fa->fail_enabled &&
        (fa->alloc_count >= fa->fail_after_allocs ||
         (fa->max_bytes > 0 && fa->used_bytes + layout.size > fa->max_bytes))) {
        fa->injected_failures++;
        if (err) *err = KOVA_ALLOC_OOM;
        return NULL;
    }
    void* p = fa->inner.alloc(fa->inner.ctx, layout, err);
    if (p) {
        fa->alloc_count++;
        fa->used_bytes += layout.size;
    }
    return p;
}

static bool fault_try_resize_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size) {
    kova_fault_alloc_t* fa = (kova_fault_alloc_t*)ctx;
    return fa->inner.try_resize(fa->inner.ctx, ptr, old_size, align, new_size);
}

static void* fault_realloc_fn(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size, kova_alloc_err_t* err) {
    kova_fault_alloc_t* fa = (kova_fault_alloc_t*)ctx;
    if (fa->fail_enabled &&
        (fa->alloc_count >= fa->fail_after_allocs ||
         (fa->max_bytes > 0 && fa->used_bytes + new_size > fa->max_bytes))) {
        fa->injected_failures++;
        if (err) *err = KOVA_ALLOC_OOM;
        return NULL;
    }
    void* p = fa->inner.realloc(fa->inner.ctx, ptr, old_size, align, new_size, err);
    if (p) {
        fa->alloc_count++;
        if (new_size > old_size) fa->used_bytes += (new_size - old_size);
    }
    return p;
}

static void fault_free_fn(void* ctx, void* ptr, size_t size, size_t align) {
    kova_fault_alloc_t* fa = (kova_fault_alloc_t*)ctx;
    if (ptr && fa->used_bytes >= size) fa->used_bytes -= size;
    fa->inner.free(fa->inner.ctx, ptr, size, align);
}

kova_allocator_t kova_fault_allocator(kova_fault_alloc_t* fa) {
    kova_allocator_t a = {fa, fault_alloc_fn, fault_try_resize_fn, fault_realloc_fn, fault_free_fn};
    return a;
}
