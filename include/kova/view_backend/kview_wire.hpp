#pragma once

#include "kova/view_backend/view_hir.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace kova::view_backend {

inline constexpr uint32_t kKviewMagic = 0x3157564b;
inline constexpr uint16_t kKviewMajor = 1;
inline constexpr uint16_t kKviewMinor = 2;
inline constexpr uint16_t kKviewCanvasProseMinor = 2;
inline constexpr uint32_t kKviewHeaderSize = 32;
inline constexpr uint32_t kKviewDirectoryEntrySize = 16;
inline constexpr uint32_t kKviewSectionAlignment = 4;
inline constexpr uint32_t kKviewImportSize = 24;
inline constexpr uint32_t kKviewProgramEntrySize = 12;
inline constexpr uint32_t kKviewSourceMapEntrySize = 16;
inline constexpr uint32_t kKviewAgentRecordSize = 32;
inline constexpr uint32_t kKviewAgentDigestSize = 32;

enum RequiredFeature : uint32_t {
    FEAT_SSR_SECTION = 1u << 0,
    FEAT_SANDBOX_PKG = 1u << 1,
    FEAT_ED25519_SIGNED = 1u << 2,
    FEAT_EXPR_BYTECODE = 1u << 3,
    FEAT_AGENT_SCHEMA = 1u << 4,
    FEAT_CANVAS_TAPE = 1u << 5,
    FEAT_CANVAS_PROSE = 1u << 6,
};

// The package envelope owns signature verification. KVW1 has no signature payload.
inline constexpr uint32_t kSupportedKviewFeatures =
    FEAT_SSR_SECTION | FEAT_SANDBOX_PKG | FEAT_EXPR_BYTECODE | FEAT_AGENT_SCHEMA | FEAT_CANVAS_TAPE |
    FEAT_CANVAS_PROSE;

enum class SectionTag : uint32_t {
    STRP = 0x50525453, STYL = 0x4c595453, FIMP = 0x504d4946, CIMP = 0x504d4943,
    CHLD = 0x444c4843, PROG = 0x474f5250, HTML = 0x4c4d5448, SMAP = 0x50414d53,
    AGNT = 0x544e4741, CTAP = 0x50415443,
};

struct KviewHeader {
    uint32_t magic;
    uint16_t wire_major;
    uint16_t wire_minor;
    uint32_t required_features;
    uint32_t target_abi_id;
    uint32_t total_byte_len;
    uint64_t state_layout_fingerprint;
    uint16_t section_count;
    uint16_t reserved;
};

struct KviewSection {
    SectionTag tag;
    uint32_t offset;
    uint32_t length;
    uint32_t count;
    std::span<const uint8_t> bytes;
};

// Operands are packed and little-endian. Opcodes are u8. STRP indexes are u32.
// A literal is {codec:u16, reserved:u16=0, bits:u64}. String literals store a
// STRP index in bits. A property literal is {property:u16, tier:u8,
// reserved:u8=0, literal}. Each STYL record is {property_count:u32, properties...}.
// PROG starts with count entries {template_id:u32, offset:u32, length:u32},
// with offsets relative to PROG. Programs follow in entry order, root first.
// HTML is {fragment_count:u32, css_count:u32, fragment_str_idxs[], css_str_idxs[]}.
// SMAP entries are {pc:u32, file_str_idx:u32, line:u32, col:u32}, ordered by
// instruction start pc relative to PROG.
enum class Opcode : uint8_t {
    // {primitive:u8, tier:u8, boundary:u8, structural_slot_id:u32, style_idx:u32}
    OpenNode = 0x01,
    CloseNode = 0x02,
    SetLiteralProperty = 0x03,  // property literal
    SetPlatformProperty = 0x04, // platform_mask:u8, property literal
    WriteProperty = 0x05,       // property:u16, tier:u8, codec:u16, pops value
    BindEvent = 0x06,           // event_id:u32, callback_idx:u32
    // Structural operations carry DIRTY_TREE (u8) and a structural slot (u32).
    When = 0x07,        // tier, slot, then_template:u32, else_template:u32, pops Bool
    Each = 0x08,        // tier, slot, template_id:u32, pops U32 iteration count
    InvokeChild = 0x09, // tier, slot, child_idx:u32
    PushLiteral = 0x10,   // literal
    ReadField = 0x11,     // field_idx:u32, pushes field codec
    ReadSignal = 0x12,    // field_idx:u32, pushes registry-declared signal value codec
    DispatchThunk = 0x13, // callback_idx:u32, uses registry-declared signature
    Add = 0x14, Subtract = 0x15, Multiply = 0x16, Divide = 0x17,
    Equal = 0x18, Less = 0x19,
    Not = 0x1a, And = 0x1b, Or = 0x1c, ToString = 0x1d, Concat = 0x1e,
};

struct KviewHtml {
    // Fragments may include <!--k:slot_id--> anchors.
    std::vector<std::string> fragments;
    std::vector<std::string> atomic_css;
};

// CTAP (KVW1 1.1+) holds count packed records, ordered by template and slot:
// Tapes with paragraph, mask or bitmap commands require FEAT_CANVAS_PROSE (1.2).
// {template_id:u32, structural_slot_id:u32, byte_length:u32, CanvasTape bytes}.
// Tapes contain resolved f32 operands and are copied verbatim with no padding.
struct KviewCanvasTape {
    static constexpr DirtyTier dirty_tier = DirtyTier::DIRTY_PAINT;

    uint32_t template_id;
    uint32_t structural_slot_id;
    std::span<const std::byte> bytes;
};

[[nodiscard]] constexpr bool is_canvas_tape_target(PrimitiveKind primitive, DirtyTier tier,
                                                  uint8_t boundary_flags) noexcept {
    return primitive == PrimitiveKind::Canvas &&
           (tier == KviewCanvasTape::dirty_tier || tier == DirtyTier::DIRTY_LAYOUT) &&
           (boundary_flags & BOUNDARY_REPAINT_LAYER) != 0;
}

[[nodiscard]] constexpr bool is_canvas_tape_target(const ViewNode& node) noexcept {
    return is_canvas_tape_target(node.primitive, node.dirty_tier, node.boundary_flags);
}

struct KviewEncodeOptions {
    uint32_t required_features = 0;
    std::optional<KviewHtml> html;
    bool include_source_map = false;
    bool include_agent_schema = true;
    std::span<const KviewCanvasTape> canvas_tapes = {};
};

[[nodiscard]] constexpr uint32_t target_abi_id(uint8_t ptr_bytes) noexcept {
    return (1u << 16) | ptr_bytes;
}

[[nodiscard]] constexpr bool valid_target_abi_id(uint32_t abi) noexcept {
    return abi == target_abi_id(4) || abi == target_abi_id(8);
}

// Hashes the ABI and full field layout contract in tuple order. Callers may
// pass fields beyond this module's imports so all views share the host layout.
[[nodiscard]] uint64_t compute_state_layout_fingerprint(
    uint32_t abi, std::span<const FieldImport> fields);

// Throws std::runtime_error on invalid structure or an unrepresentable unit.
[[nodiscard]] std::vector<uint8_t> encode_kview_module(
    const ViewHirUnit& unit, const KviewEncodeOptions& options = {});

// Slices borrow their input. Keep the bytes alive and immutable while using
// a cursor, reader, or verified module. Reads throw on truncation.
class KviewCursor {
public:
    explicit KviewCursor(std::span<const uint8_t> bytes) : remaining_(bytes) {}

    template<class T>
    [[nodiscard]] T read() {
        static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool> && sizeof(T) <= 8);
        const auto bytes = take(sizeof(T));
        uint64_t value = 0;
        for (size_t i = 0; i < bytes.size(); ++i)
            value |= uint64_t{bytes[i]} << (8 * i);
        return static_cast<T>(value);
    }

    [[nodiscard]] std::span<const uint8_t> take(size_t length);
    [[nodiscard]] std::string_view read_string();
    [[nodiscard]] size_t remaining() const noexcept { return remaining_.size(); }

private:
    std::span<const uint8_t> remaining_;
};

class KviewModuleView {
public:
    // Validates the envelope, directory and CTAP payload. Use verify_kview_module
    // for authority and program validation before handing a module to a host.
    [[nodiscard]] static KviewModuleView read(std::span<const uint8_t> bytes);
    [[nodiscard]] const KviewHeader& header() const noexcept { return header_; }
    [[nodiscard]] std::optional<KviewSection> section(SectionTag tag) const noexcept;

private:
    KviewModuleView() = default;
    KviewHeader header_{};
    std::array<KviewSection, 10> sections_{};
};

class KviewCanvasTapeReader {
public:
    explicit KviewCanvasTapeReader(const KviewSection& section);
    [[nodiscard]] bool done() const noexcept { return remaining_ == 0; }
    // True once a record containing a prose command has been read.
    [[nodiscard]] bool uses_prose() const noexcept { return uses_prose_; }
    // The returned tape borrows the module's bytes.
    [[nodiscard]] KviewCanvasTape next();

private:
    KviewCursor cursor_;
    uint32_t remaining_;
    std::optional<std::pair<uint32_t, uint32_t>> previous_;
    bool uses_prose_ = false;
};

struct KviewProgram {
    uint32_t template_id;
    uint32_t offset;
    std::span<const uint8_t> bytes;
};

[[nodiscard]] KviewProgram read_kview_program(const KviewSection& section, uint32_t index);

// Record decoders check truncation and reserved bits. The verifier checks
// codec, role, pool and host authority constraints.
struct KviewCallbackRecord {
    uint64_t callback_id;
    uint64_t signature_id;
    CallbackRole role;
    bool package_callable;
    uint32_t name_str_idx;
};

struct KviewChildRecord {
    uint64_t child_view_id;
    uint64_t bmeta_contract_hash;
    uint32_t name_str_idx;
};

// AGNT starts with count records, sorted by (template_id, structural_slot_id),
// followed by the raw 32-byte schema and policy SHA-256 digests in that order.
// The remaining bytes hold each record's section list and action table in
// record order with no padding. Offsets are relative to the start of AGNT.
// A section list is {count:u32, str_idxs:u32[count]}. Each action is
// {name_str_idx:u32, callback_import:u32, arg_count:u32, args:u32[arg_count]}.
// Hidden records use kNoIndex for kind, label and row slot, and empty lists.
struct KviewAgentRecord {
    uint32_t template_id;
    uint32_t structural_slot_id;
    uint32_t kind_str_idx;
    uint32_t label_prog_or_str; // v1 uses a STRP index.
    uint32_t section_list_idx;  // Byte offset of the section list.
    uint32_t row_slot_id;       // kNoIndex for no row text.
    uint16_t policy_and_flags;  // Policy in the low byte, flags in the high byte.
    uint16_t action_count;
    uint32_t action_table_offset;
};
static_assert(sizeof(KviewAgentRecord) == kKviewAgentRecordSize);

struct KviewAgentTable {
    std::span<const uint8_t> records;
    std::span<const uint8_t> schema_digest;
    std::span<const uint8_t> policy_digest;
    std::span<const uint8_t> payload;
};

struct KviewAgentActionRecord {
    uint32_t name_str_idx;
    uint32_t callback_import;
    uint32_t arg_count;
    std::span<const uint8_t> arg_codecs; // Packed little-endian u32 CodecIds.
};

[[nodiscard]] FieldImport read_kview_field(KviewCursor& cursor);
[[nodiscard]] KviewCallbackRecord read_kview_callback(KviewCursor& cursor);
[[nodiscard]] KviewChildRecord read_kview_child(KviewCursor& cursor);
[[nodiscard]] KviewAgentTable read_kview_agents(const KviewSection& section);
[[nodiscard]] KviewAgentRecord read_kview_agent(KviewCursor& cursor);
[[nodiscard]] KviewAgentActionRecord read_kview_agent_action(KviewCursor& cursor);

struct KviewReactiveBindingSummary {
    uint32_t template_id = 0;
    uint32_t structural_slot_id = 0;
    uint16_t property_id = 0;
    DirtyTier dirty_tier = DirtyTier::DIRTY_PAINT;
    uint32_t expr_offset = 0;
    uint32_t end_offset = 0;
    std::vector<uint32_t> field_imports;
};

struct KviewSignalDependencyMap {
    std::vector<KviewReactiveBindingSummary> property_bindings;
    std::vector<uint32_t> structural_field_imports;
    bool has_child_invocations = false;
};

[[nodiscard]] KviewSignalDependencyMap inspect_kview_signal_dependencies(const KviewModuleView& module);

} // namespace kova::view_backend
