#include "kova/view_backend/agent_schema.hpp"

#include "kova/common/json.hpp"
#include "kova/common/sha256.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <set>

namespace kova::view_backend {
namespace {

using common::Json;
using enum AgentPolicy;
using Slot = std::pair<uint32_t, uint32_t>;

constexpr std::array<std::string_view, 6> kPolicies{
    "Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny",
};
constexpr std::array<std::string_view, 5> kDomains{
    "None", "Bool", "Text", "Number", "ClosedItems",
};
constexpr auto kFlags = FLAG_CLOSED_DOMAIN | FLAG_REVEALS_CHILDREN |
                        FLAG_SHOWN_PREDICATE | FLAG_VIRTUAL_SOURCE;

void require(bool valid, const char* diagnostic) {
    if (!valid) throw std::runtime_error(diagnostic);
}

Slot slot(const AgentNodeDescriptor& node) {
    return {node.template_id, node.structural_slot_id};
}

std::string ref_id(const AgentNodeDescriptor& node) {
    return "d:" + std::to_string(node.template_id) + ":" + std::to_string(node.structural_slot_id);
}

std::string hex_digest(const std::array<uint8_t, 32>& digest) {
    constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(2 * digest.size());
    for (const auto byte : digest) {
        out += hex[byte >> 4];
        out += hex[byte & 15];
    }
    return out;
}

std::array<uint8_t, 32> read_policy_digest(std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::array<uint8_t, 32> out;
    require(text.size() == 2 * out.size(), "invalid agent policy_digest");
    for (size_t i = 0; i < out.size(); ++i) {
        const auto hi = hex.find(text[2 * i]);
        const auto lo = hex.find(text[2 * i + 1]);
        require(hi != hex.npos && lo != hex.npos, "invalid agent policy_digest");
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

std::string quote(std::string_view value) {
    require(detail::valid_utf8(value), "invalid agent schema UTF-8");
    constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\f': out += "\\f"; break;
            case '\r': out += "\\r"; break;
            default:
                if (ch < 32) {
                    out += "\\u00";
                    out += hex[ch >> 4];
                    out += hex[ch & 15];
                } else {
                    out += static_cast<char>(ch);
                }
        }
    }
    out += '"';
    return out;
}

using JsonFields = std::map<std::string_view, std::string>;

std::string object_json(const JsonFields& fields) {
    std::string out = "{";
    for (const auto& [name, value] : fields) {
        if (out.size() != 1) out += ',';
        out += quote(name) + ':' + value;
    }
    out += '}';
    return out;
}

std::string array_json(auto&& values, auto encode) {
    std::string out = "[";
    for (const auto& value : values) {
        if (out.size() != 1) out += ',';
        out += encode(value);
    }
    out += ']';
    return out;
}

std::string number_json(double number) {
    require(std::isfinite(number), "non-finite agent domain number");
    if (number == 0) return "0";
    char buffer[320];
    const auto format = std::trunc(number) == number ? std::chars_format::fixed
                                                    : std::chars_format::general;
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), number, format);
    require(result.ec == std::errc{}, "unrepresentable agent domain number");
    return {buffer, result.ptr};
}

std::string item_json(const AgentItem& item) {
    auto value = std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) return quote(value);
        else if constexpr (std::is_same_v<T, bool>) return value ? "true" : "false";
        else return std::to_string(value);
    }, item.value);
    return object_json({{"label", quote(item.label)}, {"value", std::move(value)}});
}

std::string domain_json(const AgentValueDomain& domain) {
    JsonFields fields{{"kind", quote(kDomains.at(static_cast<size_t>(domain.kind)))}};
    if (domain.kind == AgentDomainKind::Number) {
        fields.emplace("min", number_json(domain.min));
        fields.emplace("max", number_json(domain.max));
        fields.emplace("step", number_json(domain.step));
    } else if (domain.kind == AgentDomainKind::ClosedItems) {
        fields.emplace("items", array_json(domain.items, item_json));
    }
    return object_json(fields);
}

std::string action_json(const AgentAction& action) {
    return object_json({
        {"args", array_json(action.args, [](CodecId codec) {
            return std::to_string(static_cast<uint16_t>(codec));
        })},
        {"callback_import", std::to_string(action.callback_import)},
        {"name", quote(action.name)},
    });
}

std::string span_json(const std::optional<SourceSpan>& span) {
    if (!span) return "null";
    return object_json({
        {"file", quote(span->file)}, {"line", std::to_string(span->line)},
        {"col", std::to_string(span->col)}, {"end_line", std::to_string(span->end_line)},
        {"end_col", std::to_string(span->end_col)},
    });
}

enum class Projection { Full, Schema, Policy };

bool visible(const AgentSchemaNode& node) {
    return node.descriptor.policy_kind != Hidden;
}

std::string nodes_json(std::span<const AgentSchemaNode> nodes, Projection projection) {
    auto projected = nodes | std::views::filter([projection](const AgentSchemaNode& node) {
        return projection == Projection::Policy || visible(node);
    });
    return array_json(projected, [projection](const AgentSchemaNode& node) {
        const auto& d = node.descriptor;
        JsonFields fields{
            {"template_id", std::to_string(d.template_id)},
            {"structural_slot_id", std::to_string(d.structural_slot_id)},
            {"policy_kind", quote(kPolicies.at(static_cast<size_t>(d.policy_kind.value())))},
            {"agent_flags", std::to_string(d.agent_flags)},
            {"actions", array_json(d.actions, action_json)},
        };
        if (!d.confirmation_prompt.empty()) fields.emplace("confirmation_prompt", quote(d.confirmation_prompt));
        if (node.output_mask)
            fields.emplace("output_mask", quote(kPolicies.at(static_cast<size_t>(*node.output_mask))));
        if (projection != Projection::Policy) {
            fields.emplace("ref_id", quote(ref_id(d)));
            fields.emplace("component_kind", quote(d.component_kind));
            fields.emplace("label", quote(d.label));
            fields.emplace("section_chain", array_json(d.section_chain, quote));
            fields.emplace("row_text_slot", d.row_text_slot ? std::to_string(*d.row_text_slot) : "null");
            fields.emplace("value_domain", domain_json(d.value_domain));
        }
        if (projection == Projection::Full) fields.emplace("source_span", span_json(node.source_span));
        return object_json(fields);
    });
}

const Json::Object& object(const Json& json, std::initializer_list<std::string_view> required,
                           std::initializer_list<std::string_view> optional = {}) {
    const auto* fields = std::get_if<Json::Object>(&json.value);
    require(fields != nullptr, "expected agent schema object");
    size_t count = required.size();
    for (const auto field : required)
        require(fields->contains(field), "missing agent schema member");
    for (const auto field : optional) count += fields->contains(field);
    require(count == fields->size(), "unknown agent schema member");
    return *fields;
}

const Json::Array& array(const Json& json) {
    const auto* values = std::get_if<Json::Array>(&json.value);
    require(values != nullptr, "expected agent schema array");
    return *values;
}

template<class T>
T number(const Json& json) {
    const auto value = json.number<T>();
    require(value.has_value(), "invalid agent schema number");
    return *value;
}

// Compare exact decimal values before hashing their binary64 projection. This
// permits alternate spellings such as 1.0 without accepting a rounded edit.
struct Decimal {
    std::string digits;
    int64_t exponent = 0;
    bool negative = false;
    bool operator==(const Decimal&) const = default;
};

Decimal normalized_decimal(std::string_view text) {
    const bool negative = text.starts_with('-');
    if (negative) text.remove_prefix(1);
    const auto exponent_pos = text.find_first_of("eE");
    std::string digits(text.substr(0, exponent_pos));
    const auto point = digits.find('.');
    const auto fraction = point == digits.npos ? 0 : digits.size() - point - 1;
    if (point != digits.npos) digits.erase(point, 1);
    const auto first = digits.find_first_not_of('0');
    if (first == digits.npos) return {};
    const auto last = digits.find_last_not_of('0');
    const auto trailing = digits.size() - last - 1;
    int exponent = 0;
    if (exponent_pos != text.npos) {
        auto power = text.substr(exponent_pos + 1);
        if (power.starts_with('+')) power.remove_prefix(1);
        const auto end = power.data() + power.size();
        const auto result = std::from_chars(power.data(), end, exponent);
        require(result.ec == std::errc{} && result.ptr == end, "invalid agent domain exponent");
    }
    return {digits.substr(first, last - first + 1),
            int64_t{exponent} - static_cast<int64_t>(fraction) + static_cast<int64_t>(trailing),
            negative};
}

double domain_number(const Json& json) {
    const auto value = number<double>(json);
    require(normalized_decimal(std::get<Json::Number>(json.value).text) ==
            normalized_decimal(number_json(value)), "agent domain number loses precision");
    return value;
}

std::string text(const Json& json) {
    auto value = json.text();
    require(!value.empty(), "invalid agent schema text");
    return value;
}

bool is_null(const Json& json) {
    return std::holds_alternative<std::monostate>(json.value);
}

template<class Enum, size_t N>
Enum named_enum(const Json& json, const std::array<std::string_view, N>& names) {
    const auto name = text(json);
    const auto it = std::ranges::find(names, name);
    require(it != names.end(), "invalid agent schema enum");
    return static_cast<Enum>(it - names.begin());
}

AgentValueDomain read_domain(const Json& json) {
    AgentValueDomain domain;
    domain.kind = named_enum<AgentDomainKind>(json.at("kind"), kDomains);
    if (domain.kind == AgentDomainKind::Number) {
        object(json, {"kind", "min", "max", "step"});
        domain.min = domain_number(json.at("min"));
        domain.max = domain_number(json.at("max"));
        domain.step = domain_number(json.at("step"));
    } else if (domain.kind == AgentDomainKind::ClosedItems) {
        object(json, {"kind", "items"});
        for (const auto& item : array(json.at("items"))) {
            object(item, {"value", "label"});
            auto& next = domain.items.emplace_back();
            next.label = text(item.at("label"));
            const auto& value = item.at("value");
            if (const auto* str = std::get_if<std::string>(&value.value)) next.value = *str;
            else if (const auto* flag = std::get_if<bool>(&value.value)) next.value = *flag;
            else next.value = number<int64_t>(value);
        }
    } else {
        object(json, {"kind"});
    }
    return domain;
}

bool valid_source_span(const SourceSpan& span) {
    constexpr std::string_view prefix = "/kova-ws/";
    const std::string_view file = span.file;
    if (!file.starts_with(prefix) || !span.line || !span.col || !span.end_line || !span.end_col)
        return false;
    const auto path = file.substr(prefix.size());
    const auto separator = path.find('/');
    if (separator == 0 || separator == path.npos || separator == path.size() - 1) return false;
    return file.find_first_of("\r\n") == file.npos;
}

AgentSchemaNode read_node(const Json& json) {
    const auto& fields = object(json,
        {"template_id", "structural_slot_id", "ref_id", "component_kind", "label",
         "section_chain", "row_text_slot", "value_domain", "policy_kind", "agent_flags",
         "actions", "source_span"},
        {"confirmation_prompt", "output_mask"});
    AgentSchemaNode node;
    auto& d = node.descriptor;
    d.template_id = number<uint32_t>(json.at("template_id"));
    d.structural_slot_id = number<uint32_t>(json.at("structural_slot_id"));
    require(text(json.at("ref_id")) == ref_id(d), "invalid agent schema ref_id");
    d.component_kind = text(json.at("component_kind"));
    d.label = text(json.at("label"));
    for (const auto& section : array(json.at("section_chain"))) d.section_chain.push_back(text(section));
    if (const auto& row = json.at("row_text_slot"); !is_null(row)) d.row_text_slot = number<uint32_t>(row);
    d.value_domain = read_domain(json.at("value_domain"));
    d.policy_kind = named_enum<AgentPolicy>(json.at("policy_kind"), kPolicies);
    d.agent_flags = number<uint8_t>(json.at("agent_flags"));
    if (fields.contains("confirmation_prompt")) d.confirmation_prompt = text(json.at("confirmation_prompt"));
    if (fields.contains("output_mask")) node.output_mask = named_enum<AgentPolicy>(json.at("output_mask"), kPolicies);
    for (const auto& value : array(json.at("actions"))) {
        object(value, {"name", "args", "callback_import"});
        auto& action = d.actions.emplace_back();
        action.name = text(value.at("name"));
        action.callback_import = number<uint32_t>(value.at("callback_import"));
        for (const auto& codec : array(value.at("args"))) action.args.push_back(static_cast<CodecId>(number<uint16_t>(codec)));
    }
    if (const auto& span = json.at("source_span"); !is_null(span)) {
        object(span, {"file", "line", "col", "end_line", "end_col"});
        node.source_span = SourceSpan{text(span.at("file")), number<uint32_t>(span.at("line")),
            number<uint32_t>(span.at("col")), number<uint32_t>(span.at("end_line")),
            number<uint32_t>(span.at("end_col"))};
        require(valid_source_span(*node.source_span), "invalid agent schema source span");
    }
    return node;
}

bool secret_action(const AgentAction& action) {
    return action.name == "set_value" || action.name == "clear";
}

void validate_node(const AgentSchemaNode& node) {
    const auto& d = node.descriptor;
    const auto policy = d.policy_kind.value();
    require(!d.component_kind.empty() && !d.label.empty() &&
            std::ranges::none_of(d.section_chain, &std::string::empty),
            "empty agent descriptor text");
    require((d.agent_flags & ~kFlags) == 0, "invalid agent descriptor flags");
    require(d.row_text_slot != kNoIndex, "invalid agent row text slot");
    const auto& domain = d.value_domain;
    require(domain.kind <= AgentDomainKind::ClosedItems, "invalid agent value domain");
    const bool closed = domain.kind == AgentDomainKind::ClosedItems;
    require(bool(d.agent_flags & FLAG_CLOSED_DOMAIN) == closed, "agent domain flag mismatch");
    if (closed) {
        require(!domain.items.empty(), "empty agent closed domain");
        std::set<decltype(AgentItem::value)> seen;
        for (const auto& item : domain.items)
            require(!item.label.empty() && seen.insert(item.value).second, "invalid agent closed item");
    } else {
        require(domain.items.empty(), "items on a non-closed agent domain");
    }
    if (domain.kind == AgentDomainKind::Number)
        require(std::isfinite(domain.min) && std::isfinite(domain.max) && std::isfinite(domain.step) &&
                domain.min <= domain.max && domain.step > 0, "invalid agent numeric range");
    if (node.output_mask)
        require(policy == Deny && (*node.output_mask == Redact || *node.output_mask == Secret),
                "invalid agent output mask");
    if (policy == Confirm) require(!d.confirmation_prompt.empty(), "missing agent confirmation prompt");
    if (policy == Allow || policy == Hidden || policy == Deny)
        require(d.confirmation_prompt.empty(), "unexpected agent confirmation prompt");
    if (policy == Hidden || policy == Deny) require(d.actions.empty(), "actions on a blocked agent node");
    std::set<std::string_view> names;
    for (const auto& action : d.actions) {
        require(!action.name.empty() && names.insert(action.name).second, "invalid or duplicate agent action name");
        require(action.callback_import != kNoIndex && action.args.size() <= kMaxViewDepth &&
                std::ranges::all_of(action.args, [](CodecId codec) {
                    return codec != CodecId::SignalHandle8 && codec_width(codec) != 0;
                }), "invalid agent action signature");
        require(policy != Secret || secret_action(action), "invalid Secret agent action");
    }
}

void sort_nodes(std::vector<AgentSchemaNode>& nodes) {
    std::ranges::sort(nodes, {}, [](const AgentSchemaNode& node) { return slot(node.descriptor); });
    const auto duplicate = std::ranges::adjacent_find(nodes, [](const auto& a, const auto& b) {
        return slot(a.descriptor) == slot(b.descriptor);
    });
    require(duplicate == nodes.end(), "duplicate agent descriptor slot");
}

struct Policy {
    bool hidden = false;
    bool denied = false;
    std::optional<AgentPolicy> mask;
    std::string prompt;

    bool operator==(const Policy&) const = default;
};

const Policy kHidden{true, false, std::nullopt, {}};

Policy attenuate(Policy parent, const AgentNodeDescriptor& node) {
    const auto policy = node.policy_kind.value_or(Allow);
    require(policy <= Deny && node.origin <= AgentValueOrigin::ProvenDerived, "invalid ViewHIR agent policy or origin");

    const bool sensitive = node.origin == AgentValueOrigin::Sensitive ||
        node.component_kind == "PasswordInput" || node.component_kind == "OtpInput" ||
        node.component_kind == "password_input" || node.component_kind == "otp_input";
    require(!sensitive || node.policy_kind != Allow, "E_UI_SENSITIVE_EXPOSED");
    require((policy == Confirm) == !node.confirmation_prompt.empty(), "invalid ViewHIR agent confirmation prompt");
    if (parent.hidden || policy == Hidden || node.origin == AgentValueOrigin::Unknown)
        return kHidden;

    parent.denied |= policy == Deny;
    if (sensitive || policy == Secret) parent.mask = Secret;
    else if (policy == Redact && !parent.mask) parent.mask = Redact;
    if (policy == Confirm) {
        if (!parent.prompt.empty()) parent.prompt += "; ";
        parent.prompt += node.confirmation_prompt;
    }
    return parent;
}

AgentSchemaNode resolve_node(const AgentNodeDescriptor& d, const Policy& policy) {
    AgentSchemaNode node{d, std::nullopt, std::nullopt};
    auto& out = node.descriptor;
    if (policy.hidden) {
        out.policy_kind = Hidden;
        out.row_text_slot.reset();
    } else if (policy.denied) {
        out.policy_kind = Deny;
        node.output_mask = policy.mask;
    } else {
        out.policy_kind = policy.mask.value_or(policy.prompt.empty() ? Allow : Confirm);
    }
    out.confirmation_prompt = (policy.hidden || policy.denied) ? "" : policy.prompt;
    if (policy.hidden || policy.denied) out.actions.clear();
    else if (policy.mask == Secret)
        std::erase_if(out.actions, [](const auto& action) { return !secret_action(action); });
    return node;
}

struct TemplateState {
    std::optional<Policy> inherited;
    size_t incoming = 0;
    bool each_target = false;
    bool when_target = false;
};

void merge_template_policy(std::optional<Policy>& inherited, const Policy& caller) {
    // One descriptor identifies a template slot across all instances. A
    // template reached with conflicting policy contexts is hidden everywhere.
    if (!inherited) inherited = caller;
    else if (*inherited != caller) inherited = kHidden;
}

void project_template(const ViewTemplate& view, const Policy& inherited, bool row_template,
                      std::map<Slot, const AgentNodeDescriptor*>& descriptors,
                      bool include_source_spans, auto visit_template,
                      std::vector<AgentSchemaNode>& out) {
    std::vector<bool> has_parent(view.nodes.size());
    std::map<uint32_t, size_t> slots;
    for (size_t i = 0; i < view.nodes.size(); ++i) {
        const auto& node = view.nodes[i];
        require(slots.emplace(node.structural_slot_id, i).second, "duplicate ViewHIR node slot");
        for (const auto& child : node.children) {
            if (child.kind != ChildKind::Node) continue;
            require(child.index < has_parent.size() && !has_parent[child.index], "invalid ViewHIR node reference");
            has_parent[child.index] = true;
        }
    }

    std::vector<size_t> pending;
    std::vector<Policy> policies(view.nodes.size());
    std::vector<bool> public_text(view.nodes.size());
    for (size_t i = 0; i < view.nodes.size(); ++i) {
        if (has_parent[i]) continue;
        policies[i] = inherited;
        pending.push_back(i);
    }
    const auto first = out.size();
    for (size_t cursor = 0; cursor < pending.size(); ++cursor) {
        const auto i = pending[cursor];
        const auto& node = view.nodes[i];
        auto& policy = policies[i];
        if (const auto d = descriptors.find({view.template_id, node.structural_slot_id}); d != descriptors.end()) {
            policy = attenuate(std::move(policy), *d->second);
            auto resolved = resolve_node(*d->second, policy);
            if (include_source_spans && valid_source_span(node.source_span)) resolved.source_span = node.source_span;
            validate_node(resolved);
            const auto origin = resolved.descriptor.origin;
            public_text[i] = node.primitive == PrimitiveKind::Text && agent_value_is_public(resolved) &&
                             (origin == AgentValueOrigin::Public || origin == AgentValueOrigin::ProvenDerived);
            out.push_back(std::move(resolved));
            descriptors.erase(d);
        }
        for (const auto& child : node.children) {
            if (child.kind == ChildKind::Node) {
                policies[child.index] = policy;
                pending.push_back(child.index);
            } else {
                visit_template(child, policy);
            }
        }
    }
    require(pending.size() == view.nodes.size(), "cycle in ViewHIR nodes");
    for (size_t i = first; i < out.size(); ++i) {
        const auto& row = out[i].descriptor.row_text_slot;
        if (!row) continue;
        require(row_template, "agent row text slot outside an Each row template");
        const auto target = slots.find(*row);
        require(target != slots.end() && public_text[target->second],
                "invalid or non-public agent row text slot");
    }
}

void for_each_template_target(const ChildBinding& child, auto visit) {
    if (child.kind == ChildKind::Each) visit(child.index, true);
    if (child.kind == ChildKind::When) {
        visit(child.index, false);
        if (child.else_template != kNoIndex) visit(child.else_template, false);
    }
}

} // namespace

bool agent_value_is_public(const AgentSchemaNode& node) {
    const auto policy = node.descriptor.policy_kind;
    return policy == Allow || policy == Confirm || (policy == Deny && !node.output_mask);
}

std::vector<AgentSchemaNode> project_agent_schema(const ViewHirUnit& unit, bool include_source_spans) {
    if (unit.agent_descriptors.empty()) return {};
    require(!unit.templates.empty(), "missing ViewHIR agent entry template");
    std::map<Slot, const AgentNodeDescriptor*> descriptors;
    for (const auto& d : unit.agent_descriptors)
        require(descriptors.emplace(slot(d), &d).second, "duplicate ViewHIR agent descriptor slot");

    std::map<uint32_t, size_t> template_indices;
    std::vector<TemplateState> templates(unit.templates.size());
    for (size_t i = 0; i < unit.templates.size(); ++i) {
        const auto id = unit.templates[i].template_id;
        require(id != kNoIndex && template_indices.emplace(id, i).second, "invalid or duplicate ViewHIR template");
    }
    auto template_index = [&](uint32_t id) {
        const auto it = template_indices.find(id);
        require(it != template_indices.end(), "unknown ViewHIR child template");
        return it->second;
    };
    for (const auto& view : unit.templates) {
        for (const auto& node : view.nodes) {
            for (const auto& child : node.children) {
                for_each_template_target(child, [&](uint32_t id, bool each) {
                    auto& state = templates[template_index(id)];
                    ++state.incoming;
                    state.each_target |= each;
                    state.when_target |= !each;
                });
            }
        }
    }

    std::vector<size_t> pending;
    templates.front().inherited = Policy{};
    for (size_t i = 0; i < templates.size(); ++i)
        if (templates[i].incoming == 0) pending.push_back(i);
    std::vector<AgentSchemaNode> out;
    for (size_t cursor = 0; cursor < pending.size(); ++cursor) {
        const auto i = pending[cursor];
        const auto& state = templates[i];
        const bool row_template = i != 0 && state.each_target && !state.when_target;
        project_template(unit.templates[i], state.inherited.value_or(kHidden), row_template, descriptors,
                         include_source_spans, [&](const ChildBinding& child, const Policy& policy) {
            for_each_template_target(child, [&](uint32_t target, bool) {
                const auto index = template_index(target);
                auto& callee = templates[index];
                if (state.inherited) merge_template_policy(callee.inherited, policy);
                if (--callee.incoming == 0) pending.push_back(index);
            });
        }, out);
    }
    require(pending.size() == templates.size(), "cycle in ViewHIR child templates");
    require(descriptors.empty(), "unknown ViewHIR agent descriptor slot");
    for (const auto& node : out) {
        for (const auto& action : node.descriptor.actions)
            require(action.callback_import < unit.callback_imports.size() &&
                    unit.callback_imports[action.callback_import].role == CallbackRole::AgentActionEntry,
                    "invalid ViewHIR agent callback import");
    }
    sort_nodes(out);
    return out;
}

AgentSchemaDigests compute_agent_schema_digests(std::span<const AgentSchemaNode> nodes) {
    return {common::sha256_bytes(nodes_json(nodes, Projection::Schema)),
            compute_agent_policy_digest(nodes)};
}

std::array<uint8_t, 32> compute_agent_policy_digest(std::span<const AgentSchemaNode> nodes) {
    return common::sha256_bytes(nodes_json(nodes, Projection::Policy));
}

std::string serialize_agent_sidecar(std::span<const AgentSchemaNode> nodes, std::string_view view_artifact) {
    const auto digests = compute_agent_schema_digests(nodes);
    return object_json({
        {"schema", quote(kAgentSchema)},
        {"view_digest", quote(common::sha256_hex(view_artifact))},
        {"schema_digest", quote(hex_digest(digests.schema))},
        {"policy_digest", quote(hex_digest(digests.policy))},
        {"nodes", nodes_json(nodes, Projection::Full)},
    });
}

std::string generate_view_hir_agent_sidecar(std::string_view view_hir_json, bool include_source_spans) {
    return serialize_agent_sidecar(project_agent_schema(parse_view_hir_json(view_hir_json), include_source_spans),
                                   view_hir_json);
}

AgentSidecar read_agent_sidecar(std::string_view view_artifact, std::string_view sidecar_json) {
    require(detail::valid_utf8(sidecar_json) && std::ranges::none_of(sidecar_json, [](unsigned char ch) {
        return ch < 32 && ch != '\t' && ch != '\n' && ch != '\r';
    }), "invalid agent sidecar JSON bytes");
    const auto json = common::JsonReader(sidecar_json).read();
    object(json, {"schema", "view_digest", "schema_digest", "policy_digest", "nodes"});
    require(json.at("schema").text() == kAgentSchema, "unsupported agent sidecar schema");
    require(json.at("view_digest").text() == common::sha256_hex(view_artifact), "agent view_digest mismatch");
    AgentSidecar sidecar;
    for (const auto& value : array(json.at("nodes"))) {
        auto node = read_node(value);
        require(visible(node), "Hidden agent node in sidecar");
        validate_node(node);
        sidecar.nodes.push_back(std::move(node));
    }
    sort_nodes(sidecar.nodes);
    sidecar.digests.schema = common::sha256_bytes(nodes_json(sidecar.nodes, Projection::Schema));
    require(json.at("schema_digest").text() == hex_digest(sidecar.digests.schema), "agent schema_digest mismatch");
    sidecar.digests.policy = read_policy_digest(json.at("policy_digest").text());
    return sidecar;
}

AgentSidecar verify_view_hir_agent_sidecar(std::string_view trusted_view_hir_json, std::string_view sidecar_json) {
    auto sidecar = read_agent_sidecar(trusted_view_hir_json, sidecar_json);
    const auto trusted = project_agent_schema(parse_view_hir_json(trusted_view_hir_json), true);
    const auto expected = compute_agent_schema_digests(trusted);
    require(sidecar.nodes.size() == static_cast<size_t>(std::ranges::count_if(trusted, visible)) &&
            sidecar.digests.schema == expected.schema,
            "agent schema_digest differs from trusted ViewHIR");
    require(sidecar.digests.policy == expected.policy, "agent policy_digest differs from trusted ViewHIR");
    size_t i = 0;
    for (const auto& node : trusted | std::views::filter(visible)) {
        const auto& span = sidecar.nodes[i++].source_span;
        if (span) require(span == node.source_span, "agent source span differs from trusted ViewHIR");
    }
    return sidecar;
}

} // namespace kova::view_backend
