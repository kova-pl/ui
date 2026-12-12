#pragma once
#include <stdint.h>
enum { KOVA_MOUNT_MAGIC = 0x31424d4b, KOVA_MOUNT_VERSION = 1, KOVA_MOUNT_CREATE_NODE = 0, KOVA_MOUNT_REMOVE_NODE = 1,
KOVA_MOUNT_MOVE_NODE = 2, KOVA_MOUNT_SET_COMPOSITE = 3, KOVA_MOUNT_SET_PAINT = 4, KOVA_MOUNT_SET_BOUNDS = 5, KOVA_MOUNT_SET_TEXT = 6,
KOVA_MOUNT_SET_REPAINT_LAYER = 7, KOVA_MOUNT_SET_NAME = 8, KOVA_MOUNT_SET_TEXT_SPANS = 9 };
enum { KOVA_MOUNT_SCROLL_X_CHANGED = 1 << 0, KOVA_MOUNT_SCROLL_Y_CHANGED = 1 << 1, KOVA_MOUNT_HAS_SCROLL_FLAGS = 1 << 2 };
typedef struct KovaMountBatchHeader { uint32_t magic; uint16_t version, reserved; uint32_t byte_size, op_count; } KovaMountBatchHeader;
typedef struct KovaMountString { uint32_t end_offset, length; } KovaMountString;
typedef struct KovaUiRect { float x, y, w, h;
#ifdef __cplusplus
bool operator==(const KovaUiRect&) const = default;
#endif
} KovaUiRect;
typedef struct KovaMountPlacement { uint32_t parent, before; } KovaMountPlacement;
typedef struct KovaMountCreate { KovaMountPlacement placement; uint32_t structural_slot_id; uint8_t primitive, role, boundary_flags, heading_level;
KovaMountString name, role_description; } KovaMountCreate;
typedef struct KovaMountComposite { float a, b, c, d, tx, ty, opacity, scroll_x, scroll_y;
#ifdef __cplusplus
bool operator==(const KovaMountComposite&) const = default;
#endif
} KovaMountComposite;
typedef struct KovaMountPaint { uint32_t bg, color, border_color, shadow, backdrop; float radius;
#ifdef __cplusplus
bool operator==(const KovaMountPaint&) const = default;
#endif
} KovaMountPaint;
typedef struct KovaMountBounds { KovaUiRect rect; float border_width; uint32_t paint_order; } KovaMountBounds;
typedef struct KovaMountText { KovaMountString text; uint32_t font_token; float font_size; uint32_t prepared_index;
float origin_x, origin_y; uint32_t tabular_nums; } KovaMountText;
typedef struct KovaMountTextSpanRun { uint32_t byte_begin, byte_end, color, bg, flags;
#ifdef __cplusplus
bool operator==(const KovaMountTextSpanRun&) const noexcept = default;
#endif
} KovaMountTextSpanRun;
typedef struct KovaMountTextSpans { uint32_t end_offset, count; } KovaMountTextSpans;
typedef struct KovaMountOp { uint8_t opcode, reserved[3]; uint32_t node_id; union { KovaMountPlacement move; KovaMountCreate create;
KovaMountComposite composite; KovaMountPaint paint; KovaMountBounds bounds; KovaMountText text; KovaMountString name;
KovaMountTextSpans text_spans; uint32_t repaint_layer; uint8_t bytes[36]; } payload; } KovaMountOp;
