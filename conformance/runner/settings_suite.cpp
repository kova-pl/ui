#include "settings_suite.hpp"

#include "kova/common/json.hpp"
#include "kova/common/sha256.hpp"
#include "kova/view_backend/agent_schema.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace kova::conformance {
namespace {

namespace fs = std::filesystem;
using common::Json;
using common::JsonReader;
using namespace view_backend;

constexpr std::array<std::string_view, 4> kRequiredHosts{
    "sim", "web", "macos", "windows",
};

[[noreturn]] void fail(std::string message) {
    throw std::runtime_error(std::move(message));
}

void require(bool condition, std::string_view diagnostic) {
    if (!condition) fail(std::string(diagnostic));
}

std::string read_text(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) fail("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

const Json::Object& object(const Json& value, std::string_view context,
                           std::initializer_list<std::string_view> required,
                           std::initializer_list<std::string_view> optional = {}) {
    const auto* fields = std::get_if<Json::Object>(&value.value);
    require(fields != nullptr, std::string(context) + " is not an object");
    size_t expected = required.size();
    for (const auto field : required)
        require(fields->contains(field), std::string(context) + " is missing " + std::string(field));
    for (const auto field : optional) expected += fields->contains(field);
    require(expected == fields->size(), std::string(context) + " has unknown members");
    return *fields;
}

const Json::Array& array(const Json& value, std::string_view context) {
    const auto* values = std::get_if<Json::Array>(&value.value);
    require(values != nullptr, std::string(context) + " is not an array");
    return *values;
}

const Json::Object& dynamic_object(const Json& value, std::string_view context) {
    const auto* fields = std::get_if<Json::Object>(&value.value);
    require(fields != nullptr, std::string(context) + " is not an object");
    return *fields;
}

std::string text(const Json& value, std::string_view context) {
    const auto* result = std::get_if<std::string>(&value.value);
    require(result != nullptr && !result->empty(),
            std::string(context) + " must be a non-empty string");
    return *result;
}

std::string optional_text(const Json& value, std::string_view context) {
    if (std::holds_alternative<std::monostate>(value.value)) return {};
    return text(value, context);
}

template<class T>
T number(const Json& value, std::string_view context) {
    const auto result = value.number<T>();
    require(result.has_value(), std::string(context) + " is not an integer");
    return *result;
}

bool flag(const Json& value, std::string_view context) {
    const auto* result = std::get_if<bool>(&value.value);
    require(result != nullptr, std::string(context) + " is not a boolean");
    return *result;
}

bool contains(const std::string& haystack, std::string_view needle) {
    return haystack.find(needle) != std::string::npos;
}

bool valid_digest(std::string_view value) {
    return value.size() == 64 &&
        std::ranges::all_of(value, [](unsigned char ch) {
            return std::isdigit(ch) || (ch >= 'a' && ch <= 'f');
        });
}

std::string quote(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\t': result += "\\t"; break;
            case '\n': result += "\\n"; break;
            case '\f': result += "\\f"; break;
            case '\r': result += "\\r"; break;
            default:
                if (ch < 32) {
                    result += "\\u00";
                    result += hex[ch >> 4];
                    result += hex[ch & 15];
                } else {
                    result += static_cast<char>(ch);
                }
        }
    }
    result += '"';
    return result;
}

using JsonFields = std::map<std::string_view, std::string>;

std::string object_json(const JsonFields& fields) {
    std::string result = "{";
    for (const auto& [name, value] : fields) {
        if (result.size() != 1) result += ',';
        result += quote(name);
        result += ':';
        result += value;
    }
    result += '}';
    return result;
}

std::string array_json(auto&& values, auto encode) {
    std::string result = "[";
    for (const auto& value : values) {
        if (result.size() != 1) result += ',';
        result += encode(value);
    }
    result += ']';
    return result;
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

std::string domain_json(const AgentValueDomain& domain) {
    static constexpr std::array names{"None", "Bool", "Text", "Number", "ClosedItems"};
    JsonFields fields{{"kind", quote(names.at(static_cast<size_t>(domain.kind)))}};
    if (domain.kind == AgentDomainKind::Number) {
        fields.emplace("min", number_json(domain.min));
        fields.emplace("max", number_json(domain.max));
        fields.emplace("step", number_json(domain.step));
    } else if (domain.kind == AgentDomainKind::ClosedItems) {
        fields.emplace("items", array_json(domain.items, [](const AgentItem& item) {
            const auto value = std::visit([](const auto& value) -> std::string {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::string>) return quote(value);
                else if constexpr (std::is_same_v<T, bool>) return value ? "true" : "false";
                else return std::to_string(value);
            }, item.value);
            return object_json({{"label", quote(item.label)}, {"value", value}});
        }));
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

enum class Projection { Schema, Policy };

std::string nodes_json(std::span<const AgentSchemaNode> nodes, Projection projection) {
    static constexpr std::array policy_names{
        "Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny",
    };
    return array_json(nodes, [&](const AgentSchemaNode& node) {
        const auto& descriptor = node.descriptor;
        JsonFields fields{
            {"actions", array_json(descriptor.actions, action_json)},
            {"agent_flags", std::to_string(descriptor.agent_flags)},
            {"policy_kind", quote(policy_names.at(
                static_cast<size_t>(descriptor.policy_kind.value())))},
            {"structural_slot_id", std::to_string(descriptor.structural_slot_id)},
            {"template_id", std::to_string(descriptor.template_id)},
        };
        if (!descriptor.confirmation_prompt.empty())
            fields.emplace("confirmation_prompt", quote(descriptor.confirmation_prompt));
        if (node.output_mask)
            fields.emplace("output_mask", quote(policy_names.at(
                static_cast<size_t>(*node.output_mask))));
        if (projection == Projection::Schema) {
            fields.emplace("component_kind", quote(descriptor.component_kind));
            fields.emplace("label", quote(descriptor.label));
            fields.emplace("ref_id", quote(
                "d:" + std::to_string(descriptor.template_id) + ":" +
                std::to_string(descriptor.structural_slot_id)));
            fields.emplace("row_text_slot", descriptor.row_text_slot
                ? std::to_string(*descriptor.row_text_slot) : "null");
            fields.emplace("section_chain", array_json(
                descriptor.section_chain, [](const std::string& section) {
                    return quote(section);
                }));
            fields.emplace("value_domain", domain_json(descriptor.value_domain));
        }
        return object_json(fields);
    });
}

bool valid_codec(CodecId codec) {
    switch (codec) {
        case CodecId::Bool: case CodecId::I32: case CodecId::I64:
        case CodecId::U32: case CodecId::U64: case CodecId::F32:
        case CodecId::F64: case CodecId::GermanString24: case CodecId::EnumTag32:
            return true;
        default:
            return false;
    }
}

AgentValueDomain read_domain(const Json& value) {
    static constexpr std::array names{"None", "Bool", "Text", "Number", "ClosedItems"};
    object(value, "agent value domain", {"kind"},
           {"min", "max", "step", "items"});
    const auto kind = text(value.at("kind"), "agent domain kind");
    const auto found = std::ranges::find(names, kind);
    require(found != names.end(), "invalid agent domain kind");
    AgentValueDomain domain;
    domain.kind = static_cast<AgentDomainKind>(found - names.begin());
    if (domain.kind == AgentDomainKind::Number) {
        object(value, "agent Number domain", {"kind", "min", "max", "step"});
        const auto read_number = [&](std::string_view member) {
            const auto result = value.at(member).number<double>();
            require(result.has_value(), "invalid agent numeric domain");
            return *result;
        };
        domain.min = read_number("min");
        domain.max = read_number("max");
        domain.step = read_number("step");
        require(std::isfinite(domain.min) && std::isfinite(domain.max) &&
                std::isfinite(domain.step) && domain.min <= domain.max && domain.step > 0,
                "invalid agent numeric range");
    } else if (domain.kind == AgentDomainKind::ClosedItems) {
        object(value, "agent ClosedItems domain", {"kind", "items"});
        std::set<decltype(AgentItem::value)> seen;
        for (const auto& item : array(value.at("items"), "agent closed items")) {
            object(item, "agent closed item", {"value", "label"});
            AgentItem read;
            read.label = text(item.at("label"), "agent item label");
            const auto& source = item.at("value");
            if (const auto* string = std::get_if<std::string>(&source.value)) read.value = *string;
            else if (const auto* boolean = std::get_if<bool>(&source.value)) read.value = *boolean;
            else read.value = number<int64_t>(source, "agent item value");
            require(seen.insert(read.value).second, "duplicate agent closed item");
            domain.items.push_back(std::move(read));
        }
        require(!domain.items.empty(), "empty agent closed domain");
    } else {
        object(value, "agent scalar domain", {"kind"});
    }
    return domain;
}

std::optional<SourceSpan> read_span(const Json& value) {
    if (std::holds_alternative<std::monostate>(value.value)) return std::nullopt;
    object(value, "agent source span", {"file", "line", "col", "end_line", "end_col"});
    SourceSpan span;
    span.file = text(value.at("file"), "agent source file");
    span.line = number<uint32_t>(value.at("line"), "agent source line");
    span.col = number<uint32_t>(value.at("col"), "agent source column");
    span.end_line = number<uint32_t>(value.at("end_line"), "agent source end line");
    span.end_col = number<uint32_t>(value.at("end_col"), "agent source end column");
    require(span.file.starts_with("/kova-ws/") && span.line && span.col &&
            span.end_line && span.end_col,
            "invalid agent source span");
    return span;
}

std::vector<AgentSchemaNode> read_sidecar_nodes(std::string_view view_artifact,
                                                std::string_view sidecar_json,
                                                std::string* policy_digest) {
    require(!sidecar_json.empty(), "agent sidecar is empty");
    const auto json = JsonReader(sidecar_json).read();
    object(json, "agent sidecar",
           {"schema", "view_digest", "schema_digest", "policy_digest", "nodes"});
    require(text(json.at("schema"), "agent sidecar schema") == kAgentSchema,
            "unsupported agent sidecar schema");
    require(text(json.at("view_digest"), "agent view_digest") ==
                common::sha256_hex(view_artifact), "agent view_digest mismatch");
    const auto declared_schema = text(json.at("schema_digest"), "agent schema_digest");
    const auto declared_policy = text(json.at("policy_digest"), "agent policy_digest");
    require(valid_digest(declared_schema) && valid_digest(declared_policy),
            "agent sidecar digest is not lowercase SHA-256");

    static constexpr std::array policy_names{
        "Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny",
    };
    std::vector<AgentSchemaNode> nodes;
    std::set<std::pair<uint32_t, uint32_t>> pairs;
    for (const auto& source : array(json.at("nodes"), "agent sidecar nodes")) {
        object(source, "agent descriptor",
               {"template_id", "structural_slot_id", "ref_id", "component_kind", "label",
                "section_chain", "row_text_slot", "value_domain", "policy_kind",
                "agent_flags", "actions", "source_span"},
               {"confirmation_prompt", "output_mask"});
        AgentSchemaNode node;
        auto& descriptor = node.descriptor;
        descriptor.template_id = number<uint32_t>(source.at("template_id"), "agent template_id");
        descriptor.structural_slot_id = number<uint32_t>(
            source.at("structural_slot_id"), "agent structural_slot_id");
        require(pairs.emplace(descriptor.template_id, descriptor.structural_slot_id).second,
                "duplicate agent descriptor");
        require(text(source.at("ref_id"), "agent ref_id") ==
                    "d:" + std::to_string(descriptor.template_id) + ":" +
                    std::to_string(descriptor.structural_slot_id),
                "invalid agent ref_id");
        descriptor.component_kind = text(source.at("component_kind"), "agent component_kind");
        descriptor.label = text(source.at("label"), "agent label");
        for (const auto& section : array(source.at("section_chain"), "agent section_chain"))
            descriptor.section_chain.push_back(text(section, "agent section"));
        if (!std::holds_alternative<std::monostate>(source.at("row_text_slot").value))
            descriptor.row_text_slot = number<uint32_t>(
                source.at("row_text_slot"), "agent row_text_slot");
        descriptor.value_domain = read_domain(source.at("value_domain"));
        const auto policy = text(source.at("policy_kind"), "agent policy_kind");
        const auto policy_index = std::ranges::find(policy_names, policy);
        require(policy_index != policy_names.end(), "invalid agent policy_kind");
        descriptor.policy_kind = static_cast<AgentPolicy>(
            policy_index - policy_names.begin());
        descriptor.agent_flags = number<uint8_t>(source.at("agent_flags"), "agent_flags");
        require((descriptor.agent_flags & ~(FLAG_CLOSED_DOMAIN | FLAG_REVEALS_CHILDREN |
                                            FLAG_SHOWN_PREDICATE | FLAG_VIRTUAL_SOURCE)) == 0,
                "invalid agent_flags");
        require(bool(descriptor.agent_flags & FLAG_CLOSED_DOMAIN) ==
                    (descriptor.value_domain.kind == AgentDomainKind::ClosedItems),
                "agent closed-domain flag mismatch");
        if (source.at("confirmation_prompt").source.size())
            descriptor.confirmation_prompt = text(
                source.at("confirmation_prompt"), "agent confirmation_prompt");
        if (source.at("output_mask").source.size()) {
            const auto mask = text(source.at("output_mask"), "agent output_mask");
            const auto mask_index = std::ranges::find(policy_names, mask);
            require(mask_index != policy_names.end(), "invalid agent output_mask");
            node.output_mask = static_cast<AgentPolicy>(mask_index - policy_names.begin());
        }
        std::set<std::string> action_names;
        for (const auto& value : array(source.at("actions"), "agent actions")) {
            object(value, "agent action", {"name", "callback_import", "args"});
            AgentAction action;
            action.name = text(value.at("name"), "agent action name");
            require(action_names.insert(action.name).second, "duplicate agent action");
            action.callback_import = number<uint32_t>(
                value.at("callback_import"), "agent callback_import");
            for (const auto& arg : array(value.at("args"), "agent action args")) {
                const auto codec = number<uint16_t>(arg, "agent action codec");
                const auto id = static_cast<CodecId>(codec);
                require(valid_codec(id), "invalid agent action codec");
                action.args.push_back(id);
            }
            descriptor.actions.push_back(std::move(action));
        }
        node.source_span = read_span(source.at("source_span"));
        if (descriptor.policy_kind == AgentPolicy::Confirm)
            require(!descriptor.confirmation_prompt.empty(),
                    "Confirm descriptor has no prompt");
        if (descriptor.policy_kind == AgentPolicy::Allow ||
            descriptor.policy_kind == AgentPolicy::Hidden ||
            descriptor.policy_kind == AgentPolicy::Deny)
            require(descriptor.confirmation_prompt.empty(),
                    "unexpected confirmation prompt");
        if (descriptor.policy_kind == AgentPolicy::Hidden ||
            descriptor.policy_kind == AgentPolicy::Deny)
            require(descriptor.actions.empty(), "blocked node has actions");
        if (node.output_mask)
            require(descriptor.policy_kind == AgentPolicy::Deny &&
                    (*node.output_mask == AgentPolicy::Redact ||
                     *node.output_mask == AgentPolicy::Secret),
                    "invalid output mask");
        if (descriptor.policy_kind == AgentPolicy::Secret)
            for (const auto& action : descriptor.actions)
                require(action.name == "set_value" || action.name == "clear",
                        "Secret node has a non-blind action");
        nodes.push_back(std::move(node));
    }
    std::ranges::sort(nodes, {}, [](const AgentSchemaNode& node) {
        return std::pair{node.descriptor.template_id,
                         node.descriptor.structural_slot_id};
    });
    const auto schema = nodes_json(nodes, Projection::Schema);
    const auto policy = nodes_json(nodes, Projection::Policy);
    require(declared_schema == common::sha256_hex(schema), "agent schema_digest mismatch");
    *policy_digest = common::sha256_hex(policy);
    require(declared_policy == *policy_digest, "agent policy_digest mismatch");
    return nodes;
}

struct ActionBinding {
    std::string name;
    uint32_t import = 0;
};

struct ViewNode {
    uint32_t template_id = 0;
    uint32_t slot = 0;
    std::string kind;
    std::string label;
    std::string policy;
    std::string confirmation_prompt;
    std::string active_key;
    std::optional<std::string> value_text;
    std::optional<bool> value_flag;
    std::optional<bool> open;
    std::vector<std::string> open_keys;
    bool sensitive = false;
    bool virtual_source = false;
    std::optional<uint32_t> parent_slot;
    std::optional<uint32_t> content_template_id;
    std::optional<uint32_t> row_template_id;
    std::vector<ActionBinding> bindings;
    std::vector<AgentItem> items;
    std::vector<std::map<std::string, std::string>> rows;
    struct ChildTemplate {
        std::string key;
        std::string label;
        uint32_t template_id = 0;
    };
    std::vector<ChildTemplate> panels;
    std::vector<ChildTemplate> groups;
};

struct ViewTemplate {
    uint32_t id = 0;
    std::vector<ViewNode> nodes;
};

struct Policy {
    bool hidden = false;
    bool denied = false;
    std::optional<AgentPolicy> mask;
    std::vector<std::string> prompts;
};

struct Context {
    std::vector<std::string> sections;
    std::optional<uint32_t> row_text_slot;
    Policy policy;
};

struct SuiteModel {
    std::vector<ViewTemplate> templates;
    uint32_t root_template_id = 0;
    std::map<uint32_t, std::string> active_tabs;
    std::vector<AgentSchemaNode> expected;
    std::set<uint32_t> visited_templates;
};

std::optional<AgentPolicy> parse_policy(std::string_view name) {
    static constexpr std::array names{
        "Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny",
    };
    const auto found = std::ranges::find(names, name);
    if (found == names.end()) return std::nullopt;
    return static_cast<AgentPolicy>(found - names.begin());
}

AgentValueDomain domain_for(const ViewNode& node) {
    AgentValueDomain domain;
    if (node.kind == "tabs") {
        domain.kind = AgentDomainKind::ClosedItems;
        for (const auto& panel : node.panels) domain.items.push_back({panel.key, panel.label});
    } else if (node.kind == "select") {
        domain.kind = AgentDomainKind::ClosedItems;
        domain.items = node.items;
    } else if (node.kind == "switch") {
        domain.kind = AgentDomainKind::Bool;
    } else if (node.kind == "input") {
        domain.kind = AgentDomainKind::Text;
    }
    return domain;
}

uint8_t flags_for(const ViewNode& node, const AgentValueDomain& domain) {
    uint8_t flags = 0;
    if (domain.kind == AgentDomainKind::ClosedItems) flags |= FLAG_CLOSED_DOMAIN;
    if (node.kind == "tabs" || node.kind == "accordion" || node.kind == "collapsible" ||
        node.kind == "menu") flags |= FLAG_REVEALS_CHILDREN;
    if (node.virtual_source) flags |= FLAG_VIRTUAL_SOURCE;
    return flags;
}

std::vector<ActionBinding> ordered_actions(const ViewNode& node) {
    static constexpr std::array<std::string_view, 5> order{
        "set_value", "clear", "open", "restore", "press",
    };
    std::vector<ActionBinding> result;
    for (const auto name : order) {
        const auto found = std::ranges::find(node.bindings, name, &ActionBinding::name);
        if (found != node.bindings.end()) result.push_back(*found);
    }
    require(result.size() == node.bindings.size(),
            "view node has an unmodeled action binding");
    return result;
}

std::vector<CodecId> action_args(const ViewNode& node, std::string_view action,
                                 AgentDomainKind domain) {
    if (action == "set_value")
        return {domain == AgentDomainKind::Bool ? CodecId::Bool
                                                : CodecId::GermanString24};
    if (action == "restore")
        return {CodecId::GermanString24};
    if (action == "open" && node.kind == "accordion")
        return {CodecId::GermanString24};
    return {};
}

void attenuate(Policy& policy, const ViewNode& node) {
    const auto local = node.policy.empty() ? std::optional<AgentPolicy>{}
                                           : parse_policy(node.policy);
    if (!node.policy.empty())
        require(local.has_value(), "unknown policy on view node " +
                std::to_string(node.template_id) + ":" + std::to_string(node.slot));
    if (local == AgentPolicy::Hidden) policy.hidden = true;
    if (local == AgentPolicy::Deny) policy.denied = true;
    if (local == AgentPolicy::Secret) policy.mask = AgentPolicy::Secret;
    else if (local == AgentPolicy::Redact && !policy.mask) policy.mask = AgentPolicy::Redact;
    if (local == AgentPolicy::Confirm) {
        require(!node.confirmation_prompt.empty(),
                "Confirm policy has no prompt on view node " +
                std::to_string(node.template_id) + ":" + std::to_string(node.slot));
        policy.prompts.push_back(node.confirmation_prompt);
    }
    if (node.sensitive) {
        require(local != AgentPolicy::Allow,
                "E_UI_SENSITIVE_EXPOSED on view node " +
                std::to_string(node.template_id) + ":" + std::to_string(node.slot));
        policy.mask = AgentPolicy::Secret;
    }
}

AgentPolicy effective_policy(const Policy& policy) {
    if (policy.hidden) return AgentPolicy::Hidden;
    if (policy.denied) return AgentPolicy::Deny;
    if (policy.mask) return *policy.mask;
    if (!policy.prompts.empty()) return AgentPolicy::Confirm;
    return AgentPolicy::Allow;
}

std::string joined_prompt(const Policy& policy) {
    std::string result;
    for (const auto& prompt : policy.prompts) {
        if (!result.empty()) result += "; ";
        result += prompt;
    }
    return result;
}

class ModelBuilder {
public:
    explicit ModelBuilder(SuiteModel& model) : model_(model) {}

    void build(const Json& view) {
        object(view, "view fixture", {"fixture", "root_template_id", "templates"});
        require(text(view.at("fixture"), "view.fixture") == "settings_page",
                "view fixture is not settings_page");
        for (const auto& entry : array(view.at("templates"), "view.templates")) {
            object(entry, "view template", {"template_id", "nodes"});
            ViewTemplate view_template;
            view_template.id = number<uint32_t>(entry.at("template_id"), "view.template_id");
            require(view_template.id != kNoIndex, "invalid view template id");
            for (const auto& source : array(entry.at("nodes"), "view template nodes")) {
                auto node = read_node(view_template.id, source);
                require(std::ranges::none_of(view_template.nodes, [&](const auto& existing) {
                            return existing.slot == node.slot;
                        }), "duplicate view node slot");
                view_template.nodes.push_back(std::move(node));
            }
            std::ranges::sort(view_template.nodes, {}, &ViewNode::slot);
            model_.templates.push_back(std::move(view_template));
        }
        require(!model_.templates.empty(), "view fixture has no templates");
        std::set<uint32_t> template_ids;
        for (const auto& view_template : model_.templates)
            require(template_ids.insert(view_template.id).second, "duplicate view template id");
        validate_links();

        const auto root = number<uint32_t>(view.at("root_template_id"), "view.root_template_id");
        require(template_ids.contains(root), "view root template is missing");
        model_.root_template_id = root;
        visit_template(root, Context{});
        require(model_.visited_templates.size() == model_.templates.size(),
                "view fixture contains an unreachable or multiply-linked template");
    }

private:
    ViewNode read_node(uint32_t template_id, const Json& source) {
        object(source, "view node", {"slot", "kind"},
            {"label", "value", "default", "bindings", "sensitive", "policy",
             "confirmation_prompt", "active_key", "keep_mounted", "panels", "items",
             "open", "open_keys", "multiple", "groups", "content_template_id",
             "row_template_id", "virtual", "viewport_rows", "rows", "parent_slot",
             "key_field", "bind"});
        ViewNode node;
        node.template_id = template_id;
        node.slot = number<uint32_t>(source.at("slot"), "view node slot");
        require(node.slot != kNoIndex, "invalid view node slot");
        node.kind = text(source.at("kind"), "view node kind");
        node.label = optional_text(source.at("label"), "view node label");
        node.policy = optional_text(source.at("policy"), "view node policy");
        node.confirmation_prompt = optional_text(
            source.at("confirmation_prompt"), "view node confirmation prompt");
        if (source.at("sensitive").source.size())
            node.sensitive = flag(source.at("sensitive"), "view node sensitive");
        if (source.at("active_key").source.size())
            node.active_key = text(source.at("active_key"), "view node active_key");
        if (source.at("value").source.size()) {
            if (const auto* value = std::get_if<std::string>(&source.at("value").value))
                node.value_text = *value;
            else if (std::holds_alternative<bool>(source.at("value").value))
                node.value_flag = flag(source.at("value"), "view node value");
        }
        if (source.at("open").source.size())
            node.open = flag(source.at("open"), "view node open");
        if (source.at("open_keys").source.size())
            for (const auto& key : array(source.at("open_keys"), "view node open_keys"))
                node.open_keys.push_back(text(key, "view node open key"));
        if (source.at("virtual").source.size())
            node.virtual_source = flag(source.at("virtual"), "view node virtual");
        if (source.at("parent_slot").source.size())
            node.parent_slot = number<uint32_t>(source.at("parent_slot"), "view node parent_slot");
        if (source.at("content_template_id").source.size())
            node.content_template_id = number<uint32_t>(
                source.at("content_template_id"), "view node content_template_id");
        if (source.at("row_template_id").source.size())
            node.row_template_id = number<uint32_t>(
                source.at("row_template_id"), "view node row_template_id");
        if (source.at("bindings").source.size()) {
            for (const auto& [name, import] :
                 dynamic_object(source.at("bindings"), "view node bindings"))
                node.bindings.push_back({
                    name, number<uint32_t>(import, "view node binding import"),
                });
            std::ranges::sort(node.bindings, {}, &ActionBinding::name);
        }
        if (source.at("active_key").source.size())
            model_.active_tabs.emplace(template_id, source.at("active_key").text());
        if (source.at("panels").source.size()) {
            for (const auto& panel : array(source.at("panels"), "view tabs panels")) {
                object(panel, "view tab panel", {"key", "label", "template_id"});
                node.panels.push_back({
                    text(panel.at("key"), "view tab key"),
                    text(panel.at("label"), "view tab label"),
                    number<uint32_t>(panel.at("template_id"), "view tab template"),
                });
            }
        }
        if (source.at("groups").source.size()) {
            for (const auto& group : array(source.at("groups"), "view accordion groups")) {
                object(group, "view accordion group", {"key", "label", "template_id"});
                node.groups.push_back({
                    text(group.at("key"), "view group key"),
                    text(group.at("label"), "view group label"),
                    number<uint32_t>(group.at("template_id"), "view group template"),
                });
            }
        }
        if (source.at("items").source.size()) {
            for (const auto& item : array(source.at("items"), "view closed items")) {
                object(item, "view closed item", {"value", "label"});
                AgentItem read;
                read.label = text(item.at("label"), "view item label");
                const auto& value = item.at("value");
                if (const auto* string = std::get_if<std::string>(&value.value)) read.value = *string;
                else if (const auto* boolean = std::get_if<bool>(&value.value)) read.value = *boolean;
                else read.value = number<int64_t>(value, "view item value");
                node.items.push_back(std::move(read));
            }
        }
        if (source.at("rows").source.size()) {
            for (const auto& row : array(source.at("rows"), "view list rows")) {
                std::map<std::string, std::string> values;
                for (const auto& [key, value] :
                     dynamic_object(row, "view list row"))
                    values.emplace(key, value.text());
                node.rows.push_back(std::move(values));
            }
        }
        return node;
    }

    const ViewTemplate& template_for(uint32_t id) const {
        const auto found = std::ranges::find(model_.templates, id, &ViewTemplate::id);
        require(found != model_.templates.end(), "unknown child template " +
                std::to_string(id));
        return *found;
    }

    const ViewNode& node_for(uint32_t template_id, uint32_t slot) const {
        const auto& view_template = template_for(template_id);
        const auto found = std::ranges::find(view_template.nodes, slot, &ViewNode::slot);
        require(found != view_template.nodes.end(), "missing linked view node");
        return *found;
    }

    void validate_links() const {
        for (const auto& view_template : model_.templates) {
            for (const auto& node : view_template.nodes) {
                uint32_t slot = node.slot;
                std::set<uint32_t> path;
                while (true) {
                    const auto& current = node_for(view_template.id, slot);
                    require(path.insert(current.slot).second,
                            "parent_slot cycle in view template");
                    if (!current.parent_slot) break;
                    slot = *current.parent_slot;
                }
                if (node.content_template_id) (void)template_for(*node.content_template_id);
                if (node.row_template_id) (void)template_for(*node.row_template_id);
                for (const auto& panel : node.panels) (void)template_for(panel.template_id);
                for (const auto& group : node.groups) (void)template_for(group.template_id);
            }
        }
    }

    void visit_template(uint32_t template_id, Context context) {
        require(model_.visited_templates.insert(template_id).second,
                "template reached from more than one parent: " + std::to_string(template_id));
        const auto& view_template = template_for(template_id);
        for (const auto& node : view_template.nodes)
            if (!node.parent_slot) visit_node(template_id, node, context);
    }

    void visit_node(uint32_t template_id, const ViewNode& node, Context context) {
        attenuate(context.policy, node);
        const auto domain = domain_for(node);
        const auto policy = effective_policy(context.policy);
        if (node.kind != "text") {
            AgentSchemaNode schema;
            auto& descriptor = schema.descriptor;
            descriptor.template_id = template_id;
            descriptor.structural_slot_id = node.slot;
            descriptor.component_kind = node.kind;
            descriptor.label = node.label;
            descriptor.section_chain = context.sections;
            descriptor.row_text_slot = context.row_text_slot;
            descriptor.value_domain = domain;
            descriptor.policy_kind = policy;
            descriptor.agent_flags = flags_for(node, domain);
            if (policy == AgentPolicy::Confirm || policy == AgentPolicy::Secret ||
                policy == AgentPolicy::Redact) {
                descriptor.confirmation_prompt = joined_prompt(context.policy);
            }
            if (policy == AgentPolicy::Deny && context.policy.mask)
                schema.output_mask = context.policy.mask;
            if (policy != AgentPolicy::Hidden && policy != AgentPolicy::Deny) {
                for (const auto& binding : ordered_actions(node)) {
                    AgentAction action;
                    action.name = binding.name;
                    action.callback_import = binding.import;
                    action.args = action_args(node, binding.name, domain.kind);
                    descriptor.actions.push_back(std::move(action));
                }
            }
            model_.expected.push_back(std::move(schema));
        }

        Context child_context = context;
        if (node.kind == "menu" || node.kind == "section")
            child_context.sections.push_back(node.label);
        for (const auto& child : template_for(template_id).nodes)
            if (child.parent_slot && *child.parent_slot == node.slot)
                visit_node(template_id, child, child_context);

        if (node.kind == "tabs") {
            for (const auto& panel : node.panels) {
                Context panel_context = context;
                panel_context.sections.push_back(panel.label);
                visit_template(panel.template_id, panel_context);
            }
        } else if (node.kind == "accordion") {
            for (const auto& group : node.groups) {
                Context group_context = context;
                group_context.sections.push_back(node.label);
                group_context.sections.push_back(group.label);
                visit_template(group.template_id, group_context);
            }
        } else if (node.kind == "collapsible") {
            require(node.content_template_id.has_value(),
                    "collapsible has no content template");
            Context content_context = context;
            content_context.sections.push_back(node.label);
            visit_template(*node.content_template_id, content_context);
        } else if (node.kind == "list") {
            require(node.row_template_id.has_value(), "list has no row template");
            Context row_context = context;
            for (const auto& row_node : template_for(*node.row_template_id).nodes) {
                if (row_node.kind == "text") {
                    row_context.row_text_slot = row_node.slot;
                    break;
                }
            }
            require(row_context.row_text_slot.has_value(),
                    "list row template has no public text slot");
            visit_template(*node.row_template_id, row_context);
        }
    }

    SuiteModel& model_;
};

void compare_domain(const AgentValueDomain& expected, const AgentValueDomain& actual,
                    std::string_view ref) {
    require(expected.kind == actual.kind,
            "agent value domain kind differs for " + std::string(ref));
    require(expected.items.size() == actual.items.size(),
            "agent closed-domain item count differs for " + std::string(ref));
    for (size_t i = 0; i < expected.items.size(); ++i) {
        require(expected.items[i].label == actual.items[i].label &&
                expected.items[i].value == actual.items[i].value,
                "agent closed-domain item differs for " + std::string(ref));
    }
}

std::string ref_id(const AgentNodeDescriptor& descriptor) {
    return "d:" + std::to_string(descriptor.template_id) + ":" +
           std::to_string(descriptor.structural_slot_id);
}

void verify_manifest_against_view(const SuiteModel& model,
                                  const std::vector<AgentSchemaNode>& manifest_nodes) {
    std::map<std::pair<uint32_t, uint32_t>, const AgentSchemaNode*> actual;
    for (const auto& node : manifest_nodes) {
        const auto key = std::pair{node.descriptor.template_id,
                                   node.descriptor.structural_slot_id};
        require(actual.emplace(key, &node).second, "duplicate manifest descriptor");
    }
    std::set<std::pair<uint32_t, uint32_t>> matched_keys;
    for (const auto& expected : model.expected) {
        const auto& descriptor = expected.descriptor;
        const auto key = std::pair{descriptor.template_id, descriptor.structural_slot_id};
        if (descriptor.policy_kind == AgentPolicy::Hidden) {
            if (!actual.contains(key)) continue;
            require(actual.at(key)->descriptor.policy_kind == AgentPolicy::Hidden,
                    "Hidden view node changed policy in the manifest");
            matched_keys.insert(key);
            continue;
        }
        const auto found = actual.find(key);
        require(found != actual.end(), "manifest is missing " + ref_id(descriptor));
        matched_keys.insert(key);
        const auto& node = *found->second;
        const auto& got = node.descriptor;
        require(descriptor.component_kind == got.component_kind,
                "component_kind differs for " + ref_id(descriptor));
        require(descriptor.label == got.label, "label differs for " + ref_id(descriptor));
        require(descriptor.section_chain == got.section_chain,
                "section_chain differs for " + ref_id(descriptor));
        require(descriptor.row_text_slot == got.row_text_slot,
                "row_text_slot differs for " + ref_id(descriptor));
        require(descriptor.policy_kind == got.policy_kind,
                "policy differs for " + ref_id(descriptor));
        require(descriptor.confirmation_prompt == got.confirmation_prompt,
                "confirmation_prompt differs for " + ref_id(descriptor));
        require(node.output_mask == expected.output_mask,
                "output_mask differs for " + ref_id(descriptor));
        require(descriptor.agent_flags == got.agent_flags,
                "agent_flags differ for " + ref_id(descriptor));
        compare_domain(descriptor.value_domain, got.value_domain, ref_id(descriptor));
        require(got.actions.size() == descriptor.actions.size(),
                "action count differs for " + ref_id(descriptor));
        for (size_t i = 0; i < got.actions.size(); ++i) {
            require(got.actions[i].name == descriptor.actions[i].name,
                    "action order differs for " + ref_id(descriptor));
            require(got.actions[i].callback_import == descriptor.actions[i].callback_import,
                    "action callback import differs for " + ref_id(descriptor));
            require(got.actions[i].args == descriptor.actions[i].args,
                    "action codec differs for " + ref_id(descriptor) + " " +
                        descriptor.actions[i].name);
        }
    }
    require(actual.size() == matched_keys.size(),
            "manifest contains a descriptor not projected by the view");
}

std::string policy_name(AgentPolicy policy) {
    static constexpr std::array names{
        "Allow", "Confirm", "Secret", "Hidden", "Redact", "Deny",
    };
    return names.at(static_cast<size_t>(policy));
}

struct SnapshotProjection {
    const ViewNode* node = nullptr;
    const AgentSchemaNode* schema = nullptr;
    std::vector<std::string> sections;
};

struct SnapshotModel {
    std::vector<SnapshotProjection> entries;
    std::vector<std::vector<std::string>> closed;
};

class SnapshotBuilder {
public:
    SnapshotBuilder(const SuiteModel& model,
                    const std::map<std::pair<uint32_t, uint32_t>,
                                   const AgentSchemaNode*>& schemas)
        : model_(model), schemas_(schemas) {}

    SnapshotModel build() {
        visit_template(model_.root_template_id, Context{});
        return std::move(result_);
    }

private:
    const ViewTemplate& template_for(uint32_t template_id) const {
        const auto found = std::ranges::find(model_.templates, template_id,
                                             &ViewTemplate::id);
        require(found != model_.templates.end(),
                "snapshot view has an unknown template");
        return *found;
    }

    const ViewNode& child_for(uint32_t template_id, uint32_t slot) const {
        const auto& view_template = template_for(template_id);
        const auto found = std::ranges::find(view_template.nodes, slot, &ViewNode::slot);
        require(found != view_template.nodes.end(),
                "snapshot view has a missing child node");
        return *found;
    }

    void add_entry(uint32_t template_id, const ViewNode& node, Context context) {
        const auto schema = schemas_.find({template_id, node.slot});
        require(schema != schemas_.end(),
                "snapshot view node has no manifest descriptor");
        result_.entries.push_back({&node, schema->second, std::move(context.sections)});
    }

    void visit_template(uint32_t template_id, Context context) {
        const auto& view_template = template_for(template_id);
        for (const auto& node : view_template.nodes)
            if (!node.parent_slot) visit_node(template_id, node, context);
    }

    void visit_node(uint32_t template_id, const ViewNode& node, Context context) {
        attenuate(context.policy, node);
        if (effective_policy(context.policy) == AgentPolicy::Hidden) return;
        if (node.kind != "text") add_entry(template_id, node, context);

        Context child_context = context;
        if (node.kind == "menu" || node.kind == "section")
            child_context.sections.push_back(node.label);
        for (const auto& child : template_for(template_id).nodes)
            if (child.parent_slot && *child.parent_slot == node.slot)
                visit_node(template_id, child, child_context);

        if (node.kind == "tabs") {
            require(!node.active_key.empty(), "snapshot tabs have no active key");
            bool found_active = false;
            for (const auto& panel : node.panels) {
                Context panel_context = context;
                panel_context.sections.push_back(panel.label);
                if (panel.key == node.active_key) {
                    require(!found_active, "snapshot tabs have duplicate active panels");
                    found_active = true;
                    visit_template(panel.template_id, panel_context);
                } else {
                    result_.closed.push_back({panel.label});
                }
            }
            require(found_active, "snapshot tabs active key has no panel");
        } else if (node.kind == "accordion") {
            for (const auto& group : node.groups) {
                Context group_context = context;
                group_context.sections.push_back(node.label);
                group_context.sections.push_back(group.label);
                if (std::ranges::find(node.open_keys, group.key) != node.open_keys.end())
                    visit_template(group.template_id, group_context);
                else
                    result_.closed.push_back({group.label});
            }
        } else if (node.kind == "collapsible") {
            require(node.content_template_id.has_value(),
                    "snapshot collapsible has no content template");
            Context content_context = context;
            content_context.sections.push_back(node.label);
            if (node.open.value_or(false))
                visit_template(*node.content_template_id, content_context);
            else
                result_.closed.push_back({node.label});
        }
    }

    const SuiteModel& model_;
    const std::map<std::pair<uint32_t, uint32_t>, const AgentSchemaNode*>& schemas_;
    SnapshotModel result_;
};

bool same_json(const Json& left, const Json& right) {
    if (left.value.index() != right.value.index()) return false;
    if (const auto* value = std::get_if<std::string>(&left.value))
        return *value == std::get<std::string>(right.value);
    if (const auto* value = std::get_if<bool>(&left.value))
        return *value == std::get<bool>(right.value);
    if (const auto* value = std::get_if<Json::Number>(&left.value))
        return value->text == std::get<Json::Number>(right.value).text;
    if (std::holds_alternative<std::monostate>(left.value)) return true;
    if (const auto* values = std::get_if<Json::Array>(&left.value)) {
        const auto& other = std::get<Json::Array>(right.value);
        return values->size() == other.size() &&
            std::ranges::equal(*values, other, same_json);
    }
    const auto& values = std::get<Json::Object>(left.value);
    const auto& other = std::get<Json::Object>(right.value);
    if (values.size() != other.size()) return false;
    for (const auto& [key, value] : values) {
        const auto found = other.find(key);
        if (found == other.end() || !same_json(value, found->second)) return false;
    }
    return true;
}

void require_field(const Json& entry, std::string_view field, const Json& expected,
                   std::string_view context) {
    require(entry.at(field).source.size(), std::string(context) + " is missing " +
            std::string(field));
    require(same_json(entry.at(field), expected),
            std::string(context) + " differs at " + std::string(field));
}

bool item_value_matches(const Json& value, const AgentItem& item) {
    return std::visit([&](const auto& expected) {
        using T = std::decay_t<decltype(expected)>;
        if constexpr (std::is_same_v<T, std::string>) {
            return value.text() == expected;
        } else if constexpr (std::is_same_v<T, bool>) {
            return std::holds_alternative<bool>(value.value) &&
                value.flag() == expected;
        } else {
            return value.number<int64_t>().value_or(0) == expected;
        }
    }, item.value);
}

void verify_snapshot(const Json& snapshot, const std::vector<AgentSchemaNode>& manifest_nodes,
                     const SuiteModel& model, std::string* case_id) {
    object(snapshot, "snapshot fixture", {"case_id", "view", "manifest", "entries"});
    *case_id = text(snapshot.at("case_id"), "snapshot.case_id");
    require(text(snapshot.at("view"), "snapshot.view") == "settings_page.view.json",
            "snapshot view reference differs");
    require(text(snapshot.at("manifest"), "snapshot.manifest") ==
                "settings_page.agent.v1.json", "snapshot manifest reference differs");
    std::map<std::pair<uint32_t, uint32_t>, const AgentSchemaNode*> schemas;
    for (const auto& node : manifest_nodes)
        schemas.emplace(std::pair{node.descriptor.template_id,
                                  node.descriptor.structural_slot_id}, &node);
    const auto expected = SnapshotBuilder(model, schemas).build();
    require(!expected.entries.empty(), "view has no active snapshot entries");
    require(!expected.closed.empty(), "view has no closed snapshot frontiers");

    std::set<std::string> refs;
    const auto& entries = array(snapshot.at("entries"), "snapshot.entries");
    require(entries.size() == expected.entries.size() + 1,
            "snapshot entry inventory differs from the active view");
    for (size_t index = 0; index < expected.entries.size(); ++index) {
        const auto& entry = entries[index];
        object(entry, "snapshot entry", {"ref", "component"}, {"label", "policy_kind",
            "value", "items", "actions", "closed", "filled", "is_set", "section_chain",
            "confirmation_prompt", "more"});
        const auto component = text(entry.at("component"), "snapshot component");
        const auto ref = text(entry.at("ref"), "snapshot ref");
        require(refs.insert(ref).second, "duplicate snapshot ref");
        require(index < 100, "snapshot exceeds 100 active entries");
        require(component != "closed" && component != "more",
                "snapshot omits an active control or reports an incomplete page");
        const auto& projection = expected.entries[index];
        const auto& schema = projection.schema->descriptor;
        const auto label = text(entry.at("label"), "snapshot label");
        require(label == projection.node->label,
                "snapshot active control inventory differs from the view");
        require(component == schema.component_kind,
                "snapshot component differs from manifest");
        require(text(entry.at("policy_kind"), "snapshot policy") ==
                    policy_name(schema.policy_kind.value()),
                "snapshot policy differs from manifest");
        auto actions = Json{.value = Json::Array{}};
        auto& action_names = std::get<Json::Array>(actions.value);
        for (const auto& action : schema.actions)
            action_names.push_back(Json{.value = action.name});
        require_field(entry, "actions", actions, "snapshot entry");

        if (!projection.sections.empty()) {
            Json sections{.value = Json::Array{}};
            auto& values = std::get<Json::Array>(sections.value);
            for (const auto& section : projection.sections)
                values.push_back(Json{.value = section});
            require_field(entry, "section_chain", sections, "snapshot entry");
        }

        if (schema.policy_kind == AgentPolicy::Secret ||
            schema.policy_kind == AgentPolicy::Redact) {
            require(text(entry.at("value"), "snapshot redacted value") == "[redacted]",
                    "snapshot exposed a masked value");
            const auto populated = projection.node->value_text.has_value() &&
                !projection.node->value_text->empty();
            if (schema.policy_kind == AgentPolicy::Secret)
                require(entry.at("filled").flag() == populated,
                        "snapshot Secret filled projection differs");
            else
                require(entry.at("is_set").flag() == populated,
                        "snapshot Redact is_set projection differs");
        } else if (projection.node->kind == "tabs") {
            require_field(entry, "value", Json{.value = projection.node->active_key},
                          "snapshot entry");
        } else if (projection.node->value_text) {
            require_field(entry, "value", Json{.value = *projection.node->value_text},
                          "snapshot entry");
        } else if (projection.node->value_flag) {
            require_field(entry, "value", Json{.value = *projection.node->value_flag},
                          "snapshot entry");
        }

        if (!schema.value_domain.items.empty()) {
            const auto& items = array(entry.at("items"), "snapshot items");
            require(items.size() == schema.value_domain.items.size(),
                    "snapshot item inventory differs from the manifest");
            for (size_t i = 0; i < items.size(); ++i) {
                object(items[i], "snapshot item", {"value", "label"});
                require(items[i].at("label").text() ==
                            schema.value_domain.items[i].label &&
                        item_value_matches(items[i].at("value"),
                                           schema.value_domain.items[i]),
                        "snapshot closed-domain item differs from the manifest");
            }
        }
        if (schema.policy_kind == AgentPolicy::Confirm)
            require(text(entry.at("confirmation_prompt"), "snapshot confirmation") ==
                        schema.confirmation_prompt,
                    "snapshot confirmation prompt differs");
    }

    const auto& sentinel = entries.back();
    object(sentinel, "snapshot closed sentinel", {"ref", "component", "closed"});
    require(text(sentinel.at("component"), "snapshot component") == "closed",
            "snapshot is missing the terminal closed sentinel");
    require(refs.insert(text(sentinel.at("ref"), "snapshot ref")).second,
            "duplicate snapshot ref");
    const auto& frontiers = array(sentinel.at("closed"), "snapshot closed frontiers");
    require(frontiers.size() == expected.closed.size(),
            "snapshot closed frontier count differs from the view");
    for (size_t i = 0; i < frontiers.size(); ++i) {
        const auto& frontier = frontiers[i].items();
        const auto& labels = expected.closed[i];
        require(frontier.size() == labels.size(),
                "snapshot closed frontier depth differs from the view");
        for (size_t j = 0; j < labels.size(); ++j)
            require(frontier[j].text() == labels[j],
                    "snapshot closed frontier differs from the view");
    }
}

void verify_secret_projection(const Json& value, std::string_view context,
                              const std::vector<std::string>& raw_secrets) {
    if (const auto* text_value = std::get_if<std::string>(&value.value)) {
        for (const auto& secret : raw_secrets)
            require(!contains(*text_value, secret),
                    std::string(context) + " contains a raw secret");
        return;
    }
    if (const auto* object_value = std::get_if<Json::Object>(&value.value)) {
        for (const auto& [key, member] : *object_value) {
            if (key == "args") continue;
            verify_secret_projection(member, context, raw_secrets);
        }
        return;
    }
    if (const auto* array_value = std::get_if<Json::Array>(&value.value))
        for (const auto& item : *array_value)
            verify_secret_projection(item, context, raw_secrets);
}

using HistoryValue = std::variant<std::string, bool>;

struct ReplayFocus {
    std::string ref;
    std::vector<size_t> selection;
    std::optional<std::pair<std::string, std::vector<size_t>>> composition;
};

struct ReplayState {
    std::string active_tab;
    std::string project_name;
    std::string priya_role;
    bool mateo_present = true;
    size_t member_count = 0;
    bool weekly_digest = false;
    std::vector<std::string> open_row_menus;
    std::optional<ReplayFocus> human_focus;
};

struct ReplayHistory {
    size_t id = 0;
    std::string ref_id;
    std::string label;
    std::string key;
    HistoryValue previous;
    HistoryValue value;
    std::string source;
    uint64_t turn_id = 0;
    std::string reason;
    bool reverted = false;
    bool redacted = false;
};

bool same_history_value(const Json& expected, const HistoryValue& actual) {
    if (const auto* string = std::get_if<std::string>(&expected.value)) {
        const auto* value = std::get_if<std::string>(&actual);
        return value && *value == *string;
    }
    if (std::holds_alternative<bool>(expected.value)) {
        const auto* value = std::get_if<bool>(&actual);
        return value && *value == expected.flag();
    }
    return false;
}

std::string history_text(const HistoryValue& value) {
    const auto* text = std::get_if<std::string>(&value);
    return text ? *text : std::string{};
}

void require_history_field(const Json& expected, std::string_view field,
                           const HistoryValue& actual, std::string_view context) {
    require(same_history_value(expected.at(field), actual),
            std::string(context) + " differs at " + std::string(field));
}

template<class T>
std::vector<T> vector_of(const Json& value, std::string_view context) {
    std::vector<T> result;
    for (const auto& item : array(value, context))
        result.push_back(number<T>(item, context));
    return result;
}

class TrajectoryReplay {
public:
    TrajectoryReplay(const Json& scenario, const SuiteModel& model,
                     const std::set<std::string>& prompts,
                     const std::vector<std::string>& raw_secrets,
                     const std::vector<AgentSchemaNode>& manifest_nodes)
        : scenario_(scenario), initial_(initial_state(model)), state_(initial_),
          prompts_(prompts), raw_secrets_(raw_secrets),
          manifest_nodes_(manifest_nodes) {
        if (scenario_.at("reveal_decision").source.size()) {
            reveal_decision_ = text(scenario_.at("reveal_decision"),
                                    "trajectory reveal_decision");
            require(reveal_decision_ == "allow" || reveal_decision_ == "deny" ||
                        reveal_decision_ == "cancel",
                    "invalid trajectory reveal_decision");
        }
        if (scenario_.at("initial_human_focus").source.size())
            state_.human_focus = read_focus(scenario_.at("initial_human_focus"));
    }

    void run() {
        const auto& events = array(scenario_.at("events"), "trajectory events");
        for (const auto& event : events) {
            const auto op = event.at("op").text();
            if (op.empty()) {
                expectation(event);
            } else if (op == "act") {
                begin_act(event);
            } else if (op == "advance") {
                advance(event);
            } else if (op == "approve" || op == "reject") {
                decide(event, op == "approve");
            } else if (op == "undo_source") {
                undo(event);
            } else if (op == "query" || op == "human_edit" || op == "human_ime_start") {
                human_or_query(event, op);
            } else {
                fail("unknown trajectory operation " + op);
            }
        }
        require(!pending_, "trajectory case ended during an Agent turn");
        for (const auto key : {"history_after_undo", "expected_history_entries"}) {
            if (!scenario_.at(key).source.size()) continue;
            verify_history(array(scenario_.at(key), "trajectory history"));
        }
        const auto& expected_state = scenario_.at("state");
        if (expected_state.source.size()) compare_state(expected_state);
    }

private:
    using SectionPath = std::vector<std::string>;

    struct PendingAct {
        uint64_t turn_id = 0;
        std::vector<const Json*> steps;
        ReplayState start_state;
        std::set<std::string> start_disclosures;
        std::set<std::string> start_stale_refs;
    };

    struct Approval {
        uint64_t turn_id = 0;
        size_t index = 0;
        bool decided = false;
        bool approved = false;
    };

    struct ReplayFailure {
        size_t index = 0;
        std::string code;
    };

    struct ReplayReveal {
        size_t index = 0;
        SectionPath sections;
    };

    struct ReplayOutcome {
        std::optional<ReplayFailure> failure;
        std::vector<ReplayReveal> reveals;
    };

    struct TargetBinding {
        std::string label;
        SectionPath descriptor_chain;
        SectionPath reveal_chain;
    };

    static ReplayState initial_state(const SuiteModel& model) {
        ReplayState state;
        for (const auto& view_template : model.templates) {
            for (const auto& node : view_template.nodes) {
                if (!node.active_key.empty()) state.active_tab = node.active_key;
                if (node.label == "Project name" && node.value_text)
                    state.project_name = *node.value_text;
                if (node.label == "Weekly digest" && node.value_flag)
                    state.weekly_digest = *node.value_flag;
                if (!node.rows.empty()) {
                    state.member_count = node.rows.size();
                    for (const auto& row : node.rows) {
                        if (row.contains("name") && row.at("name") == "Priya Shah" &&
                            row.contains("role"))
                            state.priya_role = row.at("role");
                    }
                }
            }
        }
        require(!state.active_tab.empty() && !state.project_name.empty() &&
                !state.priya_role.empty() && state.member_count != 0,
                "view does not define the initial trajectory state");
        return state;
    }

    static std::string lower_tab(std::string_view value) {
        std::string result(value);
        std::ranges::transform(result, result.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        return result;
    }

    static std::string path_key(const SectionPath& path) {
        std::string result;
        for (const auto& section : path) {
            if (!result.empty()) result.push_back('\n');
            result += section;
        }
        return result;
    }

    static bool item_matches(const Json& value, const AgentItem& item) {
        return std::visit([&](const auto& expected) {
            using T = std::decay_t<decltype(expected)>;
            if constexpr (std::is_same_v<T, std::string>) {
                const auto* actual = std::get_if<std::string>(&value.value);
                return actual && *actual == expected;
            } else if constexpr (std::is_same_v<T, bool>) {
                const auto* actual = std::get_if<bool>(&value.value);
                return actual && *actual == expected;
            } else {
                const auto actual = value.number<int64_t>();
                return actual && *actual == expected;
            }
        }, item.value);
    }

    static bool domain_accepts(const AgentValueDomain& domain, const Json& value) {
        switch (domain.kind) {
            case AgentDomainKind::Bool:
                return std::holds_alternative<bool>(value.value);
            case AgentDomainKind::Text:
                return std::holds_alternative<std::string>(value.value);
            case AgentDomainKind::Number: {
                const auto number = value.number<double>();
                return number && std::isfinite(*number) && *number >= domain.min &&
                    *number <= domain.max;
            }
            case AgentDomainKind::ClosedItems:
                return std::ranges::any_of(domain.items, [&](const auto& item) {
                    return item_matches(value, item);
                });
            case AgentDomainKind::None:
                return false;
        }
        return false;
    }

    const AgentSchemaNode* descriptor_for(std::string_view target) const {
        const auto binding = target_binding(target);
        if (!binding) return nullptr;
        const auto found = std::ranges::find_if(
            manifest_nodes_, [&](const AgentSchemaNode& node) {
                return node.descriptor.label == binding->label &&
                    node.descriptor.section_chain == binding->descriptor_chain;
            });
        return found == manifest_nodes_.end() ? nullptr : &*found;
    }

    static std::optional<TargetBinding> target_binding(std::string_view target) {
        if (target == "c2") return TargetBinding{"Project name", {"General"}, {"General"}};
        if (target == "c3") return TargetBinding{"API token", {"General"}, {"General"}};
        if (target == "c4") return TargetBinding{"Billing email", {"General"}, {"General"}};
        if (target == "c5") return TargetBinding{"Reset project", {"General"}, {"General"}};
        if (target == "c7" || target == "Priya Shah")
            return TargetBinding{"Member role", {"Members"}, {"Members"}};
        if (target == "c8" || target == "Mateo Cruz")
            return TargetBinding{"Delete member", {"Members", "Member actions"}, {"Members"}};
        if (target == "c9")
            return TargetBinding{"Weekly digest",
                                 {"Notifications", "Delivery", "Email", "Digest"},
                                 {"Notifications", "Delivery", "Email", "Digest"}};
        if (target == "c10")
            return TargetBinding{"Save settings", {"Notifications"}, {"Notifications"}};

        const auto separator = target.rfind(" > ");
        if (separator == std::string_view::npos) return std::nullopt;
        SectionPath chain;
        size_t start = 0;
        while (true) {
            const auto next = target.find(" > ", start);
            if (next == std::string_view::npos) break;
            chain.emplace_back(target.substr(start, next - start));
            if (next == separator) break;
            start = next + 3;
        }
        return TargetBinding{std::string(target.substr(separator + 3)), chain, chain};
    }

    static std::vector<SectionPath> closed_disclosures(
        const SectionPath& chain, const ReplayState& state,
        const std::set<std::string>& opened) {
        std::vector<SectionPath> result;
        if (chain.empty()) return result;
        if (lower_tab(chain.front()) != state.active_tab)
            result.push_back({chain.front()});
        const bool skips_accordion = chain.size() > 2 && chain[1] == "Delivery";
        for (size_t length = 2; length <= chain.size(); ++length) {
            if (skips_accordion && length == 2) continue;
            SectionPath prefix(chain.begin(), chain.begin() + length);
            if (!opened.contains(path_key(prefix))) result.push_back(std::move(prefix));
        }
        return result;
    }

    std::optional<ReplayFailure> preflight_failure() const {
        for (size_t index = 0; index < pending_->steps.size(); ++index) {
            const auto& step = *pending_->steps[index];
            const auto target = text(step.at("ref"), "trajectory step ref");
            const auto action = text(step.at("action"), "trajectory step action");
            const auto& args = array(step.at("args"), "trajectory step args");
            if (action == "set_value") {
                if (args.size() != 1) return ReplayFailure{index, "invalid_structure"};
                const auto* descriptor = descriptor_for(target);
                if (descriptor &&
                    !domain_accepts(descriptor->descriptor.value_domain, args.front()))
                    return ReplayFailure{index, "invalid_structure"};
            } else if (action == "expect") {
                if (args.size() != 1) return ReplayFailure{index, "invalid_structure"};
            } else if (action == "open" || action == "restore") {
                if (args.size() != 1) return ReplayFailure{index, "invalid_structure"};
            } else if (action == "clear" || action == "press") {
                if (!args.empty()) return ReplayFailure{index, "invalid_structure"};
            } else {
                return ReplayFailure{index, "invalid_structure"};
            }
        }
        return std::nullopt;
    }

    std::optional<ReplayFailure> apply_trial_step(
        size_t index, const Json& step, ReplayState& state,
        std::set<std::string>& stale_refs) const {
        const auto target = text(step.at("ref"), "trajectory step ref");
        const auto action = text(step.at("action"), "trajectory step action");
        const auto& args = array(step.at("args"), "trajectory step args");
        if (action == "expect") return std::nullopt;
        if (action == "set_value") {
            if (target.ends_with("Project name") || target == "c2") {
                state.project_name = text(args.front(), "project value");
                state.active_tab = "general";
            } else if (target == "Priya Shah" || target == "c7") {
                state.priya_role = text(args.front(), "role value");
                state.active_tab = "members";
            } else if (target.ends_with("Weekly digest") || target == "c9") {
                state.weekly_digest = flag(args.front(), "weekly digest value");
                state.active_tab = "notifications";
            } else if (target == "c3" || target == "c4") {
                state.active_tab = "general";
            } else {
                fail("trajectory set_value targets an unknown control: " + target);
            }
        } else if (action == "clear") {
            require(target == "c3", "trajectory clear targets an unknown control");
            state.active_tab = "general";
        } else if (action == "press") {
            if (target == "Mateo Cruz" || target == "c8") {
                if (!state.mateo_present) return ReplayFailure{index, "target_not_found"};
                state.mateo_present = false;
                --state.member_count;
                stale_refs.insert("c8");
            } else if (!target.ends_with("Save settings") && target != "c10") {
                fail("trajectory press targets an unknown control: " + target);
            }
        } else {
            fail("trajectory uses an unreplayed action: " + action);
        }
        return std::nullopt;
    }

    ReplayOutcome replay_receipt_outcome() const {
        if (const auto failure = preflight_failure())
            return {.failure = failure, .reveals = {}};

        ReplayState state = pending_->start_state;
        auto disclosures = pending_->start_disclosures;
        auto stale_refs = pending_->start_stale_refs;
        std::vector<ReplayReveal> reveals;
        for (size_t index = 0; index < pending_->steps.size(); ++index) {
            const auto& step = *pending_->steps[index];
            const auto target = text(step.at("ref"), "trajectory step ref");
            const auto action = text(step.at("action"), "trajectory step action");
            if (approval_ && index == approval_->index && !approval_->approved)
                return {.failure = ReplayFailure{index, "approval_denied"},
                        .reveals = std::move(reveals)};
            if (stale_refs.contains(target))
                return {.failure = ReplayFailure{index, "stale_ref"},
                        .reveals = std::move(reveals)};
            if (const auto* descriptor = descriptor_for(target)) {
                if (descriptor->descriptor.policy_kind == AgentPolicy::Hidden)
                    return {.failure = ReplayFailure{index, "target_not_found"},
                            .reveals = std::move(reveals)};
                if (descriptor->descriptor.policy_kind == AgentPolicy::Deny ||
                    (descriptor->descriptor.policy_kind == AgentPolicy::Secret &&
                     action == "expect"))
                    return {.failure = ReplayFailure{index, "policy_denied"},
                            .reveals = std::move(reveals)};
            }

            const auto binding = target_binding(target);
            const auto closed = binding
                ? closed_disclosures(binding->reveal_chain, state, disclosures)
                : std::vector<SectionPath>{};
            if (!closed.empty() && reveal_decision_ != "allow") {
                const auto code = reveal_decision_ == "cancel"
                    ? "cancelled" : "approval_denied";
                return {.failure = ReplayFailure{index, code},
                        .reveals = std::move(reveals)};
            }
            if (const auto failure = apply_trial_step(index, step, state, stale_refs))
                return {.failure = failure, .reveals = std::move(reveals)};
            for (const auto& path : closed) {
                if (path.size() == 1) state.active_tab = lower_tab(path.front());
                else disclosures.insert(path_key(path));
                reveals.push_back({.index = index, .sections = path});
            }
        }
        return {.failure = std::nullopt, .reveals = std::move(reveals)};
    }

    void begin_act(const Json& event) {
        require(!pending_, "nested trajectory act operations");
        const auto& request = event.at("request");
        object(request, "trajectory act request", {"steps"});
        PendingAct act;
        act.turn_id = ++turns_;
        act.start_state = state_;
        act.start_disclosures = open_disclosures_;
        act.start_stale_refs = stale_refs_;
        for (const auto& step : array(request.at("steps"), "trajectory act steps")) {
            object(step, "trajectory act step", {"ref", "action", "args"});
            (void)array(step.at("args"), "trajectory act step args");
            act.steps.push_back(&step);
        }
        pending_ = std::move(act);
        approval_.reset();
        applied_.clear();
        if (event.at("expect").source.size()) {
            verify_secret_projection(event.at("expect"), "trajectory receipt",
                                     raw_secrets_);
            finish_act(event.at("expect"), event.at("state"));
        }
    }

    void expectation(const Json& event) {
        const auto expected = text(event.at("expect"), "trajectory expectation");
        if (expected == "approval_requested") {
            require(pending_ && !approval_, "approval requested without a pending act");
            require(!event.at("agent_addressable").flag(),
                    "approval controls are agent-addressable");
            const auto prompt = event.at("prompt").text();
            if (!prompt.empty() && !prompts_.contains(prompt))
                fail("approval prompt differs from manifest policy: '" + prompt + "'");
            if (event.at("turn_id").source.size())
                require(number<uint64_t>(event.at("turn_id"), "approval turn_id") ==
                            pending_->turn_id,
                        "approval turn differs from the pending act");
            const auto index = number<size_t>(event.at("index"), "approval index");
            require(index < pending_->steps.size(),
                    "approval index is outside the trajectory act");
            std::vector<size_t> committed;
            for (size_t i = 0; i < index; ++i)
                if (pending_->steps[i]->at("action").text() != "expect")
                    committed.push_back(i);
            if (event.at("committed_indices").source.size()) {
                const auto declared = vector_of<size_t>(
                    event.at("committed_indices"), "approval committed indices");
                require(declared == committed,
                        "approval committed indices differ from the trajectory act");
            }
            if (event.at("member_count").source.size())
                require(number<size_t>(event.at("member_count"),
                                       "approval member_count") == state_.member_count,
                        "approval member count differs from the replayed state");
            if (event.at("human_focus").source.size())
                compare_focus(event.at("human_focus"), "approval human_focus");
            for (const auto i : committed)
                apply_step(i, true, pending_->turn_id);
            approval_ = Approval{.turn_id = pending_->turn_id, .index = index};
        } else if (expected == "act_result") {
            require(pending_.has_value(), "act_result has no pending trajectory act");
            verify_secret_projection(event.at("receipt"), "trajectory receipt", raw_secrets_);
            finish_act(event.at("receipt"), event.at("state"));
        } else {
            fail("unknown trajectory expectation " + expected);
        }
    }

    void advance(const Json& event) {
        require(approval_ && !approval_->decided,
                "virtual advance occurred without a live approval");
        const auto& expected = event.at("expect");
        require(expected.at("approval_pending").flag() &&
                expected.at("monotonic_elapsed_ms").number<uint64_t>().value_or(1) == 0,
                "virtual advance affected the approval lease");
    }

    void decide(const Json& event, bool approved) {
        require(text(event.at("source"), "approval source") == "human",
                "approval was not authenticated as human");
        require(approval_ && !approval_->decided,
                "approval decision has no pending approval");
        require(number<uint64_t>(event.at("turn_id"), "approval turn_id") ==
                    approval_->turn_id &&
                number<size_t>(event.at("index"), "approval index") == approval_->index,
                "approval decision differs from the request");
        approval_->decided = true;
        approval_->approved = approved;
    }

    void verify_receipt_outcome(const Json& receipt, const ReplayOutcome& outcome) {
        require(flag(receipt.at("ok"), "receipt ok") == !outcome.failure.has_value(),
                "trajectory receipt ok differs from replayed outcome");
        const auto& failed = receipt.at("failed_step");
        if (!outcome.failure) {
            require(std::holds_alternative<std::monostate>(failed.value),
                    "trajectory receipt failed_step differs from replayed outcome");
        } else {
            const auto& fields = dynamic_object(
                failed, "trajectory receipt failed_step");
            require(fields.contains("index") && fields.contains("code"),
                    "trajectory receipt failed_step is incomplete");
            require(number<size_t>(failed.at("index"), "receipt failed_step index") ==
                        outcome.failure->index &&
                    text(failed.at("code"), "receipt failed_step code") ==
                        outcome.failure->code,
                    "trajectory receipt failed_step differs from replayed outcome");
        }

        const auto& reveals = array(receipt.at("reveals"), "receipt reveals");
        if (reveals.size() != outcome.reveals.size())
            fail("trajectory receipt reveals differ from replayed outcome: expected " +
                 std::to_string(outcome.reveals.size()) + ", got " +
                 std::to_string(reveals.size()));
        for (size_t i = 0; i < reveals.size(); ++i) {
            object(reveals[i], "trajectory receipt reveal",
                   {"index", "section_chain"});
            require(number<size_t>(reveals[i].at("index"), "receipt reveal index") ==
                        outcome.reveals[i].index,
                    "trajectory receipt reveals differ from replayed outcome");
            const auto& sections = array(reveals[i].at("section_chain"),
                                         "receipt reveal section_chain");
            require(!sections.empty(),
                    "trajectory receipt reveals differ from replayed outcome");
            SectionPath actual;
            actual.reserve(sections.size());
            for (const auto& section : sections)
                actual.push_back(text(section, "receipt reveal section"));
            require(actual == outcome.reveals[i].sections,
                    "trajectory receipt reveals differ from replayed outcome");
        }
    }

    void finish_act(const Json& receipt, const Json& state) {
        object(receipt, "trajectory receipt",
               {"turn_id", "ok", "steps", "reveals", "values"}, {"failed_step"});
        const auto turn = number<uint64_t>(receipt.at("turn_id"), "receipt turn_id");
        require(turn == pending_->turn_id,
                "receipt turn differs from the pending act");
        const auto& failed = receipt.at("failed_step");
        const auto failed_code = failed.at("code").text();
        if (approval_) {
            require(approval_->decided,
                    "act_result completed before its approval decision");
            if (!approval_->approved) {
                require(!receipt.at("ok").flag() &&
                        failed_code == "approval_denied" &&
                        failed.at("index").number<size_t>().value_or(
                            pending_->steps.size()) == approval_->index,
                        "rejected approval did not produce approval_denied");
                for (const auto& step : array(receipt.at("steps"), "receipt steps"))
                    require(number<size_t>(step.at("index"), "receipt step index") <
                                approval_->index,
                            "rejected approval committed its guarded step");
            } else {
                require(failed_code != "approval_denied",
                        "approved trajectory produced approval_denied");
                bool committed = false;
                for (const auto& step : array(receipt.at("steps"), "receipt steps"))
                    if (number<size_t>(step.at("index"), "receipt step index") ==
                        approval_->index)
                        committed = step.at("committed").flag();
                require(committed, "approved trajectory did not commit its guarded step");
            }
        } else {
            require(failed_code != "approval_denied",
                    "approval_denied has no rejection decision");
        }

        const auto outcome = replay_receipt_outcome();
        verify_receipt_outcome(receipt, outcome);

        for (const auto& step : array(receipt.at("steps"), "receipt steps")) {
            const auto index = number<size_t>(step.at("index"), "receipt step index");
            require(index < pending_->steps.size(),
                    "receipt step index is outside the act request");
            require(step.at("action").text() ==
                        pending_->steps[index]->at("action").text(),
                    "receipt step action differs from the request");
            if (step.at("committed").flag())
                apply_step(index, true, turn);
        }
        for (const auto& reveal : outcome.reveals)
            if (reveal.sections.size() > 1)
                open_disclosures_.insert(path_key(reveal.sections));
        compare_receipt_values(receipt.at("values"));
        if (state.source.size()) compare_state(state);
        pending_.reset();
        approval_.reset();
        applied_.clear();
    }

    void human_or_query(const Json& event, std::string_view op) {
        if (op == "query") {
            const auto expected = event.at("expect");
            if (expected.source.size())
                require(expected.items().empty(),
                        "hidden or policy-projected query returned entries");
            return;
        }
        if (op == "human_ime_start") {
            require(event.at("composition").source.size(),
                    "human IME start has no composition");
            ReplayFocus focus = state_.human_focus.value_or(ReplayFocus{});
            focus.ref = text(event.at("ref"), "human focus ref");
            focus.composition = std::pair{
                text(event.at("composition").at("text"), "IME text"),
                vector_of<size_t>(event.at("composition").at("selection_utf16"),
                                  "IME selection"),
            };
            state_.human_focus = std::move(focus);
            return;
        }

        require(text(event.at("ref"), "human edit ref") == "c2",
                "human edit targets an unexpected control");
        const auto value = text(event.at("value"), "human edit value");
        const auto previous = state_.project_name;
        state_.project_name = value;
        add_history({
            .ref_id = "c2",
            .label = "Project name",
            .key = "value",
            .previous = previous,
            .value = value,
            .source = "Keyboard",
            .reason = text(event.at("meta").at("reason"), "human edit reason"),
        });
        ReplayFocus focus = state_.human_focus.value_or(ReplayFocus{});
        focus.ref = "c2";
        if (event.at("selection_utf16").source.size())
            focus.selection = vector_of<size_t>(
                event.at("selection_utf16"), "human edit selection");
        if (event.at("end_composition").flag()) focus.composition.reset();
        state_.human_focus = std::move(focus);
    }

    void apply_step(size_t index, bool committed, uint64_t turn) {
        require(committed, "trajectory replay refuses an uncommitted step");
        if (!applied_.insert(index).second) return;
        const auto& step = *pending_->steps[index];
        const auto target = text(step.at("ref"), "trajectory step ref");
        const auto action = text(step.at("action"), "trajectory step action");
        const auto& args = array(step.at("args"), "trajectory step args");
        if (action == "expect") return;
        if (action == "set_value") {
            require(args.size() == 1, "trajectory set_value needs one argument");
            if (target.ends_with("Project name") || target == "c2") {
                const auto value = text(args.front(), "project value");
                add_history({
                    .ref_id = "c2", .label = "Project name", .key = "value",
                    .previous = state_.project_name, .value = value,
                    .source = "Agent", .turn_id = turn, .reason = "InputChange",
                });
                state_.project_name = value;
                state_.active_tab = "general";
            } else if (target == "Priya Shah" || target == "c7") {
                const auto value = text(args.front(), "role value");
                add_history({
                    .ref_id = "c7", .label = "Member role", .key = "value",
                    .previous = state_.priya_role, .value = value,
                    .source = "Agent", .turn_id = turn, .reason = "ItemPress",
                });
                state_.priya_role = value;
                state_.active_tab = "members";
            } else if (target.ends_with("Weekly digest") || target == "c9") {
                const auto value = flag(args.front(), "weekly digest value");
                add_history({
                    .ref_id = "c9", .label = "Weekly digest", .key = "checked",
                    .previous = state_.weekly_digest, .value = value,
                    .source = "Agent", .turn_id = turn, .reason = "Press",
                });
                state_.weekly_digest = value;
                state_.active_tab = "notifications";
            } else if (target == "c3") {
                (void)text(args.front(), "secret value");
                add_history({
                    .ref_id = "c3", .label = "API token", .key = "value",
                    .previous = std::string("[redacted]"), .value = std::string("[redacted]"),
                    .source = "Agent", .turn_id = turn, .reason = "InputChange",
                    .redacted = true,
                });
                state_.active_tab = "general";
            } else {
                fail("trajectory set_value targets an unknown control: " + target);
            }
        } else if (action == "clear") {
            require(target == "c3", "trajectory clear targets an unknown control");
            add_history({
                .ref_id = "c3", .label = "API token", .key = "value",
                .previous = std::string("[redacted]"), .value = std::string("[redacted]"),
                .source = "Agent", .turn_id = turn, .reason = "ClearPress",
                .redacted = true,
            });
            state_.active_tab = "general";
        } else if (action == "press") {
            if (target == "Mateo Cruz" || target == "c8") {
                require(state_.mateo_present && state_.member_count != 0,
                        "trajectory removed an absent member");
                add_history({
                    .ref_id = "c6", .label = "Member list", .key = "m24.present",
                    .previous = true, .value = false,
                    .source = "Agent", .turn_id = turn, .reason = "ItemRemoved",
                });
                state_.mateo_present = false;
                --state_.member_count;
                stale_refs_.insert("c8");
            } else if (target.ends_with("Save settings") || target == "c10") {
                return;
            } else {
                fail("trajectory press targets an unknown control: " + target);
            }
        } else {
            fail("trajectory uses an unreplayed action: " + action);
        }
    }

    void compare_receipt_values(const Json& values) {
        if (!values.source.size()) return;
        for (const auto& [ref, expected] : dynamic_object(values, "receipt values")) {
            std::optional<HistoryValue> actual;
            if (ref == "c2") actual = state_.project_name;
            else if (ref == "c7") actual = state_.priya_role;
            else if (ref == "c9") actual = state_.weekly_digest;
            else if (ref == "c3" || ref == "c4") actual = std::string("[redacted]");
            require(actual.has_value(), "receipt returned an unknown value ref");
            require(same_history_value(expected, *actual),
                    "receipt value differs from the replayed state for " + ref);
        }
    }

    void compare_state(const Json& state) {
        if (state.at("active_tab").source.size())
            require(state.at("active_tab").text() == state_.active_tab,
                    "trajectory state.active_tab differs");
        if (state.at("project_name").source.size())
            require(state.at("project_name").text() == state_.project_name,
                    "trajectory state.project_name differs");
        if (state.at("priya_role").source.size())
            require(state.at("priya_role").text() == state_.priya_role,
                    "trajectory state.priya_role differs");
        if (state.at("mateo_present").source.size())
            require(state.at("mateo_present").flag() == state_.mateo_present,
                    "trajectory state.mateo_present differs");
        if (state.at("member_count").source.size())
            require(number<size_t>(state.at("member_count"),
                                   "trajectory member_count") == state_.member_count,
                    "trajectory state.member_count differs");
        if (state.at("weekly_digest").source.size())
            require(state.at("weekly_digest").flag() == state_.weekly_digest,
                    "trajectory state.weekly_digest differs");
        if (state.at("open_row_menus").source.size()) {
            const auto& actual = array(state.at("open_row_menus"),
                                       "trajectory open_row_menus");
            require(actual.size() == state_.open_row_menus.size(),
                    "trajectory state.open_row_menus differs");
            for (size_t i = 0; i < actual.size(); ++i)
                require(actual[i].text() == state_.open_row_menus[i],
                        "trajectory state.open_row_menus differs");
        }
        if (state.at("history_entries").source.size())
            require(number<size_t>(state.at("history_entries"),
                                   "trajectory history_entries") == history_.size(),
                    "trajectory state.history_entries differs");
        if (state.at("human_focus").source.size())
            compare_focus(state.at("human_focus"), "trajectory state.human_focus");
    }

    static ReplayFocus read_focus(const Json& expected) {
        ReplayFocus focus;
        focus.ref = text(expected.at("ref"), "focus ref");
        focus.selection = vector_of<size_t>(expected.at("selection_utf16"),
                                            "focus selection");
        const auto& composition = expected.at("composition");
        if (!std::holds_alternative<std::monostate>(composition.value))
            focus.composition = std::pair{
                text(composition.at("text"), "focus composition text"),
                vector_of<size_t>(composition.at("selection_utf16"),
                                  "focus composition selection"),
            };
        return focus;
    }

    void compare_focus(const Json& expected, std::string_view context) {
        require(state_.human_focus.has_value(),
                std::string(context) + " exists without a replayed human focus");
        const auto& focus = *state_.human_focus;
        require(text(expected.at("ref"), "focus ref") == focus.ref,
                std::string(context) + " differs at ref");
        require(vector_of<size_t>(expected.at("selection_utf16"), "focus selection") ==
                    focus.selection,
                std::string(context) + " differs at selection_utf16");
        const auto& composition = expected.at("composition");
        if (std::holds_alternative<std::monostate>(composition.value)) {
            require(!focus.composition.has_value(),
                    std::string(context) + " retained an IME composition");
        } else {
            require(focus.composition.has_value(),
                    std::string(context) + " lost its IME composition");
            require(text(composition.at("text"), "focus composition text") ==
                        focus.composition->first &&
                    vector_of<size_t>(composition.at("selection_utf16"),
                                      "focus composition selection") ==
                        focus.composition->second,
                    std::string(context) + " differs at composition");
        }
    }

    void undo(const Json& event) {
        require(text(event.at("source"), "undo source") == "Agent",
                "trajectory undo source differs");
        require(!pending_ && !approval_, "trajectory undo occurred during an act");
        ++turns_;
        const auto& expected = event.at("expect");
        if (expected.at("turn_id").source.size())
            require(number<uint64_t>(expected.at("turn_id"), "undo turn_id") == turns_,
                    "undo turn_id differs from request order");
        const auto before = state_;
        std::set<size_t> reverted;
        for (const auto& id : vector_of<size_t>(expected.at("reverted_entry_ids"),
                                                "undo reverted_entry_ids"))
            reverted.insert(id);
        for (const auto& item : array(expected.at("skipped"), "undo skipped")) {
            object(item, "undo skipped entry", {"entry_id", "code"});
            const auto id = number<size_t>(item.at("entry_id"), "undo skipped id");
            const auto found = std::ranges::find_if(history_, [&](const auto& entry) {
                return entry.id == id;
            });
            require(found != history_.end(), "undo skipped an unknown history entry");
            if (text(item.at("code"), "undo skipped code") == "redacted")
                require(found->redacted, "undo skipped a non-redacted history entry");
        }

        ReplayState replayed = initial_;
        for (auto& entry : history_) {
            if (reverted.contains(entry.id)) {
                entry.reverted = true;
                continue;
            }
            apply_history_state(replayed, entry);
        }
        replayed.active_tab = state_.active_tab;
        replayed.human_focus = state_.human_focus;
        state_ = replayed;
        if (expected.at("state").source.size()) compare_state(expected.at("state"));

        for (size_t id : reverted) {
            const auto found = std::ranges::find_if(history_, [&](const auto& entry) {
                return entry.id == id;
            });
            require(found != history_.end(), "undo reverted an unknown history entry");
            if (found->redacted) continue;
            const auto before_value = field_value(before, *found);
            const auto after_value = field_value(state_, *found);
            if (!before_value || !after_value || *before_value == *after_value) continue;
            add_history({
                .ref_id = found->ref_id,
                .label = found->label,
                .key = found->key,
                .previous = *before_value,
                .value = *after_value,
                .source = "Programmatic",
                .reason = "Restore",
            });
        }

        if (expected.at("restored_keyed_items").source.size()) {
            for (const auto& item : array(expected.at("restored_keyed_items"),
                                          "undo restored keyed items")) {
                object(item, "undo restored item",
                       {"entry_id", "ref_id", "key", "action", "generation"});
                const auto id = number<size_t>(item.at("entry_id"), "restored entry_id");
                const auto found = std::ranges::find_if(history_, [&](const auto& entry) {
                    return entry.id == id;
                });
                require(found != history_.end(),
                        "undo restored an unknown keyed history entry");
                require(found->reverted,
                        "undo restored a keyed item that was not reverted");
                require(found->ref_id == text(item.at("ref_id"), "restored ref_id"),
                        "undo restored keyed item has a different ref");
                require(found->key == text(item.at("key"), "restored key") + ".present",
                        "undo restored keyed item has a different key");
                require(text(item.at("action"), "restored action") == "restore",
                        "undo restored keyed item has a different action");
            }
        }
    }

    void apply_history_state(ReplayState& state, const ReplayHistory& entry) const {
        if (entry.ref_id == "c2" && entry.key == "value") {
            state.project_name = history_text(entry.value);
        } else if (entry.ref_id == "c7" && entry.key == "value") {
            state.priya_role = history_text(entry.value);
        } else if (entry.ref_id == "c6" && entry.key == "m24.present") {
            if (const auto* value = std::get_if<bool>(&entry.value)) {
                state.mateo_present = *value;
                state.member_count = initial_.member_count + (*value ? 1 : 0);
            }
        } else if (entry.ref_id == "c9" && entry.key == "checked") {
            if (const auto* value = std::get_if<bool>(&entry.value))
                state.weekly_digest = *value;
        }
    }

    static std::optional<HistoryValue> field_value(const ReplayState& state,
                                                   const ReplayHistory& entry) {
        if (entry.ref_id == "c2" && entry.key == "value") return state.project_name;
        if (entry.ref_id == "c7" && entry.key == "value") return state.priya_role;
        if (entry.ref_id == "c6" && entry.key == "m24.present") return state.mateo_present;
        if (entry.ref_id == "c9" && entry.key == "checked") return state.weekly_digest;
        return std::nullopt;
    }

    void verify_history(const Json::Array& expected) {
        require(expected.size() == history_.size(),
                "trajectory history length differs from the replayed operations");
        std::set<size_t> seen;
        for (const auto& entry : expected) {
            object(entry, "trajectory history entry",
                   {"id", "ref_id", "label", "key", "previous", "value",
                    "source", "reason", "reverted", "redacted"});
            const auto id = number<size_t>(entry.at("id"), "history id");
            require(seen.insert(id).second, "duplicate trajectory history id");
            const auto found = std::ranges::find_if(history_, [&](const auto& item) {
                return item.id == id;
            });
            require(found != history_.end(), "trajectory history references an unknown id");
            require(found->ref_id == text(entry.at("ref_id"), "history ref_id") &&
                        found->label == text(entry.at("label"), "history label") &&
                        found->key == text(entry.at("key"), "history key") &&
                        found->reason == text(entry.at("reason"), "history reason") &&
                        found->reverted == flag(entry.at("reverted"), "history reverted") &&
                        found->redacted == flag(entry.at("redacted"), "history redacted"),
                    "trajectory history entry differs from the replayed operation");
            require_history_field(entry, "previous", found->previous, "history");
            require_history_field(entry, "value", found->value, "history");
            const auto& source = entry.at("source");
            if (const auto* kind = std::get_if<std::string>(&source.value)) {
                require(*kind == found->source && found->turn_id == 0,
                        "trajectory history source differs");
            } else {
                dynamic_object(source, "history source");
                require(text(source.at("kind"), "history source kind") == found->source &&
                            number<uint64_t>(source.at("turn_id"),
                                             "history source turn") == found->turn_id,
                        "trajectory Agent history source differs");
            }
            if (std::holds_alternative<Json::Object>(source.value))
                verify_secret_projection(source, "history.source", raw_secrets_);
            verify_secret_projection(entry.at("previous"), "history.previous", raw_secrets_);
            verify_secret_projection(entry.at("value"), "history.value", raw_secrets_);
            if (found->redacted)
                require(same_history_value(entry.at("previous"),
                                           std::string("[redacted]")) &&
                            same_history_value(entry.at("value"),
                                               std::string("[redacted]")),
                        "redacted history exposes a raw value");
        }
    }

    void add_history(ReplayHistory entry) {
        entry.id = history_.size() + 1;
        history_.push_back(std::move(entry));
    }

    const Json& scenario_;
    ReplayState initial_;
    ReplayState state_;
    const std::set<std::string>& prompts_;
    const std::vector<std::string>& raw_secrets_;
    const std::vector<AgentSchemaNode>& manifest_nodes_;
    std::vector<ReplayHistory> history_;
    std::optional<PendingAct> pending_;
    std::optional<Approval> approval_;
    std::set<size_t> applied_;
    std::set<std::string> open_disclosures_;
    std::set<std::string> stale_refs_;
    std::string reveal_decision_ = "allow";
    uint64_t turns_ = 0;
};

std::vector<std::string> verify_trajectory(
    const Json& trajectory, const SuiteModel& model,
    const std::vector<AgentSchemaNode>& manifest_nodes) {
    object(trajectory, "trajectory fixture", {"view", "manifest", "reset_before_each_case", "cases"});
    require(text(trajectory.at("view"), "trajectory.view") == "settings_page.view.json",
            "trajectory view reference differs");
    require(text(trajectory.at("manifest"), "trajectory.manifest") ==
                "settings_page.agent.v1.json", "trajectory manifest reference differs");
    require(flag(trajectory.at("reset_before_each_case"), "trajectory.reset_before_each_case"),
            "trajectory cases are not isolated");

    std::set<std::string> prompts;
    for (const auto& node : manifest_nodes)
        if (!node.descriptor.confirmation_prompt.empty())
            prompts.insert(node.descriptor.confirmation_prompt);
    const std::vector<std::string> raw_secrets{
        "fixture-token-initial", "billing@example.invalid", "fixture-recovery-code",
    };
    std::vector<std::string> ids;
    for (const auto& scenario : array(trajectory.at("cases"), "trajectory.cases")) {
        object(scenario, "trajectory case", {"case_id", "events"},
               {"reveal_decision", "initial_human_focus", "history_after_undo",
                "expected_history_entries", "state"});
        const auto id = text(scenario.at("case_id"), "trajectory case_id");
        require(std::ranges::find(ids, id) == ids.end(), "duplicate trajectory case id");
        ids.push_back(id);
        TrajectoryReplay(scenario, model, prompts, raw_secrets, manifest_nodes).run();
    }
    require(!ids.empty(), "trajectory fixture has no cases");
    return ids;
}

void verify_parity(const Json& parity, const std::string& snapshot_case,
                   const std::vector<std::string>& trajectory_cases,
                   const std::vector<AgentSchemaNode>& manifest_nodes,
                   SettingsCase* trace_case) {
    object(parity, "platform parity fixture",
           {"fixture", "view", "manifest", "reference_host", "shared", "trace_case", "hosts"});
    require(text(parity.at("fixture"), "parity.fixture") == "settings_page",
            "parity fixture is not settings_page");
    require(text(parity.at("view"), "parity.view") == "settings_page.view.json",
            "parity view reference differs");
    require(text(parity.at("manifest"), "parity.manifest") ==
                "settings_page.agent.v1.json", "parity manifest reference differs");
    require(text(parity.at("reference_host"), "parity.reference_host") == "sim",
            "parity reference host is not sim");

    object(parity.at("shared"), "parity.shared",
           {"expectations", "match", "normalize_live_refs_by", "human_input", "clock"});
    std::vector<std::string> declared_cases;
    for (const auto& expectation : array(
             parity.at("shared").at("expectations"), "parity expectations")) {
        object(expectation, "parity expectation", {"file", "case_ids"});
        const auto file = text(expectation.at("file"), "parity expectation file");
        std::vector<std::string> cases;
        for (const auto& item : array(expectation.at("case_ids"), "parity case ids"))
            cases.push_back(text(item, "parity case id"));
        if (file == "settings_snapshot.expected.json") {
            require(cases.size() == 1 && cases.front() == snapshot_case,
                    "parity snapshot cases are stale");
        } else if (file == "settings_trajectory.expected.json") {
            require(cases == trajectory_cases, "parity trajectory cases are stale");
        } else {
            fail("parity references unknown expectation file " + file);
        }
        declared_cases.insert(declared_cases.end(), cases.begin(), cases.end());
    }
    std::vector<std::string> expected_cases{snapshot_case};
    expected_cases.insert(expected_cases.end(), trajectory_cases.begin(), trajectory_cases.end());
    require(declared_cases == expected_cases, "parity case inventory is incomplete");

    const auto& match = array(parity.at("shared").at("match"), "parity match");
    for (const auto field : {"snapshot_entries", "act_receipts", "change_history", "undo_outcomes"})
        require(std::ranges::any_of(match, [&](const auto& item) {
                    return item.text() == field;
                }), "parity comparison omitted " + std::string(field));
    const auto& normalize = array(parity.at("shared").at("normalize_live_refs_by"),
                                  "parity normalize_live_refs_by");
    for (const auto field : {"template_id", "structural_slot_id", "row_key", "mount_lifetime"})
        require(std::ranges::any_of(normalize, [&](const auto& item) {
                    return item.text() == field;
                }), "parity ref normalization omitted " + std::string(field));
    const auto& human = object(parity.at("shared").at("human_input"),
                               "parity human_input",
                               {"focus_preserved_during_agent_drive",
                                "selection_preserved_during_agent_drive",
                                "ime_composition_preserved_during_agent_drive",
                                "approval_controls_agent_addressable"});
    for (const auto field : {"focus_preserved_during_agent_drive",
                             "selection_preserved_during_agent_drive",
                             "ime_composition_preserved_during_agent_drive"})
        require(flag(human.at(field), "parity human input"),
                "parity human focus contract is disabled");
    require(!flag(human.at("approval_controls_agent_addressable"),
                  "parity approval addressability"),
            "parity makes approval controls agent-addressable");
    const auto& clock = object(parity.at("shared").at("clock"), "parity clock",
                               {"physical_sleep_calls", "approval_leases_use_monotonic_time"});
    require(number<size_t>(clock.at("physical_sleep_calls"), "parity sleep calls") == 0 &&
            flag(clock.at("approval_leases_use_monotonic_time"),
                 "parity monotonic approval"),
            "parity clock contract is not zero-sleep/monotonic");

    const auto& hosts = dynamic_object(parity.at("hosts"), "parity hosts");
    require(hosts.size() == kRequiredHosts.size(), "parity host inventory differs");
    for (const auto host : kRequiredHosts)
        require(hosts.contains(std::string(host)), "parity is missing host " + std::string(host));
    const auto& web = object(hosts.at("web"), "parity web host",
        {"host", "bridge", "ime", "native_input_elements", "ssr_first_paint_before_resume",
         "ssr_blocking_javascript_bytes", "ssr_blocking_wasm_bytes",
         "webmcp_registration", "webmcp_explicit_allow_required"});
    require(flag(web.at("native_input_elements"), "parity web native inputs") &&
            flag(web.at("ssr_first_paint_before_resume"), "parity web SSR") &&
            number<size_t>(web.at("ssr_blocking_javascript_bytes"),
                           "parity web blocking JS") == 0 &&
            number<size_t>(web.at("ssr_blocking_wasm_bytes"),
                           "parity web blocking WASM") == 0 &&
            text(web.at("webmcp_registration"), "parity web WebMCP") == "lazy" &&
            flag(web.at("webmcp_explicit_allow_required"),
                 "parity web WebMCP allow"),
            "web parity requirements are incomplete");
    const auto& macos = object(hosts.at("macos"), "parity macOS host",
        {"host", "bridge", "ime", "public_sdk_only", "activation_policy",
         "foreground_window_preserved"});
    require(flag(macos.at("public_sdk_only"), "parity macOS public SDK") &&
            text(macos.at("activation_policy"), "parity macOS activation") ==
                "NSApplicationActivationPolicyAccessory" &&
            flag(macos.at("foreground_window_preserved"),
                 "parity macOS foreground"),
            "macOS parity requirements are incomplete");
    const auto& windows = object(hosts.at("windows"), "parity Windows host",
        {"host", "rendering", "bridge", "ime", "extended_window_style",
         "foreground_window_preserved"});
    const auto& rendering = array(windows.at("rendering"), "parity Windows rendering");
    require(rendering.size() == 2 && rendering[0].text() == "Direct2D" &&
            rendering[1].text() == "DirectComposition" &&
            text(windows.at("extended_window_style"), "parity Windows style") ==
                "WS_EX_NOACTIVATE" &&
            flag(windows.at("foreground_window_preserved"),
                 "parity Windows foreground"),
            "Windows parity requirements are incomplete");

    const auto& trace = object(parity.at("trace_case"), "parity trace case",
        {"case_id", "setup", "request", "expected", "measure"});
    trace_case->id = text(trace.at("case_id"), "parity trace case_id");
    require(trace_case->id != snapshot_case &&
            std::ranges::find(trajectory_cases, trace_case->id) == trajectory_cases.end(),
            "trace case duplicates a shared case");
    object(trace.at("setup"), "parity trace setup",
           {"active_tab", "open_sections", "weekly_digest"});
    require(text(trace.at("setup").at("active_tab"), "parity trace active tab") ==
                "notifications" &&
            !flag(trace.at("setup").at("weekly_digest"), "parity trace weekly digest"),
            "trace setup differs from the Settings fixture");
    object(trace.at("request"), "parity trace request", {"steps"});
    const auto& steps = array(trace.at("request").at("steps"), "parity trace steps");
    require(steps.size() == 1, "trace case must have one step");
    object(steps.front(), "parity trace step", {"ref", "action", "args"});
    require(text(steps.front().at("action"), "parity trace action") == "set_value" &&
            steps.front().at("args").items().size() == 1 &&
            steps.front().at("args").items().front().flag(),
            "trace case does not enable the weekly digest");
    const auto& expected = object(trace.at("expected"), "parity trace expected",
                                  {"weekly_digest", "mount_ops", "relayout_nodes"});
    require(flag(expected.at("weekly_digest"), "parity trace weekly digest expected"),
            "trace case does not assert the digest state");
    trace_case->max_mounts = number<size_t>(expected.at("mount_ops").at("maximum"),
                                            "parity trace mount ops");
    require(*trace_case->max_mounts <= 2,
            "trace mount budget exceeds two operations");
    trace_case->max_relayouts = number<size_t>(
        expected.at("relayout_nodes").at("exact"), "parity trace relayout nodes");
    require(*trace_case->max_relayouts == 0,
            "trace relayout budget is not zero");
    const auto& target = text(steps.front().at("ref"), "parity trace ref");
    const auto separator = target.rfind(" > ");
    require(separator != std::string::npos, "trace ref is not a section path");
    std::string section = target.substr(0, separator);
    std::vector<std::string> chain;
    while (true) {
        const auto split = section.find(" > ");
        if (split == std::string::npos) {
            chain.push_back(section);
            break;
        }
        chain.push_back(section.substr(0, split));
        section.erase(0, split + 3);
    }
    const auto label = target.substr(separator + 3);
    const auto descriptor = std::ranges::find_if(manifest_nodes, [&](const auto& node) {
        return node.descriptor.label == label && node.descriptor.section_chain == chain;
    });
    require(descriptor != manifest_nodes.end(), "trace target is absent from the manifest");
}

} // namespace

std::vector<std::string> SettingsConformance::case_ids() const {
    std::vector<std::string> result;
    result.reserve(cases.size());
    for (const auto& item : cases) result.push_back(item.id);
    return result;
}

SettingsConformance verify_settings_suite(const fs::path& fixtures_directory) {
    const auto view_path = fixtures_directory / "settings_page.view.json";
    const auto manifest_path = fixtures_directory / "settings_page.agent.v1.json";
    const auto snapshot_path = fixtures_directory / "settings_snapshot.expected.json";
    const auto trajectory_path = fixtures_directory / "settings_trajectory.expected.json";
    const auto parity_path = fixtures_directory / "settings_platform_parity.expected.json";

    const auto view_text = read_text(view_path);
    const auto manifest_text = read_text(manifest_path);
    const auto snapshot_text = read_text(snapshot_path);
    const auto trajectory_text = read_text(trajectory_path);
    const auto parity_text = read_text(parity_path);

    // Authenticate the fixture-side manifest before using its policy. Hidden
    // descriptors are accepted only as policy-projection inputs; they are
    // removed from label lookup and never become agent-visible nodes.
    std::string policy_digest;
    const auto nodes = read_sidecar_nodes(view_text, manifest_text, &policy_digest);

    SuiteModel model;
    ModelBuilder(model).build(JsonReader(view_text).read());
    verify_manifest_against_view(model, nodes);

    const auto snapshot = JsonReader(snapshot_text).read();
    std::string snapshot_case;
    verify_snapshot(snapshot, nodes, model, &snapshot_case);

    const auto trajectory = JsonReader(trajectory_text).read();
    const auto trajectory_cases = verify_trajectory(trajectory, model, nodes);
    SettingsCase trace_case;
    verify_parity(JsonReader(parity_text).read(), snapshot_case, trajectory_cases,
                  nodes, &trace_case);

    SettingsConformance result;
    result.view_digest = common::sha256_hex(view_text);
    result.policy_digest = policy_digest;
    result.required_hosts.assign(kRequiredHosts.begin(), kRequiredHosts.end());
    result.cases.push_back({.id = snapshot_case});
    for (const auto& id : trajectory_cases)
        result.cases.push_back({
            .id = id,
            .requires_human_approval = id == "settings_page.approve_and_undo" ||
                                       id == "settings_page.reject_after_commit",
            .expected_approval = id == "settings_page.approve_and_undo" ? "approved" :
                                 id == "settings_page.reject_after_commit" ? "denied" :
                                 "not_required",
        });
    result.cases.push_back(std::move(trace_case));

    std::string inputs;
    for (const auto& [name, bytes] : std::array{
             std::pair<std::string_view, std::string_view>{
                 "settings_page.view.json", view_text},
             std::pair<std::string_view, std::string_view>{
                 "settings_page.agent.v1.json", manifest_text},
             std::pair<std::string_view, std::string_view>{
                 "settings_snapshot.expected.json", snapshot_text},
             std::pair<std::string_view, std::string_view>{
                 "settings_trajectory.expected.json", trajectory_text},
             std::pair<std::string_view, std::string_view>{
                 "settings_platform_parity.expected.json", parity_text},
         }) {
        inputs += name;
        inputs += '\0';
        inputs += std::to_string(bytes.size());
        inputs += '\0';
        inputs += bytes;
        inputs += '\0';
    }
    result.input_digest = common::sha256_hex(inputs);
    return result;
}

} // namespace kova::conformance
