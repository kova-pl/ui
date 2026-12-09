#pragma once

#include "kova/runtime/rt_view_sandbox.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    KOVA_KVIEW_OK = KOVA_VBUDGET_OK,
    KOVA_KVIEW_NODE_LIMIT = KOVA_VBUDGET_NODE_LIMIT,
    KOVA_KVIEW_DEPTH_LIMIT = KOVA_VBUDGET_DEPTH_LIMIT,
    KOVA_KVIEW_STEP_LIMIT = KOVA_VBUDGET_STEP_LIMIT,
    KOVA_KVIEW_EGRESS_DENIED = KOVA_VBUDGET_EGRESS_DENIED,
    KOVA_KVIEW_INVALID_ARGUMENT,
    KOVA_KVIEW_PACKAGE_REJECTED,
    KOVA_KVIEW_MODULE_REJECTED,
    KOVA_KVIEW_ARENA_FULL,
    KOVA_KVIEW_BINDING_ERROR,
    KOVA_KVIEW_ARITHMETIC_ERROR,
    KOVA_KVIEW_DUPLICATE_KEY,
    KOVA_KVIEW_STALE_EVENT,
} KovaKviewStatus;

typedef struct {
    const uint8_t* bytes;
    uint32_t length;
    uint32_t count;
} KovaKviewSection;

/* Host-owned handle. Initialize only through a prepare function and keep
 * the handle and its backing bytes immutable and alive during execution. */
typedef struct {
    KovaKviewSection strings, styles, fields, callbacks, children, programs;
    uint8_t mode;
} KovaKviewModule;

/* Trusted host hook. Return true only after verify_kview_module succeeds
 * on this exact span, using sandbox_mode and the host's .bmeta registry.
 * Verification happens at load time. A failed prepare clears out. */
typedef bool (*KovaKviewVerify)(void* context, const uint8_t* bytes, size_t length,
                               bool sandbox_mode);

KovaKviewStatus kova_kview_prepare_native(KovaKviewModule* out, const uint8_t* bytes,
                                        size_t length, KovaKviewVerify verify, void* context);

/* The signature check precedes the bytecode verifier. package_status is
 * optional and reports the envelope verification result. */
KovaKviewStatus kova_kview_prepare_package(KovaKviewModule* out, const uint8_t* bytes,
                                         size_t length, const KovaViewTrustedRoot* roots,
                                         size_t root_count, KovaKviewVerify verify, void* context,
                                         KovaViewPackageStatus* package_status);

typedef enum {
    KOVA_KVIEW_BOOL = 1, KOVA_KVIEW_I32, KOVA_KVIEW_I64, KOVA_KVIEW_U32,
    KOVA_KVIEW_U64, KOVA_KVIEW_F32, KOVA_KVIEW_F64, KOVA_KVIEW_STRING,
    KOVA_KVIEW_SIGNAL_HANDLE, KOVA_KVIEW_ENUM_TAG,
} KovaKviewCodec;

typedef enum {
    KOVA_KVIEW_VIEW, KOVA_KVIEW_TEXT, KOVA_KVIEW_IMAGE, KOVA_KVIEW_SCROLL,
    KOVA_KVIEW_VIRTUAL_LIST, KOVA_KVIEW_INPUT, KOVA_KVIEW_CANVAS, KOVA_KVIEW_OVERLAY,
} KovaKviewPrimitive;

typedef struct {
    const char* data;
    size_t length;
} KovaKviewText;

/* Scalars carry their exact low bits. A string carries a byte span. */
typedef struct {
    KovaKviewCodec codec;
    uint64_t bits;
    KovaKviewText text;
} KovaKviewValue;

typedef enum {
    KOVA_KVIEW_WHEN_SCOPE, KOVA_KVIEW_EACH_SCOPE, KOVA_KVIEW_CHILD_SCOPE,
} KovaKviewScopeKind;

/* Stable identity compares the chain by value, from the outermost scope
 * through the local structural slot. Scope pointers are frame-local. */
typedef struct KovaKviewScope {
    const struct KovaKviewScope* parent;
    uint64_t key;
    uint32_t structural_slot_id;
    KovaKviewScopeKind kind;
} KovaKviewScope;

typedef struct {
    const KovaKviewScope* scope;
    uint32_t structural_slot_id;
} KovaKviewLocation;

typedef enum {
    KOVA_KVIEW_EVENT_VOID, KOVA_KVIEW_PURE_MEMO, KOVA_KVIEW_PACKAGE_HOST_FN,
} KovaKviewCallbackRole;

typedef struct {
    uint64_t callback_id;
    uint64_t signature_id;
    uint64_t generation;
    uint32_t event_id;
    bool sandboxed;
} KovaKviewEvent;

typedef enum {
    KOVA_KVIEW_CREATE_NODE, KOVA_KVIEW_SET_PROP, KOVA_KVIEW_SET_TEXT,
    KOVA_KVIEW_BIND_EVENT, KOVA_KVIEW_CLOSE_NODE,
} KovaKviewOpKind;

typedef struct {
    KovaKviewLocation location;
    KovaKviewOpKind kind;
    uint16_t property_id;
    uint8_t primitive;
    uint8_t dirty_tier;
    uint8_t boundary_flags;
    union {
        KovaKviewValue value;
        KovaKviewEvent event;
    } data;
} KovaKviewOp;

typedef struct {
    const KovaKviewModule* module;
    const void* owner;
    size_t owner_size;
    uint64_t owner_type_id;
} KovaKviewBinding;

typedef bool (*KovaKviewInvoke)(void* context, KovaKviewLocation location,
                               const KovaKviewValue* args, size_t arg_count,
                               KovaKviewValue* result);

typedef struct {
    const KovaKviewCodec* parameters;
    size_t parameter_count;
    KovaKviewCodec result_codec; /* Zero denotes void. */
    bool package_callable;
    KovaKviewInvoke invoke;
} KovaKviewCallback;

/* Hooks are trusted, synchronous, allocation-free host adapters for the
 * same registry and state snapshot used to admit the modules. Slot and
 * signal strings may borrow that snapshot through the end of execution.
 * Callback results must remain readable until copied after invoke returns.
 * Package bindings use read_slot by schema ID and ignore the owner pointer.
 * The host advances generation whenever retained event bindings expire. */
typedef struct {
    void* context;
    uint64_t generation;
    uint8_t platform_mask;
    bool (*read_slot)(void*, KovaKviewLocation, uint64_t owner_type_id, uint32_t field_id,
                      KovaKviewCodec codec, KovaKviewValue*);
    bool (*read_signal)(void*, KovaKviewLocation, uint64_t owner_type_id, uint32_t field_id,
                        uint64_t handle, KovaKviewValue*);
    bool (*resolve_callback)(void*, uint64_t callback_id, uint64_t signature_id,
                             KovaKviewCallbackRole, KovaKviewCallback*);
    bool (*resolve_child)(void*, KovaKviewLocation, uint64_t child_view_id,
                          uint64_t bmeta_contract_hash, KovaKviewBinding*);
    /* Supply this hook for keyed data. Absence selects positional keys.
     * A failed lookup aborts the frame. Keys must be unique within one Each. */
    bool (*each_key)(void*, KovaKviewLocation, uint32_t ordinal, uint64_t* key);
    /* Additional URL sinks defined by the host. Image.Text is always a URL
     * sink in package mode. Route redirects through the host egress policy. */
    bool (*is_url_property)(void*, KovaKviewPrimitive, uint16_t property_id);
} KovaKviewHost;

typedef struct {
    uint32_t nodes_emitted;
    uint64_t steps_executed;
    size_t arena_bytes_used;
    size_t heap_allocs;
} KovaKviewStats;

typedef struct {
    const KovaKviewOp* ops;
    size_t op_count;
    KovaKviewStats stats;
} KovaKviewFrame;

/* The arena is caller-owned and disjoint from inputs and out. Output and
 * all its slices last until the next use of that arena. The VM resets bump
 * cursors in O(1). A failure publishes no ops and preserves the previous
 * live node count. A success replaces the live count for this view.
 * Pass a budget for package execution. The host resets step usage with
 * kova_view_budget_begin_event at the event boundary. The VM charges
 * instructions, iteration starts, table scans and bulk string work.
 * Float expressions assume the host's default IEEE rounding environment.
 * Float ToString uses exact, locale-independent hexadecimal notation. */
KovaKviewStatus kova_kview_execute(const KovaKviewBinding* binding, const KovaKviewHost* host,
                                  KovaViewBudget* budget, void* arena, size_t arena_size,
                                  KovaKviewFrame* out);

typedef struct {
    uint32_t expr_offset;
    uint32_t end_offset;
    uint32_t structural_slot_id;
    uint8_t primitive;
    uint8_t node_dirty_tier;
    uint8_t boundary_flags;
    uint8_t reserved;
} KovaKviewReactiveSite;

/* Zero-heap-allocation static signal-to-binding jump index built into
 * caller-supplied storage once after module preparation. */
typedef struct {
    const KovaKviewModule* module;
    const KovaKviewReactiveSite* sites;
    uint32_t site_count;
    const uint32_t* signal_offsets;   /* CSR row offsets [field_count + 1] */
    const uint32_t* site_indices;     /* CSR column indices (ascending site idx) */
    const uint8_t* structural_fields; /* Nonzero if field drives WHEN/EACH or sub-templates */
    const uint32_t* string_offsets;   /* Direct O(1) byte offsets into STRP [strings.count] */
    uint32_t field_count;
    bool has_child_views;
} KovaKviewReactiveIndex;

/* Build a static reactive jump table from a prepared module into caller-owned
 * storage with zero heap allocations. Pass storage=NULL and storage_size=0 with
 * out_required_bytes!=NULL to query required byte capacity. */
KovaKviewStatus kova_kview_build_index(const KovaKviewModule* module,
                                      void* storage, size_t storage_size,
                                      KovaKviewReactiveIndex* out,
                                      size_t* out_required_bytes);

/* Execute incremental reactive property/text patches for dirtied FIMP indices.
 * Emits only KOVA_KVIEW_SET_PROP / KOVA_KVIEW_SET_TEXT ops in program order
 * (*out_full_frame = false) when all dirty fields target root-template property
 * bindings, or falls back seamlessly to kova_kview_execute (*out_full_frame = true)
 * when any dirty field affects structural WHEN/EACH control flow or child views. */
KovaKviewStatus kova_kview_execute_dirty(const KovaKviewBinding* binding,
                                        const KovaKviewReactiveIndex* index,
                                        const KovaKviewHost* host,
                                        const uint32_t* dirty_field_indices,
                                        size_t dirty_count,
                                        KovaViewBudget* budget,
                                        void* arena, size_t arena_size,
                                        KovaKviewFrame* out,
                                        bool* out_full_frame);

/* Deliver a live BindEvent op with its arena still valid. Package event
 * dispatch requires the same view budget and charges one step. */
KovaKviewStatus kova_kview_dispatch_event(const KovaKviewHost* host, KovaViewBudget* budget,
                                         const KovaKviewOp* event,
                                         const KovaKviewValue* args, size_t arg_count);

#ifdef __cplusplus
}
#endif
