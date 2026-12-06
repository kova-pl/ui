#include "kova/runtime/rt_conc.h"
#include "kova/runtime/rt_internal.h"
#include "kova/runtime/rt_kova_abi.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <malloc.h>
#endif

void kova_wait_queue_init(kova_wait_queue_t* q) { memset(q, 0, sizeof(*q)); }

void kova_wait_queue_push(kova_wait_queue_t* q, kova_wait_node_t* node) {
    node->next = NULL;
    node->woken = false;
    if (!q->tail) {
        q->head = q->tail = node;
    } else {
        q->tail->next = node;
        q->tail = node;
    }
    q->count++;
}

bool kova_wait_queue_remove(kova_wait_queue_t* q, kova_wait_node_t* node) {
    kova_wait_node_t* prev = NULL;
    kova_wait_node_t* cur = q->head;
    while (cur) {
        if (cur == node) {
            if (prev) prev->next = cur->next;
            else q->head = cur->next;
            if (q->tail == cur) q->tail = prev;
            cur->next = NULL;
            q->count--;
            return true;
        }
        prev = cur;
        cur = cur->next;
    }
    return false;
}

bool kova_wait_queue_wake_one(kova_wait_queue_t* q) {
    if (!q->head) return false;
    kova_wait_node_t* n = q->head;
    q->head = n->next;
    if (!q->head) q->tail = NULL;
    n->next = NULL;
    q->count--;
    n->woken = true;
    if (n->waker.wake_fn) n->waker.wake_fn(n->waker.carrier_ctx);
    return true;
}

size_t kova_wait_queue_wake_all(kova_wait_queue_t* q) {
    size_t woken = 0;
    while (kova_wait_queue_wake_one(q)) woken++;
    return woken;
}

/* Only live subscriptions enter the registry. A child with no waiters
 * needs no registration or destructor, and a parent never retains a child
 * stack address after its last subscription is removed. */
struct kova_cancel_subscription {
    kova_cancel_subscription_t* prev;
    kova_cancel_subscription_t* next;
    kova_cancel_state_t* state;
    kova_exec_rec_t* task;
    kova_cancel_notify_fn notify;
    void* arg;
    bool linked;
    bool firing;
};

static kova_os_mutex_t cancel_gate;
static kova_os_cond_t cancel_drained;
static kova_cancel_subscription_t* subscriptions;

typedef struct {
    kova_os_mutex_t gate;
    kova_carrier_wait_queue_t queue;
    struct flight_entry* flights;
} sync_source_t;

/* Legacy stack-allocated primitives retain their ABI and need no destructor.
 * Their predicates and intrusive waiters share a lock selected by address. */
#define SYNC_SHARDS 64
static sync_source_t shards[SYNC_SHARDS];

static bool source_init(sync_source_t* source) {
    kova_carrier_wait_queue_init(&source->queue);
    source->flights = NULL;
    return kova_os_mutex_init(&source->gate);
}

static void sync_init(void) {
    if (!kova_os_mutex_init(&cancel_gate) || !kova_os_cond_init(&cancel_drained)) abort();
    for (size_t i = 0; i < SYNC_SHARDS; ++i) {
        if (!source_init(&shards[i])) abort();
    }
}

#if defined(_WIN32)
static BOOL CALLBACK sync_init_win(PINIT_ONCE once, PVOID arg, PVOID* context) {
    (void)once;
    (void)arg;
    (void)context;
    sync_init();
    return TRUE;
}

static void sync_ensure_init(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    if (!InitOnceExecuteOnce(&once, sync_init_win, NULL, NULL)) abort();
}
#else
static void sync_ensure_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (pthread_once(&once, sync_init)) abort();
}
#endif

static bool cancel_is_set_locked(const kova_cancel_state_t* cs) {
    for (; cs; cs = cs->shielded ? NULL : cs->parent) {
        if (cs->canceled) return true;
    }
    return false;
}

static void cancel_unlink_locked(kova_cancel_subscription_t* sub) {
    if (sub->prev) sub->prev->next = sub->next;
    else subscriptions = sub->next;
    if (sub->next) sub->next->prev = sub->prev;
    sub->linked = false;
}

static bool cancel_attach(kova_cancel_subscription_t* sub, kova_cancel_state_t* state,
                          kova_exec_rec_t* task, kova_cancel_notify_fn notify, void* arg) {
    *sub = (kova_cancel_subscription_t){.state = state, .task = task, .notify = notify, .arg = arg};
    if (!state) return false;
    sync_ensure_init();
    kova_os_mutex_lock(&cancel_gate);
    bool canceled = cancel_is_set_locked(state) || kova_task_exec_canceled(task);
    if (!canceled) {
        sub->next = subscriptions;
        if (subscriptions) subscriptions->prev = sub;
        subscriptions = sub;
        sub->linked = true;
    }
    kova_os_mutex_unlock(&cancel_gate);
    if (canceled) notify(arg);
    return !canceled;
}

static void cancel_detach(kova_cancel_subscription_t* sub) {
    kova_os_mutex_lock(&cancel_gate);
    if (sub->linked) cancel_unlink_locked(sub);
    while (sub->firing) kova_os_cond_wait(&cancel_drained, &cancel_gate, 0);
    kova_os_mutex_unlock(&cancel_gate);
}

void kova_cancel_init(kova_cancel_state_t* cs, kova_cancel_state_t* parent, int64_t deadline_ns) {
    memset(cs, 0, sizeof(*cs));
    cs->parent = parent;
    cs->deadline_ns = deadline_ns;
    /* Parent links and deadlines are immutable once published. */
    if (parent && parent->deadline_ns > 0 &&
        (deadline_ns <= 0 || parent->deadline_ns < deadline_ns)) {
        cs->deadline_ns = parent->deadline_ns;
    }
}

void kova_cancel_init_shielded(kova_cancel_state_t* cs, int64_t own_deadline_ns) {
    kova_cancel_init(cs, NULL, own_deadline_ns);
    cs->shielded = true;
}

static void cancel_trigger(kova_cancel_state_t* cs, kova_exec_rec_t* task) {
    if (!cs) return;
    sync_ensure_init();
    kova_os_mutex_lock(&cancel_gate);
    bool first = !cs->canceled;
    if (!first && !task) {
        kova_os_mutex_unlock(&cancel_gate);
        return;
    }
    kova_wait_queue_t legacy_waiters = {0};
    if (first) {
        cs->canceled = true;
        legacy_waiters = cs->waiters;
        kova_wait_queue_init(&cs->waiters);
    }
    kova_cancel_subscription_t* pending = NULL;
    for (kova_cancel_subscription_t* sub = subscriptions; sub;) {
        kova_cancel_subscription_t* next = sub->next;
        if ((task && sub->task == task) || (first && cancel_is_set_locked(sub->state))) {
            cancel_unlink_locked(sub);
            sub->firing = true;
            sub->next = pending;
            pending = sub;
        }
        sub = next;
    }
    kova_os_mutex_unlock(&cancel_gate);

    while (pending) {
        kova_cancel_subscription_t* sub = pending;
        pending = sub->next;
        sub->notify(sub->arg);
        kova_os_mutex_lock(&cancel_gate);
        sub->firing = false;
        kova_os_cond_broadcast(&cancel_drained);
        kova_os_mutex_unlock(&cancel_gate);
    }
    kova_wait_queue_wake_all(&legacy_waiters);
}

void kova_cancel_trigger(kova_cancel_state_t* cs) { cancel_trigger(cs, NULL); }

void kova_cancel_notify_task(kova_exec_rec_t* task, kova_cancel_state_t* task_state) {
    /* The carrier publishes sticky cancellation before we scan. Concurrent
     * attaches either join this scan or observe cancellation themselves. */
    cancel_trigger(task_state, task);
}

bool kova_cancel_is_canceled(const kova_cancel_state_t* cs) {
    if (!cs) return false;
    sync_ensure_init();
    kova_os_mutex_lock(&cancel_gate);
    bool canceled = cancel_is_set_locked(cs);
    kova_os_mutex_unlock(&cancel_gate);
    return canceled;
}

kova_cancel_subscription_t* kova_cancel_subscribe(kova_cancel_state_t* cs,
                                                  kova_cancel_notify_fn notify, void* arg) {
    if (!cs || !notify) return NULL;
    kova_cancel_subscription_t* sub = malloc(sizeof(*sub));
    if (!sub) abort();
    kova_exec_rec_t* task = cs->shielded ? NULL : kova_task_interruptible_exec();
    if (task) kova_exec_retain(task);
    if (cancel_attach(sub, cs, task, notify, arg)) return sub;
    if (task) kova_exec_release(task);
    free(sub);
    return NULL;
}

void kova_cancel_unsubscribe(kova_cancel_subscription_t* sub) {
    if (!sub) return;
    cancel_detach(sub);
    if (sub->task) kova_exec_release(sub->task);
    free(sub);
}

_Static_assert((int)KOVA_WAIT_OK == (int)KOVA_WAIT_COMPLETED, "wait status mismatch");
_Static_assert((int)KOVA_SYNC_WAIT_CANCELED == (int)KOVA_WAIT_CANCELED, "wait status mismatch");
_Static_assert((int)KOVA_SYNC_WAIT_TIMED_OUT == (int)KOVA_WAIT_TIMED_OUT, "wait status mismatch");
_Static_assert((int)KOVA_SYNC_WAIT_CLOSED == (int)KOVA_WAIT_CLOSED, "wait status mismatch");

static sync_source_t* source_for(const void* resource) {
    sync_ensure_init();
    uintptr_t addr = (uintptr_t)resource;
    return &shards[((addr >> 3) ^ (addr >> 10)) % SYNC_SHARDS];
}

typedef struct {
    uint64_t deadline;
    size_t deadline_arm;
    kova_cancel_state_t* cancel;
    size_t cancel_arm;
    kova_exec_rec_t* task;
    bool uninterruptible;
    const kova_select_arm_t* arms;
    size_t count;
} sync_limits_t;

typedef struct {
    kova_wait_op_t* op;
    sync_limits_t limits;
} sync_request_t;

typedef struct {
    sync_request_t* request;
    size_t arm;
    kova_cancel_subscription_t subscription;
} sync_cancellation_t;

typedef struct {
    bool send;
    int64_t value;
    int64_t* out;
    uint64_t wait_order;
    /* On a fixed-VA stack a foreign waker must not write through a pointer
     * that lives in the frozen slice. The value lands here and the resumed
     * task copies it out. */
    int64_t out_value;
    int64_t* deferred_out;
} channel_transfer_t;

typedef struct sync_waiter sync_waiter_t;
/* Test readiness and commit under the resource lock and the operation gate.
 * A false return must leave the predicate and caller outputs untouched. */
typedef bool (*sync_apply_fn)(sync_waiter_t*, kova_wait_outcome_t*);
struct sync_waiter {
    kova_carrier_wait_node_t* node;
    kova_carrier_wait_node_t embedded;
    sync_source_t* source;
    const void* owner;
    sync_apply_fn apply;
    void* data;
    size_t arm;
    void (*retire)(sync_waiter_t*);
    /* Bounded channels publish a relaxed waiter hint that senders and
     * receivers consult before taking the gate. The waiter that registers
     * owns the matching decrement. */
    atomic_size_t* parked_counter;
};

static void sync_cancel(void* arg) {
    sync_cancellation_t* cancel = arg;
    kova_wait_op_try_complete(cancel->request->op, KOVA_WAIT_CANCELED, cancel->arm, 0);
}

static void sync_subscribe(sync_cancellation_t* reg, sync_request_t* request,
                           size_t arm, kova_cancel_state_t* cancel) {
    reg->request = request;
    reg->arm = arm;
    cancel_attach(&reg->subscription, cancel, NULL, sync_cancel, reg);
}

static void sync_unsubscribe(sync_cancellation_t* reg) {
    if (reg->subscription.state) cancel_detach(&reg->subscription);
}

static void sync_add_deadline(sync_limits_t* limits, int64_t deadline, size_t arm) {
    if (deadline > 0 && (!limits->deadline || (uint64_t)deadline < limits->deadline)) {
        limits->deadline = (uint64_t)deadline;
        limits->deadline_arm = arm;
    }
}

static sync_limits_t sync_limits(kova_cancel_state_t* cancel, int64_t deadline) {
    sync_limits_t limits = {
        .deadline_arm = KOVA_WAIT_NO_ARM, .cancel = cancel, .cancel_arm = KOVA_WAIT_NO_ARM,
        .task = kova_task_interruptible_exec(),
    };
    uint64_t shield_deadline = kova_task_shield_state().deadline_ns;
    sync_add_deadline(&limits, shield_deadline > INT64_MAX ? INT64_MAX : (int64_t)shield_deadline,
                       KOVA_WAIT_NO_ARM);
    sync_add_deadline(&limits, deadline, KOVA_WAIT_NO_ARM);
    if (cancel) sync_add_deadline(&limits, cancel->deadline_ns, KOVA_WAIT_NO_ARM);
    return limits;
}

static bool sync_has_cancel(const sync_limits_t* limits) {
    return limits && (limits->cancel || limits->count);
}

static kova_wait_outcome_t sync_interrupted_locked(const sync_limits_t* limits, size_t* arm) {
    if (!limits) return KOVA_WAIT_PENDING;
    if (kova_task_exec_canceled(limits->task) || cancel_is_set_locked(limits->cancel)) {
        *arm = limits->cancel_arm;
        return KOVA_WAIT_CANCELED;
    }
    for (size_t i = 0; i < limits->count; ++i) {
        const kova_select_arm_t* candidate = &limits->arms[i];
        if (candidate->kind == KOVA_SELECT_CANCEL && cancel_is_set_locked(candidate->as.cancel)) {
            *arm = i;
            return KOVA_WAIT_CANCELED;
        }
    }
    if (limits->deadline && kova_monotonic_now_ns() >= limits->deadline) {
        *arm = limits->deadline_arm;
        return KOVA_WAIT_TIMED_OUT;
    }
    return KOVA_WAIT_PENDING;
}

static kova_wait_outcome_t sync_interrupted(const sync_limits_t* limits, size_t* arm) {
    bool check_cancel = sync_has_cancel(limits);
    if (check_cancel) {
        sync_ensure_init();
        kova_os_mutex_lock(&cancel_gate);
    }
    kova_wait_outcome_t outcome = sync_interrupted_locked(limits, arm);
    if (check_cancel) kova_os_mutex_unlock(&cancel_gate);
    return outcome;
}

/* Called with the source lock held. The interruption check is the commit
 * decision, serialized with other changes to the resource or wait outcome. */
static kova_wait_outcome_t sync_try_commit(sync_waiter_t* waiter,
                                           const sync_limits_t* limits, size_t* arm) {
    kova_wait_outcome_t outcome = sync_interrupted(limits, arm);
    if (outcome != KOVA_WAIT_PENDING) return outcome;
    outcome = KOVA_WAIT_COMPLETED;
    if (!waiter->apply(waiter, &outcome)) return KOVA_WAIT_PENDING;
    *arm = waiter->arm;
    return outcome;
}

static kova_wait_outcome_t sync_try_apply(sync_waiter_t* waiter, size_t* arm) {
    kova_wait_outcome_t outcome = KOVA_WAIT_COMPLETED;
    if (!waiter->apply(waiter, &outcome)) return KOVA_WAIT_PENDING;
    *arm = waiter->arm;
    return outcome;
}

static void sync_notify(kova_carrier_waker_t notification) {
    kova_waker_wake(notification);
    kova_waker_release(notification);
}

static void sync_waiter_init(sync_waiter_t* w, sync_request_t* request, size_t arm,
                             sync_source_t* source, const void* owner,
                             sync_apply_fn apply, void* data) {
    *w = (sync_waiter_t){
        .source = source, .owner = owner, .apply = apply, .data = data, .arm = arm,
    };
    w->embedded = (kova_carrier_wait_node_t){
        .op = request->op, .arm_index = arm, .owner_ctx = w, .done = 0,
    };
    w->node = &w->embedded;
}

static void sync_waiter_bind_node(sync_waiter_t* w, kova_wait_op_t* op) {
    atomic_store_explicit(&w->node->done, 0, memory_order_relaxed);
    w->node->op = op;
    w->node->arm_index = w->arm;
    w->node->owner_ctx = w;
}

static kova_carrier_waker_t sync_claim_ready(sync_waiter_t* waiter, bool* retired) {
    kova_wait_op_t* op = waiter->node->op;
    kova_carrier_waker_t notification = {0};
    static const sync_limits_t no_limits;
    sync_request_t* request = op->user;
    const sync_limits_t* limits = request ? &request->limits : &no_limits;
    size_t arm = KOVA_WAIT_NO_ARM;
    kova_wait_outcome_t outcome = sync_interrupted(limits, &arm);
    kova_wait_gate_lock(&op->gate);
    if (op->outcome == KOVA_WAIT_PENDING) {
        if (outcome == KOVA_WAIT_PENDING) outcome = sync_try_apply(waiter, &arm);
        if (outcome != KOVA_WAIT_PENDING) {
            notification = kova_wait_op_claim_locked(op, outcome, arm, 0);
        }
    }
    *retired = op->outcome != KOVA_WAIT_PENDING;
    kova_wait_gate_unlock(&op->gate);
    return notification;
}

/* Called under the source gate. done publishes the last access to the node and
 * its owner, which may be released by the blocked caller as soon as it sees it. */
static void sync_retire(sync_waiter_t* waiter) {
    kova_carrier_wait_node_t* node = waiter->node;
    if (node->queue) kova_carrier_wait_queue_remove(node->queue, node);
    if (waiter->parked_counter) {
        atomic_fetch_sub_explicit(waiter->parked_counter, 1, memory_order_release);
        waiter->parked_counter = NULL;
    }
    if (waiter->retire) waiter->retire(waiter);
    atomic_store_explicit(&node->done, 1, memory_order_release);
}

/* Drop the source lock before delivering retained notifications. */
static void sync_pump_unlock(sync_source_t* source, const void* owner) {
    for (;;) {
        kova_carrier_waker_t notifications[16];
        size_t count = 0;
        for (kova_carrier_wait_node_t* node = source->queue.head;
             node && count < sizeof(notifications) / sizeof(notifications[0]);) {
            kova_carrier_wait_node_t* next = node->next;
            sync_waiter_t* waiter = node->owner_ctx;
            if (waiter->owner == owner) {
                bool retired;
                kova_carrier_waker_t notification = sync_claim_ready(waiter, &retired);
                if (retired) sync_retire(waiter);
                if (notification.target) notifications[count++] = notification;
            }
            node = next;
        }
        kova_os_mutex_unlock(&source->gate);
        for (size_t i = 0; i < count; ++i) sync_notify(notifications[i]);
        if (count < sizeof(notifications) / sizeof(notifications[0])) return;
        kova_os_mutex_lock(&source->gate);
    }
}

static void sync_register(sync_waiter_t* waiter) {
    sync_source_t* source = waiter->source;
    kova_os_mutex_lock(&source->gate);
    kova_carrier_wait_queue_push(&source->queue, waiter->node);
    sync_pump_unlock(source, waiter->owner);
}

/* The predicate is rechecked under the same lock that publishes the node. */
static kova_carrier_waker_t sync_register_ready_locked(sync_waiter_t* waiter,
                                                        kova_carrier_wait_queue_t* queue) {
    bool retired;
    kova_carrier_waker_t notification = sync_claim_ready(waiter, &retired);
    if (retired) sync_retire(waiter);
    else kova_carrier_wait_queue_push(queue, waiter->node);
    return notification;
}

static void sync_unregister(sync_waiter_t* waiter) {
    if (atomic_load_explicit(&waiter->node->done, memory_order_acquire)) return;
    sync_source_t* source = waiter->source;
    kova_os_mutex_lock(&source->gate);
    if (!atomic_load_explicit(&waiter->node->done, memory_order_relaxed)) sync_retire(waiter);
    kova_os_mutex_unlock(&source->gate);
}

typedef struct {
    sync_waiter_t waiter;
    sync_request_t request;
    channel_transfer_t transfer;
    bool has_transfer;
} sync_frame_t;

static kova_wait_status_t sync_wait_blocking(sync_waiter_t* waiter, sync_limits_t limits,
                                             void (*register_waiter)(sync_waiter_t*),
                                             bool data_on_stack,
                                             const channel_transfer_t* transfer) {
    bool may_freeze = kova_carrier_may_freeze();
    bool pin = may_freeze && (data_on_stack || limits.cancel || limits.count);
    bool heap = may_freeze && !pin;
    if (pin) kova_coro_pin_freeze();

    kova_wait_status_t result;
    if (!heap) {
        kova_wait_op_t op;
        sync_request_t request = {.op = &op, .limits = limits};
        if (!kova_wait_op_init(request.op)) {
            if (pin) kova_coro_unpin_freeze();
            return KOVA_SYNC_WAIT_CLOSED;
        }
        request.op->user = &request;
        sync_waiter_bind_node(waiter, request.op);
        sync_cancellation_t registration;
        sync_subscribe(&registration, &request, KOVA_WAIT_NO_ARM, limits.cancel);
        register_waiter(waiter);
        kova_wait_outcome_t outcome = limits.uninterruptible
            ? kova_wait_op_park_uninterruptible(request.op)
            : kova_wait_op_park(request.op, limits.deadline);
        sync_unregister(waiter);
        sync_unsubscribe(&registration);
        kova_wait_op_destroy(request.op);
        result = (kova_wait_status_t)outcome;
    } else {
        sync_frame_t* frame = calloc(1, sizeof(*frame));
        if (!frame) {
            if (pin) kova_coro_unpin_freeze();
            return KOVA_SYNC_WAIT_CLOSED;
        }
        frame->waiter = *waiter;
        frame->waiter.node = &frame->waiter.embedded;
        frame->waiter.embedded.prev = NULL;
        frame->waiter.embedded.next = NULL;
        frame->waiter.embedded.queue = NULL;
        frame->request.limits = limits;
        if (transfer) {
            frame->transfer = *transfer;
            if (frame->transfer.out) {
                frame->transfer.deferred_out = frame->transfer.out;
                frame->transfer.out = &frame->transfer.out_value;
            }
            frame->has_transfer = true;
            frame->waiter.data = &frame->transfer;
        }
        bool inline_op = false;
        frame->request.op = kova_carrier_acquire_wait_op(&inline_op);
        if (!frame->request.op) {
            free(frame);
            if (pin) kova_coro_unpin_freeze();
            return KOVA_SYNC_WAIT_CLOSED;
        }
        frame->request.op->user = &frame->request;
        sync_waiter_bind_node(&frame->waiter, frame->request.op);
        sync_cancellation_t registration;
        sync_subscribe(&registration, &frame->request, KOVA_WAIT_NO_ARM, limits.cancel);
        register_waiter(&frame->waiter);
        kova_wait_outcome_t outcome = limits.uninterruptible
            ? kova_wait_op_park_uninterruptible(frame->request.op)
            : kova_wait_op_park(frame->request.op, limits.deadline);
        sync_unregister(&frame->waiter);
        sync_unsubscribe(&registration);
        if (outcome == KOVA_WAIT_COMPLETED && frame->has_transfer &&
            frame->transfer.deferred_out) {
            *frame->transfer.deferred_out = frame->transfer.out_value;
        }
        kova_carrier_release_wait_op(frame->request.op, inline_op);
        free(frame);
        result = (kova_wait_status_t)outcome;
    }
    if (pin) kova_coro_unpin_freeze();
    return result;
}

static kova_wait_status_t sync_wait(sync_source_t* source, const void* owner,
                                    sync_apply_fn apply, void* data,
                                    kova_cancel_state_t* cancel, int64_t deadline) {
    if (kova_task_is_canceled()) return KOVA_SYNC_WAIT_CANCELED;
    sync_waiter_t waiter = {
        .source = source, .owner = owner, .apply = apply, .data = data,
        .arm = KOVA_WAIT_NO_ARM,
    };
    waiter.node = &waiter.embedded;
    return sync_wait_blocking(&waiter, sync_limits(cancel, deadline), sync_register,
                              data != NULL, NULL);
}

static kova_wait_status_t sync_wait_fast(sync_source_t* source, const void* owner,
                                         sync_apply_fn apply, kova_cancel_state_t* cancel,
                                         int64_t deadline) {
    if (kova_task_is_canceled()) return KOVA_SYNC_WAIT_CANCELED;
    sync_waiter_t waiter = {
        .source = source, .owner = owner, .apply = apply, .arm = KOVA_WAIT_NO_ARM,
    };
    waiter.node = &waiter.embedded;
    sync_limits_t limits = sync_limits(cancel, deadline);
    size_t arm;
    kova_os_mutex_lock(&source->gate);
    kova_wait_outcome_t outcome = sync_try_commit(&waiter, &limits, &arm);
    kova_os_mutex_unlock(&source->gate);
    return outcome != KOVA_WAIT_PENDING ? (kova_wait_status_t)outcome
         : sync_wait_blocking(&waiter, limits, sync_register, false, NULL);
}

/* Bounded channels use Vyukov's lock-free MPMC ring. Each slot publishes its
 * sequence number with release ordering; producers and consumers claim a
 * position with a CAS and then rendezvous with the slot sequence.
 *
 * The physical ring is rounded up to a power of two so positions wrap without
 * the discontinuity of a non-power-of-two modulo. The caller's exact capacity
 * is still enforced by an occupancy check, so backpressure matches the
 * previous locked implementation at every capacity, not just powers of two.
 *
 * The low bit of enqueue_pos is a terminal-closed flag. close() flips it with
 * a CAS, and producer admission is the CAS that advances the remaining bits.
 * Admission and closure therefore commute linearly: a producer is either
 * rejected or admitted before the frozen head, and a receiver can tell that
 * an unpublished position below the frozen head was admitted and must finish
 * publishing before CLOSED is final.
 *
 * Sequences are doubled: slot i starts at 2*i, a producer publishes 2*pos+1,
 * and a consumer releases 2*(pos+ring_size). Plain Vyukov numbering lets the
 * published marker of position p collide with the free marker of p+1 when the
 * capacity is one, which would let a second producer overwrite a live item. */
typedef struct {
    _Alignas(64) atomic_size_t seq;
    int64_t value;
} kova_mpmc_slot_t;

struct kova_mpmc_chan {
    sync_source_t source;
    kova_carrier_wait_queue_t recv_queue;
    kova_carrier_wait_queue_t send_queue;
    uint64_t wait_order;
    size_t capacity;
    size_t ring_size;
    size_t mask;
    /* (position << 1) | closed */
    _Alignas(64) atomic_size_t enqueue_pos;
    _Alignas(64) atomic_size_t dequeue_pos;
    _Alignas(64) atomic_bool closed;
    /* Hint: parked waiters publish their presence before re-checking the ring
     * so a producer or consumer can close the lost-wakeup window. */
    _Alignas(64) atomic_size_t recv_waiters;
    _Alignas(64) atomic_size_t send_waiters;
    _Alignas(64) kova_mpmc_slot_t buffer[];
};

static void* chan_alloc(size_t size) {
#if defined(_WIN32)
    return _aligned_malloc(size, 64);
#else
    size_t rounded = (size + 63) & ~(size_t)63;
    if (rounded < size) return NULL;
    return aligned_alloc(64, rounded);
#endif
}

static void chan_free(void* ptr) {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

static size_t chan_ring_size(size_t capacity) {
    if (!capacity) return 0;
    if (capacity > (SIZE_MAX >> 1)) return 0;
    size_t size = 1;
    while (size < capacity) size <<= 1;
    return size;
}

static bool chan_push(kova_mpmc_chan_t* ch, int64_t value) {
    size_t cur = atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire);
    for (;;) {
        if (cur & 1u) return false;
        size_t pos = cur >> 1;
        size_t dequeue = atomic_load_explicit(&ch->dequeue_pos, memory_order_acquire);
        if (pos - dequeue >= ch->capacity) return false;
        kova_mpmc_slot_t* slot = &ch->buffer[pos & ch->mask];
        size_t seq = atomic_load_explicit(&slot->seq, memory_order_seq_cst);
        intptr_t diff = (intptr_t)(seq - 2 * pos);
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(&ch->enqueue_pos, &cur, cur + 2,
                                                      memory_order_acq_rel, memory_order_acquire)) {
                slot->value = value;
                atomic_store_explicit(&slot->seq, 2 * pos + 1, memory_order_seq_cst);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            cur = atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire);
        }
    }
}

static bool chan_pop(kova_mpmc_chan_t* ch, int64_t* out, size_t* empty_pos) {
    size_t pos = atomic_load_explicit(&ch->dequeue_pos, memory_order_seq_cst);
    for (;;) {
        kova_mpmc_slot_t* slot = &ch->buffer[pos & ch->mask];
        size_t seq = atomic_load_explicit(&slot->seq, memory_order_seq_cst);
        intptr_t diff = (intptr_t)(seq - (2 * pos + 1));
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(&ch->dequeue_pos, &pos, pos + 1,
                                                      memory_order_seq_cst,
                                                      memory_order_relaxed)) {
                if (out) *out = slot->value;
                atomic_store_explicit(&slot->seq, 2 * (pos + ch->ring_size), memory_order_seq_cst);
                return true;
            }
        } else if (diff < 0) {
            if (empty_pos) *empty_pos = pos;
            return false;
        } else {
            pos = atomic_load_explicit(&ch->dequeue_pos, memory_order_seq_cst);
        }
    }
}

static bool chan_is_closed(const kova_mpmc_chan_t* ch) {
    if (!ch->capacity) return atomic_load_explicit(&ch->closed, memory_order_acquire);
    return (atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire) & 1u) != 0;
}

/* Merge the two FIFO heads in registration order so a select with arms in
 * both queues sees the same order on close. An unsuccessful head probe blocks
 * that direction until an opposite transfer changes the ring predicate. A
 * concurrent ring transfer that changes it will notify through the same gate. */
static void chan_pump_unlock(kova_mpmc_chan_t* ch) {
    for (;;) {
        kova_carrier_waker_t notifications[16];
        size_t count = 0;
        unsigned blocked = 0;
        while (count < sizeof(notifications) / sizeof(notifications[0])) {
            sync_waiter_t* recv = !(blocked & 1) && ch->recv_queue.head
                ? ch->recv_queue.head->owner_ctx : NULL;
            sync_waiter_t* send = !(blocked & 2) && ch->send_queue.head
                ? ch->send_queue.head->owner_ctx : NULL;
            if (!recv && !send) break;
            bool receive = !send || (recv &&
                ((channel_transfer_t*)send->data)->wait_order -
                ((channel_transfer_t*)recv->data)->wait_order <= UINT64_MAX / 2);
            sync_waiter_t* waiter = receive ? recv : send;
            bool retired;
            kova_carrier_waker_t notification = sync_claim_ready(waiter, &retired);
            if (retired) sync_retire(waiter);
            else blocked |= receive ? 1u : 2u;
            if (notification.target) {
                notifications[count++] = notification;
                blocked &= receive ? 1u : 2u;
            }
        }
        kova_os_mutex_unlock(&ch->source.gate);
        for (size_t i = 0; i < count; ++i) sync_notify(notifications[i]);
        if (count < sizeof(notifications) / sizeof(notifications[0])) return;
        kova_os_mutex_lock(&ch->source.gate);
    }
}

/* C11 seq_cst on the slot publication and this waiter-hint load forms a
 * Dekker pair: a waiter publishes its hint before re-probing the slot, so
 * either the probe sees the value or this load sees the waiter and wakes it.
 * ARM64 uses stlr/ldar without a separate dmb ish; x86-64 keeps TSO ordering. */
static void chan_notify_opposite(kova_mpmc_chan_t* ch, bool sent) {
    atomic_size_t* counter = sent ? &ch->recv_waiters : &ch->send_waiters;
    if (!atomic_load_explicit(counter, memory_order_seq_cst)) return;
    kova_os_mutex_lock(&ch->source.gate);
    chan_pump_unlock(ch);
}

static bool channel_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    kova_mpmc_chan_t* ch = (kova_mpmc_chan_t*)waiter->owner;
    channel_transfer_t* transfer = waiter->data;
    if (ch->capacity) {
        if (transfer->send) {
            if (chan_push(ch, transfer->value)) return true;
            if (!chan_is_closed(ch)) return false;
        } else {
            size_t probe = 0;
            if (chan_pop(ch, transfer->out, &probe)) return true;
            size_t head = atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire);
            if (!(head & 1u)) return false;
            /* Positions below the frozen head were admitted before close.
             * If one is still unpublished, its producer must finish before a
             * draining receiver can observe terminal closure. */
            if (probe < (head >> 1)) return false;
        }
    } else if (!atomic_load_explicit(&ch->closed, memory_order_acquire)) {
        return false;
    }
    *outcome = KOVA_WAIT_CLOSED;
    return true;
}

kova_mpmc_chan_t* kova_mpmc_chan_create(size_t capacity) {
    size_t ring_size = chan_ring_size(capacity);
    if (capacity && !ring_size) return NULL;
    if (ring_size > (SIZE_MAX - sizeof(kova_mpmc_chan_t)) / sizeof(kova_mpmc_slot_t)) {
        return NULL;
    }
    size_t bytes = sizeof(kova_mpmc_chan_t) + ring_size * sizeof(kova_mpmc_slot_t);
    kova_mpmc_chan_t* ch = chan_alloc(bytes);
    if (!ch) return NULL;
    memset(ch, 0, bytes);
    if (!source_init(&ch->source)) {
        chan_free(ch);
        return NULL;
    }
    ch->capacity = capacity;
    ch->ring_size = ring_size;
    ch->mask = ring_size ? ring_size - 1 : 0;
    atomic_init(&ch->enqueue_pos, 0);
    atomic_init(&ch->dequeue_pos, 0);
    atomic_init(&ch->closed, false);
    atomic_init(&ch->recv_waiters, 0);
    atomic_init(&ch->send_waiters, 0);
    for (size_t i = 0; i < ring_size; ++i) atomic_init(&ch->buffer[i].seq, 2 * i);
    return ch;
}

void kova_mpmc_chan_close(kova_mpmc_chan_t* ch) {
    atomic_store_explicit(&ch->closed, true, memory_order_release);
    if (ch->capacity) {
        size_t cur = atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire);
        while (!(cur & 1u) &&
               !atomic_compare_exchange_weak_explicit(&ch->enqueue_pos, &cur, cur | 1u,
                                                      memory_order_acq_rel, memory_order_acquire)) {
        }
    }
    kova_os_mutex_lock(&ch->source.gate);
    chan_pump_unlock(ch);
}

void kova_mpmc_chan_destroy(kova_mpmc_chan_t* ch) {
    if (!ch) return;
    kova_os_mutex_destroy(&ch->source.gate);
    chan_free(ch);
}

/* Rendezvous is the only path with two operation gates. Take them in address
 * order because two selects can have opposite arms on different channels. */
static bool channel_pair_locked(sync_waiter_t* waiter, sync_waiter_t* peer,
                                 const sync_limits_t* limits, kova_carrier_waker_t wakes[2]) {
    kova_wait_op_t* actor = waiter->node->op;
    kova_wait_op_t* other = peer->node->op;
    if (actor == other) return false;

    static const sync_limits_t no_limits;
    sync_request_t* peer_request = other->user;
    const sync_limits_t* peer_limits = peer_request ? &peer_request->limits : &no_limits;
    bool check_cancel = sync_has_cancel(limits) || sync_has_cancel(peer_limits);
    size_t interrupted_arm = KOVA_WAIT_NO_ARM;
    if (check_cancel) {
        sync_ensure_init();
        kova_os_mutex_lock(&cancel_gate);
        bool interrupted = sync_interrupted_locked(limits, &interrupted_arm) != KOVA_WAIT_PENDING ||
                           sync_interrupted_locked(peer_limits, &interrupted_arm) != KOVA_WAIT_PENDING;
        kova_os_mutex_unlock(&cancel_gate);
        if (interrupted) return false;
    }

    kova_wait_op_t* first = other;
    kova_wait_op_t* second = actor;
    if (actor && (uintptr_t)actor < (uintptr_t)other) {
        first = actor;
        second = other;
    }
    kova_wait_gate_lock(&first->gate);
    if (second) kova_wait_gate_lock(&second->gate);

    bool stale = other->outcome != KOVA_WAIT_PENDING;
    bool matched = !stale && (!actor || actor->outcome == KOVA_WAIT_PENDING);
    if (matched) {
        channel_transfer_t* send = waiter->data;
        channel_transfer_t* recv = peer->data;
        if (!send->send) {
            send = peer->data;
            recv = waiter->data;
        }
        if (recv->out) *recv->out = send->value;
        if (actor) {
            wakes[0] = kova_wait_op_claim_locked(actor, KOVA_WAIT_COMPLETED,
                                                  waiter->arm, 0);
        }
        wakes[1] = kova_wait_op_claim_locked(other, KOVA_WAIT_COMPLETED, peer->arm, 0);
    }
    if (second) kova_wait_gate_unlock(&second->gate);
    kova_wait_gate_unlock(&first->gate);
    if (stale || matched) sync_retire(peer);
    return matched;
}

static bool channel_rendezvous_locked(sync_waiter_t* waiter, const sync_limits_t* limits,
                                       kova_carrier_waker_t wakes[2]) {
    const kova_mpmc_chan_t* ch = waiter->owner;
    if (atomic_load_explicit(&ch->closed, memory_order_acquire)) return false;
    const channel_transfer_t* transfer = waiter->data;
    const kova_carrier_wait_queue_t* opposite = transfer->send ? &ch->recv_queue : &ch->send_queue;
    for (kova_carrier_wait_node_t* node = opposite->head; node;) {
        sync_waiter_t* peer = node->owner_ctx;
        node = node->next;
        if (channel_pair_locked(waiter, peer, limits, wakes)) return true;
    }
    return false;
}

/* A parked receiver makes a buffered send a direct rendezvous when the ring is
 * empty. Reserving both ring positions before delivering preserves the same
 * linear order as a push followed by a pop, without bypassing a concurrently
 * admitted producer. */
static bool chan_try_direct_send(kova_mpmc_chan_t* ch, int64_t value) {
    if (!ch->capacity ||
        !atomic_load_explicit(&ch->recv_waiters, memory_order_relaxed)) {
        return false;
    }

    sync_source_t* source = &ch->source;
    kova_carrier_waker_t notification = {0};
    kova_os_mutex_lock(&source->gate);
    for (kova_carrier_wait_node_t* node = ch->recv_queue.head; node;) {
        sync_waiter_t* waiter = node->owner_ctx;
        node = node->next;
        channel_transfer_t* transfer = waiter->data;
        kova_wait_op_t* op = waiter->node->op;

        static const sync_limits_t no_limits;
        sync_request_t* request = op->user;
        const sync_limits_t* limits = request ? &request->limits : &no_limits;
        size_t interrupted_arm = KOVA_WAIT_NO_ARM;
        if (sync_interrupted(limits, &interrupted_arm) != KOVA_WAIT_PENDING) continue;

        kova_wait_gate_lock(&op->gate);
        if (op->outcome != KOVA_WAIT_PENDING) {
            kova_wait_gate_unlock(&op->gate);
            sync_retire(waiter);
            continue;
        }

        size_t cur = atomic_load_explicit(&ch->enqueue_pos, memory_order_acquire);
        size_t dequeue = atomic_load_explicit(&ch->dequeue_pos, memory_order_acquire);
        if ((cur & 1u) || (cur >> 1) != dequeue) {
            kova_wait_gate_unlock(&op->gate);
            break;
        }
        size_t pos = cur >> 1;
        kova_mpmc_slot_t* slot = &ch->buffer[pos & ch->mask];
        if (atomic_load_explicit(&slot->seq, memory_order_seq_cst) != 2 * pos) {
            kova_wait_gate_unlock(&op->gate);
            break;
        }
        if (!atomic_compare_exchange_weak_explicit(&ch->enqueue_pos, &cur, cur + 2,
                                                   memory_order_acq_rel, memory_order_acquire)) {
            kova_wait_gate_unlock(&op->gate);
            break;
        }

        pos = cur >> 1;
        size_t expected = pos;
        slot = &ch->buffer[pos & ch->mask];
        if (!atomic_compare_exchange_weak_explicit(&ch->dequeue_pos, &expected, pos + 1,
                                                   memory_order_acq_rel, memory_order_relaxed)) {
            slot->value = value;
            atomic_store_explicit(&slot->seq, 2 * pos + 1, memory_order_seq_cst);
            kova_wait_gate_unlock(&op->gate);
            kova_os_mutex_unlock(&source->gate);
            return true;
        }
        atomic_store_explicit(&slot->seq, 2 * (pos + ch->ring_size), memory_order_seq_cst);

        if (transfer->out) *transfer->out = value;
        notification = kova_wait_op_claim_locked(op, KOVA_WAIT_COMPLETED, waiter->arm, 0);
        kova_wait_gate_unlock(&op->gate);
        if (!notification.target) break;

        sync_retire(waiter);
        kova_os_mutex_unlock(&source->gate);
        sync_notify(notification);
        return true;
    }
    kova_os_mutex_unlock(&source->gate);
    return chan_push(ch, value);
}

static kova_wait_outcome_t channel_try_commit(sync_waiter_t* waiter,
                                              const sync_limits_t* limits, size_t* arm) {
    sync_source_t* source = waiter->source;
    kova_mpmc_chan_t* ch = (kova_mpmc_chan_t*)waiter->owner;
    if (ch->capacity) {
        /* Buffered transfers never need source.gate on the hot path. A waiter
         * that loses this attempt registers and re-checks under the gate. */
        kova_wait_outcome_t outcome = sync_interrupted(limits, arm);
        if (outcome != KOVA_WAIT_PENDING) return outcome;
        if (((channel_transfer_t*)waiter->data)->send &&
            chan_try_direct_send(ch, ((channel_transfer_t*)waiter->data)->value)) {
            *arm = waiter->arm;
            chan_notify_opposite(ch, true);
            return KOVA_WAIT_COMPLETED;
        }
        outcome = KOVA_WAIT_COMPLETED;
        if (!waiter->apply(waiter, &outcome)) return KOVA_WAIT_PENDING;
        *arm = waiter->arm;
        if (outcome == KOVA_WAIT_COMPLETED) {
            chan_notify_opposite(ch, ((channel_transfer_t*)waiter->data)->send);
        }
        return outcome;
    }
    kova_carrier_waker_t wakes[2];
    kova_os_mutex_lock(&source->gate);
    if (channel_rendezvous_locked(waiter, limits, wakes)) {
        kova_os_mutex_unlock(&source->gate);
        sync_notify(wakes[1]);
        *arm = waiter->arm;
        return KOVA_WAIT_COMPLETED;
    }
    kova_wait_outcome_t outcome = sync_try_commit(waiter, limits, arm);
    kova_os_mutex_unlock(&source->gate);
    return outcome;
}

static void channel_register(sync_waiter_t* waiter) {
    kova_mpmc_chan_t* ch = (kova_mpmc_chan_t*)waiter->owner;
    channel_transfer_t* transfer = waiter->data;
    kova_carrier_wait_queue_t* queue = transfer->send ? &ch->send_queue : &ch->recv_queue;
    sync_source_t* source = &ch->source;
    kova_os_mutex_lock(&source->gate);
    transfer->wait_order = ch->wait_order++;
    if (ch->capacity) {
        /* Publish waiter presence under the gate, then re-check the ring from
         * the same critical section that a waker uses to drain the queue. */
        atomic_size_t* counter = transfer->send ? &ch->send_waiters : &ch->recv_waiters;
        waiter->parked_counter = counter;
        atomic_fetch_add_explicit(counter, 1, memory_order_seq_cst);
        kova_carrier_waker_t notification = sync_register_ready_locked(waiter, queue);
        if (notification.target) {
            chan_pump_unlock(ch);
            sync_notify(notification);
        } else {
            kova_os_mutex_unlock(&source->gate);
        }
        return;
    }
    static const sync_limits_t no_limits;
    sync_request_t* request = waiter->node->op->user;
    const sync_limits_t* limits = request ? &request->limits : &no_limits;
    kova_carrier_waker_t wakes[2];
    if (channel_rendezvous_locked(waiter, limits, wakes)) {
        sync_retire(waiter);
        kova_os_mutex_unlock(&source->gate);
        sync_notify(wakes[0]);
        sync_notify(wakes[1]);
    } else {
        kova_carrier_waker_t notification = sync_register_ready_locked(waiter, queue);
        kova_os_mutex_unlock(&source->gate);
        if (notification.target) sync_notify(notification);
    }
}

static void channel_waiter(sync_waiter_t* waiter, kova_mpmc_chan_t* ch,
                           channel_transfer_t* transfer, size_t arm) {
    *waiter = (sync_waiter_t){
        .embedded = {.arm_index = arm, .done = 0}, .source = &ch->source,
        .owner = ch, .apply = channel_apply, .data = transfer, .arm = arm,
    };
    waiter->node = &waiter->embedded;
    waiter->embedded.owner_ctx = waiter;
}

static bool channel_try(kova_mpmc_chan_t* ch, channel_transfer_t* transfer) {
    sync_waiter_t waiter;
    channel_waiter(&waiter, ch, transfer, KOVA_WAIT_NO_ARM);
    size_t arm;
    return channel_try_commit(&waiter, NULL, &arm) == KOVA_WAIT_COMPLETED;
}

static bool channel_try_status(kova_mpmc_chan_t* ch, channel_transfer_t* transfer,
                               kova_wait_status_t* status_out) {
    sync_waiter_t waiter;
    channel_waiter(&waiter, ch, transfer, KOVA_WAIT_NO_ARM);
    size_t arm = KOVA_WAIT_NO_ARM;
    kova_wait_outcome_t outcome = channel_try_commit(&waiter, NULL, &arm);
    if (status_out) *status_out = (kova_wait_status_t)outcome;
    return outcome != KOVA_WAIT_PENDING;
}

bool kova_mpmc_chan_try_send_status(kova_mpmc_chan_t* ch, int64_t value,
                                    kova_wait_status_t* status_out) {
    channel_transfer_t transfer = {.send = true, .value = value};
    return channel_try_status(ch, &transfer, status_out);
}

bool kova_mpmc_chan_try_recv_status(kova_mpmc_chan_t* ch, int64_t* out,
                                    kova_wait_status_t* status_out) {
    channel_transfer_t transfer = {.out = out};
    return channel_try_status(ch, &transfer, status_out);
}

bool kova_mpmc_chan_try_send(kova_mpmc_chan_t* ch, int64_t value) {
    return channel_try(ch, &(channel_transfer_t){.send = true, .value = value});
}

bool kova_mpmc_chan_try_recv(kova_mpmc_chan_t* ch, int64_t* out) {
    if (!ch->capacity) return channel_try(ch, &(channel_transfer_t){.out = out});
    if (!chan_pop(ch, out, NULL)) return false;
    chan_notify_opposite(ch, false);
    return true;
}

static kova_wait_status_t channel_wait(kova_mpmc_chan_t* ch, channel_transfer_t* transfer,
                                       kova_cancel_state_t* cancel, int64_t deadline) {
    if (kova_task_is_canceled()) return KOVA_SYNC_WAIT_CANCELED;
    sync_waiter_t waiter;
    channel_waiter(&waiter, ch, transfer, KOVA_WAIT_NO_ARM);
    sync_limits_t limits = sync_limits(cancel, deadline);
    size_t arm;
    kova_wait_outcome_t outcome = channel_try_commit(&waiter, &limits, &arm);
    return outcome != KOVA_WAIT_PENDING ? (kova_wait_status_t)outcome
         : sync_wait_blocking(&waiter, limits, channel_register, false, transfer);
}

kova_wait_status_t kova_mpmc_chan_send_wait(kova_mpmc_chan_t* ch, int64_t value,
                                          kova_cancel_state_t* cancel, int64_t deadline_ns) {
    channel_transfer_t transfer = {.send = true, .value = value};
    return channel_wait(ch, &transfer, cancel, deadline_ns);
}

kova_wait_status_t kova_mpmc_chan_recv_wait(kova_mpmc_chan_t* ch, int64_t* out,
                                          kova_cancel_state_t* cancel, int64_t deadline_ns) {
    channel_transfer_t transfer = {.out = out};
    return channel_wait(ch, &transfer, cancel, deadline_ns);
}

typedef struct {
    sync_waiter_t waiter;
    channel_transfer_t transfer;
} mpmc_arm_t;

static void mpmc_arm_retire(sync_waiter_t* waiter) {
    if (waiter->node) waiter->node->owner_ctx = NULL;
    free((mpmc_arm_t*)waiter); /* waiter is the first member */
}

static bool mpmc_arm(kova_mpmc_chan_t* ch, channel_transfer_t transfer, kova_wait_op_t* op,
                     kova_carrier_wait_node_t* node, kova_wait_status_t* out_status) {
    if (!ch || !op || !node) {
        if (out_status) *out_status = KOVA_SYNC_WAIT_CLOSED;
        return true;
    }
    sync_waiter_t probe;
    channel_waiter(&probe, ch, &transfer, KOVA_WAIT_NO_ARM);
    size_t arm;
    kova_wait_outcome_t immediate = channel_try_commit(&probe, NULL, &arm);
    if (immediate != KOVA_WAIT_PENDING) {
        if (out_status) *out_status = (kova_wait_status_t)immediate;
        return true;
    }
    mpmc_arm_t* armed = calloc(1, sizeof(*armed));
    if (!armed) {
        if (out_status) *out_status = KOVA_SYNC_WAIT_CLOSED;
        return true;
    }
    armed->transfer = transfer;
    channel_waiter(&armed->waiter, ch, &armed->transfer, KOVA_WAIT_NO_ARM);
    armed->waiter.node = node;
    armed->waiter.retire = mpmc_arm_retire;
    node->prev = NULL;
    node->next = NULL;
    node->queue = NULL;
    node->op = op;
    node->arm_index = KOVA_WAIT_NO_ARM;
    node->owner_ctx = &armed->waiter;
    atomic_store_explicit(&node->done, 0, memory_order_relaxed);
    if (out_status) *out_status = KOVA_WAIT_PENDING;
    channel_register(&armed->waiter);
    return false;
}

bool kova_mpmc_chan_wait_op_arm_recv(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                    kova_carrier_wait_node_t* node, int64_t* out_val,
                                    kova_wait_status_t* out_status) {
    channel_transfer_t transfer = {.out = out_val};
    return mpmc_arm(ch, transfer, op, node, out_status);
}

void kova_mpmc_chan_wait_op_cancel_recv(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                       kova_carrier_wait_node_t* node) {
    if (!ch || !node) return;
    kova_os_mutex_lock(&ch->source.gate);
    bool queued = node->queue == &ch->recv_queue || node->queue == &ch->send_queue;
    if (queued) sync_retire(node->owner_ctx);
    kova_os_mutex_unlock(&ch->source.gate);
    if (queued && op) kova_wait_op_try_complete(op, KOVA_WAIT_CANCELED, KOVA_WAIT_NO_ARM, 0);
}

bool kova_mpmc_chan_wait_op_arm_send(kova_mpmc_chan_t* ch, int64_t value, kova_wait_op_t* op,
                                    kova_carrier_wait_node_t* node,
                                    kova_wait_status_t* out_status) {
    channel_transfer_t transfer = {.send = true, .value = value};
    return mpmc_arm(ch, transfer, op, node, out_status);
}

void kova_mpmc_chan_wait_op_cancel_send(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                       kova_carrier_wait_node_t* node) {
    kova_mpmc_chan_wait_op_cancel_recv(ch, op, node);
}

static kova_wait_queue_t legacy_take_waiters(kova_wait_queue_t* waiters) {
    kova_wait_queue_t queue = *waiters;
    kova_wait_queue_init(waiters);
    return queue;
}

static void sync_publish_unlock(sync_source_t* source, const void* owner,
                                 kova_wait_queue_t* legacy_waiters) {
    kova_wait_queue_t legacy = legacy_take_waiters(legacy_waiters);
    sync_pump_unlock(source, owner);
    kova_wait_queue_wake_all(&legacy);
}

void kova_oneshot_i64_init(kova_oneshot_i64_t* ch) { memset(ch, 0, sizeof(*ch)); }

bool kova_oneshot_i64_send(kova_oneshot_i64_t* ch, int64_t val) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    if (ch->sent || ch->closed) {
        kova_os_mutex_unlock(&source->gate);
        return false;
    }
    ch->value = val;
    ch->sent = true;
    sync_publish_unlock(source, ch, &ch->waiters);
    return true;
}

static bool oneshot_take(kova_oneshot_i64_t* ch, int64_t* out) {
    if (!ch->sent || ch->closed) return false;
    if (out) *out = ch->value;
    ch->closed = true;
    return true;
}

bool kova_oneshot_i64_try_recv(kova_oneshot_i64_t* ch, int64_t* out) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    bool received = oneshot_take(ch, out);
    kova_os_mutex_unlock(&source->gate);
    return received;
}

static bool oneshot_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    kova_oneshot_i64_t* ch = (kova_oneshot_i64_t*)waiter->owner;
    if (oneshot_take(ch, waiter->data)) return true;
    if (!ch->closed) return false;
    *outcome = KOVA_WAIT_CLOSED;
    return true;
}

void kova_oneshot_i64_close(kova_oneshot_i64_t* ch) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    if (!ch->sent) ch->closed = true;
    sync_publish_unlock(source, ch, &ch->waiters);
}

kova_wait_status_t kova_oneshot_i64_recv_wait(kova_oneshot_i64_t* ch, int64_t* out,
                                            kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return sync_wait(source_for(ch), ch, oneshot_apply, out, cancel, deadline_ns);
}

void kova_watch_i64_init(kova_watch_i64_t* ch, int64_t initial) {
    memset(ch, 0, sizeof(*ch));
    ch->value = initial;
    ch->version = 1;
}

void kova_watch_i64_send(kova_watch_i64_t* ch, int64_t val) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    if (ch->version == UINT64_MAX) abort();
    ch->value = val;
    ++ch->version;
    sync_publish_unlock(source, ch, &ch->waiters);
}

static bool watch_changed(const kova_watch_i64_t* ch, uint64_t* last_seen_ver, int64_t* out) {
    if (ch->version == *last_seen_ver) return false;
    *last_seen_ver = ch->version;
    if (out) *out = ch->value;
    return true;
}

bool kova_watch_i64_changed(const kova_watch_i64_t* ch, uint64_t* last_seen_ver, int64_t* out) {
    if (!last_seen_ver) return false;
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    bool changed = watch_changed(ch, last_seen_ver, out);
    kova_os_mutex_unlock(&source->gate);
    return changed;
}

typedef struct {
    uint64_t* cursor;
    int64_t* out;
} watch_receive_t;

static bool watch_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    watch_receive_t* receive = waiter->data;
    return watch_changed(waiter->owner, receive->cursor, receive->out);
}

kova_wait_status_t kova_watch_i64_changed_wait(const kova_watch_i64_t* ch, uint64_t* last_seen_ver,
                                              int64_t* out, kova_cancel_state_t* cancel,
                                              int64_t deadline_ns) {
    if (!last_seen_ver) return KOVA_SYNC_WAIT_CLOSED;
    watch_receive_t receive = {last_seen_ver, out};
    return sync_wait(source_for(ch), ch, watch_apply, &receive, cancel, deadline_ns);
}

void kova_broadcast_i64_init(kova_broadcast_i64_t* ch) { memset(ch, 0, sizeof(*ch)); }

void kova_broadcast_i64_send(kova_broadcast_i64_t* ch, int64_t val) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    if (ch->head_seq == UINT64_MAX) abort();
    ch->ring[ch->head_seq % KOVA_BROADCAST_CAP] = val;
    ++ch->head_seq;
    sync_publish_unlock(source, ch, &ch->waiters);
}

uint64_t kova_broadcast_i64_subscribe(const kova_broadcast_i64_t* ch) {
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    uint64_t cursor = ch->head_seq;
    kova_os_mutex_unlock(&source->gate);
    return cursor;
}

static kova_bcast_status_t broadcast_take(const kova_broadcast_i64_t* ch, uint64_t* cursor,
                                          int64_t* out, uint64_t* skipped) {
    if (*cursor >= ch->head_seq) return KOVA_BCAST_EMPTY;
    uint64_t oldest = ch->head_seq > KOVA_BROADCAST_CAP ? ch->head_seq - KOVA_BROADCAST_CAP : 0;
    if (*cursor < oldest) {
        if (skipped) *skipped = oldest - *cursor;
        *cursor = oldest;
        return KOVA_BCAST_LAGGED;
    }
    if (out) *out = ch->ring[*cursor % KOVA_BROADCAST_CAP];
    ++*cursor;
    return KOVA_BCAST_OK;
}

kova_bcast_status_t kova_broadcast_i64_try_recv(const kova_broadcast_i64_t* ch, uint64_t* cursor,
                                              int64_t* out, uint64_t* skipped) {
    if (!cursor) return KOVA_BCAST_EMPTY;
    sync_source_t* source = source_for(ch);
    kova_os_mutex_lock(&source->gate);
    kova_bcast_status_t status = broadcast_take(ch, cursor, out, skipped);
    kova_os_mutex_unlock(&source->gate);
    return status;
}

typedef struct {
    uint64_t* cursor;
    int64_t* out;
    uint64_t* skipped;
    kova_bcast_status_t status;
} broadcast_receive_t;

static bool broadcast_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    broadcast_receive_t* receive = waiter->data;
    receive->status = broadcast_take(waiter->owner, receive->cursor, receive->out, receive->skipped);
    return receive->status != KOVA_BCAST_EMPTY;
}

kova_wait_status_t kova_broadcast_i64_recv_wait(const kova_broadcast_i64_t* ch, uint64_t* cursor,
                                               int64_t* out, uint64_t* skipped,
                                               kova_cancel_state_t* cancel, int64_t deadline_ns) {
    if (!cursor) return KOVA_SYNC_WAIT_CLOSED;
    broadcast_receive_t receive = {.cursor = cursor, .out = out, .skipped = skipped};
    kova_wait_status_t status = sync_wait(source_for(ch), ch, broadcast_apply, &receive, cancel, deadline_ns);
    if (status == KOVA_WAIT_OK && receive.status == KOVA_BCAST_LAGGED) return KOVA_SYNC_WAIT_LAGGED;
    return status;
}

void kova_completion_init(kova_completion_t* c) { memset(c, 0, sizeof(*c)); }

static bool completion_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    const kova_completion_t* completion = waiter->owner;
    return completion->completed;
}

void kova_completion_signal(kova_completion_t* c) {
    sync_source_t* source = source_for(c);
    kova_os_mutex_lock(&source->gate);
    c->completed = true;
    sync_publish_unlock(source, c, &c->waiters);
}

void kova_completion_complete(kova_completion_t* c) { kova_completion_signal(c); }

bool kova_completion_is_done(const kova_completion_t* c) {
    if (!c) return false;
    sync_source_t* source = source_for(c);
    kova_os_mutex_lock(&source->gate);
    bool done = c->completed;
    kova_os_mutex_unlock(&source->gate);
    return done;
}

kova_wait_status_t kova_completion_wait(kova_completion_t* c, kova_cancel_state_t* cancel,
                                       int64_t deadline_ns) {
    return sync_wait(source_for(c), c, completion_apply, NULL, cancel, deadline_ns);
}

void kova_shutdown_init(kova_shutdown_t* shutdown) {
    kova_completion_init(&shutdown->completion);
}

void kova_shutdown_trigger(kova_shutdown_t* shutdown) {
    kova_completion_signal(&shutdown->completion);
}

kova_wait_status_t kova_shutdown_wait(kova_shutdown_t* shutdown, kova_cancel_state_t* cancel,
                                     int64_t deadline_ns) {
    return kova_completion_wait(&shutdown->completion, cancel, deadline_ns);
}

typedef struct {
    sync_waiter_t waiter;
    channel_transfer_t transfer;
    sync_cancellation_t cancellation;
} select_registration_t;

static void select_channel(sync_waiter_t* waiter, const kova_select_arm_t* arm, size_t index,
                           channel_transfer_t* transfer) {
    if (arm->kind == KOVA_SELECT_SEND) {
        *transfer = (channel_transfer_t){.send = true, .value = arm->as.send.value};
        channel_waiter(waiter, arm->as.send.channel, transfer, index);
        return;
    }
    *transfer = (channel_transfer_t){.out = arm->as.recv.out};
    channel_waiter(waiter, arm->as.recv.channel, transfer, index);
}

static kova_wait_outcome_t select_probe(const kova_select_arm_t* arm, size_t index,
                                         const sync_limits_t* limits, size_t* winner) {
    switch (arm->kind) {
    case KOVA_SELECT_SEND:
    case KOVA_SELECT_RECV: {
        channel_transfer_t transfer;
        sync_waiter_t waiter;
        select_channel(&waiter, arm, index, &transfer);
        return channel_try_commit(&waiter, limits, winner);
    }
    case KOVA_SELECT_COMPLETION: {
        sync_source_t* source = source_for(arm->as.completion);
        sync_waiter_t waiter = {
            .embedded = {.arm_index = index}, .source = source, .arm = index,
            .owner = arm->as.completion, .apply = completion_apply,
        };
        waiter.node = &waiter.embedded;
        waiter.embedded.owner_ctx = &waiter;
        kova_os_mutex_lock(&source->gate);
        kova_wait_outcome_t outcome = sync_try_commit(&waiter, limits, winner);
        kova_os_mutex_unlock(&source->gate);
        return outcome;
    }
    case KOVA_SELECT_CANCEL:
    case KOVA_SELECT_DEADLINE:
        return KOVA_WAIT_PENDING;
    default:
        *winner = index;
        return KOVA_WAIT_CLOSED;
    }
}

/* The language ABI resolves entry-ready arms by source ordinal, including
 * zero ticks and the explicit arm for an already interrupted scope. */
static kova_wait_outcome_t select_ordered_probe(const kova_select_arm_t* arms, size_t count,
                                                  int64_t origin, int64_t deadline_ns, const sync_limits_t* limits,
                                                  size_t* winner) {
    if (kova_task_exec_canceled(limits->task)) {
        *winner = limits->cancel_arm;
        return KOVA_WAIT_CANCELED;
    }
    uint64_t shield_deadline = kova_task_shield_state().deadline_ns;
    if (shield_deadline && kova_monotonic_now_ns() >= shield_deadline) return KOVA_WAIT_TIMED_OUT;
    bool canceled = kova_cancel_is_canceled(limits->cancel);
    int64_t deadline = limits->cancel ? limits->cancel->deadline_ns : 0;
    kova_wait_outcome_t interruption = canceled ? KOVA_WAIT_CANCELED
        : deadline > 0 && (uint64_t)deadline <= kova_monotonic_now_ns()
            ? KOVA_WAIT_TIMED_OUT : KOVA_WAIT_PENDING;
    if (interruption != KOVA_WAIT_PENDING && limits->cancel_arm == KOVA_WAIT_NO_ARM) {
        return interruption;
    }
    if (deadline_ns > 0 && kova_monotonic_now_ns() >= (uint64_t)deadline_ns) {
        if (canceled) *winner = limits->cancel_arm;
        return canceled ? KOVA_WAIT_CANCELED : KOVA_WAIT_TIMED_OUT;
    }
    for (size_t i = 0; i < count; ++i) {
        if (i == limits->cancel_arm && interruption != KOVA_WAIT_PENDING) {
            *winner = i;
            return interruption;
        }
        if (arms[i].kind == KOVA_SELECT_DEADLINE && arms[i].as.deadline_ns <= origin) {
            *winner = i;
            return KOVA_WAIT_TIMED_OUT;
        }
        kova_wait_outcome_t outcome = select_probe(&arms[i], i, NULL, winner);
        if (outcome != KOVA_WAIT_PENDING) return outcome;
    }
    return KOVA_WAIT_PENDING;
}

static uint64_t select_random(void) {
    static KOVA_THREAD_LOCAL uint64_t state;
    uint64_t x = state;
    if (!x) x = (uintptr_t)&state | UINT64_C(1);
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * UINT64_C(2685821657736338717);
}

/* Spread the first probe across arms without a global cursor. */
static KOVA_THREAD_LOCAL uint32_t select_rotation;

static size_t select_gcd(size_t a, size_t b) {
    while (b) {
        size_t remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

static kova_wait_outcome_t select_random_probe(const kova_select_arm_t* arms, size_t count,
                                                 const sync_limits_t* limits, size_t* winner) {
    kova_wait_outcome_t outcome = sync_interrupted(limits, winner);
    if (outcome != KOVA_WAIT_PENDING || count == 0) return outcome;
    if (count == 1) return select_probe(arms, 0, limits, winner);

    size_t order[16];
    if (count <= sizeof(order) / sizeof(order[0])) {
        size_t first = select_rotation++ % count;
        outcome = select_probe(&arms[first], first, limits, winner);
        if (outcome != KOVA_WAIT_PENDING) return outcome;
        size_t remaining_count = 0;
        for (size_t i = 0; i < count; ++i) {
            if (i != first) order[remaining_count++] = i;
        }
        /* Draw one arm at a time from the remaining Fisher-Yates pool. */
        for (size_t remaining = remaining_count; remaining; --remaining) {
            size_t draw = remaining > 1 ? select_random() % remaining : 0;
            size_t index = order[draw];
            outcome = select_probe(&arms[index], index, limits, winner);
            if (outcome != KOVA_WAIT_PENDING) return outcome;
            order[draw] = order[remaining - 1];
        }
    } else {
        /* Walk a full cycle for large selections using constant storage. */
        size_t index = select_rotation++ % count;
        size_t stride;
        do {
            stride = 1 + select_random() % (count - 1);
        } while (select_gcd(stride, count) != 1);
        for (size_t i = 0; i < count; ++i) {
            outcome = select_probe(&arms[index], index, limits, winner);
            if (outcome != KOVA_WAIT_PENDING) return outcome;
            index = index >= count - stride ? index - (count - stride) : index + stride;
        }
    }
    return KOVA_WAIT_PENDING;
}

kova_wait_status_t kova_select_wait(const kova_select_arm_t* arms, size_t count,
                                   kova_cancel_state_t* cancel, int64_t deadline_ns,
                                   size_t* winner) {
    size_t winning_arm = KOVA_WAIT_NO_ARM;
    if (winner) *winner = winning_arm;
    bool ordered = count && arms[0].kind == KOVA_SELECT_ABI_ORDERED;
    int64_t origin = ordered ? arms[0].as.deadline_ns : 0;
    if (ordered) {
        ++arms;
        --count;
    }
    if (count > SIZE_MAX / sizeof(select_registration_t)) return KOVA_SYNC_WAIT_CLOSED;

    sync_limits_t limits = sync_limits(cancel, deadline_ns);
    if (ordered) limits.deadline = kova_task_shield_state().deadline_ns;
    for (size_t i = 0; i < count; ++i) {
        if (arms[i].kind == KOVA_SELECT_DEADLINE) {
            sync_add_deadline(&limits, arms[i].as.deadline_ns, i);
        } else if (arms[i].kind == KOVA_SELECT_CANCEL) {
            if (ordered) {
                if (limits.cancel_arm == KOVA_WAIT_NO_ARM) {
                    limits.cancel_arm = i;
                    if (cancel) sync_add_deadline(&limits, cancel->deadline_ns, i);
                }
            } else if (arms[i].as.cancel) {
                limits.arms = arms;
                limits.count = count;
                sync_add_deadline(&limits, arms[i].as.cancel->deadline_ns, i);
            }
        }
    }
    if (ordered) {
        sync_add_deadline(&limits, deadline_ns, KOVA_WAIT_NO_ARM);
        if (cancel && limits.cancel_arm == KOVA_WAIT_NO_ARM) {
            sync_add_deadline(&limits, cancel->deadline_ns, KOVA_WAIT_NO_ARM);
        }
    }
    kova_wait_outcome_t outcome = ordered
        ? select_ordered_probe(arms, count, origin, deadline_ns, &limits, &winning_arm)
        : select_random_probe(arms, count, &limits, &winning_arm);
    if (outcome != KOVA_WAIT_PENDING) {
        if (winner) *winner = winning_arm;
        return (kova_wait_status_t)outcome;
    }

    select_registration_t local[8];
    select_registration_t* registrations = local;
    if (count > sizeof(local) / sizeof(local[0])) {
        registrations = malloc(count * sizeof(*registrations));
        if (!registrations) return KOVA_SYNC_WAIT_CLOSED;
    }
    for (size_t i = 0; i < count; ++i) {
        registrations[i].waiter.source = NULL;
        registrations[i].cancellation.subscription = (kova_cancel_subscription_t){0};
    }
    /* Resource arms publish stack-resident registration pointers to foreign
     * threads, so keep this task on its fixed-VA stack for the whole wait. */
    bool pin = kova_carrier_may_freeze();
    if (pin) kova_coro_pin_freeze();
    kova_wait_op_t op;
    sync_request_t request = {.limits = limits, .op = &op};
    if (!kova_wait_op_init(request.op)) {
        if (registrations != local) free(registrations);
        if (pin) kova_coro_unpin_freeze();
        return KOVA_SYNC_WAIT_CLOSED;
    }
    request.op->user = &request;
    sync_cancellation_t whole_select;
    sync_subscribe(&whole_select, &request, limits.cancel_arm, cancel);
    if (limits.count) {
        for (size_t i = 0; i < count; ++i) {
            if (arms[i].kind == KOVA_SELECT_CANCEL && arms[i].as.cancel) {
                sync_subscribe(&registrations[i].cancellation, &request, i, arms[i].as.cancel);
            }
        }
    }

    /* This also resolves an interrupted selection with no resource arms. */
    outcome = sync_interrupted(&limits, &winning_arm);
    if (outcome != KOVA_WAIT_PENDING) {
        kova_wait_op_try_complete(request.op, outcome, winning_arm, 0);
    } else {
        for (size_t i = 0; i < count; ++i) {
            const kova_select_arm_t* arm = &arms[i];
            select_registration_t* reg = &registrations[i];
            switch (arm->kind) {
            case KOVA_SELECT_SEND:
            case KOVA_SELECT_RECV:
                select_channel(&reg->waiter, arm, i, &reg->transfer);
                sync_waiter_bind_node(&reg->waiter, request.op);
                channel_register(&reg->waiter);
                break;
            case KOVA_SELECT_COMPLETION:
                sync_waiter_init(&reg->waiter, &request, i, source_for(arm->as.completion),
                                 arm->as.completion, completion_apply, NULL);
                sync_source_t* source = reg->waiter.source;
                kova_os_mutex_lock(&source->gate);
                kova_carrier_waker_t notification = sync_register_ready_locked(&reg->waiter,
                                                                                 &source->queue);
                kova_os_mutex_unlock(&source->gate);
                if (notification.target) sync_notify(notification);
                break;
            default:
                break;
            }
        }
    }

    outcome = kova_wait_op_park(request.op, limits.deadline);
    for (size_t i = 0; i < count; ++i) {
        if (registrations[i].waiter.source) sync_unregister(&registrations[i].waiter);
        sync_unsubscribe(&registrations[i].cancellation);
    }
    sync_unsubscribe(&whole_select);
    if (winner) {
        *winner = request.op->winning_arm;
        if (*winner == KOVA_WAIT_NO_ARM) {
            if (outcome == KOVA_WAIT_TIMED_OUT) *winner = limits.deadline_arm;
            if (outcome == KOVA_WAIT_CANCELED) *winner = limits.cancel_arm;
        }
    }
    kova_wait_op_destroy(request.op);
    if (registrations != local) free(registrations);
    if (pin) kova_coro_unpin_freeze();
    return (kova_wait_status_t)outcome;
}

void kova_comutex_init(kova_comutex_t* mutex) { mutex->locked = false; }

static bool comutex_take(kova_comutex_t* mutex) {
    if (mutex->locked) return false;
    mutex->locked = true;
    return true;
}

bool kova_comutex_try_lock(kova_comutex_t* mutex) {
    sync_source_t* source = source_for(mutex);
    kova_os_mutex_lock(&source->gate);
    bool locked = comutex_take(mutex);
    kova_os_mutex_unlock(&source->gate);
    return locked;
}

static bool comutex_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    return comutex_take((kova_comutex_t*)waiter->owner);
}

kova_wait_status_t kova_comutex_lock(kova_comutex_t* mutex, kova_cancel_state_t* cancel,
                                   int64_t deadline_ns) {
    return sync_wait_fast(source_for(mutex), mutex, comutex_apply, cancel, deadline_ns);
}

void kova_comutex_unlock(kova_comutex_t* mutex) {
    sync_source_t* source = source_for(mutex);
    kova_os_mutex_lock(&source->gate);
    mutex->locked = false;
    sync_pump_unlock(source, mutex);
}

void kova_semaphore_init(kova_semaphore_t* s, int64_t permits) {
    memset(s, 0, sizeof(*s));
    s->permits = permits;
}

static bool semaphore_take(kova_semaphore_t* semaphore) {
    if (semaphore->permits <= 0) return false;
    --semaphore->permits;
    return true;
}

bool kova_semaphore_try_acquire(kova_semaphore_t* s) {
    sync_source_t* source = source_for(s);
    kova_os_mutex_lock(&source->gate);
    bool acquired = semaphore_take(s);
    kova_os_mutex_unlock(&source->gate);
    return acquired;
}

static bool semaphore_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    return semaphore_take((kova_semaphore_t*)waiter->owner);
}

kova_wait_status_t kova_semaphore_acquire_wait(kova_semaphore_t* s, kova_cancel_state_t* cancel,
                                              int64_t deadline_ns) {
    return sync_wait_fast(source_for(s), s, semaphore_apply, cancel, deadline_ns);
}

void kova_semaphore_release(kova_semaphore_t* s) {
    sync_source_t* source = source_for(s);
    kova_os_mutex_lock(&source->gate);
    if (s->permits == INT64_MAX) abort();
    ++s->permits;
    kova_wait_queue_t legacy = {0};
    if (s->waiters.head) {
        kova_wait_node_t* first = s->waiters.head;
        kova_wait_queue_remove(&s->waiters, first);
        kova_wait_queue_push(&legacy, first);
    }
    sync_pump_unlock(source, s);
    kova_wait_queue_wake_one(&legacy);
}

typedef enum {
    RW_READ,
    RW_WRITE,
    RW_UPGRADABLE,
    RW_UPGRADE,
} rw_acquire_t;

void kova_upgradable_rwlock_init(kova_upgradable_rwlock_t* rw) { memset(rw, 0, sizeof(*rw)); }

static bool rw_earlier_exclusive(const sync_source_t* source, const kova_upgradable_rwlock_t* rw,
                                 const kova_carrier_wait_node_t* stop) {
    for (const kova_carrier_wait_node_t* node = source->queue.head; node != stop; node = node->next) {
        const sync_waiter_t* waiter = node->owner_ctx;
        if (waiter->owner != rw) continue;
        rw_acquire_t mode = *(const rw_acquire_t*)waiter->data;
        if (mode == RW_WRITE || mode == RW_UPGRADE) return true;
    }
    return false;
}

static bool rw_take(kova_upgradable_rwlock_t* rw, rw_acquire_t mode, const sync_source_t* source,
                    const kova_carrier_wait_node_t* node) {
    if (rw->poisoned || rw->writing) return false;
    switch (mode) {
    case RW_READ:
        if (rw->readers == INT32_MAX || rw_earlier_exclusive(source, rw, node)) return false;
        ++rw->readers;
        return true;
    case RW_UPGRADABLE:
        if (rw->has_upgrader || rw_earlier_exclusive(source, rw, node)) return false;
        rw->has_upgrader = true;
        return true;
    case RW_WRITE:
        if (rw->has_upgrader || rw->readers) return false;
        rw->writing = true;
        return true;
    case RW_UPGRADE:
        if (!rw->has_upgrader || rw->readers) return false;
        rw->has_upgrader = false;
        rw->writing = true;
        return true;
    }
    return false;
}

static bool rw_try(kova_upgradable_rwlock_t* rw, rw_acquire_t mode) {
    sync_source_t* source = source_for(rw);
    kova_os_mutex_lock(&source->gate);
    bool acquired = rw_take(rw, mode, source, NULL);
    kova_os_mutex_unlock(&source->gate);
    return acquired;
}

bool kova_upgradable_rwlock_try_read(kova_upgradable_rwlock_t* rw) { return rw_try(rw, RW_READ); }
bool kova_upgradable_rwlock_try_upgradable(kova_upgradable_rwlock_t* rw) {
    return rw_try(rw, RW_UPGRADABLE);
}
bool kova_upgradable_rwlock_upgrade_to_write(kova_upgradable_rwlock_t* rw) {
    return rw_try(rw, RW_UPGRADE);
}

static bool rw_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    kova_upgradable_rwlock_t* rw = (kova_upgradable_rwlock_t*)waiter->owner;
    rw_acquire_t mode = *(const rw_acquire_t*)waiter->data;
    if (rw->poisoned || (mode == RW_UPGRADE && !rw->has_upgrader)) {
        *outcome = KOVA_WAIT_CLOSED;
        return true;
    }
    return rw_take(rw, mode, waiter->source, waiter->node);
}

static kova_wait_status_t rw_wait(kova_upgradable_rwlock_t* rw, rw_acquire_t mode,
                                  kova_cancel_state_t* cancel, int64_t deadline_ns) {
    if (kova_task_is_canceled()) return KOVA_SYNC_WAIT_CANCELED;
    sync_source_t* source = source_for(rw);
    kova_wait_status_t status = sync_wait(source, rw, rw_apply, &mode, cancel, deadline_ns);
    if (status != KOVA_WAIT_OK && (mode == RW_WRITE || mode == RW_UPGRADE)) {
        /* A canceled exclusive waiter may have been holding back readers. */
        kova_os_mutex_lock(&source->gate);
        sync_pump_unlock(source, rw);
    }
    return status;
}

kova_wait_status_t kova_upgradable_rwlock_read_wait(kova_upgradable_rwlock_t* rw,
                                                  kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return rw_wait(rw, RW_READ, cancel, deadline_ns);
}

kova_wait_status_t kova_upgradable_rwlock_write_wait(kova_upgradable_rwlock_t* rw,
                                                   kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return rw_wait(rw, RW_WRITE, cancel, deadline_ns);
}

kova_wait_status_t kova_upgradable_rwlock_upgradable_wait(kova_upgradable_rwlock_t* rw,
                                                        kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return rw_wait(rw, RW_UPGRADABLE, cancel, deadline_ns);
}

kova_wait_status_t kova_upgradable_rwlock_upgrade_wait(kova_upgradable_rwlock_t* rw,
                                                     kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return rw_wait(rw, RW_UPGRADE, cancel, deadline_ns);
}

void kova_upgradable_rwlock_read_unlock(kova_upgradable_rwlock_t* rw) {
    sync_source_t* source = source_for(rw);
    kova_os_mutex_lock(&source->gate);
    if (rw->readers > 0) --rw->readers;
    sync_pump_unlock(source, rw);
}

void kova_upgradable_rwlock_upgradable_unlock(kova_upgradable_rwlock_t* rw) {
    sync_source_t* source = source_for(rw);
    kova_os_mutex_lock(&source->gate);
    rw->has_upgrader = false;
    sync_pump_unlock(source, rw);
}

void kova_upgradable_rwlock_write_unlock(kova_upgradable_rwlock_t* rw) {
    sync_source_t* source = source_for(rw);
    kova_os_mutex_lock(&source->gate);
    rw->writing = false;
    sync_pump_unlock(source, rw);
}

enum { ONCE_IDLE, ONCE_RUNNING, ONCE_DONE };

void kova_once_init(kova_once_t* once) { once->state = ONCE_IDLE; }

static bool once_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    kova_once_t* once = (kova_once_t*)waiter->owner;
    if (once->state == ONCE_RUNNING) return false;
    if (once->state == ONCE_IDLE) {
        once->state = ONCE_RUNNING;
        *(bool*)waiter->data = true;
    }
    return true;
}

kova_wait_status_t kova_once_call(kova_once_t* once, kova_once_init_fn init, void* arg,
                                kova_cancel_state_t* cancel, int64_t deadline_ns) {
    sync_source_t* source = source_for(once);
    bool leader = false;
    kova_wait_status_t status = sync_wait(source, once, once_apply, &leader, cancel, deadline_ns);
    if (status != KOVA_WAIT_OK || !leader) return status;
    bool initialized = init && init(arg);
    kova_os_mutex_lock(&source->gate);
    once->state = initialized ? ONCE_DONE : ONCE_IDLE;
    sync_pump_unlock(source, once);
    return initialized ? KOVA_WAIT_OK : KOVA_SYNC_WAIT_INIT_FAILED;
}

typedef struct flight_entry {
    struct flight_entry* next;
    kova_singleflight_t* flight;
    int64_t key;
    int64_t value;
    bool cache;
    bool ready;
} flight_entry_t;

typedef struct {
    flight_entry_t entry;
    bool shared;
} flight_call_t;

static void flight_cache(kova_singleflight_t* sf, int64_t key, int64_t value) {
    if (sf->count < sizeof(sf->entries) / sizeof(sf->entries[0])) {
        sf->entries[sf->count++] = (kova_singleflight_entry_t){key, value, true, 1};
    }
}

static bool flight_apply(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    flight_call_t* call = waiter->data;
    flight_entry_t* own = &call->entry;
    kova_singleflight_t* flight = own->flight;
    if (own->cache) {
        for (size_t i = 0; i < flight->count; ++i) {
            kova_singleflight_entry_t* entry = &flight->entries[i];
            if (entry->key == own->key && entry->ready) {
                ++entry->calls;
                own->value = entry->value;
                call->shared = true;
                return true;
            }
        }
    }
    for (const flight_entry_t* entry = waiter->source->flights; entry; entry = entry->next) {
        if (entry->flight != flight || entry->key != own->key) continue;
        if (!entry->ready) return false;
        own->value = entry->value;
        call->shared = true;
        if (own->cache) flight_cache(flight, own->key, own->value);
        return true;
    }
    own->next = waiter->source->flights;
    waiter->source->flights = own;
    return true;
}

static kova_wait_status_t flight_execute(kova_singleflight_t* sf, int64_t key, kova_sf_loader_fn loader,
                                        void* ctx, bool cache, int64_t* out, bool* shared,
                                        kova_cancel_state_t* cancel, int64_t deadline_ns) {
    sync_source_t* source = source_for(sf);
    flight_call_t call = {.entry = {.flight = sf, .key = key, .cache = cache}};
    kova_wait_status_t status = sync_wait(source, sf, flight_apply, &call, cancel, deadline_ns);
    if (status != KOVA_WAIT_OK) return status;
    if (!call.shared) {
        int64_t value = loader ? loader(key, ctx) : 0;
        kova_os_mutex_lock(&source->gate);
        call.entry.value = value;
        call.entry.ready = true;
        if (cache) flight_cache(sf, key, value);
        sync_pump_unlock(source, sf);

        kova_os_mutex_lock(&source->gate);
        flight_entry_t** link = &source->flights;
        while (*link != &call.entry) link = &(*link)->next;
        *link = call.entry.next;
        kova_os_mutex_unlock(&source->gate);
    }
    if (out) *out = call.entry.value;
    if (shared) *shared = call.shared;
    return status;
}

void kova_singleflight_init(kova_singleflight_t* sf) { memset(sf, 0, sizeof(*sf)); }

int64_t kova_singleflight_do(kova_singleflight_t* sf, int64_t key, kova_sf_loader_fn loader,
                             void* ctx, bool* shared) {
    int64_t value = 0;
    if (flight_execute(sf, key, loader, ctx, true, &value, shared, NULL, 0) != KOVA_WAIT_OK) abort();
    return value;
}

kova_wait_status_t kova_singleflight_do_wait(kova_singleflight_t* sf, int64_t key,
                                           kova_sf_loader_fn loader, void* ctx, int64_t* out,
                                           bool* shared, kova_cancel_state_t* cancel, int64_t deadline_ns) {
    return flight_execute(sf, key, loader, ctx, false, out, shared, cancel, deadline_ns);
}

typedef struct once_map_entry {
    struct once_map_entry* next;
    kova_once_t once;
    int64_t key;
    int64_t value;
    size_t users;
    bool cached;
} once_map_entry_t;

#define ONCE_MAP_BUCKETS 64
struct kova_once_map {
    kova_os_mutex_t gate;
    once_map_entry_t* buckets[ONCE_MAP_BUCKETS];
};

kova_once_map_t* kova_once_map_create(void) {
    kova_once_map_t* map = calloc(1, sizeof(*map));
    if (!map) return NULL;
    if (kova_os_mutex_init(&map->gate)) return map;
    free(map);
    return NULL;
}

void kova_once_map_destroy(kova_once_map_t* map) {
    if (!map) return;
    for (size_t i = 0; i < ONCE_MAP_BUCKETS; ++i) {
        once_map_entry_t* entry = map->buckets[i];
        while (entry) {
            once_map_entry_t* next = entry->next;
            free(entry);
            entry = next;
        }
    }
    kova_os_mutex_destroy(&map->gate);
    free(map);
}

typedef struct {
    once_map_entry_t* entry;
    kova_sf_loader_fn load;
    void* ctx;
} once_map_load_t;

static bool once_map_load(void* arg) {
    once_map_load_t* load = arg;
    load->entry->value = load->load ? load->load(load->entry->key, load->ctx) : 0;
    return true;
}

kova_wait_status_t kova_once_map_get_wait(kova_once_map_t* map, int64_t key, kova_sf_loader_fn loader,
                                        void* ctx, int64_t* out, kova_cancel_state_t* cancel,
                                        int64_t deadline_ns) {
    uint64_t hash = (uint64_t)key;
    size_t bucket = (hash ^ (hash >> 32)) % ONCE_MAP_BUCKETS;
    if (kova_task_is_canceled()) return KOVA_SYNC_WAIT_CANCELED;
    kova_os_mutex_lock(&map->gate);
    once_map_entry_t* entry = map->buckets[bucket];
    while (entry && entry->key != key) entry = entry->next;
    if (!entry) {
        entry = malloc(sizeof(*entry));
        if (entry) {
            *entry = (once_map_entry_t){.next = map->buckets[bucket], .key = key};
            kova_once_init(&entry->once);
            map->buckets[bucket] = entry;
        }
    }
    if (entry) ++entry->users;
    kova_os_mutex_unlock(&map->gate);
    if (!entry) return KOVA_SYNC_WAIT_CLOSED;
    once_map_load_t load = {.entry = entry, .load = loader, .ctx = ctx};
    kova_wait_status_t status = kova_once_call(&entry->once, once_map_load, &load, cancel, deadline_ns);
    kova_os_mutex_lock(&map->gate);
    if (status == KOVA_WAIT_OK) {
        if (out) *out = entry->value;
        entry->cached = true;
    }
    if (--entry->users == 0 && !entry->cached) {
        once_map_entry_t** link = &map->buckets[bucket];
        while (*link != entry) link = &(*link)->next;
        *link = entry->next;
        free(entry);
    }
    kova_os_mutex_unlock(&map->gate);
    return status;
}

void kova_cancel_source_init(kova_cancel_source_t* src) {
    kova_cancel_init(&src->state, NULL, 0);
}
void kova_cancel_source_cancel(kova_cancel_source_t* src) {
    kova_cancel_trigger(&src->state);
}
kova_cancel_state_t* kova_cancel_source_token(kova_cancel_source_t* src) {
    return &src->state;
}

void kova_task_scope_group_init(kova_task_scope_group_t* grp, kova_cancel_state_t* parent, int64_t deadline_ns) {
    memset(grp, 0, sizeof(*grp));
    kova_cancel_init(&grp->root_cancel, parent, deadline_ns);
}

static bool scope_deadline_expired(int64_t deadline_ns) {
    return deadline_ns > 0 && kova_monotonic_now_ns() >= (uint64_t)deadline_ns;
}

int kova_task_scope_spawn(kova_task_scope_group_t* grp, kova_scoped_task_fn fn, void* arg) {
    if (!grp || grp->task_count >= KOVA_SCOPE_MAX_TASKS ||
        scope_deadline_expired(grp->root_cancel.deadline_ns)) return -1;
    int idx = (int)grp->task_count++;
    kova_scoped_task_t* t = &grp->tasks[idx];
    memset(t, 0, sizeof(*t));
    t->fn = fn;
    t->arg = arg;
    kova_cancel_init(&t->cancel, &grp->root_cancel, grp->root_cancel.deadline_ns);
    return idx;
}

int kova_task_scope_join_all(kova_task_scope_group_t* grp) {
    for (size_t i = 0; i < grp->task_count; ++i) {
        kova_scoped_task_t* t = &grp->tasks[i];
        int rc = t->fn(&t->cancel, t->arg, &t->result);
        t->status = rc;
        t->finished = true;
        if (rc > 0) {
            grp->error_count++;
            if (grp->first_error == 0) grp->first_error = rc;
            if (!grp->fail_fast_triggered) {
                grp->fail_fast_triggered = true;
                kova_cancel_trigger(&grp->root_cancel);  // Immediate Fail-Fast broadcast to siblings!
            }
        }
    }
    return grp->first_error;
}

int kova_task_scope_race(kova_task_scope_group_t* grp, size_t* winner_idx, int64_t* winner_val) {
    bool won = false;
    for (size_t i = 0; i < grp->task_count; ++i) {
        kova_scoped_task_t* t = &grp->tasks[i];
        int rc = t->fn(&t->cancel, t->arg, &t->result);
        t->status = rc;
        t->finished = true;
        if (!won && rc == 0) {
            won = true;
            if (winner_idx) *winner_idx = i;
            if (winner_val) *winner_val = t->result;
            kova_cancel_trigger(&grp->root_cancel);  // Cancel losing branches!
        }
    }
    return won ? 0 : (grp->first_error ? grp->first_error : -1);
}

typedef struct {
    sync_source_t drain;
    kova_ws_sched_t* ws;
    kova_local_sched_t* local;
    kova_cancel_state_t cancel;
    size_t active;
    size_t limit;
    bool detached;
    bool sticky_children;
    bool closing;
    bool canceled_child;
    int first_error;
} task_group_t;

struct kova_vscope {
    task_group_t group;
};

struct kova_vsupervisor {
    task_group_t group;
};

typedef struct {
    task_group_t* group;
    kova_scoped_task_fn fn;
    void* arg;
    kova_cancel_subscription_t task_cancellation;
} group_child_t;

static bool task_group_init(task_group_t* group, kova_ws_sched_t* ws, kova_local_sched_t* local,
                            kova_cancel_state_t* parent, int64_t deadline_ns) {
    if ((!ws && !local) || !source_init(&group->drain)) return false;
    group->ws = ws;
    group->local = local;
    kova_cancel_init(&group->cancel, parent, deadline_ns);
    return true;
}

kova_cancel_state_t* kova_cancel_current(void) {
    return kova_task_io_cancel();
}

static void task_group_release(task_group_t* group) {
    sync_source_t* source = &group->drain;
    kova_os_mutex_lock(&source->gate);
    --group->active;
    if (!group->active && group->closing) sync_pump_unlock(source, group);
    else kova_os_mutex_unlock(&source->gate);
}

static void group_child_exited(void* arg, kova_switch_stage_t stage) {
    if (stage != KOVA_SWITCH_AFTER_RETURN) abort();
    group_child_t* child = arg;
    task_group_t* group = child->group;
    free(child);
    task_group_release(group);
}

static void group_cancel_child(void* arg) { kova_task_cancel_exec(arg); }

static void group_child_run(void* arg) {
    group_child_t* child = arg;
    task_group_t* group = child->group;
    kova_context_frame_t* frame = kova_current_frame();
    frame->cancel_state = &group->cancel;
    frame->deadline_ns = group->cancel.deadline_ns > 0 ? (uint64_t)group->cancel.deadline_ns : 0;
    if (group->detached) {
        /* The adopter's scoped allocator and domain may end before this task. */
        frame->mem_mgr = NULL;
        frame->domain = NULL;
    }

    if (group->sticky_children) {
        cancel_attach(&child->task_cancellation, &group->cancel, NULL, group_cancel_child,
                      kova_task_current_exec());
    }
    int64_t result = 0;
    int status = child->fn(&group->cancel, child->arg, &result);
    if (group->sticky_children) cancel_detach(&child->task_cancellation);
    if (status && !group->detached) {
        kova_os_mutex_lock(&group->drain.gate);
        bool fail_fast = status > 0 && !group->first_error;
        if (fail_fast) {
            group->first_error = status;
            group->closing = true;
        }
        if (status < 0) group->canceled_child = true;
        kova_os_mutex_unlock(&group->drain.gate);
        if (fail_fast) kova_cancel_trigger(&group->cancel);
    }
    frame->cancel_state = NULL;
    frame->deadline_ns = 0;

    /* Install only at the terminal return. The scheduler invokes this
     * once, on its own stack, after this child has left its stack. */
    kova_carrier_set_switch_observer(group_child_exited, child);
}

static kova_spawn_err_t task_group_spawn(task_group_t* group, kova_scoped_task_fn fn, void* arg) {
    kova_os_mutex_lock(&group->drain.gate);
    if (group->closing || scope_deadline_expired(group->cancel.deadline_ns) ||
        kova_cancel_is_canceled(&group->cancel)) {
        kova_os_mutex_unlock(&group->drain.gate);
        return KOVA_SPAWN_SHUTTING_DOWN;
    }
    if (group->limit && group->active >= group->limit) {
        kova_os_mutex_unlock(&group->drain.gate);
        return KOVA_SPAWN_OVERLOADED;
    }
    ++group->active;
    kova_os_mutex_unlock(&group->drain.gate);

    kova_spawn_err_t status = KOVA_SPAWN_OVERLOADED;
    group_child_t* child = fn ? malloc(sizeof(*child)) : NULL;
    if (child) {
        *child = (group_child_t){.group = group, .fn = fn, .arg = arg};
        status = group->ws ? kova_ws_sched_spawn(group->ws, group_child_run, child)
                           : kova_local_sched_spawn(group->local, group_child_run, child);
        if (status == KOVA_SPAWN_OK) return status;
        free(child);
    }
    task_group_release(group);
    return status;
}

static bool task_group_drained(sync_waiter_t* waiter, kova_wait_outcome_t* outcome) {
    (void)outcome;
    const task_group_t* group = waiter->owner;
    return !group->active;
}

static void task_group_close(task_group_t* group) {
    kova_os_mutex_lock(&group->drain.gate);
    group->closing = true;
    kova_os_mutex_unlock(&group->drain.gate);
}

static void task_group_wait(task_group_t* group) {
    sync_waiter_t waiter = {
        .source = &group->drain, .owner = group, .apply = task_group_drained,
        .arm = KOVA_WAIT_NO_ARM,
    };
    waiter.node = &waiter.embedded;
    sync_limits_t limits = {.uninterruptible = true};
    if (sync_wait_blocking(&waiter, limits, sync_register, false, NULL) != KOVA_WAIT_OK) abort();
}

static kova_vscope_t* vscope_create(kova_ws_sched_t* ws, kova_local_sched_t* local,
                                   kova_cancel_state_t* parent, int64_t deadline_ns) {
    kova_vscope_t* scope = calloc(1, sizeof(*scope));
    if (!scope) return NULL;
    if (!parent) parent = kova_task_ambient_cancel();
    if (task_group_init(&scope->group, ws, local, parent, deadline_ns)) return scope;
    free(scope);
    return NULL;
}

kova_vscope_t* kova_vscope_create_ws(kova_ws_sched_t* sched, kova_cancel_state_t* parent,
                                    int64_t deadline_ns) {
    return vscope_create(sched, NULL, parent, deadline_ns);
}

kova_vscope_t* kova_vscope_create_local(kova_local_sched_t* sched, kova_cancel_state_t* parent,
                                       int64_t deadline_ns) {
    return vscope_create(NULL, sched, parent, deadline_ns);
}

kova_spawn_err_t kova_vscope_spawn(kova_vscope_t* scope, kova_scoped_task_fn fn, void* arg) {
    if (!scope) return KOVA_SPAWN_SHUTTING_DOWN;
    return task_group_spawn(&scope->group, fn, arg);
}

void kova_vscope_cancel(kova_vscope_t* scope) {
    kova_cancel_trigger(&scope->group.cancel);
}

int kova_vscope_join(kova_vscope_t* scope) {
    task_group_t* group = &scope->group;
    task_group_close(group);
    int64_t deadline = group->cancel.deadline_ns;
    kova_wait_status_t status = sync_wait(&group->drain, group, task_group_drained, NULL, NULL, deadline);
    if (status == KOVA_SYNC_WAIT_TIMED_OUT || status == KOVA_SYNC_WAIT_CANCELED) {
        kova_cancel_trigger(&group->cancel);
        task_group_wait(group);
    } else if (status != KOVA_WAIT_OK) {
        abort();
    }
    if (group->first_error) return group->first_error;
    if (group->canceled_child || kova_cancel_is_canceled(&group->cancel)) return -1;
    return 0;
}

void kova_vscope_destroy(kova_vscope_t* scope) {
    if (!scope) return;
    task_group_t* group = &scope->group;
    task_group_close(group);
    kova_cancel_trigger(&group->cancel);
    task_group_wait(group);
    kova_os_mutex_destroy(&group->drain.gate);
    free(scope);
}

static void task_scope_guard_cleanup(void* ctx, kova_cleanup_reason_t reason) {
    kova_task_scope_guard_t* guard = ctx;
    kova_vscope_t* scope = guard->scope;
    if (reason != KOVA_CLEANUP_NORMAL) kova_vscope_cancel(scope);
    guard->result = kova_vscope_join(scope);
    kova_os_mutex_destroy(&scope->group.drain.gate);
    free(scope);
    guard->scope = NULL;
    if (guard->pinned) kova_coro_unpin_freeze();
}

static bool task_scope_guard_enter(kova_task_scope_guard_t* guard, kova_vscope_t* scope) {
    *guard = (kova_task_scope_guard_t){.scope = scope};
    if (!scope) return false;
    scope->group.sticky_children = true;
    /* Children may borrow addresses in the owner's stack until join. */
    guard->pinned = kova_carrier_may_freeze();
    if (guard->pinned) kova_coro_pin_freeze();
    kova_cleanup_push(&guard->cleanup, KOVA_CLEANUP_KIND_TASK_SCOPE, task_scope_guard_cleanup, guard);
    return true;
}

bool kova_task_scope_guard_enter_ws(kova_task_scope_guard_t* guard, kova_ws_sched_t* sched,
                                    int64_t deadline_ns) {
    return task_scope_guard_enter(guard, kova_vscope_create_ws(sched, NULL, deadline_ns));
}

bool kova_task_scope_guard_enter_local(kova_task_scope_guard_t* guard, kova_local_sched_t* sched,
                                       int64_t deadline_ns) {
    return task_scope_guard_enter(guard, kova_vscope_create_local(sched, NULL, deadline_ns));
}

kova_spawn_err_t kova_task_scope_guard_spawn(kova_task_scope_guard_t* guard,
                                             kova_scoped_task_fn fn, void* arg) {
    if (kova_task_is_canceled()) return KOVA_SPAWN_SHUTTING_DOWN;
    return kova_vscope_spawn(guard->scope, fn, arg);
}

int kova_task_scope_guard_leave(kova_task_scope_guard_t* guard, kova_cleanup_reason_t reason) {
    kova_cleanup_pop(&guard->cleanup);
    task_scope_guard_cleanup(guard, reason);
    return guard->result;
}

static kova_vsupervisor_t* vsupervisor_create(kova_ws_sched_t* ws, kova_local_sched_t* local,
                                             size_t max_detached) {
    kova_vsupervisor_t* supervisor = calloc(1, sizeof(*supervisor));
    if (!supervisor) return NULL;
    if (!task_group_init(&supervisor->group, ws, local, NULL, 0)) {
        free(supervisor);
        return NULL;
    }
    supervisor->group.detached = true;
    supervisor->group.limit = max_detached;
    return supervisor;
}

kova_vsupervisor_t* kova_vsupervisor_create_ws(kova_ws_sched_t* sched, size_t max_detached) {
    return vsupervisor_create(sched, NULL, max_detached);
}

kova_vsupervisor_t* kova_vsupervisor_create_local(kova_local_sched_t* sched, size_t max_detached) {
    return vsupervisor_create(NULL, sched, max_detached);
}

kova_spawn_err_t kova_vsupervisor_adopt(kova_vsupervisor_t* supervisor,
                                       kova_scoped_task_fn fn, void* arg) {
    if (!supervisor) return KOVA_SPAWN_SHUTTING_DOWN;
    return task_group_spawn(&supervisor->group, fn, arg);
}

void kova_vsupervisor_stop(kova_vsupervisor_t* supervisor) {
    task_group_t* group = &supervisor->group;
    task_group_close(group);
    kova_cancel_trigger(&group->cancel);
}

void kova_vsupervisor_drain(kova_vsupervisor_t* supervisor) {
    kova_vsupervisor_stop(supervisor);
    task_group_wait(&supervisor->group);
}

void kova_vsupervisor_destroy(kova_vsupervisor_t* supervisor) {
    if (!supervisor) return;
    kova_vsupervisor_drain(supervisor);
    kova_os_mutex_destroy(&supervisor->group.drain.gate);
    free(supervisor);
}

void kova_supervisor_init(kova_supervisor_t* sup, size_t max_detached) {
    memset(sup, 0, sizeof(*sup));
    sup->max_detached = max_detached;
    kova_task_mgr_init(&sup->mgr, KOVA_CONC_ISOLATED, max_detached);
    kova_cancel_init(&sup->shutdown_cancel, NULL, 0);
}

kova_spawn_err_t kova_supervisor_spawn_detached(kova_supervisor_t* sup, kova_coro_fn_t fn, void* arg) {
    if (sup->stopping) return KOVA_SPAWN_SHUTTING_DOWN;
    if (sup->spawned_detached >= sup->max_detached) return KOVA_SPAWN_OVERLOADED;
    kova_spawn_err_t rc = kova_task_mgr_spawn(&sup->mgr, fn, arg);
    if (rc == KOVA_SPAWN_OK) sup->spawned_detached++;
    return rc;
}

void kova_supervisor_shutdown_and_drain(kova_supervisor_t* sup, kova_chunk_pool_t* pool, void* stuck_chunk) {
    sup->stopping = true;
    kova_cancel_trigger(&sup->shutdown_cancel);
    kova_task_mgr_run_all(&sup->mgr);
    kova_task_mgr_shutdown(&sup->mgr);
    if (pool && stuck_chunk) {
        kova_chunk_pool_freeze_64k(pool, stuck_chunk);
        sup->frozen_chunk_alerts++;
    }
}

static bool shared_lock_poisoned(const _Atomic bool* poisoned, const _Atomic bool* trap_on_poison) {
    if (!atomic_load_explicit(poisoned, memory_order_acquire)) return false;
    if (atomic_load_explicit(trap_on_poison, memory_order_relaxed)) {
        kova_trap_with_kind(KOVA_TRAP_KIND_POISONED_LOCK, "acquisition of a poisoned shared lock");
    }
    return true;
}

static bool shared_exclusive_acquire(_Atomic int32_t* state, int32_t held,
                                     const _Atomic bool* poisoned, const _Atomic bool* trap_on_poison) {
    for (;;) {
        if (shared_lock_poisoned(poisoned, trap_on_poison)) return false;
        int32_t expected = 0;
        if (atomic_compare_exchange_weak_explicit(state, &expected, held, memory_order_acquire,
                                                  memory_order_relaxed)) {
            if (!atomic_load_explicit(poisoned, memory_order_acquire)) return true;
            atomic_store_explicit(state, 0, memory_order_release);
            (void)shared_lock_poisoned(poisoned, trap_on_poison);
            return false;
        }
        if (kova_task_is_canceled()) return false;
        if (kova_carrier_is_coroutine()) kova_coro_yield();
        else kova_wait_spin_yield();
    }
}

static void shared_exclusive_release(_Atomic int32_t* state, _Atomic bool* poisoned,
                                     _Atomic bool* trap_on_poison, kova_cleanup_reason_t reason) {
    if (reason == KOVA_CLEANUP_TRAP) {
        atomic_store_explicit(trap_on_poison, true, memory_order_relaxed);
        atomic_store_explicit(poisoned, true, memory_order_release);
    }
    kova_rt_exit_shared_write_lock();
    atomic_store_explicit(state, 0, memory_order_release);
}

static void mutex_cleanup(void* ctx, kova_cleanup_reason_t reason) {
    kova_mutex_t* m = ctx;
    shared_exclusive_release(&m->locked, &m->poisoned, &m->trap_on_poison, reason);
}

void kova_mutex_init(kova_mutex_t* m) {
    atomic_init(&m->locked, 0);
    atomic_init(&m->poisoned, false);
    atomic_init(&m->trap_on_poison, false);
    m->cleanup = (kova_cleanup_node_t){0};
}

bool kova_mutex_lock(kova_mutex_t* m) {
    if (!shared_exclusive_acquire(&m->locked, 1, &m->poisoned, &m->trap_on_poison)) return false;
    kova_rt_enter_shared_write_lock();
    kova_cleanup_push(&m->cleanup, KOVA_CLEANUP_KIND_LOCK_POISON, mutex_cleanup, m);
    return true;
}

void kova_mutex_unlock(kova_mutex_t* m) {
    kova_cleanup_remove(&m->cleanup);
    mutex_cleanup(m, kova_trap_unwinding() ? KOVA_CLEANUP_TRAP : KOVA_CLEANUP_NORMAL);
}

void kova_mutex_mark_poisoned(kova_mutex_t* m) {
    atomic_store_explicit(&m->poisoned, true, memory_order_release);
    if (kova_cleanup_try_remove(&m->cleanup)) {
        mutex_cleanup(m, kova_trap_unwinding() ? KOVA_CLEANUP_TRAP : KOVA_CLEANUP_NORMAL);
    }
}

static void rwlock_write_cleanup(void* ctx, kova_cleanup_reason_t reason) {
    kova_rwlock_t* rw = ctx;
    shared_exclusive_release(&rw->state, &rw->poisoned, &rw->trap_on_poison, reason);
}

void kova_rwlock_init(kova_rwlock_t* rw) {
    atomic_init(&rw->state, 0);
    atomic_init(&rw->poisoned, false);
    atomic_init(&rw->trap_on_poison, false);
    rw->cleanup = (kova_cleanup_node_t){0};
}

bool kova_rwlock_read_lock(kova_rwlock_t* rw) {
    for (;;) {
        if (shared_lock_poisoned(&rw->poisoned, &rw->trap_on_poison)) return false;
        int32_t state = atomic_load_explicit(&rw->state, memory_order_relaxed);
        if (state >= 0 && state < INT32_MAX &&
            atomic_compare_exchange_weak_explicit(&rw->state, &state, state + 1,
                                                  memory_order_acquire, memory_order_relaxed)) {
            if (!atomic_load_explicit(&rw->poisoned, memory_order_acquire)) return true;
            kova_rwlock_read_unlock(rw);
            (void)shared_lock_poisoned(&rw->poisoned, &rw->trap_on_poison);
            return false;
        }
        if (kova_task_is_canceled()) return false;
        if (kova_carrier_is_coroutine()) kova_coro_yield();
        else kova_wait_spin_yield();
    }
}

void kova_rwlock_read_unlock(kova_rwlock_t* rw) {
    atomic_fetch_sub_explicit(&rw->state, 1, memory_order_release);
}

bool kova_rwlock_write_lock(kova_rwlock_t* rw) {
    if (!shared_exclusive_acquire(&rw->state, -1, &rw->poisoned, &rw->trap_on_poison)) return false;
    kova_rt_enter_shared_write_lock();
    kova_cleanup_push(&rw->cleanup, KOVA_CLEANUP_KIND_LOCK_POISON, rwlock_write_cleanup, rw);
    return true;
}

void kova_rwlock_write_unlock(kova_rwlock_t* rw) {
    kova_cleanup_remove(&rw->cleanup);
    rwlock_write_cleanup(rw, kova_trap_unwinding() ? KOVA_CLEANUP_TRAP : KOVA_CLEANUP_NORMAL);
}

void kova_rwlock_mark_poisoned(kova_rwlock_t* rw) {
    atomic_store_explicit(&rw->poisoned, true, memory_order_release);
    if (kova_cleanup_try_remove(&rw->cleanup)) {
        rwlock_write_cleanup(rw, kova_trap_unwinding() ? KOVA_CLEANUP_TRAP : KOVA_CLEANUP_NORMAL);
    }
}
