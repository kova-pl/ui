#include "kova/runtime/rt_collections.h"
#include "kova/runtime/rt_mem.h"
#include "kova/runtime/rt_types.h"
#define KOVA_RT_WASM_INTERNAL
#include "kova/runtime/rt_wasm.h"
#include "kova/runtime/rt_audit_internal.h"

#if !defined(__wasm__)
#include "kova/runtime/rt_internal.h"
#include <stdlib.h>
#include <string.h>
#endif

typedef struct {
    char* ptr;
    size_t len;
    size_t cap;
    void* owner_arena;
    bool arena_backed;
} bytes_t;

static bytes_t* bytes(int64_t handle) {
    return (bytes_t*)(intptr_t)handle;
}

static size_t byte_limit(void) {
    return SIZE_MAX < INT64_MAX ? SIZE_MAX : (size_t)INT64_MAX;
}

static void* scoped_arena(void) {
    return kova_mem_has_scoped_arena() ? kova_mem_current() : NULL;
}

static int64_t bytes_create(int64_t capacity, void* arena) {
    if (capacity < 0 || (uint64_t)capacity > byte_limit()) return 0;
    bytes_t* buffer = arena ? kova_mem_scoped_alloc(arena, sizeof(*buffer), 16)
                            : kova_rt_audit_malloc(sizeof(*buffer));
    if (!buffer) return 0;
    *buffer = (bytes_t){.owner_arena = arena, .arena_backed = arena != NULL};
    if (capacity != 0) {
        buffer->ptr = arena ? kova_mem_scoped_alloc(arena, (size_t)capacity, 16)
                            : kova_rt_audit_malloc((size_t)capacity);
        if (!buffer->ptr) {
            if (!arena) kova_rt_audit_free(buffer, sizeof(*buffer));
            return 0;
        }
        memset(buffer->ptr, 0, (size_t)capacity);
        buffer->cap = (size_t)capacity;
    }
    if (!arena) kova_rt_audit_change_handles(1);
    return (int64_t)(uintptr_t)buffer;
}

KOVA_WASM_ABI int64_t kova_bytes_create(int64_t capacity) {
    return bytes_create(capacity, scoped_arena());
}

KOVA_WASM_ABI int64_t kova_bytes_create_owned(int64_t capacity) {
    return bytes_create(capacity, NULL);
}

KOVA_WASM_ABI void kova_bytes_destroy(int64_t handle) {
    bytes_t* buffer = bytes(handle);
    if (!buffer || buffer->arena_backed) return;
    kova_rt_audit_free(buffer->ptr, buffer->cap);
    kova_rt_audit_free(buffer, sizeof(*buffer));
    kova_rt_audit_change_handles(-1);
}

KOVA_WASM_ABI int64_t kova_bytes_len(int64_t handle) { return (int64_t)bytes(handle)->len; }

KOVA_WASM_ABI int64_t kova_bytes_capacity(int64_t handle) { return (int64_t)bytes(handle)->cap; }

KOVA_WASM_ABI char* kova_bytes_data(int64_t handle) { return bytes(handle)->ptr; }

KOVA_WASM_ABI void kova_bytes_commit(int64_t handle, int64_t length) {
    bytes_t* buffer = bytes(handle);
    if (length < 0 || (uint64_t)length > buffer->cap) {
#if defined(__wasm__)
        kova_trap(KOVA_RT_TRAP_TEXT("byte buffer commit exceeds capacity"));
#else
        abort();
#endif
    }
    buffer->len = (size_t)length;
}

KOVA_WASM_ABI void kova_bytes_clear(int64_t handle) { bytes(handle)->len = 0; }

KOVA_WASM_ABI int32_t kova_bytes_is_arena_backed(int64_t handle) {
    return handle && bytes(handle)->arena_backed;
}

static bool bytes_reserve(bytes_t* buffer, size_t extra) {
    const size_t limit = byte_limit();
    if (extra > limit - buffer->len) return false;
    size_t needed = buffer->len + extra;
    if (needed <= buffer->cap) return true;

    size_t capacity = buffer->cap < 8 ? 8 : buffer->cap;
    if (capacity <= limit / 2) capacity *= 2;
    if (capacity < needed) capacity = needed;
    const size_t old_capacity = buffer->cap;
    char* data = buffer->arena_backed ? kova_mem_scoped_alloc(buffer->owner_arena, capacity, 16)
                                     : kova_rt_audit_realloc(buffer->ptr, old_capacity, capacity);
    if (!data) return false;
    if (buffer->arena_backed) {
        memset(data, 0, capacity);
        if (old_capacity) memcpy(data, buffer->ptr, old_capacity);
    } else {
        memset(data + old_capacity, 0, capacity - old_capacity);
    }
    buffer->ptr = data;
    buffer->cap = capacity;
    return true;
}

KOVA_WASM_ABI int32_t kova_bytes_reserve(int64_t handle, int64_t extra) {
    return handle && extra >= 0 && (uint64_t)extra <= byte_limit() &&
           bytes_reserve(bytes(handle), (size_t)extra);
}

static int64_t bytes_copy(const char* data, size_t length, void* arena) {
    if (length > byte_limit()) return 0;
    int64_t handle = bytes_create((int64_t)length, arena);
    if (handle && length) {
        memcpy(bytes(handle)->ptr, data, length);
        bytes(handle)->len = length;
    }
    return handle;
}

KOVA_WASM_ABI int64_t kova_bytes_from_str(const char* text) {
    return text ? bytes_copy(text, strlen(text), scoped_arena()) : 0;
}

KOVA_WASM_ABI int64_t kova_bytes_from_str_owned(const char* text) {
    return text ? bytes_copy(text, strlen(text), NULL) : 0;
}

/* Keep the mutable buffer ABI while copying into the destination scope. */
KOVA_WASM_ABI int64_t kova_bytes_evacuate(int64_t handle) {
    const bytes_t* source = bytes(handle);
    return bytes_copy(source->ptr, source->len, scoped_arena());
}

KOVA_WASM_ABI int32_t kova_bytes_push(int64_t handle, int64_t byte) {
    bytes_t* buffer = bytes(handle);
    if (byte < 0 || byte > UINT8_MAX || !bytes_reserve(buffer, 1)) return 0;
    ((unsigned char*)buffer->ptr)[buffer->len++] = (unsigned char)byte;
    return 1;
}

KOVA_WASM_ABI int32_t kova_bytes_append(int64_t handle, int64_t source) {
    bytes_t* buffer = bytes(handle);
    const bytes_t* input = bytes(source);
    if (!input->len) return 1;
    if (!bytes_reserve(buffer, input->len)) return 0;
    /* This also handles self-append. The source pointer is read after reserve
     * and the initialized source and destination ranges are adjacent. */
    memcpy(buffer->ptr + buffer->len, input->ptr, input->len);
    buffer->len += input->len;
    return 1;
}

KOVA_WASM_ABI int32_t kova_bytes_append_str(int64_t handle, const char* text) {
    if (!text) return 0;
    bytes_t* buffer = bytes(handle);
    size_t length = strlen(text);
    if (!length) return 1;
    if (!bytes_reserve(buffer, length)) return 0;
    memcpy(buffer->ptr + buffer->len, text, length);
    buffer->len += length;
    return 1;
}

KOVA_WASM_ABI int64_t kova_bytes_at(int64_t handle, int64_t index) {
    const bytes_t* buffer = bytes(handle);
    if (index < 0 || (uint64_t)index >= buffer->len) return -1;
    return ((const unsigned char*)buffer->ptr)[index];
}

KOVA_WASM_ABI int32_t kova_bytes_set(int64_t handle, int64_t index, int64_t byte) {
    bytes_t* buffer = bytes(handle);
    if (index < 0 || (uint64_t)index >= buffer->len || byte < 0 || byte > UINT8_MAX) return 0;
    ((unsigned char*)buffer->ptr)[index] = (unsigned char)byte;
    return 1;
}

static int64_t bytes_slice(int64_t handle, int64_t start, int64_t end, void* arena) {
    const bytes_t* buffer = bytes(handle);
    if (start < 0 || end < start || (uint64_t)end > buffer->len) return 0;
    if (start == end) return bytes_create(0, arena);
    return bytes_copy(buffer->ptr + start, (size_t)(end - start), arena);
}

KOVA_WASM_ABI int64_t kova_bytes_slice(int64_t handle, int64_t start, int64_t end) {
    return bytes_slice(handle, start, end, scoped_arena());
}

KOVA_WASM_ABI int64_t kova_bytes_slice_owned(int64_t handle, int64_t start, int64_t end) {
    return bytes_slice(handle, start, end, NULL);
}

KOVA_WASM_ABI int32_t kova_bytes_eq(int64_t left, int64_t right) {
    const bytes_t* a = bytes(left);
    const bytes_t* b = bytes(right);
    return a->len == b->len && (!a->len || memcmp(a->ptr, b->ptr, a->len) == 0);
}

KOVA_WASM_ABI int32_t kova_bytes_starts_with(int64_t handle, int64_t prefix) {
    const bytes_t* buffer = bytes(handle);
    const bytes_t* part = bytes(prefix);
    return part->len == 0 || (part->len <= buffer->len &&
           memcmp(buffer->ptr, part->ptr, part->len) == 0);
}

KOVA_WASM_ABI int32_t kova_bytes_ends_with(int64_t handle, int64_t suffix) {
    const bytes_t* buffer = bytes(handle);
    const bytes_t* part = bytes(suffix);
    return part->len == 0 || (part->len <= buffer->len &&
           memcmp(buffer->ptr + (buffer->len - part->len), part->ptr, part->len) == 0);
}

KOVA_WASM_ABI int64_t kova_bytes_index_of_byte(int64_t handle, int64_t byte, int64_t start) {
    const bytes_t* buffer = bytes(handle);
    if (byte < 0 || byte > UINT8_MAX || start < 0 || (uint64_t)start >= buffer->len) return -1;
    const char* match = memchr(buffer->ptr + start, (int)byte, buffer->len - (size_t)start);
    return match ? (int64_t)(match - buffer->ptr) : -1;
}

KOVA_WASM_ABI int32_t kova_bytes_valid_text(int64_t handle) {
    const bytes_t* buffer = bytes(handle);
    return !buffer->len ||
           (!memchr(buffer->ptr, 0, buffer->len) &&
            kova_utf8_validate((const uint8_t*)buffer->ptr, buffer->len));
}

const char* kova_bytes_borrow_cstr(int64_t handle, int64_t start) {
    const bytes_t* buffer = bytes(handle);
    if (!buffer || start < 0 || (uint64_t)start >= buffer->len || buffer->ptr[buffer->len - 1] != '\0')
        return NULL;
    return buffer->ptr + start;
}

KOVA_WASM_ABI const char* kova_bytes_to_str(int64_t handle) {
    if (!kova_bytes_valid_text(handle)) return NULL;
    const bytes_t* buffer = bytes(handle);
    if (!buffer->len) return "";
    if (buffer->len == SIZE_MAX) return NULL;
    if (!scoped_arena() && !kova_rt_audit_allow_alloc()) return NULL;
    char* text = kova_rt_alloc_cstr(buffer->len);
    if (!text) return NULL;
    memcpy(text, buffer->ptr, buffer->len);
    text[buffer->len] = '\0';
    return text;
}

KOVA_WASM_ABI int32_t kova_bytes_has_text(const char* text) { return text != NULL; }
