#pragma once
#include "kova/runtime/rt_view_sandbox.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { KOVA_KVIEW_OK = KOVA_VBUDGET_OK, KOVA_KVIEW_NODE_LIMIT = KOVA_VBUDGET_NODE_LIMIT,
KOVA_KVIEW_DEPTH_LIMIT = KOVA_VBUDGET_DEPTH_LIMIT, KOVA_KVIEW_STEP_LIMIT = KOVA_VBUDGET_STEP_LIMIT,
KOVA_KVIEW_EGRESS_DENIED = KOVA_VBUDGET_EGRESS_DENIED, KOVA_KVIEW_INVALID_ARGUMENT, KOVA_KVIEW_PACKAGE_REJECTED, KOVA_KVIEW_MODULE_REJECTED,
KOVA_KVIEW_ARENA_FULL, KOVA_KVIEW_BINDING_ERROR, KOVA_KVIEW_ARITHMETIC_ERROR, KOVA_KVIEW_DUPLICATE_KEY, KOVA_KVIEW_STALE_EVENT,
} KovaKviewStatus; typedef struct { const uint8_t* bytes; uint32_t length; uint32_t count; } KovaKviewSection; typedef struct {
KovaKviewSection strings, styles, fields, callbacks, children, programs; uint8_t mode; } KovaKviewModule;
typedef bool (*KovaKviewVerify)(void* context, const uint8_t* bytes, size_t length, bool sandbox_mode);
KovaKviewStatus kova_kview_prepare_native(KovaKviewModule* out, const uint8_t* bytes, size_t length, KovaKviewVerify verify, void* context);
KovaKviewStatus kova_kview_prepare_package(KovaKviewModule* out, const uint8_t* bytes, size_t length, const KovaViewTrustedRoot* roots,
size_t root_count, KovaKviewVerify verify, void* context, KovaViewPackageStatus* package_status); typedef enum {
KOVA_KVIEW_BOOL = 1, KOVA_KVIEW_I32, KOVA_KVIEW_I64, KOVA_KVIEW_U32, KOVA_KVIEW_U64, KOVA_KVIEW_F32, KOVA_KVIEW_F64, KOVA_KVIEW_STRING,
KOVA_KVIEW_SIGNAL_HANDLE, KOVA_KVIEW_ENUM_TAG, } KovaKviewCodec; typedef enum {
KOVA_KVIEW_VIEW, KOVA_KVIEW_TEXT, KOVA_KVIEW_IMAGE, KOVA_KVIEW_SCROLL,
KOVA_KVIEW_VIRTUAL_LIST, KOVA_KVIEW_INPUT, KOVA_KVIEW_CANVAS, KOVA_KVIEW_OVERLAY, } KovaKviewPrimitive; typedef struct { const char* data;
size_t length; } KovaKviewText; typedef struct { KovaKviewCodec codec; uint64_t bits; KovaKviewText text; } KovaKviewValue; typedef enum {
KOVA_KVIEW_WHEN_SCOPE, KOVA_KVIEW_EACH_SCOPE, KOVA_KVIEW_CHILD_SCOPE, } KovaKviewScopeKind; typedef struct KovaKviewScope {
const struct KovaKviewScope* parent; uint64_t key; uint32_t structural_slot_id; KovaKviewScopeKind kind; } KovaKviewScope; typedef struct {
const KovaKviewScope* scope; uint32_t structural_slot_id; } KovaKviewLocation; typedef enum {
KOVA_KVIEW_EVENT_VOID, KOVA_KVIEW_PURE_MEMO, KOVA_KVIEW_PACKAGE_HOST_FN, } KovaKviewCallbackRole; typedef struct { uint64_t callback_id;
uint64_t signature_id; uint64_t generation; uint32_t event_id; bool sandboxed; } KovaKviewEvent; typedef enum {
KOVA_KVIEW_CREATE_NODE, KOVA_KVIEW_SET_PROP, KOVA_KVIEW_SET_TEXT, KOVA_KVIEW_BIND_EVENT, KOVA_KVIEW_CLOSE_NODE, } KovaKviewOpKind;
typedef struct { KovaKviewLocation location; KovaKviewOpKind kind; uint16_t property_id; uint8_t primitive; uint8_t dirty_tier;
uint8_t boundary_flags; union { KovaKviewValue value; KovaKviewEvent event; } data; } KovaKviewOp; typedef struct {
const KovaKviewModule* module; const void* owner; size_t owner_size; uint64_t owner_type_id; } KovaKviewBinding;
typedef bool (*KovaKviewInvoke)(void* context, KovaKviewLocation location, const KovaKviewValue* args, size_t arg_count,
KovaKviewValue* result); typedef struct { const KovaKviewCodec* parameters; size_t parameter_count; KovaKviewCodec result_codec;
bool package_callable; KovaKviewInvoke invoke; } KovaKviewCallback; typedef struct { void* context; uint64_t generation;
uint8_t platform_mask; bool (*read_slot)(void*, KovaKviewLocation, uint64_t owner_type_id, uint32_t field_id,
KovaKviewCodec codec, KovaKviewValue*); bool (*read_signal)(void*, KovaKviewLocation, uint64_t owner_type_id, uint32_t field_id,
uint64_t handle, KovaKviewValue*); bool (*resolve_callback)(void*, uint64_t callback_id, uint64_t signature_id,
KovaKviewCallbackRole, KovaKviewCallback*); bool (*resolve_child)(void*, KovaKviewLocation, uint64_t child_view_id,
uint64_t bmeta_contract_hash, KovaKviewBinding*); bool (*each_key)(void*, KovaKviewLocation, uint32_t ordinal, uint64_t* key);
bool (*is_url_property)(void*, KovaKviewPrimitive, uint16_t property_id); } KovaKviewHost; typedef struct { uint32_t nodes_emitted;
uint64_t steps_executed; size_t arena_bytes_used; size_t heap_allocs; } KovaKviewStats; typedef struct { const KovaKviewOp* ops;
size_t op_count; KovaKviewStats stats; } KovaKviewFrame;
KovaKviewStatus kova_kview_execute(const KovaKviewBinding* binding, const KovaKviewHost* host,
KovaViewBudget* budget, void* arena, size_t arena_size, KovaKviewFrame* out); typedef struct { uint32_t expr_offset; uint32_t end_offset;
uint32_t structural_slot_id; uint8_t primitive; uint8_t node_dirty_tier; uint8_t boundary_flags; uint8_t reserved; } KovaKviewReactiveSite;
typedef struct { const KovaKviewModule* module; const KovaKviewReactiveSite* sites; uint32_t site_count; const uint32_t* signal_offsets;
const uint32_t* site_indices; const uint8_t* structural_fields; const uint32_t* string_offsets; uint32_t field_count; bool has_child_views;
} KovaKviewReactiveIndex; KovaKviewStatus kova_kview_build_index(const KovaKviewModule* module, void* storage, size_t storage_size,
KovaKviewReactiveIndex* out, size_t* out_required_bytes); KovaKviewStatus kova_kview_execute_dirty(const KovaKviewBinding* binding,
const KovaKviewReactiveIndex* index, const KovaKviewHost* host, const uint32_t* dirty_field_indices, size_t dirty_count,
KovaViewBudget* budget, void* arena, size_t arena_size, KovaKviewFrame* out, bool* out_full_frame);
KovaKviewStatus kova_kview_dispatch_event(const KovaKviewHost* host, KovaViewBudget* budget, const KovaKviewOp* event,
const KovaKviewValue* args, size_t arg_count);
#ifdef __cplusplus
}
#endif
