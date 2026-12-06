#include "kova/runtime/rt_internal.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* The caller-owned legacy ring retains its manual, FIFO drain semantics.
 * A drain owns its synchronization only while it can have parked tasks. */
typedef struct legacy_drain {
    kova_task_mgr_t* mgr;
    struct legacy_drain* parent;
    kova_os_mutex_t gate;
    kova_os_cond_t changed;
    kova_deadline_queue_t deadlines;
    kova_exec_cache_t fibers;
} legacy_drain_t;

static KOVA_THREAD_LOCAL legacy_drain_t* current_drain;

static legacy_drain_t* find_drain(const kova_task_mgr_t* mgr) {
    for (legacy_drain_t* drain = current_drain; drain; drain = drain->parent) {
        if (drain->mgr == mgr) return drain;
    }
    return NULL;
}

static void ring_push(kova_task_mgr_t* mgr, kova_coro_t* coro) {
    mgr->queue[mgr->q_tail] = coro;
    mgr->q_tail = (mgr->q_tail + 1) % 256;
    ++mgr->q_count;
}

static kova_coro_t* ring_pop(kova_task_mgr_t* mgr) {
    kova_coro_t* coro = mgr->queue[mgr->q_head];
    mgr->queue[mgr->q_head] = NULL;
    mgr->q_head = (mgr->q_head + 1) % 256;
    --mgr->q_count;
    return coro;
}

static void legacy_ready(void* owner, kova_exec_rec_t* rec) {
    legacy_drain_t* drain = owner;
    kova_os_mutex_lock(&drain->gate);
    ring_push(drain->mgr, kova_exec_legacy_coro(rec));
    kova_os_cond_signal(&drain->changed);
    kova_os_mutex_unlock(&drain->gate);
}

static void legacy_deadline_add(void* owner, kova_wake_target_t* target, uint64_t deadline_ns) {
    legacy_drain_t* drain = owner;
    kova_os_mutex_lock(&drain->gate);
    kova_deadline_insert(&drain->deadlines, target, deadline_ns);
    kova_os_mutex_unlock(&drain->gate);
}

static void legacy_deadline_remove(void* owner, kova_wake_target_t* target) {
    legacy_drain_t* drain = owner;
    kova_os_mutex_lock(&drain->gate);
    kova_deadline_remove(&drain->deadlines, target);
    kova_os_mutex_unlock(&drain->gate);
}

static const kova_exec_scheduler_ops_t legacy_ops = {
    legacy_ready, legacy_deadline_add, legacy_deadline_remove,
};

void kova_coro_yield(void) { kova_carrier_yield(); }

void kova_task_mgr_init(kova_task_mgr_t* mgr, kova_conc_mode_t mode, size_t max_tasks) {
    memset(mgr, 0, sizeof(*mgr));
    mgr->mode = mode;
    mgr->max_tasks = (max_tasks > 0 && max_tasks <= 256) ? max_tasks : 256;
}

kova_spawn_err_t kova_task_mgr_spawn(kova_task_mgr_t* mgr, kova_coro_fn_t fn, void* arg) {
    if (!mgr || mgr->shutting_down) return KOVA_SPAWN_SHUTTING_DOWN;
    if (mgr->active_tasks >= mgr->max_tasks) return KOVA_SPAWN_OVERLOADED;
    if (!mgr->active_tasks && kova_stack_slab_size()) {
        mgr->stack_pool = malloc(sizeof(*mgr->stack_pool));
        if (!mgr->stack_pool) return KOVA_SPAWN_OVERLOADED;
        if (!kova_stack_pool_init(mgr->stack_pool, 0, 0)) {
            free(mgr->stack_pool);
            mgr->stack_pool = NULL;
            return KOVA_SPAWN_OVERLOADED;
        }
    }
    legacy_drain_t* drain = find_drain(mgr);
    kova_exec_rec_t* rec = kova_exec_create(fn, arg, mgr->stack_pool, drain ? &drain->fibers : NULL);
    if (!rec) {
        if (!mgr->active_tasks && mgr->stack_pool) {
            kova_stack_pool_destroy(mgr->stack_pool);
            free(mgr->stack_pool);
            mgr->stack_pool = NULL;
        }
        return KOVA_SPAWN_OVERLOADED;
    }

    if (drain) {
        kova_exec_attach(rec, drain, &legacy_ops);
        kova_os_mutex_lock(&drain->gate);
    }
    ring_push(mgr, kova_exec_legacy_coro(rec));
    ++mgr->active_tasks;
    if (drain) kova_os_mutex_unlock(&drain->gate);
    return KOVA_SPAWN_OK;
}

void kova_task_mgr_run_all(kova_task_mgr_t* mgr) {
    if (!mgr || mgr->active_tasks == 0 || find_drain(mgr)) return;
    legacy_drain_t drain = {.mgr = mgr, .parent = current_drain};
    if (!kova_exec_cache_init(&drain.fibers)) abort();
    if (!kova_os_mutex_init(&drain.gate)) abort();
    if (!kova_os_cond_init(&drain.changed)) abort();
    kova_machine_ctx_t scheduler = {0};
    bool converted;
    if (!kova_stack_enter_thread(&scheduler, &converted)) abort();

    current_drain = &drain;
    for (size_t i = 0; i < mgr->q_count; ++i) {
        kova_coro_t* coro = mgr->queue[(mgr->q_head + i) % 256];
        kova_exec_attach(kova_exec_from_legacy_coro(coro), &drain, &legacy_ops);
    }

    kova_os_mutex_lock(&drain.gate);
    while (mgr->active_tasks) {
        kova_wake_target_t* target = kova_deadline_pop(&drain.deadlines, kova_monotonic_now_ns());
        if (target) {
            kova_os_mutex_unlock(&drain.gate);
            kova_deadline_deliver(target);
            kova_os_mutex_lock(&drain.gate);
        } else if (mgr->q_count) {
            kova_exec_rec_t* rec = kova_exec_from_legacy_coro(ring_pop(mgr));
            kova_os_mutex_unlock(&drain.gate);
            bool done = kova_exec_dispatch(rec, &scheduler);
            if (done) kova_exec_recycle(rec, &drain.fibers);
            kova_os_mutex_lock(&drain.gate);
            if (done) --mgr->active_tasks;
        } else {
            kova_os_cond_wait(&drain.changed, &drain.gate, kova_deadline_next(&drain.deadlines));
        }
    }
    kova_os_mutex_unlock(&drain.gate);
    kova_exec_cache_clear(&drain.fibers);
    kova_exec_cache_destroy(&drain.fibers);
    if (mgr->stack_pool) {
        kova_stack_pool_destroy(mgr->stack_pool);
        free(mgr->stack_pool);
        mgr->stack_pool = NULL;
    }
    current_drain = drain.parent;
    kova_stack_leave_thread(converted);
    kova_os_cond_destroy(&drain.changed);
    kova_os_mutex_destroy(&drain.gate);
}

void kova_task_mgr_shutdown(kova_task_mgr_t* mgr) {
    if (!mgr) return;
    mgr->shutting_down = true;
    kova_task_mgr_run_all(mgr);
}

void kova_chan_i64_init(kova_chan_i64_t* ch, size_t cap) {
    memset(ch, 0, sizeof(*ch));
    ch->cap = cap > 0 ? cap : 1;
    ch->buf = (int64_t*)calloc(ch->cap, sizeof(int64_t));
}

void kova_chan_i64_free(kova_chan_i64_t* ch) {
    free(ch->buf);
    memset(ch, 0, sizeof(*ch));
}

bool kova_chan_i64_try_send(kova_chan_i64_t* ch, int64_t val) {
    if (!ch || ch->count >= ch->cap) return false;
    ch->buf[ch->tail] = val;
    ch->tail = (ch->tail + 1) % ch->cap;
    ++ch->count;
    return true;
}

bool kova_chan_i64_try_recv(kova_chan_i64_t* ch, int64_t* out) {
    if (!ch || ch->count == 0) return false;
    if (out) *out = ch->buf[ch->head];
    ch->head = (ch->head + 1) % ch->cap;
    --ch->count;
    return true;
}

static memory_order kova_to_c11_order(kova_mem_order_t o) {
    switch (o) {
        case KOVA_MEM_RELAXED: return memory_order_relaxed;
        case KOVA_MEM_ACQUIRE: return memory_order_acquire;
        case KOVA_MEM_RELEASE: return memory_order_release;
        case KOVA_MEM_ACQ_REL: return memory_order_acq_rel;
        default: return memory_order_seq_cst;
    }
}

kova_task_stats_t kova_task_mgr_stats(const kova_task_mgr_t* mgr) {
    kova_task_stats_t st = {0, 0, 0, 0};
    if (mgr) {
        legacy_drain_t* drain = find_drain(mgr);
        if (drain) kova_os_mutex_lock(&drain->gate);
        st.active_tasks = mgr->active_tasks;
        st.spawned_total = mgr->q_count + mgr->active_tasks;
        if (drain) kova_os_mutex_unlock(&drain->gate);
    }
    return st;
}

int64_t kova_atomic_i64_load(const kova_atomic_i64_t* a, kova_mem_order_t order) {
    return atomic_load_explicit((const _Atomic int64_t*)&a->value, kova_to_c11_order(order));
}

void kova_atomic_i64_store(kova_atomic_i64_t* a, int64_t val, kova_mem_order_t order) {
    atomic_store_explicit((_Atomic int64_t*)&a->value, val, kova_to_c11_order(order));
}

int64_t kova_atomic_i64_fetch_add(kova_atomic_i64_t* a, int64_t delta, kova_mem_order_t order) {
    return atomic_fetch_add_explicit((_Atomic int64_t*)&a->value, delta, kova_to_c11_order(order));
}

bool kova_atomic_i64_cas(kova_atomic_i64_t* a, int64_t* expected, int64_t desired, kova_mem_order_t order) {
    return atomic_compare_exchange_strong_explicit(
        (_Atomic int64_t*)&a->value, expected, desired,
        kova_to_c11_order(order), memory_order_relaxed);
}
