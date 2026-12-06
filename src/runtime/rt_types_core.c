#if !defined(KOVA_WASM_MINIMAL)
#include "kova/runtime/rt_perf_counters.h"
#endif
#include "kova/runtime/rt_mem.h"
#include "kova/runtime/rt_types.h"
#define KOVA_RT_WASM_INTERNAL
#include "kova/runtime/rt_wasm.h"
#include "kova/runtime/rt_audit_internal.h"
#include "rt_strbuf_internal.h"

#if !defined(__wasm__)
#include "kova/runtime/rt_internal.h"
#include <stdlib.h>
#include <string.h>
#endif

/* Standalone archives also serve C callers of the bootstrap pointer ABI.
 * Layered Kova modules import the value operations. */
#if defined(KOVA_WASM_LAYERED)
#define KOVA_LEGACY_TEXT_ABI
#else
#define KOVA_LEGACY_TEXT_ABI KOVA_WASM_ABI
#endif

KOVA_LEGACY_TEXT_ABI int64_t kova_str_address(const char* str) { return (int64_t)(uintptr_t)str; }

_Static_assert(sizeof(kova_str_t) == 24, "kova_str_t must be exactly 24 bytes");
_Static_assert(sizeof(kova_german_bytes_t) == 24, "German bytes must be exactly 24 bytes");
_Static_assert(_Alignof(kova_str_t) == 8, "German values must be 8-byte aligned");
_Static_assert(offsetof(kova_str_t, u.view.ptr) == 0, "data slot must start at byte 0");
_Static_assert(offsetof(kova_str_t, u.view.owner_island) == 8, "owner slot must start at byte 8");
_Static_assert(offsetof(kova_str_t, u.view.len) == 16, "view length must be at byte 16");
_Static_assert(offsetof(kova_str_t, u.sso.meta) == 23, "SSO tag must be at byte 23");
_Static_assert(offsetof(kova_str_t, u.view.meta) == 23, "view tag must be at byte 23");

static KOVA_RT_ATOMIC(kova_chunk_mgr_t*) process_text_arena;

static kova_chunk_mgr_t* text_root_arena(void) {
    kova_chunk_mgr_t* arena = kova_rt_atomic_load(&process_text_arena, memory_order_acquire);
    if (arena) return arena;
    kova_chunk_mgr_t* created = kova_chunk_mgr_create(INT64_MAX);
    if (!created) return NULL;
    if (kova_rt_atomic_cas(&process_text_arena, &arena, created,
                                                memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    kova_chunk_mgr_dispose(created);
    return arena;
}

KOVA_WASM_ABI bool kova_utf8_validate(const uint8_t* s, size_t len) {
    if (!s && len) return false;
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c <= 0x7F) {
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80 || c < 0xC2) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) return false;
            if ((c == 0xE0 && s[i + 1] < 0xA0) || (c == 0xED && s[i + 1] >= 0xA0)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len || c > 0xF4 || (s[i + 1] & 0xC0) != 0x80 ||
                (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) return false;
            if ((c == 0xF0 && s[i + 1] < 0x90) || (c == 0xF4 && s[i + 1] >= 0x90)) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

static bool is_utf8_boundary(const uint8_t* data, size_t len, size_t idx) {
    if (idx == 0 || idx == len) return true;
    if (idx > len) return false;
    return (data[idx] & 0xC0) != 0x80;
}

static kova_str_t inline_text(const uint8_t* data, size_t len) {
    kova_str_t out = {0};
    if (len) memcpy(out.u.sso.buf, data, len);
    out.u.sso.meta = (uint8_t)len;
    return out;
}

static kova_str_t text_view(const uint8_t* data, uint32_t len,
                            kova_chunk_mgr_t* owner, uint8_t tag) {
    return (kova_str_t){.u.view = {.ptr = data, .owner_island = owner, .len = len, .meta = tag}};
}

static uint8_t* allocate_text(size_t len, kova_chunk_mgr_t** arena) {
    if (len == SIZE_MAX || len > UINT32_MAX) return NULL;
    if (!*arena) *arena = text_root_arena();
    return *arena ? kova_mem_scoped_alloc(*arena, len + 1, 16) : NULL;
}

static kova_str_t copy_text(const uint8_t* data, size_t len, kova_chunk_mgr_t* arena, bool* ok,
                            bool require_backing) {
    if (ok) *ok = false;
    if (len == SIZE_MAX || len > UINT32_MAX || (!data && len)) return (kova_str_t){0};
    if (!len || (!require_backing && len <= KOVA_STR_INLINE_CAP)) {
        if (ok) *ok = true;
        return inline_text(data, len);
    }
    uint8_t* copy = allocate_text(len, &arena);
    if (!copy) return (kova_str_t){0};
    memcpy(copy, data, len);
    copy[len] = 0;
    if (ok) *ok = true;
    return text_view(copy, (uint32_t)len, arena, KOVA_STR_TAG_ISLAND);
}

KOVA_WASM_ABI kova_str_t kova_str_from_utf8(const uint8_t* data, size_t len, bool* ok) {
    if (len > UINT32_MAX || !kova_utf8_validate(data, len)) {
        if (ok) *ok = false;
        return (kova_str_t){0};
    }
    return copy_text(data, len, kova_mem_scoped_arena(), ok, false);
}

KOVA_WASM_ABI kova_str_t kova_str_from_static(const char* lit, size_t len) {
    if (!lit || len > UINT32_MAX) {
        kova_trap(KOVA_RT_TRAP_TEXT("invalid static string"));
        return (kova_str_t){0};
    }
    return text_view((const uint8_t*)lit, (uint32_t)len, NULL, KOVA_STR_TAG_STATIC);
}

KOVA_WASM_ABI kova_str_t kova_str_evacuate(kova_str_t s, kova_chunk_mgr_t* dst_island) {
#if !defined(KOVA_WASM_MINIMAL)
    /* German Bytes delegates here, so both ABI entry points count once. */
    kova_perf_count(KOVA_PERF_evacuate_calls, 1);
#endif
    if (!kova_str_is_island(s)) return s;
    bool ok;
    kova_str_t copy = copy_text(s.u.view.ptr, s.u.view.len, dst_island, &ok, false);
    if (!ok) kova_trap(KOVA_RT_TRAP_TEXT("string evacuation allocation failed"));
#if !defined(KOVA_WASM_MINIMAL)
    if (ok) kova_perf_count(KOVA_PERF_evacuate_bytes, s.u.view.len);
#endif
    return copy;
}

#if !defined(KOVA_WASM_MINIMAL)
kova_str_t kova_str_retain(kova_str_t s) { return s; }
void kova_str_release(kova_str_t s) { (void)s; }
#endif

bool kova_str_is_sso(kova_str_t s) {
    return (s.u.sso.meta & KOVA_STR_TAG_MASK) == KOVA_STR_TAG_SSO;
}

#if !defined(KOVA_WASM_MINIMAL)
bool kova_str_is_static(kova_str_t s) {
    return (s.u.sso.meta & KOVA_STR_TAG_MASK) == KOVA_STR_TAG_STATIC;
}
#endif

bool kova_str_is_island(kova_str_t s) {
    return (s.u.sso.meta & KOVA_STR_TAG_MASK) == KOVA_STR_TAG_ISLAND;
}

static bool text_is_inline(const kova_str_t* s) {
    return (s->u.sso.meta & KOVA_STR_TAG_MASK) == KOVA_STR_TAG_SSO;
}

static size_t text_length(const kova_str_t* s) {
    return text_is_inline(s) ? s->u.sso.meta : s->u.view.len;
}

KOVA_WASM_ABI size_t kova_str_len(kova_str_t s) {
    return text_length(&s);
}

KOVA_WASM_ABI const uint8_t* kova_str_data(const kova_str_t* s) {
    return text_is_inline(s) ? s->u.sso.buf : s->u.view.ptr;
}

KOVA_WASM_ABI kova_str_t kova_str_slice(kova_str_t s, size_t start, size_t end, bool* ok) {
    size_t len = kova_str_len(s);
    const uint8_t* ptr = kova_str_data(&s);
    if (start > end || end > len || !is_utf8_boundary(ptr, len, start) || !is_utf8_boundary(ptr, len, end)) {
        if (ok) *ok = false;
        return (kova_str_t){0};
    }
    if (ok) *ok = true;
    size_t sub_len = end - start;
    if (sub_len <= KOVA_STR_INLINE_CAP) return inline_text(ptr + start, sub_len);
    s.u.view.ptr = ptr + start;
    s.u.view.len = (uint32_t)sub_len;
    return s;
}

KOVA_WASM_ABI bool kova_str_eq(kova_str_t a, kova_str_t b) {
    return kova_str_value_eq(&a, &b);
}

KOVA_WASM_ABI bool kova_str_value_eq(const kova_str_t* a, const kova_str_t* b) {
    size_t len = text_length(a);
    return len == text_length(b) && (!len || memcmp(kova_str_data(a), kova_str_data(b), len) == 0);
}

KOVA_WASM_ABI void kova_str_value_copy(kova_str_t* out, const uint8_t* data, size_t len, uint32_t require_backing) {
    bool ok;
    *out = copy_text(data, len, kova_mem_scoped_arena(), &ok, require_backing);
    if (!ok) kova_trap(KOVA_RT_TRAP_TEXT("string allocation failed"));
}

KOVA_WASM_ABI void kova_str_value_concat(kova_str_t* out, const kova_str_t* a, const kova_str_t* b) {
    size_t left = text_length(a), right = text_length(b);
    if (left > UINT32_MAX - right) kova_trap(KOVA_RT_TRAP_TEXT("string length overflow"));
    size_t len = left + right;
    if (len <= KOVA_STR_INLINE_CAP) {
        kova_str_t value = {0};
        if (left) memcpy(value.u.sso.buf, kova_str_data(a), left);
        if (right) memcpy(value.u.sso.buf + left, kova_str_data(b), right);
        value.u.sso.meta = (uint8_t)len;
        *out = value;
        return;
    }
    kova_chunk_mgr_t* arena = kova_mem_scoped_arena();
    uint8_t* data = allocate_text(len, &arena);
    if (!data) kova_trap(KOVA_RT_TRAP_TEXT("string concatenation allocation failed"));
    if (left) memcpy(data, kova_str_data(a), left);
    if (right) memcpy(data + left, kova_str_data(b), right);
    data[len] = 0;
    *out = text_view(data, (uint32_t)len, arena, KOVA_STR_TAG_ISLAND);
}

KOVA_WASM_ABI void kova_str_value_evacuate(kova_str_t* out, const kova_str_t* s) {
    *out = kova_str_evacuate(*s, kova_mem_scoped_arena());
}

KOVA_WASM_ABI void kova_str_value_slice_bytes(kova_str_t* out, const kova_str_t* s, int64_t start, int64_t end) {
    size_t len = text_length(s);
    if (start < 0 || end <= start || (uint64_t)start >= len) {
        *out = (kova_str_t){0};
        return;
    }
    if ((uint64_t)end > len) end = (int64_t)len;
    kova_str_value_copy(out, kova_str_data(s) + (size_t)start, (size_t)(end - start), false);
}

KOVA_WASM_ABI void kova_str_value_borrow_cstr(kova_str_t* out, const char* s) {
    size_t len = s ? strlen(s) : 0;
    if (len > UINT32_MAX) kova_trap(KOVA_RT_TRAP_TEXT("foreign string length overflow"));
    *out = text_view((const uint8_t*)s, (uint32_t)len, NULL, KOVA_STR_TAG_ISLAND);
}

KOVA_WASM_ABI const char* kova_str_value_cstr(const kova_str_t* s, char scratch[24]) {
    if (!text_is_inline(s)) return (const char*)s->u.view.ptr;
    size_t len = text_length(s);
    if (len) memcpy(scratch, s->u.sso.buf, len);
    scratch[len] = 0;
    return scratch;
}

KOVA_WASM_ABI const char* kova_str_value_address(const kova_str_t* s) {
    if (!text_is_inline(s)) return (const char*)s->u.view.ptr;
    size_t len = text_length(s);
    if (!len) return "";
    kova_chunk_mgr_t* arena = kova_mem_scoped_arena();
    uint8_t* data = allocate_text(len, &arena);
    if (!data) kova_trap(KOVA_RT_TRAP_TEXT("string address allocation failed"));
    memcpy(data, s->u.sso.buf, len);
    data[len] = 0;
    return (const char*)data;
}

KOVA_WASM_ABI kova_german_bytes_t kova_gbytes_from(const uint8_t* data, size_t len) {
    bool ok;
    kova_german_bytes_t out = copy_text(data, len, kova_mem_scoped_arena(), &ok, false);
    if (!ok) kova_trap(KOVA_RT_TRAP_TEXT("byte value allocation failed"));
    return out;
}

KOVA_WASM_ABI kova_german_bytes_t kova_gbytes_evacuate(kova_german_bytes_t b, kova_chunk_mgr_t* dst_island) {
    return kova_str_evacuate(b, dst_island);
}

KOVA_WASM_ABI size_t kova_gbytes_len(kova_german_bytes_t b) { return kova_str_len(b); }
KOVA_WASM_ABI const uint8_t* kova_gbytes_data(const kova_german_bytes_t* b) { return kova_str_data(b); }

/* Minimal byte/string/buffer primitives for pure-Kova std.json / std.net / std.sql */
KOVA_LEGACY_TEXT_ABI const char* kova_str_concat(const char* a, const char* b) {
    const size_t la = a && *a ? strlen(a) : 0;
    const size_t lb = b && *b ? strlen(b) : 0;
    if (la > SIZE_MAX - lb) kova_trap(KOVA_RT_TRAP_TEXT("out of memory concatenating string"));
    char* out = kova_rt_alloc_cstr(la + lb);
    if (!out) kova_trap(KOVA_RT_TRAP_TEXT("out of memory concatenating string"));
    if (la > 0) memcpy(out, a, la);
    if (lb > 0) memcpy(out + la, b, lb);
    out[la + lb] = '\0';
    return out;
}

KOVA_LEGACY_TEXT_ABI int64_t kova_str_byte_len(const char* s) {
    return s ? (int64_t)strlen(s) : 0;
}

KOVA_LEGACY_TEXT_ABI int64_t kova_str_byte_at(const char* s, int64_t idx) {
    if (!s || idx < 0) return -1;
    size_t n = strlen(s);
    if ((size_t)idx >= n) return -1;
    return (int64_t)(uint8_t)s[idx];
}

KOVA_WASM_ABI int64_t kova_str_byte_at_known(const char* s, int64_t len, int64_t idx) {
    if (!s || len < 0 || idx < 0 || idx >= len) return -1;
    return (int64_t)(uint8_t)s[idx];
}

KOVA_LEGACY_TEXT_ABI const char* kova_str_slice_cstr(const char* s, int64_t start, int64_t end) {
    if (!s || start < 0 || end < start) return "";
    size_t n = strlen(s);
    if ((size_t)start > n) start = (int64_t)n;
    if ((size_t)end > n) end = (int64_t)n;
    size_t len = (size_t)(end - start);
    char* out = kova_rt_alloc_cstr(len);
    if (!out) return "";
    if (len > 0) memcpy(out, s + start, len);
    out[len] = '\0';
    return out;
}

KOVA_LEGACY_TEXT_ABI int64_t kova_str_eq_cstr(const char* a, const char* b) {
    if (!a || !b) return (a == b) ? 1 : 0;
    return strcmp(a, b) == 0 ? 1 : 0;
}

static int64_t kova_buf_create(size_t prefix) {
    void* arena = kova_mem_has_scoped_arena() ? kova_mem_current() : NULL;
    kova_c_strbuf_t* b;
    size_t header_size = prefix + sizeof(*b);
    if (arena) {
        const size_t cap = 512;
        char* storage = kova_mem_scoped_alloc(arena, header_size + cap, 16);
        if (!storage) {
            kova_trap(KOVA_RT_TRAP_TEXT("out of memory creating scoped string buffer"));
            return 0;
        }
        b = (kova_c_strbuf_t*)(storage + prefix);
        *b = (kova_c_strbuf_t){.data = (char*)(b + 1), .cap = cap, .arena = arena};
    } else {
        char* storage = kova_rt_audit_calloc(header_size);
        if (!storage) return 0;
        b = (kova_c_strbuf_t*)(storage + prefix);
        b->cap = 64;
        b->data = kova_rt_audit_malloc(b->cap);
        if (!b->data) {
            kova_rt_audit_free(storage, header_size);
            return 0;
        }
        kova_rt_audit_change_handles(1);
    }
    b->data[0] = '\0';
    return (int64_t)(uintptr_t)b;
}

KOVA_WASM_ABI int64_t kova_buf_new(void) { return kova_buf_create(0); }

KOVA_WASM_ABI int64_t kova_buf_new_with_prefix(int64_t bytes) {
    if (bytes < 0 || bytes % _Alignof(kova_str_t) != 0 ||
        (uint64_t)bytes > SIZE_MAX - sizeof(kova_c_strbuf_t) - 512) return 0;
    return kova_buf_create((size_t)bytes);
}

static bool kova_buf_ensure(kova_c_strbuf_t* b, size_t extra) {
    if (extra < b->cap - b->len) return true;
    if (extra >= SIZE_MAX - b->len) kova_trap(KOVA_RT_TRAP_TEXT("out of memory growing string buffer"));
    size_t need = b->len + extra + 1;
    size_t cap = b->cap;
    while (cap < need) cap = cap > SIZE_MAX / 2 ? need : cap * 2;
    char* data;
    if (b->arena) {
        data = kova_mem_scoped_alloc(b->arena, cap, 16);
        if (!data) kova_trap(KOVA_RT_TRAP_TEXT("out of memory growing string buffer"));
        memcpy(data, b->data, b->len + 1);
    } else {
        /* The void ABI traps on real OOM. An injected failure leaves the
         * buffer intact and is observable through the audit or the _r ABI. */
        if (!kova_rt_audit_allow_alloc()) return false;
        data = realloc(b->data, cap);
        if (!data) kova_trap(KOVA_RT_TRAP_TEXT("out of memory growing string buffer"));
        kova_rt_audit_resize(b->cap, cap);
    }
    b->data = data;
    b->cap = cap;
    return true;
}

KOVA_WASM_ABI void kova_buf_push_byte(int64_t h, int64_t ch) {
    (void)kova_strbuf_push_byte(h, ch);
}

static int64_t kova_buf_append(kova_c_strbuf_t* b, const char* s, size_t n) {
    if (n >= b->cap - b->len) {
        uintptr_t offset = (uintptr_t)s - (uintptr_t)b->data;
        if (!kova_buf_ensure(b, n)) return -1;
        if (offset < b->len) s = b->data + offset;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

KOVA_WASM_ABI void kova_buf_push_span(int64_t h, const uint8_t* s, size_t n) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (b && n) (void)kova_buf_append(b, (const char*)s, n);
}

KOVA_WASM_ABI size_t kova_buf_byte_len(int64_t h) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    return b ? b->len : 0;
}

KOVA_WASM_ABI void kova_buf_push_str(int64_t h, const char* s) {
    (void)kova_strbuf_push_str(h, s);
}

KOVA_WASM_ABI void kova_buf_push_text_slice(int64_t h, const char* text, int64_t start, int64_t end) {
    if (start >= 0 && end > start)
        kova_buf_push_span(h, (const uint8_t*)text + (size_t)start, (size_t)(end - start));
}

KOVA_WASM_ABI int64_t kova_buf_data_address(int64_t h) {
    const kova_c_strbuf_t* b = (const kova_c_strbuf_t*)(intptr_t)h;
    return b ? (int64_t)(uintptr_t)b->data : 0;
}

KOVA_WASM_ABI void kova_buf_reset(int64_t h) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b) return;
    b->len = 0;
    b->data[0] = '\0';
}

KOVA_WASM_ABI int64_t kova_buf_take_text_value(int64_t h) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b) return 0;
    kova_str_t text;
    kova_str_value_copy(&text, (const uint8_t*)b->data, b->len, false);
    /* Leave the empty buffer's terminator ahead of the aligned value. */
    kova_buf_reset(h);
    char* slot = b->data + _Alignof(kova_str_t);
    memcpy(slot, &text, sizeof(text));
    return (int64_t)(uintptr_t)slot;
}

static char json_escape(uint8_t byte) {
    switch (byte) {
        case '"': case '\\': return (char)byte;
        case '\b': return 'b';
        case '\f': return 'f';
        case '\n': return 'n';
        case '\r': return 'r';
        case '\t': return 't';
        default: return 0;
    }
}

static size_t json_plain_prefix(const uint8_t* text, size_t len, bool ascii_only) {
    size_t pos = 0;
#if !defined(KOVA_WASM_MINIMAL)
    const uint64_t ones = UINT64_C(0x0101010101010101);
    const uint64_t high = UINT64_C(0x8080808080808080);
    while (len - pos >= sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, text + pos, sizeof(word));
        const uint64_t quotes = word ^ ('"' * ones);
        const uint64_t escapes = word ^ ('\\' * ones);
        /* Stop if any byte is below 0x20, a quote, or a backslash. */
        const uint64_t stop = ((word - 0x20 * ones) & ~word)
                            | ((quotes - ones) & ~quotes)
                            | ((escapes - ones) & ~escapes);
        if ((stop | (ascii_only ? word : 0)) & high) break;
        pos += sizeof(word);
    }
#endif
    while (pos < len) {
        const uint8_t byte = text[pos];
        if (byte < 0x20 || byte == '"' || byte == '\\' || (ascii_only && byte >= 0x80)) break;
        ++pos;
    }
    return pos;
}

KOVA_WASM_ABI int64_t kova_json_scan_string_run(int64_t address, int64_t size, int64_t pos) {
    if (pos < 0 || size < 0 || (uint64_t)size > SIZE_MAX || (!address && size)) return -2;
    if (pos >= size) return -1;
    const uint8_t* text = (const uint8_t*)(intptr_t)address;
    const size_t count = (size_t)(size - pos);
    const uint8_t* start = text + (size_t)pos;
#if defined(KOVA_WASM_MINIMAL)
    size_t len = json_plain_prefix(start, count, false);
    if (!kova_utf8_validate(start, len)) return -2;
#else
    size_t len = json_plain_prefix(start, count, true);
    if (len < count && start[len] >= 0x80) {
        size_t remaining = json_plain_prefix(start + len, count - len, false);
        if (!kova_utf8_validate(start + len, remaining)) return -2;
        len += remaining;
    }
#endif
    if (len == count) return -1;
    if (start[len] < 0x20) return -2;
    return pos + (int64_t)len;
}

KOVA_WASM_ABI void kova_buf_push_json_quoted(int64_t h, int64_t value_address, bool key) {
    static const char hex[] = "0123456789ABCDEF";
    const kova_str_t* value = (const kova_str_t*)(intptr_t)value_address;
    const uint8_t* text = kova_str_data(value);
    size_t len = text_length(value);
#if defined(KOVA_WASM_MINIMAL)
    /* In the browser runtime, share the existing byte writer to keep the
     * startup module small. The String value is still read in place. */
    kova_buf_push_byte(h, '"');
    for (size_t i = 0; i < len; ++i) {
        const uint8_t byte = text[i];
        const char escaped = json_escape(byte);
        if (escaped || byte < 0x20) {
            kova_buf_push_byte(h, '\\');
            if (!escaped) {
                kova_buf_push_str(h, "u00");
                kova_buf_push_byte(h, hex[byte >> 4]);
                kova_buf_push_byte(h, hex[byte & 15]);
                continue;
            }
        }
        kova_buf_push_byte(h, escaped ? escaped : byte);
    }
    kova_buf_push_byte(h, '"');
    if (key) kova_buf_push_byte(h, ':');
#else
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    size_t plain = json_plain_prefix(text, len, false);

    uint64_t needed = (uint64_t)len + 2 + key;
    for (size_t i = plain; i < len;) {
        needed += json_escape(text[i++]) ? 1 : 5;
        i += json_plain_prefix(text + i, len - i, false);
    }
    if (needed > SIZE_MAX) {
        kova_trap(KOVA_RT_TRAP_TEXT("out of memory escaping JSON string"));
        return;
    }
    if (needed >= b->cap - b->len) {
        uintptr_t offset = (uintptr_t)text - (uintptr_t)b->data;
        if (!kova_buf_ensure(b, (size_t)needed)) return;
        if (offset < b->len) text = (const uint8_t*)b->data + offset;
    }

    char* out = b->data + b->len;
    *out++ = '"';
    if (plain) {
        memcpy(out, text, plain);
        out += plain;
    }
    for (size_t i = plain; i < len;) {
        const uint8_t byte = text[i++];
        const char escaped = json_escape(byte);
        if (escaped) {
            *out++ = '\\';
            *out++ = escaped;
        } else {
            memcpy(out, "\\u00", 4);
            out += 4;
            *out++ = hex[byte >> 4];
            *out++ = hex[byte & 15];
        }
        const size_t run = json_plain_prefix(text + i, len - i, false);
        memcpy(out, text + i, run);
        out += run;
        i += run;
    }
    *out++ = '"';
    if (key) *out++ = ':';
    *out = '\0';
    b->len += (size_t)needed;
#endif
}

KOVA_WASM_ABI void kova_buf_push_i64(int64_t h, int64_t v) {
    (void)kova_strbuf_push_i64(h, v);
}

KOVA_WASM_ABI const char* kova_buf_as_str(int64_t h) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    return (b && b->data) ? b->data : "";
}

#if !defined(KOVA_WASM_MINIMAL)
const char* kova_buf_take_str(int64_t h) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b || !b->data) return "";
    if (!kova_mem_has_scoped_arena() && !kova_rt_audit_allow_alloc()) return "";
    char* out = kova_rt_alloc_cstr(b->len);
    if (!out) return "";
    memcpy(out, b->data, b->len);
    out[b->len] = '\0';
    return out;
}
#endif

KOVA_WASM_ABI void kova_buf_free_with_prefix(int64_t h, int64_t bytes) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b || b->arena) return;
    kova_rt_audit_free(b->data, b->cap);
    kova_rt_audit_free((char*)b - (size_t)bytes, sizeof(*b) + (size_t)bytes);
    kova_rt_audit_change_handles(-1);
}

KOVA_WASM_ABI void kova_buf_free(int64_t h) { kova_buf_free_with_prefix(h, 0); }


KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_byte(int64_t h, int64_t ch) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b) return 0;
    if (!kova_buf_ensure(b, 1)) return -1;
    b->data[b->len++] = (char)(ch & 0xFF);
    b->data[b->len] = '\0';
    return 0;
}

KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_str(int64_t h, const char* s) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    return b && s ? kova_buf_append(b, s, strlen(s)) : 0;
}

KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_i64(int64_t h, int64_t v) {
    kova_c_strbuf_t* b = (kova_c_strbuf_t*)(intptr_t)h;
    if (!b) return 0;
    char digits[20];
    char* end = digits + sizeof(digits);
    char* start = end;
    uint64_t magnitude = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    do {
        *--start = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    if (v < 0) *--start = '-';
    return kova_buf_append(b, start, (size_t)(end - start));
}
