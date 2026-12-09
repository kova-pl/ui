#include "kova/runtime/rt_kview_vm.h"
#include "kova/runtime/sdk_types.h"
#include "kova/view_backend/agent_schema.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>

#ifndef __has_feature
#define __has_feature(feature) 0
#endif
#if !defined(_WIN32) && (__has_feature(address_sanitizer) || defined(__SANITIZE_ADDRESS__))
#define KVIEW_ASAN_HEAP_HOOKS 1
#include <atomic>
#if __has_include(<sanitizer/allocator_interface.h>)
#include <sanitizer/allocator_interface.h>
#else
// GCC's libasan exports this hook even when its development headers omit it.
extern "C" int __sanitizer_install_malloc_and_free_hooks(
    void (*)(const volatile void*, size_t), void (*)(const volatile void*));
#define SANITIZER_CDECL
#endif
#endif

namespace {

using namespace kova::view_backend;
using enum CodecId;
using enum DirtyTier;
using enum ExprOp;
using enum PrimitiveKind;

constexpr uint64_t owner_id = 411;
using Bytes = std::vector<uint8_t>;
using Arena = std::array<std::byte, 32768>;

#if defined(KVIEW_ASAN_HEAP_HOOKS)
static_assert(std::atomic<bool>::is_always_lock_free && std::atomic<size_t>::is_always_lock_free);
std::atomic<bool> watch_heap{false};
std::atomic<size_t> heap_calls{0};

void SANITIZER_CDECL allocation(const volatile void* ptr, size_t) {
    if (ptr && watch_heap.load(std::memory_order_relaxed))
        heap_calls.fetch_add(1, std::memory_order_relaxed);
}

void SANITIZER_CDECL deallocation(const volatile void*) {}
#endif

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Verification {
    ViewHostRegistry registry;
    unsigned calls = 0;
    bool sandbox = false;
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    std::string diagnostic;
    std::string_view sidecar;
};

bool verify(void* context, const uint8_t* bytes, size_t size, bool sandbox) {
    auto& verification = *static_cast<Verification*>(context);
    ++verification.calls;
    verification.sandbox = sandbox;
    verification.bytes = bytes;
    verification.size = size;
    auto result = verify_kview_module({bytes, size}, verification.registry, sandbox, verification.sidecar);
    verification.diagnostic = std::move(result.diagnostic);
    return bool(result);
}

ViewHirUnit unit(std::vector<FieldImport> fields = {}) {
    ViewHirUnit hir;
    hir.target_abi_id = target_abi_id(sizeof(void*));
    hir.state_layout_fingerprint = compute_state_layout_fingerprint(hir.target_abi_id, fields);
    hir.field_imports = std::move(fields);
    return hir;
}

Verification verifier_for(const ViewHirUnit& hir) {
    Verification verification;
    verification.registry.target_abi_id = hir.target_abi_id;
    verification.registry.state_layout_fingerprint = hir.state_layout_fingerprint;
    verification.registry.field_imports = hir.field_imports;
    verification.registry.child_imports = hir.child_imports;
    return verification;
}

KovaKviewModule native_module(const Bytes& bytes, Verification& verification) {
    KovaKviewModule module{};
    const auto status = kova_kview_prepare_native(&module, bytes.data(), bytes.size(),
                                                 verify, &verification);
    if (status != KOVA_KVIEW_OK)
        throw std::runtime_error("Native module rejected: " + verification.diagnostic);
    check(!verification.sandbox, "native verifier receives native mode");
    return module;
}

ViewNode node(uint32_t slot, PrimitiveKind kind) {
    ViewNode result;
    result.structural_slot_id = slot;
    result.primitive = kind;
    return result;
}

void test_agent_module_admission() {
    auto hir = unit();
    hir.templates = {{1, {node(1, Input)}}};
    const auto legacy = encode_kview_module(hir);
    auto verification = verifier_for(hir);
    (void)native_module(legacy, verification);
    auto minor_one = legacy;
    minor_one[6] = 1;
    (void)native_module(minor_one, verification);

    hir.agent_descriptors.push_back({
        .template_id = 1, .structural_slot_id = 1, .component_kind = "input",
        .label = "Project name", .origin = AgentValueOrigin::Public,
    });
    const auto artifact = encode_kview_agent_artifact(hir);
    check(KviewModuleView::read(artifact.view).section(SectionTag::AGNT).has_value(), "AGNT fixture");
    verification.sidecar = artifact.sidecar;
    const auto module = native_module(artifact.view, verification);
    check(verification.calls == 3 && module.programs.count == 1,
          "native prepare admits KVW1 1.1 with a verified AGNT sidecar");

    KovaKviewModule rejected{};
    verification.sidecar = {};
    check(kova_kview_prepare_native(&rejected, artifact.view.data(), artifact.view.size(),
                                   verify, &verification) == KOVA_KVIEW_MODULE_REJECTED &&
          verification.calls == 4 && !rejected.programs.bytes,
          "native prepare rejects AGNT when the verifier has no sidecar");

    auto unsupported = artifact.view;
    unsupported[6] = kKviewMinor + 1;
    check(kova_kview_prepare_native(&rejected, unsupported.data(), unsupported.size(),
                                   verify, &verification) == KOVA_KVIEW_MODULE_REJECTED &&
          verification.calls == 4, "native prepare rejects unsupported minor before verification");
}

PropertyWrite text_prop(std::string text) {
    return {PropertyId::Text, DIRTY_LAYOUT, {GermanString24, 0, std::move(text)}};
}

ViewNode text_node(uint32_t slot, const char* text) {
    auto result = node(slot, Text);
    result.props.push_back(text_prop(text));
    return result;
}

ExprInstruction scalar(CodecId codec, uint64_t bits) {
    return {Literal, {codec, bits, {}}, 0};
}

ExprInstruction string(std::string text) {
    return {Literal, {GermanString24, 0, std::move(text)}, 0};
}

ExprInstruction expr(ExprOp opcode, uint32_t import_idx = 0) {
    return {opcode, {}, import_idx};
}

ReactiveBinding as_text(std::vector<ExprInstruction> expression) {
    return {PropertyId::Text, DIRTY_LAYOUT, std::move(expression)};
}

std::span<const KovaKviewOp> ops(const KovaKviewFrame& frame) {
    return {frame.ops, frame.op_count};
}

std::vector<std::string_view> text_ops(const KovaKviewFrame& frame) {
    std::vector<std::string_view> text;
    for (const auto& op : ops(frame)) {
        if (op.kind == KOVA_KVIEW_SET_TEXT)
            text.emplace_back(op.data.value.text.data, op.data.value.text.length);
    }
    return text;
}

const KovaKviewOp& prop(const KovaKviewFrame& frame, PropertyId id) {
    const auto it = std::ranges::find_if(ops(frame), [id](const KovaKviewOp& op) {
        return op.kind == KOVA_KVIEW_SET_PROP && op.property_id == static_cast<uint16_t>(id);
    });
    check(it != ops(frame).end(), "expected scalar property");
    return *it;
}

FieldImport field(uint32_t id, CodecId codec, size_t align, size_t offset, size_t width) {
    return {owner_id, id, codec, static_cast<uint16_t>(align), static_cast<uint32_t>(offset),
            static_cast<uint32_t>(width)};
}

uint64_t f32(float value) { return std::bit_cast<uint32_t>(value); }
uint64_t f64(double value) { return std::bit_cast<uint64_t>(value); }

void test_native_fields() {
    struct Owner {
        int64_t counter = -9007199254740993;
        bool draggable = true;
        kova_str_t short_text{};
        kova_str_t long_text{};
        int32_t signed32 = -28;
        uint32_t count = 4;
        uint64_t unsigned64 = UINT64_MAX - 1;
        float width = 1.75f;
        double height = 5.0;
        uint32_t backdrop = 7;
        uint64_t signal = 0xa123456789abcdef;
    } owner;
    static_assert(sizeof(kova_str_t) == 24);
    constexpr std::string_view short_text = "exactly 23 inline bytes";
    constexpr std::string_view long_text = "a longer string that is individually heap allocated";
    static_assert(short_text.size() == KOVA_STR_INLINE_CAP && long_text.size() > KOVA_STR_INLINE_CAP);
    std::memcpy(owner.short_text.u.sso.buf, short_text.data(), short_text.size());
    owner.short_text.u.sso.meta = static_cast<uint8_t>(short_text.size());
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(true, std::memory_order_relaxed);
#endif
    std::unique_ptr<char, decltype(&std::free)> backing(
        static_cast<char*>(std::malloc(long_text.size())), std::free);
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(false, std::memory_order_relaxed);
    check(heap_calls.load(std::memory_order_relaxed) > 0, "ASan hook observes heap allocation");
#endif
    check(bool(backing), "allocate long String backing");
    std::memcpy(backing.get(), long_text.data(), long_text.size());
    owner.long_text.u.view.ptr = reinterpret_cast<const uint8_t*>(backing.get());
    owner.long_text.u.view.len = static_cast<uint32_t>(long_text.size());
    owner.long_text.u.view.meta = KOVA_STR_TAG_ISLAND;

    auto hir = unit({
        field(1, I64, alignof(int64_t), offsetof(Owner, counter), sizeof(owner.counter)),
        field(2, Bool, alignof(bool), offsetof(Owner, draggable), sizeof(owner.draggable)),
        field(3, GermanString24, alignof(kova_str_t), offsetof(Owner, short_text), sizeof(kova_str_t)),
        field(4, GermanString24, alignof(kova_str_t), offsetof(Owner, long_text), sizeof(kova_str_t)),
        field(5, I32, alignof(int32_t), offsetof(Owner, signed32), sizeof(owner.signed32)),
        field(6, U32, alignof(uint32_t), offsetof(Owner, count), sizeof(owner.count)),
        field(7, U64, alignof(uint64_t), offsetof(Owner, unsigned64), sizeof(owner.unsigned64)),
        field(8, F32, alignof(float), offsetof(Owner, width), sizeof(owner.width)),
        field(9, F64, alignof(double), offsetof(Owner, height), sizeof(owner.height)),
        field(10, EnumTag32, alignof(uint32_t), offsetof(Owner, backdrop), sizeof(owner.backdrop)),
        field(11, SignalHandle8, alignof(uint64_t), offsetof(Owner, signal), sizeof(owner.signal)),
    });
    auto root = node(1, View);
    root.dirty_tier = DIRTY_TREE;
    root.boundary_flags = BOUNDARY_RELAYOUT_RIGID | BOUNDARY_REPAINT_LAYER;
    root.style_idx = 1;
    hir.style_constants = {{}, {{{PropertyId::Bg, DIRTY_PAINT, {U32, 0x123456ff, {}}},
                                 text_prop("style")}}};
    root.props = {text_prop("literal")};
    root.platform_bags = {{PLATFORM_SIM, {text_prop("sim")}},
                          {PLATFORM_WEB, {text_prop("web")}}};
    root.rx_bindings = {
        as_text({expr(ReadField, 0), expr(ToString), string(" count"), expr(Concat)}),
        {PropertyId::WindowDrag, DIRTY_LAYOUT, {expr(ReadField, 1)}},
        as_text({expr(ReadField, 2)}),
        as_text({expr(ReadField, 3)}),
        as_text({expr(ReadField, 4), scalar(I32, 2), expr(Divide),
                 scalar(I32, 3), expr(Subtract), expr(ToString)}),
        {PropertyId::Items, DIRTY_TREE, {expr(ReadField, 5), scalar(U32, 2), expr(Multiply)}},
        as_text({expr(ReadField, 6), scalar(U64, 1), expr(Add), expr(ToString)}),
        {PropertyId::Width, DIRTY_LAYOUT, {expr(ReadField, 7), scalar(F32, f32(0.5f)), expr(Add)}},
        as_text({expr(ReadField, 8), scalar(F64, f64(2.0)), expr(Divide), expr(ToString)}),
        {PropertyId::Backdrop, DIRTY_PAINT, {expr(ReadField, 9)}},
        {PropertyId::Height, DIRTY_LAYOUT, {expr(ReadSignal, 10)}},
        {PropertyId::WhenBranch, DIRTY_TREE, {expr(ReadField, 2), string(std::string(short_text)), expr(Equal)}},
    };
    hir.templates = {{502, {std::move(root), node(2, Text), node(3, Image), node(4, Scroll),
                            node(5, VirtualList), node(6, Input), node(7, Canvas), node(8, Overlay)}}};
    KviewEncodeOptions encode_options;
    encode_options.html = KviewHtml{{"ssr"}, {".abc{}"}};
    encode_options.include_source_map = true;
    hir.templates[0].nodes[0].source_span = {"view.kova", 2, 7, 2, 20};
    const auto bytes = encode_kview_module(hir, encode_options);
    auto verification = verifier_for(hir);
    verification.registry.signal_value_codecs[{owner_id, 11}] = F32;
    const auto module = native_module(bytes, verification);
    KovaKviewBinding binding{&module, &owner, sizeof(owner), owner_id};
    KovaKviewHost host{};
    host.platform_mask = PLATFORM_SIM;
    host.read_signal = [](void*, KovaKviewLocation loc, uint64_t owner_type, uint32_t id,
                           uint64_t handle, KovaKviewValue* out) {
        if (loc.structural_slot_id != 1 || owner_type != owner_id || id != 11 ||
            handle != UINT64_C(0xa123456789abcdef)) return false;
        *out = {KOVA_KVIEW_F32, f32(9.5f), {"side data", 9}};
        return true;
    };

    alignas(KovaKviewOp) Arena arena;
    KovaKviewFrame frame{};
    auto execute = [&] {
        return kova_kview_execute(&binding, &host, nullptr, arena.data() + 1,
                                 arena.size() - 1, &frame);
    };
    check(execute() == KOVA_KVIEW_OK, "first native frame");
    const auto first = frame.stats;

#if defined(KVIEW_ASAN_HEAP_HOOKS)
    heap_calls.store(0, std::memory_order_relaxed);
    watch_heap.store(true, std::memory_order_relaxed);
#endif
    bool steady = true;
    for (unsigned i = 0; i < 64; ++i) {
        const auto status = execute();
        steady &= status == KOVA_KVIEW_OK && frame.stats.heap_allocs == 0 &&
                  frame.stats.nodes_emitted == first.nodes_emitted &&
                  frame.stats.steps_executed == first.steps_executed &&
                  frame.stats.arena_bytes_used == first.arena_bytes_used;
    }
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(false, std::memory_order_relaxed);
    check(heap_calls.load(std::memory_order_relaxed) == 0, "ASan observed no steady-state allocations");
#endif
    check(steady && first.nodes_emitted == 8 && first.steps_executed > 0 &&
              first.arena_bytes_used > frame.op_count * sizeof(KovaKviewOp),
          "steady-state native stats");
    check(reinterpret_cast<uintptr_t>(frame.ops) % alignof(KovaKviewOp) == 0, "aligned op records");

    backing.reset();
    owner.short_text = {};
    const std::array<std::string_view, 9> expected = {
        "style", "literal", "sim", "-9007199254740993 count", short_text, long_text,
        "-17", "18446744073709551615", "0x1.4p+1",
    };
    check(std::ranges::equal(text_ops(frame), expected), "owned text outlives native backing");
    for (const auto& op : ops(frame)) {
        if (op.kind != KOVA_KVIEW_SET_TEXT) continue;
        const auto text = op.data.value.text;
        const auto offset = reinterpret_cast<uintptr_t>(text.data) -
                            reinterpret_cast<uintptr_t>(arena.data());
        check(offset < arena.size() && text.length < arena.size() - offset &&
                  text.data[text.length] == '\0', "emitted text is arena-owned");
    }
    check(prop(frame, PropertyId::WindowDrag).data.value.bits == 1 &&
              prop(frame, PropertyId::Items).data.value.bits == 8 &&
              prop(frame, PropertyId::Width).data.value.bits == f32(2.25f) &&
              prop(frame, PropertyId::Height).data.value.bits == f32(9.5f) &&
              !prop(frame, PropertyId::Height).data.value.text.data &&
              prop(frame, PropertyId::Backdrop).data.value.bits == 7 &&
              prop(frame, PropertyId::WhenBranch).data.value.bits == 1,
          "typed scalar writes match native values");
    const auto& style = prop(frame, PropertyId::Bg);
    check(style.data.value.bits == 0x123456ff && style.dirty_tier == static_cast<uint8_t>(DIRTY_PAINT) &&
              style.boundary_flags == (BOUNDARY_RELAYOUT_RIGID | BOUNDARY_REPAINT_LAYER),
          "style keeps property tier and node boundary");
    unsigned opens = 0, closes = 0;
    for (const auto& op : ops(frame)) {
        if (op.kind == KOVA_KVIEW_CREATE_NODE) {
            check(op.primitive == opens && op.location.structural_slot_id == opens + 1,
                  "all eight primitive tags and slots round trip");
            ++opens;
        } else if (op.kind == KOVA_KVIEW_CLOSE_NODE) {
            check(op.primitive == closes && op.location.structural_slot_id == closes + 1,
                  "close matches node identity");
            ++closes;
        }
    }
    check(opens == 8 && closes == 8 && frame.ops[0].dirty_tier == static_cast<uint8_t>(DIRTY_TREE),
          "flat create and close sequence");

    binding.owner_size = 0;
    check(execute() == KOVA_KVIEW_BINDING_ERROR && !frame.ops && !frame.op_count,
          "truncated Owner is rejected without publishing a frame");
    check(kova_kview_execute(&binding, &host, nullptr, arena.data(), 1, &frame) == KOVA_KVIEW_ARENA_FULL &&
              !frame.ops && !frame.op_count, "arena exhaustion is recoverable");
}

void test_arithmetic_errors() {
    struct Case { CodecId codec; ExprOp op; uint64_t lhs; uint64_t rhs; };
    const std::array cases = {
        Case{I64, Divide, 3, 0},
        Case{I64, Divide, uint64_t{1} << 63, UINT64_MAX},
        Case{I64, Add, static_cast<uint64_t>(INT64_MAX), 1},
        Case{I32, Subtract, uint32_t{1} << 31, 1},
        Case{U32, Multiply, UINT32_MAX, 2},
        Case{U64, Subtract, 0, 1},
    };
    Arena arena;
    const KovaKviewHost host{};
    for (const auto& test : cases) {
        auto hir = unit();
        auto root = node(1, Text);
        root.rx_bindings = {as_text({scalar(test.codec, test.lhs), scalar(test.codec, test.rhs),
                                    expr(test.op), expr(ToString)})};
        hir.templates = {{1, {root}}};
        auto verification = verifier_for(hir);
        const auto bytes = encode_kview_module(hir);
        const auto module = native_module(bytes, verification);
        const KovaKviewBinding binding{&module, nullptr, 0, 0};
        KovaKviewFrame frame{};
        check(kova_kview_execute(&binding, &host, nullptr, arena.data(), arena.size(), &frame) ==
                  KOVA_KVIEW_ARITHMETIC_ERROR && !frame.ops, "checked integer arithmetic aborts frame");
    }
}

struct ControlHost {
    const KovaKviewModule* child;
    std::array<uint64_t, 3> keys{30, 0, UINT64_MAX};
    unsigned events = 0;
    uint64_t event_key = 0;
};

bool resolve_control_callback(void*, uint64_t id, uint64_t signature, KovaKviewCallbackRole role,
                              KovaKviewCallback* callback) {
    static constexpr KovaKviewCodec event_params[] = {KOVA_KVIEW_U32};
    static constexpr KovaKviewCodec thunk_params[] = {KOVA_KVIEW_STRING};
    if (id == 16 && signature == 93 && role == KOVA_KVIEW_EVENT_VOID) {
        *callback = {event_params, 1, {}, true,
            [](void* context, KovaKviewLocation loc, const KovaKviewValue* args, size_t count,
               KovaKviewValue* result) {
                if (count != 1 || args[0].bits != 5 || result || !loc.scope ||
                    loc.scope->kind != KOVA_KVIEW_EACH_SCOPE || loc.scope->structural_slot_id != 22)
                    return false;
                auto& data = *static_cast<ControlHost*>(context);
                ++data.events;
                data.event_key = loc.scope->key;
                return true;
            }};
        return true;
    }
    if (id == 17 && signature == 94 && role == KOVA_KVIEW_PURE_MEMO) {
        *callback = {thunk_params, 1, KOVA_KVIEW_STRING, true,
            [](void*, KovaKviewLocation loc, const KovaKviewValue* args, size_t count,
               KovaKviewValue* result) {
                if (count != 1 || !result || !loc.scope || loc.scope->kind != KOVA_KVIEW_EACH_SCOPE)
                    return false;
                *result = args[0];
                return true;
            }};
        return true;
    }
    return false;
}

void test_control_flow() {
    struct Owner { bool which = true; uint32_t count = 3; } owner;
    auto hir = unit({
        field(1, Bool, alignof(bool), offsetof(Owner, which), sizeof(owner.which)),
        field(2, U32, alignof(uint32_t), offsetof(Owner, count), sizeof(owner.count)),
    });
    hir.child_imports = {{461, 692, "imported_child"}};
    hir.callback_imports = {{16, 93, CallbackRole::EventVoid, true, "select"},
                            {17, 94, CallbackRole::PureMemoThunk, true, "label"}};
    auto root = node(1, View);
    root.children = {
        {ChildKind::When, 9, 6, 21, {expr(ReadField, 0), expr(Not), scalar(Bool, 0),
                                    expr(Or), scalar(I32, 17), scalar(I32, 18), expr(Less), expr(And)}},
        {ChildKind::Each, 7, kNoIndex, 22, {expr(ReadField, 1)}},
        {ChildKind::View, 0, kNoIndex, 23, {}},
    };
    auto item = node(2, Text);
    item.rx_bindings = {as_text({string("row"), expr(DispatchThunk, 1), string("!"), expr(Concat)})};
    item.event_bindings = {{41, 0}};
    hir.templates = {{3, {root}}, {6, {text_node(2, "else")}}, {9, {text_node(2, "then")}},
                     {7, {item}}};

    auto child_hir = unit();
    child_hir.templates = {{12, {text_node(2, "child")}}};
    const auto child_bytes = encode_kview_module(child_hir);
    auto child_verification = verifier_for(child_hir);
    const auto child_module = native_module(child_bytes, child_verification);

    const auto bytes = encode_kview_module(hir);
    auto verification = verifier_for(hir);
    verification.registry.callback_imports = {{hir.callback_imports[0], {U32}, std::nullopt},
                                               {hir.callback_imports[1], {GermanString24}, GermanString24}};
    const auto module = native_module(bytes, verification);
    const KovaKviewBinding binding{&module, &owner, sizeof(owner), owner_id};
    ControlHost data{&child_module};
    KovaKviewHost host{};
    host.context = &data;
    host.generation = 110;
    host.resolve_callback = resolve_control_callback;
    host.resolve_child = [](void* context, KovaKviewLocation loc, uint64_t id, uint64_t hash,
                            KovaKviewBinding* out) {
        if (loc.structural_slot_id != 23 || loc.scope || id != 461 || hash != 692) return false;
        *out = {static_cast<ControlHost*>(context)->child, nullptr, 0, 0};
        return true;
    };
    host.each_key = [](void* context, KovaKviewLocation loc, uint32_t ordinal, uint64_t* key) {
        auto& keys = static_cast<ControlHost*>(context)->keys;
        if (loc.structural_slot_id != 22 || loc.scope || ordinal >= keys.size()) return false;
        *key = keys[ordinal];
        return true;
    };

    Arena arena;
    KovaKviewFrame frame{};
    auto execute = [&] {
        return kova_kview_execute(&binding, &host, nullptr, arena.data(), arena.size(), &frame);
    };
    auto check_output = [&](std::string_view branch, uint32_t template_id) {
        check(text_ops(frame) == std::vector<std::string_view>{branch, "row!", "row!", "row!", "child"} &&
                  frame.stats.nodes_emitted == 6, "branch, keyed items and imported child execute");
        std::array<const KovaKviewOp*, 3> events{};
        size_t index = 0;
        for (const auto& op : ops(frame)) {
            if (!op.location.scope) continue;
            const auto& scope = *op.location.scope;
            check(!scope.parent && op.location.structural_slot_id == 2, "local slot within scope");
            if (scope.kind == KOVA_KVIEW_WHEN_SCOPE)
                check(scope.structural_slot_id == 21 && scope.key == template_id, "branch scope");
            if (scope.kind == KOVA_KVIEW_CHILD_SCOPE)
                check(scope.structural_slot_id == 23 && scope.key == 461, "child scope");
            if (op.kind != KOVA_KVIEW_BIND_EVENT) continue;
            check(index < events.size() && scope.kind == KOVA_KVIEW_EACH_SCOPE &&
                      scope.structural_slot_id == 22 && scope.key == data.keys[index],
                  "each key follows item order");
            check(op.data.event.callback_id == 16 && op.data.event.signature_id == 93 &&
                      op.data.event.event_id == 41 && op.data.event.generation == host.generation,
                  "CIMP event identity round trips");
            events[index++] = &op;
        }
        check(index == events.size(), "one event binding per row");
        return events;
    };

    check(execute() == KOVA_KVIEW_OK, "initial control frame");
    auto events = check_output("else", 6);
    const KovaKviewValue args[] = {{KOVA_KVIEW_U32, 5, {}}};
    check(kova_kview_dispatch_event(&host, nullptr, events[0], args, 1) == KOVA_KVIEW_OK &&
              data.events == 1 && data.event_key == 30, "event dispatch receives keyed location");
    ++host.generation;
    check(kova_kview_dispatch_event(&host, nullptr, events[0], args, 1) == KOVA_KVIEW_STALE_EVENT &&
              data.events == 1, "stale event cannot invoke current callback");

    owner.which = false;
    std::ranges::rotate(data.keys, data.keys.begin() + 1);
    check(execute() == KOVA_KVIEW_OK, "reordered control frame");
    events = check_output("then", 9);
    check(kova_kview_dispatch_event(&host, nullptr, events[2], args, 1) == KOVA_KVIEW_OK &&
              data.events == 2 && data.event_key == 30, "key retains identity after reorder");

    data.keys[2] = data.keys[0];
    check(execute() == KOVA_KVIEW_DUPLICATE_KEY && !frame.ops && !frame.op_count,
          "duplicate list key aborts frame");
    owner.count = 0;
    check(execute() == KOVA_KVIEW_OK && text_ops(frame) == std::vector<std::string_view>{"then", "child"},
          "empty Each emits no item");
}

struct PackageSigner {
    std::array<uint8_t, KOVA_ED25519_SEED_SIZE> seed{11, 52, 93};
    KovaViewTrustedRoot root{{'k', 'v', 'i', 'e', 'w', '-', 'v', 'm'}, {}};

    PackageSigner() { kova_ed25519_public_key_from_seed(root.public_key, seed.data()); }

    Bytes sign(const Bytes& payload) const {
        constexpr size_t signature = 5 + KOVA_VPKG_KEY_ID_SIZE;
        constexpr size_t lengths = signature + KOVA_ED25519_SIGNATURE_SIZE;
        constexpr std::string_view manifest = R"({"name":"vm-test"})";
        Bytes package(KOVA_VPKG_HEADER_SIZE);
        std::memcpy(package.data(), "KVPK", 4);
        package[4] = KOVA_VPKG_VERSION;
        std::copy(std::begin(root.key_id), std::end(root.key_id), package.begin() + 5);
        const auto write_length = [&](size_t offset, size_t size) {
            for (unsigned i = 0; i < 4; ++i)
                package[offset + i] = static_cast<uint8_t>(size >> (i * 8));
        };
        write_length(lengths, payload.size());
        write_length(lengths + 4, manifest.size());
        package.insert(package.end(), manifest.begin(), manifest.end());
        package.insert(package.end(), payload.begin(), payload.end());
        Bytes message(package.begin(), package.begin() + signature);
        message.insert(message.end(), package.begin() + lengths, package.end());
        kova_ed25519_sign(package.data() + signature, seed.data(), message.data(), message.size());
        return package;
    }
};

struct SignedModule {
    Bytes package;
    KovaKviewModule module{};
    Verification verification;

    SignedModule(const PackageSigner& signer, const ViewHirUnit& hir, Verification verifier)
        : verification(std::move(verifier)) {
        KviewEncodeOptions options;
        options.required_features = FEAT_SANDBOX_PKG;
        const auto payload = encode_kview_module(hir, options);
        package = signer.sign(payload);
        KovaViewPackageStatus envelope{};
        const auto status = kova_kview_prepare_package(&module, package.data(), package.size(),
                                                      &signer.root, 1, verify, &verification, &envelope);
        if (status != KOVA_KVIEW_OK)
            throw std::runtime_error("Signed module rejected: " + verification.diagnostic);
        check(envelope == KOVA_VPKG_OK && verification.calls == 1 && verification.sandbox &&
                  verification.bytes == package.data() + package.size() - payload.size() &&
                  verification.size == payload.size(),
              "sandbox verifier sees exactly the signed payload");
    }
};

KovaKviewStatus sandbox_frame(const KovaKviewModule& module, const KovaKviewHost& host,
                             KovaViewBudget& budget, Arena& arena, KovaKviewFrame& frame) {
    // The transport uses schema slots even when a populated Owner is supplied.
    const uint64_t unrelated_owner = UINT64_C(0xdeadbeef);
    const KovaKviewBinding binding{&module, &unrelated_owner, sizeof(unrelated_owner), owner_id};
    kova_view_budget_begin_event(&budget);
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    heap_calls.store(0, std::memory_order_relaxed);
    watch_heap.store(true, std::memory_order_relaxed);
#endif
    const auto status = kova_kview_execute(&binding, &host, &budget, arena.data(), arena.size(), &frame);
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(false, std::memory_order_relaxed);
    check(heap_calls.load(std::memory_order_relaxed) == 0, "sandbox frame makes no heap allocations");
#endif
    check(frame.stats.heap_allocs == 0 && frame.stats.steps_executed == budget.event_steps_used,
          "sandbox frame reports exact charged steps");
    if (status != KOVA_KVIEW_OK)
        check(frame.ops == nullptr && frame.op_count == 0, "failed sandbox frame is never published");
    return status;
}

void test_signed_packages() {
    const PackageSigner signer;
    auto hir = unit({field(500, GermanString24, 8, 4096, sizeof(kova_str_t))});
    hir.callback_imports = {{121, 74, CallbackRole::EventVoid, true, "activate"}};
    auto root = node(1, View);
    root.rx_bindings = {as_text({expr(ReadField, 0)})};
    root.event_bindings = {{42, 0}};
    root.children = {{ChildKind::Node, 1, kNoIndex, 0, {}}};
    auto image = node(2, Image);
    constexpr std::string_view allowed_url = "https://images.example.test/path";
    image.props = {text_prop(std::string(allowed_url))};
    hir.templates = {{1, {root, image}}};
    auto verification = verifier_for(hir);
    verification.registry.callback_imports = {{hir.callback_imports[0], {}, std::nullopt}};
    const SignedModule signed_view(signer, hir, verification);

    struct HostData { unsigned invocations = 0; } data;
    KovaKviewHost host{};
    host.context = &data;
    host.generation = 11;
    // An ordinary text value that resembles a URL must still render as text.
    static constexpr std::string_view caption = "https://unlisted.test/visible-as-text";
    host.read_slot = [](void*, KovaKviewLocation loc, uint64_t owner_type, uint32_t field_id,
                        KovaKviewCodec codec, KovaKviewValue* out) {
        if (owner_type != owner_id || field_id != 500 || codec != KOVA_KVIEW_STRING ||
            loc.scope || loc.structural_slot_id != 1) return false;
        *out = {codec, 0, {caption.data(), caption.size()}};
        return true;
    };
    host.resolve_callback = [](void*, uint64_t id, uint64_t signature, KovaKviewCallbackRole role,
                               KovaKviewCallback* out) {
        if (id != 121 || signature != 74 || role != KOVA_KVIEW_EVENT_VOID) return false;
        *out = {nullptr, 0, {}, true,
            [](void* context, KovaKviewLocation loc, const KovaKviewValue*, size_t count,
               KovaKviewValue* result) {
                if (loc.scope || loc.structural_slot_id != 1 || count || result) return false;
                ++static_cast<HostData*>(context)->invocations;
                return true;
            }};
        return true;
    };

    const char* hosts[] = {"images.example.test"};
    KovaViewBudget budget;
    kova_view_budget_init(&budget, hosts, std::size(hosts));
    budget.max_view_nodes = 2;
    budget.max_view_depth = 2;
    Arena arena;
    KovaKviewFrame frame{};
    for (unsigned i = 0; i < 2; ++i) {
        check(sandbox_frame(signed_view.module, host, budget, arena, frame) == KOVA_KVIEW_OK &&
                  budget.live_view_nodes == 2 && budget.current_depth == 0 &&
                  frame.stats.nodes_emitted == 2 &&
                  text_ops(frame) == std::vector<std::string_view>{caption, allowed_url},
              "signed image and schema slot render at exact quota");
    }
    const auto event = std::ranges::find(ops(frame), KOVA_KVIEW_BIND_EVENT, &KovaKviewOp::kind);
    check(event != ops(frame).end() && event->data.event.sandboxed, "sandbox event token");
    check(kova_kview_dispatch_event(&host, nullptr, &*event, nullptr, 0) == KOVA_KVIEW_INVALID_ARGUMENT,
          "package dispatch requires budget");
    check(kova_kview_dispatch_event(&host, &budget, &*event, nullptr, 0) == KOVA_KVIEW_OK &&
              data.invocations == 1, "permitted package callback runs");
    budget.max_event_steps = budget.event_steps_used;
    check(kova_kview_dispatch_event(&host, &budget, &*event, nullptr, 0) == KOVA_KVIEW_STEP_LIMIT &&
              data.invocations == 1, "exhausted package event cannot dispatch");
    const KovaKviewBinding binding{&signed_view.module, nullptr, 0, 0};
    check(kova_kview_execute(&binding, &host, nullptr, arena.data(), arena.size(), &frame) ==
              KOVA_KVIEW_INVALID_ARGUMENT && !frame.ops, "package execution requires budget");

    KovaKviewModule refused = signed_view.module;
    Bytes tampered = signed_view.package;
    tampered.back() ^= 1;
    KovaViewPackageStatus envelope{};
    check(kova_kview_prepare_package(&refused, tampered.data(), tampered.size(), &signer.root, 1,
                                   verify, &verification, &envelope) == KOVA_KVIEW_PACKAGE_REJECTED &&
              envelope == KOVA_VPKG_ERR_BAD_SIG && verification.calls == 0 && !refused.mode,
          "tampered package never reaches the bytecode verifier");

    // Without a sandbox feature flag, only the verifier's explicit mode
    // blocks this private callback in the otherwise valid module.
    hir.callback_imports[0].package_callable = false;
    const auto private_payload = encode_kview_module(hir);
    check(bool(verify_kview_module(private_payload, verification.registry, false)),
          "private callback is valid for native use");
    const auto private_package = signer.sign(private_payload);
    check(kova_kview_prepare_package(&refused, private_package.data(), private_package.size(), &signer.root,
                                   1, verify, &verification, &envelope) == KOVA_KVIEW_MODULE_REJECTED &&
              envelope == KOVA_VPKG_OK && verification.calls == 1 && verification.sandbox && !refused.mode,
          "valid signature cannot authorize a sandbox-private callback");
    const auto& authenticated = signed_view.verification;
    check(kova_kview_prepare_native(&refused, authenticated.bytes, authenticated.size, verify,
                                  &verification) == KOVA_KVIEW_MODULE_REJECTED && !refused.mode,
          "package-only bytecode cannot enter native mode");
}

void test_sandbox_limits() {
    const PackageSigner signer;
    KovaKviewHost host{};
    Arena arena;
    KovaKviewFrame frame{};
    KovaViewBudget budget;
    const char* hosts[] = {"images.example.test"};
    kova_view_budget_init(&budget, hosts, std::size(hosts));
    budget.live_view_nodes = 2;
    budget.current_depth = 1;
    const auto check_failure = [&](const KovaKviewModule& module, KovaKviewStatus expected) {
        check(sandbox_frame(module, host, budget, arena, frame) == expected,
              "sandbox breach returns its exact status");
        check(budget.live_view_nodes == 2 && budget.current_depth == 1,
              "sandbox failure preserves the last live tree and outer depth");
    };

    auto hir = unit();
    hir.templates = {{1, {node(1, View), node(2, Overlay), node(3, Canvas)}}};
    const SignedModule too_many_nodes(signer, hir, verifier_for(hir));
    budget.max_view_nodes = 2;
    check_failure(too_many_nodes.module, KOVA_KVIEW_NODE_LIMIT);
    check(frame.stats.nodes_emitted == 2 && frame.stats.steps_executed == 5, "third create is metered");

    budget.max_event_steps = 1;
    check_failure(too_many_nodes.module, KOVA_KVIEW_STEP_LIMIT);
    check(frame.stats.nodes_emitted == 1 && frame.stats.steps_executed == 1, "next opcode is blocked");
    budget.max_event_steps = 100;

    auto root = node(1, View);
    root.children = {{ChildKind::When, 2, kNoIndex, 3, {scalar(Bool, 1)}}};
    hir.templates = {{1, {root}}, {2, {}}};
    const SignedModule empty_branch(signer, hir, verifier_for(hir));
    budget.max_view_depth = 2;
    check_failure(empty_branch.module, KOVA_KVIEW_DEPTH_LIMIT);
    check(frame.stats.nodes_emitted == 1, "empty template still consumes depth");

    root.children = {{ChildKind::Each, 2, kNoIndex, 3, {scalar(U32, UINT32_MAX)}}};
    hir.templates = {{1, {root}}, {2, {}}};
    const SignedModule empty_loop(signer, hir, verifier_for(hir));
    budget.max_view_depth = 30;
    check_failure(empty_loop.module, KOVA_KVIEW_STEP_LIMIT);
    check(frame.stats.nodes_emitted == 1, "empty Each is still subject to steps");

    root.children = {{ChildKind::Each, 2, kNoIndex, 3, {scalar(U32, 20000)}}};
    hir.templates = {{1, {root}}, {2, {node(4, Text)}}};
    const SignedModule oversized_list(signer, hir, verifier_for(hir));
    unsigned keys_read = 0;
    host.context = &keys_read;
    host.each_key = [](void* context, KovaKviewLocation, uint32_t ordinal, uint64_t* key) {
        ++*static_cast<unsigned*>(context);
        *key = ordinal;
        return true;
    };
    check_failure(oversized_list.module, KOVA_KVIEW_NODE_LIMIT);
    check(frame.stats.nodes_emitted == 2 && keys_read == 2,
          "large keyed Each meters visited items before reserving unvisited keys");
    host = {};

    root.children = {{ChildKind::View, 0, kNoIndex, 3, {}}};
    hir.templates = {{1, {root}}};
    hir.child_imports = {{52, 93, "recursive_child"}};
    SignedModule recursive_child(signer, hir, verifier_for(hir));
    host.context = &recursive_child.module;
    host.resolve_child = [](void* context, KovaKviewLocation loc, uint64_t id, uint64_t hash,
                            KovaKviewBinding* out) {
        if (loc.structural_slot_id != 3 || id != 52 || hash != 93) return false;
        *out = {static_cast<const KovaKviewModule*>(context), nullptr, 0, 0};
        return true;
    };
    budget.max_view_depth = 4;
    check_failure(recursive_child.module, KOVA_KVIEW_DEPTH_LIMIT);
    check(frame.stats.nodes_emitted == 2, "recursive imported child stays within combined depth");

    const auto native_bytes = encode_kview_module(hir);
    auto native_verifier = verifier_for(hir);
    auto native_child = native_module(native_bytes, native_verifier);
    host.context = &native_child;
    check_failure(recursive_child.module, KOVA_KVIEW_BINDING_ERROR);
    check(frame.stats.nodes_emitted == 1, "package cannot invoke a native-only child");

    host = {};
    budget.max_view_depth = 30;
    constexpr std::string_view disallowed = "https://unlisted.test/image";
    enum class Write { Literal, Platform, Style, Reactive, EmbeddedNul, HostSink };
    for (auto write : {Write::Literal, Write::Platform, Write::Style, Write::Reactive,
                       Write::EmbeddedNul, Write::HostSink}) {
        auto url_hir = unit();
        auto image = node(1, Image);
        switch (write) {
            case Write::Literal:
                image.props = {text_prop(std::string(disallowed))};
                break;
            case Write::Platform:
                image.platform_bags = {{PLATFORM_SIM, {text_prop(std::string(disallowed))}}};
                host.platform_mask = PLATFORM_SIM;
                break;
            case Write::Style:
                url_hir.style_constants = {{{text_prop(std::string(disallowed))}}};
                image.style_idx = 0;
                break;
            case Write::Reactive:
                image.rx_bindings = {as_text({string("https://"), string("unlisted.test/image"), expr(Concat)})};
                break;
            case Write::EmbeddedNul: {
                constexpr char url[] = "https://images.example.test/a\0trailing-data";
                image.props = {text_prop(std::string(url, sizeof(url) - 1))};
                break;
            }
            case Write::HostSink:
                image.primitive = Input;
                image.props = {text_prop(std::string(disallowed))};
                host.is_url_property = [](void*, KovaKviewPrimitive primitive, uint16_t property) {
                    return primitive == KOVA_KVIEW_INPUT && property == static_cast<uint16_t>(PropertyId::Text);
                };
                break;
        }
        url_hir.templates = {{1, {std::move(image)}}};
        const SignedModule denied(signer, url_hir, verifier_for(url_hir));
        check_failure(denied.module, KOVA_KVIEW_EGRESS_DENIED);
    }

    constexpr uint32_t nesting = 24;
    auto deep_hir = unit();
    ViewTemplate deep{1, {}};
    for (uint32_t i = 0; i < nesting; ++i) {
        auto view = node(i, View);
        if (i + 1 < nesting) view.children = {{ChildKind::Node, i + 1, kNoIndex, 0, {}}};
        deep.nodes.push_back(std::move(view));
    }
    ReactiveBinding sum{PropertyId::Items, DIRTY_TREE, {}};
    for (uint32_t i = 0; i < nesting; ++i) sum.expression.push_back(scalar(U32, 1));
    for (uint32_t i = 1; i < nesting; ++i) sum.expression.push_back(expr(Add));
    deep.nodes.back().rx_bindings.push_back(std::move(sum));
    deep_hir.templates.push_back(std::move(deep));
    const SignedModule deep_package(signer, deep_hir, verifier_for(deep_hir));
    budget.max_view_nodes = nesting;
    budget.max_view_depth = 18;
    check_failure(deep_package.module, KOVA_KVIEW_DEPTH_LIMIT);
    check(frame.stats.nodes_emitted == 17, "direct node nesting grows until the depth limit");
    budget.max_view_depth = nesting + 1;
    check(sandbox_frame(deep_package.module, host, budget, arena, frame) == KOVA_KVIEW_OK &&
              budget.current_depth == 1 && budget.live_view_nodes == nesting &&
              prop(frame, PropertyId::Items).data.value.bits == nesting,
          "larger node and expression stacks remain in the frame arena");
}

void test_incremental_dirty_execution() {
    struct DashboardOwner {
        uint64_t sig_paint = 101;
        uint64_t sig_text = 102;
        uint64_t sig_branch = 103;
    } owner;

    auto hir = unit({
        field(1, SignalHandle8, alignof(uint64_t), offsetof(DashboardOwner, sig_paint), sizeof(uint64_t)),
        field(2, SignalHandle8, alignof(uint64_t), offsetof(DashboardOwner, sig_text), sizeof(uint64_t)),
        field(3, SignalHandle8, alignof(uint64_t), offsetof(DashboardOwner, sig_branch), sizeof(uint64_t)),
    });
    hir.style_constants = {
        {{{PropertyId::Width, DIRTY_LAYOUT, {F32, f32(48.0f), {}}},
          {PropertyId::Height, DIRTY_LAYOUT, {F32, f32(20.0f), {}}}}},
    };

    constexpr uint32_t kTotalStatic = 1000;
    ViewTemplate root_tpl{1, {}};
    root_tpl.nodes.reserve(kTotalStatic + 2);
    auto root_node = node(1, View);
    root_node.style_idx = 0;
    root_tpl.nodes.push_back(root_node);

    for (uint32_t i = 0; i < kTotalStatic; ++i) {
        const uint32_t idx = static_cast<uint32_t>(root_tpl.nodes.size());
        root_tpl.nodes[0].children.push_back({ChildKind::Node, idx, kNoIndex, 0, {}});
        auto child_n = node(2 + i, Text);
        child_n.style_idx = 0;
        child_n.props = {text_prop("static-cell")};
        if (i == 500) {
            child_n.rx_bindings = {
                {PropertyId::Bg, DIRTY_PAINT, {expr(ReadSignal, 0)}},
                as_text({expr(ReadSignal, 1), string(" items"), expr(Concat)}),
            };
        } else if (i == 750) {
            // Shared expression reading both signal 0 and signal 1 to test multi-signal deduplication.
            child_n.rx_bindings = {
                {PropertyId::Color, DIRTY_PAINT, {expr(ReadSignal, 0)}},
            };
        }
        root_tpl.nodes.push_back(std::move(child_n));
    }
    // Add a structural WHEN child driven by signal 2.
    root_tpl.nodes[0].children.push_back({ChildKind::When, 2, kNoIndex, 5000, {expr(ReadSignal, 2)}});
    ViewTemplate branch_tpl{2, {node(6000, Text)}};
    hir.templates = {std::move(root_tpl), std::move(branch_tpl)};

    const auto bytes = encode_kview_module(hir);
    const auto deps = inspect_kview_signal_dependencies(KviewModuleView::read(bytes));
    check(deps.property_bindings.size() == 3 && deps.structural_field_imports == std::vector<uint32_t>{2} &&
          !deps.has_child_invocations, "wire signal dependency inspection");

    auto verification = verifier_for(hir);
    verification.registry.signal_value_codecs[{owner_id, 1}] = U32;
    verification.registry.signal_value_codecs[{owner_id, 2}] = GermanString24;
    verification.registry.signal_value_codecs[{owner_id, 3}] = Bool;
    const auto module = native_module(bytes, verification);

    size_t required = 0;
    check(kova_kview_build_index(&module, nullptr, 0, nullptr, &required) == KOVA_KVIEW_OK && required > 0,
          "query reactive index size");
    std::vector<std::byte> idx_buf(required);
    KovaKviewReactiveIndex index{};
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    heap_calls.store(0, std::memory_order_relaxed);
    watch_heap.store(true, std::memory_order_relaxed);
#endif
    check(kova_kview_build_index(&module, idx_buf.data(), idx_buf.size(), &index, nullptr) == KOVA_KVIEW_OK,
          "build reactive index without heap allocations");
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(false, std::memory_order_relaxed);
    check(heap_calls.load(std::memory_order_relaxed) == 0, "index build is zero-heap-alloc");
#endif
    check(index.site_count == 3 && index.field_count == 3, "indexed site and field counts");

    struct SignalState {
        uint32_t bg = 0x112233ff;
        std::string label = "42";
        bool show = true;
    } sig_state;

    KovaKviewBinding binding{&module, &owner, sizeof(owner), owner_id};
    KovaKviewHost host{};
    host.context = &sig_state;
    host.read_signal = [](void* ctx, KovaKviewLocation, uint64_t, uint32_t field_id,
                          uint64_t, KovaKviewValue* out) {
        const auto& st = *static_cast<const SignalState*>(ctx);
        if (field_id == 1) *out = {KOVA_KVIEW_U32, st.bg, {}};
        else if (field_id == 2) *out = {KOVA_KVIEW_STRING, 0, {st.label.data(), st.label.size()}};
        else if (field_id == 3) *out = {KOVA_KVIEW_BOOL, st.show ? 1u : 0u, {}};
        else return false;
        return true;
    };

    std::vector<std::byte> large_arena(512 * 1024);
    KovaKviewFrame full_frame{};
    check(kova_kview_execute(&binding, &host, nullptr, large_arena.data(), large_arena.size(), &full_frame) ==
              KOVA_KVIEW_OK, "initial 1k full frame");
    const uint64_t full_steps = full_frame.stats.steps_executed;

    // Single non-structural signal update (field index 1 -> text label on slot 502).
    sig_state.label = "99";
    const uint32_t dirty_text = 1;
    KovaKviewFrame inc_frame{};
    bool fell_back = true;
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    heap_calls.store(0, std::memory_order_relaxed);
    watch_heap.store(true, std::memory_order_relaxed);
#endif
    check(kova_kview_execute_dirty(&binding, &index, &host, &dirty_text, 1, nullptr,
                                   large_arena.data(), large_arena.size(), &inc_frame, &fell_back) ==
              KOVA_KVIEW_OK, "incremental text patch");
#if defined(KVIEW_ASAN_HEAP_HOOKS)
    watch_heap.store(false, std::memory_order_relaxed);
    check(heap_calls.load(std::memory_order_relaxed) == 0, "incremental patch is zero-heap-alloc");
#endif
    check(!fell_back && inc_frame.op_count == 1 &&
              inc_frame.ops[0].kind == KOVA_KVIEW_SET_TEXT &&
              inc_frame.ops[0].location.structural_slot_id == 502 &&
              std::string_view(inc_frame.ops[0].data.value.text.data,
                               inc_frame.ops[0].data.value.text.length) == "99 items" &&
              inc_frame.stats.steps_executed < 20 && full_steps > 5000,
          "incremental patch emits exact single op with O(1) steps");

    // Multi-signal dirty batch deduplicates and emits in ascending bytecode order.
    sig_state.bg = 0xabcdef01;
    sig_state.label = "108";
    const uint32_t dirty_pair[2] = {1, 0};
    check(kova_kview_execute_dirty(&binding, &index, &host, dirty_pair, 2, nullptr,
                                   large_arena.data(), large_arena.size(), &inc_frame, &fell_back) ==
              KOVA_KVIEW_OK, "multi-signal incremental patch");
    check(!fell_back && inc_frame.op_count == 3 &&
              inc_frame.ops[0].location.structural_slot_id == 502 &&
              inc_frame.ops[0].property_id == static_cast<uint16_t>(PropertyId::Bg) &&
              inc_frame.ops[0].data.value.bits == 0xabcdef01 &&
              inc_frame.ops[1].location.structural_slot_id == 502 &&
              inc_frame.ops[1].kind == KOVA_KVIEW_SET_TEXT &&
              inc_frame.ops[2].location.structural_slot_id == 752 &&
              inc_frame.ops[2].property_id == static_cast<uint16_t>(PropertyId::Color),
          "multi-signal incremental patch preserves canonical program order");

    // Structural WHEN signal automatically falls back to full frame execution.
    sig_state.show = false;
    const uint32_t dirty_branch = 2;
    check(kova_kview_execute_dirty(&binding, &index, &host, &dirty_branch, 1, nullptr,
                                   large_arena.data(), large_arena.size(), &inc_frame, &fell_back) ==
              KOVA_KVIEW_OK && fell_back && inc_frame.stats.nodes_emitted == kTotalStatic + 1,
          "structural signal falls back to full kova_kview_execute");

    // Microbenchmark: 1,000 iterations of full execute vs incremental dirty execute.
    constexpr int kIters = 1000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        sig_state.bg = 0x100000ffu + static_cast<uint32_t>(i);
        (void)kova_kview_execute(&binding, &host, nullptr, large_arena.data(), large_arena.size(), &full_frame);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const uint32_t dirty_bg = 0;
    for (int i = 0; i < kIters; ++i) {
        sig_state.bg = 0x200000ffu + static_cast<uint32_t>(i);
        (void)kova_kview_execute_dirty(&binding, &index, &host, &dirty_bg, 1, nullptr,
                                       large_arena.data(), large_arena.size(), &inc_frame, &fell_back);
    }
    const auto t2 = std::chrono::steady_clock::now();
    const double full_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / kIters;
    const double dirty_us = std::chrono::duration<double, std::micro>(t2 - t1).count() / kIters;
    std::printf("1k-node kview VM update: full %.3f us (%llu steps) -> dirty %.3f us (%llu steps) [%.1fx]\n",
                full_us, static_cast<unsigned long long>(full_frame.stats.steps_executed),
                dirty_us, static_cast<unsigned long long>(inc_frame.stats.steps_executed),
                dirty_us > 0 ? full_us / dirty_us : 0.0);
}

} // namespace

int main() {
    try {
#if defined(KVIEW_ASAN_HEAP_HOOKS)
        check(__sanitizer_install_malloc_and_free_hooks(allocation, deallocation) > 0,
              "install ASan allocation hooks");
#endif
        test_native_fields();
        test_agent_module_admission();
        test_arithmetic_errors();
        std::puts("PASS native offsets, German Strings, frame ownership and zero heap allocations");
        test_control_flow();
        std::puts("PASS When, keyed Each, CHLD and CIMP");
        test_signed_packages();
        test_sandbox_limits();
        std::puts("PASS signed package admission, sandbox budgets and egress");
        test_incremental_dirty_execution();
        std::puts("PASS incremental dirty signal jump index and zero-alloc patch execution");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
