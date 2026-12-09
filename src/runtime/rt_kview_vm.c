#include "kova/runtime/rt_kview_vm.h"

#include "kova/runtime/sdk_types.h"

#include <float.h>
#include <math.h>
#include <string.h>

enum {
    MODE_NATIVE = 1, MODE_PACKAGE = 2,
    HEADER_SIZE = 32, DIRECTORY_ENTRY_SIZE = 16,
    IMPORT_SIZE = 24, PROGRAM_ENTRY_SIZE = 12,
    MAX_WIRE_MINOR = 1,
    FEATURE_SANDBOX_PKG = 1u << 1,
};

static uint16_t u16(const uint8_t* p) {
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t u32(const uint8_t* p) {
    return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16;
}

static KovaKviewStatus prepare(KovaKviewModule* out, const uint8_t* bytes, size_t length,
                               uint8_t mode, KovaKviewVerify verify, void* context) {
    const bool sandbox = mode == MODE_PACKAGE;
    if (length < HEADER_SIZE || u32(bytes) != UINT32_C(0x3157564b) ||
        u16(bytes + 4) != 1 || u16(bytes + 6) > MAX_WIRE_MINOR || u32(bytes + 16) != length ||
        (!sandbox && ((u32(bytes + 8) & FEATURE_SANDBOX_PKG) != 0 ||
                      u32(bytes + 12) != (UINT32_C(0x10000) | sizeof(void*)))))
        return KOVA_KVIEW_MODULE_REJECTED;
    if (!verify(context, bytes, length, sandbox)) return KOVA_KVIEW_MODULE_REJECTED;

    KovaKviewModule module = {0};
    const uint16_t count = u16(bytes + 28);
    if (count > (length - HEADER_SIZE) / DIRECTORY_ENTRY_SIZE)
        return KOVA_KVIEW_MODULE_REJECTED;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* entry = bytes + HEADER_SIZE + i * DIRECTORY_ENTRY_SIZE;
        const uint32_t offset = u32(entry + 4);
        const uint32_t size = u32(entry + 8);
        if (offset > length || size > length - offset) return KOVA_KVIEW_MODULE_REJECTED;
        const KovaKviewSection section = {bytes + offset, size, u32(entry + 12)};
        switch (u32(entry)) {
            case 0x50525453: module.strings = section; break;   /* STRP */
            case 0x4c595453: module.styles = section; break;    /* STYL */
            case 0x504d4946: module.fields = section; break;    /* FIMP */
            case 0x504d4943: module.callbacks = section; break; /* CIMP */
            case 0x444c4843: module.children = section; break;  /* CHLD */
            case 0x474f5250: module.programs = section; break;  /* PROG */
            default: break; /* Optional sections validated by the host verifier. */
        }
    }
    if (!module.strings.bytes || !module.styles.bytes || !module.fields.bytes ||
        !module.callbacks.bytes || !module.children.bytes || !module.programs.count)
        return KOVA_KVIEW_MODULE_REJECTED;

    module.mode = mode;
    *out = module;
    return KOVA_KVIEW_OK;
}

KovaKviewStatus kova_kview_prepare_native(KovaKviewModule* out, const uint8_t* bytes,
                                        size_t length, KovaKviewVerify verify, void* context) {
    if (!out) return KOVA_KVIEW_INVALID_ARGUMENT;
    *out = (KovaKviewModule){0};
    if (!bytes || !verify) return KOVA_KVIEW_INVALID_ARGUMENT;
    return prepare(out, bytes, length, MODE_NATIVE, verify, context);
}

KovaKviewStatus kova_kview_prepare_package(KovaKviewModule* out, const uint8_t* bytes,
                                         size_t length, const KovaViewTrustedRoot* roots,
                                         size_t root_count, KovaKviewVerify verify, void* context,
                                         KovaViewPackageStatus* package_status) {
    if (!out) return KOVA_KVIEW_INVALID_ARGUMENT;
    *out = (KovaKviewModule){0};
    if (!verify) return KOVA_KVIEW_INVALID_ARGUMENT;
    KovaViewPackage package;
    const KovaViewPackageStatus status = kova_kviewpkg_verify(bytes, length, roots, root_count,
                                                             &package);
    if (package_status) *package_status = status;
    if (status != KOVA_VPKG_OK) return KOVA_KVIEW_PACKAGE_REJECTED;
    return prepare(out, package.payload, package.payload_len, MODE_PACKAGE, verify, context);
}

enum {
    OPEN_NODE = 0x01, CLOSE_NODE, SET_LITERAL_PROPERTY, SET_PLATFORM_PROPERTY,
    WRITE_PROPERTY, BIND_EVENT, WHEN, EACH, INVOKE_CHILD,
    PUSH_LITERAL = 0x10, READ_FIELD, READ_SIGNAL, DISPATCH_THUNK,
    ADD, SUBTRACT, MULTIPLY, DIVIDE, EQUAL, LESS, NOT, AND, OR, TO_STRING, CONCAT,
};

enum { TEXT_PROPERTY = 9, STACK_LIMIT = 1024 };
_Static_assert(sizeof(kova_str_t) == 24 && offsetof(kova_str_t, u.sso.meta) == 23 &&
               offsetof(kova_str_t, u.view.len) == 16, "KVW1 German String ABI");
_Static_assert(sizeof(float) == 4 && sizeof(double) == 8 &&
               FLT_RADIX == 2 && FLT_MANT_DIG == 24 && DBL_MANT_DIG == 53, "KVW1 float ABI");

typedef struct {
    const uint8_t* start;
    const uint8_t* end;
} Program;

typedef struct Activation {
    struct Activation* parent;
    KovaKviewBinding binding;
    Program program;
    const uint8_t* pc;
    const KovaKviewScope* scope;
    const KovaKviewScope** keys;
    size_t key_mask;
    uint32_t ordinal;
    uint32_t count;
    uint32_t slot;
} Activation;

typedef struct {
    const KovaKviewHost* host;
    KovaViewBudget* budget;
    uint64_t generation;
    uint8_t* arena;
    size_t capacity, front, back;
    KovaKviewOp* ops;
    size_t op_count;
    KovaKviewStats stats;
    KovaKviewValue* values;
    size_t value_count, value_capacity;
    size_t* nodes;
    size_t node_depth, node_capacity;
    Activation* active;
    Activation* free_activation;
    size_t call_depth;
    const KovaKviewOp* current_node_override;
    const uint32_t* string_offsets;
} Vm;

static uint64_t u64(const uint8_t* p) {
    return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32;
}

static KovaKviewStatus charge(Vm* vm, uint64_t steps) {
    if (vm->budget) {
        const KovaViewBudgetStatus status = kova_view_budget_charge_steps(vm->budget, steps);
        if (status != KOVA_VBUDGET_OK) return (KovaKviewStatus)status;
    }
    vm->stats.steps_executed += steps;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus enter_depth(Vm* vm) {
    return vm->budget ? (KovaKviewStatus)kova_view_budget_enter_depth(vm->budget) : KOVA_KVIEW_OK;
}

static void leave_depth(Vm* vm) {
    if (vm->budget) (void)kova_view_budget_leave_depth(vm->budget);
}

/* Grow ops upward and strings, identity paths and scratch downward. */
static void* arena_alloc(Vm* vm, size_t size, size_t align) {
    if (size > vm->back - vm->front) return NULL;
    const size_t start = vm->back - size;
    const size_t padding = (uintptr_t)(vm->arena + start) % align;
    if (padding > start - vm->front) return NULL;
    vm->back = start - padding;
    return vm->arena + vm->back;
}

static KovaKviewStatus emit(Vm* vm, KovaKviewOp op) {
    if (sizeof(op) > vm->back - vm->front) return KOVA_KVIEW_ARENA_FULL;
    vm->ops[vm->op_count++] = op;
    vm->front += sizeof(op);
    return KOVA_KVIEW_OK;
}

static void* grow_stack(Vm* vm, const void* old, size_t* capacity, size_t width, size_t align) {
    const size_t next = *capacity * 2;
    void* storage = arena_alloc(vm, next * width, align);
    if (!storage) return NULL;
    memcpy(storage, old, *capacity * width);
    *capacity = next;
    return storage;
}

static KovaKviewStatus copy_text(Vm* vm, KovaKviewText* text) {
    if (text->length == SIZE_MAX) return KOVA_KVIEW_ARENA_FULL;
    const KovaKviewStatus status = charge(vm, text->length / 64);
    if (status != KOVA_KVIEW_OK) return status;
    char* copy = arena_alloc(vm, text->length + 1, 1);
    if (!copy) return KOVA_KVIEW_ARENA_FULL;
    if (text->length) memcpy(copy, text->data, text->length);
    copy[text->length] = '\0';
    text->data = copy;
    return KOVA_KVIEW_OK;
}

static unsigned codec_width(KovaKviewCodec codec) {
    switch (codec) {
        case KOVA_KVIEW_BOOL: return 1;
        case KOVA_KVIEW_I32: case KOVA_KVIEW_U32: case KOVA_KVIEW_F32:
        case KOVA_KVIEW_ENUM_TAG: return 4;
        case KOVA_KVIEW_I64: case KOVA_KVIEW_U64: case KOVA_KVIEW_F64:
        case KOVA_KVIEW_SIGNAL_HANDLE: return 8;
        case KOVA_KVIEW_STRING: return sizeof(kova_str_t);
        default: return 0;
    }
}

static bool valid_value(KovaKviewValue value, KovaKviewCodec codec) {
    if (value.codec != codec) return false;
    const unsigned width = codec_width(codec);
    if (codec == KOVA_KVIEW_STRING) return value.text.data || !value.text.length;
    if (codec == KOVA_KVIEW_BOOL) return value.bits <= 1;
    if (width == 4) return value.bits <= UINT32_MAX;
    return width == 8;
}

static KovaKviewStatus push(Vm* vm, KovaKviewValue value) {
    if (vm->value_count == STACK_LIMIT) return KOVA_KVIEW_BINDING_ERROR;
    if (vm->value_count == vm->value_capacity) {
        void* storage = grow_stack(vm, vm->values, &vm->value_capacity, sizeof(*vm->values),
                                   _Alignof(KovaKviewValue));
        if (!storage) return KOVA_KVIEW_ARENA_FULL;
        vm->values = storage;
    }
    vm->values[vm->value_count++] = value;
    return KOVA_KVIEW_OK;
}

static const KovaKviewOp* active_node(const Vm* vm) {
    return vm->current_node_override ? vm->current_node_override
                                     : &vm->ops[vm->nodes[vm->node_depth - 1]];
}

static KovaKviewLocation location(const Vm* vm) {
    return active_node(vm)->location;
}

/* STRP and STYL are variable-size sequences in v1.0. */
static KovaKviewStatus pool_record(Vm* vm, KovaKviewSection pool, uint64_t index,
                                   size_t width, const uint8_t** out) {
    if (index >= pool.count) return KOVA_KVIEW_MODULE_REJECTED;
    const KovaKviewStatus status = charge(vm, index);
    if (status != KOVA_KVIEW_OK) return status;
    if (width == 1 && vm->string_offsets && pool.bytes == vm->active->binding.module->strings.bytes) {
        *out = pool.bytes + vm->string_offsets[index];
        return KOVA_KVIEW_OK;
    }
    const uint8_t* p = pool.bytes;
    for (uint64_t i = 0; i < index; ++i) p += 4 + (size_t)u32(p) * width;
    *out = p;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus literal(Vm* vm, const uint8_t* p, KovaKviewValue* out) {
    *out = (KovaKviewValue){.codec = (KovaKviewCodec)u16(p), .bits = u64(p + 4)};
    if (out->codec != KOVA_KVIEW_STRING) return KOVA_KVIEW_OK;
    const uint8_t* string;
    const KovaKviewStatus status = pool_record(vm, vm->active->binding.module->strings,
                                              out->bits, 1, &string);
    if (status != KOVA_KVIEW_OK) return status;
    out->bits = 0;
    out->text = (KovaKviewText){(const char*)string + 4, u32(string)};
    return KOVA_KVIEW_OK;
}

static bool read_native(const KovaKviewBinding* binding, uint64_t owner_type_id,
                        uint32_t offset, uint32_t width, KovaKviewValue* out) {
    if (!binding->owner || binding->owner_type_id != owner_type_id ||
        width != codec_width(out->codec) || offset > binding->owner_size ||
        width > binding->owner_size - offset) return false;
    const uint8_t* p = (const uint8_t*)binding->owner + offset;
    switch (width) {
        case 1:
            out->bits = *p;
            break;
        case 4: {
            uint32_t bits;
            memcpy(&bits, p, sizeof(bits));
            out->bits = bits;
            break;
        }
        case 8:
            memcpy(&out->bits, p, sizeof(out->bits));
            break;
        case sizeof(kova_str_t): {
            const uint8_t meta = p[offsetof(kova_str_t, u.sso.meta)];
            const unsigned tag = meta & KOVA_STR_TAG_MASK;
            if (tag == KOVA_STR_TAG_SSO) {
                if (meta > KOVA_STR_INLINE_CAP) return false;
                out->text = (KovaKviewText){(const char*)p, meta};
            } else {
                if (tag != KOVA_STR_TAG_STATIC && tag != KOVA_STR_TAG_ISLAND) return false;
                const uint8_t* data;
                uint32_t length;
                memcpy(&data, p + offsetof(kova_str_t, u.view.ptr), sizeof(data));
                memcpy(&length, p + offsetof(kova_str_t, u.view.len), sizeof(length));
                out->text = (KovaKviewText){(const char*)data, length};
            }
            break;
        }
        default: return false;
    }
    return true;
}

static KovaKviewStatus field_read(Vm* vm, uint32_t index, bool signal) {
    const KovaKviewBinding* binding = &vm->active->binding;
    const uint8_t* field = binding->module->fields.bytes + (size_t)index * IMPORT_SIZE;
    const uint64_t owner_type_id = u64(field);
    const uint32_t field_id = u32(field + 8);
    const KovaKviewCodec codec = (KovaKviewCodec)u16(field + 12);
    KovaKviewValue value = {.codec = codec};

    bool read;
    if (binding->module->mode == MODE_PACKAGE) {
        read = vm->host->read_slot &&
               vm->host->read_slot(vm->host->context, location(vm), owner_type_id, field_id,
                                   codec, &value);
    } else {
        read = read_native(binding, owner_type_id, u32(field + 16), u32(field + 20), &value);
    }
    if (!read || !valid_value(value, codec)) return KOVA_KVIEW_BINDING_ERROR;
    if (signal) {
        const uint64_t handle = value.bits;
        value = (KovaKviewValue){0};
        if (!vm->host->read_signal ||
            !vm->host->read_signal(vm->host->context, location(vm), owner_type_id, field_id,
                                   handle, &value) ||
            value.codec == KOVA_KVIEW_SIGNAL_HANDLE || !valid_value(value, value.codec))
            return KOVA_KVIEW_BINDING_ERROR;
    }
    return push(vm, value);
}

static bool resolve_callback(const KovaKviewHost* host, uint64_t id, uint64_t signature,
                             KovaKviewCallbackRole role, bool sandbox, KovaKviewCallback* out) {
    *out = (KovaKviewCallback){0};
    return host->resolve_callback && host->resolve_callback(host->context, id, signature, role, out) &&
           out->invoke && out->parameter_count <= STACK_LIMIT &&
           (!out->parameter_count || out->parameters) && (!sandbox || out->package_callable);
}

static bool valid_args(const KovaKviewCallback* callback, const KovaKviewValue* args, size_t count) {
    if (count != callback->parameter_count || (count && !args)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!valid_value(args[i], callback->parameters[i])) return false;
    }
    return true;
}

static KovaKviewStatus thunk(Vm* vm, const uint8_t* record) {
    const bool sandbox = vm->active->binding.module->mode == MODE_PACKAGE;
    KovaKviewCallback callback;
    if (vm->host->generation != vm->generation) return KOVA_KVIEW_STALE_EVENT;
    if (!resolve_callback(vm->host, u64(record), u64(record + 8),
                          (KovaKviewCallbackRole)record[16], sandbox, &callback) ||
        callback.parameter_count > vm->value_count)
        return KOVA_KVIEW_BINDING_ERROR;

    const size_t base = vm->value_count - callback.parameter_count;
    const KovaKviewValue* args = vm->values + base;
    KovaKviewValue result = {0};
    if (!valid_args(&callback, args, callback.parameter_count)) return KOVA_KVIEW_BINDING_ERROR;
    if (vm->host->generation != vm->generation) return KOVA_KVIEW_STALE_EVENT;
    if (!callback.invoke(vm->host->context, location(vm), args, callback.parameter_count,
                         callback.result_codec ? &result : NULL))
        return KOVA_KVIEW_BINDING_ERROR;
    vm->value_count = base;
    if (!callback.result_codec) return KOVA_KVIEW_OK;
    if (!valid_value(result, callback.result_codec)) return KOVA_KVIEW_BINDING_ERROR;
    if (result.codec == KOVA_KVIEW_STRING) {
        const KovaKviewStatus status = copy_text(vm, &result.text);
        if (status != KOVA_KVIEW_OK) return status;
    }
    return push(vm, result);
}

static int64_t signed_value(KovaKviewValue value) {
    if (value.codec == KOVA_KVIEW_I32) {
        const uint32_t bits = (uint32_t)value.bits;
        int32_t result;
        memcpy(&result, &bits, sizeof(result));
        return result;
    }
    int64_t result;
    memcpy(&result, &value.bits, sizeof(result));
    return result;
}

static KovaKviewStatus signed_math(unsigned opcode, KovaKviewValue* lhs, KovaKviewValue rhs) {
    const int64_t a = signed_value(*lhs), b = signed_value(rhs);
    const bool narrow = lhs->codec == KOVA_KVIEW_I32;
    const int64_t min = narrow ? INT32_MIN : INT64_MIN;
    const int64_t max = narrow ? INT32_MAX : INT64_MAX;
    int64_t result;
    switch (opcode) {
        case ADD:
            if (b > 0 ? a > max - b : a < min - b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            result = a + b;
            break;
        case SUBTRACT:
            if (b > 0 ? a < min + b : a > max + b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            result = a - b;
            break;
        case MULTIPLY:
            if (a > 0 ? (b > max / a || b < min / a) :
                a < 0 && (b > 0 ? a < min / b : b < max / a))
                return KOVA_KVIEW_ARITHMETIC_ERROR;
            result = a * b;
            break;
        case DIVIDE:
            if (!b || (a == min && b == -1)) return KOVA_KVIEW_ARITHMETIC_ERROR;
            result = a / b;
            break;
        case LESS:
            *lhs = (KovaKviewValue){.codec = KOVA_KVIEW_BOOL, .bits = a < b};
            return KOVA_KVIEW_OK;
        default: return KOVA_KVIEW_BINDING_ERROR;
    }
    lhs->bits = narrow ? (uint32_t)result : (uint64_t)result;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus unsigned_math(unsigned opcode, KovaKviewValue* lhs, KovaKviewValue rhs) {
    const uint64_t a = lhs->bits, b = rhs.bits;
    const uint64_t max = lhs->codec == KOVA_KVIEW_U32 ? UINT32_MAX : UINT64_MAX;
    switch (opcode) {
        case ADD:
            if (a > max - b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            lhs->bits = a + b;
            break;
        case SUBTRACT:
            if (a < b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            lhs->bits = a - b;
            break;
        case MULTIPLY:
            if (b && a > max / b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            lhs->bits = a * b;
            break;
        case DIVIDE:
            if (!b) return KOVA_KVIEW_ARITHMETIC_ERROR;
            lhs->bits = a / b;
            break;
        case LESS:
            *lhs = (KovaKviewValue){.codec = KOVA_KVIEW_BOOL, .bits = a < b};
            break;
        default: return KOVA_KVIEW_BINDING_ERROR;
    }
    return KOVA_KVIEW_OK;
}

/* Keep each operation in its declared precision and canonicalize NaNs. */
#define DEFINE_FLOAT_MATH(name, Float, Bits, nan_bits)                                      \
    static void name(unsigned opcode, KovaKviewValue* lhs, KovaKviewValue rhs) {          \
        Bits a_bits = (Bits)lhs->bits, b_bits = (Bits)rhs.bits;                            \
        Float a, b, result;                                                              \
        memcpy(&a, &a_bits, sizeof(a));                                                   \
        memcpy(&b, &b_bits, sizeof(b));                                                   \
        switch (opcode) {                                                                \
            case ADD: result = a + b; break;                                              \
            case SUBTRACT: result = a - b; break;                                         \
            case MULTIPLY: result = a * b; break;                                         \
            case DIVIDE:                                                                \
                if (b == 0) {                                                           \
                    result = (a == 0 || isnan(a)) ? (Float)NAN :                          \
                             (!!signbit(a) != !!signbit(b) ? -(Float)INFINITY : (Float)INFINITY); \
                } else {                                                                \
                    result = a / b;                                                     \
                }                                                                       \
                break;                                                                  \
            default:                                                                    \
                *lhs = (KovaKviewValue){.codec = KOVA_KVIEW_BOOL,                         \
                    .bits = opcode == EQUAL ? a == b : a < b};                           \
                return;                                                                 \
        }                                                                               \
        memcpy(&a_bits, &result, sizeof(a_bits));                                         \
        lhs->bits = isnan(result) ? (nan_bits) : a_bits;                                  \
    }

DEFINE_FLOAT_MATH(float32_math, float, uint32_t, UINT32_C(0x7fc00000))
DEFINE_FLOAT_MATH(float64_math, double, uint64_t, UINT64_C(0x7ff8000000000000))
#undef DEFINE_FLOAT_MATH

static size_t decimal(char* dest, uint64_t value) {
    char reversed[20];
    size_t length = 0;
    do {
        reversed[length++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    for (size_t i = 0; i < length; ++i) dest[i] = reversed[length - i - 1];
    return length;
}

static size_t float_text(char* dest, KovaKviewValue value) {
    const bool narrow = value.codec == KOVA_KVIEW_F32;
    const unsigned mantissa = narrow ? 23 : 52;
    const unsigned exponent_max = narrow ? 255 : 2047;
    const unsigned exponent = (unsigned)(value.bits >> mantissa) & exponent_max;
    const uint64_t fraction = value.bits & ((UINT64_C(1) << mantissa) - 1);
    const bool negative = (value.bits >> (narrow ? 31 : 63)) != 0;
    char* p = dest;
    if (exponent == exponent_max && fraction) {
        memcpy(p, "nan", 3);
        return 3;
    }
    if (negative) *p++ = '-';
    if (exponent == exponent_max) {
        memcpy(p, "inf", 3);
        return (size_t)(p - dest) + 3;
    }
    *p++ = '0';
    *p++ = 'x';
    *p++ = exponent ? '1' : '0';
    if (fraction) {
        const char hex[] = "0123456789abcdef";
        const unsigned digits = (mantissa + 3) / 4;
        const uint64_t aligned = fraction << (digits * 4 - mantissa);
        *p++ = '.';
        for (unsigned shift = digits * 4; shift != 0;) {
            shift -= 4;
            *p++ = hex[(aligned >> shift) & 15];
        }
        while (p[-1] == '0') --p;
    }
    const int power = (!exponent && !fraction) ? 0 :
        (int)(exponent ? exponent : 1) - (int)(exponent_max / 2);
    *p++ = 'p';
    *p++ = power < 0 ? '-' : '+';
    return (size_t)(p - dest) + decimal(p, (uint64_t)(power < 0 ? -power : power));
}

static KovaKviewStatus stringify(Vm* vm, KovaKviewValue* value) {
    char buffer[32];
    size_t length;
    switch (value->codec) {
        case KOVA_KVIEW_STRING: return KOVA_KVIEW_OK;
        case KOVA_KVIEW_BOOL:
            value->text = value->bits ? (KovaKviewText){"true", 4} : (KovaKviewText){"false", 5};
            value->codec = KOVA_KVIEW_STRING;
            value->bits = 0;
            return KOVA_KVIEW_OK;
        case KOVA_KVIEW_I32: case KOVA_KVIEW_I64: {
            const int64_t number = signed_value(*value);
            length = 0;
            if (number < 0) buffer[length++] = '-';
            length += decimal(buffer + length, number < 0 ? 0 - (uint64_t)number : (uint64_t)number);
            break;
        }
        case KOVA_KVIEW_U32: case KOVA_KVIEW_U64: case KOVA_KVIEW_ENUM_TAG:
            length = decimal(buffer, value->bits);
            break;
        case KOVA_KVIEW_F32: case KOVA_KVIEW_F64:
            length = float_text(buffer, *value);
            break;
        default: return KOVA_KVIEW_BINDING_ERROR;
    }
    KovaKviewText text = {buffer, length};
    const KovaKviewStatus status = copy_text(vm, &text);
    if (status == KOVA_KVIEW_OK) *value = (KovaKviewValue){.codec = KOVA_KVIEW_STRING, .text = text};
    return status;
}

static KovaKviewStatus concatenate(Vm* vm, KovaKviewValue* lhs, KovaKviewValue rhs) {
    if (lhs->codec != KOVA_KVIEW_STRING) return KOVA_KVIEW_BINDING_ERROR;
    const size_t left = lhs->text.length, right = rhs.text.length;
    if (left == SIZE_MAX || right > SIZE_MAX - left - 1) return KOVA_KVIEW_ARENA_FULL;
    const KovaKviewStatus status = charge(vm, (left + right) / 64);
    if (status != KOVA_KVIEW_OK) return status;
    char* text = arena_alloc(vm, left + right + 1, 1);
    if (!text) return KOVA_KVIEW_ARENA_FULL;
    if (left) memcpy(text, lhs->text.data, left);
    if (right) memcpy(text + left, rhs.text.data, right);
    text[left + right] = '\0';
    lhs->text = (KovaKviewText){text, left + right};
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus expression(Vm* vm, unsigned opcode, const uint8_t* p) {
    switch (opcode) {
        case PUSH_LITERAL: {
            KovaKviewValue value;
            const KovaKviewStatus status = literal(vm, p, &value);
            return status == KOVA_KVIEW_OK ? push(vm, value) : status;
        }
        case READ_FIELD: case READ_SIGNAL:
            return field_read(vm, u32(p), opcode == READ_SIGNAL);
        case DISPATCH_THUNK:
            return thunk(vm, vm->active->binding.module->callbacks.bytes +
                          (size_t)u32(p) * IMPORT_SIZE);
        default: break;
    }

    if (!vm->value_count) return KOVA_KVIEW_BINDING_ERROR;
    KovaKviewValue* lhs = &vm->values[vm->value_count - 1];
    if (opcode == TO_STRING) return stringify(vm, lhs);
    if (opcode == NOT) {
        if (lhs->codec != KOVA_KVIEW_BOOL) return KOVA_KVIEW_BINDING_ERROR;
        lhs->bits = !lhs->bits;
        return KOVA_KVIEW_OK;
    }

    if (vm->value_count < 2) return KOVA_KVIEW_BINDING_ERROR;
    const KovaKviewValue rhs = *lhs--;
    --vm->value_count;
    if (lhs->codec != rhs.codec) return KOVA_KVIEW_BINDING_ERROR;
    if (opcode == CONCAT) return concatenate(vm, lhs, rhs);
    if (opcode == AND || opcode == OR) {
        if (lhs->codec != KOVA_KVIEW_BOOL) return KOVA_KVIEW_BINDING_ERROR;
        lhs->bits = opcode == AND ? (lhs->bits && rhs.bits) : (lhs->bits || rhs.bits);
    } else if (lhs->codec == KOVA_KVIEW_F32) {
        float32_math(opcode, lhs, rhs);
    } else if (lhs->codec == KOVA_KVIEW_F64) {
        float64_math(opcode, lhs, rhs);
    } else if (opcode == EQUAL) {
        bool equal = lhs->bits == rhs.bits;
        if (lhs->codec == KOVA_KVIEW_STRING) {
            const size_t length = lhs->text.length;
            equal = length == rhs.text.length;
            if (equal && length) {
                const KovaKviewStatus status = charge(vm, length / 64);
                if (status != KOVA_KVIEW_OK) return status;
                equal = memcmp(lhs->text.data, rhs.text.data, length) == 0;
            }
        }
        *lhs = (KovaKviewValue){.codec = KOVA_KVIEW_BOOL, .bits = equal};
    } else if (lhs->codec == KOVA_KVIEW_I32 || lhs->codec == KOVA_KVIEW_I64) {
        return signed_math(opcode, lhs, rhs);
    } else if (lhs->codec == KOVA_KVIEW_U32 || lhs->codec == KOVA_KVIEW_U64) {
        return unsigned_math(opcode, lhs, rhs);
    } else {
        return KOVA_KVIEW_BINDING_ERROR;
    }
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus property(Vm* vm, uint16_t id, uint8_t tier, KovaKviewValue value) {
    const KovaKviewOp* node = active_node(vm);
    if (value.codec == KOVA_KVIEW_STRING) {
        value.bits = 0;
        KovaKviewStatus status = copy_text(vm, &value.text);
        if (status != KOVA_KVIEW_OK) return status;
        if (vm->active->binding.module->mode == MODE_PACKAGE &&
            ((node->primitive == KOVA_KVIEW_IMAGE && id == TEXT_PROPERTY) ||
             (vm->host->is_url_property &&
              vm->host->is_url_property(vm->host->context, (KovaKviewPrimitive)node->primitive, id)))) {
            if (memchr(value.text.data, 0, value.text.length)) return KOVA_KVIEW_EGRESS_DENIED;
            status = (KovaKviewStatus)kova_view_sandbox_check_egress(vm->budget, value.text.data);
            if (status != KOVA_KVIEW_OK) return status;
        }
    } else {
        value.text = (KovaKviewText){0};
    }
    KovaKviewOp op = *node;
    op.kind = id == TEXT_PROPERTY ? KOVA_KVIEW_SET_TEXT : KOVA_KVIEW_SET_PROP;
    op.property_id = id;
    op.dirty_tier = tier;
    op.data.value = value;
    return emit(vm, op);
}

static KovaKviewStatus literal_property(Vm* vm, const uint8_t* p) {
    KovaKviewValue value;
    const KovaKviewStatus status = literal(vm, p + 4, &value);
    return status == KOVA_KVIEW_OK ? property(vm, u16(p), p[2], value) : status;
}

static KovaKviewStatus open_node(Vm* vm, const uint8_t* p) {
    KovaKviewStatus status = enter_depth(vm);
    if (status != KOVA_KVIEW_OK) return status;
    if (vm->node_depth == STACK_LIMIT) return KOVA_KVIEW_DEPTH_LIMIT;
    if (vm->budget) {
        status = (KovaKviewStatus)kova_view_budget_alloc_node(vm->budget);
        if (status != KOVA_KVIEW_OK) return status;
    }
    if (vm->stats.nodes_emitted == UINT32_MAX) return KOVA_KVIEW_NODE_LIMIT;
    if (vm->node_depth == vm->node_capacity) {
        void* storage = grow_stack(vm, vm->nodes, &vm->node_capacity, sizeof(*vm->nodes),
                                   _Alignof(size_t));
        if (!storage) return KOVA_KVIEW_ARENA_FULL;
        vm->nodes = storage;
    }

    const KovaKviewOp op = {
        .location = {vm->active->scope, u32(p + 3)},
        .kind = KOVA_KVIEW_CREATE_NODE,
        .primitive = p[0],
        .dirty_tier = p[1],
        .boundary_flags = p[2],
    };
    vm->nodes[vm->node_depth++] = vm->op_count;
    status = emit(vm, op);
    if (status != KOVA_KVIEW_OK) return status;
    ++vm->stats.nodes_emitted;
    const uint32_t style = u32(p + 7);
    if (style == UINT32_MAX) return KOVA_KVIEW_OK;

    const uint8_t* record;
    status = pool_record(vm, vm->active->binding.module->styles, style, 16, &record);
    if (status != KOVA_KVIEW_OK) return status;
    const uint32_t count = u32(record);
    for (uint32_t i = 0; i < count; ++i) {
        status = charge(vm, 1);
        if (status != KOVA_KVIEW_OK) return status;
        status = literal_property(vm, record + 4 + i * 16);
        if (status != KOVA_KVIEW_OK) return status;
    }
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus bind_event(Vm* vm, const uint8_t* p) {
    const KovaKviewModule* module = vm->active->binding.module;
    const uint8_t* record = module->callbacks.bytes + (size_t)u32(p + 4) * IMPORT_SIZE;
    KovaKviewOp op = vm->ops[vm->nodes[vm->node_depth - 1]];
    op.kind = KOVA_KVIEW_BIND_EVENT;
    op.data.event = (KovaKviewEvent){
        .callback_id = u64(record),
        .signature_id = u64(record + 8),
        .generation = vm->generation,
        .event_id = u32(p),
        .sandboxed = module->mode == MODE_PACKAGE,
    };
    KovaKviewCallback callback;
    if (!resolve_callback(vm->host, op.data.event.callback_id, op.data.event.signature_id,
                          KOVA_KVIEW_EVENT_VOID, op.data.event.sandboxed, &callback) ||
        callback.result_codec)
        return KOVA_KVIEW_BINDING_ERROR;
    return emit(vm, op);
}

static Program program_at(KovaKviewSection programs, const uint8_t* entry) {
    const uint8_t* start = programs.bytes + u32(entry + 4);
    return (Program){start, start + u32(entry + 8)};
}

static KovaKviewStatus find_program(Vm* vm, KovaKviewSection programs, uint32_t id, Program* out) {
    const uint8_t* entry = programs.bytes;
    for (uint32_t i = 0; i < programs.count; ++i, entry += PROGRAM_ENTRY_SIZE) {
        if (u32(entry) == id) {
            *out = program_at(programs, entry);
            return KOVA_KVIEW_OK;
        }
        const KovaKviewStatus status = charge(vm, 1);
        if (status != KOVA_KVIEW_OK) return status;
    }
    return KOVA_KVIEW_MODULE_REJECTED;
}

static KovaKviewStatus assign_scope(Vm* vm, KovaKviewScopeKind kind, uint64_t key,
                                     const KovaKviewScope** out) {
    Activation* active = vm->active;
    KovaKviewScope* scope = arena_alloc(vm, sizeof(*scope), _Alignof(KovaKviewScope));
    if (!scope) return KOVA_KVIEW_ARENA_FULL;
    *scope = (KovaKviewScope){active->parent->scope, key, active->slot, kind};
    *out = scope;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus key_slot(Vm* vm, const KovaKviewScope** keys, size_t mask,
                                uint64_t key, size_t* out) {
    /* Mix both halves of the key before masking, then probe linearly. */
    uint64_t hash = key;
    hash = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    hash = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
    size_t i = (size_t)(hash ^ (hash >> 31)) & mask;
    while (keys[i]) {
        const KovaKviewStatus status = charge(vm, 1);
        if (status != KOVA_KVIEW_OK) return status;
        if (keys[i]->key == key) return KOVA_KVIEW_DUPLICATE_KEY;
        i = (i + 1) & mask;
    }
    *out = i;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus grow_keys(Vm* vm, Activation* active, size_t old_capacity) {
    if (old_capacity > SIZE_MAX / 2 / sizeof(*active->keys)) return KOVA_KVIEW_ARENA_FULL;
    const size_t capacity = old_capacity ? old_capacity * 2 : 2;
    KovaKviewStatus status = charge(vm, old_capacity);
    if (status != KOVA_KVIEW_OK) return status;
    const KovaKviewScope** keys = arena_alloc(vm, capacity * sizeof(*keys),
                                              _Alignof(const KovaKviewScope*));
    if (!keys) return KOVA_KVIEW_ARENA_FULL;
    for (size_t i = 0; i < capacity; ++i) keys[i] = NULL;
    for (size_t i = 0; i < old_capacity; ++i) {
        const KovaKviewScope* scope = active->keys[i];
        if (!scope) continue;
        size_t slot;
        status = key_slot(vm, keys, capacity - 1, scope->key, &slot);
        if (status != KOVA_KVIEW_OK) return status;
        keys[slot] = scope;
    }
    active->keys = keys;
    active->key_mask = capacity - 1;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus each_iteration(Vm* vm) {
    Activation* active = vm->active;
    KovaKviewStatus status = charge(vm, 1);
    if (status != KOVA_KVIEW_OK) return status;
    uint64_t key = active->ordinal;
    if (!vm->host->each_key)
        return assign_scope(vm, KOVA_KVIEW_EACH_SCOPE, key, &active->scope);

    const KovaKviewLocation each = {active->parent->scope, active->slot};
    if (!vm->host->each_key(vm->host->context, each, active->ordinal, &key))
        return KOVA_KVIEW_BINDING_ERROR;
    const size_t capacity = active->keys ? active->key_mask + 1 : 0;
    if (active->ordinal >= capacity / 2) {
        status = grow_keys(vm, active, capacity);
        if (status != KOVA_KVIEW_OK) return status;
    }
    size_t i;
    status = key_slot(vm, active->keys, active->key_mask, key, &i);
    if (status != KOVA_KVIEW_OK) return status;
    status = assign_scope(vm, KOVA_KVIEW_EACH_SCOPE, key, &active->scope);
    if (status == KOVA_KVIEW_OK) active->keys[i] = active->scope;
    return status;
}

static KovaKviewStatus push_call(Vm* vm, KovaKviewBinding binding, Program program, uint32_t slot,
                                 KovaKviewScopeKind kind, uint64_t key, uint32_t count) {
    KovaKviewStatus status = enter_depth(vm);
    if (status != KOVA_KVIEW_OK) return status;
    if (vm->call_depth == STACK_LIMIT) return KOVA_KVIEW_DEPTH_LIMIT;

    Activation* active = vm->free_activation;
    if (active) {
        vm->free_activation = active->parent;
    } else {
        active = arena_alloc(vm, sizeof(*active), _Alignof(Activation));
        if (!active) return KOVA_KVIEW_ARENA_FULL;
    }
    *active = (Activation){
        .parent = vm->active, .binding = binding, .program = program, .pc = program.start,
        .slot = slot, .count = count,
    };
    vm->active = active;
    ++vm->call_depth;
    if (kind != KOVA_KVIEW_EACH_SCOPE) return assign_scope(vm, kind, key, &active->scope);

    return each_iteration(vm);
}

static KovaKviewStatus finish_call(Vm* vm) {
    Activation* active = vm->active;
    leave_depth(vm);
    if (active->count && ++active->ordinal < active->count) {
        const KovaKviewStatus status = enter_depth(vm);
        if (status != KOVA_KVIEW_OK) return status;
        active->pc = active->program.start;
        return each_iteration(vm);
    }
    vm->active = active->parent;
    active->parent = vm->free_activation;
    vm->free_activation = active;
    --vm->call_depth;
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus structure(Vm* vm, unsigned opcode, const uint8_t* p) {
    const KovaKviewBinding* binding = &vm->active->binding;
    const uint32_t slot = u32(p + 1);
    uint32_t target = u32(p + 5);
    if (opcode == INVOKE_CHILD) {
        const uint8_t* record = binding->module->children.bytes + (size_t)target * IMPORT_SIZE;
        const KovaKviewLocation call = {vm->active->scope, slot};
        const uint64_t id = u64(record);
        KovaKviewBinding child = {0};
        if (!vm->host->resolve_child ||
            !vm->host->resolve_child(vm->host->context, call, id, u64(record + 8), &child) ||
            !child.module || child.module->mode != binding->module->mode)
            return KOVA_KVIEW_BINDING_ERROR;
        const KovaKviewSection programs = child.module->programs;
        return push_call(vm, child, program_at(programs, programs.bytes), slot,
                         KOVA_KVIEW_CHILD_SCOPE, id, 0);
    }

    if (vm->value_count != 1) return KOVA_KVIEW_BINDING_ERROR;
    const KovaKviewValue value = vm->values[--vm->value_count];
    uint32_t count = 0;
    KovaKviewScopeKind kind = KOVA_KVIEW_WHEN_SCOPE;
    if (opcode == WHEN) {
        if (value.codec != KOVA_KVIEW_BOOL) return KOVA_KVIEW_BINDING_ERROR;
        if (!value.bits) target = u32(p + 9);
        if (target == UINT32_MAX) return KOVA_KVIEW_OK;
    } else {
        if (value.codec != KOVA_KVIEW_U32) return KOVA_KVIEW_BINDING_ERROR;
        count = (uint32_t)value.bits;
        if (!count) return KOVA_KVIEW_OK;
        kind = KOVA_KVIEW_EACH_SCOPE;
    }
    Program program;
    const KovaKviewStatus status = find_program(vm, binding->module->programs, target, &program);
    if (status != KOVA_KVIEW_OK) return status;
    if (count && !vm->host->each_key && program.start == program.end) {
        /* A positional empty template has no per-item output or hooks. */
        const KovaKviewStatus depth = enter_depth(vm);
        if (depth != KOVA_KVIEW_OK) return depth;
        leave_depth(vm);
        return charge(vm, count);
    }
    return push_call(vm, *binding, program, slot, kind, target, count);
}

static KovaKviewStatus instruction(Vm* vm) {
    /* Widths exclude the opcode byte. Admission verifies operand semantics. */
    static const uint8_t widths[] = {
        [OPEN_NODE] = 11, [SET_LITERAL_PROPERTY] = 16, [SET_PLATFORM_PROPERTY] = 17,
        [WRITE_PROPERTY] = 5, [BIND_EVENT] = 8, [WHEN] = 13, [EACH] = 9, [INVOKE_CHILD] = 9,
        [PUSH_LITERAL] = 12, [READ_FIELD] = 4, [READ_SIGNAL] = 4, [DISPATCH_THUNK] = 4,
        [CONCAT] = 0,
    };
    Activation* active = vm->active;
    const unsigned opcode = *active->pc++;
    const uint8_t* p = active->pc;
    if (opcode >= sizeof(widths) || widths[opcode] > (size_t)(active->program.end - p))
        return KOVA_KVIEW_MODULE_REJECTED;
    active->pc += widths[opcode];

    switch (opcode) {
        case OPEN_NODE: return open_node(vm, p);
        case CLOSE_NODE: {
            KovaKviewOp op = vm->ops[vm->nodes[--vm->node_depth]];
            op.kind = KOVA_KVIEW_CLOSE_NODE;
            leave_depth(vm);
            return emit(vm, op);
        }
        case SET_LITERAL_PROPERTY: return literal_property(vm, p);
        case SET_PLATFORM_PROPERTY:
            return (vm->host->platform_mask & p[0]) ? literal_property(vm, p + 1) : KOVA_KVIEW_OK;
        case WRITE_PROPERTY:
            if (vm->value_count != 1 || vm->values[0].codec != (KovaKviewCodec)u16(p + 3))
                return KOVA_KVIEW_BINDING_ERROR;
            vm->value_count = 0;
            return property(vm, u16(p), p[2], vm->values[0]);
        case BIND_EVENT: return bind_event(vm, p);
        case WHEN: case EACH: case INVOKE_CHILD:
            return structure(vm, opcode, p);
        default:
            return opcode >= PUSH_LITERAL ? expression(vm, opcode, p) : KOVA_KVIEW_MODULE_REJECTED;
    }
}

KovaKviewStatus kova_kview_execute(const KovaKviewBinding* binding, const KovaKviewHost* host,
                                  KovaViewBudget* budget, void* arena, size_t arena_size,
                                  KovaKviewFrame* out) {
    if (!out) return KOVA_KVIEW_INVALID_ARGUMENT;
    *out = (KovaKviewFrame){0};
    if (!binding || !binding->module || !host || !arena ||
        (binding->module->mode != MODE_NATIVE && binding->module->mode != MODE_PACKAGE) ||
        (binding->module->mode == MODE_PACKAGE && !budget))
        return KOVA_KVIEW_INVALID_ARGUMENT;

    const size_t misalignment = (uintptr_t)arena % _Alignof(KovaKviewOp);
    const size_t padding = misalignment ? _Alignof(KovaKviewOp) - misalignment : 0;
    if (padding > arena_size) return KOVA_KVIEW_ARENA_FULL;
    const KovaKviewSection programs = binding->module->programs;
    const Program program = program_at(programs, programs.bytes);
    Activation root = {.binding = *binding, .program = program, .pc = program.start};
    KovaKviewValue values[16];
    size_t nodes[16];
    KovaViewBudget pending;
    if (budget) {
        pending = *budget;
        pending.live_view_nodes = 0;
    }
    Vm vm = {
        .host = host, .budget = budget ? &pending : NULL, .generation = host->generation,
        .arena = arena, .capacity = arena_size, .front = padding, .back = arena_size,
        .ops = (KovaKviewOp*)((uint8_t*)arena + padding),
        .values = values, .value_capacity = sizeof(values) / sizeof(values[0]),
        .nodes = nodes, .node_capacity = sizeof(nodes) / sizeof(nodes[0]),
        .active = &root,
    };
    KovaKviewStatus status = KOVA_KVIEW_OK;
    while (status == KOVA_KVIEW_OK) {
        if (vm.active->pc == vm.active->program.end) {
            if (vm.active == &root) break;
            status = finish_call(&vm);
        } else {
            status = charge(&vm, 1);
            if (status == KOVA_KVIEW_OK) status = instruction(&vm);
        }
    }

    if (status == KOVA_KVIEW_OK && host->generation != vm.generation)
        status = KOVA_KVIEW_STALE_EVENT;
    if (budget) {
        budget->event_steps_used = pending.event_steps_used;
        if (status == KOVA_KVIEW_OK) budget->live_view_nodes = pending.live_view_nodes;
    }
    vm.stats.arena_bytes_used = vm.front + (vm.capacity - vm.back);
    out->stats = vm.stats;
    if (status == KOVA_KVIEW_OK) {
        out->ops = vm.op_count ? vm.ops : NULL;
        out->op_count = vm.op_count;
    }
    return status;
}

KovaKviewStatus kova_kview_dispatch_event(const KovaKviewHost* host, KovaViewBudget* budget,
                                         const KovaKviewOp* op,
                                         const KovaKviewValue* args, size_t arg_count) {
    if (!host || !op || op->kind != KOVA_KVIEW_BIND_EVENT || (op->data.event.sandboxed && !budget))
        return KOVA_KVIEW_INVALID_ARGUMENT;
    const KovaKviewEvent event = op->data.event;
    if (event.generation != host->generation) return KOVA_KVIEW_STALE_EVENT;
    if (budget) {
        const KovaViewBudgetStatus status = kova_view_budget_charge_steps(budget, 1);
        if (status != KOVA_VBUDGET_OK) return (KovaKviewStatus)status;
    }
    KovaKviewCallback callback;
    if (!resolve_callback(host, event.callback_id, event.signature_id, KOVA_KVIEW_EVENT_VOID,
                          event.sandboxed, &callback) ||
        callback.result_codec || !valid_args(&callback, args, arg_count))
        return KOVA_KVIEW_BINDING_ERROR;
    if (event.generation != host->generation) return KOVA_KVIEW_STALE_EVENT;
    return callback.invoke(host->context, op->location, args, arg_count, NULL)
               ? KOVA_KVIEW_OK : KOVA_KVIEW_BINDING_ERROR;
}

static size_t align_up_8(size_t n) {
    return (n + 7u) & ~(size_t)7u;
}

static uint8_t op_operand_width(unsigned opcode, bool* valid) {
    static const uint8_t widths[] = {
        [OPEN_NODE] = 11, [CLOSE_NODE] = 0, [SET_LITERAL_PROPERTY] = 16,
        [SET_PLATFORM_PROPERTY] = 17, [WRITE_PROPERTY] = 5, [BIND_EVENT] = 8,
        [WHEN] = 13, [EACH] = 9, [INVOKE_CHILD] = 9,
        [PUSH_LITERAL] = 12, [READ_FIELD] = 4, [READ_SIGNAL] = 4, [DISPATCH_THUNK] = 4,
        [CONCAT] = 0,
    };
    if (opcode == 0 || opcode >= sizeof(widths) || (opcode > INVOKE_CHILD && opcode < PUSH_LITERAL)) {
        *valid = false;
        return 0;
    }
    *valid = true;
    return widths[opcode];
}

typedef struct {
    uint32_t slot;
    uint8_t primitive;
    uint8_t tier;
    uint8_t boundary;
} IndexedNodeCtx;

static void add_unique_field(uint32_t* list, size_t* count, uint32_t field_idx) {
    for (size_t i = 0; i < *count; ++i) {
        if (list[i] == field_idx) return;
    }
    if (*count < STACK_LIMIT) list[(*count)++] = field_idx;
}

KovaKviewStatus kova_kview_build_index(const KovaKviewModule* module,
                                      void* storage, size_t storage_size,
                                      KovaKviewReactiveIndex* out,
                                      size_t* out_required_bytes) {
    if (out) *out = (KovaKviewReactiveIndex){0};
    if (out_required_bytes) *out_required_bytes = 0;
    if (!module || (module->mode != MODE_NATIVE && module->mode != MODE_PACKAGE) ||
        !module->programs.count || (!storage && storage_size != 0) ||
        (!out && !out_required_bytes))
        return KOVA_KVIEW_INVALID_ARGUMENT;

    const uint32_t field_count = module->fields.count;
    const uint32_t string_count = module->strings.count;
    uint32_t site_count = 0;
    size_t edge_count = 0;
    bool has_child_views = false;

    IndexedNodeCtx node_stack[STACK_LIMIT];
    uint32_t expr_fields[STACK_LIMIT];

    for (uint32_t prog_idx = 0; prog_idx < module->programs.count; ++prog_idx) {
        const uint8_t* entry = module->programs.bytes + (size_t)prog_idx * PROGRAM_ENTRY_SIZE;
        const Program prog = program_at(module->programs, entry);
        if (prog.start < module->programs.bytes ||
            prog.end > module->programs.bytes + module->programs.length ||
            prog.start > prog.end)
            return KOVA_KVIEW_MODULE_REJECTED;

        size_t depth = 0;
        size_t ef_count = 0;
        bool in_expr = false;
        const uint8_t* pc = prog.start;
        while (pc < prog.end) {
            const unsigned opcode = *pc++;
            bool valid = false;
            const uint8_t w = op_operand_width(opcode, &valid);
            if (!valid || w > (size_t)(prog.end - pc)) return KOVA_KVIEW_MODULE_REJECTED;
            const uint8_t* p = pc;
            pc += w;

            if (opcode >= PUSH_LITERAL) {
                in_expr = true;
                if (opcode == READ_FIELD || opcode == READ_SIGNAL) {
                    const uint32_t f = u32(p);
                    if (f >= field_count) return KOVA_KVIEW_MODULE_REJECTED;
                    add_unique_field(expr_fields, &ef_count, f);
                }
                continue;
            }
            switch (opcode) {
                case OPEN_NODE:
                    if (depth == STACK_LIMIT) return KOVA_KVIEW_DEPTH_LIMIT;
                    node_stack[depth++] = (IndexedNodeCtx){u32(p + 3), p[0], p[1], p[2]};
                    break;
                case CLOSE_NODE:
                    if (!depth) return KOVA_KVIEW_MODULE_REJECTED;
                    --depth;
                    break;
                case WRITE_PROPERTY:
                    if (!in_expr || !depth) return KOVA_KVIEW_MODULE_REJECTED;
                    if (prog_idx == 0) {
                        if (site_count == UINT32_MAX) return KOVA_KVIEW_ARENA_FULL;
                        ++site_count;
                        edge_count += ef_count;
                    }
                    ef_count = 0;
                    in_expr = false;
                    break;
                case WHEN: case EACH:
                    ef_count = 0;
                    in_expr = false;
                    break;
                case INVOKE_CHILD:
                    has_child_views = true;
                    break;
                default:
                    break;
            }
        }
        if (depth != 0) return KOVA_KVIEW_MODULE_REJECTED;
    }

    const size_t sites_bytes = align_up_8((size_t)site_count * sizeof(KovaKviewReactiveSite));
    const size_t offsets_bytes = align_up_8(((size_t)field_count + 1u) * sizeof(uint32_t));
    const size_t indices_bytes = align_up_8(edge_count * sizeof(uint32_t));
    const size_t struct_bytes = align_up_8((size_t)field_count * sizeof(uint8_t));
    const size_t str_bytes = align_up_8((size_t)string_count * sizeof(uint32_t));
    const size_t total_required = 8u + sites_bytes + offsets_bytes + indices_bytes + struct_bytes + str_bytes;

    if (out_required_bytes) *out_required_bytes = total_required;
    if (!storage) return out ? KOVA_KVIEW_INVALID_ARGUMENT : KOVA_KVIEW_OK;
    if (storage_size < total_required) return KOVA_KVIEW_ARENA_FULL;
    if (!out) return KOVA_KVIEW_OK;

    const uintptr_t raw = (uintptr_t)storage;
    const size_t align_pad = (8u - (raw & 7u)) & 7u;
    uint8_t* cursor = (uint8_t*)storage + align_pad;

    KovaKviewReactiveSite* sites = (KovaKviewReactiveSite*)cursor;
    cursor += sites_bytes;
    uint32_t* signal_offsets = (uint32_t*)cursor;
    cursor += offsets_bytes;
    uint32_t* site_indices = (uint32_t*)cursor;
    cursor += indices_bytes;
    uint8_t* structural_fields = (uint8_t*)cursor;
    cursor += struct_bytes;
    uint32_t* string_offsets = (uint32_t*)cursor;

    memset(signal_offsets, 0, ((size_t)field_count + 1u) * sizeof(uint32_t));
    if (field_count) memset(structural_fields, 0, field_count);

    const uint8_t* str_p = module->strings.bytes;
    const uint8_t* str_end = str_p + module->strings.length;
    for (uint32_t i = 0; i < string_count; ++i) {
        if ((size_t)(str_end - str_p) < 4u) return KOVA_KVIEW_MODULE_REJECTED;
        const uint32_t len = u32(str_p);
        if (len > (size_t)(str_end - str_p - 4u)) return KOVA_KVIEW_MODULE_REJECTED;
        string_offsets[i] = (uint32_t)(str_p - module->strings.bytes);
        str_p += 4u + len;
    }

    /* Pass 2a: populate sites[], structural_fields[], and per-field degree counts. */
    for (uint32_t prog_idx = 0; prog_idx < module->programs.count; ++prog_idx) {
        const Program prog = program_at(module->programs,
                                        module->programs.bytes + (size_t)prog_idx * PROGRAM_ENTRY_SIZE);
        size_t depth = 0;
        size_t ef_count = 0;
        uint32_t expr_start = 0;
        bool in_expr = false;
        uint32_t s_idx = 0;
        const uint8_t* pc = prog.start;
        while (pc < prog.end) {
            const uint32_t offset = (uint32_t)(pc - prog.start);
            const unsigned opcode = *pc++;
            bool valid = false;
            const uint8_t w = op_operand_width(opcode, &valid);
            const uint8_t* p = pc;
            pc += w;

            if (opcode >= PUSH_LITERAL) {
                if (!in_expr) {
                    in_expr = true;
                    expr_start = offset;
                }
                if (opcode == READ_FIELD || opcode == READ_SIGNAL) {
                    const uint32_t f = u32(p);
                    add_unique_field(expr_fields, &ef_count, f);
                    if (prog_idx > 0) structural_fields[f] = 1;
                }
                continue;
            }
            if (opcode == OPEN_NODE) {
                node_stack[depth++] = (IndexedNodeCtx){u32(p + 3), p[0], p[1], p[2]};
            } else if (opcode == CLOSE_NODE) {
                --depth;
            } else if (opcode == WRITE_PROPERTY) {
                if (prog_idx == 0) {
                    const IndexedNodeCtx ctx = node_stack[depth - 1];
                    sites[s_idx++] = (KovaKviewReactiveSite){
                        .expr_offset = expr_start,
                        .end_offset = (uint32_t)(pc - prog.start),
                        .structural_slot_id = ctx.slot,
                        .primitive = ctx.primitive,
                        .node_dirty_tier = ctx.tier,
                        .boundary_flags = ctx.boundary,
                    };
                    for (size_t i = 0; i < ef_count; ++i) ++signal_offsets[expr_fields[i] + 1u];
                }
                ef_count = 0;
                in_expr = false;
            } else if (opcode == WHEN || opcode == EACH) {
                for (size_t i = 0; i < ef_count; ++i) structural_fields[expr_fields[i]] = 1;
                ef_count = 0;
                in_expr = false;
            }
        }
    }

    for (uint32_t f = 0; f < field_count; ++f) {
        signal_offsets[f + 1u] += signal_offsets[f];
    }

    /* Pass 2b: fill CSR site_indices[] in ascending site order, then shift row pointers. */
    if (edge_count > 0) {
        const Program root_prog = program_at(module->programs, module->programs.bytes);
        size_t ef_count = 0;
        uint32_t s_idx = 0;
        const uint8_t* pc = root_prog.start;
        while (pc < root_prog.end) {
            const unsigned opcode = *pc++;
            bool valid = false;
            const uint8_t w = op_operand_width(opcode, &valid);
            const uint8_t* p = pc;
            pc += w;
            if (opcode >= PUSH_LITERAL) {
                if (opcode == READ_FIELD || opcode == READ_SIGNAL) {
                    add_unique_field(expr_fields, &ef_count, u32(p));
                }
            } else if (opcode == WRITE_PROPERTY) {
                for (size_t i = 0; i < ef_count; ++i) {
                    const uint32_t f = expr_fields[i];
                    site_indices[signal_offsets[f]++] = s_idx;
                }
                ++s_idx;
                ef_count = 0;
            } else if (opcode == WHEN || opcode == EACH) {
                ef_count = 0;
            }
        }
        for (uint32_t f = field_count; f > 0; --f) {
            signal_offsets[f] = signal_offsets[f - 1u];
        }
        signal_offsets[0] = 0;
    }

    *out = (KovaKviewReactiveIndex){
        .module = module,
        .sites = site_count ? sites : NULL,
        .site_count = site_count,
        .signal_offsets = signal_offsets,
        .site_indices = edge_count ? site_indices : NULL,
        .structural_fields = field_count ? structural_fields : NULL,
        .string_offsets = string_count ? string_offsets : NULL,
        .field_count = field_count,
        .has_child_views = has_child_views,
    };
    return KOVA_KVIEW_OK;
}

static KovaKviewStatus execute_site(Vm* vm, Activation* root_act, const uint8_t* root_start,
                                    const KovaKviewReactiveSite* site) {
    const KovaKviewOp site_node = {
        .location = {NULL, site->structural_slot_id},
        .kind = KOVA_KVIEW_CREATE_NODE,
        .primitive = site->primitive,
        .dirty_tier = site->node_dirty_tier,
        .boundary_flags = site->boundary_flags,
    };
    vm->current_node_override = &site_node;
    vm->value_count = 0;
    root_act->program = (Program){root_start + site->expr_offset, root_start + site->end_offset};
    root_act->pc = root_act->program.start;
    while (root_act->pc < root_act->program.end) {
        KovaKviewStatus status = charge(vm, 1);
        if (status != KOVA_KVIEW_OK) return status;
        status = instruction(vm);
        if (status != KOVA_KVIEW_OK) return status;
    }
    return KOVA_KVIEW_OK;
}

KovaKviewStatus kova_kview_execute_dirty(const KovaKviewBinding* binding,
                                        const KovaKviewReactiveIndex* index,
                                        const KovaKviewHost* host,
                                        const uint32_t* dirty_field_indices,
                                        size_t dirty_count,
                                        KovaViewBudget* budget,
                                        void* arena, size_t arena_size,
                                        KovaKviewFrame* out,
                                        bool* out_full_frame) {
    if (out_full_frame) *out_full_frame = false;
    if (!out) return KOVA_KVIEW_INVALID_ARGUMENT;
    *out = (KovaKviewFrame){0};
    if (!binding || !binding->module || !index || index->module != binding->module ||
        !host || !arena || (dirty_count && !dirty_field_indices) ||
        (binding->module->mode != MODE_NATIVE && binding->module->mode != MODE_PACKAGE) ||
        (binding->module->mode == MODE_PACKAGE && !budget))
        return KOVA_KVIEW_INVALID_ARGUMENT;

    for (size_t i = 0; i < dirty_count; ++i) {
        if (dirty_field_indices[i] >= index->field_count) return KOVA_KVIEW_INVALID_ARGUMENT;
    }

    if (dirty_count == 0) {
        return KOVA_KVIEW_OK;
    }

    bool needs_full = index->has_child_views;
    if (!needs_full) {
        for (size_t i = 0; i < dirty_count; ++i) {
            if (index->structural_fields[dirty_field_indices[i]]) {
                needs_full = true;
                break;
            }
        }
    }
    if (needs_full) {
        if (out_full_frame) *out_full_frame = true;
        return kova_kview_execute(binding, host, budget, arena, arena_size, out);
    }

    const size_t misalignment = (uintptr_t)arena % _Alignof(KovaKviewOp);
    const size_t padding = misalignment ? _Alignof(KovaKviewOp) - misalignment : 0;
    if (padding > arena_size) return KOVA_KVIEW_ARENA_FULL;

    const Program full_root = program_at(binding->module->programs, binding->module->programs.bytes);
    Activation root = {.binding = *binding, .program = full_root, .pc = full_root.start};
    KovaKviewValue values[16];
    KovaViewBudget pending;
    if (budget) pending = *budget;

    Vm vm = {
        .host = host, .budget = budget ? &pending : NULL, .generation = host->generation,
        .arena = arena, .capacity = arena_size, .front = padding, .back = arena_size,
        .ops = (KovaKviewOp*)((uint8_t*)arena + padding),
        .values = values, .value_capacity = sizeof(values) / sizeof(values[0]),
        .active = &root,
        .string_offsets = index->string_offsets,
    };

    KovaKviewStatus status = KOVA_KVIEW_OK;
    if (dirty_count == 1) {
        const uint32_t f = dirty_field_indices[0];
        const uint32_t begin = index->signal_offsets[f];
        const uint32_t end = index->signal_offsets[f + 1u];
        for (uint32_t k = begin; k < end && status == KOVA_KVIEW_OK; ++k) {
            const uint32_t s_idx = index->site_indices[k];
            status = execute_site(&vm, &root, full_root.start, &index->sites[s_idx]);
        }
    } else if (index->site_count > 0) {
        const size_t words = ((size_t)index->site_count + 63u) / 64u;
        uint64_t* mask = arena_alloc(&vm, words * sizeof(uint64_t), _Alignof(uint64_t));
        if (!mask) {
            status = KOVA_KVIEW_ARENA_FULL;
        } else {
            memset(mask, 0, words * sizeof(uint64_t));
            for (size_t i = 0; i < dirty_count; ++i) {
                const uint32_t f = dirty_field_indices[i];
                const uint32_t begin = index->signal_offsets[f];
                const uint32_t end = index->signal_offsets[f + 1u];
                for (uint32_t k = begin; k < end; ++k) {
                    const uint32_t s_idx = index->site_indices[k];
                    mask[s_idx >> 6] |= UINT64_C(1) << (s_idx & 63u);
                }
            }
            for (size_t w = 0; w < words && status == KOVA_KVIEW_OK; ++w) {
                uint64_t bits = mask[w];
                while (bits && status == KOVA_KVIEW_OK) {
                    unsigned bit_idx = 0;
                    uint64_t tmp = bits;
                    while ((tmp & 1u) == 0u) {
                        tmp >>= 1u;
                        ++bit_idx;
                    }
                    bits &= bits - 1u;
                    const uint32_t s_idx = (uint32_t)((w << 6) | bit_idx);
                    status = execute_site(&vm, &root, full_root.start, &index->sites[s_idx]);
                }
            }
        }
    }

    if (status == KOVA_KVIEW_OK && host->generation != vm.generation)
        status = KOVA_KVIEW_STALE_EVENT;
    if (budget) {
        budget->event_steps_used = pending.event_steps_used;
        /* Preserve budget->live_view_nodes across incremental non-structural patches. */
    }
    vm.stats.arena_bytes_used = vm.front + (vm.capacity - vm.back);
    out->stats = vm.stats;
    if (status == KOVA_KVIEW_OK) {
        out->ops = vm.op_count ? vm.ops : NULL;
        out->op_count = vm.op_count;
    }
    return status;
}
