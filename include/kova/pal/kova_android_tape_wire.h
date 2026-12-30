#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Kova Android RenderTape Wire Contract (KRT1 + KAI1) — Frozen v1
 *
 * Pure C11 / C++20 header with zero STL or Android SDK dependencies.
 * All integers and IEEE-754 f32 values are little-endian.
 * Colors are straight packed 0xRRGGBBAA (Kotlin ARGB = ((c & 0xFF) << 24) | (c >> 8)).
 * Coordinates are logical dp (scaled by frame header `density` on Android Canvas).
 *
 * KRT1 Frame Layout:
 *   [0..31]                32-byte frame header
 *   [32..32+payload_bytes) `op_count` variable-length commands
 *
 * KRT1 Command Layout:
 *   [0] u8  op
 *   [1] u8  flags
 *   [2] u16 payload_len (bytes after this 4-byte command header)
 *   [4..4+payload_len) opcode payload
 *
 * KAI1 Input Packet Layout:
 *   [0..39]             40-byte fixed input header
 *   [40..40+utf8_len)   trailing UTF-8 bytes (0..256, used by IME_COMMIT/IME_PREEDIT)
 */

#define KOVA_KRT1_MAGIC 0x3154524Bu /* "KRT1" in little-endian */
#define KOVA_KRT1_VERSION 1u
#define KOVA_KRT1_HEADER_SIZE 32u
#define KOVA_KRT1_CMD_HEADER_SIZE 4u

#define KOVA_KAI1_MAGIC 0x3149414Bu /* "KAI1" in little-endian */
#define KOVA_KAI1_HEADER_SIZE 40u
#define KOVA_KAI1_MAX_UTF8_LEN 256u

/* Frame header flags (u16 at offset 6) */
enum {
    KOVA_KRT_FLAG_DARK_MODE    = 1u << 0,
    KOVA_KRT_FLAG_DIRTY_RECT   = 1u << 1,
    KOVA_KRT_FLAG_EDGE_TO_EDGE = 1u << 2,
};

/* KRT1 opcodes (u8 at command offset 0) */
enum {
    KOVA_KRT_OP_SAVE                = 0x01u, /* payload: 0 */
    KOVA_KRT_OP_RESTORE             = 0x02u, /* payload: 0 */
    KOVA_KRT_OP_TRANSLATE           = 0x03u, /* payload: 8  (f32 dx, dy) */
    KOVA_KRT_OP_SCALE               = 0x04u, /* payload: 8  (f32 sx, sy) */
    KOVA_KRT_OP_ROTATE              = 0x05u, /* payload: 4  (f32 radians) */
    KOVA_KRT_OP_CLIP_RECT           = 0x06u, /* payload: 16 (f32 x, y, w, h) */
    KOVA_KRT_OP_CLIP_RRECT          = 0x07u, /* payload: 20 (f32 x, y, w, h, radius) */
    KOVA_KRT_OP_DRAW_RECT           = 0x08u, /* payload: 24 (f32 x, y, w, h; u32 rgba; f32 stroke_w) */
    KOVA_KRT_OP_DRAW_RRECT          = 0x09u, /* payload: 28 (f32 x, y, w, h, radius; u32 rgba; f32 stroke_w) */
    KOVA_KRT_OP_DRAW_CIRCLE         = 0x0Au, /* payload: 20 (f32 cx, cy, r; u32 rgba; f32 stroke_w) */
    KOVA_KRT_OP_DRAW_LINE           = 0x0Bu, /* payload: 24 (f32 x0, y0, x1, y1; u32 rgba; f32 stroke_w) */
    KOVA_KRT_OP_DRAW_SHADOW         = 0x0Cu, /* payload: 36 (f32 x, y, w, h, radius, dx, dy, blur_sigma; u32 rgba) */
    KOVA_KRT_OP_DRAW_GRADIENT_RRECT = 0x0Du, /* payload: 44 (f32 x, y, w, h, radius, x0, y0, x1, y1; u32 rgba0, rgba1) */
    KOVA_KRT_OP_DRAW_TEXT           = 0x0Eu, /* payload: 24 + utf8_len */
    KOVA_KRT_OP_DRAW_IMAGE          = 0x0Fu, /* payload: 32 (u64 image_id; f32 x, y, w, h, radius, opacity) */
    KOVA_KRT_OP_BACKDROP_BLUR       = 0x10u, /* payload: 28 (f32 x, y, w, h, radius, blur_sigma; u32 tint_rgba) */
    KOVA_KRT_OP_DRAW_PATH           = 0x11u, /* payload: 12 + nv + nf * 4 */
    KOVA_KRT_OP_PUSH_ALPHA          = 0x12u, /* payload: 4  (f32 alpha) */
    KOVA_KRT_OP_POP_ALPHA           = 0x13u, /* payload: 0 */
};

/* Per-command flag bits */
enum {
    /* DRAW_RECT, DRAW_RRECT, DRAW_CIRCLE, DRAW_PATH */
    KOVA_KRT_SHAPE_FLAG_STROKE   = 1u << 0,
    /* DRAW_PATH */
    KOVA_KRT_PATH_FLAG_EVEN_ODD  = 1u << 1,
    /* DRAW_GRADIENT_RRECT */
    KOVA_KRT_GRAD_FLAG_RADIAL    = 1u << 0,
    /* DRAW_TEXT */
    KOVA_KRT_TEXT_FLAG_ITALIC     = 1u << 0,
    KOVA_KRT_TEXT_FLAG_MONO       = 1u << 1,
    KOVA_KRT_TEXT_FLAG_TNUM       = 1u << 2,
    KOVA_KRT_TEXT_FLAG_ELLIPSIZE  = 1u << 3,
    KOVA_KRT_TEXT_FLAG_TOP_LEFT_Y = 1u << 4,
    /* DRAW_IMAGE fit mode (bits 0..1) */
    KOVA_KRT_IMAGE_FIT_MASK      = 0x03u,
    KOVA_KRT_IMAGE_FIT_COVER     = 0u,
    KOVA_KRT_IMAGE_FIT_CONTAIN   = 1u,
    KOVA_KRT_IMAGE_FIT_FILL      = 2u,
};

/* DRAW_PATH verbs */
enum {
    KOVA_KRT_VERB_MOVE  = 0u, /* 2 floats: x, y */
    KOVA_KRT_VERB_LINE  = 1u, /* 2 floats: x, y */
    KOVA_KRT_VERB_QUAD  = 2u, /* 4 floats: cx, cy, x, y */
    KOVA_KRT_VERB_CUBIC = 3u, /* 6 floats: c1x, c1y, c2x, c2y, x, y */
    KOVA_KRT_VERB_CLOSE = 4u, /* 0 floats */
};

/* KAI1 input event kinds (u16 at offset 4) */
enum {
    KOVA_KAI_TOUCH_DOWN   = 1u,
    KOVA_KAI_TOUCH_MOVE   = 2u,
    KOVA_KAI_TOUCH_UP     = 3u,
    KOVA_KAI_TOUCH_CANCEL = 4u,
    KOVA_KAI_RESIZE       = 5u,
    KOVA_KAI_INSETS       = 6u,
    KOVA_KAI_IME_COMMIT   = 7u,
    KOVA_KAI_IME_PREEDIT  = 8u,
    KOVA_KAI_IME_STATE    = 9u,
    KOVA_KAI_BACK_GESTURE = 10u,
    KOVA_KAI_LIFECYCLE    = 11u,
    KOVA_KAI_KEY          = 12u,
};

/* KAI1 back gesture phases (arg0 when kind == KOVA_KAI_BACK_GESTURE) */
enum {
    KOVA_KAI_BACK_START  = 0,
    KOVA_KAI_BACK_PROG   = 1,
    KOVA_KAI_BACK_COMMIT = 2,
    KOVA_KAI_BACK_CANCEL = 3,
};

/* KAI1 back gesture edges (arg1 when kind == KOVA_KAI_BACK_GESTURE) */
enum {
    KOVA_KAI_BACK_EDGE_LEFT  = 0,
    KOVA_KAI_BACK_EDGE_RIGHT = 1,
};

/* KAI1 lifecycle codes (arg0 when kind == KOVA_KAI_LIFECYCLE) */
enum {
    KOVA_KAI_LIFE_RESUME    = 0,
    KOVA_KAI_LIFE_PAUSE     = 1,
    KOVA_KAI_LIFE_LOW_MEM   = 2,
    KOVA_KAI_LIFE_SURF_LOST = 3,
    KOVA_KAI_LIFE_DARK      = 4,
    KOVA_KAI_LIFE_LIGHT     = 5,
};

/* Validation status codes */
typedef enum kova_krt1_status {
    KOVA_KRT1_OK                = 0,
    KOVA_KRT1_ERR_NULL          = 1,
    KOVA_KRT1_ERR_TRUNCATED     = 2,
    KOVA_KRT1_ERR_BAD_MAGIC     = 3,
    KOVA_KRT1_ERR_BAD_VERSION   = 4,
    KOVA_KRT1_ERR_BAD_HEADER    = 5,
    KOVA_KRT1_ERR_SIZE_MISMATCH = 6,
    KOVA_KRT1_ERR_UNKNOWN_OP    = 7,
    KOVA_KRT1_ERR_BAD_PAYLOAD   = 8,
    KOVA_KRT1_ERR_BAD_PATH      = 9,
    KOVA_KRT1_ERR_BAD_FLAGS     = 10,
} kova_krt1_status_t;

typedef struct kova_krt1_header {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t op_count;
    uint32_t payload_bytes;
    float    viewport_w_dp;
    float    viewport_h_dp;
    float    density;
    uint32_t clear_rgba;
} kova_krt1_header_t;

typedef struct kova_krt1_cmd_view {
    uint8_t        op;
    uint8_t        flags;
    uint16_t       payload_len;
    const uint8_t* payload;
} kova_krt1_cmd_view_t;

typedef struct kova_kai1_packet {
    uint32_t magic;
    uint16_t kind;
    uint16_t utf8_len;
    int32_t  arg0;
    int32_t  arg1;
    uint64_t timestamp_ms;
    float    a;
    float    b;
    float    c;
    float    d;
} kova_kai1_packet_t;

/* Packed-safe little-endian helpers (no unaligned pointer casts). */
static inline uint16_t kova_wire_read_u16_le(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static inline uint32_t kova_wire_read_u32_le(const uint8_t* p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8u)
         | ((uint32_t)p[2] << 16u)
         | ((uint32_t)p[3] << 24u);
}

static inline int32_t kova_wire_read_i32_le(const uint8_t* p) {
    uint32_t u = kova_wire_read_u32_le(p);
    int32_t v = 0;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static inline uint64_t kova_wire_read_u64_le(const uint8_t* p) {
    return (uint64_t)p[0]
         | ((uint64_t)p[1] << 8u)
         | ((uint64_t)p[2] << 16u)
         | ((uint64_t)p[3] << 24u)
         | ((uint64_t)p[4] << 32u)
         | ((uint64_t)p[5] << 40u)
         | ((uint64_t)p[6] << 48u)
         | ((uint64_t)p[7] << 56u);
}

static inline float kova_wire_read_f32_le(const uint8_t* p) {
    uint32_t u = kova_wire_read_u32_le(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline void kova_wire_write_u16_le(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static inline void kova_wire_write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static inline void kova_wire_write_i32_le(uint8_t* p, int32_t v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    kova_wire_write_u32_le(p, u);
}

static inline void kova_wire_write_u64_le(uint8_t* p, uint64_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
    p[4] = (uint8_t)((v >> 32u) & 0xFFu);
    p[5] = (uint8_t)((v >> 40u) & 0xFFu);
    p[6] = (uint8_t)((v >> 48u) & 0xFFu);
    p[7] = (uint8_t)((v >> 56u) & 0xFFu);
}

static inline void kova_wire_write_f32_le(uint8_t* p, float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    kova_wire_write_u32_le(p, u);
}

static inline bool kova_wire_f32_is_finite(float f) {
    uint32_t bits = 0;
    memcpy(&bits, &f, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

/* Convert straight 0xRRGGBBAA to Android ARGB 0xAARRGGBB. */
static inline uint32_t kova_krt1_rgba_to_argb(uint32_t rgba) {
    return ((rgba & 0xFFu) << 24u) | (rgba >> 8u);
}

static inline bool kova_krt1_read_header(const uint8_t* buf, size_t len, kova_krt1_header_t* out_hdr) {
    if (buf == NULL || out_hdr == NULL || len < KOVA_KRT1_HEADER_SIZE) {
        return false;
    }
    out_hdr->magic         = kova_wire_read_u32_le(buf + 0u);
    out_hdr->version       = kova_wire_read_u16_le(buf + 4u);
    out_hdr->flags         = kova_wire_read_u16_le(buf + 6u);
    out_hdr->op_count      = kova_wire_read_u32_le(buf + 8u);
    out_hdr->payload_bytes = kova_wire_read_u32_le(buf + 12u);
    out_hdr->viewport_w_dp = kova_wire_read_f32_le(buf + 16u);
    out_hdr->viewport_h_dp = kova_wire_read_f32_le(buf + 20u);
    out_hdr->density       = kova_wire_read_f32_le(buf + 24u);
    out_hdr->clear_rgba    = kova_wire_read_u32_le(buf + 28u);
    return true;
}

static inline void kova_krt1_write_header(uint8_t* dst, const kova_krt1_header_t* hdr) {
    kova_wire_write_u32_le(dst + 0u,  hdr->magic);
    kova_wire_write_u16_le(dst + 4u,  hdr->version);
    kova_wire_write_u16_le(dst + 6u,  hdr->flags);
    kova_wire_write_u32_le(dst + 8u,  hdr->op_count);
    kova_wire_write_u32_le(dst + 12u, hdr->payload_bytes);
    kova_wire_write_f32_le(dst + 16u, hdr->viewport_w_dp);
    kova_wire_write_f32_le(dst + 20u, hdr->viewport_h_dp);
    kova_wire_write_f32_le(dst + 24u, hdr->density);
    kova_wire_write_u32_le(dst + 28u, hdr->clear_rgba);
}

static inline bool kova_krt1_read_cmd(const uint8_t* buf, size_t total_len, size_t* io_cursor,
                                      kova_krt1_cmd_view_t* out_cmd) {
    if (buf == NULL || io_cursor == NULL || out_cmd == NULL) {
        return false;
    }
    size_t cursor = *io_cursor;
    if (cursor > total_len || (total_len - cursor) < KOVA_KRT1_CMD_HEADER_SIZE) {
        return false;
    }
    uint8_t op = buf[cursor + 0u];
    uint8_t flags = buf[cursor + 1u];
    uint16_t payload_len = kova_wire_read_u16_le(buf + cursor + 2u);
    size_t body_off = cursor + KOVA_KRT1_CMD_HEADER_SIZE;
    if ((size_t)payload_len > (total_len - body_off)) {
        return false;
    }
    out_cmd->op = op;
    out_cmd->flags = flags;
    out_cmd->payload_len = payload_len;
    out_cmd->payload = buf + body_off;
    *io_cursor = body_off + (size_t)payload_len;
    return true;
}

static inline kova_krt1_status_t kova_krt1_validate_path_payload(const uint8_t* payload,
                                                                 uint16_t payload_len) {
    if (payload_len < 12u) {
        return KOVA_KRT1_ERR_BAD_PAYLOAD;
    }
    uint16_t nv = kova_wire_read_u16_le(payload + 8u);
    uint16_t nf = kova_wire_read_u16_le(payload + 10u);
    uint32_t expected = 12u + (uint32_t)nv + (uint32_t)nf * 4u;
    if ((uint32_t)payload_len != expected) {
        return KOVA_KRT1_ERR_BAD_PAYLOAD;
    }
    uint32_t required_floats = 0u;
    const uint8_t* verbs = payload + 12u;
    for (uint16_t i = 0u; i < nv; ++i) {
        switch (verbs[i]) {
            case KOVA_KRT_VERB_MOVE:
            case KOVA_KRT_VERB_LINE:
                required_floats += 2u;
                break;
            case KOVA_KRT_VERB_QUAD:
                required_floats += 4u;
                break;
            case KOVA_KRT_VERB_CUBIC:
                required_floats += 6u;
                break;
            case KOVA_KRT_VERB_CLOSE:
                break;
            default:
                return KOVA_KRT1_ERR_BAD_PATH;
        }
    }
    if (required_floats != (uint32_t)nf) {
        return KOVA_KRT1_ERR_BAD_PATH;
    }
    return KOVA_KRT1_OK;
}

static inline kova_krt1_status_t kova_krt1_validate_cmd(const kova_krt1_cmd_view_t* cmd) {
    switch (cmd->op) {
        case KOVA_KRT_OP_SAVE:
        case KOVA_KRT_OP_RESTORE:
        case KOVA_KRT_OP_POP_ALPHA:
            return (cmd->payload_len == 0u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_ROTATE:
        case KOVA_KRT_OP_PUSH_ALPHA:
            return (cmd->payload_len == 4u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_TRANSLATE:
        case KOVA_KRT_OP_SCALE:
            return (cmd->payload_len == 8u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_CLIP_RECT:
            return (cmd->payload_len == 16u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_CLIP_RRECT:
        case KOVA_KRT_OP_DRAW_CIRCLE:
            return (cmd->payload_len == 20u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_DRAW_RECT:
        case KOVA_KRT_OP_DRAW_LINE:
            return (cmd->payload_len == 24u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_DRAW_RRECT:
        case KOVA_KRT_OP_BACKDROP_BLUR:
            return (cmd->payload_len == 28u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_DRAW_IMAGE:
            if (cmd->payload_len != 32u) {
                return KOVA_KRT1_ERR_BAD_PAYLOAD;
            }
            if ((uint32_t)(cmd->flags & KOVA_KRT_IMAGE_FIT_MASK) > KOVA_KRT_IMAGE_FIT_FILL) {
                return KOVA_KRT1_ERR_BAD_FLAGS;
            }
            return KOVA_KRT1_OK;
        case KOVA_KRT_OP_DRAW_SHADOW:
            return (cmd->payload_len == 36u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_DRAW_GRADIENT_RRECT:
            return (cmd->payload_len == 44u) ? KOVA_KRT1_OK : KOVA_KRT1_ERR_BAD_PAYLOAD;
        case KOVA_KRT_OP_DRAW_TEXT: {
            if (cmd->payload_len < 24u) {
                return KOVA_KRT1_ERR_BAD_PAYLOAD;
            }
            uint16_t utf8_len = kova_wire_read_u16_le(cmd->payload + 22u);
            if ((uint32_t)cmd->payload_len != (24u + (uint32_t)utf8_len)) {
                return KOVA_KRT1_ERR_BAD_PAYLOAD;
            }
            return KOVA_KRT1_OK;
        }
        case KOVA_KRT_OP_DRAW_PATH:
            return kova_krt1_validate_path_payload(cmd->payload, cmd->payload_len);
        default:
            return KOVA_KRT1_ERR_UNKNOWN_OP;
    }
}

/* Detailed validator returning exact status code. */
static inline kova_krt1_status_t kova_krt1_validate_ex(const uint8_t* buf, size_t len,
                                                       uint32_t* out_ops) {
    if (buf == NULL) {
        return KOVA_KRT1_ERR_NULL;
    }
    if (len < KOVA_KRT1_HEADER_SIZE) {
        return KOVA_KRT1_ERR_TRUNCATED;
    }
    kova_krt1_header_t hdr;
    (void)kova_krt1_read_header(buf, len, &hdr);
    if (hdr.magic != KOVA_KRT1_MAGIC) {
        return KOVA_KRT1_ERR_BAD_MAGIC;
    }
    if (hdr.version != KOVA_KRT1_VERSION) {
        return KOVA_KRT1_ERR_BAD_VERSION;
    }
    if (!kova_wire_f32_is_finite(hdr.viewport_w_dp) || hdr.viewport_w_dp < 0.0f ||
        !kova_wire_f32_is_finite(hdr.viewport_h_dp) || hdr.viewport_h_dp < 0.0f ||
        !kova_wire_f32_is_finite(hdr.density) || hdr.density <= 0.0f) {
        return KOVA_KRT1_ERR_BAD_HEADER;
    }
    size_t avail_payload = len - KOVA_KRT1_HEADER_SIZE;
    if ((size_t)hdr.payload_bytes > avail_payload) {
        return KOVA_KRT1_ERR_TRUNCATED;
    }
    if ((size_t)hdr.payload_bytes != avail_payload) {
        return KOVA_KRT1_ERR_SIZE_MISMATCH;
    }
    size_t total = KOVA_KRT1_HEADER_SIZE + (size_t)hdr.payload_bytes;
    size_t cursor = KOVA_KRT1_HEADER_SIZE;
    for (uint32_t i = 0u; i < hdr.op_count; ++i) {
        kova_krt1_cmd_view_t cmd;
        if (!kova_krt1_read_cmd(buf, total, &cursor, &cmd)) {
            return KOVA_KRT1_ERR_TRUNCATED;
        }
        kova_krt1_status_t st = kova_krt1_validate_cmd(&cmd);
        if (st != KOVA_KRT1_OK) {
            return st;
        }
    }
    if (cursor != total) {
        return KOVA_KRT1_ERR_SIZE_MISMATCH;
    }
    if (out_ops != NULL) {
        *out_ops = hdr.op_count;
    }
    return KOVA_KRT1_OK;
}

/* Strict bounds-checked KRT1 frame validator (spec signature). */
static inline bool kova_krt1_validate(const uint8_t* buf, size_t len, uint32_t* out_ops) {
    return kova_krt1_validate_ex(buf, len, out_ops) == KOVA_KRT1_OK;
}

static inline bool kova_kai1_read(const uint8_t* buf, size_t len, kova_kai1_packet_t* out_pkt,
                                  const uint8_t** out_utf8) {
    if (buf == NULL || out_pkt == NULL || len < KOVA_KAI1_HEADER_SIZE) {
        return false;
    }
    uint32_t magic = kova_wire_read_u32_le(buf + 0u);
    uint16_t kind = kova_wire_read_u16_le(buf + 4u);
    uint16_t utf8_len = kova_wire_read_u16_le(buf + 6u);
    if (magic != KOVA_KAI1_MAGIC) {
        return false;
    }
    if (kind < KOVA_KAI_TOUCH_DOWN || kind > KOVA_KAI_KEY) {
        return false;
    }
    if (utf8_len > KOVA_KAI1_MAX_UTF8_LEN) {
        return false;
    }
    if ((size_t)utf8_len != (len - KOVA_KAI1_HEADER_SIZE)) {
        return false;
    }
    out_pkt->magic        = magic;
    out_pkt->kind         = kind;
    out_pkt->utf8_len     = utf8_len;
    out_pkt->arg0         = kova_wire_read_i32_le(buf + 8u);
    out_pkt->arg1         = kova_wire_read_i32_le(buf + 12u);
    out_pkt->timestamp_ms = kova_wire_read_u64_le(buf + 16u);
    out_pkt->a            = kova_wire_read_f32_le(buf + 24u);
    out_pkt->b            = kova_wire_read_f32_le(buf + 28u);
    out_pkt->c            = kova_wire_read_f32_le(buf + 32u);
    out_pkt->d            = kova_wire_read_f32_le(buf + 36u);
    if (out_utf8 != NULL) {
        *out_utf8 = (utf8_len > 0u) ? (buf + KOVA_KAI1_HEADER_SIZE) : NULL;
    }
    return true;
}

static inline bool kova_kai1_write(uint8_t* dst, size_t cap, const kova_kai1_packet_t* pkt,
                                   const uint8_t* utf8) {
    if (dst == NULL || pkt == NULL) {
        return false;
    }
    if (pkt->kind < KOVA_KAI_TOUCH_DOWN || pkt->kind > KOVA_KAI_KEY) {
        return false;
    }
    if (pkt->utf8_len > KOVA_KAI1_MAX_UTF8_LEN) {
        return false;
    }
    size_t needed = KOVA_KAI1_HEADER_SIZE + (size_t)pkt->utf8_len;
    if (cap < needed) {
        return false;
    }
    if (pkt->utf8_len > 0u && utf8 == NULL) {
        return false;
    }
    kova_wire_write_u32_le(dst + 0u,  KOVA_KAI1_MAGIC);
    kova_wire_write_u16_le(dst + 4u,  pkt->kind);
    kova_wire_write_u16_le(dst + 6u,  pkt->utf8_len);
    kova_wire_write_i32_le(dst + 8u,  pkt->arg0);
    kova_wire_write_i32_le(dst + 12u, pkt->arg1);
    kova_wire_write_u64_le(dst + 16u, pkt->timestamp_ms);
    kova_wire_write_f32_le(dst + 24u, pkt->a);
    kova_wire_write_f32_le(dst + 28u, pkt->b);
    kova_wire_write_f32_le(dst + 32u, pkt->c);
    kova_wire_write_f32_le(dst + 36u, pkt->d);
    if (pkt->utf8_len > 0u) {
        memcpy(dst + KOVA_KAI1_HEADER_SIZE, utf8, (size_t)pkt->utf8_len);
    }
    return true;
}

#ifdef __cplusplus
}
#endif
