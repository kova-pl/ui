#pragma once

#if !defined(KOVA_WASM_MINIMAL)

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KOVA_PERF_EVENT_TOTALS(X) \
    X(evacuate_calls) \
    X(evacuate_bytes) \
    X(chunk_acquires) \
    X(chunk_slow_path_growth) \
    X(chunk_slow_path_oversized) \
    X(island_creates) \
    X(island_freezes) \
    X(island_adopts) \
    X(local_gc_collections) \
    X(local_gc_reclaimed_objects) \
    X(cold_err_allocs_total) \
    X(stackless_suspends) \
    X(stackless_fallbacks)

#define KOVA_PERF_PEAKS(X) X(stackless_frame_bytes_peak)
#define KOVA_PERF_TOTALS(X) KOVA_PERF_EVENT_TOTALS(X) X(heap_alloc_total)
#define KOVA_PERF_FINAL_VALUES(X) \
    X(cold_err_live_final) \
    X(heap_live_bytes_final) \
    X(heap_live_handles_final)

typedef struct {
#define KOVA_PERF_FIELD(name) uint64_t name;
    /* Since reset (or process startup with KOVA_BENCH_COUNTERS_OUT set). */
    KOVA_PERF_TOTALS(KOVA_PERF_FIELD)
    /* Maximum requested size of a successfully allocated async frame. */
    KOVA_PERF_PEAKS(KOVA_PERF_FIELD)
#undef KOVA_PERF_FIELD
#define KOVA_PERF_FIELD(name) int64_t name;
    /* Absolute live values at snapshot time. */
    KOVA_PERF_FINAL_VALUES(KOVA_PERF_FIELD)
#undef KOVA_PERF_FIELD
} kova_perf_counters_t;

/* Start a fresh collection window at a quiescent boundary. Take the final
 * snapshot after all workers under measurement have finished. */
void kova_perf_counters_reset(void);
void kova_perf_counters_snapshot(kova_perf_counters_t* out);
/* snprintf semantics: returns required length, excluding the terminator. */
int kova_perf_counters_format_json(const kova_perf_counters_t* snap, char* out, size_t cap);
/* Write a snapshot if KOVA_BENCH_COUNTERS_OUT is set. Returns -1 on I/O error. */
int kova_perf_counters_dump_env(void);
/* Full native runtime startup enables counters for instrumented fixtures. */
void kova_perf_counters_start_from_env(void);

/* Runtime instrumentation. */
typedef enum {
#define KOVA_PERF_EVENT(name) KOVA_PERF_##name,
    KOVA_PERF_EVENT_TOTALS(KOVA_PERF_EVENT)
#undef KOVA_PERF_EVENT
    KOVA_PERF_EVENT_COUNT
} kova_perf_event_t;

void kova_perf_count(kova_perf_event_t event, uint64_t amount);
void kova_perf_record_frame_size(size_t bytes);

#ifdef __cplusplus
}
#endif

#endif
