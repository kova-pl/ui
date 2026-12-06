#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tier 4 stackless execution uses LLVM switched-resume coroutines. The
 * per-task segmented bump slab is independent of the scheduler. */
#define KOVA_ASYNC_FRAME_INITIAL (512u)
#define KOVA_ASYNC_FRAME_LIMIT (512u * 1024u)
#define KOVA_SL_PENDING 1

/* Logical async backtrace record. The coroutine frame owns one of
 * these; CoroSplit promotes it into the coroutine frame automatically. */
typedef struct kova_async_frame_hdr {
    struct kova_async_frame_hdr* parent;
    const char* fn_name;
    uint32_t suspend_point;
    uint32_t frame_size;
} kova_async_frame_hdr_t;

typedef struct kova_async_slab_chunk {
    struct kova_async_slab_chunk* prev;
    size_t capacity;
    size_t used;
} kova_async_slab_chunk_t;

typedef struct kova_async_slab {
    kova_async_slab_chunk_t* current;
    size_t limit;
    size_t live;
    size_t peak;
} kova_async_slab_t;

typedef struct kova_sl_sched kova_sl_sched_t;

/* LLVM switched-resume ABI: the entry returns the coroutine handle. The first
 * two words of that handle are { resume, destroy }. */
typedef void* (*kova_sl_entry_fn_t)(void* arg);
typedef void (*kova_sl_resume_fn_t)(void* handle);
typedef void (*kova_sl_destroy_fn_t)(void* handle);

typedef struct kova_sl_stats {
    int64_t spawned;
    int64_t completed;
    int64_t active;
    int64_t suspends;
    int64_t frame_bytes_live;
    int64_t frame_bytes_peak;
    int64_t stackful_fallbacks;
} kova_sl_stats_t;

/* Per-task segmented bump slab. Initial chunk 512 B, then 1 KiB, 2 KiB, ...
 * up to the configured limit. Alloc/free are O(1) bump operations. */
void kova_async_slab_init(kova_async_slab_t* slab, size_t limit);
void kova_async_slab_destroy(kova_async_slab_t* slab);
void* kova_async_slab_alloc(kova_async_slab_t* slab, size_t bytes);
void kova_async_slab_free(kova_async_slab_t* slab, void* ptr, size_t bytes);

/* Current-task frame allocation. Falls back to malloc/free outside a
 * stackless task so generated code can be linked in either mode. */
void* kova_async_frame_alloc(size_t bytes);
void kova_async_frame_free(void* ptr, size_t bytes);

void kova_async_frame_push(kova_async_frame_hdr_t* hdr, const char* fn_name, uint32_t frame_size);
void kova_async_frame_set_point(kova_async_frame_hdr_t* hdr, uint32_t point);
void kova_async_frame_pop(kova_async_frame_hdr_t* hdr);
/* Formats "leaf@suspend#2 -> mid@suspend#1 -> root" and returns the length. */
size_t kova_async_backtrace_format(char* out, size_t capacity);

#if defined(__wasm__) && defined(KOVA_RT_WASM_INTERNAL)
/* Transfer the current backtrace chain at a host suspension boundary. */
kova_async_frame_hdr_t* kova_wasm_swap_frame_head(kova_async_frame_hdr_t* head);
#endif

#if !defined(__wasm__)
/* Stackless scheduler. Isolated mode runs detached OS worker threads; local
 * mode is driven only by the creating thread through wait_idle/destroy. */
kova_sl_sched_t* kova_sl_sched_create(size_t num_workers, size_t max_tasks);
kova_sl_sched_t* kova_sl_sched_create_local(size_t max_tasks);
void kova_sl_sched_destroy(kova_sl_sched_t* sched);
int32_t kova_sl_sched_spawn(kova_sl_sched_t* sched, kova_sl_entry_fn_t entry, void* arg);
/* Zero max_tasks means unlimited. A zero deadline waits indefinitely. */
int32_t kova_sl_sched_wait_idle(kova_sl_sched_t* sched, int64_t deadline_ns);
kova_sl_stats_t kova_sl_sched_stats(kova_sl_sched_t* sched);

/* Primitive stackless suspension operations, called from lowered functions. */
int32_t kova_sl_yield_arm(void);
int32_t kova_sl_sleep_try(int64_t ns);
int32_t kova_sl_sleep_arm(int64_t ns);
int32_t kova_sl_chan_recv_try(int64_t channel, int64_t slot);
int32_t kova_sl_chan_recv_arm(int64_t channel, int64_t slot);
int32_t kova_sl_chan_send_try(int64_t channel, int64_t value);
int32_t kova_sl_chan_send_arm(int64_t channel, int64_t value);
int64_t kova_sl_last_status(void);
#endif

/* Switched-resume stepping helpers. step returns non-zero while the coroutine
 * is still suspended; destroy runs the coroutine cleanup/free path. */
int32_t kova_sl_coro_step(void* handle);
void kova_sl_coro_destroy(void* handle);

kova_sl_stats_t kova_sl_global_stats(void);
void kova_sl_record_stackful_fallback(void);

#ifdef __cplusplus
}
#endif
