#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_SIM_MAX_NODES 16
#define KOVA_SIM_MAX_EVENTS 256
#define KOVA_SIM_PAGE_SIZE 4096
#define KOVA_SIM_MAX_PAGES 16
#define KOVA_SIM_MAX_FILES 16

typedef struct {
    uint32_t node_id;
    uint64_t domain_id;
} kova_node_proxy_t;

// Simplified POSIX 4KB atomic page storage with separated file-data fsync & parent-dir fsync
typedef struct {
    char name[32];
    bool exists_durable;
    bool exists_pending;
    uint8_t durable_pages[KOVA_SIM_MAX_PAGES][KOVA_SIM_PAGE_SIZE];
    uint8_t dirty_pages[KOVA_SIM_MAX_PAGES][KOVA_SIM_PAGE_SIZE];
    bool page_dirty[KOVA_SIM_MAX_PAGES];
} kova_sim_file_t;

typedef struct {
    kova_sim_file_t files[KOVA_SIM_MAX_FILES];
    size_t file_count;
    uint64_t trace_hash;
} kova_sim_storage_t;

void kova_sim_storage_init(kova_sim_storage_t* st);
int kova_sim_storage_create(kova_sim_storage_t* st, const char* name);
bool kova_sim_storage_write_page(kova_sim_storage_t* st, int fd, size_t page_idx, const uint8_t* data_4k);
bool kova_sim_storage_read_page(const kova_sim_storage_t* st, int fd, size_t page_idx, uint8_t* out_4k);
void kova_sim_storage_fsync_file(kova_sim_storage_t* st, int fd);
void kova_sim_storage_fsync_dir(kova_sim_storage_t* st);
void kova_sim_storage_crash_and_reboot(kova_sim_storage_t* st);
bool kova_sim_storage_file_exists(const kova_sim_storage_t* st, const char* name);

// Deterministic SimRuntime & SimNetwork
typedef void (*kova_sim_deliver_fn)(uint32_t dst_node, uint32_t src_node, int64_t payload, void* ctx);

typedef struct {
    int64_t deliver_at_ns;
    uint32_t src_node;
    uint32_t dst_node;
    int64_t payload;
    kova_sim_deliver_fn cb;
    void* ctx;
    bool active;
    uint64_t src_incarnation;
    uint64_t dst_incarnation;
    bool endpoints_online;
} kova_sim_event_t;

typedef struct {
    uint32_t node_id;
    uint64_t domain_id;
    int64_t clock_drift_ns;
    bool crashed;
    kova_sim_storage_t* storage;
    uint64_t incarnation;
} kova_sim_node_t;

typedef struct {
    uint64_t seed;
    uint64_t rng_state;
    int64_t now_ns;
    int64_t max_drift_ns;
    kova_sim_node_t nodes[KOVA_SIM_MAX_NODES];
    size_t node_count;
    bool partitioned[KOVA_SIM_MAX_NODES][KOVA_SIM_MAX_NODES];  // asymmetric [src][dst]
    kova_sim_event_t events[KOVA_SIM_MAX_EVENTS];
    size_t event_count;
    uint64_t delivered_count;
    uint64_t dropped_count;
    uint32_t drop_ppm[KOVA_SIM_MAX_NODES][KOVA_SIM_MAX_NODES];
    uint64_t trace_hash;
    bool running;
} kova_sim_universe_t;

void kova_sim_universe_init(kova_sim_universe_t* u, uint64_t seed, int64_t max_drift_ns);
uint64_t kova_sim_rng_next(kova_sim_universe_t* u);
kova_node_proxy_t kova_sim_spawn_node(kova_sim_universe_t* u, kova_sim_storage_t* storage);
int64_t kova_sim_node_clock_ns(const kova_sim_universe_t* u, uint32_t node_id);
void kova_sim_net_partition(kova_sim_universe_t* u, uint32_t src, uint32_t dst, bool blocked);
/* Directional drop probability in parts per million, evaluated at delivery
 * along with the current partition. Equal delivery deadlines are FIFO. */
bool kova_sim_net_set_drop_rate(kova_sim_universe_t* u, uint32_t src, uint32_t dst, uint32_t drop_ppm);
bool kova_sim_net_send(kova_sim_universe_t* u, uint32_t src, uint32_t dst,
                       int64_t base_latency_ns, int64_t jitter_ns,
                       int64_t payload, kova_sim_deliver_fn cb, void* ctx);
void kova_sim_crash_node(kova_sim_universe_t* u, uint32_t node_id);
bool kova_sim_reboot_node(kova_sim_universe_t* u, uint32_t node_id);
size_t kova_sim_run_until_idle(kova_sim_universe_t* u);
/* Hash the ordered network/node trace and each attached storage history. Node
 * storage is borrowed for the lifetime of the universe. */
uint64_t kova_sim_trace_hash(const kova_sim_universe_t* u);

typedef struct kova_local_sched kova_local_sched_t;
typedef void (*kova_sim_chaos_event_fn)(void* arg, uint64_t event, uint64_t subject, uint64_t detail);

typedef struct {
    uint64_t rng_state;
    uint64_t transcript_hash;
    uint64_t dispatches;
    uint32_t yield_jitter_ppm;
    uint32_t cancel_ppm;
    uint32_t quota_trap_ppm;
    uint32_t budget_trap_ppm;
    uint32_t lock_contention_ppm;
    uint64_t leaked_tasks;  /* Admitted tasks that have yet to complete. */
    uint64_t dirty_locks;
    uint64_t cleanup_mismatches;
    uint64_t dma_or_stack_violations;
    uint64_t traps_isolated;
    uint64_t cancels_delivered;
    /* Optional synchronous transcript sink for events after initialization.
     * The sink may capture data and must return without calling the scheduler. */
    kova_sim_chaos_event_fn on_event;
    void* on_event_arg;
} kova_sim_chaos_t;

/* Probabilities are in parts per million. Initialization disables injection
 * until the caller sets the knobs. A replay uses the same seed, knobs, and
 * inputs, with no foreign producers or wall-clock-driven events. */
void kova_sim_chaos_init(kova_sim_chaos_t* chaos, uint64_t seed);
uint64_t kova_sim_chaos_replay_hash(const kova_sim_chaos_t* chaos);
/* The controller is borrowed by one idle owner-thread scheduler. Passing
 * NULL detaches it. While attached, submit work and deliver wakes on the
 * owner thread. The controller must outlive the attachment. */
bool kova_sim_chaos_attach(kova_local_sched_t* sched, kova_sim_chaos_t* chaos);

typedef enum {
    KOVA_SIM_CHAOS_YIELD_POINT = 1u << 0,
    KOVA_SIM_CHAOS_CANCEL_POINT = 1u << 1,
    KOVA_SIM_CHAOS_QUOTA_POINT = 1u << 2,
    KOVA_SIM_CHAOS_LOCK_POINT = 1u << 3,
} kova_sim_chaos_point_t;

/* Specify where the running task can yield, receive sticky cancellation,
 * or trap. Put QUOTA_POINT inside a trap isolation boundary, outside shared
 * locks. LOCK_POINT lets a contender run while the current task holds a lock. */
void kova_sim_chaos_checkpoint(unsigned points);

typedef enum {
    KOVA_SIM_CHAOS_TRACE,
    KOVA_SIM_CHAOS_DIRTY_LOCK,
    KOVA_SIM_CHAOS_CLEANUP_MISMATCH,
    KOVA_SIM_CHAOS_DMA_OR_STACK_VIOLATION,
    KOVA_SIM_CHAOS_TRAP_ISOLATED,
    KOVA_SIM_CHAOS_CANCEL_DELIVERED,
} kova_sim_chaos_observation_t;

/* Record a workload observation using stable IDs and values. Report a
 * cancellation when the task observes it and a trap after isolate returns. */
void kova_sim_chaos_observe(kova_sim_chaos_t* chaos, kova_sim_chaos_observation_t event,
                           uint64_t subject, uint64_t detail);

#if !defined(KOVA_WASM_MINIMAL)
#define KOVA_SIM_DECISION_LOG_CAP 256
#define KOVA_SIM_DECISION_PAYLOAD_CAP 16

typedef enum {
    KOVA_SIM_STEP_TASK = 1,
    KOVA_SIM_YIELD_JITTER,
    KOVA_SIM_INJECT_CANCEL,
    KOVA_SIM_INJECT_QUOTA_TRAP,
    KOVA_SIM_INJECT_LOCK_CONTEND,
    KOVA_SIM_NET_DELIVER,
    KOVA_SIM_NET_DROP,
    KOVA_SIM_NET_PARTITION,
    KOVA_SIM_NODE_CRASH,
    KOVA_SIM_NODE_REBOOT,
    KOVA_SIM_CLOCK_ADVANCE,
    KOVA_SIM_PAYLOAD_BYTES,
} kova_sim_decision_kind_t;

typedef struct {
    uint32_t kind;
    uint32_t payload_len;
    uint64_t subject;
    uint64_t value;
    uint8_t payload[KOVA_SIM_DECISION_PAYLOAD_CAP];
} kova_sim_decision_t;

/* subject is a stable workload ID. value is the positive quantum count for
 * STEP_TASK, a magnitude for timing/quota/lock decisions, or workload data
 * for other kinds. Only PAYLOAD_BYTES carries raw bytes. */
typedef struct {
    uint32_t count;
    uint32_t dropped_count;
    uint64_t transcript_hash;
    kova_sim_decision_t decisions[KOVA_SIM_DECISION_LOG_CAP];
} kova_sim_decision_log_t;

void kova_sim_decision_log_init(kova_sim_decision_log_t* log);
bool kova_sim_decision_log_push(kova_sim_decision_log_t* log, kova_sim_decision_t decision);
/* Recompute the hash over canonical fields. Zero indicates invalid shape. */
uint64_t kova_sim_decision_log_hash(const kova_sim_decision_log_t* log);
/* Returns the required length excluding the NUL. */
size_t kova_sim_decision_log_format_json(const kova_sim_decision_log_t* log, char* out, size_t cap);

typedef struct {
    bool failed;
    uint64_t invariant_id;
    uint64_t fail_site;
} kova_sim_replay_outcome_t;

/* Replay from fresh state. Return true only after legally consuming the
 * entire candidate. Report the observed invariant failure, if any. */
typedef bool (*kova_sim_replay_fn)(const kova_sim_decision_log_t* candidate, void* ctx,
                                   kova_sim_replay_outcome_t* outcome);

typedef struct {
    kova_sim_decision_log_t log;
    size_t original_steps;
    size_t shrunk_steps;
    size_t candidates_tested;  /* Excludes initial and final verification. */
    uint64_t transcript_hash;
    bool replay_verified;
} kova_sim_shrink_result_t;

/* Returns true when the initial transcript is complete and valid, and the
 * final replay legally reproduces the specified invariant and failure site. */
bool kova_sim_shrink_decisions(const kova_sim_decision_log_t* initial, kova_sim_replay_fn replay,
                               void* ctx, uint64_t target_invariant_id, uint64_t target_fail_site,
                               kova_sim_shrink_result_t* out);

/* Scalar C ABI used by std.testing.sim. Creation and shrink calls return zero
 * on failure. Borrowed log handles are read-only and live for their owning
 * result or for the duration of a replay callback. */
int64_t kova_std_sim_create(uint64_t seed, int64_t max_drift_ns);
void kova_std_sim_destroy(int64_t universe);
int64_t kova_std_sim_spawn_node(int64_t universe);
int64_t kova_std_sim_node_clock(int64_t universe, int64_t node);
uint64_t kova_std_sim_rng_next(int64_t universe);
int32_t kova_std_sim_net_send(int64_t universe, int64_t src, int64_t dst, int64_t latency_ns,
                              int64_t jitter_ns, int64_t payload);
int32_t kova_std_sim_net_partition(int64_t universe, int64_t src, int64_t dst, int32_t blocked);
int32_t kova_std_sim_net_set_drop_rate(int64_t universe, int64_t src, int64_t dst, int64_t drop_ppm);
int32_t kova_std_sim_crash_node(int64_t universe, int64_t node);
int32_t kova_std_sim_reboot_node(int64_t universe, int64_t node);
int64_t kova_std_sim_run_until_idle(int64_t universe);
uint64_t kova_std_sim_trace_hash(int64_t universe);

int64_t kova_std_decision_log_create(void);
void kova_std_decision_log_destroy(int64_t log);
int32_t kova_std_decision_log_push(int64_t log, uint32_t kind, uint64_t subject, uint64_t value);
int32_t kova_std_decision_log_push_payload(int64_t log, uint64_t subject, int64_t bytes);
int64_t kova_std_decision_log_count(int64_t log);
uint32_t kova_std_decision_log_kind(int64_t log, int64_t index);
uint64_t kova_std_decision_log_subject(int64_t log, int64_t index);
uint64_t kova_std_decision_log_value(int64_t log, int64_t index);
int64_t kova_std_decision_log_payload_len(int64_t log, int64_t index);
int64_t kova_std_decision_log_payload_byte(int64_t log, int64_t index, int64_t offset);
uint64_t kova_std_decision_log_hash(int64_t log);
const char* kova_std_decision_log_format_json(int64_t log);

/* Return 1 if the full candidate ran legally. Record any observed failure
 * through kova_std_sim_report_failure before returning. */
typedef int32_t (*kova_std_sim_replay_fn)(int64_t candidate, int64_t context, int64_t outcome);
void kova_std_sim_report_failure(int64_t outcome, uint64_t invariant_id, uint64_t fail_site);
int64_t kova_std_sim_shrink(int64_t log, kova_std_sim_replay_fn replay, int64_t context,
                            uint64_t invariant_id, uint64_t fail_site);
void kova_std_sim_shrink_destroy(int64_t result);
int64_t kova_std_sim_shrink_log(int64_t result);
int64_t kova_std_sim_shrink_original_steps(int64_t result);
int64_t kova_std_sim_shrink_candidates_tested(int64_t result);
#endif

#ifdef __cplusplus
}
#endif
