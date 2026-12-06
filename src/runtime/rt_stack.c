#define _GNU_SOURCE
#include "kova/runtime/rt_internal.h"

#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <sys/uio.h>
#endif
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer) && !defined(_WIN32)
#define KOVA_ASAN_FIBERS 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(_WIN32)
#define KOVA_ASAN_FIBERS 1
#endif
#if defined(KOVA_ASAN_FIBERS)
#include <sanitizer/common_interface_defs.h>
#endif

_Static_assert(sizeof(void*) == 8, "the coroutine stack ABI requires a 64-bit target");

typedef struct kova_stack_slab kova_stack_slab_t;

struct kova_stack {
    kova_stack_t* next;
    void* base;
    size_t bytes;
    size_t guard;
    kova_stack_slab_t* slab;
    bool used;
};

static _Atomic size_t slab_size_override;
static KOVA_THREAD_LOCAL uintptr_t current_stack_limit;

uintptr_t kova_coro_current_stack_limit(void) { return current_stack_limit; }

void kova_coro_stack_check(size_t frame_bytes) {
    const uintptr_t limit = current_stack_limit;
    if (!limit) return;
    uintptr_t sp;
#if defined(_WIN32) && defined(_MSC_VER)
    sp = (uintptr_t)_AddressOfReturnAddress();
#elif defined(__x86_64__)
    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
#elif defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("mov %0, sp" : "=r"(sp));
#else
    sp = (uintptr_t)__builtin_frame_address(0);
#endif
    if (sp < limit || frame_bytes > sp - limit) {
        kova_trap_with_kind(KOVA_TRAP_KIND_QUOTA_EXCEEDED, "coroutine stack overflow");
    }
}

void* kova_systemstack_call(void* (*fn)(void*), void* arg) {
    return kova_carrier_call_on_native_stack(fn, arg);
}

bool kova_coro_set_slab_stack_size(size_t bytes) {
    if (bytes && bytes != KOVA_CORO_SLAB_SMALL_STACK_SIZE &&
        bytes != KOVA_CORO_SLAB_DEFAULT_STACK_SIZE) return false;
#if defined(_WIN32)
    if (bytes) return false; /* CreateFiberEx owns its stack allocation. */
#endif
    atomic_store_explicit(&slab_size_override, bytes, memory_order_relaxed);
    return true;
}

size_t kova_stack_slab_size(void) {
#if defined(_WIN32)
    return 0;
#else
    size_t bytes = atomic_load_explicit(&slab_size_override, memory_order_relaxed);
    if (bytes) return bytes;
    const char* enabled = getenv("KOVA_STACK_SLAB");
    if (!enabled) enabled = getenv("KOVA_CORO_SLAB_STACKS");
    return enabled && strcmp(enabled, "1") == 0 ? KOVA_CORO_SLAB_DEFAULT_STACK_SIZE : 0;
#endif
}

#if !defined(_WIN32)
enum { SLAB_SHARDS = 8 };

typedef struct {
    kova_os_mutex_t gate;
    kova_stack_slab_t* all;
    kova_stack_slab_t* available;
    size_t count;
    size_t live;
    size_t idle;
    uint64_t reused;
    uint64_t reclaimed;
} kova_slab_shard_t;

struct kova_coro_slab_pool {
    size_t stack_size;
    size_t slot_count;
    atomic_uint next_shard;
    kova_slab_shard_t shards[SLAB_SHARDS];
};

struct kova_stack_slab {
    kova_slab_shard_t* shard;
    kova_stack_slab_t* next;
    kova_stack_slab_t* next_available;
    kova_stack_t* free_slots;
    void* base;
    size_t live;
    bool reclaimed;
    kova_stack_t slots[];
};

static kova_coro_slab_pool_t* slab_pool_create(size_t stack_size) {
    kova_coro_slab_pool_t* pool = calloc(1, sizeof(*pool));
    if (!pool) return NULL;
    pool->stack_size = stack_size;
    pool->slot_count = KOVA_CORO_SLAB_SIZE / stack_size;
    atomic_init(&pool->next_shard, 0);
    for (size_t i = 0; i < SLAB_SHARDS; ++i) {
        if (kova_os_mutex_init(&pool->shards[i].gate)) continue;
        while (i) kova_os_mutex_destroy(&pool->shards[--i].gate);
        free(pool);
        return NULL;
    }
    return pool;
}

static bool slab_grow(kova_coro_slab_pool_t* pool, kova_slab_shard_t* shard) {
    kova_stack_slab_t* slab = calloc(1, sizeof(*slab) + pool->slot_count * sizeof(kova_stack_t));
    if (!slab) return false;
    void* base = mmap(NULL, KOVA_CORO_SLAB_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        free(slab);
        return false;
    }
    slab->base = base;
    slab->shard = shard;
    for (size_t i = pool->slot_count; i-- > 0;) {
        kova_stack_t* slot = &slab->slots[i];
        slot->base = (char*)base + i * pool->stack_size;
        slot->bytes = pool->stack_size;
        slot->slab = slab;
        slot->next = slab->free_slots;
        slab->free_slots = slot;
    }
    slab->next = shard->all;
    slab->next_available = shard->available;
    shard->all = shard->available = slab;
    ++shard->count;
    ++shard->idle;
    return true;
}

static kova_stack_t* slab_acquire(kova_coro_slab_pool_t* pool) {
    unsigned index = atomic_fetch_add_explicit(&pool->next_shard, 1, memory_order_relaxed);
    kova_slab_shard_t* shard = &pool->shards[index % SLAB_SHARDS];
    kova_os_mutex_lock(&shard->gate);
    kova_stack_t* slot = NULL;
    if (shard->available || slab_grow(pool, shard)) {
        kova_stack_slab_t* slab = shard->available;
        slot = slab->free_slots;
        slab->free_slots = slot->next;
        if (!slab->free_slots) shard->available = slab->next_available;
        if (slab->live++ == 0) --shard->idle;
        ++shard->live;
        shard->reused += slot->used;
        slot->used = true;
        slab->reclaimed = false;
    }
    kova_os_mutex_unlock(&shard->gate);
    return slot;
}

static void slab_release(kova_stack_t* slot) {
    kova_stack_slab_t* slab = slot->slab;
    kova_slab_shard_t* shard = slab->shard;
    kova_os_mutex_lock(&shard->gate);
    if (!slab->free_slots) {
        slab->next_available = shard->available;
        shard->available = slab;
    }
    slot->next = slab->free_slots;
    slab->free_slots = slot;
    if (--slab->live == 0) ++shard->idle;
    --shard->live;
    kova_os_mutex_unlock(&shard->gate);
}

static void slab_pool_destroy(kova_coro_slab_pool_t* pool) {
    for (size_t i = 0; i < SLAB_SHARDS; ++i) {
        kova_slab_shard_t* shard = &pool->shards[i];
        if (shard->live) abort();
        while (shard->all) {
            kova_stack_slab_t* slab = shard->all;
            shard->all = slab->next;
            if (munmap(slab->base, KOVA_CORO_SLAB_SIZE)) abort();
            free(slab);
        }
        kova_os_mutex_destroy(&shard->gate);
    }
    free(pool);
}

static bool slab_discard(void* base) {
#ifdef MADV_FREE
    if (madvise(base, KOVA_CORO_SLAB_SIZE, MADV_FREE) == 0) return true;
#endif
    return madvise(base, KOVA_CORO_SLAB_SIZE, MADV_DONTNEED) == 0;
}

static size_t slab_pool_reclaim(kova_coro_slab_pool_t* pool) {
    size_t count = 0;
    for (size_t i = 0; i < SLAB_SHARDS; ++i) {
        kova_slab_shard_t* shard = &pool->shards[i];
        kova_os_mutex_lock(&shard->gate);
        for (kova_stack_slab_t* slab = shard->available; slab; slab = slab->next_available) {
            if (!slab->live && !slab->reclaimed && slab_discard(slab->base)) {
                slab->reclaimed = true;
                ++shard->reclaimed;
                ++count;
            }
        }
        kova_os_mutex_unlock(&shard->gate);
    }
    return count;
}

static kova_coro_slab_stats_t slab_pool_stats(kova_coro_slab_pool_t* pool, uint64_t* reused) {
    kova_coro_slab_stats_t stats = {.stack_size = pool->stack_size};
    for (size_t i = 0; i < SLAB_SHARDS; ++i) kova_os_mutex_lock(&pool->shards[i].gate);
    for (size_t i = 0; i < SLAB_SHARDS; ++i) {
        const kova_slab_shard_t* shard = &pool->shards[i];
        stats.slab_count += shard->count;
        stats.active_stacks += shard->live;
        stats.idle_slabs += shard->idle;
        stats.reclaimed_slabs += shard->reclaimed;
        *reused += shard->reused;
    }
    for (size_t i = SLAB_SHARDS; i-- > 0;) kova_os_mutex_unlock(&pool->shards[i].gate);
    stats.vma_count = stats.slab_count;
    return stats;
}
#endif

#if defined(_WIN32)
static void CALLBACK fiber_entry(void* arg) {
    (void)arg;
    for (;;) kova_exec_entry();
}
#else
static void stack_entry(void) {
    kova_exec_entry();
    abort();
}
#endif

#if !defined(_WIN32)
#if defined(__x86_64__)
_Static_assert(offsetof(kova_coro_ctx_t, r15) == 48, "SysV context layout");

__attribute__((noinline, naked))
static void kova_ctx_switch(kova_coro_ctx_t* from __attribute__((unused)),
                            kova_coro_ctx_t* to __attribute__((unused))) {
    __asm__ volatile(
        "movq %rsp, 0(%rdi)\n\t"
        "movq %rbx, 8(%rdi)\n\t"
        "movq %rbp, 16(%rdi)\n\t"
        "movq %r12, 24(%rdi)\n\t"
        "movq %r13, 32(%rdi)\n\t"
        "movq %r14, 40(%rdi)\n\t"
        "movq %r15, 48(%rdi)\n\t"
        "movq 0(%rsi), %rsp\n\t"
        "movq 8(%rsi), %rbx\n\t"
        "movq 16(%rsi), %rbp\n\t"
        "movq 24(%rsi), %r12\n\t"
        "movq 32(%rsi), %r13\n\t"
        "movq 40(%rsi), %r14\n\t"
        "movq 48(%rsi), %r15\n\t"
        "ret\n\t");
}

#elif defined(__aarch64__) || defined(__arm64__)
_Static_assert(offsetof(kova_coro_ctx_t, sp) == 96, "AAPCS64 stack pointer offset");
_Static_assert(offsetof(kova_coro_ctx_t, d15) == 160, "AAPCS64 context layout");

__attribute__((noinline, naked))
static void kova_ctx_switch(kova_coro_ctx_t* from __attribute__((unused)),
                            kova_coro_ctx_t* to __attribute__((unused))) {
    __asm__ volatile(
        "stp x19, x20, [x0, #0]\n\t"
        "stp x21, x22, [x0, #16]\n\t"
        "stp x23, x24, [x0, #32]\n\t"
        "stp x25, x26, [x0, #48]\n\t"
        "stp x27, x28, [x0, #64]\n\t"
        "stp x29, x30, [x0, #80]\n\t"
        "mov x9, sp\n\t"
        "str x9, [x0, #96]\n\t"
        "stp d8, d9, [x0, #104]\n\t"
        "stp d10, d11, [x0, #120]\n\t"
        "stp d12, d13, [x0, #136]\n\t"
        "stp d14, d15, [x0, #152]\n\t"
        "ldp x19, x20, [x1, #0]\n\t"
        "ldp x21, x22, [x1, #16]\n\t"
        "ldp x23, x24, [x1, #32]\n\t"
        "ldp x25, x26, [x1, #48]\n\t"
        "ldp x27, x28, [x1, #64]\n\t"
        "ldp x29, x30, [x1, #80]\n\t"
        "ldr x9, [x1, #96]\n\t"
        "mov sp, x9\n\t"
        "ldp d8, d9, [x1, #104]\n\t"
        "ldp d10, d11, [x1, #120]\n\t"
        "ldp d12, d13, [x1, #136]\n\t"
        "ldp d14, d15, [x1, #152]\n\t"
        "ret\n\t");
}

#else
#error Unsupported coroutine context architecture
#endif
#endif

static kova_stack_t* stack_create(void) {
    kova_stack_t* stack = calloc(1, sizeof(*stack));
    if (!stack) return NULL;
#if defined(_WIN32)
    stack->bytes = KOVA_CORO_STACK_SIZE;
    /* The OS owns the guard and grows the committed portion on demand. */
    stack->base = CreateFiberEx(0, stack->bytes, FIBER_FLAG_FLOAT_SWITCH, fiber_entry, NULL);
    if (!stack->base) {
        free(stack);
        return NULL;
    }
#else
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || (uint64_t)page_size > (SIZE_MAX - KOVA_CORO_STACK_SIZE) / 2) {
        free(stack);
        return NULL;
    }
    stack->guard = (size_t)page_size;
    size_t usable = ((KOVA_CORO_STACK_SIZE + stack->guard - 1) / stack->guard) * stack->guard;
    stack->bytes = usable + stack->guard;
    stack->base = mmap(NULL, stack->bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack->base == MAP_FAILED) {
        free(stack);
        return NULL;
    }
    if (mprotect(stack->base, stack->guard, PROT_NONE)) {
        munmap(stack->base, stack->bytes);
        free(stack);
        return NULL;
    }
#endif
    return stack;
}

static void stack_destroy(kova_stack_t* stack) {
#if defined(_WIN32)
    DeleteFiber(stack->base);
#else
    if (munmap(stack->base, stack->bytes)) abort();
#endif
    free(stack);
}

static void stack_reclaim(kova_stack_t* stack) {
#if !defined(_WIN32)
    void* usable = (char*)stack->base + stack->guard;
    size_t bytes = stack->bytes - stack->guard;
#ifdef MADV_FREE
    if (madvise(usable, bytes, MADV_FREE) == 0) return;
#endif
    (void)madvise(usable, bytes, MADV_DONTNEED);
#else
    (void)stack; /* Fibers own their stack memory. Eviction uses DeleteFiber. */
#endif
}

void* kova_stack_usable_low(const kova_stack_t* stack) {
    return (char*)stack->base + stack->guard;
}

void* kova_stack_usable_top(const kova_stack_t* stack) {
    return (char*)stack->base + stack->bytes;
}

void* kova_stack_sp(const kova_machine_ctx_t* ctx) {
#if defined(_WIN32)
    (void)ctx;
    return NULL;
#elif defined(__aarch64__) || defined(__arm64__)
    return ctx->coro.ctx.sp;
#else
    return ctx->coro.ctx.rsp;
#endif
}

size_t kova_stack_reclaim_below_sp(kova_stack_t* stack, void* current_sp) {
#if KOVA_CORO_FREEZE_SUPPORTED == 0
    (void)stack;
    (void)current_sp;
    return 0;
#else
    if (!stack || !current_sp || stack->guard < 4096) return 0;
    uintptr_t low = (uintptr_t)kova_stack_usable_low(stack);
    uintptr_t top = (uintptr_t)kova_stack_usable_top(stack);
    uintptr_t sp = (uintptr_t)current_sp;
    if (sp <= low) return 0;
    if (sp > top) sp = top;
    /* The switch saves the unadjusted RSP/SP. Preserve the SysV x86-64
     * and Darwin arm64 red zone, using the same margin on other arm64. */
    const uintptr_t redzone = 128;
    if (sp - low <= redzone) return 0;
    uintptr_t reclaim_end = (sp - redzone) & ~(uintptr_t)(stack->guard - 1);
    size_t bytes = (size_t)(reclaim_end - low);
    size_t pages = bytes / stack->guard;
    if (!pages) return 0;
#ifdef MADV_FREE
    if (madvise((void*)low, bytes, MADV_FREE) == 0) return pages;
#endif
    if (madvise((void*)low, bytes, MADV_DONTNEED) == 0) return pages;
    return 0;
#endif
}

size_t kova_stack_pool_reclaim_all(kova_stack_pool_t* pool) {
    if (!pool) return 0;
#if !defined(_WIN32)
    if (pool->slab) return slab_pool_reclaim(pool->slab) * pool->slab->slot_count;
#endif
    kova_os_mutex_lock(&pool->gate);
    size_t reclaimed = 0;
    for (kova_stack_t* stack = pool->head; stack; stack = stack->next) {
        stack_reclaim(stack);
#if !defined(_WIN32)
        if (stack->guard) pool->stats.reclaimed_pages += (stack->bytes - stack->guard) / stack->guard;
#endif
        ++reclaimed;
    }
    kova_os_mutex_unlock(&pool->gate);
    return reclaimed;
}

void kova_stack_pool_note_freeze(kova_stack_pool_t* pool, size_t bytes) {
    if (!pool) return;
    kova_os_mutex_lock(&pool->gate);
    ++pool->stats.freeze_count;
    ++pool->stats.frozen_live;
    pool->stats.frozen_bytes_live += bytes;
    if (pool->stats.frozen_bytes_live > pool->stats.frozen_bytes_peak) {
        pool->stats.frozen_bytes_peak = pool->stats.frozen_bytes_live;
    }
    kova_os_mutex_unlock(&pool->gate);
}

void kova_stack_pool_note_thaw(kova_stack_pool_t* pool, size_t bytes) {
    if (!pool) return;
    kova_os_mutex_lock(&pool->gate);
    ++pool->stats.thaw_count;
    if (pool->stats.frozen_live) --pool->stats.frozen_live;
    pool->stats.frozen_bytes_live =
        pool->stats.frozen_bytes_live > bytes ? pool->stats.frozen_bytes_live - bytes : 0;
    kova_os_mutex_unlock(&pool->gate);
}

void kova_stack_pool_note_pin_promotion(kova_stack_pool_t* pool) {
    if (!pool) return;
    kova_os_mutex_lock(&pool->gate);
    ++pool->stats.pin_promotions;
    kova_os_mutex_unlock(&pool->gate);
}

void kova_stack_pool_note_reclaim(kova_stack_pool_t* pool, size_t pages) {
    if (!pool || !pages) return;
    kova_os_mutex_lock(&pool->gate);
    pool->stats.reclaimed_pages += pages;
    kova_os_mutex_unlock(&pool->gate);
}

bool kova_stack_pool_init(kova_stack_pool_t* pool, size_t capacity, size_t reclaim_watermark) {
    memset(pool, 0, sizeof(*pool));
    atomic_init(&pool->carrier_cached, 0);
    atomic_init(&pool->carrier_reused, 0);
    pool->capacity = capacity;
    pool->reclaim_watermark = reclaim_watermark;
    if (!kova_os_mutex_init(&pool->gate)) return false;
#if !defined(_WIN32)
    size_t bytes = kova_stack_slab_size();
    if (bytes && !(pool->slab = slab_pool_create(bytes))) {
        kova_os_mutex_destroy(&pool->gate);
        return false;
    }
#endif
    return true;
}

void kova_stack_pool_destroy(kova_stack_pool_t* pool) {
#if !defined(_WIN32)
    if (pool->slab) {
        slab_pool_destroy(pool->slab);
        pool->slab = NULL;
    }
#endif
    if (pool->stats.live_stacks != 0) abort();
    while (pool->head) {
        kova_stack_t* stack = pool->head;
        pool->head = stack->next;
        stack_destroy(stack);
    }
    pool->cached = 0;
    pool->stats.cached_stacks = 0;
    kova_os_mutex_destroy(&pool->gate);
}

kova_stack_stats_t kova_stack_pool_stats(kova_stack_pool_t* pool) {
#if !defined(_WIN32)
    if (pool->slab) {
        uint64_t reused = 0;
        kova_coro_slab_stats_t slab = slab_pool_stats(pool->slab, &reused);
        return (kova_stack_stats_t){
            .total_allocated = slab.slab_count,
            .pool_reused = reused,
            .live_stacks = slab.active_stacks,
            .cached_stacks = slab.slab_count * pool->slab->slot_count - slab.active_stacks,
        };
    }
#endif
    kova_os_mutex_lock(&pool->gate);
    kova_stack_stats_t stats = pool->stats;
    size_t cached = atomic_load_explicit(&pool->carrier_cached, memory_order_relaxed);
    if (cached > stats.live_stacks) cached = stats.live_stacks;
    stats.live_stacks -= cached;
    stats.cached_stacks += cached;
    stats.pool_reused += atomic_load_explicit(&pool->carrier_reused, memory_order_relaxed);
    kova_os_mutex_unlock(&pool->gate);
    return stats;
}

kova_coro_slab_stats_t kova_stack_pool_slab_stats(kova_stack_pool_t* pool) {
#if !defined(_WIN32)
    uint64_t reused = 0;
    if (pool && pool->slab) return slab_pool_stats(pool->slab, &reused);
#else
    (void)pool;
#endif
    return (kova_coro_slab_stats_t){0};
}

kova_stack_t* kova_stack_acquire(kova_stack_pool_t* pool) {
    if (!pool) return stack_create();
#if !defined(_WIN32)
    if (pool->slab) return slab_acquire(pool->slab);
#endif
    kova_os_mutex_lock(&pool->gate);
    kova_stack_t* stack = pool->head;
    if (stack) {
        pool->head = stack->next;
        --pool->cached;
        pool->stats.cached_stacks = pool->cached;
        ++pool->stats.pool_reused;
        ++pool->stats.live_stacks;
        kova_os_mutex_unlock(&pool->gate);
        return stack;
    }
    kova_os_mutex_unlock(&pool->gate);

    stack = stack_create();
    if (stack) {
        kova_os_mutex_lock(&pool->gate);
        ++pool->stats.total_allocated;
        ++pool->stats.live_stacks;
        kova_os_mutex_unlock(&pool->gate);
    }
    return stack;
}

bool kova_stack_can_cache_locally(const kova_stack_pool_t* pool) {
#if KOVA_CORO_FREEZE_SUPPORTED
    return !pool || (!pool->slab && pool->reclaim_watermark == KOVA_STACK_RECLAIM_DISABLED);
#else
    (void)pool;
    return false;
#endif
}

void kova_stack_release_uncached(kova_stack_pool_t* pool, kova_stack_t* stack) {
    if (pool) {
        kova_os_mutex_lock(&pool->gate);
        --pool->stats.live_stacks;
        kova_os_mutex_unlock(&pool->gate);
    }
    stack_destroy(stack);
}

void kova_stack_release(kova_stack_pool_t* pool, kova_stack_t* stack) {
#if !defined(_WIN32)
    if (stack->slab) {
        slab_release(stack);
        return;
    }
#endif
    if (pool) {
        kova_os_mutex_lock(&pool->gate);
        --pool->stats.live_stacks;
        if (pool->cached < pool->capacity) {
            if (pool->cached >= pool->reclaim_watermark) stack_reclaim(stack);
            stack->next = pool->head;
            pool->head = stack;
            ++pool->cached;
            pool->stats.cached_stacks = pool->cached;
            kova_os_mutex_unlock(&pool->gate);
            return;
        }
        kova_os_mutex_unlock(&pool->gate);
    }
    stack_destroy(stack);
}

#if !defined(_WIN32)
static void save_fp_env(kova_machine_ctx_t* ctx) {
#if defined(__x86_64__)
    uint16_t control;
    __asm__ volatile("fnstcw %0" : "=m"(control));
    ctx->fp_control = control;
    __asm__ volatile("stmxcsr %0" : "=m"(ctx->fp_status));
#else
    uint64_t status;
    __asm__ volatile("mrs %0, fpcr" : "=r"(ctx->fp_control));
    __asm__ volatile("mrs %0, fpsr" : "=r"(status));
    ctx->fp_status = (uint32_t)status;
#endif
}

static void load_fp_env(const kova_machine_ctx_t* ctx) {
#if defined(__x86_64__)
    uint16_t control = (uint16_t)ctx->fp_control;
    __asm__ volatile("fldcw %0" : : "m"(control));
    __asm__ volatile("ldmxcsr %0" : : "m"(ctx->fp_status));
#else
    uint64_t current_fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(current_fpcr));
    if (current_fpcr != ctx->fp_control) {
        __asm__ volatile("msr fpcr, %0" : : "r"(ctx->fp_control));
    }
    uint64_t current_fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(current_fpsr));
    if ((uint32_t)current_fpsr != ctx->fp_status) {
        __asm__ volatile("msr fpsr, %0" : : "r"((uint64_t)ctx->fp_status));
    }
#endif
}
#endif

void kova_stack_prepare(kova_stack_t* stack, kova_machine_ctx_t* ctx) {
    kova_stack_attach(stack, ctx);
#if defined(_WIN32)
    if (fegetenv(&ctx->fp_env)) abort();
#else
    uintptr_t top = ((uintptr_t)stack->base + stack->bytes) & ~(uintptr_t)15;
#if defined(__x86_64__)
    /* ret pops the entry address, leaving rsp % 16 == 8 at C entry. */
    top -= 2 * sizeof(uintptr_t);
    ((void (**)(void))top)[0] = stack_entry;
    ((uintptr_t*)top)[1] = 0;
    ctx->coro.ctx.rsp = (void*)top;
#else
    ctx->coro.ctx.sp = (void*)top;
#if defined(__arm64e__)
    ctx->coro.ctx.lr = __builtin_ptrauth_strip((void*)stack_entry, 0);
#else
    ctx->coro.ctx.lr = (void*)stack_entry;
#endif
#endif
    save_fp_env(ctx);
#endif
}

void kova_stack_attach(kova_stack_t* stack, kova_machine_ctx_t* ctx) {
    ctx->coro.stack_size = stack->bytes;
#if defined(_WIN32)
    ctx->coro.ctx.fiber = stack->base;
#else
    ctx->coro.stack_base = stack->base;
    ctx->stack_bottom = (char*)stack->base + stack->guard;
    ctx->stack_bytes = stack->bytes - stack->guard;
    ctx->stack_limit = (uintptr_t)ctx->stack_bottom + KOVA_CORO_GUARD_SIZE;
#endif
}

bool kova_stack_enter_thread(kova_machine_ctx_t* ctx, bool* converted) {
    *converted = false;
    ctx->native_stack = !kova_carrier_on_coro_stack();
#if defined(_WIN32)
    if (IsThreadAFiber()) {
        ctx->coro.ctx.fiber = GetCurrentFiber();
    } else {
        ctx->coro.ctx.fiber = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
        if (!ctx->coro.ctx.fiber) return false;
        *converted = true;
    }
#else
    if (!ctx->native_stack) {
        kova_carrier_copy_stack_bounds(ctx);
    } else {
#if defined(__APPLE__)
        pthread_t self = pthread_self();
        ctx->stack_bytes = pthread_get_stacksize_np(self);
        ctx->stack_bottom = (char*)pthread_get_stackaddr_np(self) - ctx->stack_bytes;
#elif defined(__linux__)
        pthread_attr_t attrs;
        if (!pthread_getattr_np(pthread_self(), &attrs)) {
            (void)pthread_attr_getstack(&attrs, &ctx->stack_bottom, &ctx->stack_bytes);
            pthread_attr_destroy(&attrs);
        }
#endif
    }
#endif
    return true;
}

void kova_stack_leave_thread(bool converted) {
#if defined(_WIN32)
    if (converted && !ConvertFiberToThread()) abort();
#else
    (void)converted;
#endif
}

void kova_stack_first_entry(kova_machine_ctx_t* ctx) {
#if defined(_WIN32)
    /* A recycled Fiber starts with the new task's floating-point state. */
    if (fesetenv(&ctx->fp_env)) abort();
#elif defined(KOVA_ASAN_FIBERS)
    __sanitizer_finish_switch_fiber(ctx->sanitizer_fake_stack, NULL, NULL);
#else
    (void)ctx;
#endif
}

void kova_stack_switch(kova_machine_ctx_t* from, kova_machine_ctx_t* to, bool exiting) {
    current_stack_limit = to->stack_limit;
#if defined(_WIN32)
    if (fegetenv(&from->fp_env)) abort();
    SwitchToFiber(to->coro.ctx.fiber);
    /* Preserve the C floating-point environment across every dispatch.
     * A recycled Fiber can resume a terminal switch after its old record
     * has been freed, so only a live context may restore from its record. */
    if (!exiting && fesetenv(&from->fp_env)) abort();
#else
#if defined(KOVA_ASAN_FIBERS)
    __sanitizer_start_switch_fiber(exiting ? NULL : &from->sanitizer_fake_stack,
                                   to->stack_bottom, to->stack_bytes);
#else
    (void)exiting;
#endif
    save_fp_env(from);
    load_fp_env(to);
    kova_ctx_switch(&from->coro.ctx, &to->coro.ctx);
    kova_stack_first_entry(from);
#endif
}

/* A trap resumes the live isolation caller at the instruction after its save.
 * Keep the return address out of the x86 stack slot that later calls reuse. */
#if defined(_WIN32)
_Noreturn void kova_trap_restore_regs(kova_trap_regs_t* regs) {
    RtlRestoreContext(regs, NULL);
    abort();
}
#elif defined(__x86_64__)
_Static_assert(offsetof(kova_trap_regs_t, pc) == 56, "SysV trap PC offset");
_Static_assert(offsetof(kova_trap_regs_t, mxcsr) == 64, "SysV trap MXCSR offset");
_Static_assert(offsetof(kova_trap_regs_t, x87_control) == 68, "SysV trap x87 offset");

__attribute__((noinline, naked))
int kova_trap_save_regs(kova_trap_regs_t* regs __attribute__((unused))) {
    __asm__ volatile(
        "leaq 8(%rsp), %rax\n\t"
        "movq %rax, 0(%rdi)\n\t"
        "movq %rbx, 8(%rdi)\n\t"
        "movq %rbp, 16(%rdi)\n\t"
        "movq %r12, 24(%rdi)\n\t"
        "movq %r13, 32(%rdi)\n\t"
        "movq %r14, 40(%rdi)\n\t"
        "movq %r15, 48(%rdi)\n\t"
        "movq (%rsp), %rax\n\t"
        "movq %rax, 56(%rdi)\n\t"
        "stmxcsr 64(%rdi)\n\t"
        "fnstcw 68(%rdi)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t");
}

__attribute__((noinline, naked))
_Noreturn void kova_trap_restore_regs(kova_trap_regs_t* regs __attribute__((unused))) {
    __asm__ volatile(
        "ldmxcsr 64(%rdi)\n\t"
        "fldcw 68(%rdi)\n\t"
        "movq 0(%rdi), %rsp\n\t"
        "movq 8(%rdi), %rbx\n\t"
        "movq 16(%rdi), %rbp\n\t"
        "movq 24(%rdi), %r12\n\t"
        "movq 32(%rdi), %r13\n\t"
        "movq 40(%rdi), %r14\n\t"
        "movq 48(%rdi), %r15\n\t"
        "movl $1, %eax\n\t"
        "jmp *56(%rdi)\n\t");
}
#else
_Static_assert(offsetof(kova_trap_regs_t, fpcr) == 168, "AAPCS64 trap FPCR offset");
_Static_assert(offsetof(kova_trap_regs_t, fpsr) == 176, "AAPCS64 trap FPSR offset");

__attribute__((noinline, naked))
int kova_trap_save_regs(kova_trap_regs_t* regs __attribute__((unused))) {
    __asm__ volatile(
        "stp x19, x20, [x0, #0]\n\t"
        "stp x21, x22, [x0, #16]\n\t"
        "stp x23, x24, [x0, #32]\n\t"
        "stp x25, x26, [x0, #48]\n\t"
        "stp x27, x28, [x0, #64]\n\t"
        "stp x29, x30, [x0, #80]\n\t"
        "mov x9, sp\n\t"
        "str x9, [x0, #96]\n\t"
        "stp d8, d9, [x0, #104]\n\t"
        "stp d10, d11, [x0, #120]\n\t"
        "stp d12, d13, [x0, #136]\n\t"
        "stp d14, d15, [x0, #152]\n\t"
        "mrs x9, fpcr\n\t"
        "mrs x10, fpsr\n\t"
        "stp x9, x10, [x0, #168]\n\t"
        "mov w0, #0\n\t"
        "ret\n\t");
}

__attribute__((noinline, naked))
_Noreturn void kova_trap_restore_regs(kova_trap_regs_t* regs __attribute__((unused))) {
    __asm__ volatile(
        "ldp x9, x10, [x0, #168]\n\t"
        "msr fpcr, x9\n\t"
        "msr fpsr, x10\n\t"
        "ldp x19, x20, [x0, #0]\n\t"
        "ldp x21, x22, [x0, #16]\n\t"
        "ldp x23, x24, [x0, #32]\n\t"
        "ldp x25, x26, [x0, #48]\n\t"
        "ldp x27, x28, [x0, #64]\n\t"
        "ldp x29, x30, [x0, #80]\n\t"
        "ldr x9, [x0, #96]\n\t"
        "mov sp, x9\n\t"
        "ldp d8, d9, [x0, #104]\n\t"
        "ldp d10, d11, [x0, #120]\n\t"
        "ldp d12, d13, [x0, #136]\n\t"
        "ldp d14, d15, [x0, #152]\n\t"
        "mov w0, #1\n\t"
        "ret\n\t");
}
#endif

typedef struct {
    uintptr_t prev;
    uintptr_t pc;
} kova_trap_fp_record_t;

static uintptr_t trap_raw_pc(uintptr_t pc) {
#if defined(__arm64e__)
    return (uintptr_t)__builtin_ptrauth_strip((void*)pc, 0);
#else
    return pc;
#endif
}

static bool trap_read_frame(uintptr_t fp, uintptr_t low, uintptr_t high,
                            kova_trap_fp_record_t* record) {
    if (fp < low || fp % _Alignof(kova_trap_fp_record_t)) return false;
    if (high) {
        if (fp > high || high - fp < sizeof(*record)) return false;
        memcpy(record, (const void*)fp, sizeof(*record));
        return true;
    }
#if defined(__linux__)
    /* The raw OS thread may never have registered its stack. A bounded
     * kernel copy validates readability without allocating stack metadata. */
    struct iovec local = {record, sizeof(*record)};
    struct iovec remote = {(void*)fp, sizeof(*record)};
    return syscall(SYS_process_vm_readv, getpid(), &local, 1UL, &remote, 1UL, 0UL) ==
           (ssize_t)sizeof(*record);
#else
    return false;
#endif
}

void kova_trap_capture_pcs(kova_trap_info_t* info, uintptr_t fp, uintptr_t pc) {
    const size_t capacity = sizeof(info->pcs) / sizeof(info->pcs[0]);
    if (info->pc_count >= capacity) return;
    if (pc) info->pcs[info->pc_count++] = trap_raw_pc(pc);
    if (!fp) return;

    kova_trap_fp_record_t record;
    uintptr_t low = 0, high = 0;
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t active_stack = (uintptr_t)__builtin_frame_address(0);
#elif defined(_MSC_VER)
    uintptr_t active_stack = (uintptr_t)_AddressOfReturnAddress();
#else
    uintptr_t active_stack = (uintptr_t)&record;
#endif
#if defined(__APPLE__)
    pthread_t self = pthread_self();
    high = (uintptr_t)pthread_get_stackaddr_np(self);
    low = high - pthread_get_stacksize_np(self);
    /* On a cold native thread this avoids even initializing runtime TLS. */
    if (active_stack < low || active_stack >= high) low = high = 0;
#elif defined(_WIN32)
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    low = (uintptr_t)tib->StackLimit;
    high = (uintptr_t)tib->StackBase;
#endif
    if (!high) {
        kova_machine_ctx_t stack = {0};
        kova_carrier_copy_stack_bounds(&stack);
        low = (uintptr_t)stack.stack_bottom;
        high = low + stack.stack_bytes;
    }
    /* Return frames advance toward the high end of the active stack. */
    if (active_stack > low) low = active_stack;
    if (!trap_read_frame(fp, low, high, &record)) return;
    while (info->pc_count < capacity) {
        uintptr_t next = record.prev;
        if (next <= fp || next - fp > KOVA_CORO_STACK_SIZE) break;
        if (!trap_read_frame(next, low, high, &record) || !record.pc) break;
        info->pcs[info->pc_count++] = trap_raw_pc(record.pc);
        fp = next;
    }
}
