#pragma once

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    void* arena;
} kova_c_strbuf_t;

#if defined(KOVA_WASM_MINIMAL)
#define KOVA_STRBUF_INTERNAL static
#else
#define KOVA_STRBUF_INTERNAL
#endif

KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_byte(int64_t h, int64_t ch);
KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_str(int64_t h, const char* s);
KOVA_STRBUF_INTERNAL int64_t kova_strbuf_push_i64(int64_t h, int64_t v);
