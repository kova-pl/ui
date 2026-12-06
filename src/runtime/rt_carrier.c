#define _GNU_SOURCE
#include "kova/runtime/rt_internal.h"
#include "kova/runtime/rt_conc.h"
#if !defined(KOVA_WASM_MINIMAL)
#include "kova/runtime/rt_debug.h"
#endif

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NS_PER_SEC UINT64_C(1000000000)
#define NS_PER_MS UINT64_C(1000000)
#define WORKER_STACK_BYTES (8u * 1024u * 1024u)

typedef struct {
    kova_os_thread_fn_t fn;
    void* arg;
} thread_start_t;

#if defined(_WIN32)
bool kova_os_mutex_init(kova_os_mutex_t* mutex) {
    return InitializeCriticalSectionEx(mutex, 0, 0) != 0;
}
void kova_os_mutex_destroy(kova_os_mutex_t* mutex) { DeleteCriticalSection(mutex); }
void kova_os_mutex_lock(kova_os_mutex_t* mutex) { EnterCriticalSection(mutex); }
void kova_os_mutex_unlock(kova_os_mutex_t* mutex) { LeaveCriticalSection(mutex); }
bool kova_os_mutex_trylock(kova_os_mutex_t* mutex) { return TryEnterCriticalSection(mutex) != 0; }

bool kova_os_cond_init(kova_os_cond_t* cond) {
    InitializeConditionVariable(cond);
    return true;
}
void kova_os_cond_destroy(kova_os_cond_t* cond) { (void)cond; }
void kova_os_cond_signal(kova_os_cond_t* cond) { WakeConditionVariable(cond); }
void kova_os_cond_broadcast(kova_os_cond_t* cond) { WakeAllConditionVariable(cond); }

uint64_t kova_monotonic_now_ns(void) {
    LARGE_INTEGER now, frequency;
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency)) abort();
    uint64_t ticks = (uint64_t)now.QuadPart;
    uint64_t hz = (uint64_t)frequency.QuadPart;
    uint64_t seconds = ticks / hz;
    /* Scale the bounded remainder without overflowing a tick multiplication. */
    uint64_t ns = (uint64_t)((long double)(ticks % hz) * NS_PER_SEC / hz);
    if (seconds > (UINT64_MAX - ns) / NS_PER_SEC) return UINT64_MAX;
    return seconds * NS_PER_SEC + ns;
}

bool kova_os_cond_wait(kova_os_cond_t* cond, kova_os_mutex_t* mutex, uint64_t deadline_ns) {
    DWORD ms = INFINITE;
    if (deadline_ns) {
        uint64_t now = kova_monotonic_now_ns();
        if (now >= deadline_ns) return false;
        uint64_t remaining = deadline_ns - now;
        uint64_t rounded = remaining / NS_PER_MS + (remaining % NS_PER_MS != 0);
        ms = rounded < INFINITE ? (DWORD)rounded : INFINITE - 1;
    }
    if (SleepConditionVariableCS(cond, mutex, ms)) return true;
    if (GetLastError() != ERROR_TIMEOUT) abort();
    return kova_monotonic_now_ns() < deadline_ns;
}

static DWORD WINAPI thread_entry(void* arg) {
#if !defined(KOVA_WASM_MINIMAL)
    kova_debug_prepare_thread_stack();
#endif
    thread_start_t start = *(thread_start_t*)arg;
    free(arg);
    start.fn(start.arg);
    return 0;
}

static bool thread_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg,
                         size_t stack_bytes) {
    thread_start_t* start = malloc(sizeof(*start));
    if (!start) return false;
    *start = (thread_start_t){fn, arg};
    DWORD flags = stack_bytes ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0;
    *thread = CreateThread(NULL, stack_bytes, thread_entry, start, flags, NULL);
    if (*thread) return true;
    free(start);
    return false;
}

void kova_os_thread_detach(kova_os_thread_t thread) {
    if (!CloseHandle(thread)) abort();
}
void kova_os_thread_join(kova_os_thread_t thread) {
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) abort();
    kova_os_thread_detach(thread);
}
kova_os_thread_id_t kova_os_thread_id(void) { return GetCurrentThreadId(); }
bool kova_os_thread_is_current(kova_os_thread_id_t thread) { return thread == GetCurrentThreadId(); }
#else
bool kova_os_mutex_init(kova_os_mutex_t* mutex) { return pthread_mutex_init(mutex, NULL) == 0; }
void kova_os_mutex_destroy(kova_os_mutex_t* mutex) {
    if (pthread_mutex_destroy(mutex)) abort();
}
void kova_os_mutex_lock(kova_os_mutex_t* mutex) {
    if (pthread_mutex_lock(mutex)) abort();
}
void kova_os_mutex_unlock(kova_os_mutex_t* mutex) {
    if (pthread_mutex_unlock(mutex)) abort();
}
bool kova_os_mutex_trylock(kova_os_mutex_t* mutex) { return pthread_mutex_trylock(mutex) == 0; }

bool kova_os_cond_init(kova_os_cond_t* cond) {
#if defined(__APPLE__)
    return pthread_cond_init(cond, NULL) == 0;
#else
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr)) return false;
    int err = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!err) err = pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
    return err == 0;
#endif
}
void kova_os_cond_destroy(kova_os_cond_t* cond) {
    if (pthread_cond_destroy(cond)) abort();
}
void kova_os_cond_signal(kova_os_cond_t* cond) {
    if (pthread_cond_signal(cond)) abort();
}
void kova_os_cond_broadcast(kova_os_cond_t* cond) {
    if (pthread_cond_broadcast(cond)) abort();
}

uint64_t kova_monotonic_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

bool kova_os_cond_wait(kova_os_cond_t* cond, kova_os_mutex_t* mutex, uint64_t deadline_ns) {
    int err;
    if (!deadline_ns) {
        err = pthread_cond_wait(cond, mutex);
    } else {
        uint64_t ns = deadline_ns;
#if defined(__APPLE__)
        uint64_t now = kova_monotonic_now_ns();
        if (now >= deadline_ns) return false;
        ns -= now;
#endif
        struct timespec ts = {(time_t)(ns / NS_PER_SEC), (long)(ns % NS_PER_SEC)};
#if defined(__APPLE__)
        err = pthread_cond_timedwait_relative_np(cond, mutex, &ts);
#else
        err = pthread_cond_timedwait(cond, mutex, &ts);
#endif
    }
    if (err && err != ETIMEDOUT) abort();
    return err != ETIMEDOUT;
}

static void* thread_entry(void* arg) {
#if !defined(KOVA_WASM_MINIMAL)
    kova_debug_prepare_thread_stack();
#endif
    thread_start_t start = *(thread_start_t*)arg;
    free(arg);
    start.fn(start.arg);
    return NULL;
}

static bool thread_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg,
                         size_t stack_bytes) {
    pthread_attr_t attrs;
    if (stack_bytes) {
        if (pthread_attr_init(&attrs)) return false;
        if (pthread_attr_setstacksize(&attrs, stack_bytes)) {
            pthread_attr_destroy(&attrs);
            return false;
        }
    }
    thread_start_t* start = malloc(sizeof(*start));
    bool started = false;
    if (start) {
        *start = (thread_start_t){fn, arg};
        started = pthread_create(thread, stack_bytes ? &attrs : NULL, thread_entry, start) == 0;
        if (!started) free(start);
    }
    if (stack_bytes) pthread_attr_destroy(&attrs);
    return started;
}
void kova_os_thread_join(kova_os_thread_t thread) {
    if (pthread_join(thread, NULL)) abort();
}
void kova_os_thread_detach(kova_os_thread_t thread) {
    if (pthread_detach(thread)) abort();
}
kova_os_thread_id_t kova_os_thread_id(void) { return pthread_self(); }
bool kova_os_thread_is_current(kova_os_thread_id_t thread) { return pthread_equal(thread, pthread_self()); }
#endif

bool kova_os_thread_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg) {
    return thread_start(thread, fn, arg, 0);
}

bool kova_os_worker_start(kova_os_thread_t* thread, kova_os_thread_fn_t fn, void* arg) {
    return thread_start(thread, fn, arg, WORKER_STACK_BYTES);
}

struct kova_wake_target {
    _Atomic size_t refs;
    kova_exec_rec_t* carrier;
    uint64_t episode_id;
    /* Protected by the owning scheduler's timer lock while queued. */
    kova_deadline_queue_t* timer_queue;
    kova_wake_target_t* timer_prev;
    kova_wake_target_t* timer_next;
    uint64_t deadline_ns;
    bool heap_allocated;
    _Atomic bool available;
};

struct kova_exec_rec {
    kova_machine_ctx_t machine;
    _Atomic size_t refs;
    kova_carrier_phase_t phase;
    bool coroutine;
    bool pending_wake;
    bool interruptible_park;
    _Atomic uint32_t canceled;
    uint32_t cancel_shield_depth;
    uint64_t cancel_shield_deadline;
    kova_cancel_state_t task_cancel;
    kova_cancel_state_t shield_cancel;
    uint64_t episode_id;
    uint64_t deadline_ns;
    kova_wake_target_t* episode;
    kova_context_frame_t root_frame;
    kova_context_frame_t* frame;
    kova_stack_pool_t* pool;
    kova_stack_t* stack;
    kova_machine_ctx_t* scheduler;
    void* owner;
    const kova_exec_scheduler_ops_t* scheduler_ops;
    kova_switch_observer_t observer;
    void* observer_arg;
    kova_cleanup_node_t* cleanup_top;
    kova_scope_stacks_t scopes;
    kova_isolation_state_t isolation;
    kova_wake_target_t park_target;
    /* Tier 3 home-worker fixed-VA freeze state. */
    bool freeze_eligible;
    bool on_shared_stack;
    bool frozen;
    bool home_is_worker;
    int32_t freeze_pin_depth;
    void* home;
    kova_stack_t* frozen_stack;
    void* frozen_base;
    void* frozen_buf;
    size_t frozen_bytes;
    /* Engine-resident wait state for coroutines. External wakers may hold
     * these addresses while the coroutine's own stack is not mapped to it. */
    kova_wait_op_t inline_wait_op;
    kova_carrier_wait_node_t inline_wait_node;
    bool inline_wait_op_used;
    kova_exec_rec_t* cache_next;
    unsigned cache_depth;
    /* A cached record keeps its initialized gate across leases. */
    kova_os_mutex_t gate;
    kova_os_cond_t thread_cond; /* Initialized only for thread-backed records. */
};

_Static_assert(sizeof(kova_carrier_waker_t) == 2 * sizeof(void*), "two-word waker");
_Static_assert(offsetof(kova_exec_rec_t, machine) == 0, "legacy coroutine view");
_Static_assert(offsetof(kova_machine_ctx_t, coro) == 0, "legacy coroutine view");

static KOVA_THREAD_LOCAL kova_exec_rec_t* bound_rec;
static KOVA_THREAD_LOCAL kova_context_frame_t thread_frame;
static KOVA_THREAD_LOCAL kova_context_frame_t* thread_frame_current;

typedef struct {
    kova_exec_rec_t* caller;
    void* (*fn)(void*);
    void* arg;
    void* result;
} systemstack_request_t;

static KOVA_THREAD_LOCAL kova_machine_ctx_t* native_scheduler;
static KOVA_THREAD_LOCAL systemstack_request_t* systemstack_pending;
static KOVA_THREAD_LOCAL kova_exec_rec_t* systemstack_running;

kova_exec_rec_t* kova_carrier_bound(void) { return bound_rec; }

bool kova_carrier_on_coro_stack(void) {
    return bound_rec && bound_rec->coroutine && bound_rec != systemstack_running;
}

void* kova_carrier_call_on_native_stack(void* (*fn)(void*), void* arg) {
    if (!kova_carrier_on_coro_stack()) return fn(arg);
    if (!native_scheduler || systemstack_pending) abort();
    kova_exec_rec_t* rec = bound_rec;
    systemstack_request_t request = {rec, fn, arg, NULL};
    systemstack_pending = &request;
    kova_stack_switch(&rec->machine, native_scheduler, false);
    return request.result;
}

kova_cleanup_node_t** kova_carrier_cleanup_slot(kova_exec_rec_t* rec) {
    return &rec->cleanup_top;
}

static kova_exec_rec_t* exec_alloc(bool coroutine, kova_exec_rec_t* rec) {
    if (rec) {
        memset(rec, 0, offsetof(kova_exec_rec_t, gate));
    } else {
        rec = calloc(1, sizeof(*rec));
        if (!rec) return NULL;
        if (!kova_os_mutex_init(&rec->gate)) {
            free(rec);
            return NULL;
        }
        if (!coroutine && !kova_os_cond_init(&rec->thread_cond)) {
            kova_os_mutex_destroy(&rec->gate);
            free(rec);
            return NULL;
        }
    }
    atomic_init(&rec->refs, 1);
    atomic_init(&rec->canceled, 0);
    rec->shield_cancel.shielded = true;
    atomic_init(&rec->park_target.available, true);
    rec->coroutine = coroutine;
    rec->phase = coroutine ? KOVA_CARRIER_READY : KOVA_CARRIER_RUNNING;
    rec->frame = &rec->root_frame;
    return rec;
}

void kova_exec_retain(kova_exec_rec_t* rec) {
    atomic_fetch_add_explicit(&rec->refs, 1, memory_order_relaxed);
}

void kova_exec_release(kova_exec_rec_t* rec) {
    if (atomic_fetch_sub_explicit(&rec->refs, 1, memory_order_acq_rel) != 1) return;
    if (!rec->coroutine) kova_os_cond_destroy(&rec->thread_cond);
    kova_os_mutex_destroy(&rec->gate);
    free(rec);
}

kova_scope_stacks_t* kova_carrier_scopes(kova_exec_rec_t* rec) { return &rec->scopes; }
kova_isolation_state_t* kova_carrier_isolation(kova_exec_rec_t* rec) { return &rec->isolation; }

static void target_retain(kova_wake_target_t* target) {
    atomic_fetch_add_explicit(&target->refs, 1, memory_order_relaxed);
}

static void target_release(kova_wake_target_t* target) {
    if (atomic_fetch_sub_explicit(&target->refs, 1, memory_order_acq_rel) != 1) return;
    kova_exec_rec_t* carrier = target->carrier;
    if (target->heap_allocated) {
        free(target);
    } else {
        atomic_store_explicit(&target->available, true, memory_order_release);
    }
    kova_exec_release(carrier);
}

static bool episode_matches(const kova_exec_rec_t* rec, const kova_wake_target_t* target) {
    return rec->episode == target && rec->episode_id == target->episode_id;
}

static void notify_target(kova_wake_target_t* target, bool timeout) {
    kova_exec_rec_t* rec = target->carrier;
    bool enqueue = false;
    kova_os_mutex_lock(&rec->gate);
    if (episode_matches(rec, target)) {
        if (!timeout && rec->phase == KOVA_CARRIER_PARKING) {
            rec->pending_wake = true;
        } else if (rec->phase == KOVA_CARRIER_PARKED) {
            rec->phase = KOVA_CARRIER_READY;
            rec->pending_wake = !timeout;
            if (rec->coroutine) {
                if (rec->deadline_ns) rec->scheduler_ops->deadline_remove(rec->owner, target);
                enqueue = true;
            } else {
                kova_os_cond_signal(&rec->thread_cond);
            }
        }
    }
    kova_os_mutex_unlock(&rec->gate);
    if (enqueue) rec->scheduler_ops->ready(rec->owner, rec);
}

kova_exec_rec_t* kova_task_current_exec(void) { return bound_rec; }

kova_exec_rec_t* kova_task_interruptible_exec(void) {
    kova_exec_rec_t* rec = bound_rec;
    return rec && !rec->cancel_shield_depth ? rec : NULL;
}

bool kova_task_exec_canceled(const kova_exec_rec_t* rec) {
    return rec && atomic_load_explicit(&rec->canceled, memory_order_acquire) != 0;
}

bool kova_task_is_canceled(void) {
    return kova_task_exec_canceled(kova_task_interruptible_exec());
}

void kova_task_cancel_exec(kova_exec_rec_t* rec) {
    if (!rec || atomic_exchange_explicit(&rec->canceled, 1, memory_order_acq_rel)) return;

    kova_os_mutex_lock(&rec->gate);
    kova_wake_target_t* target = rec->interruptible_park ? rec->episode : NULL;
    if (target) target_retain(target);
    kova_os_mutex_unlock(&rec->gate);
    if (target) {
        notify_target(target, false);
        target_release(target);
    }
    /* Raw I/O park resumes only after the resource-specific callback retires
     * its registration. Notify subscribers even when the task token is set. */
    kova_cancel_notify_task(rec, &rec->task_cancel);
}

void kova_task_cancel_current(void) { kova_task_cancel_exec(bound_rec); }

kova_cancel_shield_state_t kova_task_shield_state(void) {
    kova_exec_rec_t* rec = bound_rec;
    return rec ? (kova_cancel_shield_state_t){rec->cancel_shield_deadline, rec->cancel_shield_depth}
               : (kova_cancel_shield_state_t){0};
}

void kova_task_restore_shield(kova_cancel_shield_state_t state) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec) return;
    rec->cancel_shield_depth = state.depth;
    rec->cancel_shield_deadline = state.deadline_ns;
    rec->shield_cancel.deadline_ns = state.deadline_ns > INT64_MAX ? INT64_MAX : (int64_t)state.deadline_ns;
}

uint64_t kova_cancel_shield_enter(uint64_t timeout_ns) {
    kova_cancel_shield_state_t state = kova_task_shield_state();
    if (!bound_rec) return 0;
    if (state.depth == UINT32_MAX) kova_rt_fatal_trap("cancel shield nesting overflow");
    uint64_t previous = state.deadline_ns;
    uint64_t now = kova_monotonic_now_ns();
    uint64_t deadline = timeout_ns > UINT64_MAX - now ? UINT64_MAX : now + timeout_ns;
    if (!previous || deadline < previous) state.deadline_ns = deadline ? deadline : 1;
    ++state.depth;
    kova_task_restore_shield(state);
    return previous;
}

void kova_cancel_shield_leave(uint64_t prev_deadline_ns) {
    kova_cancel_shield_state_t state = kova_task_shield_state();
    if (!bound_rec) return;
    if (!state.depth) kova_rt_fatal_trap("cancel shield leave without enter");
    kova_task_restore_shield((kova_cancel_shield_state_t){prev_deadline_ns, state.depth - 1});
}

kova_cancel_state_t* kova_task_ambient_cancel(void) {
    return bound_rec && bound_rec->cancel_shield_depth ? NULL : kova_current_frame()->cancel_state;
}

kova_cancel_state_t* kova_task_io_cancel(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (rec && rec->cancel_shield_depth) return &rec->shield_cancel;
    kova_cancel_state_t* inherited = kova_current_frame()->cancel_state;
    return inherited ? inherited : rec ? &rec->task_cancel : NULL;
}

static void target_wake(kova_wake_target_t* target) { notify_target(target, false); }

static const kova_wake_ops_t episode_ops = {target_retain, target_release, target_wake};

void kova_waker_retain(kova_carrier_waker_t waker) {
    if (waker.target) waker.ops->retain(waker.target);
}
void kova_waker_release(kova_carrier_waker_t waker) {
    if (waker.target) waker.ops->release(waker.target);
}
void kova_waker_wake(kova_carrier_waker_t waker) {
    if (waker.target) waker.ops->wake(waker.target);
}

void kova_deadline_insert(kova_deadline_queue_t* queue, kova_wake_target_t* target, uint64_t deadline_ns) {
    kova_wake_target_t** link = &queue->head;
    kova_wake_target_t* prev = NULL;
    while (*link && (*link)->deadline_ns <= deadline_ns) {
        prev = *link;
        link = &prev->timer_next;
    }
    target_retain(target);
    target->deadline_ns = deadline_ns;
    target->timer_queue = queue;
    target->timer_prev = prev;
    target->timer_next = *link;
    if (*link) (*link)->timer_prev = target;
    *link = target;
}

static void deadline_unlink(kova_deadline_queue_t* queue, kova_wake_target_t* target) {
    if (target->timer_prev) target->timer_prev->timer_next = target->timer_next;
    else queue->head = target->timer_next;
    if (target->timer_next) target->timer_next->timer_prev = target->timer_prev;
    target->timer_prev = target->timer_next = NULL;
    target->timer_queue = NULL;
}

bool kova_deadline_remove(kova_deadline_queue_t* queue, kova_wake_target_t* target) {
    if (target->timer_queue != queue) return false;
    deadline_unlink(queue, target);
    target_release(target);
    return true;
}

uint64_t kova_deadline_next(const kova_deadline_queue_t* queue) {
    return queue->head ? queue->head->deadline_ns : 0;
}

kova_wake_target_t* kova_deadline_pop(kova_deadline_queue_t* queue, uint64_t now_ns) {
    kova_wake_target_t* target = queue->head;
    if (!target || target->deadline_ns > now_ns) return NULL;
    deadline_unlink(queue, target);
    return target;
}

void kova_deadline_deliver(kova_wake_target_t* target) {
    notify_target(target, true);
    target_release(target);
}

static kova_carrier_waker_t carrier_arm(kova_exec_rec_t* rec) {
    kova_os_mutex_lock(&rec->gate);
    if (rec->phase != KOVA_CARRIER_RUNNING || rec->episode) {
        kova_os_mutex_unlock(&rec->gate);
        return (kova_carrier_waker_t){0};
    }
    kova_wake_target_t* target;
    if (atomic_exchange_explicit(&rec->park_target.available, false,
                                 memory_order_acquire)) {
        target = &rec->park_target;
        target->heap_allocated = false;
    } else {
        target = calloc(1, sizeof(*target));
        if (!target) {
            kova_os_mutex_unlock(&rec->gate);
            return (kova_carrier_waker_t){0};
        }
        target->heap_allocated = true;
        atomic_init(&target->available, false);
    }
    atomic_init(&target->refs, 2); /* Waiter and armed carrier. */
    target->timer_queue = NULL;
    target->timer_prev = NULL;
    target->timer_next = NULL;
    target->deadline_ns = 0;
    kova_exec_retain(rec);
    target->carrier = rec;
    target->episode_id = ++rec->episode_id;
    rec->episode = target;
    rec->phase = KOVA_CARRIER_PARKING;
    rec->pending_wake = false;
    rec->deadline_ns = 0;
    kova_os_mutex_unlock(&rec->gate);
    return (kova_carrier_waker_t){target, &episode_ops};
}

static bool carrier_park_mode(kova_exec_rec_t* rec, kova_carrier_waker_t waker,
                               uint64_t deadline_ns, bool interruptible) {
    if (waker.ops != &episode_ops || waker.target->carrier != rec) return false;
    if (kova_trap_policy_active()) kova_rt_fatal_trap("ErrorManager.decide cannot suspend");
    kova_os_mutex_lock(&rec->gate);
    if (!episode_matches(rec, waker.target) || rec->phase != KOVA_CARRIER_PARKING) {
        kova_os_mutex_unlock(&rec->gate);
        return false;
    }
    if (interruptible) {
        if (!rec->cancel_shield_depth && kova_task_exec_canceled(rec)) {
            rec->phase = KOVA_CARRIER_RUNNING;
            kova_os_mutex_unlock(&rec->gate);
            return false;
        }
        uint64_t shield_deadline = rec->cancel_shield_deadline;
        if (shield_deadline && (!deadline_ns || shield_deadline < deadline_ns)) {
            deadline_ns = shield_deadline;
        }
        rec->interruptible_park = !rec->cancel_shield_depth;
    }
    if (!rec->pending_wake && (!deadline_ns || kova_monotonic_now_ns() < deadline_ns)) {
        if (rec == systemstack_running) {
            kova_os_mutex_unlock(&rec->gate);
            kova_rt_fatal_trap("systemstack callback cannot suspend");
        }
        rec->deadline_ns = deadline_ns;
        if (rec->observer || rec->coroutine) {
            kova_os_mutex_unlock(&rec->gate);
            if (rec->observer) rec->observer(rec->observer_arg, KOVA_SWITCH_BEFORE_PARK);
            if (rec->coroutine) kova_stack_switch(&rec->machine, rec->scheduler, false);
            kova_os_mutex_lock(&rec->gate);
        }
        if (!rec->coroutine && !rec->pending_wake) {
            rec->phase = KOVA_CARRIER_PARKED;
            while (rec->phase == KOVA_CARRIER_PARKED &&
                   kova_os_cond_wait(&rec->thread_cond, &rec->gate, deadline_ns)) {
                /* Spurious wakes only recheck the phase. */
            }
        }
    }
    bool notified = rec->pending_wake;
    rec->interruptible_park = false;
    rec->phase = KOVA_CARRIER_RUNNING;
    kova_os_mutex_unlock(&rec->gate);
    return notified;
}

static bool carrier_park(kova_exec_rec_t* rec, kova_carrier_waker_t waker, uint64_t deadline_ns) {
    return carrier_park_mode(rec, waker, deadline_ns, false);
}

static void carrier_disarm(kova_exec_rec_t* rec, kova_carrier_waker_t waker) {
    if (waker.ops != &episode_ops || waker.target->carrier != rec) return;
    kova_os_mutex_lock(&rec->gate);
    bool armed = episode_matches(rec, waker.target);
    if (armed) {
        rec->episode = NULL;
        rec->phase = KOVA_CARRIER_RUNNING;
    }
    kova_os_mutex_unlock(&rec->gate);
    if (armed) target_release(waker.target);
}

static kova_context_frame_t** carrier_frame_slot(kova_exec_rec_t* rec) {
    if (bound_rec) return &rec->frame;
    if (!thread_frame_current) thread_frame_current = &thread_frame;
    return &thread_frame_current;
}

static const kova_carrier_hooks_t thread_hooks = {
    carrier_arm, carrier_park, carrier_disarm, carrier_frame_slot, false,
};
static const kova_carrier_hooks_t coro_hooks = {
    carrier_arm, carrier_park, carrier_disarm, carrier_frame_slot, true,
};

static void mark_done(kova_exec_rec_t* rec) {
    kova_os_mutex_lock(&rec->gate);
    kova_wake_target_t* armed = rec->episode;
    rec->episode = NULL;
    rec->phase = KOVA_CARRIER_DONE;
    kova_os_mutex_unlock(&rec->gate);
    if (armed) target_release(armed);
}

static void root_dispose(void* arg) {
    kova_exec_rec_t* rec = arg;
    mark_done(rec);
    kova_exec_release(rec);
}

#if defined(_WIN32)
static INIT_ONCE root_once = INIT_ONCE_STATIC_INIT;
static DWORD root_key;

static void CALLBACK root_destructor(void* arg) { root_dispose(arg); }
static BOOL CALLBACK root_init(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    root_key = FlsAlloc(root_destructor);
    return root_key != FLS_OUT_OF_INDEXES;
}

static kova_exec_rec_t* thread_root(void) {
    if (!InitOnceExecuteOnce(&root_once, root_init, NULL, NULL)) abort();
    kova_exec_rec_t* rec = FlsGetValue(root_key);
    if (!rec) {
        rec = exec_alloc(false, NULL);
        if (!rec || !FlsSetValue(root_key, rec)) abort();
    }
    return rec;
}
#else
static pthread_once_t root_once = PTHREAD_ONCE_INIT;
static pthread_key_t root_key;

static void root_init(void) {
    if (pthread_key_create(&root_key, root_dispose)) abort();
}

static kova_exec_rec_t* thread_root(void) {
    if (pthread_once(&root_once, root_init)) abort();
    kova_exec_rec_t* rec = pthread_getspecific(root_key);
    if (!rec) {
        rec = exec_alloc(false, NULL);
        if (!rec || pthread_setspecific(root_key, rec)) abort();
    }
    return rec;
}
#endif

kova_current_carrier_t kova_current_carrier(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec) rec = thread_root();
    return (kova_current_carrier_t){rec, rec->coroutine ? &coro_hooks : &thread_hooks};
}

kova_context_frame_t** kova_current_frame_slot(void) {
    return carrier_frame_slot(bound_rec);
}

kova_context_frame_t* kova_current_frame(void) { return *kova_current_frame_slot(); }

kova_carrier_waker_t kova_coro_arm_waker(void) {
    kova_current_carrier_t current = kova_current_carrier();
    return current.hooks->arm(current.carrier);
}

bool kova_coro_park_with_waker(kova_carrier_waker_t waker, uint64_t deadline_ns) {
    if (!waker.target) return false;
    kova_current_carrier_t current = kova_current_carrier();
    return current.hooks->park(current.carrier, waker, deadline_ns);
}

bool kova_coro_park_interruptible(kova_carrier_waker_t waker, uint64_t deadline_ns) {
    if (!waker.target) return false;
    kova_current_carrier_t current = kova_current_carrier();
    bool notified = carrier_park_mode(current.carrier, waker, deadline_ns, true);
    return notified && !kova_task_is_canceled();
}

void kova_coro_disarm_waker(kova_carrier_waker_t waker) {
    if (!waker.target) return;
    kova_current_carrier_t current = kova_current_carrier();
    current.hooks->disarm(current.carrier, waker);
}

bool kova_wait_op_init(kova_wait_op_t* op) {
    kova_wait_gate_init(&op->gate);
    op->outcome = KOVA_WAIT_PENDING;
    op->winning_arm = KOVA_WAIT_NO_ARM;
    op->result = 0;
    op->user = NULL;
    op->waker = kova_coro_arm_waker();
    if (op->waker.target) return true;
    kova_wait_gate_destroy(&op->gate);
    return false;
}

void kova_wait_op_destroy(kova_wait_op_t* op) {
    kova_coro_disarm_waker(op->waker);
    kova_waker_release(op->waker);
    kova_wait_gate_destroy(&op->gate);
}

static kova_wait_outcome_t wait_op_park(kova_wait_op_t* op, uint64_t deadline_ns,
                                        bool interruptible) {
    bool pending;
    if (kova_wait_gate_trylock(&op->gate)) {
        pending = op->outcome == KOVA_WAIT_PENDING;
        kova_wait_gate_unlock(&op->gate);
    } else {
        kova_wait_gate_lock(&op->gate);
        pending = op->outcome == KOVA_WAIT_PENDING;
        kova_wait_gate_unlock(&op->gate);
    }
    bool notified = pending && (interruptible
        ? kova_coro_park_interruptible(op->waker, deadline_ns)
        : kova_coro_park_with_waker(op->waker, deadline_ns));
    kova_wait_gate_lock(&op->gate);
    if (pending && op->outcome == KOVA_WAIT_PENDING && !notified) {
        op->outcome = interruptible && kova_task_is_canceled() ? KOVA_WAIT_CANCELED : KOVA_WAIT_TIMED_OUT;
    }
    kova_wait_outcome_t outcome = op->outcome;
    kova_wait_gate_unlock(&op->gate);
    return outcome;
}

kova_wait_outcome_t kova_wait_op_park(kova_wait_op_t* op, uint64_t deadline_ns) {
    return wait_op_park(op, deadline_ns, true);
}

kova_wait_outcome_t kova_wait_op_park_uninterruptible(kova_wait_op_t* op) {
    return wait_op_park(op, 0, false);
}

kova_carrier_waker_t kova_wait_op_claim_locked(kova_wait_op_t* op, kova_wait_outcome_t outcome,
                                               size_t arm_index, uintptr_t result) {
    if (op->outcome != KOVA_WAIT_PENDING || outcome == KOVA_WAIT_PENDING) {
        return (kova_carrier_waker_t){0};
    }
    op->winning_arm = arm_index;
    op->result = result;
    op->outcome = outcome;
    kova_waker_retain(op->waker);
    return op->waker;
}

bool kova_wait_op_try_complete(kova_wait_op_t* op, kova_wait_outcome_t outcome,
                               size_t arm_index, uintptr_t result) {
    if (!kova_wait_gate_trylock(&op->gate)) kova_wait_gate_lock(&op->gate);
    kova_carrier_waker_t notification = kova_wait_op_claim_locked(op, outcome, arm_index, result);
    kova_wait_gate_unlock(&op->gate);
    bool won = notification.target != NULL;
    kova_waker_wake(notification);
    kova_waker_release(notification);
    return won;
}

void kova_carrier_wait_queue_init(kova_carrier_wait_queue_t* queue) {
    *queue = (kova_carrier_wait_queue_t){0};
}

void kova_carrier_wait_queue_push(kova_carrier_wait_queue_t* queue, kova_carrier_wait_node_t* node) {
    if (node->queue) abort();
    atomic_store_explicit(&node->done, 0, memory_order_relaxed);
    node->queue = queue;
    node->prev = queue->tail;
    node->next = NULL;
    if (queue->tail) queue->tail->next = node;
    else queue->head = node;
    queue->tail = node;
    ++queue->count;
}

bool kova_carrier_wait_queue_remove(kova_carrier_wait_queue_t* queue, kova_carrier_wait_node_t* node) {
    if (node->queue != queue) return false;
    if (node->prev) node->prev->next = node->next;
    else queue->head = node->next;
    if (node->next) node->next->prev = node->prev;
    else queue->tail = node->prev;
    node->prev = node->next = NULL;
    node->queue = NULL;
    --queue->count;
    return true;
}

static kova_exec_rec_t* exec_create(bool coroutine, kova_coro_fn_t fn, void* arg,
                                   kova_exec_rec_t* recycled) {
    kova_exec_rec_t* rec = exec_alloc(coroutine, recycled);
    if (!rec) return NULL;
    rec->machine.coro.fn = fn;
    rec->machine.coro.arg = arg;
    const kova_context_frame_t* parent = kova_current_frame();
    rec->root_frame = *parent;
    // A virtual thread can start after the parent's scoped arena is disposed.
    if (coroutine) rec->root_frame.mem_mgr = NULL;
    rec->root_frame.shared_write_lock_depth = 0;
    return rec;
}

bool kova_exec_cache_init(kova_exec_cache_t* cache) {
    cache->head = NULL;
    return kova_os_mutex_init(&cache->gate);
}

void kova_exec_cache_destroy(kova_exec_cache_t* cache) {
    kova_os_mutex_destroy(&cache->gate);
}

kova_exec_rec_t* kova_exec_create(kova_coro_fn_t fn, void* arg, kova_stack_pool_t* pool,
                                        kova_exec_cache_t* cache) {
    kova_exec_rec_t* recycled = NULL;
    if (cache && kova_stack_can_cache_locally(pool)) {
        kova_os_mutex_lock(&cache->gate);
        recycled = cache->head;
        if (recycled) {
            cache->head = recycled->cache_next;
            if (pool) {
                atomic_fetch_sub_explicit(&pool->carrier_cached, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&pool->carrier_reused, 1, memory_order_relaxed);
            }
        }
        kova_os_mutex_unlock(&cache->gate);
        if (recycled) recycled->cache_next = NULL;
    }
    kova_stack_t* stack = recycled ? recycled->stack : kova_stack_acquire(pool);
    if (!stack) return NULL;
    kova_exec_rec_t* rec = exec_create(true, fn, arg, recycled);
    if (!rec) {
        kova_stack_release(pool, stack);
        return NULL;
    }
    rec->pool = pool;
    rec->stack = stack;
    kova_stack_prepare(stack, &rec->machine);
    return rec;
}

kova_exec_rec_t* kova_exec_create_deferred(kova_coro_fn_t fn, void* arg, kova_stack_pool_t* pool) {
    kova_exec_rec_t* rec = exec_create(true, fn, arg, NULL);
    if (!rec) return NULL;
    rec->pool = pool;
    rec->freeze_eligible = true;
    rec->stack = NULL;
    return rec;
}

void kova_exec_bind_shared(kova_exec_rec_t* rec, kova_stack_t* stack, void* home, bool worker_home) {
    rec->home = home;
    rec->home_is_worker = worker_home;
    rec->stack = stack;
    rec->on_shared_stack = true;
    kova_stack_prepare(stack, &rec->machine);
}

bool kova_exec_is_frozen(const kova_exec_rec_t* rec) { return rec && rec->frozen; }
bool kova_exec_on_shared_stack(const kova_exec_rec_t* rec) { return rec && rec->on_shared_stack; }
int32_t kova_exec_freeze_pin_depth(const kova_exec_rec_t* rec) { return rec ? rec->freeze_pin_depth : 0; }
void* kova_exec_home(const kova_exec_rec_t* rec) { return rec ? rec->home : NULL; }
bool kova_exec_home_is_worker(const kova_exec_rec_t* rec) { return rec && rec->home_is_worker; }
bool kova_exec_freezable(const kova_exec_rec_t* rec) { return rec && rec->freeze_eligible; }
kova_stack_t* kova_exec_stack(const kova_exec_rec_t* rec) { return rec ? rec->stack : NULL; }

void kova_exec_promote(kova_exec_rec_t* rec) {
    if (!rec || !rec->on_shared_stack) return;
    /* The running frames stay at the same virtual addresses; only ownership
     * changes, so no copy or pointer fixup is needed. */
    rec->on_shared_stack = false;
}

bool kova_exec_thaw(kova_exec_rec_t* rec, kova_stack_t* stack) {
    if (!rec || !rec->frozen || !stack || rec->frozen_stack != stack) return false;
    memcpy(rec->frozen_base, rec->frozen_buf, rec->frozen_bytes);
    free(rec->frozen_buf);
    size_t bytes = rec->frozen_bytes;
    rec->frozen_buf = NULL;
    rec->frozen_bytes = 0;
    rec->frozen = false;
    rec->stack = stack;
    rec->on_shared_stack = true;
    kova_stack_attach(stack, &rec->machine);
    kova_stack_pool_note_thaw(rec->pool, bytes);
    return true;
}

void kova_exec_attach(kova_exec_rec_t* rec, void* owner, const kova_exec_scheduler_ops_t* ops) {
    rec->owner = owner;
    rec->scheduler_ops = ops;
}

kova_coro_t* kova_exec_legacy_coro(kova_exec_rec_t* rec) { return &rec->machine.coro; }
kova_exec_rec_t* kova_exec_from_legacy_coro(kova_coro_t* coro) { return (kova_exec_rec_t*)coro; }

kova_exec_rec_t* kova_exec_create_thread(kova_coro_fn_t fn, void* arg) {
    return exec_create(false, fn, arg, NULL);
}

void kova_exec_run_thread(kova_exec_rec_t* rec) {
    kova_exec_rec_t* root = bound_rec;
    bound_rec = rec;
    if (rec->machine.coro.fn) rec->machine.coro.fn(rec->machine.coro.arg);
    bound_rec = root;
    mark_done(rec);
}

void kova_exec_dispose(kova_exec_rec_t* rec) {
    if (rec->coroutine) {
        if (rec->frozen_buf) {
            free(rec->frozen_buf);
            rec->frozen_buf = NULL;
            rec->frozen = false;
        }
        /* A shared fixed-VA stack stays owned by its home worker until the
         * scheduler is destroyed. */
        if (!rec->on_shared_stack && rec->stack) kova_stack_release(rec->pool, rec->stack);
        rec->stack = NULL;
    }
    kova_exec_release(rec);
}

void kova_exec_recycle(kova_exec_rec_t* rec, kova_exec_cache_t* cache) {
    if (!cache || !rec->stack || rec->freeze_eligible || !kova_stack_can_cache_locally(rec->pool) ||
        atomic_load_explicit(&rec->refs, memory_order_acquire) != 1) {
        /* A stale waker may still retain the record after its stack is idle. */
        kova_exec_dispose(rec);
        return;
    }
    bool full;
    kova_os_mutex_lock(&cache->gate);
    kova_exec_rec_t* head = cache->head;
    full = head && head->cache_depth == KOVA_EXEC_CACHE_CAPACITY;
    if (!full) {
        rec->cache_next = head;
        rec->cache_depth = head ? head->cache_depth + 1 : 1;
        if (rec->pool) atomic_fetch_add_explicit(&rec->pool->carrier_cached, 1, memory_order_relaxed);
        cache->head = rec;
    }
    kova_os_mutex_unlock(&cache->gate);
    if (full) kova_exec_dispose(rec);
}

size_t kova_exec_cache_clear(kova_exec_cache_t* cache) {
    kova_os_mutex_lock(&cache->gate);
    kova_exec_rec_t* rec = cache->head;
    cache->head = NULL;
    kova_os_mutex_unlock(&cache->gate);
    size_t count = 0;
    while (rec) {
        kova_exec_rec_t* next = rec->cache_next;
        rec->cache_next = NULL;
        if (rec->pool) atomic_fetch_sub_explicit(&rec->pool->carrier_cached, 1, memory_order_relaxed);
        kova_stack_release_uncached(rec->pool, rec->stack);
        kova_exec_release(rec);
        rec = next;
        ++count;
    }
    return count;
}

void kova_exec_entry(void) {
    kova_exec_rec_t* rec = bound_rec;
    kova_stack_first_entry(&rec->machine);
    if (rec->machine.coro.fn) rec->machine.coro.fn(rec->machine.coro.arg);
    rec->machine.coro.finished = true;
    kova_stack_switch(&rec->machine, rec->scheduler, true);
    /* Only a pooled Win32 Fiber returns here, on its next lease. */
}

void kova_carrier_copy_stack_bounds(kova_machine_ctx_t* ctx) {
    const kova_machine_ctx_t* active = NULL;
    if (kova_carrier_on_coro_stack()) active = &bound_rec->machine;
    else if (systemstack_running) active = native_scheduler;
    if (active) {
        ctx->stack_bottom = active->stack_bottom;
        ctx->stack_bytes = active->stack_bytes;
        ctx->stack_limit = active->stack_limit;
    }
}

/* Copy the live slice of a parked fixed-VA execution stack into the heap. The
 * caller holds the carrier gate, so no foreign waker can publish the task
 * READY while the copy is in flight. */
static bool freeze_record(kova_exec_rec_t* rec) {
#if KOVA_CORO_FREEZE_SUPPORTED
    if (!rec->stack) return false;
    void* sp = kova_stack_sp(&rec->machine);
    if (!sp) return false;
    uintptr_t low = (uintptr_t)kova_stack_usable_low(rec->stack);
    uintptr_t top = (uintptr_t)kova_stack_usable_top(rec->stack);
    uintptr_t start = (uintptr_t)sp;
#if defined(__x86_64__)
    /* The SysV red zone may hold live locals below the saved stack pointer. */
    const size_t redzone = 128;
#else
    const size_t redzone = 64;
#endif
    start = start > low + redzone ? start - redzone : low;
    start &= ~(uintptr_t)15;
    if (start > top) return false;
    size_t used = (size_t)(top - start);
    if (!used) return false;
    void* copy = malloc(used);
    if (!copy) return false;
    memcpy(copy, (void*)start, used);
    rec->frozen_stack = rec->stack;
    rec->frozen_base = (void*)start;
    rec->frozen_buf = copy;
    rec->frozen_bytes = used;
    rec->frozen = true;
    rec->stack = NULL;
    rec->on_shared_stack = false;
    kova_stack_pool_note_freeze(rec->pool, used);
    return true;
#else
    (void)rec;
    return false;
#endif
}

bool kova_exec_dispatch(kova_exec_rec_t* rec, kova_machine_ctx_t* scheduler) {
    kova_os_mutex_lock(&rec->gate);
    if (rec->phase != KOVA_CARRIER_READY) abort();
    rec->phase = KOVA_CARRIER_RUNNING;
    rec->scheduler = scheduler;
    kova_os_mutex_unlock(&rec->gate);

    kova_exec_rec_t* root = bound_rec;
    kova_machine_ctx_t* previous_native = native_scheduler;
    if (scheduler->native_stack) native_scheduler = scheduler;
    bound_rec = rec;
    kova_stack_switch(scheduler, &rec->machine, false);
    /* The native dispatcher services requests directly, including those
     * from a coroutine nested inside another local scheduler. Keep the
     * task bound and resume it without a READY transition or migration. */
    while (systemstack_pending) {
        systemstack_request_t* request = systemstack_pending;
        systemstack_pending = NULL;
        kova_exec_rec_t* caller = request->caller;
        kova_exec_rec_t* previous_running = systemstack_running;
        systemstack_running = caller;
        /* An unhandled callback trap must stay on the native stack until it
         * terminates. A callback may create its own isolation boundary. */
        struct kova_isolation_frame* boundary = caller->isolation.isolation_top;
        caller->isolation.isolation_top = NULL;
        request->result = request->fn(request->arg);
        caller->isolation.isolation_top = boundary;
        systemstack_running = previous_running;
        kova_stack_switch(scheduler, &caller->machine, false);
    }
    native_scheduler = previous_native;
    bound_rec = root;
    if (rec->observer) rec->observer(rec->observer_arg, KOVA_SWITCH_AFTER_RETURN);

    if (rec->machine.coro.finished) {
        mark_done(rec);
        return true;
    }

    kova_os_mutex_lock(&rec->gate);
    bool ready = true;
    if (rec->phase == KOVA_CARRIER_PARKING && !rec->pending_wake) {
        if (!rec->deadline_ns || kova_monotonic_now_ns() < rec->deadline_ns) {
            if (rec->freeze_eligible && rec->on_shared_stack && rec->freeze_pin_depth == 0) {
                (void)freeze_record(rec);
            } else if (rec->stack && !rec->on_shared_stack && rec->pool &&
                       rec->pool->reclaim_watermark != KOVA_STACK_RECLAIM_DISABLED) {
                void* sp = kova_stack_sp(&rec->machine);
                size_t pages = kova_stack_reclaim_below_sp(rec->stack, sp);
                if (pages) kova_stack_pool_note_reclaim(rec->pool, pages);
            }
            rec->phase = KOVA_CARRIER_PARKED;
            ready = false;
            if (rec->deadline_ns) {
                rec->scheduler_ops->deadline_add(rec->owner, rec->episode, rec->deadline_ns);
            }
        }
    }
    if (ready) {
        /* A freeze-eligible task may return RUNNING (yield), with a concurrent
         * pending wake, or after its deadline expired. It must not remain on
         * the shared fixed-VA stack while another task can be dispatched over
         * it. Freeze inline before publishing READY; if the copy is impossible
         * the scheduler promotes it off *shared instead. */
        if (rec->freeze_eligible && rec->on_shared_stack && rec->freeze_pin_depth == 0) {
            (void)freeze_record(rec);
        }
        rec->phase = KOVA_CARRIER_READY;
    }
    kova_os_mutex_unlock(&rec->gate);
    if (ready) rec->scheduler_ops->ready(rec->owner, rec);
    return false;
}

void kova_carrier_yield(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec || !rec->coroutine) return;
    if (rec == systemstack_running) kova_rt_fatal_trap("systemstack callback cannot suspend");
    if (kova_trap_policy_active()) kova_rt_fatal_trap("ErrorManager.decide cannot suspend");
    kova_os_mutex_lock(&rec->gate);
    bool running = rec->phase == KOVA_CARRIER_RUNNING;
    kova_os_mutex_unlock(&rec->gate);
    if (running) kova_stack_switch(&rec->machine, rec->scheduler, false);
}

void kova_carrier_set_switch_observer(kova_switch_observer_t observer, void* arg) {
    kova_exec_rec_t* rec = kova_current_carrier().carrier;
    rec->observer = observer;
    rec->observer_arg = arg;
}

bool kova_carrier_is_coroutine(void) {
    return bound_rec && bound_rec->coroutine;
}

bool kova_carrier_may_freeze(void) {
    kova_exec_rec_t* rec = bound_rec;
    return rec && rec->coroutine && rec->freeze_eligible;
}

void kova_coro_pin_freeze(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec || !rec->coroutine) return;
    ++rec->freeze_pin_depth;
}

void kova_coro_unpin_freeze(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec || !rec->coroutine || rec->freeze_pin_depth <= 0) return;
    --rec->freeze_pin_depth;
}

kova_wait_op_t* kova_carrier_acquire_wait_op(bool* is_inline) {
    *is_inline = false;
    kova_exec_rec_t* rec = bound_rec;
    kova_wait_op_t* op;
    if (rec && rec->coroutine && !rec->inline_wait_op_used) {
        rec->inline_wait_op_used = true;
        op = &rec->inline_wait_op;
        *is_inline = true;
    } else {
        op = calloc(1, sizeof(*op));
        if (!op) return NULL;
    }
    if (!kova_wait_op_init(op)) {
        if (*is_inline) rec->inline_wait_op_used = false;
        else free(op);
        return NULL;
    }
    return op;
}

void kova_carrier_release_wait_op(kova_wait_op_t* op, bool is_inline) {
    if (!op) return;
    kova_wait_op_destroy(op);
    if (is_inline) {
        kova_exec_rec_t* rec = bound_rec;
        if (rec && op == &rec->inline_wait_op) rec->inline_wait_op_used = false;
    } else {
        free(op);
    }
}

kova_carrier_wait_node_t* kova_carrier_inline_wait_node(void) {
    kova_exec_rec_t* rec = bound_rec;
    if (!rec || !rec->coroutine) return NULL;
    kova_carrier_wait_node_t* node = &rec->inline_wait_node;
    *node = (kova_carrier_wait_node_t){0};
    return node;
}

kova_carrier_phase_t kova_carrier_waker_phase(kova_carrier_waker_t waker) {
    if (waker.ops != &episode_ops) return KOVA_CARRIER_DONE;
    kova_exec_rec_t* rec = waker.target->carrier;
    kova_os_mutex_lock(&rec->gate);
    kova_carrier_phase_t phase = episode_matches(rec, waker.target) ? rec->phase : KOVA_CARRIER_DONE;
    kova_os_mutex_unlock(&rec->gate);
    return phase;
}
