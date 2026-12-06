#pragma once

/* Private C11 contract shared by the runtime modules. Keep platform and
 * scheduler representations out of the compiler-facing ABI. */
#include "kova/runtime/rt_coro.h"
#include "kova/runtime/rt_core.h"
#include "kova/runtime/rt_mem.h"
#include "kova/runtime/rt_sim.h"

#if defined(__cplusplus)
#include <atomic>
#else
#include <stdatomic.h>
#endif

#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <fenv.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
typedef CRITICAL_SECTION kova_os_mutex_t;
typedef CONDITION_VARIABLE kova_os_cond_t;
typedef HANDLE kova_os_thread_t;
typedef DWORD kova_os_thread_id_t;
#else
typedef pthread_mutex_t kova_os_mutex_t;
typedef pthread_cond_t kova_os_cond_t;
typedef pthread_t kova_os_thread_t;
typedef pthread_t kova_os_thread_id_t;
#endif

/* Wait-operation gates are held only for short, non-blocking state changes.
 * A TTAS spin gate avoids a per-wait mutex lifecycle while preserving the
 * single-winner transition from PENDING to a terminal outcome. */
#if defined(__cplusplus)
typedef struct {
    std::atomic<uint32_t> state;
} kova_wait_gate_t;
typedef std::atomic<uint8_t> kova_wait_done_t;
#else
typedef struct {
    _Atomic uint32_t state;
} kova_wait_gate_t;
typedef _Atomic uint8_t kova_wait_done_t;
#endif

static inline void kova_wait_spin_pause(void) {
#if defined(_WIN32)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

static inline void kova_wait_spin_yield(void) {
#if defined(_WIN32)
    SwitchToThread();
#else
    sched_yield();
#endif
}

static inline void kova_wait_gate_init(kova_wait_gate_t* gate) {
#if defined(__cplusplus)
    gate->state.store(0, std::memory_order_relaxed);
#else
    atomic_store_explicit(&gate->state, 0, memory_order_relaxed);
#endif
}

static inline void kova_wait_gate_destroy(kova_wait_gate_t* gate) {
#if defined(__cplusplus)
    gate->state.store(0, std::memory_order_relaxed);
#else
    atomic_store_explicit(&gate->state, 0, memory_order_relaxed);
#endif
}

static inline bool kova_wait_gate_trylock(kova_wait_gate_t* gate) {
#if defined(__cplusplus)
    uint32_t expected = 0;
    return gate->state.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                               std::memory_order_relaxed);
#else
    uint32_t expected = 0;
    return atomic_compare_exchange_strong_explicit(&gate->state, &expected, 1,
                                                   memory_order_acquire, memory_order_relaxed);
#endif
}

static inline void kova_wait_gate_lock(kova_wait_gate_t* gate) {
    unsigned spins = 0;
    while (!kova_wait_gate_trylock(gate)) {
#if defined(__cplusplus)
        while (gate->state.load(std::memory_order_relaxed)) {
#else
        while (atomic_load_explicit(&gate->state, memory_order_relaxed)) {
#endif
            if (spins < 64) {
                kova_wait_spin_pause();
                ++spins;
            } else {
                kova_wait_spin_yield();
                spins = 0;
            }
        }
    }
}

static inline void kova_wait_gate_unlock(kova_wait_gate_t* gate) {
#if defined(__cplusplus)
    gate->state.store(0, std::memory_order_release);
#else
    atomic_store_explicit(&gate->state, 0, memory_order_release);
#endif
}

#if defined(_MSC_VER) && !defined(__clang__)
#define KOVA_THREAD_LOCAL __declspec(thread)
#elif defined(__cplusplus)
#define KOVA_THREAD_LOCAL thread_local
#else
#define KOVA_THREAD_LOCAL _Thread_local
#endif

/* Copying a live stack slice is incompatible with fiber-backed coroutines and
 * with sanitizer fiber bookkeeping. Both paths keep the feature compiled but
 * permanently disabled, with zero added latency on the hot path. */
#if defined(_WIN32)
#define KOVA_CORO_FREEZE_SUPPORTED 0
#elif defined(__SANITIZE_ADDRESS__)
#define KOVA_CORO_FREEZE_SUPPORTED 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define KOVA_CORO_FREEZE_SUPPORTED 0
#else
#define KOVA_CORO_FREEZE_SUPPORTED 1
#endif
#else
#define KOVA_CORO_FREEZE_SUPPORTED 1
#endif

typedef void (*kova_os_thread_fn_t)(void* arg);
bool kova_os_mutex_init(kova_os_mutex_t* mutex);
void kova_os_mutex_destroy(kova_os_mutex_t* mutex);
void kova_os_mutex_lock(kova_os_mutex_t* mutex);
void kova_os_mutex_unlock(kova_os_mutex_t* mutex);
bool kova_os_mutex_trylock(kova_os_mutex_t* mutex);
bool kova_os_cond_init(kova_os_cond_t* cond);
void kova_os_cond_destroy(kova_os_cond_t* cond);
void kova_os_cond_signal(kova_os_cond_t* cond);
void kova_os_cond_broadcast(kova_os_cond_t* cond);
/* Absolute monotonic deadline, with zero meaning indefinite. As with any
 * condition variable, callers must recheck their predicate under mutex.
 * Returns false on timeout, with the mutex held in either case. */
bool kova_os_cond_wait(kova_os_cond_t* cond, kova_os_mutex_t* mutex, uint64_t deadline_ns);
bool kova_os_thread_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg);
bool kova_os_worker_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg);
void kova_os_thread_join(kova_os_thread_t thread);
void kova_os_thread_detach(kova_os_thread_t thread);
kova_os_thread_id_t kova_os_thread_id(void);
bool kova_os_thread_is_current(kova_os_thread_id_t thread);
uint64_t kova_monotonic_now_ns(void);

#if !defined(_WIN32)
/* Compare an open file with the current directory entry without following links. */
bool kova_osfs_same_file_entry(int file, int parent, const char* name);
#endif

struct kova_cancel_state;

typedef struct kova_context_frame {
    int shared_write_lock_depth;
    kova_domain_t* domain;
    kova_chunk_mgr_t* mem_mgr;
    struct kova_cancel_state* cancel_state;
    uint64_t deadline_ns;
} kova_context_frame_t;

/* The old push ABI has no caller-provided storage. Reserve its original
 * capacities with the execution, and use stack nodes for the new ABI. */
#define KOVA_SCOPE_MEM_MAX 128
#define KOVA_SCOPE_CTX_MAX 256
#define KOVA_ERR_MGR_MAX 32

typedef struct {
    kova_evidence_frame_t frame;
    kova_cleanup_node_t cleanup;
} kova_evidence_binding_t;

typedef struct {
    kova_evidence_binding_t binding;
    kova_ctx_evidence_t entry;
} kova_legacy_ctx_evidence_t;

typedef struct {
    kova_evidence_binding_t binding;
    kova_error_manager_t manager;
    kova_trap_handler_fn handler;
    void* ctx;
} kova_legacy_err_evidence_t;

typedef struct {
    kova_evidence_frame_t* mem_top;
    kova_evidence_frame_t* ctx_top;
    kova_evidence_frame_t* err_top;
    kova_evidence_frame_t* task_top;
    size_t mem_depth;
    size_t ctx_depth;
    size_t err_depth;
    kova_evidence_binding_t legacy_mem[KOVA_SCOPE_MEM_MAX];
    kova_legacy_ctx_evidence_t legacy_ctx[KOVA_SCOPE_CTX_MAX];
    kova_legacy_err_evidence_t legacy_err[KOVA_ERR_MGR_MAX];
} kova_scope_stacks_t;

struct kova_isolation_frame;

typedef struct {
    struct kova_isolation_frame* isolation_top;
    char last_trap[256];
    bool in_trap_handler;
    bool unwinding_trap;
} kova_isolation_state_t;

typedef enum {
    KOVA_CARRIER_READY,
    KOVA_CARRIER_RUNNING,
    KOVA_CARRIER_PARKING,
    KOVA_CARRIER_PARKED,
    KOVA_CARRIER_DONE,
} kova_carrier_phase_t;

typedef struct kova_carrier_hooks {
    kova_carrier_waker_t (*arm)(kova_exec_rec_t* carrier);
    bool (*park)(kova_exec_rec_t* carrier, kova_carrier_waker_t waker, uint64_t deadline_ns);
    void (*disarm)(kova_exec_rec_t* carrier, kova_carrier_waker_t waker);
    kova_context_frame_t** (*current_frame_slot)(kova_exec_rec_t* carrier);
    bool is_coro;
} kova_carrier_hooks_t;

typedef struct {
    kova_exec_rec_t* carrier;
    const kova_carrier_hooks_t* hooks;
} kova_current_carrier_t;

struct kova_carrier_wake_ops {
    void (*retain)(kova_wake_target_t* target);
    void (*release)(kova_wake_target_t* target);
    void (*wake)(kova_wake_target_t* target);
};

/* Borrowed for the current execution only. The frame slot travels with the
 * execution record. A frame and its referenced objects must outlive its use. */
kova_current_carrier_t kova_current_carrier(void);
kova_context_frame_t** kova_current_frame_slot(void);
kova_context_frame_t* kova_current_frame(void);

/* Returns NULL on an unbound OS thread without initializing its carrier. */
kova_exec_rec_t* kova_carrier_bound(void);
void kova_exec_retain(kova_exec_rec_t* rec);
void kova_exec_release(kova_exec_rec_t* rec);
typedef struct {
    uint64_t deadline_ns;
    uint32_t depth;
} kova_cancel_shield_state_t;

kova_cancel_shield_state_t kova_task_shield_state(void);
void kova_task_restore_shield(kova_cancel_shield_state_t state);
bool kova_task_exec_canceled(const kova_exec_rec_t* rec);
kova_exec_rec_t* kova_task_interruptible_exec(void);
void kova_cancel_notify_task(kova_exec_rec_t* task, struct kova_cancel_state* task_state);
struct kova_cancel_state* kova_task_io_cancel(void);
struct kova_cancel_state* kova_task_ambient_cancel(void);

kova_cleanup_node_t** kova_carrier_cleanup_slot(kova_exec_rec_t* rec);

#if defined(_WIN32)
typedef CONTEXT kova_trap_regs_t;
/* Capture in the boundary's own activation. Windows restores its PC, stack
 * pointer, nonvolatile GPRs and XMM registers via RtlRestoreContext. */
#if defined(__GNUC__) || defined(__clang__)
NTSYSAPI VOID NTAPI RtlCaptureContext(PCONTEXT regs) __attribute__((returns_twice));
#endif
#define kova_trap_save_regs(regs) RtlCaptureContext(regs)
#else
typedef struct {
    kova_coro_ctx_t ctx;
#if defined(__x86_64__)
    uintptr_t pc;
    uint32_t mxcsr;
    uint16_t x87_control;
#else
    uint64_t fpcr;
    uint64_t fpsr;
#endif
} kova_trap_regs_t;

__attribute__((returns_twice)) int kova_trap_save_regs(kova_trap_regs_t* regs);
#endif
#if defined(__cplusplus)
[[noreturn]]
#else
_Noreturn
#endif
void kova_trap_restore_regs(kova_trap_regs_t* regs);
void kova_trap_capture_pcs(kova_trap_info_t* info, uintptr_t fp, uintptr_t pc);
bool kova_rt_record_fatal_trap(const char* kind, const kova_trap_info_t* info,
                              uint64_t domain_id, uint64_t task_id);

/* The scope stacks are embedded in the execution record, so this is an O(1)
 * pointer derivation with no registry lookup or lock. */
kova_scope_stacks_t* kova_carrier_scopes(kova_exec_rec_t* rec);
/* Manual releases can detach a live entry below another scope kind. */
bool kova_cleanup_try_remove(kova_cleanup_node_t* node);
void kova_cleanup_remove(kova_cleanup_node_t* node);
bool kova_trap_policy_active(void);
bool kova_trap_unwinding(void);
kova_isolation_state_t* kova_carrier_isolation(kova_exec_rec_t* rec);

/* Diagnostic count of oversized allocations still owned by the global pool. */
size_t kova_global_chunk_pool_large_count(void);

/* Scoped allocations shared by byte buffers and typed buffers. `arena` is
 * either a real kova_chunk_mgr_t* or a tagged custom MemManager handle. The
 * custom path requests `align` directly; the chunk path provides the same
 * alignment via a 16-byte-aligned byte span. Returns NULL on exhaustion. */
void* kova_mem_scoped_alloc(void* arena, size_t size, size_t align);
void* kova_chunk_mgr_alloc_aligned(kova_chunk_mgr_t* mgr, size_t size, size_t align);

void kova_trap(const char* msg);

/* Terminal runtime faults that must bypass user trap handlers. */
void kova_rt_fatal_trap(const char* msg);

/* Legacy rt_sync.h owns the unprefixed node/queue names and layouts.
 * Resource predicates and membership share the resource lock. Acquire it
 * before an op gate, order two distinct op gates by address, and reject a
 * two-arm rendezvous on the same op. Publish results before unlocking. Retain
 * a notification under the op gate and fire it after releasing both locks.
 * Before destroying a stack op, unlink every arm and drain any callbacks
 * that can still access the op or its nodes. */
typedef enum {
    KOVA_WAIT_PENDING = 0,
    KOVA_WAIT_COMPLETED,
    KOVA_WAIT_CANCELED,
    KOVA_WAIT_TIMED_OUT,
    KOVA_WAIT_CLOSED,
} kova_wait_outcome_t;

#define KOVA_WAIT_NO_ARM SIZE_MAX

typedef struct kova_wait_op {
    kova_wait_gate_t gate;
    kova_wait_outcome_t outcome;
    size_t winning_arm;
    uintptr_t result;
    kova_carrier_waker_t waker;
    /* Engine-private back pointer for wait-op users (rt_sync stores its
     * request there instead of relying on strict-aliasing tricks). */
    void* user;
} kova_wait_op_t;

typedef struct kova_carrier_wait_queue kova_carrier_wait_queue_t;
typedef struct kova_carrier_wait_node {
    struct kova_carrier_wait_node* prev;
    struct kova_carrier_wait_node* next;
    kova_carrier_wait_queue_t* queue;
    kova_wait_op_t* op;
    size_t arm_index;
    /* Engine-private owner of the node. Queues only carry nodes, so this
     * recovers the enclosing waiter from a foreign thread. */
    void* owner_ctx;
    /* Published by the thread that unlinks the node, after it has finished
     * accessing every field of the node and its waiter. */
    kova_wait_done_t done;
} kova_carrier_wait_node_t;

struct kova_carrier_wait_queue {
    kova_carrier_wait_node_t* head;
    kova_carrier_wait_node_t* tail;
    size_t count;
};

bool kova_wait_op_init(kova_wait_op_t* op);
void kova_wait_op_destroy(kova_wait_op_t* op);
kova_wait_outcome_t kova_wait_op_park(kova_wait_op_t* op, uint64_t deadline_ns);
kova_wait_outcome_t kova_wait_op_park_uninterruptible(kova_wait_op_t* op);
/* Called with op->gate held. On success the caller owns the returned
 * notification and must wake and release it after dropping its locks. */
kova_carrier_waker_t kova_wait_op_claim_locked(kova_wait_op_t* op, kova_wait_outcome_t outcome,
                                               size_t arm_index, uintptr_t result);
bool kova_wait_op_try_complete(kova_wait_op_t* op, kova_wait_outcome_t outcome,
                               size_t arm_index, uintptr_t result);
void kova_carrier_wait_queue_init(kova_carrier_wait_queue_t* queue);
void kova_carrier_wait_queue_push(kova_carrier_wait_queue_t* queue, kova_carrier_wait_node_t* node);
bool kova_carrier_wait_queue_remove(kova_carrier_wait_queue_t* queue, kova_carrier_wait_node_t* node);

/* Engine-private stack leases. The pool can be destroyed after all live
 * leases have returned. A null pool requests an uncached lease. */
#define KOVA_STACK_RECLAIM_DISABLED SIZE_MAX
typedef struct kova_stack kova_stack_t;
#if defined(__cplusplus)
typedef std::atomic<size_t> kova_stack_counter_t;
#else
typedef _Atomic size_t kova_stack_counter_t;
#endif
typedef struct {
    kova_os_mutex_t gate;
    kova_exec_rec_t* head;
} kova_exec_cache_t;
#define KOVA_EXEC_CACHE_CAPACITY 16

typedef struct kova_stack_pool {
    kova_os_mutex_t gate;
    kova_stack_t* head;
    kova_coro_slab_pool_t* slab;
    size_t cached;
    size_t capacity;
    size_t reclaim_watermark;
    kova_stack_stats_t stats;
    kova_stack_counter_t carrier_cached;
    kova_stack_counter_t carrier_reused;
} kova_stack_pool_t;

typedef struct {
    kova_coro_t coro;
    void* sanitizer_fake_stack;
    void* stack_bottom;
    size_t stack_bytes;
    uintptr_t stack_limit;
    bool native_stack;
#if defined(_WIN32)
    fenv_t fp_env;
#else
    uint64_t fp_control;
    uint32_t fp_status;
#endif
} kova_machine_ctx_t;

bool kova_stack_pool_init(kova_stack_pool_t* pool, size_t capacity, size_t reclaim_watermark);
size_t kova_stack_slab_size(void);
kova_coro_slab_stats_t kova_stack_pool_slab_stats(kova_stack_pool_t* pool);
void kova_stack_pool_destroy(kova_stack_pool_t* pool);
kova_stack_stats_t kova_stack_pool_stats(kova_stack_pool_t* pool);
kova_stack_t* kova_stack_acquire(kova_stack_pool_t* pool);
void kova_stack_release(kova_stack_pool_t* pool, kova_stack_t* stack);
void kova_stack_release_uncached(kova_stack_pool_t* pool, kova_stack_t* stack);
bool kova_stack_can_cache_locally(const kova_stack_pool_t* pool);
/* Reclaim the physical pages of every cached stack. */
size_t kova_stack_pool_reclaim_all(kova_stack_pool_t* pool);
/* Tier 2: evict physical pages strictly below the page containing SP. The
 * active page and everything above it are never touched. */
size_t kova_stack_reclaim_below_sp(kova_stack_t* stack, void* current_sp);
void* kova_stack_usable_top(const kova_stack_t* stack);
void* kova_stack_usable_low(const kova_stack_t* stack);
void* kova_stack_sp(const kova_machine_ctx_t* ctx);
/* Remember the freeze/thaw telemetry in the owning pool. */
void kova_stack_pool_note_freeze(kova_stack_pool_t* pool, size_t bytes);
void kova_stack_pool_note_thaw(kova_stack_pool_t* pool, size_t bytes);
void kova_stack_pool_note_pin_promotion(kova_stack_pool_t* pool);
void kova_stack_pool_note_reclaim(kova_stack_pool_t* pool, size_t pages);
void kova_stack_prepare(kova_stack_t* stack, kova_machine_ctx_t* ctx);
/* Rebind a machine context to a stack without resetting its saved registers. */
void kova_stack_attach(kova_stack_t* stack, kova_machine_ctx_t* ctx);
bool kova_stack_enter_thread(kova_machine_ctx_t* ctx, bool* converted);
void kova_stack_leave_thread(bool converted);
void kova_stack_switch(kova_machine_ctx_t* from, kova_machine_ctx_t* to, bool exiting);
void kova_stack_first_entry(kova_machine_ctx_t* ctx);
void kova_carrier_copy_stack_bounds(kova_machine_ctx_t* ctx);
bool kova_carrier_on_coro_stack(void);
void* kova_carrier_call_on_native_stack(void* (*fn)(void*), void* arg);
void kova_exec_entry(void);
void kova_carrier_yield(void);

/* Engine-private timer queue. The caller serializes queue access. A popped
 * target carries the queue's reference until kova_deadline_deliver(). The
 * scheduler never holds its gate while delivering the expired notification. */
typedef struct {
    kova_wake_target_t* head;
} kova_deadline_queue_t;

void kova_deadline_insert(kova_deadline_queue_t* queue, kova_wake_target_t* target, uint64_t deadline_ns);
bool kova_deadline_remove(kova_deadline_queue_t* queue, kova_wake_target_t* target);
uint64_t kova_deadline_next(const kova_deadline_queue_t* queue);
kova_wake_target_t* kova_deadline_pop(kova_deadline_queue_t* queue, uint64_t now_ns);
void kova_deadline_deliver(kova_wake_target_t* target);

typedef struct {
    /* Only called once per READY transition, after releasing the carrier
     * gate. Publish before notifying workers. May run on a foreign thread. */
    void (*ready)(void* owner, kova_exec_rec_t* rec);
    /* Called with the carrier gate held. Scheduler gate must never nest
     * outside the carrier gate. */
    void (*deadline_add)(void* owner, kova_wake_target_t* target, uint64_t deadline_ns);
    void (*deadline_remove)(void* owner, kova_wake_target_t* target);
} kova_exec_scheduler_ops_t;

/* Coalesce ready work from a batch of native reactor notifications. End the
 * batch before invoking any callback that can wait on the published work. */
void kova_sched_wake_batch_begin(void);
void kova_sched_wake_batch_end(void);


kova_exec_rec_t* kova_exec_create(kova_coro_fn_t fn, void* arg, kova_stack_pool_t* pool,
                                        kova_exec_cache_t* cache);
/* Called after terminal dispatch has returned to the scheduler. Cache access is
 * carrier-local, except that idle-stack reclaim may detach the list. */
bool kova_exec_cache_init(kova_exec_cache_t* cache);
void kova_exec_cache_destroy(kova_exec_cache_t* cache);
void kova_exec_recycle(kova_exec_rec_t* rec, kova_exec_cache_t* cache);
size_t kova_exec_cache_clear(kova_exec_cache_t* cache);
/* Spawn path for freeze mode: no stack is acquired until the first dispatch. */
kova_exec_rec_t* kova_exec_create_deferred(kova_coro_fn_t fn, void* arg, kova_stack_pool_t* pool);
void kova_exec_attach(kova_exec_rec_t* rec, void* owner, const kova_exec_scheduler_ops_t* ops);
/* Tier 3 bindings. `home` is the owning worker or local scheduler; the flag
 * distinguishes a worker home from the local scheduler home. */
void kova_exec_bind_shared(kova_exec_rec_t* rec, kova_stack_t* stack, void* home, bool worker_home);
bool kova_exec_is_frozen(const kova_exec_rec_t* rec);
bool kova_exec_thaw(kova_exec_rec_t* rec, kova_stack_t* stack);
void kova_exec_promote(kova_exec_rec_t* rec);
bool kova_exec_on_shared_stack(const kova_exec_rec_t* rec);
int32_t kova_exec_freeze_pin_depth(const kova_exec_rec_t* rec);
void* kova_exec_home(const kova_exec_rec_t* rec);
bool kova_exec_home_is_worker(const kova_exec_rec_t* rec);
bool kova_exec_freezable(const kova_exec_rec_t* rec);
kova_stack_t* kova_exec_stack(const kova_exec_rec_t* rec);
/* Tier 3 pin hooks: keep a task on its fixed-VA stack while stack pointers
 * may be observed by an external thread. */
void kova_coro_pin_freeze(void);
void kova_coro_unpin_freeze(void);
/* Tier 4 helpers: engine-resident wait state for stackless interop. */
kova_wait_op_t* kova_carrier_acquire_wait_op(bool* is_inline);
void kova_carrier_release_wait_op(kova_wait_op_t* op, bool is_inline);
kova_carrier_wait_node_t* kova_carrier_inline_wait_node(void);
bool kova_carrier_is_coroutine(void);
/* True only when the current task was spawned into freeze mode, so callers
 * can keep the ordinary stack-resident wait path at zero extra allocation. */
bool kova_carrier_may_freeze(void);
kova_coro_t* kova_exec_legacy_coro(kova_exec_rec_t* rec);
kova_exec_rec_t* kova_exec_from_legacy_coro(kova_coro_t* coro);
/* Returns true when the task has terminated, granting permission to dispose.
 * On a nonterminal return another worker may already have acquired the stack. */
bool kova_exec_dispatch(kova_exec_rec_t* rec, kova_machine_ctx_t* scheduler);
kova_exec_rec_t* kova_exec_create_thread(kova_coro_fn_t fn, void* arg);
void kova_exec_run_thread(kova_exec_rec_t* rec);
void kova_exec_dispose(kova_exec_rec_t* rec);

typedef enum {
    KOVA_CHAOS_SEED = 16,
    KOVA_CHAOS_SPAWN,
    KOVA_CHAOS_READY,
    KOVA_CHAOS_DISPATCH,
    KOVA_CHAOS_SUSPEND,
    KOVA_CHAOS_COMPLETE,
    KOVA_CHAOS_QUEUE_JITTER,
    KOVA_CHAOS_YIELD,
    KOVA_CHAOS_CANCEL,
    KOVA_CHAOS_QUOTA,
    KOVA_CHAOS_BUDGET,
    KOVA_CHAOS_LOCK,
} kova_chaos_event_t;

void kova_sim_chaos_trace(kova_sim_chaos_t* chaos, uint64_t event, uint64_t subject, uint64_t detail);
bool kova_sim_chaos_chance(kova_sim_chaos_t* chaos, uint32_t ppm);

/* Dispatch observations for deterministic race tests. Callbacks run with no
 * carrier locks held. AFTER_RETURN runs on the scheduler with its frame bound.
 * Only a running task may install or clear its own observer. */
typedef enum {
    KOVA_SWITCH_BEFORE_PARK,
    KOVA_SWITCH_AFTER_RETURN,
} kova_switch_stage_t;

typedef void (*kova_switch_observer_t)(void* arg, kova_switch_stage_t stage);
void kova_carrier_set_switch_observer(kova_switch_observer_t observer, void* arg);
kova_carrier_phase_t kova_carrier_waker_phase(kova_carrier_waker_t waker);

#ifdef __cplusplus
}
#endif
