#if !defined(KOVA_WASM_MINIMAL)
#include "kova/runtime/rt_perf_counters.h"
#endif
#define KOVA_RT_WASM_INTERNAL
#include "rt_stackless_internal.h"
#include "kova/runtime/rt_wasm.h"

#if !defined(__wasm__)
#include "kova/runtime/rt_internal.h"
#if !defined(KOVA_WASM_MINIMAL)
#include "kova/runtime/rt_debug.h"
#endif
#include "kova/runtime/rt_kova_abi.h"
#include "kova/runtime/rt_io.h"
#include "kova/runtime/rt_sync.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#define KOVA_SL_READY 0
#define KOVA_SL_RUNNING 1
#define KOVA_SL_PARKED 2
#define KOVA_SL_HEAP_NONE ((size_t)-1)

typedef struct kova_sl_task kova_sl_task_t;
typedef struct sl_wait_target sl_wait_target_t;

struct sl_wait_target {
    kova_sl_task_t* task;
};

struct kova_sl_sched {
#if defined(_WIN32)
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE cond;
#else
    pthread_mutex_t lock;
    pthread_cond_t cond;
#endif
    kova_sl_task_t* ready_head;
    kova_sl_task_t* ready_tail;
    kova_sl_task_t* channel_wait_head;
    kova_sl_task_t* channel_wait_tail;
    kova_sl_task_t** timers;
    size_t timer_len;
    size_t timer_cap;
    size_t active;
    size_t spawned;
    size_t completed;
    size_t max_tasks;
    size_t worker_count;
    bool local;
    bool shutting_down;
#if !defined(_WIN32)
    pthread_t* workers;
#else
    HANDLE* workers;
#endif
};

struct kova_sl_task {
    kova_sl_sched_t* sched;
    kova_sl_entry_fn_t entry;
    void* arg;
    void* handle;
    kova_async_slab_t slab;
    kova_async_frame_hdr_t* frame_head;
    int64_t sleep_deadline;
    int64_t wake_ns;
    int64_t last_status;
    size_t heap_index;
    int32_t state;
    int rearm_ready;
    int parked;
    int wait_armed;
    int wait_is_send;
    int destroying;
    int64_t wait_channel;
    kova_wait_op_t wait_op;
    kova_carrier_wait_node_t wait_node;
    sl_wait_target_t wait_target;
    kova_sl_task_t* next_ready;
    kova_sl_task_t* prev_channel_wait;
    kova_sl_task_t* next_channel_wait;
    int channel_wait_linked;
};

static KOVA_THREAD_LOCAL kova_sl_task_t* sl_current_task;
static KOVA_THREAD_LOCAL int64_t sl_last_status;

static KOVA_RT_ATOMIC(int64_t) g_sl_spawned;
static KOVA_RT_ATOMIC(int64_t) g_sl_completed;
static KOVA_RT_ATOMIC(int64_t) g_sl_active;
static KOVA_RT_ATOMIC(int64_t) g_sl_suspends;

static int64_t sl_now_ns(void) {
#if defined(_WIN32)
    static LARGE_INTEGER frequency;
    static volatile LONG initialized = 0;
    if (InterlockedCompareExchange(&initialized, 1, 0) == 0) {
        QueryPerformanceFrequency(&frequency);
    }
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    if (frequency.QuadPart <= 0) return 0;
    return (int64_t)((double)counter.QuadPart * 1000000000.0 / (double)frequency.QuadPart);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec;
#endif
}

static void sl_lock(kova_sl_sched_t* sched);
static void sl_unlock(kova_sl_sched_t* sched);
static void sl_signal(kova_sl_sched_t* sched);
static void ready_push(kova_sl_sched_t* sched, kova_sl_task_t* task);
#else
static KOVA_WASM_TLS kova_async_frame_hdr_t* sl_frame_head;

KOVA_WASM_ABI kova_async_frame_hdr_t* kova_wasm_swap_frame_head(kova_async_frame_hdr_t* head) {
    kova_async_frame_hdr_t* previous = sl_frame_head;
    sl_frame_head = head;
    return previous;
}
#endif

#if !defined(KOVA_WASM_MINIMAL)
static KOVA_RT_ATOMIC(int64_t) g_sl_fallbacks;

#if defined(__wasm__)
static kova_async_frame_hdr_t** kova_async_frame_slot(void) { return &sl_frame_head; }
#else
kova_async_frame_hdr_t** kova_async_frame_slot(void) {
    return sl_current_task ? &sl_current_task->frame_head : NULL;
}
#endif
#endif

KOVA_WASM_ABI void* kova_async_frame_alloc(size_t bytes) {
#if !defined(KOVA_WASM_MINIMAL)
    void* frame;
#if !defined(__wasm__)
    if (sl_current_task) frame = kova_async_slab_alloc(&sl_current_task->slab, bytes);
    else
#endif
        frame = malloc(bytes ? bytes : 1);
    if (frame) kova_perf_record_frame_size(bytes ? bytes : 1);
    return frame;
#else
#if !defined(__wasm__)
    if (sl_current_task) return kova_async_slab_alloc(&sl_current_task->slab, bytes);
#endif
    return malloc(bytes ? bytes : 1);
#endif
}

KOVA_WASM_ABI void kova_async_frame_free(void* ptr, size_t bytes) {
    if (!ptr) return;
#if defined(__wasm__)
    (void)bytes;
#else
    if (sl_current_task) {
        kova_async_slab_free(&sl_current_task->slab, ptr, bytes);
        return;
    }
#endif
    free(ptr);
}

#if defined(KOVA_WASM_MINIMAL)
/* A standalone link can replace the stubs with the debug pack. Shared
 * modules need strong definitions so LLD resolves local calls directly. */
#if defined(KOVA_WASM_LAYERED)
#define KOVA_WASM_DEBUG_STUB KOVA_WASM_ABI
#else
#define KOVA_WASM_DEBUG_STUB __attribute__((weak))
#endif

KOVA_WASM_DEBUG_STUB
void* kova_async_slab_alloc(kova_async_slab_t* slab, size_t bytes) { (void)slab; return kova_async_frame_alloc(bytes); }

KOVA_WASM_DEBUG_STUB
void kova_async_slab_free(kova_async_slab_t* slab, void* ptr, size_t bytes) { (void)slab; kova_async_frame_free(ptr, bytes); }

KOVA_WASM_DEBUG_STUB
void kova_async_frame_push(kova_async_frame_hdr_t* hdr, const char* fn_name, uint32_t frame_size) {
    (void)hdr;
    (void)fn_name;
    (void)frame_size;
}

KOVA_WASM_DEBUG_STUB
void kova_async_frame_set_point(kova_async_frame_hdr_t* hdr, uint32_t point) { (void)hdr; (void)point; }

KOVA_WASM_DEBUG_STUB
void kova_async_frame_pop(kova_async_frame_hdr_t* hdr) { (void)hdr; }
#undef KOVA_WASM_DEBUG_STUB
#else
void kova_async_frame_push(kova_async_frame_hdr_t* hdr, const char* fn_name, uint32_t frame_size) {
    if (!hdr) return;
    kova_async_frame_hdr_t** slot = kova_async_frame_slot();
    hdr->parent = slot ? *slot : NULL;
    hdr->fn_name = fn_name ? fn_name : "?";
    hdr->suspend_point = 0;
    hdr->frame_size = frame_size;
    if (slot) *slot = hdr;
}

void kova_async_frame_set_point(kova_async_frame_hdr_t* hdr, uint32_t point) {
    if (hdr) hdr->suspend_point = point;
}

void kova_async_frame_pop(kova_async_frame_hdr_t* hdr) {
    kova_async_frame_hdr_t** link = kova_async_frame_slot();
    if (!hdr || !link) return;
    while (*link && *link != hdr) link = &(*link)->parent;
    if (*link == hdr) *link = hdr->parent;
}

#endif

#if !defined(__wasm__)
static void sl_lock(kova_sl_sched_t* sched) {
#if defined(_WIN32)
    EnterCriticalSection(&sched->lock);
#else
    pthread_mutex_lock(&sched->lock);
#endif
}

static void sl_unlock(kova_sl_sched_t* sched) {
#if defined(_WIN32)
    LeaveCriticalSection(&sched->lock);
#else
    pthread_mutex_unlock(&sched->lock);
#endif
}

static void sl_signal(kova_sl_sched_t* sched) {
#if defined(_WIN32)
    WakeAllConditionVariable(&sched->cond);
#else
    pthread_cond_broadcast(&sched->cond);
#endif
}

static void sl_wait_until(kova_sl_sched_t* sched, int64_t deadline_ns) {
#if defined(_WIN32)
    DWORD timeout = INFINITE;
    if (deadline_ns > 0) {
        int64_t delta = deadline_ns - sl_now_ns();
        uint64_t ms = 0;
        if (delta > 0) {
            ms = ((uint64_t)delta + 999999ULL) / 1000000ULL;
            if (ms == 0) ms = 1;
        }
        if (ms > 0x7fffffffULL) ms = 0x7fffffffULL;
        timeout = (DWORD)ms;
    }
    SleepConditionVariableCS(&sched->cond, &sched->lock, timeout);
#else
    if (deadline_ns <= 0) {
        pthread_cond_wait(&sched->cond, &sched->lock);
        return;
    }
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    int64_t delta = deadline_ns - sl_now_ns();
    if (delta <= 0) {
        return;
    }
    rt.tv_sec += (time_t)(delta / 1000000000);
    rt.tv_nsec += (long)(delta % 1000000000);
    if (rt.tv_nsec >= 1000000000L) {
        rt.tv_sec += 1;
        rt.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&sched->cond, &sched->lock, &rt);
#endif
}

static void heap_swap(kova_sl_sched_t* sched, size_t a, size_t b) {
    kova_sl_task_t* left = sched->timers[a];
    kova_sl_task_t* right = sched->timers[b];
    sched->timers[a] = right;
    sched->timers[b] = left;
    right->heap_index = a;
    left->heap_index = b;
}

static void heap_sift_up(kova_sl_sched_t* sched, size_t index) {
    while (index > 0) {
        size_t parent = (index - 1u) / 2u;
        if (sched->timers[parent]->wake_ns <= sched->timers[index]->wake_ns) break;
        heap_swap(sched, parent, index);
        index = parent;
    }
}

static void heap_sift_down(kova_sl_sched_t* sched, size_t index) {
    for (;;) {
        size_t left = index * 2u + 1u;
        size_t right = left + 1u;
        size_t smallest = index;
        if (left < sched->timer_len &&
            sched->timers[left]->wake_ns < sched->timers[smallest]->wake_ns) {
            smallest = left;
        }
        if (right < sched->timer_len &&
            sched->timers[right]->wake_ns < sched->timers[smallest]->wake_ns) {
            smallest = right;
        }
        if (smallest == index) break;
        heap_swap(sched, index, smallest);
        index = smallest;
    }
}

static void timer_push(kova_sl_sched_t* sched, kova_sl_task_t* task) {
    if (sched->timer_len == sched->timer_cap) {
        size_t next_cap = sched->timer_cap ? sched->timer_cap * 2u : 64u;
        kova_sl_task_t** next = (kova_sl_task_t**)realloc(sched->timers, next_cap * sizeof(*next));
        if (!next) kova_rt_fatal_trap("stackless timer table allocation failed");
        sched->timers = next;
        sched->timer_cap = next_cap;
    }
    size_t index = sched->timer_len++;
    sched->timers[index] = task;
    task->heap_index = index;
    heap_sift_up(sched, index);
}

static kova_sl_task_t* timer_pop(kova_sl_sched_t* sched) {
    if (sched->timer_len == 0) return NULL;
    kova_sl_task_t* task = sched->timers[0];
    task->heap_index = KOVA_SL_HEAP_NONE;
    size_t last = --sched->timer_len;
    if (last > 0) {
        sched->timers[0] = sched->timers[last];
        sched->timers[0]->heap_index = 0;
        heap_sift_down(sched, 0);
    }
    return task;
}

static void ready_push(kova_sl_sched_t* sched, kova_sl_task_t* task) {
    task->next_ready = NULL;
    task->state = KOVA_SL_READY;
    if (sched->ready_tail) sched->ready_tail->next_ready = task;
    else sched->ready_head = task;
    sched->ready_tail = task;
}

static kova_sl_task_t* ready_pop(kova_sl_sched_t* sched) {
    kova_sl_task_t* task = sched->ready_head;
    if (!task) return NULL;
    sched->ready_head = task->next_ready;
    if (!sched->ready_head) sched->ready_tail = NULL;
    task->next_ready = NULL;
    return task;
}

static void channel_wait_link_locked(kova_sl_sched_t* sched, kova_sl_task_t* task) {
    if (task->channel_wait_linked) return;
    task->prev_channel_wait = sched->channel_wait_tail;
    task->next_channel_wait = NULL;
    if (sched->channel_wait_tail) sched->channel_wait_tail->next_channel_wait = task;
    else sched->channel_wait_head = task;
    sched->channel_wait_tail = task;
    task->channel_wait_linked = 1;
}

static void channel_wait_unlink_locked(kova_sl_sched_t* sched, kova_sl_task_t* task) {
    if (!task->channel_wait_linked) return;
    if (task->prev_channel_wait) task->prev_channel_wait->next_channel_wait = task->next_channel_wait;
    else sched->channel_wait_head = task->next_channel_wait;
    if (task->next_channel_wait) task->next_channel_wait->prev_channel_wait = task->prev_channel_wait;
    else sched->channel_wait_tail = task->prev_channel_wait;
    task->prev_channel_wait = NULL;
    task->next_channel_wait = NULL;
    task->channel_wait_linked = 0;
}

static void sl_wait_retain(kova_wake_target_t* target) { (void)target; }

static void sl_wait_release(kova_wake_target_t* target) { (void)target; }

static void sl_wait_wake(kova_wake_target_t* target) {
    sl_wait_target_t* wait_target = (sl_wait_target_t*)target;
    kova_sl_task_t* task = wait_target->task;
    if (!task) return;
    kova_wait_gate_lock(&task->wait_op.gate);
    kova_wait_outcome_t outcome = task->wait_op.outcome;
    kova_wait_gate_unlock(&task->wait_op.gate);
    if (outcome != KOVA_WAIT_PENDING) task->last_status = (int64_t)outcome;

    kova_sl_sched_t* sched = task->sched;
    sl_lock(sched);
    task->wait_armed = 0;
    channel_wait_unlink_locked(sched, task);
    if (!task->destroying) {
        if (task->state == KOVA_SL_RUNNING) {
            task->rearm_ready = 1;
        } else if (task->state == KOVA_SL_PARKED) {
            ready_push(sched, task);
            sl_signal(sched);
        }
    }
    sl_unlock(sched);
}

static const kova_wake_ops_t sl_wait_ops = {sl_wait_retain, sl_wait_release, sl_wait_wake};

static void sl_wait_op_reset(kova_sl_task_t* task) {
    kova_wait_op_t* op = &task->wait_op;
    kova_wait_gate_init(&op->gate);
    op->outcome = KOVA_WAIT_PENDING;
    op->winning_arm = KOVA_WAIT_NO_ARM;
    op->result = 0;
    op->user = NULL;
    op->waker = (kova_carrier_waker_t){(kova_wake_target_t*)&task->wait_target, &sl_wait_ops};
    task->wait_node = (kova_carrier_wait_node_t){0};
    task->wait_target.task = task;
}

static void move_due_timers(kova_sl_sched_t* sched, int64_t now) {
    while (sched->timer_len > 0 && sched->timers[0]->wake_ns <= now) {
        kova_sl_task_t* task = timer_pop(sched);
        if (task && task->state == KOVA_SL_PARKED) ready_push(sched, task);
    }
}

static int64_t next_timer_deadline(kova_sl_sched_t* sched) {
    return sched->timer_len ? sched->timers[0]->wake_ns : 0;
}

static void task_complete(kova_sl_task_t* task) {
    kova_sl_sched_t* sched = task->sched;
    kova_async_slab_destroy(&task->slab);
    kova_rt_atomic_add(&g_sl_completed, 1, memory_order_acq_rel);
    kova_rt_atomic_sub(&g_sl_active, 1, memory_order_acq_rel);
    sl_lock(sched);
    if (sched->completed < SIZE_MAX) sched->completed += 1;
    if (sched->active > 0) sched->active -= 1;
    if (sched->active == 0) sl_signal(sched);
    sl_unlock(sched);
    free(task);
}

static void task_run(kova_sl_task_t* task) {
    kova_sl_sched_t* sched = task->sched;
    sl_current_task = task;
    sl_last_status = task->last_status;
    task->state = KOVA_SL_RUNNING;

    bool done = false;
    if (!task->handle) {
        task->handle = task->entry(task->arg);
        if (!task->handle) done = true;
    }
    if (!done) done = kova_sl_coro_step(task->handle) == 0;

    if (done) {
        if (task->handle) {
            kova_sl_coro_destroy(task->handle);
            task->handle = NULL;
        }
        sl_current_task = NULL;
        task_complete(task);
        return;
    }

    sl_lock(sched);
    if (task->rearm_ready) {
        task->rearm_ready = 0;
        ready_push(sched, task);
    } else if (task->wait_armed) {
        task->state = KOVA_SL_PARKED;
    } else if (task->parked) {
        task->parked = 0;
        task->state = KOVA_SL_PARKED;
        timer_push(sched, task);
    } else {
        /* Defensive: an updated lowering that suspends without arming must
         * not strand the task forever. */
        ready_push(sched, task);
    }
    sl_signal(sched);
    sl_unlock(sched);
    sl_current_task = NULL;
}

#if !defined(_WIN32)
static void* sl_worker_main(void* arg) {
#if !defined(KOVA_WASM_MINIMAL)
    kova_debug_prepare_thread_stack();
#endif
    kova_sl_sched_t* sched = (kova_sl_sched_t*)arg;
    for (;;) {
        sl_lock(sched);
        for (;;) {
            int64_t now = sl_now_ns();
            move_due_timers(sched, now);
            if (sched->ready_head) break;
            if (sched->shutting_down) {
                sl_unlock(sched);
                return NULL;
            }
            int64_t deadline = next_timer_deadline(sched);
            sl_wait_until(sched, deadline);
        }
        kova_sl_task_t* task = ready_pop(sched);
        sl_unlock(sched);
        if (task) task_run(task);
    }
}
#else
static DWORD WINAPI sl_worker_main(LPVOID arg) {
#if !defined(KOVA_WASM_MINIMAL)
    kova_debug_prepare_thread_stack();
#endif
    kova_sl_sched_t* sched = (kova_sl_sched_t*)arg;
    for (;;) {
        sl_lock(sched);
        for (;;) {
            int64_t now = sl_now_ns();
            move_due_timers(sched, now);
            if (sched->ready_head) break;
            if (sched->shutting_down) {
                sl_unlock(sched);
                return 0;
            }
            int64_t deadline = next_timer_deadline(sched);
            sl_wait_until(sched, deadline);
        }
        kova_sl_task_t* task = ready_pop(sched);
        sl_unlock(sched);
        if (task) task_run(task);
    }
}
#endif

static kova_sl_sched_t* sched_create_common(size_t max_tasks, bool local) {
    kova_sl_sched_t* sched = (kova_sl_sched_t*)calloc(1, sizeof(*sched));
    if (!sched) return NULL;
#if defined(_WIN32)
    InitializeCriticalSection(&sched->lock);
    InitializeConditionVariable(&sched->cond);
#else
    if (pthread_mutex_init(&sched->lock, NULL) != 0) {
        free(sched);
        return NULL;
    }
    if (pthread_cond_init(&sched->cond, NULL) != 0) {
        pthread_mutex_destroy(&sched->lock);
        free(sched);
        return NULL;
    }
#endif
    sched->max_tasks = max_tasks;
    sched->local = local;
    return sched;
}

kova_sl_sched_t* kova_sl_sched_create(size_t num_workers, size_t max_tasks) {
    kova_sl_sched_t* sched = sched_create_common(max_tasks, false);
    if (!sched) return NULL;
    if (num_workers == 0) num_workers = 2;
    sched->worker_count = num_workers;
#if defined(_WIN32)
    sched->workers = (HANDLE*)calloc(num_workers, sizeof(HANDLE));
#else
    sched->workers = (pthread_t*)calloc(num_workers, sizeof(pthread_t));
#endif
    if (!sched->workers) {
        kova_sl_sched_destroy(sched);
        return NULL;
    }
    for (size_t i = 0; i < num_workers; ++i) {
#if defined(_WIN32)
        sched->workers[i] = CreateThread(NULL, 0, sl_worker_main, sched, 0, NULL);
        if (!sched->workers[i]) {
            sched->worker_count = i;
            kova_sl_sched_destroy(sched);
            return NULL;
        }
#else
        if (pthread_create(&sched->workers[i], NULL, sl_worker_main, sched) != 0) {
            sched->worker_count = i;
            kova_sl_sched_destroy(sched);
            return NULL;
        }
#endif
    }
    return sched;
}

kova_sl_sched_t* kova_sl_sched_create_local(size_t max_tasks) {
    return sched_create_common(max_tasks, true);
}

static void task_destroy_idle(kova_sl_sched_t* sched, kova_sl_task_t* task) {
    if (!task) return;
    sl_lock(sched);
    task->destroying = 1;
    channel_wait_unlink_locked(sched, task);
    int wait_armed = task->wait_armed;
    task->wait_armed = 0;
    sl_unlock(sched);
    if (wait_armed) {
        if (task->wait_is_send) {
            kova_mpmc_chan_wait_op_cancel_send((kova_mpmc_chan_t*)(intptr_t)task->wait_channel,
                                               &task->wait_op, &task->wait_node);
        } else {
            kova_mpmc_chan_wait_op_cancel_recv((kova_mpmc_chan_t*)(intptr_t)task->wait_channel,
                                               &task->wait_op, &task->wait_node);
        }
    }
    kova_sl_task_t* previous = sl_current_task;
    sl_current_task = task;
    if (task->handle) {
        kova_sl_coro_destroy(task->handle);
        task->handle = NULL;
    }
    sl_current_task = previous;
    kova_async_slab_destroy(&task->slab);
    kova_rt_atomic_sub(&g_sl_active, 1, memory_order_acq_rel);
    if (sched->active > 0) sched->active -= 1;
    free(task);
}

void kova_sl_sched_destroy(kova_sl_sched_t* sched) {
    if (!sched) return;
#if defined(_WIN32)
    if (sched->workers) {
        sl_lock(sched);
        sched->shutting_down = true;
        sl_signal(sched);
        sl_unlock(sched);
        for (size_t i = 0; i < sched->worker_count; ++i) {
            if (sched->workers[i]) {
                WaitForSingleObject(sched->workers[i], INFINITE);
                CloseHandle(sched->workers[i]);
            }
        }
        free(sched->workers);
        sched->workers = NULL;
    }
#else
    if (sched->workers) {
        sl_lock(sched);
        sched->shutting_down = true;
        sl_signal(sched);
        sl_unlock(sched);
        for (size_t i = 0; i < sched->worker_count; ++i) {
            pthread_join(sched->workers[i], NULL);
        }
        free(sched->workers);
        sched->workers = NULL;
    }
#endif
    while (sched->channel_wait_head) {
        kova_sl_task_t* task = sched->channel_wait_head;
        sl_lock(sched);
        task->destroying = 1;
        channel_wait_unlink_locked(sched, task);
        int wait_armed = task->wait_armed;
        task->wait_armed = 0;
        sl_unlock(sched);
        if (wait_armed) {
            if (task->wait_is_send) {
                kova_mpmc_chan_wait_op_cancel_send((kova_mpmc_chan_t*)(intptr_t)task->wait_channel,
                                                   &task->wait_op, &task->wait_node);
            } else {
                kova_mpmc_chan_wait_op_cancel_recv((kova_mpmc_chan_t*)(intptr_t)task->wait_channel,
                                                   &task->wait_op, &task->wait_node);
            }
        }
        task_destroy_idle(sched, task);
    }
    while (sched->ready_head) task_destroy_idle(sched, ready_pop(sched));
    while (sched->timer_len > 0) task_destroy_idle(sched, timer_pop(sched));
    free(sched->timers);
#if defined(_WIN32)
    DeleteCriticalSection(&sched->lock);
#else
    pthread_cond_destroy(&sched->cond);
    pthread_mutex_destroy(&sched->lock);
#endif
    free(sched);
}

int32_t kova_sl_sched_spawn(kova_sl_sched_t* sched, kova_sl_entry_fn_t entry, void* arg) {
    if (!sched || !entry) return KOVA_SPAWN_SHUTTING_DOWN;
    kova_sl_task_t* task = (kova_sl_task_t*)calloc(1, sizeof(*task));
    if (!task) return KOVA_SPAWN_OVERLOADED;
    task->sched = sched;
    task->entry = entry;
    task->arg = arg;
    task->heap_index = KOVA_SL_HEAP_NONE;
    task->state = KOVA_SL_READY;
    kova_async_slab_init(&task->slab, KOVA_ASYNC_FRAME_LIMIT);

    sl_lock(sched);
    if (sched->shutting_down) {
        sl_unlock(sched);
        free(task);
        return KOVA_SPAWN_SHUTTING_DOWN;
    }
    if (sched->max_tasks && sched->active >= sched->max_tasks) {
        sl_unlock(sched);
        free(task);
        return KOVA_SPAWN_OVERLOADED;
    }
    sched->active += 1;
    sched->spawned += 1;
    ready_push(sched, task);
    sl_signal(sched);
    sl_unlock(sched);
    kova_rt_atomic_add(&g_sl_spawned, 1, memory_order_acq_rel);
    kova_rt_atomic_add(&g_sl_active, 1, memory_order_acq_rel);
    return KOVA_SPAWN_OK;
}

int32_t kova_sl_sched_wait_idle(kova_sl_sched_t* sched, int64_t deadline_ns) {
    if (!sched) return 0;
    if (sched->local) {
        for (;;) {
            sl_lock(sched);
            int64_t now = sl_now_ns();
            move_due_timers(sched, now);
            if (sched->active == 0) {
                sl_unlock(sched);
                return 1;
            }
            if (sched->ready_head) {
                kova_sl_task_t* task = ready_pop(sched);
                sl_unlock(sched);
                task_run(task);
                continue;
            }
            int64_t next = next_timer_deadline(sched);
            int64_t wake = next;
            if (deadline_ns > 0 && (wake == 0 || deadline_ns < wake)) wake = deadline_ns;
            if (wake == 0) {
                sl_unlock(sched);
                return sched->active == 0;
            }
            sl_wait_until(sched, wake);
            sl_unlock(sched);
            if (deadline_ns > 0 && sl_now_ns() >= deadline_ns) {
                sl_lock(sched);
                int32_t idle = sched->active == 0;
                sl_unlock(sched);
                return idle;
            }
        }
    }

    sl_lock(sched);
    while (sched->active > 0) {
        if (deadline_ns > 0 && sl_now_ns() >= deadline_ns) break;
        sl_wait_until(sched, deadline_ns);
    }
    int32_t idle = sched->active == 0;
    sl_unlock(sched);
    return idle;
}

kova_sl_stats_t kova_sl_sched_stats(kova_sl_sched_t* sched) {
    kova_sl_stats_t stats = {0};
    if (!sched) return stats;
    sl_lock(sched);
    stats.spawned = (int64_t)sched->spawned;
    stats.completed = (int64_t)sched->completed;
    stats.active = (int64_t)sched->active;
    sl_unlock(sched);
    stats.suspends = kova_rt_atomic_load(&g_sl_suspends, memory_order_relaxed);
    kova_async_slab_read_stats(&stats);
    stats.stackful_fallbacks = kova_rt_atomic_load(&g_sl_fallbacks, memory_order_relaxed);
    return stats;
}

#endif


#if !defined(KOVA_WASM_MINIMAL)
kova_sl_stats_t kova_sl_global_stats(void) {
    kova_sl_stats_t stats = {0};
#if !defined(__wasm__)
    stats.spawned = kova_rt_atomic_load(&g_sl_spawned, memory_order_relaxed);
    stats.completed = kova_rt_atomic_load(&g_sl_completed, memory_order_relaxed);
    stats.active = kova_rt_atomic_load(&g_sl_active, memory_order_relaxed);
    stats.suspends = kova_rt_atomic_load(&g_sl_suspends, memory_order_relaxed);
#endif
    kova_async_slab_read_stats(&stats);
    stats.stackful_fallbacks = kova_rt_atomic_load(&g_sl_fallbacks, memory_order_relaxed);
    return stats;
}

void kova_sl_record_stackful_fallback(void) {
    kova_rt_atomic_add(&g_sl_fallbacks, 1, memory_order_relaxed);
    kova_perf_count(KOVA_PERF_stackless_fallbacks, 1);
}

#endif

#if !defined(__wasm__)
int32_t kova_sl_yield_arm(void) {
    kova_sl_task_t* task = sl_current_task;
    if (!task) return 0;
    task->rearm_ready = 1;
    kova_rt_atomic_add(&g_sl_suspends, 1, memory_order_relaxed);
#if !defined(KOVA_WASM_MINIMAL)
    kova_perf_count(KOVA_PERF_stackless_suspends, 1);
#endif
    return 1;
}

int32_t kova_sl_sleep_try(int64_t ns) {
    kova_sl_task_t* task = sl_current_task;
    if (ns < 0) {
        sl_last_status = KOVA_IO_OTHER;
        if (task) task->last_status = KOVA_IO_OTHER;
        return KOVA_IO_OTHER;
    }
    if (ns == 0) {
        if (task) task->sleep_deadline = 0;
        sl_last_status = KOVA_IO_OK;
        if (task) task->last_status = KOVA_IO_OK;
        return 0;
    }
    if (!task) return 0;
    if (task->sleep_deadline != 0 && sl_now_ns() >= task->sleep_deadline) {
        task->sleep_deadline = 0;
        sl_last_status = KOVA_IO_OK;
        task->last_status = KOVA_IO_OK;
        return 0;
    }
    return KOVA_SL_PENDING;
}

int32_t kova_sl_sleep_arm(int64_t ns) {
    kova_sl_task_t* task = sl_current_task;
    if (ns < 0) {
        sl_last_status = KOVA_IO_OTHER;
        if (task) task->last_status = KOVA_IO_OTHER;
        return KOVA_IO_OTHER;
    }
    if (!task) return 0;
    if (ns == 0) {
        task->sleep_deadline = 0;
        return 0;
    }
    if (task->sleep_deadline == 0) task->sleep_deadline = sl_now_ns() + ns;
    task->wake_ns = task->sleep_deadline;
    task->parked = 1;
    kova_rt_atomic_add(&g_sl_suspends, 1, memory_order_relaxed);
#if !defined(KOVA_WASM_MINIMAL)
    kova_perf_count(KOVA_PERF_stackless_suspends, 1);
#endif
    return 0;
}

int32_t kova_sl_chan_recv_try(int64_t channel, int64_t slot) {
    if (!channel || !slot) {
        sl_last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        if (sl_current_task) sl_current_task->last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        return 4;
    }
    kova_wait_status_t status = KOVA_WAIT_PENDING;
    if (kova_mpmc_chan_try_recv_status((kova_mpmc_chan_t*)(intptr_t)channel,
                                       (int64_t*)(intptr_t)slot, &status)) {
        sl_last_status = status;
        if (sl_current_task) sl_current_task->last_status = status;
        return 0;
    }
    sl_last_status = 0;
    if (sl_current_task) sl_current_task->last_status = 0;
    return KOVA_SL_PENDING;
}

static int32_t sl_wait_channel(int64_t channel, int64_t argument, bool send) {
    kova_sl_task_t* task = sl_current_task;
    if (!task) return 0;
    if (!channel || (!send && !argument)) {
        sl_last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        task->last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        return KOVA_SYNC_WAIT_INIT_FAILED;
    }

    kova_sl_sched_t* sched = task->sched;
    sl_wait_op_reset(task);
    sl_lock(sched);
    task->wait_channel = channel;
    task->wait_is_send = send ? 1 : 0;
    task->wait_armed = 1;
    task->last_status = KOVA_WAIT_PENDING;
    channel_wait_link_locked(sched, task);
    sl_unlock(sched);

    kova_wait_status_t status = KOVA_SYNC_WAIT_CLOSED;
    bool immediate =
        send ? kova_mpmc_chan_wait_op_arm_send((kova_mpmc_chan_t*)(intptr_t)channel, argument,
                                               &task->wait_op, &task->wait_node, &status)
             : kova_mpmc_chan_wait_op_arm_recv((kova_mpmc_chan_t*)(intptr_t)channel,
                                               &task->wait_op, &task->wait_node,
                                               (int64_t*)(intptr_t)argument, &status);
    if (immediate) {
        sl_lock(sched);
        sl_last_status = status;
        task->last_status = status;
        task->wait_armed = 0;
        channel_wait_unlink_locked(sched, task);
        sl_unlock(sched);
        return 0;
    }
    kova_rt_atomic_add(&g_sl_suspends, 1, memory_order_relaxed);
#if !defined(KOVA_WASM_MINIMAL)
    kova_perf_count(KOVA_PERF_stackless_suspends, 1);
#endif
    return KOVA_SL_PENDING;
}

int32_t kova_sl_chan_recv_arm(int64_t channel, int64_t slot) {
    return sl_wait_channel(channel, slot, false);
}

int32_t kova_sl_chan_send_try(int64_t channel, int64_t value) {
    if (!channel) {
        sl_last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        if (sl_current_task) sl_current_task->last_status = KOVA_SYNC_WAIT_INIT_FAILED;
        return 4;
    }
    kova_wait_status_t status = KOVA_WAIT_PENDING;
    if (kova_mpmc_chan_try_send_status((kova_mpmc_chan_t*)(intptr_t)channel, value, &status)) {
        sl_last_status = status;
        if (sl_current_task) sl_current_task->last_status = status;
        return 0;
    }
    sl_last_status = 0;
    if (sl_current_task) sl_current_task->last_status = 0;
    return KOVA_SL_PENDING;
}

int32_t kova_sl_chan_send_arm(int64_t channel, int64_t value) {
    return sl_wait_channel(channel, value, true);
}

int64_t kova_sl_last_status(void) {
    return sl_last_status ? sl_last_status : KOVA_WAIT_OK;
}

#endif

KOVA_WASM_ABI int32_t kova_sl_coro_step(void* handle) {
    if (!handle) return 0;
    void** words = (void**)handle;
    kova_sl_resume_fn_t resume = (kova_sl_resume_fn_t)words[0];
    if (!resume) return 0;
    resume(handle);
    return words[0] != NULL;
}

KOVA_WASM_ABI void kova_sl_coro_destroy(void* handle) {
    if (!handle) return;
    void** words = (void**)handle;
    kova_sl_destroy_fn_t destroy = (kova_sl_destroy_fn_t)words[1];
    if (destroy) destroy(handle);
}
