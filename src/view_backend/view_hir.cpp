#include "kova/view_backend/view_hir.hpp"

#include "kova/common/sha256.hpp"
#include "kova/sema/json.hpp"
#include "utf8.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <stdexcept>
#include <cmath>
#include <type_traits>

namespace kova::view_backend {
namespace {

using enum PropertyId;
using enum DirtyTier;
using enum CodecId;

void require(bool valid, const char* message) {
    if (!valid) throw std::invalid_argument(message);
}

uint32_t low(const Literal& value) {
    return static_cast<uint32_t>(value.bits);
}

bool numeric(CodecId type) { return type >= I32 && type <= F64; }

template<class T>
T number(const Literal& value) {
    if constexpr (sizeof(T) == 4) return std::bit_cast<T>(low(value));
    else return std::bit_cast<T>(value.bits);
}

template<class T>
Literal encode(CodecId type, T value) {
    if constexpr (sizeof(T) == 4) return {type, std::bit_cast<uint32_t>(value), {}};
    else return {type, std::bit_cast<uint64_t>(value), {}};
}

template<class T>
Literal arithmetic(ExprOp op, const Literal& left, const Literal& right) {
    using enum ExprOp;
    const T a = number<T>(left), b = number<T>(right);
    if (op == Less) return {Bool, a < b, {}};
    if (op == Equal) return {Bool, a == b, {}};
    if (op == Divide) {
        require(b != 0, "division by zero in HIR expression");
        if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
            require(a != std::numeric_limits<T>::min() || b != -1, "HIR integer division overflow");
        }
        return encode(left.codec_id, static_cast<T>(a / b));
    }
    // Integer arithmetic has the width of its codec, including on overflow.
    if constexpr (std::is_integral_v<T>) {
        using U = std::make_unsigned_t<T>;
        const U x = static_cast<U>(a), y = static_cast<U>(b);
        if (op == Add) return encode(left.codec_id, x + y);
        if (op == Subtract) return encode(left.codec_id, x - y);
        return encode(left.codec_id, x * y);
    } else {
        if (op == Add) return encode(left.codec_id, a + b);
        if (op == Subtract) return encode(left.codec_id, a - b);
        return encode(left.codec_id, a * b);
    }
}

Literal arithmetic(ExprOp op, const Literal& a, const Literal& b) {
    require(a.codec_id == b.codec_id && numeric(a.codec_id), "invalid HIR arithmetic operands");
    switch (a.codec_id) {
    case I32: return arithmetic<int32_t>(op, a, b);
    case I64: return arithmetic<int64_t>(op, a, b);
    case U32: return arithmetic<uint32_t>(op, a, b);
    case U64: return arithmetic<uint64_t>(op, a, b);
    case F32: return arithmetic<float>(op, a, b);
    case F64: return arithmetic<double>(op, a, b);
    default: throw std::logic_error("invalid HIR numeric codec");
    }
}

template<class T>
std::string format_number(T value) {
    char buffer[64];
    const auto result = std::to_chars(std::begin(buffer), std::end(buffer), value);
    return {buffer, result.ptr};
}

std::string format(const Literal& value) {
    switch (value.codec_id) {
    case Bool: return value.bits ? "true" : "false";
    case I32: return format_number(number<int32_t>(value));
    case I64: return format_number(number<int64_t>(value));
    case U32: case EnumTag32: return format_number(low(value));
    case U64: return format_number(value.bits);
    case F32: return format_number(number<float>(value));
    case F64: return format_number(number<double>(value));
    case GermanString24: return value.text;
    default: throw std::invalid_argument("unsupported HIR string conversion");
    }
}

constexpr std::array kProperties{
    PropertySchema{Transform, "transform", DIRTY_COMPOSITE, GermanString24},
    PropertySchema{Opacity, "opacity", DIRTY_COMPOSITE, F32},
    PropertySchema{ScrollX, "scroll_x", DIRTY_COMPOSITE, F32},
    PropertySchema{ScrollY, "scroll_y", DIRTY_COMPOSITE, F32},
    PropertySchema{Bg, "bg", DIRTY_PAINT, U32},
    PropertySchema{Color, "color", DIRTY_PAINT, U32},
    PropertySchema{BorderColor, "border_color", DIRTY_PAINT, U32},
    PropertySchema{Shadow, "shadow", DIRTY_PAINT, EnumTag32},
    PropertySchema{Radius, "radius", DIRTY_PAINT, F32},
    PropertySchema{Text, "text", DIRTY_LAYOUT, GermanString24},
    PropertySchema{Width, "width", DIRTY_LAYOUT, F32},
    PropertySchema{Height, "height", DIRTY_LAYOUT, F32},
    PropertySchema{MinWidth, "min_width", DIRTY_LAYOUT, F32},
    PropertySchema{MinHeight, "min_height", DIRTY_LAYOUT, F32},
    PropertySchema{MaxWidth, "max_width", DIRTY_LAYOUT, F32},
    PropertySchema{MaxHeight, "max_height", DIRTY_LAYOUT, F32},
    PropertySchema{Padding, "padding", DIRTY_LAYOUT, F32},
    PropertySchema{Margin, "margin", DIRTY_LAYOUT, F32},
    PropertySchema{Gap, "gap", DIRTY_LAYOUT, F32},
    PropertySchema{Flex, "flex", DIRTY_LAYOUT, F32},
    PropertySchema{Direction, "direction", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{Align, "align", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{Justify, "justify", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{Font, "font", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{FontSize, "font_size", DIRTY_LAYOUT, F32},
    PropertySchema{BorderWidth, "border_width", DIRTY_LAYOUT, F32},
    PropertySchema{WhenBranch, "when_branch", DIRTY_TREE, Bool},
    PropertySchema{Items, "items", DIRTY_TREE, U32},
    PropertySchema{DynamicChildren, "dynamic_children", DIRTY_TREE, U32},
    PropertySchema{WindowDrag, "window_drag", DIRTY_LAYOUT, Bool},
    PropertySchema{Backdrop, "backdrop", DIRTY_PAINT, EnumTag32},
    PropertySchema{Src, "src", DIRTY_PAINT, GermanString24},
    PropertySchema{Placeholder, "placeholder", DIRTY_LAYOUT, GermanString24},
    PropertySchema{Display, "display", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{FlexWrap, "flex_wrap", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{FlexGrow, "flex_grow", DIRTY_LAYOUT, F32},
    PropertySchema{FlexShrink, "flex_shrink", DIRTY_LAYOUT, F32},
    PropertySchema{FlexBasis, "flex_basis", DIRTY_LAYOUT, F32},
    PropertySchema{AlignSelf, "align_self", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{AlignContent, "align_content", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{RowGap, "row_gap", DIRTY_LAYOUT, F32},
    PropertySchema{ColumnGap, "column_gap", DIRTY_LAYOUT, F32},
    PropertySchema{Order, "order", DIRTY_LAYOUT, I32},
    PropertySchema{FontVariantNumeric, "font_variant_numeric", DIRTY_LAYOUT, EnumTag32},
    PropertySchema{GridTemplateColumns, "grid_template_columns", DIRTY_LAYOUT, GermanString24},
    PropertySchema{GridTemplateRows, "grid_template_rows", DIRTY_LAYOUT, GermanString24},
    PropertySchema{GridColumn, "grid_column", DIRTY_LAYOUT, GermanString24},
    PropertySchema{GridRow, "grid_row", DIRTY_LAYOUT, GermanString24},
    PropertySchema{UseSafeArea, "use_safe_area", DIRTY_LAYOUT, Bool},
    PropertySchema{UseKeyboardInset, "use_keyboard_inset", DIRTY_LAYOUT, Bool},
    PropertySchema{ShaderSource, "shader_source", DIRTY_PAINT, GermanString24},
    PropertySchema{ShaderUniforms, "shader_uniforms", DIRTY_PAINT, GermanString24},
    PropertySchema{Cursor, "cursor", DIRTY_COMPOSITE, EnumTag32},
    PropertySchema{AccessibilityRole, "role", DIRTY_TREE, EnumTag32},
    PropertySchema{HeadingLevel, "heading_level", DIRTY_TREE, U32},
    PropertySchema{RoleDescription, "role_description", DIRTY_TREE, GermanString24},
    PropertySchema{VirtualAccessibility, "virtual_accessibility", DIRTY_TREE, Bool},
    PropertySchema{DrawSurfaceCapabilities, "draw_surface_capabilities", DIRTY_PAINT, U32},
    PropertySchema{DrawSubtreeBoundary, "draw_subtree_boundary", DIRTY_TREE, Bool},
};

static_assert([] {
    for (size_t i = 0; i < kProperties.size(); ++i) {
        if (static_cast<size_t>(kProperties[i].property_id) != i) return false;
    }
    return true;
}());

using sema::Json;

// One declaration of each JSON object drives both reading and writing.
#define MEMBER(name) field(#name, value.name)
#define OBJECT(Type, ...) \
    void members(auto& value, auto field, std::type_identity<Type>) { __VA_ARGS__ }

OBJECT(FieldImport,
    MEMBER(owner_type_id); MEMBER(field_id); MEMBER(codec_id);
    MEMBER(align); MEMBER(offset); MEMBER(width);)
OBJECT(CallbackImport,
    MEMBER(callback_id); MEMBER(signature_id); MEMBER(role);
    MEMBER(package_callable); MEMBER(name);)
OBJECT(ChildViewImport,
    MEMBER(child_view_id); MEMBER(bmeta_contract_hash); MEMBER(name);)
OBJECT(Literal, MEMBER(codec_id); MEMBER(bits); MEMBER(text);)
OBJECT(PropertyWrite, MEMBER(property_id); MEMBER(dirty_tier); MEMBER(value);)
OBJECT(StyleConstant, MEMBER(props);)
OBJECT(ExprInstruction, MEMBER(op); MEMBER(value); MEMBER(import_idx);)
OBJECT(ReactiveBinding, MEMBER(property_id); MEMBER(dirty_tier); MEMBER(expression);)
OBJECT(EventBinding, MEMBER(event_id); MEMBER(callback_idx);)
OBJECT(PlatformBag, MEMBER(platform_mask); MEMBER(props);)
OBJECT(ChildBinding,
    MEMBER(kind); MEMBER(index); MEMBER(else_template); MEMBER(structural_slot_id);
    MEMBER(expression);)
OBJECT(SourceSpan,
    MEMBER(file); MEMBER(line); MEMBER(col); MEMBER(end_line); MEMBER(end_col);)
OBJECT(ViewNode,
    MEMBER(structural_slot_id); MEMBER(primitive); MEMBER(dirty_tier);
    MEMBER(boundary_flags); MEMBER(style_idx); MEMBER(props); MEMBER(rx_bindings);
    MEMBER(event_bindings); MEMBER(platform_bags); MEMBER(children); MEMBER(source_span);)
OBJECT(ViewTemplate, MEMBER(template_id); MEMBER(nodes);)
OBJECT(AgentItem, MEMBER(value); MEMBER(label);)
OBJECT(AgentValueDomain, MEMBER(kind); MEMBER(min); MEMBER(max); MEMBER(step); MEMBER(items);)
OBJECT(AgentAction, MEMBER(name); MEMBER(callback_import); MEMBER(args);)
OBJECT(AgentNodeDescriptor,
    MEMBER(template_id); MEMBER(structural_slot_id); MEMBER(component_kind); MEMBER(label);
    MEMBER(section_chain); MEMBER(row_text_slot); MEMBER(value_domain); MEMBER(policy_kind);
    MEMBER(confirmation_prompt); MEMBER(origin); MEMBER(agent_flags); MEMBER(actions);)
OBJECT(ViewHirUnit,
    MEMBER(schema); MEMBER(view_id); MEMBER(module); MEMBER(fn_name);
    MEMBER(target_abi_id); MEMBER(state_layout_fingerprint); MEMBER(field_imports);
    MEMBER(callback_imports); MEMBER(child_imports); MEMBER(style_constants); MEMBER(templates);)

#undef OBJECT
#undef MEMBER

void write_string(std::string& out, std::string_view value) {
    if (!detail::valid_utf8(value)) throw std::runtime_error("invalid ViewHIR UTF-8");
    constexpr char hex[] = "0123456789abcdef";
    out += '"';
    for (const unsigned char ch : value) {
        if (ch < 32) {
            out += "\\u00";
            out += hex[ch >> 4];
            out += hex[ch & 15];
        } else {
            if (ch == '"' || ch == '\\') out += '\\';
            out += static_cast<char>(ch);
        }
    }
    out += '"';
}

template<class T>
void write_json(std::string& out, const T& value) {
    if constexpr (std::is_same_v<T, std::string>) {
        write_string(out, value);
    } else if constexpr (std::is_same_v<T, bool>) {
        out += value ? "true" : "false";
    } else if constexpr (std::is_enum_v<T>) {
        write_json(out, static_cast<std::underlying_type_t<T>>(value));
    } else if constexpr (std::is_integral_v<T>) {
        out += std::to_string(value);
    } else if constexpr (std::is_same_v<T, double>) {
        char buffer[64];
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (!std::isfinite(value) || result.ec != std::errc{})
            throw std::runtime_error("invalid ViewHIR number");
        out.append(buffer, result.ptr);
    } else if constexpr (requires { value.has_value(); }) {
        if (value) write_json(out, *value);
        else out += "null";
    } else if constexpr (std::is_same_v<T, decltype(AgentItem::value)>) {
        std::visit([&](const auto& item) { write_json(out, item); }, value);
    } else if constexpr (requires { value.begin(); value.end(); }) {
        out += '[';
        bool first = true;
        for (const auto& item : value) {
            if (!first) out += ',';
            first = false;
            write_json(out, item);
        }
        out += ']';
    } else {
        out += '{';
        bool first = true;
        members(value, [&](std::string_view name, const auto& field) {
            if (!first) out += ',';
            first = false;
            write_string(out, name);
            out += ':';
            write_json(out, field);
        }, std::type_identity<T>{});
        out += '}';
    }
}

template<class T>
void read_json(const Json& json, T& value, size_t extra_allowed_fields = 0) {
    if constexpr (std::is_same_v<T, std::string>) {
        if (json.is_string()) {
            value = json.text();
            return;
        }
    } else if constexpr (std::is_same_v<T, bool>) {
        if (json.is_bool()) {
            value = json.flag();
            return;
        }
    } else if constexpr (std::is_enum_v<T>) {
        std::underlying_type_t<T> parsed{};
        read_json(json, parsed);
        value = static_cast<T>(parsed);
        return;
    } else if constexpr (std::is_arithmetic_v<T>) {
        if (const auto parsed = json.number<T>()) {
            value = *parsed;
            return;
        }
    } else if constexpr (requires { value.has_value(); }) {
        if (json.is_null()) value.reset();
        else read_json(json, value.emplace());
        return;
    } else if constexpr (std::is_same_v<T, decltype(AgentItem::value)>) {
        if (json.is_string()) value = json.text();
        else if (json.is_bool()) value = json.flag();
        else if (const auto number = json.number<int64_t>()) value = *number;
        else throw std::runtime_error("invalid ViewHIR agent item value");
        return;
    } else if constexpr (requires { value.emplace_back(); }) {
        if (json.is_array()) {
            const auto array = json.items();
            value.reserve(array.size());
            for (const auto item : array) read_json(item, value.emplace_back());
            return;
        }
    } else if (json.is_object()) {
        const auto object = json.fields();
        size_t count = 0;
        members(value, [&](std::string_view name, auto& field) {
            const auto member = object.at(name);
            if (!member.present())
                throw std::runtime_error("missing ViewHIR field: " + std::string(name));
            read_json(member, field);
            ++count;
        }, std::type_identity<T>{});
        if (count + extra_allowed_fields != object.size()) throw std::runtime_error("unknown ViewHIR field");
        return;
    }
    throw std::runtime_error("invalid ViewHIR JSON value");
}

void validate_json_bytes(std::string_view json) {
    if (!detail::valid_utf8(json)) throw std::runtime_error("invalid ViewHIR UTF-8");
    for (const unsigned char ch : json) {
        if (ch < 32 && ch != '\r' && ch != '\n' && ch != '\t')
            throw std::runtime_error("invalid ViewHIR JSON control character");
    }
}

ViewHirUnit read_view_hir(const Json& root) {
    ViewHirUnit unit;
    size_t extra_fields = 0;
    if (root.is_object()) {
        // The compiler includes a state catalog for the migration host.
        // View compilation only needs its state_layout_fingerprint.
        if (const auto catalog = root.at("ui_state_schemas"); catalog.present()) {
            if (!catalog.is_array())
                throw std::runtime_error("invalid ViewHIR state catalog");
            ++extra_fields;
        }
        if (const auto agents = root.at("agent_descriptors"); agents.present()) {
            read_json(agents, unit.agent_descriptors);
            ++extra_fields;
        }
    }
    read_json(root, unit, extra_fields);
    if (unit.schema != kViewHirSchema) throw std::runtime_error("unsupported ViewHIR schema");
    return unit;
}

} // namespace

std::span<const PropertySchema> property_schemas() noexcept { return kProperties; }

const PropertySchema* property_schema(PropertyId id) noexcept {
    const auto index = static_cast<size_t>(id);
    return index < kProperties.size() ? &kProperties[index] : nullptr;
}

uint32_t codec_width(CodecId codec) noexcept {
    switch (codec) {
        case Bool: return 1;
        case I32: case U32: case F32: case EnumTag32: return 4;
        case I64: case U64: case F64: case SignalHandle8: return 8;
        case GermanString24: return 24;
    }
    return 0;
}

void apply_literal_operator(ExprOp op, std::vector<Literal>& stack) {
    using enum ExprOp;
    const auto pop = [&] {
        require(!stack.empty(), "HIR expression stack underflow");
        auto value = std::move(stack.back());
        stack.pop_back();
        return value;
    };
    switch (op) {
    case Not: {
        const auto v = pop();
        require(v.codec_id == Bool, "invalid HIR boolean operand");
        stack.push_back({Bool, !v.bits, {}});
        break;
    }
    case And: case Or: {
        const auto b = pop(), a = pop();
        require(a.codec_id == Bool && b.codec_id == Bool, "invalid HIR boolean operands");
        const bool result = op == And ? a.bits && b.bits : a.bits || b.bits;
        stack.push_back({Bool, result, {}});
        break;
    }
    case ToString: stack.push_back({GermanString24, 0, format(pop())}); break;
    case Concat: {
        auto b = pop(), a = pop();
        require(a.codec_id == GermanString24 && b.codec_id == GermanString24, "invalid HIR concatenation");
        a.text += b.text;
        stack.push_back(std::move(a));
        break;
    }
    case Equal: {
        const auto b = pop(), a = pop();
        require(a.codec_id == b.codec_id, "invalid HIR equality operands");
        stack.push_back(numeric(a.codec_id) ? arithmetic(op, a, b) : kova::view_backend::Literal{Bool, a == b, {}});
        break;
    }
    case Add: case Subtract: case Multiply: case Divide: case Less: {
        const auto b = pop(), a = pop();
        stack.push_back(arithmetic(op, a, b));
        break;
    }
    default: throw std::invalid_argument("unknown HIR expression opcode");
    }
}

std::optional<Literal> fold_literal_expression(std::span<const ExprInstruction> code) {
    for (const auto& instruction : code) {
        if (instruction.op == ExprOp::ReadField || instruction.op == ExprOp::ReadSignal ||
            instruction.op == ExprOp::DispatchThunk) return {};
    }
    std::vector<Literal> stack;
    stack.reserve(code.size());
    try {
        for (const auto& instruction : code) {
            if (instruction.op == ExprOp::Literal) stack.push_back(instruction.value);
            else apply_literal_operator(instruction.op, stack);
        }
    } catch (const std::invalid_argument&) {
        return {};
    }
    if (stack.size() != 1 || stack.back().codec_id == SignalHandle8) return {};
    return std::move(stack.back());
}

ViewHirUnit parse_view_hir_json(std::string_view json) {
    validate_json_bytes(json);
    return read_view_hir(sema::JsonReader(json).read());
}

std::vector<ViewHirUnit> parse_view_hir_records(std::string_view json) {
    validate_json_bytes(json);
    std::vector<ViewHirUnit> units;
    bool first_record = true;
    auto remaining = json;
    while (!remaining.empty()) {
        const auto newline = remaining.find('\n');
        const auto record = remaining.substr(0, newline);
        remaining.remove_prefix(newline == remaining.npos ? remaining.size() : newline + 1);
        if (record.find_first_not_of(" \t\r") == record.npos) continue;
        Json document;
        try {
            document = sema::JsonReader(record).read();
        } catch (const std::runtime_error&) {
            if (!first_record || remaining.empty()) throw;
            // A standalone ViewHIR document can be formatted across lines.
            document = sema::JsonReader(json).read();
            remaining = {};
        }
        if (document.at("schema").text() != "kova.ui_state_schemas.v1")
            units.push_back(read_view_hir(std::move(document)));
        first_record = false;
    }
    return units;
}

std::string serialize_view_hir_json(const ViewHirUnit& unit) {
    if (unit.schema != kViewHirSchema) throw std::runtime_error("unsupported ViewHIR schema");
    std::string json;
    write_json(json, unit);
    if (!unit.agent_descriptors.empty()) {
        json.pop_back();
        json += ",\"agent_descriptors\":";
        write_json(json, unit.agent_descriptors);
        json += '}';
    }
    return json;
}

std::string compute_view_hir_digest(const ViewHirUnit& unit) {
    return common::sha256_hex(serialize_view_hir_json(unit));
}

} // namespace kova::view_backend
