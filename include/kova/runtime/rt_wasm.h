#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__wasm__) && defined(KOVA_RT_WASM_INTERNAL)
#include "kova/runtime/rt_mem.h"
#endif

#if defined(KOVA_WASM_LAYERED)
#define KOVA_WASM_ABI __attribute__((visibility("default")))
#else
#define KOVA_WASM_ABI
#endif

/* Keep the host bridge and trap diagnostics visible in standalone modules. */
#if defined(__wasm__)
#define KOVA_WASM_HOST_EXPORT(name) __attribute__((export_name(#name)))
#else
#define KOVA_WASM_HOST_EXPORT(name)
#endif

/* For internal checks only. User-provided trap messages bypass this helper. */
#if defined(KOVA_WASM_MINIMAL)
#define KOVA_RT_TRAP_TEXT(message) ""
#else
#define KOVA_RT_TRAP_TEXT(message) (message)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Drive the bridge from one host event-loop thread. Register a frame at
 * the suspension boundary, after installing its cleanup and backtrace nodes.
 * Those nodes must live in suspended storage until the frame resumes.
 * A successful registration returns a one-shot ID. Returns 0 for a null
 * callback or when all 256 waker slots are in use. */
uint32_t kova_wasm_register_waker(void* async_frame, void (*resume_fn)(void*));
/* Enqueue a live ID once. Duplicate, invalid, and consumed IDs are ignored. */
void kova_wasm_wake(uint32_t waker_id);
/* Resume the frames ready at entry, in wake order. Wakes from a callback
 * are queued for the next step. A recursive step returns 0. A runtime trap
 * aborts the current step, leaving unconsumed wakers queued for the next. */
uint32_t kova_wasm_step(void);

/* Returns NULL on exhaustion. Release storage through the same module. */
void* kova_wasm_alloc_bytes(size_t len);
void kova_wasm_free_bytes(void* ptr);

#if defined(__wasm__)
uint32_t kova_wasm_ready_count(void);

/* A trapped module exposes the last runtime trap's kind and NUL-terminated
 * message. Returns -1 and NULL before the first trap. */
int32_t kova_wasm_last_trap_kind(void);
const char* kova_wasm_last_trap_message(void);
#endif

#if defined(__wasm__) && defined(KOVA_RT_WASM_INTERNAL)
/* Internal freestanding runtime dependencies. LLVM also emits calls to the
 * memory routines for aggregate copies and initialization. */
/* The native rt_core.h currently requires 64-bit evidence frames. Mirror
 * its cleanup and trap ABI here until that header supports wasm32. */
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

typedef struct kova_evidence_frame {
    struct kova_evidence_frame* prev;
    void* payload;
} kova_evidence_frame_t;

void kova_trap_with_kind(kova_trap_kind_t kind, const char* msg);
void kova_evidence_mem_push(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup, void* mgr);
void kova_evidence_mem_pop(kova_evidence_frame_t* frame, kova_cleanup_node_t* cleanup);
void* kova_chunk_mgr_alloc_aligned(kova_chunk_mgr_t* mgr, size_t size, size_t alignment);

void* memcpy(void* dst, const void* src, size_t len);
void* memmove(void* dst, const void* src, size_t len);
void* memset(void* dst, int value, size_t len);
int memcmp(const void* lhs, const void* rhs, size_t len);
void* memchr(const void* src, int value, size_t len);
size_t strlen(const char* str);
int strcmp(const char* lhs, const char* rhs);

void* malloc(size_t size);
void* calloc(size_t count, size_t size);
void* realloc(void* ptr, size_t size);
void free(void* ptr);

void* kova_wasm_aligned_alloc(size_t alignment, size_t size);
void* kova_wasm_acquire_pages(size_t pages);
void kova_wasm_release_pages(void* base, size_t pages);
void kova_wasm_cancel_waker(uint32_t id, void (*resume)(void*));

_Noreturn void kova_trap(const char* msg);
_Noreturn void kova_rt_fatal_trap(const char* msg);
void* kova_mem_scoped_alloc(void* arena, size_t size, size_t alignment);

#if !defined(__wasm_atomics__)
#define KOVA_WASM_TLS
typedef struct { unsigned char unused; } kova_wasm_lock_t;
static inline void kova_wasm_lock(kova_wasm_lock_t* lock) { (void)lock; }
static inline void kova_wasm_unlock(kova_wasm_lock_t* lock) { (void)lock; }
#else
#include <stdatomic.h>
#define KOVA_WASM_TLS _Thread_local
typedef _Atomic unsigned int kova_wasm_lock_t;
static inline void kova_wasm_lock(kova_wasm_lock_t* lock) {
    while (atomic_exchange_explicit(lock, 1, memory_order_acquire)) {}
}
static inline void kova_wasm_unlock(kova_wasm_lock_t* lock) {
    atomic_store_explicit(lock, 0, memory_order_release);
}
#endif
#endif

#ifdef __cplusplus
}
#endif

/* Core-runtime atomic operations compile to plain accesses in the default
 * WASM target. The threaded targets retain the original C11 memory orders. */
#if defined(KOVA_RT_WASM_INTERNAL)
#if defined(__wasm__) && !defined(__wasm_atomics__)
#define KOVA_RT_ATOMIC(type) type
#define kova_rt_atomic_init(ptr, value) (*(ptr) = (value))
#define kova_rt_atomic_load(ptr, order) (*(ptr))
#define kova_rt_atomic_store(ptr, value, order) (*(ptr) = (value))
#define kova_rt_atomic_update(ptr, op) __extension__ ({ \
    __auto_type kova_atomic_ptr = (ptr); \
    __auto_type kova_atomic_old = *kova_atomic_ptr; \
    *kova_atomic_ptr = op; \
    kova_atomic_old; \
})
#define kova_rt_atomic_exchange(ptr, value, order) kova_rt_atomic_update(ptr, (value))
#define kova_rt_atomic_add(ptr, value, order) kova_rt_atomic_update(ptr, kova_atomic_old + (value))
#define kova_rt_atomic_sub(ptr, value, order) kova_rt_atomic_update(ptr, kova_atomic_old - (value))
#define kova_rt_atomic_and(ptr, value, order) kova_rt_atomic_update(ptr, kova_atomic_old & (value))
#define kova_rt_atomic_cas(ptr, expected, value, success, failure) __extension__ ({ \
    __auto_type kova_atomic_ptr = (ptr); \
    __auto_type kova_atomic_expected = (expected); \
    bool kova_atomic_match = *kova_atomic_ptr == *kova_atomic_expected; \
    if (kova_atomic_match) *kova_atomic_ptr = (value); \
    else *kova_atomic_expected = *kova_atomic_ptr; \
    kova_atomic_match; \
})
#define kova_rt_atomic_cas_weak kova_rt_atomic_cas
#else
#include <stdatomic.h>
#define KOVA_RT_ATOMIC(type) _Atomic(type)
#define kova_rt_atomic_init atomic_init
#define kova_rt_atomic_load atomic_load_explicit
#define kova_rt_atomic_store atomic_store_explicit
#define kova_rt_atomic_exchange atomic_exchange_explicit
#define kova_rt_atomic_add atomic_fetch_add_explicit
#define kova_rt_atomic_sub atomic_fetch_sub_explicit
#define kova_rt_atomic_and atomic_fetch_and_explicit
#define kova_rt_atomic_cas atomic_compare_exchange_strong_explicit
#define kova_rt_atomic_cas_weak atomic_compare_exchange_weak_explicit
#endif
#endif
