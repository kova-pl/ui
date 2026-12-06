#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <atomic>
extern "C" {
#else
#include <stdatomic.h>
#endif

typedef enum {
    KOVA_TRAP_ISOLATE_TASK = 0,
    KOVA_TRAP_POISON_AND_ABORT = 1,
} kova_trap_action_t;

typedef enum {
    KOVA_CLEANUP_NORMAL = 0,
    KOVA_CLEANUP_ERROR = 1,
    KOVA_CLEANUP_TRAP = 2,
    KOVA_CLEANUP_CANCEL = 3,
} kova_cleanup_reason_t;

typedef enum {
    KOVA_CLEANUP_KIND_DEFER = 0,
    KOVA_CLEANUP_KIND_ERRDEFER = 1,
    KOVA_CLEANUP_KIND_USING = 2,
    KOVA_CLEANUP_KIND_TASK_SCOPE = 3,
    KOVA_CLEANUP_KIND_LOCK_POISON = 4,
    KOVA_CLEANUP_KIND_ISLAND_UNPIN = 5,
    KOVA_CLEANUP_KIND_EVIDENCE = 6,
} kova_cleanup_kind_t;

typedef void (*kova_cleanup_fn_t)(void* ctx, kova_cleanup_reason_t reason);

typedef struct kova_cleanup_node {
    struct kova_cleanup_node* prev;
    kova_cleanup_fn_t fn;
    void* ctx;
    uint32_t kind;
    uint32_t armed;
} kova_cleanup_node_t;

/* Nodes belong to the current execution and must stay live until detached.
 * Pop detaches the top node without running it. Unwind runs and detaches every
 * node above the saved mark, including nodes registered by a cleanup. */
void kova_cleanup_push(kova_cleanup_node_t* node, kova_cleanup_kind_t kind,
                       kova_cleanup_fn_t fn, void* ctx);
void kova_cleanup_pop(kova_cleanup_node_t* node);
void kova_cleanup_disarm(kova_cleanup_node_t* node);
kova_cleanup_node_t* kova_cleanup_top(void);
void kova_cleanup_unwind_to(kova_cleanup_node_t* target_top, kova_cleanup_reason_t reason);

typedef enum {
    KOVA_SLOT_DOMAIN,
    KOVA_SLOT_SCOPED,
} kova_slot_kind_t;

typedef enum {
    KOVA_SCOPED_SLOT_CAPABILITY,
    KOVA_SCOPED_SLOT_NET_EGRESS,
} kova_scoped_slot_id_t;

typedef struct kova_scoped_slot {
    kova_cleanup_node_t cleanup;
    kova_scoped_slot_id_t id;
    const void* value;
    void (*dispose)(struct kova_scoped_slot*);
} kova_scoped_slot_t;

/* A scoped binding follows the execution and is detached on unwind. The
 * storage and value must stay live until the binding is popped or unwound. */
void kova_scoped_slot_push(kova_scoped_slot_t* slot, kova_scoped_slot_id_t id,
                           const void* value, void (*dispose)(kova_scoped_slot_t*));
void kova_scoped_slot_pop(kova_scoped_slot_t* slot);
const void* kova_scoped_slot_current(kova_scoped_slot_id_t id);

enum {
    KOVA_CAP_FS_READ             = 1u << 0,
    KOVA_CAP_FS_WRITE            = 1u << 1,
    KOVA_CAP_NET_EGRESS          = 1u << 2,
    KOVA_CAP_NET_LISTEN          = 1u << 3,
    KOVA_CAP_SPAWN               = 1u << 4,
    KOVA_CAP_CLOCK               = 1u << 5,
    KOVA_CAP_ENV                 = 1u << 6,
    KOVA_CAP_UNRESTRICTED_EGRESS = 1u << 7,
};

typedef struct {
    uint64_t mask;
} kova_attenuation_cap_t;

#ifdef __cplusplus
static_assert(sizeof(kova_attenuation_cap_t) == 8, "kova_attenuation_cap_t must be 8 bytes");
#else
_Static_assert(sizeof(kova_attenuation_cap_t) == 8, "kova_attenuation_cap_t must be 8 bytes");
#endif

typedef struct {
    kova_scoped_slot_t slot;
    kova_attenuation_cap_t effective;
    kova_attenuation_cap_t previous;
} kova_cap_scope_t;

kova_attenuation_cap_t kova_cap_current(void);
kova_attenuation_cap_t kova_cap_intersect(kova_attenuation_cap_t captured, kova_attenuation_cap_t caller);
/* Capture at closure/spawn creation and push at entry. The snapshot retains
 * egress only if the current scope has unrestricted egress. */
kova_attenuation_cap_t kova_cap_snapshot(void);
/* Caller-owned storage allows stack binding with zero allocations. */
void kova_cap_scope_push(kova_cap_scope_t* scope, kova_attenuation_cap_t captured);
void kova_cap_scope_pop(kova_cap_scope_t* scope);
/* The returned token must be passed to the matching LIFO pop. */
kova_attenuation_cap_t kova_cap_push_attenuated(kova_attenuation_cap_t cap);
void kova_cap_pop(kova_attenuation_cap_t prev);
bool kova_cap_require(uint64_t bit);

typedef enum {
    KOVA_TRAP_KIND_RUNTIME = 0,
    KOVA_TRAP_KIND_QUOTA_EXCEEDED,
    KOVA_TRAP_KIND_BOUNDS_OUT_OF_RANGE,
    KOVA_TRAP_KIND_ARITHMETIC_OVERFLOW,
    KOVA_TRAP_KIND_DIV_BY_ZERO,
    KOVA_TRAP_KIND_POISONED_LOCK,
    KOVA_TRAP_KIND_REENTRANT_ITER,
    KOVA_TRAP_KIND_ISLAND_VIOLATION,
    KOVA_TRAP_KIND_EXPLICIT_PANIC,
} kova_trap_kind_t;

typedef struct {
    kova_trap_kind_t kind;
    const char* message;
    uintptr_t pcs[8];
    uint32_t pc_count;
    bool holding_shared_lock;
} kova_trap_info_t;

typedef enum {
    KOVA_TRAP_DECISION_ISOLATE_TASK = 0,
    KOVA_TRAP_DECISION_ABORT_PROCESS = 1,
    KOVA_TRAP_DECISION_POISON_AND_ABORT = 2,
} kova_trap_decision_t;

typedef kova_trap_decision_t (*kova_trap_decide_fn)(void* ctx, const kova_trap_info_t* info,
                                                   bool holding_shared_lock);

typedef struct kova_evidence_frame {
    struct kova_evidence_frame* prev;
    void* payload;
} kova_evidence_frame_t;

#if defined(__cplusplus)
static_assert(sizeof(kova_evidence_frame_t) == 16, "evidence frame ABI");
#else
_Static_assert(sizeof(kova_evidence_frame_t) == 16, "evidence frame ABI");
#endif

typedef struct {
    kova_trap_decide_fn decide;
    void* ctx;
} kova_error_manager_t;

typedef struct {
    uint64_t type_id;
    const void* value;
} kova_ctx_evidence_t;

/* The frame, cleanup node, and any referenced payload must outlive the
 * binding. Pop or unwind the frame before leaving its stack scope. */
void kova_evidence_mem_push(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup, void* mgr);
void kova_evidence_mem_pop(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup);
void kova_evidence_err_push(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup,
                            kova_error_manager_t* mgr);
void kova_evidence_err_pop(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup);
void kova_evidence_task_push(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup, void* mgr);
void kova_evidence_task_pop(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup);
void* kova_evidence_task_current(void);
void kova_evidence_ctx_push(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup,
                            kova_ctx_evidence_t* entry);
void kova_evidence_ctx_pop(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup);

typedef enum {
    KOVA_SHUTDOWN_CLOSE_ADMISSION = 1,
    KOVA_SHUTDOWN_CANCEL_DRAIN,
    KOVA_SHUTDOWN_FLUSH_TRACE,
    KOVA_SHUTDOWN_DESTROY_SERVICES,
    KOVA_SHUTDOWN_DESTROY_ROOT_MEM,
} kova_shutdown_phase_t;

typedef struct kova_domain kova_domain_t;
typedef void (*kova_shutdown_fn)(kova_domain_t*, kova_shutdown_phase_t, void*);

typedef struct kova_budget_ledger {
    struct kova_budget_ledger* parent;
#ifdef __cplusplus
    std::atomic<int64_t> used;
    std::atomic<int64_t> direct_used;
#else
    _Atomic int64_t used;
    _Atomic int64_t direct_used;
#endif
    int64_t limit;
} kova_budget_ledger_t;

/* Limits are nonnegative (INT64_MAX is unbounded). Initialize before sharing,
 * and keep the parent chain alive and immutable until all charges are released.
 * Reserve all ancestors or roll back. Release at the original charge ledger. */
void kova_budget_ledger_init(kova_budget_ledger_t* ledger, kova_budget_ledger_t* parent, int64_t limit);
bool kova_budget_ledger_try_charge(kova_budget_ledger_t* ledger, int64_t bytes);
bool kova_budget_ledger_release(kova_budget_ledger_t* ledger, int64_t bytes);
int64_t kova_budget_ledger_used(const kova_budget_ledger_t* ledger);
/* Includes ancestor limits. Observations may include concurrent reservations. */
int64_t kova_budget_ledger_remaining(const kova_budget_ledger_t* ledger);

#define KOVA_DOMAIN_MAX_SHUTDOWN_HOOKS 16

struct kova_domain {
    uint64_t domain_id;
    uint64_t rng_seed;
    int64_t root_budget_bytes;
    int64_t used_budget_bytes;
    bool accepting_tasks;
    int shutdown_phases[5];  // Completed phases, in execution order.
    int shutdown_count;
    /* Runtime-private shutdown bookkeeping and callbacks. */
    bool shutdown_gate;    // Reserved for ABI compatibility.
    uint32_t budget_users;
    size_t shutdown_hook_count;
    struct {
        kova_shutdown_phase_t phase;
        kova_shutdown_fn fn;
        void* ctx;
    } shutdown_hooks[KOVA_DOMAIN_MAX_SHUTDOWN_HOOKS];
    /* DomainSlot set at boot, shared by executions in this domain. */
    kova_attenuation_cap_t capability_ceiling;
    kova_budget_ledger_t budget_ledger;
};

typedef struct {
    kova_domain_t* domain;
    int64_t deadline_ns;     // 0 = no deadline; monotonically tightened
    int64_t budget_limit;
    int64_t budget_used;
    uint64_t trace_span_id;
    bool budget_gate;       // Reserved for ABI compatibility.
    kova_budget_ledger_t budget_ledger;
} kova_task_scope_t;

void kova_domain_boot(kova_domain_t* dom, uint64_t domain_id, int64_t budget_bytes, uint64_t rng_seed);
void kova_domain_boot_with_cap(kova_domain_t* dom, uint64_t domain_id, int64_t budget_bytes,
                               uint64_t rng_seed, kova_attenuation_cap_t ceiling);
/* Register before shutdown. Hooks in a phase run in registration order. The
 * first shutdown caller executes the hooks. Reentrant calls return immediately. */
bool kova_domain_on_shutdown(kova_domain_t* dom, kova_shutdown_phase_t phase,
                             kova_shutdown_fn fn, void* ctx);
void kova_domain_shutdown(kova_domain_t* dom);
bool kova_domain_accepts_tasks(const kova_domain_t* dom);
int64_t kova_domain_budget_used(const kova_domain_t* dom);

void kova_task_scope_init(kova_task_scope_t* scope, kova_domain_t* dom,
                          int64_t parent_deadline_ns, int64_t timeout_ns, int64_t budget_limit);
bool kova_task_budget_charge(kova_task_scope_t* scope, int64_t bytes);
/* Release bytes previously charged to this scope. */
bool kova_task_budget_release(kova_task_scope_t* scope, int64_t bytes);

typedef struct {
    char kind[48];
    char message[256];
    uint64_t domain_id;
    uint64_t thread_id;  /* OS thread identity when available. */
    uint64_t task_id;    /* Zero when no task ID is available. */
    uint64_t timestamp_ns;
    kova_trap_kind_t trap_kind;
    uint32_t pc_count;   /* Zero for a message-only fatal record. */
    uintptr_t pcs[8];
    bool holding_shared_lock;
} kova_fatal_packet_t;

/* First writer wins. Text is copied into bounded static storage. The returned
 * packet is immutable until reset, which requires all readers/writers to stop. */
bool kova_rt_record_fatal_packet(const char* kind, const char* message,
                                 uint64_t domain_id, uint64_t task_id);
const kova_fatal_packet_t* kova_rt_get_fatal_packet(void);
/* The packet owner calls this after writing the diagnostic. */
void kova_rt_mark_fatal_emitted(void);
/* Returns false on reentry by the owner or after the bounded wait expires. */
bool kova_rt_wait_fatal_emitted(void);
void kova_rt_reset_fatal_packet_for_test(void);

void kova_rt_domain_boot(void);
void kova_rt_domain_shutdown(void);
void kova_ctx_push(uint64_t type_id, const void* ptr);
void kova_ctx_pop(uint64_t type_id);
const void* kova_ctx_get(uint64_t type_id);

void kova_rt_enter_shared_write_lock(void);
void kova_rt_exit_shared_write_lock(void);
kova_trap_action_t kova_rt_evaluate_trap(const char* kind, const char* msg);

/* ============================================================
 * ErrorManager trap isolation (`.IsolateTask` vs `.PoisonAndAbort`)
 * ============================================================ */

/* Consulted with the running task's shared-write-lock depth. Returning
 * KOVA_TRAP_ISOLATE_TASK unwinds to the enclosing isolation boundary when the
 * task holds no shared write lock; the abort action is always fatal. */
typedef int64_t (*kova_trap_handler_fn)(void* ctx, const char* kind, const char* msg,
                                        int64_t holding_shared_lock);
typedef int64_t (*kova_isolated_fn)(void* arg);

/* Returns true and initializes result_out on success. On a recovered trap,
 * returns false and writes trap_out. Its message belongs to this execution
 * until the next trap or execution teardown. An active evidence policy takes
 * precedence over decide, which must not suspend. Outputs may be NULL. */
bool kova_rt_isolate_call(kova_isolated_fn fn, void* arg,
                          kova_trap_decide_fn decide, void* decide_ctx,
                          int64_t* result_out, kova_trap_info_t* trap_out);
void kova_trap_with_kind(kova_trap_kind_t kind, const char* msg);

/* Runs fn(arg) under an active ErrorManager trap boundary. If fn traps:
 * - on_trap (or the innermost kova_err_mgr_push handler) decides the action.
 * - KOVA_TRAP_ISOLATE_TASK with holding_lock == 0 unwinds cleanly, restores
 *   the coroutine/thread mem and ctx scope depths saved at entry, records the
 *   message for kova_rt_last_trap_message(), and returns 0 with *trapped_out=1.
 * - KOVA_TRAP_POISON_AND_ABORT or holding_lock > 0 records the fatal packet
 *   and exits 101.
 * Boundaries nest; the innermost one catches the trap. */
int64_t kova_rt_trap_try_call(kova_isolated_fn fn, void* arg,
                              kova_trap_handler_fn on_trap, void* handler_ctx,
                              int64_t* trapped_out);
/* Thread/coroutine-local scoped ErrorManager push/pop for `with (err: ...)`.
 * Handlers installed here take precedence over the try_call handler. */
void kova_err_mgr_push(kova_trap_handler_fn on_trap, void* ctx);
void kova_err_mgr_pop(void);
/* Message of the most recent isolated trap on this execution, or "". */
const char* kova_rt_last_trap_message(void);
/* Number of live custom MemManager descriptors (diagnostics and leak tests). */
size_t kova_custom_mem_mgr_live_count(void);

/* ============================================================
 * Custom MemManager hook ABI
 * ============================================================ */

typedef void* (*kova_custom_alloc_fn)(void* state, int64_t size, int64_t align);
typedef void (*kova_custom_destroy_fn)(void* state);
typedef int64_t (*kova_custom_used_fn)(void* state);

/* Registers a user-owned MemManager and returns a tagged handle suitable for
 * kova_mem_push / `with (mem: ...)`. The runtime never frees `state`; it calls
 * destroy_fn exactly once from kova_custom_mem_mgr_destroy (or
 * kova_arena_destroy on the handle). alloc_fn must return 16-byte-aligned
 * storage for `align == 16` and NULL when the quota is exhausted. */
int64_t kova_custom_mem_mgr_create(void* state, kova_custom_alloc_fn alloc_fn,
                                   kova_custom_destroy_fn destroy_fn,
                                   kova_custom_used_fn used_fn);
void kova_custom_mem_mgr_destroy(int64_t handle);
int64_t kova_custom_mem_mgr_used(int64_t handle);

#ifdef __cplusplus
}
#endif
