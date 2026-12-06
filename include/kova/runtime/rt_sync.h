#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kova/runtime/rt_core.h"

#if defined(__cplusplus)
#include <atomic>
#else
#include <stdatomic.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Cooperative shared locks. The exclusive owner owns the cleanup node until
 * release. A trap while held poisons and releases the lock before fatal exit. */
typedef struct {
#if defined(__cplusplus)
    std::atomic<int32_t> locked;
    std::atomic<bool> poisoned;
    std::atomic<bool> trap_on_poison;
#else
    _Atomic int32_t locked;
    _Atomic bool poisoned;
    _Atomic bool trap_on_poison;
#endif
    kova_cleanup_node_t cleanup;
} kova_mutex_t;

void kova_mutex_init(kova_mutex_t* m);
bool kova_mutex_lock(kova_mutex_t* m);
void kova_mutex_unlock(kova_mutex_t* m);
/* Explicit legacy poisoning still returns false on acquisition. */
void kova_mutex_mark_poisoned(kova_mutex_t* m);

typedef struct {
#if defined(__cplusplus)
    std::atomic<int32_t> state;
    std::atomic<bool> poisoned;
    std::atomic<bool> trap_on_poison;
#else
    _Atomic int32_t state;
    _Atomic bool poisoned;
    _Atomic bool trap_on_poison;
#endif
    kova_cleanup_node_t cleanup;
} kova_rwlock_t;

void kova_rwlock_init(kova_rwlock_t* rw);
bool kova_rwlock_read_lock(kova_rwlock_t* rw);
void kova_rwlock_read_unlock(kova_rwlock_t* rw);
bool kova_rwlock_write_lock(kova_rwlock_t* rw);
void kova_rwlock_write_unlock(kova_rwlock_t* rw);
void kova_rwlock_mark_poisoned(kova_rwlock_t* rw);

// Carrier-agnostic 2-word Waker + stack-intrusive WaitNode
typedef void (*kova_wake_fn_t)(void* carrier_ctx);

/* Engine-private wait primitives, also available to stackless interop. */
typedef struct kova_wait_op kova_wait_op_t;
typedef struct kova_carrier_wait_node kova_carrier_wait_node_t;

typedef struct {
    void* carrier_ctx;
    kova_wake_fn_t wake_fn;
} kova_waker_t;

typedef struct kova_wait_node {
    kova_waker_t waker;
    uint64_t span_id;
    int64_t deadline_ns;
    bool woken;
    struct kova_wait_node* next;
} kova_wait_node_t;

typedef struct {
    kova_wait_node_t* head;
    kova_wait_node_t* tail;
    size_t count;
} kova_wait_queue_t;

void kova_wait_queue_init(kova_wait_queue_t* q);
void kova_wait_queue_push(kova_wait_queue_t* q, kova_wait_node_t* node);
bool kova_wait_queue_remove(kova_wait_queue_t* q, kova_wait_node_t* node);
bool kova_wait_queue_wake_one(kova_wait_queue_t* q);
size_t kova_wait_queue_wake_all(kova_wait_queue_t* q);

typedef struct kova_cancel_state kova_cancel_state_t;
typedef int32_t kova_wait_status_t;
enum {
    KOVA_WAIT_OK = 1,
    KOVA_SYNC_WAIT_CANCELED = 2,
    KOVA_SYNC_WAIT_TIMED_OUT = 3,
    KOVA_SYNC_WAIT_CLOSED = 4,
    KOVA_SYNC_WAIT_LAGGED = 5,
    KOVA_SYNC_WAIT_INIT_FAILED = 6,
};

/* Blocking operations accept a NULL cancel token and an absolute monotonic
 * deadline in nanoseconds. A deadline <= 0 is indefinite. The token can
 * supply an earlier deadline. Output parameters change only on success,
 * except for explicit lag reporting and the winning select index. */
typedef struct kova_mpmc_chan kova_mpmc_chan_t;
/* A zero-capacity channel transfers directly between a sender and receiver. */
kova_mpmc_chan_t* kova_mpmc_chan_create(size_t capacity);
/* Close wakes waiters. Destroy requires all callers to have returned. */
void kova_mpmc_chan_close(kova_mpmc_chan_t* ch);
void kova_mpmc_chan_destroy(kova_mpmc_chan_t* ch);
bool kova_mpmc_chan_try_send(kova_mpmc_chan_t* ch, int64_t value);
bool kova_mpmc_chan_try_recv(kova_mpmc_chan_t* ch, int64_t* out);
/* Immediate probes for select fast paths. Returns true for either a successful
 * transfer or terminal closure, with the exact wait status in status_out. */
bool kova_mpmc_chan_try_send_status(kova_mpmc_chan_t* ch, int64_t value,
                                    kova_wait_status_t* status_out);
bool kova_mpmc_chan_try_recv_status(kova_mpmc_chan_t* ch, int64_t* out,
                                    kova_wait_status_t* status_out);
kova_wait_status_t kova_mpmc_chan_send_wait(kova_mpmc_chan_t* ch, int64_t value,
                                          kova_cancel_state_t* cancel, int64_t deadline_ns);
kova_wait_status_t kova_mpmc_chan_recv_wait(kova_mpmc_chan_t* ch, int64_t* out,
                                          kova_cancel_state_t* cancel, int64_t deadline_ns);

/* Non-blocking waker hooks for stackless (Tier 4) consumers. Arm registers a
 * waiter without parking the caller's OS stack. Both return true when the
 * operation completed immediately and false when the caller must wait for the
 * wait operation's carrier waker. Cancel unlinks and releases the arm; it is
 * safe to call after completion. */
bool kova_mpmc_chan_wait_op_arm_recv(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                    kova_carrier_wait_node_t* node, int64_t* out_val,
                                    kova_wait_status_t* out_status);
void kova_mpmc_chan_wait_op_cancel_recv(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                       kova_carrier_wait_node_t* node);
bool kova_mpmc_chan_wait_op_arm_send(kova_mpmc_chan_t* ch, int64_t value, kova_wait_op_t* op,
                                    kova_carrier_wait_node_t* node,
                                    kova_wait_status_t* out_status);
void kova_mpmc_chan_wait_op_cancel_send(kova_mpmc_chan_t* ch, kova_wait_op_t* op,
                                       kova_carrier_wait_node_t* node);

// 1. oneshot.Channel[i64]
typedef struct {
    int64_t value;
    bool sent;
    bool closed;
    kova_wait_queue_t waiters;
} kova_oneshot_i64_t;

void kova_oneshot_i64_init(kova_oneshot_i64_t* ch);
bool kova_oneshot_i64_send(kova_oneshot_i64_t* ch, int64_t val);
bool kova_oneshot_i64_try_recv(kova_oneshot_i64_t* ch, int64_t* out);
void kova_oneshot_i64_close(kova_oneshot_i64_t* ch);
kova_wait_status_t kova_oneshot_i64_recv_wait(kova_oneshot_i64_t* ch, int64_t* out,
                                            kova_cancel_state_t* cancel, int64_t deadline_ns);

// 2. watch.Channel[i64] (latest state and an independent version per receiver)
typedef struct {
    int64_t value;
    uint64_t version;
    kova_wait_queue_t waiters;
} kova_watch_i64_t;

void kova_watch_i64_init(kova_watch_i64_t* ch, int64_t initial);
void kova_watch_i64_send(kova_watch_i64_t* ch, int64_t val);
bool kova_watch_i64_changed(const kova_watch_i64_t* ch, uint64_t* last_seen_ver, int64_t* out);
kova_wait_status_t kova_watch_i64_changed_wait(const kova_watch_i64_t* ch, uint64_t* last_seen_ver,
                                              int64_t* out, kova_cancel_state_t* cancel,
                                              int64_t deadline_ns);

// 3. broadcast.Channel[i64] (bounded ring buffer with Lagged detection)
#define KOVA_BROADCAST_CAP 16
typedef enum {
    KOVA_BCAST_OK = 0,
    KOVA_BCAST_EMPTY = 1,
    KOVA_BCAST_LAGGED = 2,
} kova_bcast_status_t;

typedef struct {
    int64_t ring[KOVA_BROADCAST_CAP];
    uint64_t head_seq;  // next sequence number to write
    kova_wait_queue_t waiters;
} kova_broadcast_i64_t;

void kova_broadcast_i64_init(kova_broadcast_i64_t* ch);
void kova_broadcast_i64_send(kova_broadcast_i64_t* ch, int64_t val);
kova_bcast_status_t kova_broadcast_i64_try_recv(const kova_broadcast_i64_t* ch, uint64_t* cursor, int64_t* out, uint64_t* skipped);
/* Subscribe to future messages. Use a zero cursor to start at the beginning
 * of the stream. Each receiver owns its cursor. A lagged receive advances it
 * to the oldest retained message and reports how many messages were skipped. */
uint64_t kova_broadcast_i64_subscribe(const kova_broadcast_i64_t* ch);
kova_wait_status_t kova_broadcast_i64_recv_wait(const kova_broadcast_i64_t* ch, uint64_t* cursor,
                                               int64_t* out, uint64_t* skipped,
                                               kova_cancel_state_t* cancel, int64_t deadline_ns);

// 4. Completion latch & Shutdown signal
typedef struct {
    bool completed;
    kova_wait_queue_t waiters;
} kova_completion_t;

void kova_completion_init(kova_completion_t* c);
void kova_completion_complete(kova_completion_t* c);
bool kova_completion_is_done(const kova_completion_t* c);
void kova_completion_signal(kova_completion_t* c);
kova_wait_status_t kova_completion_wait(kova_completion_t* c, kova_cancel_state_t* cancel,
                                       int64_t deadline_ns);

typedef struct { kova_completion_t completion; } kova_shutdown_t;
void kova_shutdown_init(kova_shutdown_t* shutdown);
void kova_shutdown_trigger(kova_shutdown_t* shutdown);
kova_wait_status_t kova_shutdown_wait(kova_shutdown_t* shutdown, kova_cancel_state_t* cancel,
                                     int64_t deadline_ns);

typedef enum {
    KOVA_SELECT_RECV,
    KOVA_SELECT_SEND,
    KOVA_SELECT_COMPLETION,
    KOVA_SELECT_CANCEL,
    KOVA_SELECT_DEADLINE,
} kova_select_kind_t;

typedef struct {
    kova_select_kind_t kind;
    union {
        struct { kova_mpmc_chan_t* channel; int64_t* out; } recv;
        struct { kova_mpmc_chan_t* channel; int64_t value; } send;
        kova_completion_t* completion;
        kova_cancel_state_t* cancel;
        int64_t deadline_ns;
    } as;
} kova_select_arm_t;

#define KOVA_SELECT_NO_ARM SIZE_MAX
/* Explicit cancel/deadline arms report their index. The optional cancellation
 * and deadline arguments apply to the whole selection and report NO_ARM.
 * Ready resource arms are probed in randomized order. */
kova_wait_status_t kova_select_wait(const kova_select_arm_t* arms, size_t count,
                                   kova_cancel_state_t* cancel, int64_t deadline_ns,
                                   size_t* winner);

typedef struct { bool locked; } kova_comutex_t;
void kova_comutex_init(kova_comutex_t* mutex);
bool kova_comutex_try_lock(kova_comutex_t* mutex);
kova_wait_status_t kova_comutex_lock(kova_comutex_t* mutex, kova_cancel_state_t* cancel,
                                   int64_t deadline_ns);
void kova_comutex_unlock(kova_comutex_t* mutex);

typedef struct {
    int64_t permits;
    kova_wait_queue_t waiters;
} kova_semaphore_t;

void kova_semaphore_init(kova_semaphore_t* s, int64_t permits);
bool kova_semaphore_try_acquire(kova_semaphore_t* s);
kova_wait_status_t kova_semaphore_acquire_wait(kova_semaphore_t* s, kova_cancel_state_t* cancel,
                                              int64_t deadline_ns);
void kova_semaphore_release(kova_semaphore_t* s);

typedef struct {
    int32_t readers;
    bool has_upgrader;
    bool writing;
    bool poisoned;
} kova_upgradable_rwlock_t;

void kova_upgradable_rwlock_init(kova_upgradable_rwlock_t* rw);
bool kova_upgradable_rwlock_try_read(kova_upgradable_rwlock_t* rw);
void kova_upgradable_rwlock_read_unlock(kova_upgradable_rwlock_t* rw);
bool kova_upgradable_rwlock_try_upgradable(kova_upgradable_rwlock_t* rw);
bool kova_upgradable_rwlock_upgrade_to_write(kova_upgradable_rwlock_t* rw);
kova_wait_status_t kova_upgradable_rwlock_read_wait(kova_upgradable_rwlock_t* rw,
                                                  kova_cancel_state_t* cancel, int64_t deadline_ns);
kova_wait_status_t kova_upgradable_rwlock_write_wait(kova_upgradable_rwlock_t* rw,
                                                   kova_cancel_state_t* cancel, int64_t deadline_ns);
kova_wait_status_t kova_upgradable_rwlock_upgradable_wait(kova_upgradable_rwlock_t* rw,
                                                        kova_cancel_state_t* cancel, int64_t deadline_ns);
/* On cancellation or timeout the caller still holds the upgradable lock. */
kova_wait_status_t kova_upgradable_rwlock_upgrade_wait(kova_upgradable_rwlock_t* rw,
                                                     kova_cancel_state_t* cancel, int64_t deadline_ns);
void kova_upgradable_rwlock_upgradable_unlock(kova_upgradable_rwlock_t* rw);
void kova_upgradable_rwlock_write_unlock(kova_upgradable_rwlock_t* rw);

typedef bool (*kova_once_init_fn)(void* arg);
typedef struct { uint8_t state; } kova_once_t;
void kova_once_init(kova_once_t* once);
/* A failed initializer returns INIT_FAILED to its caller and lets a waiter
 * or a later caller retry. Cancellation can stop callers waiting to run. */
kova_wait_status_t kova_once_call(kova_once_t* once, kova_once_init_fn init, void* arg,
                                kova_cancel_state_t* cancel, int64_t deadline_ns);

// SingleFlight[i64, i64]: coalesces concurrent duplicate lookups by key; leader cancel does not kill waiters
typedef int64_t (*kova_sf_loader_fn)(int64_t key, void* ctx);
typedef struct {
    int64_t key;
    int64_t value;
    bool ready;
    uint32_t calls;
} kova_singleflight_entry_t;

typedef struct {
    kova_singleflight_entry_t entries[32];
    size_t count;
} kova_singleflight_t;

void kova_singleflight_init(kova_singleflight_t* sf);
/* Legacy cached lookup. Up to 32 completed keys are retained. */
int64_t kova_singleflight_do(kova_singleflight_t* sf, int64_t key, kova_sf_loader_fn loader, void* ctx, bool* shared);
/* Coalesce only concurrent executions. The leader's loader runs to completion
 * and each caller can independently cancel or time out while waiting to join. */
kova_wait_status_t kova_singleflight_do_wait(kova_singleflight_t* sf, int64_t key,
                                           kova_sf_loader_fn loader, void* ctx, int64_t* out,
                                           bool* shared, kova_cancel_state_t* cancel, int64_t deadline_ns);

typedef struct kova_once_map kova_once_map_t;
kova_once_map_t* kova_once_map_create(void);
/* Requires all lookups to have returned. */
void kova_once_map_destroy(kova_once_map_t* map);
kova_wait_status_t kova_once_map_get_wait(kova_once_map_t* map, int64_t key, kova_sf_loader_fn loader,
                                        void* ctx, int64_t* out, kova_cancel_state_t* cancel,
                                        int64_t deadline_ns);

#ifdef __cplusplus
}
#endif
