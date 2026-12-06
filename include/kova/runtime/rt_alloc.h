#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KOVA_ALLOC_OK = 0,
    KOVA_ALLOC_OOM = 1,
    KOVA_ALLOC_INVALID_LAYOUT = 2,
} kova_alloc_err_t;

typedef struct {
    size_t size;
    size_t align;
} kova_layout_t;

// Byte-level std.alloc.Allocator vtable interface
typedef struct kova_allocator {
    void* ctx;
    void* (*alloc)(void* ctx, kova_layout_t layout, kova_alloc_err_t* err);
    bool (*try_resize)(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size);
    void* (*realloc)(void* ctx, void* ptr, size_t old_size, size_t align, size_t new_size, kova_alloc_err_t* err);
    void (*free)(void* ctx, void* ptr, size_t size, size_t align);
} kova_allocator_t;

// System / Mimalloc-compatible default byte allocator
kova_allocator_t kova_system_allocator(void);

// FixedBufferAllocator: zero-heap linear allocator over a caller-provided stack buffer (@no_alloc)
typedef struct {
    uint8_t* buf;
    size_t cap;
    size_t offset;
} kova_fixed_buf_alloc_t;

void kova_fixed_buf_alloc_init(kova_fixed_buf_alloc_t* fba, uint8_t* buf, size_t cap);
void kova_fixed_buf_alloc_reset(kova_fixed_buf_alloc_t* fba);
kova_allocator_t kova_fixed_buf_allocator(kova_fixed_buf_alloc_t* fba);

// FaultInjectAllocator: deterministic OOM fault injection for `kova test`
typedef struct {
    kova_allocator_t inner;
    size_t fail_after_allocs;  // 0 = fail immediately on next alloc if enabled
    size_t alloc_count;
    size_t max_bytes;          // 0 = unlimited
    size_t used_bytes;
    bool fail_enabled;
    size_t injected_failures;
} kova_fault_alloc_t;

void kova_fault_alloc_init(kova_fault_alloc_t* fa, kova_allocator_t inner, size_t fail_after_allocs, size_t max_bytes);
kova_allocator_t kova_fault_allocator(kova_fault_alloc_t* fa);

// 64KB aligned PageAllocator / ChunkPool with MADV_FREE release & freeze_chunk isolation
#define KOVA_CHUNK_POOL_CAP 64
#define KOVA_CHUNK_POOL_RECLAIM_WATERMARK 16

struct kova_chunk_record;

typedef struct {
    void* free_chunks[KOVA_CHUNK_POOL_CAP];
    size_t free_count;
    void* frozen_chunks[KOVA_CHUNK_POOL_CAP];
    size_t frozen_count;
    uint64_t total_allocated;
    uint64_t total_reused;
    uint64_t total_frozen;
    /* Runtime-private ownership and accounting. Use the snapshot for reads
     * concurrent with pool operations. */
    struct kova_chunk_record* owned_chunks;
    size_t checked_out;
    uint64_t lazy_reclaims;
    bool closed;
} kova_chunk_pool_t;

typedef struct {
    size_t checked_out;
    size_t cached_chunks;
    size_t frozen_chunks;
    uint64_t total_allocated;
    uint64_t total_reused;
    uint64_t lazy_reclaims;
} kova_chunk_pool_stats_t;

void kova_chunk_pool_init(kova_chunk_pool_t* pool);
void* kova_chunk_pool_acquire_64k(kova_chunk_pool_t* pool);
void kova_chunk_pool_release_64k(kova_chunk_pool_t* pool, void* chunk, bool madv_free);
/* Freeze while holding the lease. Returning a frozen lease keeps it isolated
 * until pool destruction, even when the cache and legacy frozen array fill. */
void kova_chunk_pool_freeze_64k(kova_chunk_pool_t* pool, void* chunk);
bool kova_chunk_pool_is_frozen(const kova_chunk_pool_t* pool, const void* chunk);
kova_chunk_pool_stats_t kova_chunk_pool_stats(const kova_chunk_pool_t* pool);
kova_chunk_pool_stats_t kova_global_chunk_pool_stats(void);
/* Close the pool and release its cache. Keep the pool storage alive through
 * outstanding normal returns. Outstanding frozen leases remain mapped. */
void kova_chunk_pool_destroy(kova_chunk_pool_t* pool);

#ifdef __cplusplus
}
#endif
