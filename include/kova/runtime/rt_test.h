#pragma once

#include "kova/runtime/rt_alloc.h"
#include "kova/runtime/rt_core.h"
#include "kova/runtime/rt_coro.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_EPHEMERAL_PROBE_FIELDS 16u
#define KOVA_EPHEMERAL_PROBE_HITS 1024u
typedef struct {
    uint64_t mono_ns;
    uint32_t count;
    uint32_t reserved;
    int64_t values[KOVA_EPHEMERAL_PROBE_FIELDS];
} kova_ephemeral_probe_hit_t;
void kova_rt_ephemeral_probe_hit(const int64_t* values, uint32_t count, uint32_t limit);

// Deterministic local ManualClock with timer wakeups
typedef struct {
    int64_t fire_at_ns;
    void (*cb)(void* ctx);
    void* ctx;
    bool fired;
    uint64_t id;
} kova_timer_entry_t;

typedef struct {
    int64_t now_ns;
    kova_timer_entry_t timers[64];
    size_t timer_count;
    uint64_t next_timer_id;
    bool advancing;
} kova_manual_clock_t;

void kova_manual_clock_init(kova_manual_clock_t* clk, int64_t start_ns);
int64_t kova_manual_clock_now(const kova_manual_clock_t* clk);
bool kova_manual_clock_schedule(kova_manual_clock_t* clk, int64_t delay_ns, void (*cb)(void*), void* ctx);
/* Zero indicates failure. Cancel by ID before the timer is removed for firing. */
uint64_t kova_manual_clock_schedule_timer(kova_manual_clock_t* clk, int64_t delay_ns,
                                          void (*cb)(void*), void* ctx);
bool kova_manual_clock_cancel(kova_manual_clock_t* clk, uint64_t timer_id);
/* The clock is single-driver. Callbacks can schedule or cancel timers. Equal
 * deadlines run in registration order, with the clock at the firing deadline. */
size_t kova_manual_clock_advance(kova_manual_clock_t* clk, int64_t delta_ns);

// TestDomain: deterministic PRNG + post-test resource leak audit
typedef struct {
    uint64_t seed;
    uint64_t rng_state;
    int64_t live_objects;
    int64_t open_handles;
    int64_t active_tasks;
    kova_manual_clock_t clock;
    kova_domain_t domain;
    size_t live_allocations;
    size_t allocated_bytes;
    kova_ws_sched_t* scheduler;
    /* Frame domain bound by kova_std_test_domain_create, restored on destroy. */
    kova_domain_t* prev_domain;
} kova_test_domain_t;

void kova_test_domain_init(kova_test_domain_t* td, uint64_t seed);
uint64_t kova_test_domain_rng_next(kova_test_domain_t* td);
/* The test domain must outlive the allocator and its allocations. */
kova_allocator_t kova_test_domain_allocator(kova_test_domain_t* td);
/* Borrow the scheduler while auditing, or detach it by passing NULL. Audit
 * after quiescence and before resetting the domain budget. */
void kova_test_domain_watch_scheduler(kova_test_domain_t* td, kova_ws_sched_t* scheduler);
bool kova_test_domain_audit(const kova_test_domain_t* td, char* err_buf, size_t err_cap);

#if !defined(KOVA_WASM_MINIMAL)
#define KOVA_ALLOC_TRACK_CAP 4096
#define KOVA_ALLOC_TRACK_MAX_PCS 4

typedef enum {
    KOVA_ALLOC_TRACK_CHUNK = 1u << 0,
    KOVA_ALLOC_TRACK_ISLAND = 1u << 1,
    KOVA_ALLOC_TRACK_IOBUF = 1u << 2,
    KOVA_ALLOC_TRACK_COLD_ERR = 1u << 3,
    KOVA_ALLOC_TRACK_HEAP = 1u << 4,
    KOVA_ALLOC_TRACK_PIN = 1u << 5,
    KOVA_ALLOC_TRACK_ALL = (1u << 6) - 1,
} kova_alloc_track_cat_t;

typedef struct {
    uint64_t resource_id;
    uint32_t generation;
    uint32_t category;
    size_t bytes;
    uint64_t owner_task;
    uint64_t create_owner_task;
    uintptr_t create_site_pcs[KOVA_ALLOC_TRACK_MAX_PCS];
} kova_alloc_track_entry_t;

typedef struct {
    uint32_t enabled_mask;
    size_t live_count;
    size_t transferred_count;
    uint64_t unattributed_count;
} kova_alloc_track_summary_t;

/* A process-wide capture window. Enable selects one category or "all".
 * Disable stops new captures. Existing entries still follow release/transfer.
 * Reset discards all entries and dropped records, retaining the category mask. */
bool kova_alloc_track_enable(const char* category);
void kova_alloc_track_start_from_env(void);
void kova_alloc_track_disable(void);
void kova_alloc_track_reset(void);
void kova_alloc_track_record(uint64_t resource_id, uint32_t generation, uint32_t category,
                             size_t bytes, uint64_t owner_task);
void kova_alloc_track_release(uint64_t resource_id, uint32_t generation);
void kova_alloc_track_transfer(uint64_t resource_id, uint32_t generation, uint64_t new_owner_task);
/* Runtime resources use their live address and category as the lookup key.
 * Record attributes them to the current execution domain. Transfer updates
 * the task owner without losing the creation domain or site. Release and
 * transfer can run from another domain, including after capture is disabled. */
void kova_alloc_track_domain_record(const void* resource, uint32_t category, size_t bytes);
void kova_alloc_track_domain_release(const void* resource, uint32_t category);
void kova_alloc_track_domain_transfer(const void* resource, uint32_t category);
/* Returns the number copied. The summary counts all entries, even when cap is
 * smaller. A resource whose current owner differs from its creator has been
 * transferred and is still live under its current owner. */
size_t kova_alloc_track_snapshot(kova_alloc_track_summary_t* out,
                                kova_alloc_track_entry_t* entries, size_t cap);
/* Audit after quiescence. Returns the required length excluding the NUL, even
 * when the buffer is absent or too small. Sites belong to td's allocator or
 * executions bound to its domain. Task ownership changes preserve attribution. */
size_t kova_test_domain_audit_json(const kova_test_domain_t* td, char* out, size_t cap);

/* Scalar C ABI used by std.testing. Zero indicates a failed constructor.
 * The domain clock handle is borrowed until its TestDomain is destroyed. */
int64_t kova_std_test_domain_create(uint64_t seed);
void kova_std_test_domain_destroy(int64_t domain);
uint64_t kova_std_test_domain_rng_next(int64_t domain);
int32_t kova_std_test_domain_audit(int64_t domain);
const char* kova_std_test_domain_audit_json(int64_t domain);
int32_t kova_std_test_domain_track_alloc(const char* category);
void kova_std_test_domain_stop_tracking(void);
int64_t kova_std_test_domain_clock(int64_t domain);
int64_t kova_std_test_domain_clock_create(int64_t start_ns);
void kova_std_test_domain_clock_destroy(int64_t clock);
int64_t kova_std_test_domain_clock_now(int64_t clock);
int64_t kova_std_test_domain_clock_advance(int64_t clock, int64_t delta_ns);
uint64_t kova_std_test_domain_clock_schedule(int64_t clock, int64_t delay_ns);
uint64_t kova_std_test_domain_clock_schedule_callback(int64_t clock, int64_t delay_ns,
                                                      void (*on_fire)(void*));
int32_t kova_std_test_domain_clock_cancel(int64_t clock, uint64_t timer);
#endif

// Benchmark percentiles & optimization barrier
typedef struct {
    uint64_t iterations;
    int64_t p50_ns;
    int64_t p99_ns;
    int64_t p999_ns;
} kova_bench_stats_t;

int64_t kova_black_box_i64(int64_t v);
kova_bench_stats_t kova_bench_compute_percentiles(int64_t* samples_ns, size_t count);

// Coverage/seed-guided fuzzing harness with per-iteration reset
typedef bool (*kova_fuzz_target_fn)(const uint8_t* data, size_t len, kova_test_domain_t* td);
bool kova_fuzz_run(uint64_t seed, size_t iterations, kova_fuzz_target_fn fn, uint64_t* failing_iter);

#ifdef __cplusplus
}
#endif
