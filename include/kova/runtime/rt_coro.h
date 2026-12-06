#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kova/runtime/rt_sync.h"

#include "kova/runtime/rt_obs_stub.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_CORO_STACK_SIZE (512ULL * 1024ULL)
#define KOVA_CORO_GUARD_SIZE 4096ULL
#define KOVA_CORO_SLAB_SIZE (4ULL * 1024ULL * 1024ULL)
#define KOVA_CORO_SLAB_SMALL_STACK_SIZE (16ULL * 1024ULL)
#define KOVA_CORO_SLAB_DEFAULT_STACK_SIZE (32ULL * 1024ULL)

/* Select 16 KiB or 32 KiB for newly created schedulers and legacy task
 * batches. Zero restores the environment default (KOVA_STACK_SLAB=1
 * selects 32 KiB). Returns false for unsupported sizes or backends. */
bool kova_coro_set_slab_stack_size(size_t bytes);

/* The bound is zero on a native stack or an OS-managed fiber. Call the
 * prologue check before allocating or touching a frame on a coroutine stack. */
uintptr_t kova_coro_current_stack_limit(void);
void kova_coro_stack_check(size_t frame_bytes);

/* Run a synchronous C callback on this thread's native stack. The callback
 * must return normally and may call systemstack recursively. It may not
 * suspend the requesting coroutine or unwind across the call boundary. */
void* kova_systemstack_call(void* (*fn)(void*), void* arg);

typedef struct kova_coro_slab_pool kova_coro_slab_pool_t;
typedef struct {
    size_t stack_size;
    size_t slab_count;
    size_t vma_count;       /* Slab mappings owned by this pool. The OS may merge adjacent VMAs. */
    size_t active_stacks;
    size_t idle_slabs;
    uint64_t reclaimed_slabs;
} kova_coro_slab_stats_t;

typedef enum {
    KOVA_CONC_LOCAL = 0,
    KOVA_CONC_ISOLATED = 1,
    KOVA_CONC_SHARED_SYNC = 2,
} kova_conc_mode_t;

typedef enum {
    KOVA_SPAWN_OK = 0,
    KOVA_SPAWN_OVERLOADED = 1,
    KOVA_SPAWN_SHUTTING_DOWN = 2,
} kova_spawn_err_t;

typedef void (*kova_coro_fn_t)(void* arg);

typedef struct kova_coro_ctx {
#if defined(_WIN32)
    void* fiber;
#elif defined(__aarch64__) || defined(__arm64__)
    void* x19;
    void* x20;
    void* x21;
    void* x22;
    void* x23;
    void* x24;
    void* x25;
    void* x26;
    void* x27;
    void* x28;
    void* fp;
    void* lr;
    void* sp;
    uint64_t d8;
    uint64_t d9;
    uint64_t d10;
    uint64_t d11;
    uint64_t d12;
    uint64_t d13;
    uint64_t d14;
    uint64_t d15;
#else
    void* rsp;
    void* rbx;
    void* rbp;
    void* r12;
    void* r13;
    void* r14;
    void* r15;
#endif
} kova_coro_ctx_t;

typedef struct kova_coro {
    kova_coro_ctx_t ctx;
    void* stack_base;      // mmap base (first 4KB is PROT_NONE guard page)
    size_t stack_size;
    kova_coro_fn_t fn;
    void* arg;
    bool finished;
} kova_coro_t;

typedef struct {
    kova_conc_mode_t mode;
    size_t max_tasks;
    size_t active_tasks;
    bool shutting_down;
    kova_coro_t* queue[256];
    size_t q_head;
    size_t q_tail;
    size_t q_count;
    struct kova_stack_pool* stack_pool;
} kova_task_mgr_t;

void kova_task_mgr_init(kova_task_mgr_t* mgr, kova_conc_mode_t mode, size_t max_tasks);
kova_spawn_err_t kova_task_mgr_spawn(kova_task_mgr_t* mgr, kova_coro_fn_t fn, void* arg);
void kova_task_mgr_run_all(kova_task_mgr_t* mgr);
void kova_task_mgr_shutdown(kova_task_mgr_t* mgr);
void kova_coro_yield(void);

// Bounded Channel[i64]
typedef struct {
    int64_t* buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
} kova_chan_i64_t;

void kova_chan_i64_init(kova_chan_i64_t* ch, size_t cap);
void kova_chan_i64_free(kova_chan_i64_t* ch);
bool kova_chan_i64_try_send(kova_chan_i64_t* ch, int64_t val);
bool kova_chan_i64_try_recv(kova_chan_i64_t* ch, int64_t* out);


// TaskStats observability snapshot
typedef struct {
    uint64_t spawned_total;
    uint64_t completed_total;
    size_t active_tasks;
    uint64_t steal_count;
} kova_task_stats_t;

kova_task_stats_t kova_task_mgr_stats(const kova_task_mgr_t* mgr);

/* The legacy rt_sync.h waker has a separate callback-based representation.
 * A carrier waker owns a reference to one wait episode. Retain before copying
 * it to another owner. Disarm on the waiting execution, then release the
 * caller's reference. Foreign owners may wake and release it even after exit. */
typedef struct kova_wake_target kova_wake_target_t;
typedef struct kova_carrier_wake_ops kova_wake_ops_t;
typedef struct {
    kova_wake_target_t* target;
    const kova_wake_ops_t* ops;
} kova_carrier_waker_t;

kova_carrier_waker_t kova_coro_arm_waker(void);
bool kova_coro_park_with_waker(kova_carrier_waker_t waker, uint64_t deadline_ns);
void kova_coro_disarm_waker(kova_carrier_waker_t waker);
void kova_waker_retain(kova_carrier_waker_t waker);
void kova_waker_release(kova_carrier_waker_t waker);
void kova_waker_wake(kova_carrier_waker_t waker);

typedef struct kova_exec_rec kova_exec_rec_t;

/* The borrowed current execution is NULL on a raw OS thread. Callers that
 * cancel from another thread must keep the execution alive until the call
 * returns. Cancellation is permanent and wakes interruptible waits. */
kova_exec_rec_t* kova_task_current_exec(void);
bool kova_task_is_canceled(void);
void kova_task_cancel_current(void);
void kova_task_cancel_exec(kova_exec_rec_t* exec);

/* The timeout is relative. Nested shields can only shorten the deadline.
 * Leave in LIFO order using the value returned by enter. */
uint64_t kova_cancel_shield_enter(uint64_t timeout_ns);
void kova_cancel_shield_leave(uint64_t prev_deadline_ns);

/* The caller must retire its wait registration before releasing its storage
 * after a false return. Use the transport park for mandatory drains. */
bool kova_coro_park_interruptible(kova_carrier_waker_t waker, uint64_t deadline_ns);

typedef struct {
    uint64_t total_allocated;   /* Cumulative mappings or Fiber handles created. */
    uint64_t pool_reused;
    size_t live_stacks;        /* Checked out by active tasks, including parked tasks. */
    size_t cached_stacks;
    /* Tier 2 below-SP physical-page reclaim. */
    uint64_t reclaimed_pages;
    /* Tier 3 home-worker fixed-VA stack freeze/thaw. */
    uint64_t freeze_count;
    uint64_t thaw_count;
    size_t frozen_live;
    size_t frozen_bytes_live;
    size_t frozen_bytes_peak;
    uint64_t pin_promotions;
} kova_stack_stats_t;

typedef struct kova_ws_sched kova_ws_sched_t;
typedef struct kova_local_sched kova_local_sched_t;
typedef struct kova_os_sched kova_os_sched_t;

#define KOVA_OBS_CURSOR_SLOTS 64u
#define KOVA_OBS_ASYNC_SITES 4u

enum {
    KOVA_OBS_ENTITY_TASK = 1,
    KOVA_OBS_WAIT_READY = 0,
    KOVA_OBS_WAIT_RUNNING = 1,
    KOVA_OBS_WAIT_PARKED = 2,
    KOVA_OBS_WAIT_LOCK = 3,
    KOVA_OBS_WAIT_IO = 4,
    KOVA_OBS_WAIT_TASK = 5,
};

typedef struct kova_sched_obs_worker kova_sched_obs_worker_t;
typedef struct {
    uint64_t running_since_mono_ns;
    uint32_t last_site_id;
    uint32_t ack_epoch;
    bool in_systemstack;
    bool stale;
    uint64_t missed_slots; /* Cumulative task registrations missed on this shard. */
} kova_sched_obs_summary_t;

typedef struct {
    uint32_t epoch;
    uint32_t slots_scanned;
    size_t count;
    bool complete;
} kova_sched_obs_page_t;

/* Scheduler lifetime rules also apply to these handles. One control reader
 * per worker. Epochs increase strictly, with zero reserved for disabled.
 * Start a new query only after the old one is complete or abandoned. */
kova_sched_obs_worker_t* kova_ws_sched_obs_worker(kova_ws_sched_t* sched, size_t index);
kova_sched_obs_worker_t* kova_local_sched_obs_worker(kova_local_sched_t* sched);
bool kova_ws_sched_obs_query(kova_ws_sched_t* sched, uint32_t epoch);
bool kova_local_sched_obs_query(kova_local_sched_t* sched, uint32_t epoch);
kova_sched_obs_summary_t kova_sched_obs_summary(const kova_sched_obs_worker_t* worker,
                                               uint32_t epoch, uint64_t deadline_ns,
                                               uint64_t now_ns);
/* Owner scheduler boundary only. Epoch zero in the result means no work
 * was done. A continuation is implicit in the worker's cursor. */
kova_sched_obs_page_t kova_sched_obs_cursor_tick(kova_sched_obs_worker_t* worker,
                                                size_t max_slots, kova_obs_entity_snap_t* out,
                                                size_t out_cap);
/* Copies the published page into caller storage. An undersized buffer leaves
 * the page published. A drained page lets the worker scan its next batch. */
bool kova_sched_obs_poll(kova_sched_obs_worker_t* worker, kova_sched_obs_page_t* page,
                         kova_obs_entity_snap_t* out, size_t out_cap);
/* kova_obs_config_t.snapshot adapter. The context is a kova_ws_sched_t*. */
kova_obs_status_t kova_ws_sched_obs_snapshot(void* ctx, uint16_t opcode, uint64_t entity_or_tag,
    uint32_t generation, const uint8_t build_id[KOVA_OBS_BUILD_ID_BYTES], uint8_t* out, uint32_t* length);

struct kova_async_frame_hdr;
/* Current task only. The frame chain must be alive on this thread for this
 * call. Only suspend_point values are retained, including across freeze. */
void kova_sched_obs_note_wait(uint16_t wait_kind, uint64_t wait_target_id,
                              uint32_t wait_target_gen, uint32_t last_site_id,
                              uint64_t request_tag, const struct kova_async_frame_hdr* frame);
/* Bracket a native-stack callback using this wrapper when publishing
 * systemstack activity for stalled-worker reports. */
void* kova_sched_obs_systemstack_call(void* (*fn)(void*), void* arg);

typedef struct {
    uint64_t dispatch_count;
    uint64_t idle_wait_count;
    bool sleeping;
} kova_ws_worker_stats_t;

/* Zero max_tasks means unlimited. Zero num_workers selects the host default
 * (at least two). Waits use an absolute monotonic deadline, or zero to wait
 * indefinitely. Active tasks include parked tasks. A worker cannot wait for
 * its own manager to drain. Destruction closes admission and drains; owners
 * must serialize destruction with external API calls, including other waits.
 * Retained wakers can still deliver wakes while destruction drains tasks. */
kova_ws_sched_t* kova_ws_sched_create(size_t num_workers, size_t max_tasks);
kova_spawn_err_t kova_ws_sched_spawn(kova_ws_sched_t* sched, kova_coro_fn_t fn, void* arg);
bool kova_ws_sched_wait_idle(kova_ws_sched_t* sched, uint64_t deadline_ns);
void kova_ws_sched_destroy(kova_ws_sched_t* sched);
kova_task_stats_t kova_ws_sched_stats(kova_ws_sched_t* sched);
kova_stack_stats_t kova_ws_sched_stack_stats(kova_ws_sched_t* sched);
kova_coro_slab_stats_t kova_ws_sched_slab_stats(kova_ws_sched_t* sched);
size_t kova_ws_sched_num_workers(const kova_ws_sched_t* sched);
bool kova_ws_sched_worker_stats(kova_ws_sched_t* sched, size_t index, kova_ws_worker_stats_t* out);
/* Tier 3 opt-in: a worker lazily reserves one fixed-VA execution stack and
 * freezes parked tasks' live slices into heap buffers so the stack can serve
 * the next task. The default is off, and the feature is disabled on fibers
 * and sanitizer builds. */
void kova_ws_sched_set_freeze(kova_ws_sched_t* sched, bool enabled);
/* Drop cached stack mappings and their physical pages. Returns the number of
 * cached stacks that were reclaimed. */
size_t kova_ws_sched_reclaim_idle_stacks(kova_ws_sched_t* sched);

/* Local tasks run only when the creating OS thread calls wait_idle or
 * destroy. Foreign threads may spawn and wake tasks. Only the owner can
 * call wait_idle or destroy, and neither may be called from one of its tasks. */
kova_local_sched_t* kova_local_sched_create(size_t max_tasks);
kova_spawn_err_t kova_local_sched_spawn(kova_local_sched_t* sched, kova_coro_fn_t fn, void* arg);
bool kova_local_sched_wait_idle(kova_local_sched_t* sched, uint64_t deadline_ns);
void kova_local_sched_destroy(kova_local_sched_t* sched);
kova_task_stats_t kova_local_sched_stats(kova_local_sched_t* sched);
kova_stack_stats_t kova_local_sched_stack_stats(kova_local_sched_t* sched);
kova_coro_slab_stats_t kova_local_sched_slab_stats(kova_local_sched_t* sched);
size_t kova_local_sched_reclaim_idle_stacks(kova_local_sched_t* sched);
void kova_local_sched_set_freeze(kova_local_sched_t* sched, bool enabled);

kova_os_sched_t* kova_os_sched_create(size_t max_tasks);
kova_spawn_err_t kova_os_sched_spawn(kova_os_sched_t* sched, kova_coro_fn_t fn, void* arg);
bool kova_os_sched_wait_idle(kova_os_sched_t* sched, uint64_t deadline_ns);
void kova_os_sched_destroy(kova_os_sched_t* sched);
kova_task_stats_t kova_os_sched_stats(kova_os_sched_t* sched);

// Atomic[i64] with explicit memory ordering
typedef enum {
    KOVA_MEM_RELAXED = 0,
    KOVA_MEM_ACQUIRE = 1,
    KOVA_MEM_RELEASE = 2,
    KOVA_MEM_ACQ_REL = 3,
    KOVA_MEM_SEQ_CST = 4,
} kova_mem_order_t;

typedef struct {
    int64_t value;
} kova_atomic_i64_t;

int64_t kova_atomic_i64_load(const kova_atomic_i64_t* a, kova_mem_order_t order);
void kova_atomic_i64_store(kova_atomic_i64_t* a, int64_t val, kova_mem_order_t order);
int64_t kova_atomic_i64_fetch_add(kova_atomic_i64_t* a, int64_t delta, kova_mem_order_t order);
bool kova_atomic_i64_cas(kova_atomic_i64_t* a, int64_t* expected, int64_t desired, kova_mem_order_t order);

#ifdef __cplusplus
}
#endif
