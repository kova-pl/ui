#include "kova/view_backend/kview_wire.hpp"

#include "kova/common/sha256.hpp"
#include "kova/ui/canvas.hpp"
#include "kova/view_backend/agent_schema.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <map>
#include <tuple>

namespace kova::view_backend {
namespace {

constexpr std::array kTags{
    SectionTag::STRP, SectionTag::STYL, SectionTag::FIMP, SectionTag::CIMP,
    SectionTag::CHLD, SectionTag::PROG, SectionTag::HTML, SectionTag::SMAP, SectionTag::AGNT,
    SectionTag::CTAP,
};
constexpr size_t kRequiredSectionCount = 6;
using Bytes = std::vector<uint8_t>;

uint32_t wire_size(uint64_t size) {
    if (size >= kNoIndex) throw std::runtime_error("KVW1 wire size limit exceeded");
    return static_cast<uint32_t>(size);
}

template<class T>
void write(Bytes& bytes, T value) {
    static_assert(std::is_unsigned_v<T>);
    for (size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

void patch_u32(Bytes& bytes, size_t offset, uint32_t value) {
    for (size_t i = 0; i < sizeof(value); ++i)
        bytes[offset + i] = static_cast<uint8_t>(value >> (8 * i));
}

uint32_t pad_section(Bytes& bytes) {
    while (bytes.size() % kKviewSectionAlignment != 0) bytes.push_back(0);
    return wire_size(bytes.size());
}

void write_field(Bytes& out, const FieldImport& field) {
    write(out, field.owner_type_id);
    write(out, field.field_id);
    write(out, static_cast<uint16_t>(field.codec_id));
    write(out, field.align);
    write(out, field.offset);
    write(out, field.width);
}

struct SectionData {
    Bytes bytes;
    uint32_t count = 0;
};

class StringPool {
public:
    uint32_t intern(std::string_view value) {
        if (const auto it = indexes_.find(value); it != indexes_.end()) return it->second;
        if (!detail::valid_utf8(value)) throw std::runtime_error("invalid KVW1 string UTF-8");
        const auto index = wire_size(indexes_.size());
        indexes_.emplace(value, index);
        write(data_.bytes, wire_size(value.size()));
        data_.bytes.insert(data_.bytes.end(), value.begin(), value.end());
        ++data_.count;
        return index;
    }

    SectionData release() { return std::move(data_); }

private:
    // The inputs to intern() come from the immutable HIR and encode options.
    std::map<std::string_view, uint32_t, std::less<>> indexes_;
    SectionData data_;
};

void write_literal(Bytes& out, StringPool& strings, const Literal& literal) {
    write(out, static_cast<uint16_t>(literal.codec_id));
    write(out, uint16_t{0});
    auto bits = literal.bits;
    if (literal.codec_id == CodecId::GermanString24) {
        if (bits != 0) throw std::runtime_error("string literal has scalar bits");
        bits = strings.intern(literal.text);
    } else if (!literal.text.empty()) {
        throw std::runtime_error("scalar literal has string text");
    }
    write(out, bits);
}

void write_property(Bytes& out, StringPool& strings, const PropertyWrite& property) {
    write(out, static_cast<uint16_t>(property.property_id));
    write(out, static_cast<uint8_t>(property.dirty_tier));
    write(out, uint8_t{0});
    write_literal(out, strings, property.value);
}

SectionData encode_styles(StringPool& strings, const std::vector<StyleConstant>& styles) {
    SectionData data;
    data.count = wire_size(styles.size());
    for (const auto& style : styles) {
        std::vector<const PropertyWrite*> props;
        props.reserve(style.props.size());
        for (const auto& prop : style.props) props.push_back(&prop);
        std::ranges::sort(props, {}, [](const PropertyWrite* prop) { return prop->property_id; });
        write(data.bytes, wire_size(props.size()));
        std::optional<PropertyId> previous;
        for (const auto* prop : props) {
            if (previous == prop->property_id) throw std::runtime_error("duplicate style property");
            previous = prop->property_id;
            write_property(data.bytes, strings, *prop);
        }
    }
    return data;
}

class ProgramEncoder {
public:
    ProgramEncoder(StringPool& strings, SectionData* source_map)
        : strings_(strings), source_map_(source_map) {}

    SectionData encode(const std::vector<ViewTemplate>& templates) {
        if (templates.empty()) throw std::runtime_error("missing root view template");
        data_.count = wire_size(templates.size());
        data_.bytes.resize(wire_size(uint64_t{data_.count} * kKviewProgramEntrySize));
        for (size_t index = 0; index < templates.size(); ++index) {
            const auto offset = wire_size(data_.bytes.size());
            const auto entry = index * kKviewProgramEntrySize;
            patch_u32(data_.bytes, entry, templates[index].template_id);
            patch_u32(data_.bytes, entry + 4, offset);
            encode_template(templates[index]);
            patch_u32(data_.bytes, entry + 8, wire_size(data_.bytes.size() - offset));
        }
        return std::move(data_);
    }

    bool uses_expressions() const noexcept { return uses_expressions_; }

private:
    StringPool& strings_;
    SectionData* source_map_;
    SectionData data_;
    bool uses_expressions_ = false;

    void op(Opcode opcode) { write(data_.bytes, static_cast<uint8_t>(opcode)); }

    void expression(const std::vector<ExprInstruction>& code) {
        if (code.empty()) throw std::runtime_error("missing view expression");
        uses_expressions_ = true;
        constexpr std::array opcodes{
            Opcode::PushLiteral, Opcode::ReadField, Opcode::ReadSignal, Opcode::DispatchThunk,
            Opcode::Add, Opcode::Subtract, Opcode::Multiply, Opcode::Divide, Opcode::Equal,
            Opcode::Less, Opcode::Not, Opcode::And, Opcode::Or, Opcode::ToString, Opcode::Concat,
        };
        for (const auto& instruction : code) {
            const auto index = static_cast<size_t>(instruction.op);
            if (index >= opcodes.size()) throw std::runtime_error("unknown ViewHIR expression opcode");
            op(opcodes[index]);
            switch (instruction.op) {
                case ExprOp::Literal:
                    write_literal(data_.bytes, strings_, instruction.value);
                    break;
                case ExprOp::ReadField: case ExprOp::ReadSignal: case ExprOp::DispatchThunk:
                    write(data_.bytes, instruction.import_idx);
                    break;
                default:
                    break;
            }
        }
    }

    void source_mark(const SourceSpan& span) {
        if (!source_map_ || span.file.empty()) return;
        write(source_map_->bytes, wire_size(data_.bytes.size()));
        write(source_map_->bytes, strings_.intern(span.file));
        write(source_map_->bytes, span.line);
        write(source_map_->bytes, span.col);
        ++source_map_->count;
    }

    void open_node(const ViewNode& node) {
        source_mark(node.source_span);
        op(Opcode::OpenNode);
        write(data_.bytes, static_cast<uint8_t>(node.primitive));
        write(data_.bytes, static_cast<uint8_t>(node.dirty_tier));
        write(data_.bytes, node.boundary_flags);
        write(data_.bytes, node.structural_slot_id);
        write(data_.bytes, node.style_idx);
        for (const auto& property : node.props) {
            op(Opcode::SetLiteralProperty);
            write_property(data_.bytes, strings_, property);
        }
        for (const auto& bag : node.platform_bags) {
            for (const auto& property : bag.props) {
                op(Opcode::SetPlatformProperty);
                write(data_.bytes, bag.platform_mask);
                write_property(data_.bytes, strings_, property);
            }
        }
        for (const auto& reactive : node.rx_bindings) {
            expression(reactive.expression);
            op(Opcode::WriteProperty);
            write(data_.bytes, static_cast<uint16_t>(reactive.property_id));
            write(data_.bytes, static_cast<uint8_t>(reactive.dirty_tier));
            const auto* schema = property_schema(reactive.property_id);
            if (!schema) throw std::runtime_error("unknown reactive property");
            write(data_.bytes, static_cast<uint16_t>(schema->codec_id));
        }
        for (const auto& event : node.event_bindings) {
            op(Opcode::BindEvent);
            write(data_.bytes, event.event_id);
            write(data_.bytes, event.callback_idx);
        }
    }

    void invoke(const ChildBinding& child) {
        switch (child.kind) {
            case ChildKind::When:
                expression(child.expression);
                op(Opcode::When);
                break;
            case ChildKind::Each:
                expression(child.expression);
                op(Opcode::Each);
                break;
            case ChildKind::View:
                op(Opcode::InvokeChild);
                break;
            default:
                throw std::runtime_error("unknown ViewHIR child kind");
        }
        write(data_.bytes, static_cast<uint8_t>(DirtyTier::DIRTY_TREE));
        write(data_.bytes, child.structural_slot_id);
        write(data_.bytes, child.index);
        if (child.kind == ChildKind::When) write(data_.bytes, child.else_template);
    }

    void encode_template(const ViewTemplate& view) {
        std::vector<bool> has_parent(view.nodes.size());
        for (const auto& node : view.nodes) {
            for (const auto& child : node.children) {
                if (child.kind != ChildKind::Node) continue;
                if (child.index >= view.nodes.size() || has_parent[child.index])
                    throw std::runtime_error("invalid ViewHIR node reference");
                has_parent[child.index] = true;
            }
        }

        struct Frame { size_t node; size_t next_child; };
        std::vector<Frame> stack;
        size_t opened = 0;
        auto enter = [&](size_t node) {
            open_node(view.nodes[node]);
            stack.push_back({node, 0});
            ++opened;
        };

        for (size_t root = 0; root < view.nodes.size(); ++root) {
            if (has_parent[root]) continue;
            enter(root);
            while (!stack.empty()) {
                auto& frame = stack.back();
                const auto& children = view.nodes[frame.node].children;
                if (frame.next_child == children.size()) {
                    op(Opcode::CloseNode);
                    stack.pop_back();
                    continue;
                }
                const auto& child = children[frame.next_child++];
                if (child.kind == ChildKind::Node) enter(child.index);
                else invoke(child);
            }
        }
        if (opened != view.nodes.size()) throw std::runtime_error("cycle in ViewHIR nodes");
    }
};

SectionData encode_html(StringPool& strings, const KviewHtml& html) {
    SectionData data;
    const auto fragment_count = wire_size(html.fragments.size());
    const auto css_count = wire_size(html.atomic_css.size());
    data.count = wire_size(uint64_t{fragment_count} + css_count);
    write(data.bytes, fragment_count);
    write(data.bytes, css_count);
    for (const auto& fragment : html.fragments) write(data.bytes, strings.intern(fragment));
    for (const auto& rule : html.atomic_css) write(data.bytes, strings.intern(rule));
    return data;
}

using CanvasSlot = std::pair<uint32_t, uint32_t>;
constexpr size_t kCanvasRecordHeaderSize = 3 * sizeof(uint32_t);

bool validate_canvas_payload(ui::CanvasTape tape) {
    try {
        return ui::canvas_detail::validate_tape(tape, detail::valid_utf8);
    } catch (const std::invalid_argument& error) {
        throw std::runtime_error(error.what());
    }
}

SectionData encode_canvas_tapes(const ViewHirUnit& unit, std::span<const KviewCanvasTape> tapes,
                                bool& uses_prose) {
    struct Binding {
        ui::CanvasTape tape;
        bool found = false;
    };
    std::map<CanvasSlot, Binding> ordered;
    for (const auto& record : tapes) {
        const CanvasSlot slot{record.template_id, record.structural_slot_id};
        if (!ordered.emplace(slot, Binding{{record.bytes}}).second)
            throw std::runtime_error("duplicate KVW1 canvas tape slot");
    }
    for (const auto& view : unit.templates) {
        for (const auto& node : view.nodes) {
            const auto binding = ordered.find({view.template_id, node.structural_slot_id});
            if (binding == ordered.end()) continue;
            if (std::exchange(binding->second.found, true))
                throw std::runtime_error("ambiguous KVW1 canvas tape slot");
            if (!is_canvas_tape_target(node))
                throw std::runtime_error("KVW1 canvas tape requires a Canvas paint layer");
        }
    }

    SectionData result;
    result.count = wire_size(tapes.size());
    for (const auto& [slot, binding] : ordered) {
        if (!binding.found) throw std::runtime_error("unknown KVW1 canvas tape slot");
        const auto tape = binding.tape;
        uses_prose |= validate_canvas_payload(tape);
        (void)wire_size(uint64_t{result.bytes.size()} + kCanvasRecordHeaderSize + tape.bytes.size());
        write(result.bytes, slot.first);
        write(result.bytes, slot.second);
        write(result.bytes, wire_size(tape.bytes.size()));
        if (!tape.bytes.empty()) {
            const auto* data = reinterpret_cast<const uint8_t*>(tape.bytes.data());
            result.bytes.insert(result.bytes.end(), data, data + tape.bytes.size());
        }
    }
    return result;
}

void write_agent_record(Bytes& bytes, const KviewAgentRecord& record) {
    write(bytes, record.template_id);
    write(bytes, record.structural_slot_id);
    write(bytes, record.kind_str_idx);
    write(bytes, record.label_prog_or_str);
    write(bytes, record.section_list_idx);
    write(bytes, record.row_slot_id);
    write(bytes, record.policy_and_flags);
    write(bytes, record.action_count);
    write(bytes, record.action_table_offset);
}

SectionData encode_agents(StringPool& strings, std::span<const AgentSchemaNode> nodes) {
    SectionData data{.count = wire_size(nodes.size())};
    const auto payload_start = wire_size(uint64_t{data.count} * kKviewAgentRecordSize + 2 * kKviewAgentDigestSize);
    data.bytes.reserve(payload_start);
    Bytes payload;

    for (const auto& node : nodes) {
        const auto& d = node.descriptor;
        const bool hidden = d.policy_kind == AgentPolicy::Hidden;
        if (d.actions.size() > std::numeric_limits<uint16_t>::max())
            throw std::runtime_error("too many KVW1 agent actions");
        const auto section_list = wire_size(uint64_t{payload_start} + payload.size());
        const auto sections = hidden ? std::span<const std::string>{} : std::span(d.section_chain);
        write(payload, wire_size(sections.size()));
        for (const auto& section : sections) write(payload, strings.intern(section));
        const auto actions = wire_size(uint64_t{payload_start} + payload.size());
        for (const auto& action : d.actions) {
            write(payload, strings.intern(action.name));
            write(payload, action.callback_import);
            write(payload, wire_size(action.args.size()));
            for (const auto codec : action.args) write(payload, static_cast<uint32_t>(codec));
        }
        write_agent_record(data.bytes, {d.template_id, d.structural_slot_id,
            hidden ? kNoIndex : strings.intern(d.component_kind), hidden ? kNoIndex : strings.intern(d.label),
            section_list, d.row_text_slot.value_or(kNoIndex),
            static_cast<uint16_t>(static_cast<uint8_t>(*d.policy_kind) | (uint16_t{d.agent_flags} << 8)),
            static_cast<uint16_t>(d.actions.size()), actions});
    }
    const auto digests = compute_agent_schema_digests(nodes);
    data.bytes.insert(data.bytes.end(), digests.schema.begin(), digests.schema.end());
    data.bytes.insert(data.bytes.end(), digests.policy.begin(), digests.policy.end());
    data.bytes.insert(data.bytes.end(), payload.begin(), payload.end());
    return data;
}

} // namespace

uint64_t compute_state_layout_fingerprint(uint32_t abi, std::span<const FieldImport> fields) {
    auto layout = std::vector(fields.begin(), fields.end());
    std::ranges::sort(layout, [](const FieldImport& a, const FieldImport& b) {
        return std::tie(a.owner_type_id, a.field_id, a.codec_id, a.align, a.offset, a.width) <
               std::tie(b.owner_type_id, b.field_id, b.codec_id, b.align, b.offset, b.width);
    });
    // KVW1 v1 hashes the original domain bytes, including the four-byte legacy prefix.
    constexpr std::string_view domain = "\x6b\x65\x65\x6c.state_layout.v1";
    Bytes material(domain.begin(), domain.end());
    write(material, abi);
    write(material, wire_size(layout.size()));
    for (const auto& field : layout) write_field(material, field);

    const auto hash = common::sha256_bytes(
        {reinterpret_cast<const char*>(material.data()), material.size()});
    return KviewCursor(hash).read<uint64_t>();
}

namespace {

std::vector<uint8_t> encode_module(const ViewHirUnit& unit, const KviewEncodeOptions& options,
                                   std::span<const AgentSchemaNode> agents) {
    if (unit.schema != kViewHirSchema) throw std::runtime_error("unsupported ViewHIR schema");
    if (!valid_target_abi_id(unit.target_abi_id)) throw std::runtime_error("invalid KVW1 target ABI");
    auto features = options.required_features;
    if ((features & ~kSupportedKviewFeatures) != 0)
        throw std::runtime_error("unsupported KVW1 required features");
    if (!options.html && (features & FEAT_SSR_SECTION))
        throw std::runtime_error("missing KVW1 HTML section");
    if (agents.empty() && (features & FEAT_AGENT_SCHEMA))
        throw std::runtime_error("missing KVW1 AGNT section");
    if (options.canvas_tapes.empty() && (features & FEAT_CANVAS_TAPE))
        throw std::runtime_error("missing KVW1 CTAP section");

    StringPool strings;
    std::array<SectionData, kTags.size()> sections;
    sections[1] = encode_styles(strings, unit.style_constants);

    auto& fields = sections[2];
    fields.count = wire_size(unit.field_imports.size());
    for (const auto& field : unit.field_imports) write_field(fields.bytes, field);

    auto& callbacks = sections[3];
    callbacks.count = wire_size(unit.callback_imports.size());
    for (const auto& callback : unit.callback_imports) {
        write(callbacks.bytes, callback.callback_id);
        write(callbacks.bytes, callback.signature_id);
        write(callbacks.bytes, static_cast<uint8_t>(callback.role));
        write(callbacks.bytes, static_cast<uint8_t>(callback.package_callable));
        write(callbacks.bytes, uint16_t{0});
        write(callbacks.bytes, strings.intern(callback.name));
    }

    auto& children = sections[4];
    children.count = wire_size(unit.child_imports.size());
    for (const auto& child : unit.child_imports) {
        write(children.bytes, child.child_view_id);
        write(children.bytes, child.bmeta_contract_hash);
        write(children.bytes, strings.intern(child.name));
        write(children.bytes, uint32_t{0});
    }

    ProgramEncoder programs(strings, options.include_source_map ? &sections[7] : nullptr);
    sections[5] = programs.encode(unit.templates);
    if (programs.uses_expressions()) features |= FEAT_EXPR_BYTECODE;
    if (options.html) {
        features |= FEAT_SSR_SECTION;
        sections[6] = encode_html(strings, *options.html);
    }
    if (!agents.empty()) sections[8] = encode_agents(strings, agents);
    const bool has_canvas = !options.canvas_tapes.empty();
    bool uses_prose = false;
    if (has_canvas) {
        features |= FEAT_CANVAS_TAPE;
        sections[9] = encode_canvas_tapes(unit, options.canvas_tapes, uses_prose);
    }
    if (uses_prose) features |= FEAT_CANVAS_PROSE;
    else if (features & FEAT_CANVAS_PROSE) throw std::runtime_error("missing KVW1 Canvas prose commands");
    sections[0] = strings.release();

    const auto count = static_cast<uint16_t>(
        kRequiredSectionCount + options.html.has_value() + options.include_source_map +
        !agents.empty() + has_canvas);
    Bytes out;
    write(out, kKviewMagic);
    write(out, kKviewMajor);
    const uint16_t minor = uses_prose ? kKviewCanvasProseMinor : agents.empty() && !has_canvas ? 0 : 1;
    write(out, minor);
    write(out, features);
    write(out, unit.target_abi_id);
    write(out, uint32_t{0}); // Patched total_byte_len.
    write(out, unit.state_layout_fingerprint);
    write(out, count);
    write(out, uint16_t{0});
    out.resize(kKviewHeaderSize + count * kKviewDirectoryEntrySize);
    size_t directory_offset = kKviewHeaderSize;
    for (size_t i = 0; i < sections.size(); ++i) {
        if ((kTags[i] == SectionTag::HTML && !options.html) ||
            (kTags[i] == SectionTag::SMAP && !options.include_source_map) ||
            (kTags[i] == SectionTag::AGNT && agents.empty()) ||
            (kTags[i] == SectionTag::CTAP && !has_canvas)) continue;
        const auto& section = sections[i];
        const auto offset = pad_section(out);
        patch_u32(out, directory_offset, static_cast<uint32_t>(kTags[i]));
        patch_u32(out, directory_offset + 4, offset);
        patch_u32(out, directory_offset + 8, wire_size(section.bytes.size()));
        patch_u32(out, directory_offset + 12, section.count);
        directory_offset += kKviewDirectoryEntrySize;
        out.insert(out.end(), section.bytes.begin(), section.bytes.end());
    }
    patch_u32(out, 16, wire_size(out.size()));
    return out;
}

} // namespace

std::vector<uint8_t> encode_kview_module(const ViewHirUnit& unit, const KviewEncodeOptions& options) {
    const auto agents = options.include_agent_schema ? project_agent_schema(unit) : std::vector<AgentSchemaNode>{};
    return encode_module(unit, options, agents);
}

KviewAgentArtifact encode_kview_agent_artifact(const ViewHirUnit& unit, const KviewEncodeOptions& options) {
    const auto agents = options.include_agent_schema ? project_agent_schema(unit, options.include_source_map)
                                                     : std::vector<AgentSchemaNode>{};
    auto view = encode_module(unit, options, agents);
    auto sidecar = serialize_agent_sidecar(agents, {reinterpret_cast<const char*>(view.data()), view.size()});
    return {std::move(view), std::move(sidecar)};
}

std::span<const uint8_t> KviewCursor::take(size_t length) {
    if (length > remaining_.size()) throw std::runtime_error("truncated KVW1 record");
    const auto result = remaining_.first(length);
    remaining_ = remaining_.subspan(length);
    return result;
}

std::string_view KviewCursor::read_string() {
    const auto bytes = take(read<uint32_t>());
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

KviewModuleView KviewModuleView::read(std::span<const uint8_t> bytes) {
    KviewCursor cursor(bytes);
    KviewModuleView module;
    auto& header = module.header_;
    header = {cursor.read<uint32_t>(), cursor.read<uint16_t>(), cursor.read<uint16_t>(),
              cursor.read<uint32_t>(), cursor.read<uint32_t>(), cursor.read<uint32_t>(),
              cursor.read<uint64_t>(), cursor.read<uint16_t>(), cursor.read<uint16_t>()};
    if (header.magic != kKviewMagic || header.wire_major != kKviewMajor ||
        header.wire_minor > kKviewMinor || header.reserved != 0)
        throw std::runtime_error("invalid KVW1 magic, version or reserved bits");
    if ((header.required_features & ~kSupportedKviewFeatures) != 0)
        throw std::runtime_error("unsupported KVW1 required features");
    if (!valid_target_abi_id(header.target_abi_id))
        throw std::runtime_error("invalid KVW1 target ABI");
    if (header.total_byte_len != bytes.size()) throw std::runtime_error("invalid KVW1 total length");
    if (header.section_count < kRequiredSectionCount || header.section_count > kTags.size())
        throw std::runtime_error("invalid KVW1 section count");
    const auto directory_end = kKviewHeaderSize + header.section_count * kKviewDirectoryEntrySize;
    if (directory_end > bytes.size()) throw std::runtime_error("truncated KVW1 directory");

    for (size_t i = 0; i < header.section_count; ++i) {
        const auto tag = static_cast<SectionTag>(cursor.read<uint32_t>());
        const auto offset = cursor.read<uint32_t>();
        const auto length = cursor.read<uint32_t>();
        const auto count = cursor.read<uint32_t>();
        const auto it = std::ranges::find(kTags, tag);
        if (it == kTags.end()) throw std::runtime_error("unknown KVW1 section tag");
        auto& section = module.sections_[static_cast<size_t>(it - kTags.begin())];
        if (section.offset != 0) throw std::runtime_error("duplicate KVW1 section");
        if (offset % kKviewSectionAlignment != 0 || offset < directory_end ||
            offset > bytes.size() || length > bytes.size() - offset)
            throw std::runtime_error("misaligned or out-of-bounds KVW1 section");
        for (const auto& other : module.sections_) {
            if (length != 0 && other.length != 0 && offset < other.offset + other.length &&
                other.offset < offset + length)
                throw std::runtime_error("overlapping KVW1 sections");
        }
        section = {tag, offset, length, count, bytes.subspan(offset, length)};
    }
    for (size_t i = 0; i < kRequiredSectionCount; ++i) {
        if (module.sections_[i].offset == 0) throw std::runtime_error("missing KVW1 section");
    }
    if (module.section(SectionTag::HTML).has_value() != bool(header.required_features & FEAT_SSR_SECTION))
        throw std::runtime_error("KVW1 HTML feature and section disagree");
    const bool has_agents = module.section(SectionTag::AGNT).has_value();
    if ((has_agents && header.wire_minor == 0) ||
        (!has_agents && (header.required_features & FEAT_AGENT_SCHEMA)))
        throw std::runtime_error("KVW1 AGNT version or feature mismatch");
    const auto canvas = module.section(SectionTag::CTAP);
    if (canvas.has_value() != bool(header.required_features & FEAT_CANVAS_TAPE) ||
        (canvas && header.wire_minor == 0))
        throw std::runtime_error("KVW1 CTAP version or feature mismatch");
    const bool prose_feature = (header.required_features & FEAT_CANVAS_PROSE) != 0;
    if (prose_feature && (!canvas || header.wire_minor < kKviewCanvasProseMinor))
        throw std::runtime_error("KVW1 Canvas prose version or feature mismatch");
    if (canvas) {
        KviewCanvasTapeReader reader(*canvas);
        while (!reader.done()) (void)reader.next();
        if (reader.uses_prose() != prose_feature)
            throw std::runtime_error("KVW1 Canvas prose version or feature mismatch");
    }
    return module;
}

std::optional<KviewSection> KviewModuleView::section(SectionTag tag) const noexcept {
    const auto it = std::ranges::find(kTags, tag);
    if (it == kTags.end()) return std::nullopt;
    const auto& value = sections_[static_cast<size_t>(it - kTags.begin())];
    if (value.offset == 0) return std::nullopt;
    return value;
}

KviewCanvasTapeReader::KviewCanvasTapeReader(const KviewSection& section)
    : cursor_(section.bytes), remaining_(section.count) {
    if (section.tag != SectionTag::CTAP || !remaining_ ||
        remaining_ > cursor_.remaining() / kCanvasRecordHeaderSize)
        throw std::runtime_error("invalid KVW1 CTAP record count");
}

KviewCanvasTape KviewCanvasTapeReader::next() {
    if (done()) throw std::runtime_error("no remaining KVW1 canvas tapes");
    const CanvasSlot slot{cursor_.read<uint32_t>(), cursor_.read<uint32_t>()};
    if (previous_ && slot <= *previous_)
        throw std::runtime_error("duplicate or unordered KVW1 canvas tape slot");
    const ui::CanvasTape tape{std::as_bytes(cursor_.take(cursor_.read<uint32_t>()))};
    uses_prose_ |= validate_canvas_payload(tape);
    if (--remaining_ == 0 && cursor_.remaining() != 0)
        throw std::runtime_error("trailing bytes in KVW1 CTAP section");
    previous_ = slot;
    return {slot.first, slot.second, tape.bytes};
}

KviewProgram read_kview_program(const KviewSection& section, uint32_t index) {
    if (section.tag != SectionTag::PROG || index >= section.count ||
        section.count > section.bytes.size() / kKviewProgramEntrySize)
        throw std::runtime_error("invalid KVW1 program table");
    const auto table_size = section.count * kKviewProgramEntrySize;
    KviewCursor entry(section.bytes.subspan(index * kKviewProgramEntrySize, kKviewProgramEntrySize));
    const auto id = entry.read<uint32_t>();
    const auto offset = entry.read<uint32_t>();
    const auto length = entry.read<uint32_t>();
    if (offset < table_size || offset > section.bytes.size() || length > section.bytes.size() - offset)
        throw std::runtime_error("out-of-bounds KVW1 program");
    return {id, offset, section.bytes.subspan(offset, length)};
}

FieldImport read_kview_field(KviewCursor& cursor) {
    return {cursor.read<uint64_t>(), cursor.read<uint32_t>(),
            static_cast<CodecId>(cursor.read<uint16_t>()), cursor.read<uint16_t>(),
            cursor.read<uint32_t>(), cursor.read<uint32_t>()};
}

KviewCallbackRecord read_kview_callback(KviewCursor& cursor) {
    const auto id = cursor.read<uint64_t>();
    const auto signature = cursor.read<uint64_t>();
    const auto role = static_cast<CallbackRole>(cursor.read<uint8_t>());
    const auto callable = cursor.read<uint8_t>();
    if (callable > 1 || cursor.read<uint16_t>() != 0)
        throw std::runtime_error("invalid KVW1 callback flags or reserved bits");
    return {id, signature, role, callable != 0, cursor.read<uint32_t>()};
}

KviewChildRecord read_kview_child(KviewCursor& cursor) {
    const KviewChildRecord child{cursor.read<uint64_t>(), cursor.read<uint64_t>(), cursor.read<uint32_t>()};
    if (cursor.read<uint32_t>() != 0) throw std::runtime_error("nonzero KVW1 child reserved bits");
    return child;
}

KviewAgentTable read_kview_agents(const KviewSection& section) {
    if (section.tag != SectionTag::AGNT || section.count == 0 ||
        section.count > section.bytes.size() / kKviewAgentRecordSize)
        throw std::runtime_error("invalid KVW1 AGNT record count");
    KviewCursor bytes(section.bytes);
    const auto records = bytes.take(size_t(section.count) * kKviewAgentRecordSize);
    const auto schema = bytes.take(kKviewAgentDigestSize);
    const auto policy = bytes.take(kKviewAgentDigestSize);
    return {records, schema, policy, bytes.take(bytes.remaining())};
}

KviewAgentRecord read_kview_agent(KviewCursor& cursor) {
    return {cursor.read<uint32_t>(), cursor.read<uint32_t>(), cursor.read<uint32_t>(),
            cursor.read<uint32_t>(), cursor.read<uint32_t>(), cursor.read<uint32_t>(),
            cursor.read<uint16_t>(), cursor.read<uint16_t>(), cursor.read<uint32_t>()};
}

KviewAgentActionRecord read_kview_agent_action(KviewCursor& cursor) {
    const auto name = cursor.read<uint32_t>();
    const auto callback = cursor.read<uint32_t>();
    const auto arg_count = cursor.read<uint32_t>();
    if (arg_count > cursor.remaining() / sizeof(uint32_t))
        throw std::runtime_error("KVW1 AGNT argument table out of bounds");
    return {name, callback, arg_count, cursor.take(size_t(arg_count) * sizeof(uint32_t))};
}

KviewSignalDependencyMap inspect_kview_signal_dependencies(const KviewModuleView& module) {
    const auto prog_sec = module.section(SectionTag::PROG);
    if (!prog_sec) throw std::runtime_error("missing KVW1 PROG section");
    KviewSignalDependencyMap result;
    const auto add_unique = [](std::vector<uint32_t>& vec, uint32_t val) {
        if (std::ranges::find(vec, val) == vec.end()) vec.push_back(val);
    };

    for (uint32_t t = 0; t < prog_sec->count; ++t) {
        const auto prog = read_kview_program(*prog_sec, t);
        KviewCursor cur(prog.bytes);
        std::vector<uint32_t> node_slots;
        std::optional<uint32_t> expr_start;
        std::vector<uint32_t> expr_fields;
        while (cur.remaining() > 0) {
            const uint32_t pc = static_cast<uint32_t>(prog.bytes.size() - cur.remaining());
            const auto op = static_cast<Opcode>(cur.read<uint8_t>());
            if (static_cast<uint8_t>(op) >= static_cast<uint8_t>(Opcode::PushLiteral)) {
                if (!expr_start) expr_start = pc;
                if (op == Opcode::PushLiteral) {
                    (void)cur.take(12);
                } else if (op == Opcode::ReadField || op == Opcode::ReadSignal) {
                    const uint32_t fidx = cur.read<uint32_t>();
                    add_unique(expr_fields, fidx);
                    if (t > 0) add_unique(result.structural_field_imports, fidx);
                } else if (op == Opcode::DispatchThunk) {
                    (void)cur.take(4);
                }
                continue;
            }
            switch (op) {
            case Opcode::OpenNode: {
                (void)cur.take(3);
                const uint32_t slot = cur.read<uint32_t>();
                (void)cur.take(4);
                node_slots.push_back(slot);
                break;
            }
            case Opcode::CloseNode:
                if (node_slots.empty()) throw std::runtime_error("unbalanced KVW1 CloseNode");
                node_slots.pop_back();
                break;
            case Opcode::SetLiteralProperty: (void)cur.take(16); break;
            case Opcode::SetPlatformProperty: (void)cur.take(17); break;
            case Opcode::WriteProperty: {
                const uint16_t prop_id = cur.read<uint16_t>();
                const auto tier = static_cast<DirtyTier>(cur.read<uint8_t>());
                (void)cur.take(2);
                const uint32_t end_pc = static_cast<uint32_t>(prog.bytes.size() - cur.remaining());
                if (expr_start && !node_slots.empty()) {
                    result.property_bindings.push_back({
                        prog.template_id, node_slots.back(), prop_id, tier,
                        *expr_start, end_pc, std::move(expr_fields)
                    });
                }
                expr_fields.clear();
                expr_start.reset();
                break;
            }
            case Opcode::BindEvent: (void)cur.take(8); break;
            case Opcode::When:
                (void)cur.take(13);
                for (uint32_t f : expr_fields) add_unique(result.structural_field_imports, f);
                expr_fields.clear();
                expr_start.reset();
                break;
            case Opcode::Each:
                (void)cur.take(9);
                for (uint32_t f : expr_fields) add_unique(result.structural_field_imports, f);
                expr_fields.clear();
                expr_start.reset();
                break;
            case Opcode::InvokeChild:
                (void)cur.take(9);
                result.has_child_invocations = true;
                break;
            default:
                throw std::runtime_error("unknown KVW1 opcode");
            }
        }
    }
    return result;
}

} // namespace kova::view_backend
