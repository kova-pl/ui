#pragma once

#include "kova/runtime/rt_alloc.h"
#include "kova/runtime/rt_coro.h"
#include "kova/runtime/rt_sync.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Hierarchical CancelState node embedded in TaskScope
#define KOVA_CANCEL_MAX_CHILDREN 16

struct kova_cancel_state {
    bool canceled;
    bool shielded;
    int64_t deadline_ns;
    struct kova_cancel_state* parent;
    struct kova_cancel_state* children[KOVA_CANCEL_MAX_CHILDREN];
    size_t child_count;
    kova_wait_queue_t waiters;
};

void kova_cancel_init(kova_cancel_state_t* cs, kova_cancel_state_t* parent, int64_t deadline_ns);
void kova_cancel_init_shielded(kova_cancel_state_t* cs, int64_t own_deadline_ns);
void kova_cancel_trigger(kova_cancel_state_t* cs);
bool kova_cancel_is_canceled(const kova_cancel_state_t* cs);

/* A parent must outlive its descendants. A subscription may be notified by
 * any thread, including inline during subscribe if cancellation already won.
 * Returns NULL after inline notification or for a NULL state. Otherwise the
 * caller must unsubscribe before reclaiming the state or callback argument.
 * Callbacks must return promptly and must not park or unsubscribe.
 * An unshielded subscription created by a task also observes its sticky bit
 * and retains its execution until unsubscribe, which drains any in-flight callback. */
typedef struct kova_cancel_subscription kova_cancel_subscription_t;
typedef void (*kova_cancel_notify_fn)(void* arg);
kova_cancel_subscription_t* kova_cancel_subscribe(kova_cancel_state_t* cs,
                                                  kova_cancel_notify_fn notify, void* arg);
void kova_cancel_unsubscribe(kova_cancel_subscription_t* subscription);

// Explicit CancelSource (token attaches to lexical tree; children cannot cancel parent)
typedef struct {
    kova_cancel_state_t state;
} kova_cancel_source_t;

void kova_cancel_source_init(kova_cancel_source_t* src);
void kova_cancel_source_cancel(kova_cancel_source_t* src);
kova_cancel_state_t* kova_cancel_source_token(kova_cancel_source_t* src);

// Structured concurrency `task.scope` with immediate Fail-Fast cancellation broadcast
#define KOVA_SCOPE_MAX_TASKS 32

typedef int (*kova_scoped_task_fn)(kova_cancel_state_t* cancel, void* arg, int64_t* result_out);

typedef struct {
    kova_scoped_task_fn fn;
    void* arg;
    kova_cancel_state_t cancel;
    int status;  // 0 = ok, >0 = business error, -1 = canceled
    int64_t result;
    bool finished;
} kova_scoped_task_t;

typedef struct {
    kova_cancel_state_t root_cancel;
    kova_scoped_task_t tasks[KOVA_SCOPE_MAX_TASKS];
    size_t task_count;
    int first_error;
    size_t error_count;
    bool fail_fast_triggered;
} kova_task_scope_group_t;

/* Deadlines are absolute monotonic times. Zero leaves admission untimed
 * unless the parent has a deadline. */
void kova_task_scope_group_init(kova_task_scope_group_t* grp, kova_cancel_state_t* parent, int64_t deadline_ns);
int kova_task_scope_spawn(kova_task_scope_group_t* grp, kova_scoped_task_fn fn, void* arg);
int kova_task_scope_join_all(kova_task_scope_group_t* grp);
// task.race: runs branches; first winner cancels all siblings and returns winner index
int kova_task_scope_race(kova_task_scope_group_t* grp, size_t* winner_idx, int64_t* winner_val);

typedef struct kova_vscope kova_vscope_t;
/* The scheduler and parent token outlive the scope. A NULL parent inherits
 * the current task's token. The local scheduler must be running while
 * joining active children. A task on that same scheduler can join.
 * An expired deadline closes admission. If the deadline expires during a
 * join, the scope cancels its children and waits for all of them to exit. */
kova_vscope_t* kova_vscope_create_ws(kova_ws_sched_t* sched, kova_cancel_state_t* parent,
                                    int64_t deadline_ns);
kova_vscope_t* kova_vscope_create_local(kova_local_sched_t* sched, kova_cancel_state_t* parent,
                                       int64_t deadline_ns);
kova_spawn_err_t kova_vscope_spawn(kova_vscope_t* scope, kova_scoped_task_fn fn, void* arg);
kova_cancel_state_t* kova_cancel_current(void);
void kova_vscope_cancel(kova_vscope_t* scope);
/* Join closes admission and waits for all admitted children. Returns the
 * first positive child error, -1 on cancellation, or 0. Join and destroy
 * belong to the scope owner and cannot be called from an owned child. */
int kova_vscope_join(kova_vscope_t* scope);
/* Cancels and joins any remaining children. Serialize with other callers. */
void kova_vscope_destroy(kova_vscope_t* scope);

/* Lexical TaskScope. Keep the guard and child arguments live until leave or
 * unwind. A guarded child observes scope cancellation via its sticky bit.
 * Join may suspend and runs before unwinding to the enclosing scope. */
typedef struct {
    kova_cleanup_node_t cleanup;
    kova_vscope_t* scope;
    int result;
    bool pinned;
} kova_task_scope_guard_t;

bool kova_task_scope_guard_enter_ws(kova_task_scope_guard_t* guard, kova_ws_sched_t* sched,
                                    int64_t deadline_ns);
bool kova_task_scope_guard_enter_local(kova_task_scope_guard_t* guard, kova_local_sched_t* sched,
                                       int64_t deadline_ns);
kova_spawn_err_t kova_task_scope_guard_spawn(kova_task_scope_guard_t* guard,
                                             kova_scoped_task_fn fn, void* arg);
int kova_task_scope_guard_leave(kova_task_scope_guard_t* guard, kova_cleanup_reason_t reason);

// Supervisor: detached background task pool with backpressure & graceful shutdown
typedef struct {
    kova_task_mgr_t mgr;
    kova_cancel_state_t shutdown_cancel;
    size_t max_detached;
    size_t spawned_detached;
    bool stopping;
    uint64_t frozen_chunk_alerts;
} kova_supervisor_t;

void kova_supervisor_init(kova_supervisor_t* sup, size_t max_detached);
kova_spawn_err_t kova_supervisor_spawn_detached(kova_supervisor_t* sup, kova_coro_fn_t fn, void* arg);
void kova_supervisor_shutdown_and_drain(kova_supervisor_t* sup, kova_chunk_pool_t* pool, void* stuck_chunk);

typedef struct kova_vsupervisor kova_vsupervisor_t;
/* Adopted work is admitted immediately and gets an independent shutdown
 * token. The scheduler outlives the supervisor. A zero limit is unlimited. */
kova_vsupervisor_t* kova_vsupervisor_create_ws(kova_ws_sched_t* sched, size_t max_detached);
kova_vsupervisor_t* kova_vsupervisor_create_local(kova_local_sched_t* sched, size_t max_detached);
kova_spawn_err_t kova_vsupervisor_adopt(kova_vsupervisor_t* supervisor,
                                       kova_scoped_task_fn fn, void* arg);
/* Stop closes admission and requests cooperative cancellation. Drain also
 * waits for every adopted task to exit. The owner calls drain and destroy
 * outside adopted work, while the scheduler is running. */
void kova_vsupervisor_stop(kova_vsupervisor_t* supervisor);
void kova_vsupervisor_drain(kova_vsupervisor_t* supervisor);
/* Drains any remaining work. Serialize with other callers. */
void kova_vsupervisor_destroy(kova_vsupervisor_t* supervisor);

#ifdef __cplusplus
}
#endif
