#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kova/runtime/rt_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    KOVA_STR_TAG_SSO = 0x00,
    KOVA_STR_TAG_STATIC = 0x40,
    KOVA_STR_TAG_ISLAND = 0x80,
    KOVA_STR_TAG_MASK = 0xc0,
    KOVA_STR_INLINE_CAP = 23,
};

typedef struct {
    union {
        struct {
            uint8_t buf[KOVA_STR_INLINE_CAP];
            uint8_t meta;
        } sso;
        struct {
#if UINTPTR_MAX == UINT32_MAX
#ifdef __cplusplus
            alignas(8)
#else
            _Alignas(8)
#endif
#endif
            const uint8_t* ptr;
#if UINTPTR_MAX == UINT32_MAX
            uint32_t ptr_high;
#endif
            kova_chunk_mgr_t* owner_island;
#if UINTPTR_MAX == UINT32_MAX
            uint32_t owner_high;
#endif
            uint32_t len;
            uint8_t pad[3];
            uint8_t meta;
        } view;
    } u;
} kova_str_t;

typedef kova_str_t kova_german_bytes_t;

bool kova_utf8_validate(const uint8_t* data, size_t len);
kova_str_t kova_str_from_utf8(const uint8_t* data, size_t len, bool* ok);
/* lit must name valid UTF-8 with static lifetime. */
kova_str_t kova_str_from_static(const char* lit, size_t len);
/* NULL selects the process arena. Exhaustion traps. */
kova_str_t kova_str_evacuate(kova_str_t s, kova_chunk_mgr_t* dst_island);
/* ABI compatibility. Island values and slices borrow their storage. */
kova_str_t kova_str_retain(kova_str_t s);
void kova_str_release(kova_str_t s);
size_t kova_str_len(kova_str_t s);
const uint8_t* kova_str_data(const kova_str_t* s);
kova_str_t kova_str_slice(kova_str_t s, size_t start, size_t end, bool* ok);
bool kova_str_eq(kova_str_t a, kova_str_t b);
bool kova_str_is_sso(kova_str_t s);
bool kova_str_is_static(kova_str_t s);
bool kova_str_is_island(kova_str_t s);

/* Compiler entry points use explicit addresses on every target. */
void kova_str_value_concat(kova_str_t* out, const kova_str_t* a, const kova_str_t* b);
void kova_str_value_copy(kova_str_t* out, const uint8_t* data, size_t len, uint32_t require_backing);
void kova_str_value_evacuate(kova_str_t* out, const kova_str_t* s);
void kova_str_value_slice_bytes(kova_str_t* out, const kova_str_t* s, int64_t start, int64_t end);
bool kova_str_value_eq(const kova_str_t* a, const kova_str_t* b);
/* Borrow a C result for the lifetime promised by its FFI function. A null
 * owner distinguishes this view from storage allocated in a Kova island. */
void kova_str_value_borrow_cstr(kova_str_t* out, const char* s);
/* The scratch buffer must outlive the foreign call. */
const char* kova_str_value_cstr(const kova_str_t* s, char scratch[24]);
/* Address-taking FFI can hold the pointer beyond a single call. */
const char* kova_str_value_address(const kova_str_t* s);

/* Arbitrary bytes. An invalid span or allocation failure traps. */
kova_german_bytes_t kova_gbytes_from(const uint8_t* data, size_t len);
kova_german_bytes_t kova_gbytes_evacuate(kova_german_bytes_t b, kova_chunk_mgr_t* dst_island);
size_t kova_gbytes_len(kova_german_bytes_t b);
const uint8_t* kova_gbytes_data(const kova_german_bytes_t* b);

/* A cold error owns a packet independent of all memory scopes. Context and
 * fields return immutable views of the same packet. Free the packet exactly
 * once through any view after the last use of every view and borrowed string.
 * Access and edits to a packet must be serialized by its owner. */
typedef int64_t kova_cold_err_t;
kova_cold_err_t kova_cold_err_new(const char* code, const char* msg);
kova_cold_err_t kova_cold_err_from_report(const char* code, const char* msg, const char* context);
kova_cold_err_t kova_cold_err_context(kova_cold_err_t h, const char* code, const char* msg);
kova_cold_err_t kova_cold_err_with_field(kova_cold_err_t h, const char* key, const char* val, bool opaque);
const char* kova_cold_err_code(kova_cold_err_t h);
const char* kova_cold_err_message(kova_cold_err_t h);
const char* kova_cold_err_root_code(kova_cold_err_t h);
const char* kova_cold_err_root_message(kova_cold_err_t h);
int64_t kova_cold_err_depth(kova_cold_err_t h);
bool kova_cold_err_has_code(kova_cold_err_t h, const char* code);
const char* kova_cold_err_format_chain(kova_cold_err_t h);
void kova_cold_err_free(kova_cold_err_t h);
int64_t kova_cold_err_live_count(void);

/* A scoped buffer and its string storage belong to the arena active at
 * creation. Outside a scope, release the buffer with kova_buf_free.
 * The string view is NUL-terminated and may change when the buffer is edited. */
int64_t kova_buf_new(void);
void kova_buf_push_byte(int64_t h, int64_t ch);
void kova_buf_push_str(int64_t h, const char* s);
/* Borrow text through end bytes, without requiring a terminator. */
void kova_buf_push_text_slice(int64_t h, const char* text, int64_t start, int64_t end);
/* The address is valid until the next buffer write or free. */
int64_t kova_buf_data_address(int64_t h);
/* Reserve aligned caller storage immediately before the buffer handle.
 * Free with the same prefix size. */
int64_t kova_buf_new_with_prefix(int64_t bytes);
void kova_buf_free_with_prefix(int64_t h, int64_t bytes);
void kova_buf_reset(int64_t h);
/* Consume validated UTF-8 bytes and store the String value in buffer storage.
 * The returned address is valid until the next write or free. */
int64_t kova_buf_take_text_value(int64_t h);
/* Borrow a kova_str_t at value_address for the duration of this append. */
void kova_buf_push_json_quoted(int64_t h, int64_t value_address, bool key);
/* Scan UTF-8 JSON content through the first quote or backslash.
 * Return -1 at EOF or -2 for invalid content. */
int64_t kova_json_scan_string_run(int64_t address, int64_t size, int64_t pos);
void kova_buf_push_span(int64_t h, const uint8_t* s, size_t n);
size_t kova_buf_byte_len(int64_t h);
void kova_buf_push_i64(int64_t h, int64_t v);
/* Status-returning bootstrap variants return -1 on an injected failure. */
int64_t kova_buf_push_byte_r(int64_t h, int64_t ch);
int64_t kova_buf_push_str_r(int64_t h, const char* s);
int64_t kova_buf_push_i64_r(int64_t h, int64_t v);
const char* kova_buf_as_str(int64_t h);
/* Copy the buffer's current contents into an arena-aware NUL-terminated
 * string. Outside a scoped arena the caller owns the returned bytes. */
const char* kova_buf_take_str(int64_t h);
void kova_buf_free(int64_t h);
int64_t kova_buf_clear(int64_t h);

/* O(1) bounds-checked byte load without an implicit strlen. */
int64_t kova_str_byte_at_known(const char* s, int64_t len, int64_t idx);

// Managed Vec[i64] with structural version and callback pin
typedef struct {
    int64_t* data;
    size_t len;
    size_t cap;
    uint32_t version;
    uint32_t iter_pin;
} kova_vec_i64_t;

void kova_vec_i64_init(kova_vec_i64_t* v);
void kova_vec_i64_free(kova_vec_i64_t* v);
bool kova_vec_i64_try_reserve(kova_vec_i64_t* v, size_t extra);
bool kova_vec_i64_push(kova_vec_i64_t* v, int64_t val);
void kova_vec_i64_iter_begin(kova_vec_i64_t* v);
void kova_vec_i64_iter_end(kova_vec_i64_t* v);
void kova_vec_i64_check_version(const kova_vec_i64_t* v, uint32_t expected);

/* Typed-buffer clients snapshot a version for read iteration and pin storage
 * around callbacks with a mutable element view. Raw writes through the legacy
 * data pointer are the client's responsibility. */
uint32_t kova_typed_buf_version(int64_t handle);
void kova_typed_buf_check_version(int64_t handle, uint32_t expected);
void kova_typed_buf_iter_begin(int64_t handle);
void kova_typed_buf_iter_end(int64_t handle);

// Open-addressing Map[i64, i64] with per-domain RNG hash seed (anti-HashDoS & deterministic replay)
typedef struct {
    int64_t* keys;
    int64_t* vals;
    uint8_t* states;  // 0 = empty, 1 = occupied, 2 = tombstone
    size_t cap;
    size_t len;
    uint64_t seed;
    uint32_t version;
    uint32_t iter_pin;
} kova_map_i64_t;

void kova_map_i64_init(kova_map_i64_t* m, uint64_t rng_seed);
void kova_map_i64_free(kova_map_i64_t* m);
bool kova_map_i64_put(kova_map_i64_t* m, int64_t key, int64_t val);
bool kova_map_i64_get(const kova_map_i64_t* m, int64_t key, int64_t* out);
bool kova_map_i64_remove(kova_map_i64_t* m, int64_t key);
void kova_map_i64_iter_begin(kova_map_i64_t* m);
void kova_map_i64_iter_end(kova_map_i64_t* m);
void kova_map_i64_check_version(const kova_map_i64_t* m, uint32_t expected);

/* Runtime helpers for container-backed storage. */
bool kova_collection_check_unpinned(uint32_t pin);
void kova_collection_begin_pin(uint32_t* pin);
void kova_collection_end_pin(uint32_t* pin);
void kova_collection_check_version(uint32_t version, uint32_t expected);

// Open-addressing Set[i64]
typedef struct {
    kova_map_i64_t inner;
} kova_set_i64_t;

void kova_set_i64_init(kova_set_i64_t* s, uint64_t rng_seed);
void kova_set_i64_free(kova_set_i64_t* s);
bool kova_set_i64_insert(kova_set_i64_t* s, int64_t key);
bool kova_set_i64_contains(const kova_set_i64_t* s, int64_t key);

// Zero-heap stack FixedVec[i64, 64] for @no_alloc paths
#define KOVA_FIXED_VEC_MAX 64
typedef struct {
    int64_t data[KOVA_FIXED_VEC_MAX];
    size_t len;
    size_t cap;
} kova_fixed_vec_i64_t;

void kova_fixed_vec_i64_init(kova_fixed_vec_i64_t* v, size_t cap);
bool kova_fixed_vec_i64_try_push(kova_fixed_vec_i64_t* v, int64_t val);
bool kova_fixed_vec_i64_pop(kova_fixed_vec_i64_t* v, int64_t* out);

#ifdef __cplusplus
}
#endif
