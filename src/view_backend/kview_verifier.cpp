#include "kovar/view_backend/agent_schema.hpp"

#include "utf8.hpp"

#include <algorithm>
#include <bit>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace kovar::view_backend {
namespace {

using enum CodecId;
using enum Opcode;
using FieldKey = std::pair<uint64_t, uint32_t>;
using CallbackKey = std::tuple<uint64_t, uint64_t, CallbackRole>;
using CanvasSlots = std::set<std::pair<uint32_t, uint32_t>>;
struct AgentPrograms {
    std::unordered_map<uint64_t, PrimitiveKind> slots;
    std::unordered_set<uint32_t> row_templates;
};

uint64_t agent_slot_key(uint32_t template_id, uint32_t slot_id) {
    return (uint64_t{template_id} << 32) | slot_id;
}

constexpr uint8_t kBoundaryMask = BOUNDARY_RELAYOUT_RIGID | BOUNDARY_REPAINT_LAYER;
constexpr uint8_t kPlatformMask =
    PLATFORM_MACOS | PLATFORM_WINDOWS | PLATFORM_LINUX_GTK4 | PLATFORM_WEB | PLATFORM_SIM;

void require(bool valid, const char* error) {
    if (!valid) throw std::runtime_error(error);
}

void check_index(uint64_t index, size_t count, const char* error) {
    require(index < count, error);
}

void check_record_size(const KviewSection& section, uint32_t width) {
    require(uint64_t{section.count} * width == section.length, "invalid KVW1 record count or length");
}

void require_end(const KviewCursor& cursor) {
    require(cursor.remaining() == 0, "trailing bytes in KVW1 section");
}

void verify_strings(const KviewSection& section, std::vector<std::string_view>* pool) {
    require(section.count <= section.length / sizeof(uint32_t), "invalid KVW1 STRP count");
    if (pool) pool->reserve(section.count);
    KviewCursor cursor(section.bytes);
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto text = cursor.read_string();
        require(detail::valid_utf8(text), "invalid UTF-8 in KVW1 STRP");
        if (pool) pool->push_back(text);
    }
    require_end(cursor);
}

bool value_codec(CodecId codec) {
    return codec_width(codec) != 0 && codec != SignalHandle8;
}

bool numeric_codec(CodecId codec) {
    return codec == I32 || codec == I64 || codec == U32 || codec == U64 ||
           codec == F32 || codec == F64;
}

CodecId read_literal(KviewCursor& cursor, uint32_t string_count) {
    const auto codec = static_cast<CodecId>(cursor.read<uint16_t>());
    require(cursor.read<uint16_t>() == 0, "nonzero KVW1 literal reserved bits");
    const auto bits = cursor.read<uint64_t>();
    require(value_codec(codec), "invalid KVW1 literal codec");
    if (codec == GermanString24) {
        check_index(bits, string_count, "KVW1 string literal index out of bounds");
    } else if (codec == Bool) {
        require(bits <= 1, "invalid KVW1 Bool literal");
    } else if (codec_width(codec) == 4) {
        require(bits <= UINT32_MAX, "noncanonical KVW1 32-bit literal");
    }
    return codec;
}

void check_property(PropertyId id, DirtyTier tier, CodecId codec) {
    const auto* schema = property_schema(id);
    require(schema && schema->dirty_tier == tier && schema->codec_id == codec,
            "KVW1 property dirty tier or codec violates schema");
}

PropertyId verify_literal_property(KviewCursor& cursor, uint32_t string_count) {
    const auto id = static_cast<PropertyId>(cursor.read<uint16_t>());
    const auto tier = static_cast<DirtyTier>(cursor.read<uint8_t>());
    require(cursor.read<uint8_t>() == 0, "nonzero KVW1 property reserved bits");
    check_property(id, tier, read_literal(cursor, string_count));
    return id;
}

void verify_styles(const KviewSection& section, uint32_t string_count) {
    KviewCursor cursor(section.bytes);
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto count = cursor.read<uint32_t>();
        require(count <= property_schemas().size(), "too many KVW1 style properties");
        std::optional<PropertyId> previous;
        for (uint32_t j = 0; j < count; ++j) {
            const auto id = verify_literal_property(cursor, string_count);
            require(!previous || *previous < id, "KVW1 style properties are not normalized");
            previous = id;
        }
    }
    require_end(cursor);
}

struct ResolvedField {
    CodecId codec;
    std::optional<CodecId> signal_codec;
};

std::vector<ResolvedField> verify_fields(const KviewSection& section, const ViewHostRegistry& registry) {
    check_record_size(section, kKviewImportSize);
    std::map<FieldKey, const FieldImport*> allowed;
    for (const auto& field : registry.field_imports) {
        require(allowed.emplace(FieldKey{field.owner_type_id, field.field_id}, &field).second,
                "ambiguous KVW1 host field contract");
    }

    std::vector<ResolvedField> fields;
    fields.reserve(section.count);
    KviewCursor cursor(section.bytes);
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto field = read_kview_field(cursor);
        require(field.width != 0 && field.width == codec_width(field.codec_id) &&
                std::has_single_bit(field.align) && field.offset % field.align == 0 &&
                uint64_t{field.offset} + field.width <= UINT32_MAX,
                "invalid KVW1 field layout");
        const FieldKey key{field.owner_type_id, field.field_id};
        const auto host = allowed.find(key);
        require(host != allowed.end() && *host->second == field, "unauthorized KVW1 field import");
        const auto signal = registry.signal_value_codecs.find(key);
        fields.push_back({field.codec_id,
            signal == registry.signal_value_codecs.end() ? std::nullopt : std::optional{signal->second}});
    }
    return fields;
}

std::vector<const CallbackContract*> verify_callbacks(
    const KviewSection& section, const ViewHostRegistry& registry, uint32_t string_count, bool sandbox) {
    check_record_size(section, kKviewImportSize);
    std::map<CallbackKey, const CallbackContract*> allowed;
    for (const auto& callback : registry.callback_imports) {
        const auto& import = callback.import;
        require(allowed.emplace(CallbackKey{import.callback_id, import.signature_id, import.role},
                                &callback).second,
                "ambiguous KVW1 host callback contract");
    }

    std::vector<const CallbackContract*> callbacks;
    callbacks.reserve(section.count);
    KviewCursor cursor(section.bytes);
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto callback = read_kview_callback(cursor);
        check_index(callback.name_str_idx, string_count, "KVW1 callback name index out of bounds");
        require(callback.role <= CallbackRole::AgentActionEntry, "invalid KVW1 callback role");
        const auto host = allowed.find({callback.callback_id, callback.signature_id, callback.role});
        require(host != allowed.end(), "unauthorized KVW1 callback import");
        const auto& contract = *host->second;
        require(!sandbox || (callback.package_callable && contract.import.package_callable),
                "KVW1 callback is private to the host");
        if (callback.role == CallbackRole::AgentActionEntry)
            require(callback.package_callable == contract.import.package_callable,
                    "KVW1 agent callback authorization mismatch");
        require(contract.parameters.size() <= kMaxViewDepth &&
                std::ranges::all_of(contract.parameters, value_codec) &&
                (!contract.result || (callback.role != CallbackRole::EventVoid && value_codec(*contract.result))),
                "invalid KVW1 host callback type contract");
        callbacks.push_back(&contract);
    }
    return callbacks;
}

void verify_children(const KviewSection& section, const ViewHostRegistry& registry, uint32_t string_count) {
    check_record_size(section, kKviewImportSize);
    std::map<uint64_t, uint64_t> allowed;
    for (const auto& child : registry.child_imports) {
        require(allowed.emplace(child.child_view_id, child.bmeta_contract_hash).second,
                "ambiguous KVW1 host child view contract");
    }
    KviewCursor cursor(section.bytes);
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto child = read_kview_child(cursor);
        check_index(child.name_str_idx, string_count, "KVW1 child name index out of bounds");
        const auto host = allowed.find(child.child_view_id);
        require(host != allowed.end() && host->second == child.bmeta_contract_hash,
                "unauthorized KVW1 child view import");
    }
}

void verify_html(const KviewSection& section, uint32_t string_count) {
    KviewCursor cursor(section.bytes);
    const auto fragments = cursor.read<uint32_t>();
    const auto css = cursor.read<uint32_t>();
    require(uint64_t{fragments} + css == section.count &&
            uint64_t{section.count} * sizeof(uint32_t) == cursor.remaining(),
            "invalid KVW1 HTML table size");
    for (uint32_t i = 0; i < section.count; ++i)
        check_index(cursor.read<uint32_t>(), string_count, "KVW1 HTML string index out of bounds");
}

class SourceMapVerifier {
public:
    SourceMapVerifier(std::optional<KviewSection> section, uint32_t string_count)
        : cursor_(section ? section->bytes : std::span<const uint8_t>{}), string_count_(string_count) {
        if (section) check_record_size(*section, kKviewSourceMapEntrySize);
        read_next();
    }

    void instruction(uint32_t pc) {
        if (!next_pc_) return;
        require(*next_pc_ >= pc, "KVW1 source map pc is outside an instruction boundary or out of order");
        if (*next_pc_ != pc) return;
        read_next();
        require(!next_pc_ || *next_pc_ > pc, "unordered KVW1 source map");
    }

    void finish() const { require(!next_pc_, "KVW1 source map pc is outside the program"); }

private:
    KviewCursor cursor_;
    uint32_t string_count_;
    std::optional<uint32_t> next_pc_;

    void read_next() {
        next_pc_.reset();
        if (cursor_.remaining() == 0) return;
        next_pc_ = cursor_.read<uint32_t>();
        check_index(cursor_.read<uint32_t>(), string_count_, "KVW1 source map file index out of bounds");
        (void)cursor_.read<uint32_t>(); // line
        (void)cursor_.read<uint32_t>(); // col
    }
};

struct TemplateEdge {
    size_t callee;
    uint32_t caller_depth;
    bool each;
};

struct TemplateInfo {
    KviewProgram program;
    uint32_t depth = 0;
    std::vector<TemplateEdge> calls;
};

struct ProgramContext {
    uint32_t strings;
    uint32_t styles;
    uint32_t children;
    std::span<const ResolvedField> fields;
    std::span<const CallbackContract* const> callbacks;
    bool expressions_enabled;
    AgentPrograms* agent_programs;
    CanvasSlots& canvas_slots;
};

class ProgramVerifier {
public:
    ProgramVerifier(const ProgramContext& context, const std::map<uint32_t, size_t>& ids,
                    SourceMapVerifier& source_map)
        : context_(context), ids_(ids), source_map_(source_map) {}

    void verify(TemplateInfo& view) {
        KviewCursor cursor(view.program.bytes);
        while (cursor.remaining() != 0) {
            const auto pc = view.program.offset + view.program.bytes.size() - cursor.remaining();
            source_map_.instruction(static_cast<uint32_t>(pc));
            const auto opcode = static_cast<Opcode>(cursor.read<uint8_t>());
            if (opcode != OpenNode) require(depth_ != 0, "KVW1 instruction outside a node");
            switch (opcode) {
                case OpenNode:
                    open_node(cursor, view.program.template_id);
                    view.depth = std::max(view.depth, depth_);
                    break;
                case CloseNode:
                    require_empty_stack();
                    --depth_;
                    break;
                case SetLiteralProperty: case SetPlatformProperty:
                    require_empty_stack();
                    if (opcode == SetPlatformProperty) {
                        const auto mask = cursor.read<uint8_t>();
                        require(mask != 0 && (mask & ~kPlatformMask) == 0,
                                "invalid KVW1 platform mask");
                    }
                    (void)verify_literal_property(cursor, context_.strings);
                    break;
                case WriteProperty: {
                    const auto id = static_cast<PropertyId>(cursor.read<uint16_t>());
                    const auto tier = static_cast<DirtyTier>(cursor.read<uint8_t>());
                    const auto codec = static_cast<CodecId>(cursor.read<uint16_t>());
                    check_property(id, tier, codec);
                    pop(codec);
                    require_empty_stack();
                    break;
                }
                case BindEvent:
                    require_empty_stack();
                    (void)cursor.read<uint32_t>(); // event_id
                    require(callback(cursor).import.role == CallbackRole::EventVoid,
                            "non-event KVW1 callback bound as event");
                    break;
                case When: case Each: case InvokeChild:
                    invoke(opcode, cursor, view);
                    break;
                default:
                    expression(opcode, cursor);
                    break;
            }
        }
        require_empty_stack();
        require(depth_ == 0, "unclosed KVW1 node");
    }

private:
    const ProgramContext& context_;
    const std::map<uint32_t, size_t>& ids_;
    SourceMapVerifier& source_map_;
    uint32_t depth_ = 0;
    std::vector<CodecId> stack_;
    std::set<uint32_t> slots_;

    void push(CodecId codec) {
        require(stack_.size() < kMaxViewDepth, "KVW1 expression stack limit exceeded");
        stack_.push_back(codec);
    }

    CodecId pop() {
        require(!stack_.empty(), "KVW1 expression stack underflow");
        const auto codec = stack_.back();
        stack_.pop_back();
        return codec;
    }

    void pop(CodecId codec) { require(pop() == codec, "KVW1 expression type mismatch"); }

    void require_empty_stack() const {
        require(stack_.empty(), "unbalanced KVW1 expression stack");
    }

    uint32_t slot(KviewCursor& cursor) {
        const auto id = cursor.read<uint32_t>();
        require(slots_.insert(id).second, "duplicate KVW1 structural slot");
        return id;
    }

    void open_node(KviewCursor& cursor, uint32_t template_id) {
        require_empty_stack();
        require(++depth_ <= kMaxViewDepth, "KVW1 nesting depth exceeds 1024");
        const auto primitive = static_cast<PrimitiveKind>(cursor.read<uint8_t>());
        require(primitive <= PrimitiveKind::Overlay, "unknown KVW1 primitive");
        const auto tier = static_cast<DirtyTier>(cursor.read<uint8_t>());
        require(tier <= DirtyTier::DIRTY_TREE, "unknown KVW1 node dirty tier");
        const auto boundary_flags = cursor.read<uint8_t>();
        require((boundary_flags & ~kBoundaryMask) == 0, "invalid KVW1 boundary flags");
        const auto id = slot(cursor);
        if (!context_.canvas_slots.empty() && context_.canvas_slots.erase({template_id, id}))
            require(is_canvas_tape_target(primitive, tier, boundary_flags),
                    "KVW1 canvas tape requires a Canvas paint layer");
        if (context_.agent_programs)
            context_.agent_programs->slots.emplace(agent_slot_key(template_id, id), primitive);
        const auto style = cursor.read<uint32_t>();
        if (style != kNoIndex) check_index(style, context_.styles, "KVW1 style index out of bounds");
    }

    void template_call(uint32_t id, TemplateInfo& view, bool each) {
        const auto target = ids_.find(id);
        require(target != ids_.end(), "unknown KVW1 child template id");
        view.calls.push_back({target->second, depth_, each});
    }

    void invoke(Opcode opcode, KviewCursor& cursor, TemplateInfo& view) {
        if (opcode == When) pop(Bool);
        if (opcode == Each) pop(U32);
        require_empty_stack();
        require(cursor.read<uint8_t>() == static_cast<uint8_t>(DirtyTier::DIRTY_TREE),
                "incorrect KVW1 structural dirty tier");
        slot(cursor);
        const auto target = cursor.read<uint32_t>();
        if (opcode == InvokeChild) {
            check_index(target, context_.children, "KVW1 child view index out of bounds");
            view.depth = std::max(view.depth, depth_ + 1);
        } else {
            template_call(target, view, opcode == Each);
            if (opcode == When) {
                const auto else_template = cursor.read<uint32_t>();
                if (else_template != kNoIndex) template_call(else_template, view, false);
            }
        }
    }

    const CallbackContract& callback(KviewCursor& cursor) {
        const auto index = cursor.read<uint32_t>();
        check_index(index, context_.callbacks.size(), "KVW1 callback index out of bounds");
        return *context_.callbacks[index];
    }

    void expression(Opcode opcode, KviewCursor& cursor) {
        require(context_.expressions_enabled, "KVW1 expression feature is required");
        switch (opcode) {
            case PushLiteral:
                push(read_literal(cursor, context_.strings));
                break;
            case ReadField: case ReadSignal: {
                const auto index = cursor.read<uint32_t>();
                check_index(index, context_.fields.size(), "KVW1 field index out of bounds");
                const auto& field = context_.fields[index];
                if (opcode == ReadSignal) {
                    require(field.codec == SignalHandle8 && field.signal_codec && value_codec(*field.signal_codec),
                            "KVW1 signal read lacks a host value codec");
                    push(*field.signal_codec);
                } else {
                    require(value_codec(field.codec), "KVW1 field read requires a value codec");
                    push(field.codec);
                }
                break;
            }
            case DispatchThunk: {
                const auto& contract = callback(cursor);
                require(contract.import.role != CallbackRole::EventVoid,
                        "KVW1 event callback dispatched as a thunk");
                require(contract.import.role <= CallbackRole::PackageHostFn,
                        "KVW1 agent callback dispatched as a thunk");
                for (auto it = contract.parameters.rbegin(); it != contract.parameters.rend(); ++it)
                    pop(*it);
                if (contract.result) push(*contract.result);
                break;
            }
            case Add: case Subtract: case Multiply: case Divide: case Less: {
                const auto rhs = pop();
                require(numeric_codec(rhs), "KVW1 arithmetic requires a numeric codec");
                pop(rhs);
                push(opcode == Less ? Bool : rhs);
                break;
            }
            case Equal: {
                const auto rhs = pop();
                pop(rhs);
                push(Bool);
                break;
            }
            case Not: case And: case Or:
                pop(Bool);
                if (opcode != Not) pop(Bool);
                push(Bool);
                break;
            case ToString:
                (void)pop();
                push(GermanString24);
                break;
            case Concat:
                pop(GermanString24);
                pop(GermanString24);
                push(GermanString24);
                break;
            default:
                throw std::runtime_error("unknown KVW1 opcode");
        }
    }
};

void verify_template_graph(std::vector<TemplateInfo>& templates) {
    // Compute the longest nesting path from leaves toward callers. A graph
    // with nodes left over after processing the leaves contains a cycle.
    struct Dependency { size_t caller; uint32_t caller_depth; };
    std::vector<std::vector<Dependency>> callers(templates.size());
    std::vector<size_t> outstanding;
    std::vector<size_t> ready;
    outstanding.reserve(templates.size());
    for (size_t i = 0; i < templates.size(); ++i) {
        auto& view = templates[i];
        outstanding.push_back(view.calls.size());
        if (view.calls.empty()) ready.push_back(i);
        for (const auto& call : view.calls)
            callers[call.callee].push_back({i, call.caller_depth});
    }

    size_t completed = 0;
    while (!ready.empty()) {
        const auto index = ready.back();
        ready.pop_back();
        ++completed;
        const auto depth = templates[index].depth;
        require(depth <= kMaxViewDepth, "KVW1 nesting depth exceeds 1024");
        for (const auto& dependency : callers[index]) {
            auto& caller_depth = templates[dependency.caller].depth;
            caller_depth = std::max(caller_depth, dependency.caller_depth + std::max(depth, 1u));
            if (--outstanding[dependency.caller] == 0) ready.push_back(dependency.caller);
        }
    }
    require(completed == templates.size(), "cycle in KVW1 child templates");
}

void verify_programs(const KviewSection& section, const ProgramContext& context,
                     SourceMapVerifier& source_map) {
    require(section.count != 0 && section.count <= section.length / kKviewProgramEntrySize,
            "invalid KVW1 program table size");
    std::vector<TemplateInfo> templates;
    templates.reserve(section.count);
    std::map<uint32_t, size_t> ids;

    size_t next_offset = section.count * kKviewProgramEntrySize;
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto program = read_kview_program(section, i);
        require(program.offset == next_offset, "noncontiguous KVW1 program bytecode");
        require(program.template_id != kNoIndex && ids.emplace(program.template_id, i).second,
                "invalid or duplicate KVW1 template id");
        templates.push_back({program, 0, {}});
        next_offset += program.bytes.size();
    }
    require(next_offset == section.length, "unclaimed KVW1 program bytes");
    for (auto& view : templates) ProgramVerifier(context, ids, source_map).verify(view);
    require(context.canvas_slots.empty(), "unknown KVW1 canvas tape slot");
    source_map.finish();
    verify_template_graph(templates);
    if (context.agent_programs) {
        struct Calls { bool each = false; bool when = false; };
        std::vector<Calls> incoming(templates.size());
        for (const auto& view : templates) {
            for (const auto& edge : view.calls) {
                incoming[edge.callee].each |= edge.each;
                incoming[edge.callee].when |= !edge.each;
            }
        }
        // VirtualList and Each both lower their row to the Each opcode.
        for (size_t i = 1; i < templates.size(); ++i) {
            if (incoming[i].each && !incoming[i].when)
                context.agent_programs->row_templates.insert(templates[i].program.template_id);
        }
    }
}

AgentSidecar verify_agents(const KviewSection& section, AgentSidecar sidecar,
                           std::span<const std::string_view> strings, const AgentPrograms& programs,
                           std::span<const CallbackContract* const> callbacks) {
    const auto table = read_kview_agents(section);
    require(section.count >= sidecar.nodes.size(), "invalid KVW1 AGNT record count");
    KviewCursor records(table.records);
    KviewCursor payload(table.payload);
    require(std::ranges::equal(table.schema_digest, sidecar.digests.schema),
            "agent schema_digest differs from trusted KVW1");
    require(std::ranges::equal(table.policy_digest, sidecar.digests.policy),
            "agent policy_digest differs from trusted KVW1");

    auto check_text = [&](uint32_t index, std::string_view expected) {
        check_index(index, strings.size(), "KVW1 AGNT STRP index out of bounds");
        require(strings[index] == expected, "KVW1 AGNT text differs from agent sidecar");
    };
    std::vector<AgentSchemaNode> policy_nodes;
    policy_nodes.reserve(sidecar.nodes.size());
    std::optional<uint64_t> previous;
    size_t visible = 0;
    for (uint32_t i = 0; i < section.count; ++i) {
        const auto record = read_kview_agent(records);
        const auto key = agent_slot_key(record.template_id, record.structural_slot_id);
        require(programs.slots.contains(key),
                "KVW1 AGNT template or node slot out of bounds");
        require(!previous || key > *previous, "duplicate or unsorted KVW1 AGNT slot");
        previous = key;

        const auto policy = static_cast<AgentPolicy>(record.policy_and_flags & 0xff);
        const auto flags = static_cast<uint8_t>(record.policy_and_flags >> 8);
        auto& node = policy_nodes.emplace_back();
        if (policy == AgentPolicy::Hidden) {
            require(record.kind_str_idx == kNoIndex && record.label_prog_or_str == kNoIndex &&
                    record.row_slot_id == kNoIndex && flags <= 15, "invalid Hidden KVW1 AGNT record");
            node.descriptor.template_id = record.template_id;
            node.descriptor.structural_slot_id = record.structural_slot_id;
            node.descriptor.policy_kind = policy;
            node.descriptor.agent_flags = flags;
        } else {
            require(visible < sidecar.nodes.size(), "KVW1 AGNT record missing from sidecar");
            node = std::move(sidecar.nodes[visible++]);
            check_text(record.kind_str_idx, node.descriptor.component_kind);
            check_text(record.label_prog_or_str, node.descriptor.label);
        }
        const auto& d = node.descriptor;
        require(record.template_id == d.template_id && record.structural_slot_id == d.structural_slot_id,
                "KVW1 AGNT slot identity mismatch");
        if (record.row_slot_id != kNoIndex) {
            const auto row = programs.slots.find(agent_slot_key(record.template_id, record.row_slot_id));
            require(row != programs.slots.end() && row->second == PrimitiveKind::Text,
                    "KVW1 AGNT row text slot out of bounds or not Text");
            require(programs.row_templates.contains(record.template_id),
                    "KVW1 AGNT row text slot outside an Each row template");
        }
        require(record.row_slot_id == d.row_text_slot.value_or(kNoIndex), "KVW1 AGNT row slot mismatch");
        require(policy == d.policy_kind && flags == d.agent_flags, "KVW1 AGNT policy or flags mismatch");
        require(record.section_list_idx == section.length - payload.remaining(),
                "invalid KVW1 AGNT section list offset");
        require(payload.read<uint32_t>() == d.section_chain.size(), "KVW1 AGNT section list count mismatch");
        for (const auto& name : d.section_chain) check_text(payload.read<uint32_t>(), name);

        require(record.action_table_offset == section.length - payload.remaining(),
                "invalid KVW1 AGNT action table offset");
        require(record.action_count == d.actions.size(), "KVW1 AGNT action count mismatch");
        for (const auto& action : d.actions) {
            const auto wire_action = read_kview_agent_action(payload);
            check_text(wire_action.name_str_idx, action.name);
            const auto index = wire_action.callback_import;
            check_index(index, callbacks.size(), "KVW1 AGNT CIMP index out of bounds");
            require(index == action.callback_import, "KVW1 AGNT callback index mismatch");
            const auto& callback = *callbacks[index];
            require(callback.import.role == CallbackRole::AgentActionEntry &&
                    callback.parameters == action.args, "KVW1 AGNT callback signature mismatch");
            require(wire_action.arg_count == action.args.size(), "KVW1 AGNT argument count mismatch");
            KviewCursor codecs(wire_action.arg_codecs);
            for (const auto codec : action.args)
                require(codecs.read<uint32_t>() == static_cast<uint32_t>(codec),
                        "KVW1 AGNT argument codec mismatch");
        }
    }
    require_end(payload);
    require(visible == sidecar.nodes.size(), "agent sidecar descriptor missing from KVW1 AGNT");
    require(compute_agent_policy_digest(policy_nodes) == sidecar.digests.policy,
            "agent policy_digest differs from KVW1 AGNT records");
    // The trusted projection grants public value access only to descriptors
    // with proven provenance. A verified Text opcode alone grants no access.
    const auto node_key = [](const AgentSchemaNode& node) {
        return agent_slot_key(node.descriptor.template_id, node.descriptor.structural_slot_id);
    };
    for (const auto& node : policy_nodes) {
        const auto& d = node.descriptor;
        if (!d.row_text_slot) continue;
        const auto key = agent_slot_key(d.template_id, *d.row_text_slot);
        const auto text = std::ranges::lower_bound(policy_nodes, key, {}, node_key);
        require(text != policy_nodes.end() && node_key(*text) == key && agent_value_is_public(*text),
                "KVW1 AGNT row text slot lacks a public descriptor");
    }
    sidecar.nodes = std::move(policy_nodes);
    return sidecar;
}

KviewVerificationResult verify_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode,
    std::string_view sidecar_json, AgentSidecar* verified_agents) {
    try {
        auto module = KviewModuleView::read(bytes);
        const auto& header = module.header();
        require(header.target_abi_id == registry.target_abi_id, "KVW1 target ABI mismatch");
        require(header.state_layout_fingerprint == registry.state_layout_fingerprint,
                "KVW1 state layout fingerprint mismatch");
        const bool sandbox = sandbox_mode || (header.required_features & FEAT_SANDBOX_PKG);
        const auto strings = *module.section(SectionTag::STRP);
        const auto styles = *module.section(SectionTag::STYL);
        const auto children = *module.section(SectionTag::CHLD);
        const auto agents = module.section(SectionTag::AGNT);
        require(!agents || !sidecar_json.empty(), "KVW1 AGNT requires an agent sidecar");
        std::vector<std::string_view> string_pool;
        verify_strings(strings, agents ? &string_pool : nullptr);
        verify_styles(styles, strings.count);
        const auto fields = verify_fields(*module.section(SectionTag::FIMP), registry);
        const auto callbacks = verify_callbacks(
            *module.section(SectionTag::CIMP), registry, strings.count, sandbox);
        verify_children(children, registry, strings.count);
        if (const auto html = module.section(SectionTag::HTML)) verify_html(*html, strings.count);
        SourceMapVerifier source_map(module.section(SectionTag::SMAP), strings.count);
        AgentPrograms agent_programs;
        CanvasSlots canvas_slots;
        if (const auto canvas = module.section(SectionTag::CTAP)) {
            KviewCanvasTapeReader reader(*canvas);
            while (!reader.done()) {
                const auto record = reader.next();
                canvas_slots.emplace(record.template_id, record.structural_slot_id);
            }
        }
        verify_programs(*module.section(SectionTag::PROG),
                        {strings.count, styles.count, children.count, fields, callbacks,
                         bool(header.required_features & FEAT_EXPR_BYTECODE),
                         agents ? &agent_programs : nullptr, canvas_slots}, source_map);
        if (!sidecar_json.empty()) {
            const std::string_view view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            auto sidecar = read_agent_sidecar(view, sidecar_json);
            if (agents) {
                sidecar = verify_agents(*agents, std::move(sidecar), string_pool, agent_programs, callbacks);
            } else {
                require(sidecar.nodes.empty(), "KVW1 agent sidecar requires an AGNT section");
                require(sidecar.digests.policy == compute_agent_policy_digest({}),
                        "agent policy_digest mismatch for KVW1 without AGNT");
            }
            if (verified_agents) *verified_agents = std::move(sidecar);
        } else if (verified_agents) {
            *verified_agents = AgentSidecar{.digests = compute_agent_schema_digests({})};
        }
        return {module, {}};
    } catch (const std::runtime_error& error) {
        return {std::nullopt, error.what()};
    }
}

} // namespace

KviewVerificationResult verify_kview_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode) {
    return verify_module(bytes, registry, sandbox_mode, {}, nullptr);
}

KviewVerificationResult verify_kview_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode,
    std::string_view sidecar_json) {
    return verify_module(bytes, registry, sandbox_mode, sidecar_json, nullptr);
}

KviewVerificationResult verify_kview_module(
    std::span<const uint8_t> bytes, const ViewHostRegistry& registry, bool sandbox_mode,
    std::string_view sidecar_json, AgentSidecar& verified_agents) {
    return verify_module(bytes, registry, sandbox_mode, sidecar_json, &verified_agents);
}

} // namespace kovar::view_backend
