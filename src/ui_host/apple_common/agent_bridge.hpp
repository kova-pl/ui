#pragma once

#include "kova/common/json.hpp"
#include "kova/ui_host/apple_common.hpp"

#include <TargetConditionals.h>

#if TARGET_OS_IOS || (TARGET_OS_OSX && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000)
#define KOVA_APPLE_LEGACY_CHARCONV 1
#else
#define KOVA_APPLE_LEGACY_CHARCONV 0
#endif
#if KOVA_APPLE_LEGACY_CHARCONV
#include <cerrno>
#include <xlocale.h>
#endif

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace kova::ui_host::apple_common {

using common::Json;
using view_backend::AgentDomainKind;
using view_backend::AgentItem;
using view_backend::AgentNodeDescriptor;
using view_backend::AgentPolicy;
using view_backend::CodecId;
using view_backend::Literal;

using JsonFields = std::vector<std::pair<std::string, std::string>>;

inline std::string object_json(const JsonFields& fields) {
    std::string out = "{";
    for (const auto& [name, value] : fields) {
        if (out.size() > 1) out += ',';
        out += json_quote(name) + ':' + value;
    }
    out += '}';
    return out;
}

inline std::string array_json(auto&& values, auto encode) {
    std::string out = "[";
    for (const auto& value : values) {
        if (out.size() > 1) out += ',';
        out += std::invoke(encode, value);
    }
    out += ']';
    return out;
}

inline const char* boolean_json(bool value) {
    return value ? "true" : "false";
}

#if KOVA_APPLE_LEGACY_CHARCONV
// Older Apple deployments lack libc++'s floating-point charconv entry points.
inline locale_t numeric_locale() {
    static const locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    return locale;
}
#endif

template<class T>
std::optional<T> parse_floating(std::string_view text) {
    T value = 0;
#if KOVA_APPLE_LEGACY_CHARCONV
    const std::string terminated(text);
    char* end = nullptr;
    errno = 0;
    if constexpr (std::is_same_v<T, float>) value = strtof_l(terminated.c_str(), &end, numeric_locale());
    else value = strtod_l(terminated.c_str(), &end, numeric_locale());
    if (end != terminated.data() + terminated.size() || end == terminated.data() ||
        (value == 0 && errno == ERANGE)) return std::nullopt;
#else
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) return std::nullopt;
#endif
    return std::isfinite(value) ? std::optional<T>(value) : std::nullopt;
}

template<class T>
std::string number_json(T value) {
    char buffer[96];
#if KOVA_APPLE_LEGACY_CHARCONV
    if constexpr (std::is_floating_point_v<T>) {
        if (!std::isfinite(value)) return "null";
        for (int digits = 1; digits <= std::numeric_limits<T>::max_digits10; ++digits) {
            const int length = snprintf_l(buffer, sizeof(buffer), numeric_locale(), "%.*g",
                                          digits, static_cast<double>(value));
            if (length <= 0 || size_t(length) >= sizeof(buffer)) return "null";
            std::string number(buffer, length);
            if (parse_floating<T>(number) == value) return number;
        }
        return "null";
    } else
#endif
    {
        const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
        if (result.ec != std::errc{}) return "null";
        return {buffer, result.ptr};
    }
}

inline std::string literal_json(const Literal& value) {
    switch (value.codec_id) {
    case CodecId::Bool: return boolean_json(value.bits != 0);
    case CodecId::I32: return std::to_string(std::bit_cast<int32_t>(uint32_t(value.bits)));
    case CodecId::I64: return json_quote(std::to_string(std::bit_cast<int64_t>(value.bits)));
    case CodecId::U32:
    case CodecId::EnumTag32: return std::to_string(uint32_t(value.bits));
    case CodecId::U64: return json_quote(std::to_string(value.bits));
    case CodecId::F32: return number_json(std::bit_cast<float>(uint32_t(value.bits)));
    case CodecId::F64: return number_json(std::bit_cast<double>(value.bits));
    case CodecId::GermanString24: return json_quote(value.text);
    case CodecId::SignalHandle8: return "null";
    }
    return "null";
}

inline std::string item_json(const AgentItem& item) {
    const std::string value = std::visit([](const auto& option) -> std::string {
        using T = std::decay_t<decltype(option)>;
        if constexpr (std::is_same_v<T, std::string>) return json_quote(option);
        else if constexpr (std::is_same_v<T, bool>) return boolean_json(option);
        else return std::to_string(option);
    }, item.value);
    return object_json({{"label", json_quote(item.label)}, {"value", value}});
}

inline std::string folded_ns(NSString* text) {
    NSString* folded = [text stringByFoldingWithOptions:
        NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch | NSWidthInsensitiveSearch
        locale:nil];
    return utf8(folded);
}

inline std::string folded(std::string_view text) {
    @autoreleasepool {
        return folded_ns(copy_string(text));
    }
}

inline bool folded_equal(std::string_view left, std::string_view right) {
    @autoreleasepool {
        NSString* a = copy_string(left);
        NSString* b = copy_string(right);
        return [a compare:b options:NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch |
                                      NSWidthInsensitiveSearch] == NSOrderedSame;
    }
}

inline bool is_word_character(unichar ch) {
    static NSCharacterSet* alphanumeric = [NSCharacterSet alphanumericCharacterSet];
    return [alphanumeric characterIsMember:ch] || ch == '_';
}

inline bool whole_word_contains(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return false;
    @autoreleasepool {
        NSString* text = copy_string(folded(haystack));
        NSString* match = copy_string(folded(needle));
        NSRange search = NSMakeRange(0, text.length);
        while (search.length >= match.length) {
            const NSRange found = [text rangeOfString:match options:0 range:search];
            if (found.location == NSNotFound) return false;
            const bool left = found.location == 0 ||
                !is_word_character([text characterAtIndex:found.location - 1]);
            const NSUInteger end = NSMaxRange(found);
            const bool right = end == text.length ||
                !is_word_character([text characterAtIndex:end]);
            if (left && right) return true;
            const NSUInteger next = found.location + 1;
            if (next > text.length) return false;
            search = NSMakeRange(next, text.length - next);
        }
        return false;
    }
}

inline std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

inline std::vector<std::string_view> address_parts(std::string_view address) {
    std::vector<std::string_view> parts;
    for (auto separator = address.find('>'); separator != std::string_view::npos;
         separator = address.find('>')) {
        parts.push_back(trim(address.substr(0, separator)));
        address.remove_prefix(separator + 1);
    }
    parts.push_back(trim(address));
    return parts;
}

inline std::string agent_ref(uint64_t generation) {
    return "c" + std::to_string(generation);
}

inline std::optional<uint64_t> ref_generation(std::string_view text) {
    if (text.size() < 2 || text.front() != 'c' ||
        !std::ranges::all_of(text.substr(1), [](char ch) { return ch >= '0' && ch <= '9'; })) {
        return std::nullopt;
    }
    uint64_t generation = 0;
    const auto result = std::from_chars(text.data() + 1, text.data() + text.size(), generation);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        agent_ref(generation) != text) {
        return std::nullopt;
    }
    return generation;
}

inline std::optional<Literal> numeric_literal(const Json& json, CodecId codec) {
    switch (codec) {
    case CodecId::I32:
        if (const auto value = json.number<int32_t>()) return Literal{codec, uint32_t(*value), {}};
        break;
    case CodecId::U32:
    case CodecId::EnumTag32:
        if (const auto value = json.number<uint32_t>()) return Literal{codec, *value, {}};
        break;
    case CodecId::F32: {
        const auto* number = std::get_if<Json::Number>(&json.value);
        if (!number) break;
        if (const auto value = parse_floating<float>(number->text)) {
            return Literal{codec, std::bit_cast<uint32_t>(*value), {}};
        }
        break;
    }
    case CodecId::F64: {
        const auto* number = std::get_if<Json::Number>(&json.value);
        if (!number) break;
        if (const auto value = parse_floating<double>(number->text)) {
            return Literal{codec, std::bit_cast<uint64_t>(*value), {}};
        }
        break;
    }
    default: break;
    }
    return std::nullopt;
}

inline std::optional<Literal> codec_value(const Json& json, CodecId codec) {
    if (codec == CodecId::Bool) {
        if (const auto* value = std::get_if<bool>(&json.value)) {
            return Literal{codec, *value ? 1u : 0u, {}};
        }
        return std::nullopt;
    }
    if (codec == CodecId::GermanString24) {
        if (const auto* value = std::get_if<std::string>(&json.value)) {
            return Literal{codec, 0, *value};
        }
        return std::nullopt;
    }
    if (codec == CodecId::I64 || codec == CodecId::U64) {
        const auto* text = std::get_if<std::string>(&json.value);
        if (!text) return std::nullopt;
        if (codec == CodecId::I64) {
            int64_t value = 0;
            const auto result = std::from_chars(text->data(), text->data() + text->size(), value);
            if (result.ec != std::errc{} || result.ptr != text->data() + text->size() ||
                std::to_string(value) != *text) {
                return std::nullopt;
            }
            return Literal{codec, uint64_t(value), {}};
        }
        uint64_t value = 0;
        const auto result = std::from_chars(text->data(), text->data() + text->size(), value);
        if (result.ec != std::errc{} || result.ptr != text->data() + text->size() ||
            std::to_string(value) != *text) {
            return std::nullopt;
        }
        return Literal{codec, value, {}};
    }
    return numeric_literal(json, codec);
}

inline std::optional<long double> numeric_value(const Literal& value) {
    switch (value.codec_id) {
    case CodecId::I32: return std::bit_cast<int32_t>(uint32_t(value.bits));
    case CodecId::I64: return std::bit_cast<int64_t>(value.bits);
    case CodecId::U32:
    case CodecId::EnumTag32: return uint32_t(value.bits);
    case CodecId::U64: return value.bits;
    case CodecId::F32: return std::bit_cast<float>(uint32_t(value.bits));
    case CodecId::F64: return std::bit_cast<double>(value.bits);
    default: return std::nullopt;
    }
}

inline bool floating_matches_integer(double value, int64_t option) {
    constexpr double lowest = -0x1p63;
    constexpr double limit = 0x1p63;
    return std::isfinite(value) && value >= lowest && value < limit &&
        std::trunc(value) == value && static_cast<int64_t>(value) == option;
}

inline bool integer_matches(int64_t option, const Literal& value) {
    switch (value.codec_id) {
    case CodecId::I32:
        return std::bit_cast<int32_t>(uint32_t(value.bits)) == option;
    case CodecId::I64:
        return std::bit_cast<int64_t>(value.bits) == option;
    case CodecId::U32:
    case CodecId::EnumTag32:
        return option >= 0 && uint64_t(option) == uint32_t(value.bits);
    case CodecId::U64:
        return option >= 0 && uint64_t(option) == value.bits;
    case CodecId::F32:
        return floating_matches_integer(
            std::bit_cast<float>(uint32_t(value.bits)), option);
    case CodecId::F64:
        return floating_matches_integer(std::bit_cast<double>(value.bits), option);
    default:
        return false;
    }
}

inline bool item_matches(const AgentItem& item, const Literal& value) {
    return std::visit([&](const auto& option) {
        using T = std::decay_t<decltype(option)>;
        if constexpr (std::is_same_v<T, std::string>) {
            return value.codec_id == CodecId::GermanString24 && value.text == option;
        } else if constexpr (std::is_same_v<T, bool>) {
            return value.codec_id == CodecId::Bool && (value.bits != 0) == option;
        } else {
            return integer_matches(option, value);
        }
    }, item.value);
}

inline bool in_domain(const Literal& value, const view_backend::AgentValueDomain& domain) {
    switch (domain.kind) {
    case AgentDomainKind::None:
        return value.codec_id != CodecId::EnumTag32;
    case AgentDomainKind::Bool:
        return value.codec_id == CodecId::Bool;
    case AgentDomainKind::Text:
        return value.codec_id == CodecId::GermanString24;
    case AgentDomainKind::ClosedItems:
        return std::ranges::any_of(domain.items, [&](const auto& item) {
            return item_matches(item, value);
        });
    case AgentDomainKind::Number: {
        const auto numeric = numeric_value(value);
        if (!numeric || value.codec_id == CodecId::EnumTag32) return false;
        const long double min = domain.min, max = domain.max, step = domain.step;
        if (*numeric < min || *numeric > max || step <= 0) return false;
        const long double grid = min + std::round((*numeric - min) / step) * step;
        return std::abs(*numeric - grid) <=
            std::max<long double>(step / 1000000.0L, 1e-9L);
    }
    }
    return false;
}

inline std::optional<CodecId> value_codec(const AgentNodeDescriptor& descriptor) {
    const auto setter = std::ranges::find(descriptor.actions, "set_value", &view_backend::AgentAction::name);
    if (setter != descriptor.actions.end() && setter->args.size() == 1) return setter->args.front();
    if (descriptor.value_domain.kind == AgentDomainKind::Bool) return CodecId::Bool;
    if (descriptor.value_domain.kind == AgentDomainKind::Text) return CodecId::GermanString24;
    return std::nullopt;
}

inline bool value_present(const auto& state) {
    if (!state.value) return false;
    if (state.value->codec_id == CodecId::GermanString24) return !state.value->text.empty();
    return true;
}

inline bool state_is_set(const auto& state) {
    return state.is_set.value_or(value_present(state));
}

struct AgentPolicyState {
    bool hidden = false;
    bool denied = false;
    std::optional<AgentPolicy> mask;
    std::string prompt;

    [[nodiscard]] std::string_view kind() const {
        if (hidden) return "Hidden";
        if (denied) return "Deny";
        if (mask == AgentPolicy::Secret) return "Secret";
        if (mask == AgentPolicy::Redact) return "Redact";
        if (!prompt.empty()) return "Confirm";
        return "Allow";
    }
};

struct AgentFailure {
    std::string code;
    std::optional<size_t> index;
    JsonFields details;
};

template<class Platform>
struct AgentBridge {
    using Host = typename Platform::Host;
    using Options = typename Platform::Options;
    using Handle = typename Platform::Handle;
    using Mount = typename Platform::Mount;
    using State = typename Platform::State;
    using Invocation = typename Platform::Invocation;
    using Decision = typename Platform::Decision;
    using Dispatch = typename Platform::Dispatch;

    struct AgentNode {
        Mount mount;
        Handle handle;
        uint64_t order = 0;
        AgentPolicyState policy;
    };

    static std::vector<std::string> disclosure_path(const AgentNode& node) {
        auto path = node.mount.descriptor.section_chain;
        const auto& label = node.mount.descriptor.label;
        if (path.empty() || path.back() != label) path.push_back(label);
        return path;
    }

    class DisclosureTransaction {
    public:
        struct Opened {
            std::shared_ptr<AgentNode> node;
            std::function<void()> restore;
        };

        ~DisclosureTransaction() { rollback(); }

        void rollback() {
            if (retain) return;
            for (auto& item : opened | std::views::reverse) {
                try {
                    if (item.restore) item.restore();
                } catch (...) {
                }
            }
            opened.clear();
        }

        std::vector<Opened> opened;
        bool retain = false;
    };

    static bool secret_action(std::string_view action) {
        return action == "set_value" || action == "clear";
    }

    static bool supports_action(const AgentNode& node, std::string_view action) {
        if (node.policy.hidden || node.policy.denied) return false;
        if (action.empty()) return true;
        if (node.policy.mask == AgentPolicy::Secret && !secret_action(action)) return false;
        return action == "expect" ||
            std::ranges::find(node.mount.descriptor.actions, action,
                              &view_backend::AgentAction::name) !=
                node.mount.descriptor.actions.end();
    }

    static State read_state(const AgentNode& node) {
        if (!node.mount.read) return {};
        try {
            return node.mount.read();
        } catch (...) {
            return {};
        }
    }

    static std::string row_text(const AgentNode& node) {
        if (!node.mount.row_text) return {};
        try {
            return node.mount.row_text();
        } catch (...) {
            return {};
        }
    }

    static std::string agent_value_json(const AgentNode& node, const State& state) {
        if (node.policy.mask) return json_quote("[redacted]");
        return state.value ? literal_json(*state.value) : "null";
    }

    static std::string agent_entry_json(const AgentNode& node, bool off_page = false) {
        const auto& descriptor = node.mount.descriptor;
        const auto state = read_state(node);
        JsonFields fields{
            {"ref", json_quote(agent_ref(node.handle.generation))},
            {"component", json_quote(descriptor.component_kind)},
            {"label", json_quote(descriptor.label)},
        };
        if (!descriptor.section_chain.empty()) {
            fields.emplace_back("section_chain", array_json(descriptor.section_chain, json_quote));
        }
        fields.emplace_back("policy_kind", json_quote(node.policy.kind()));
        if (node.policy.mask == AgentPolicy::Secret) {
            fields.emplace_back("filled", boolean_json(value_present(state)));
        } else if (node.policy.mask == AgentPolicy::Redact) {
            fields.emplace_back("is_set", boolean_json(state_is_set(state)));
        }
        if (!node.policy.prompt.empty()) {
            fields.emplace_back("confirmation_prompt", json_quote(node.policy.prompt));
        }
        if (node.mount.output_mask) {
            const auto mask = *node.mount.output_mask;
            if (mask == AgentPolicy::Secret) fields.emplace_back("output_mask", json_quote("Secret"));
            if (mask == AgentPolicy::Redact) fields.emplace_back("output_mask", json_quote("Redact"));
        }
        if (state.value) fields.emplace_back("value", agent_value_json(node, state));
        if (state.is_open) fields.emplace_back("is_open", boolean_json(*state.is_open));
        if (state.error) {
            fields.emplace_back("error", node.policy.mask ? json_quote("[redacted]")
                                                         : json_quote(*state.error));
        }
        if (descriptor.value_domain.kind == AgentDomainKind::ClosedItems) {
            fields.emplace_back("items", array_json(descriptor.value_domain.items, item_json));
        }
        std::vector<std::string> actions;
        for (const auto& action : descriptor.actions) {
            if (supports_action(node, action.name)) actions.push_back(action.name);
        }
        fields.emplace_back("actions", array_json(actions, json_quote));
        if (off_page) fields.emplace_back("off_page", "true");
        return object_json(fields);
    }

    static bool query_text_matches(const AgentNode& node, std::string_view text) {
        if (text.empty()) return true;
        if (whole_word_contains(node.mount.descriptor.label, text)) return true;
        if (whole_word_contains(row_text(node), text)) return true;
        return std::ranges::any_of(node.mount.descriptor.value_domain.items, [&](const auto& item) {
            return whole_word_contains(item.label, text);
        });
    }

    bool actions_available() const {
        if constexpr (requires { Platform::actions_available(host); }) {
            return Platform::actions_available(host);
        }
        return true;
    }

    struct Resolved {
        std::shared_ptr<AgentNode> node;
        std::string code;
        std::vector<std::shared_ptr<AgentNode>> candidates;
    };

    Host* host = nullptr;
    Options options;
    std::unordered_map<uint32_t, std::shared_ptr<AgentNode>> nodes;
    std::unordered_map<uint64_t, uint32_t> live_generations;
    std::vector<uint32_t> free_indices;
    uint32_t next_idx = 1;
    uint64_t next_generation = 1;
    uint64_t next_order = 1;
    uint64_t next_turn = 0;

    [[nodiscard]] bool is_live(Handle handle) const {
        const auto found = nodes.find(handle.idx);
        return found != nodes.end() && found->second->handle == handle &&
               live_generations.contains(handle.generation);
    }

    std::shared_ptr<AgentNode> live_node(Handle handle) const {
        if (!is_live(handle)) return {};
        return nodes.at(handle.idx);
    }

    AgentPolicyState policy_for(const Mount& mount) {
        AgentPolicyState policy;
        if (mount.parent) {
            if (const auto parent = live_node(*mount.parent)) policy = parent->policy;
        }
        const auto& descriptor = mount.descriptor;
        const auto declared = descriptor.policy_kind.value_or(
            descriptor.origin == view_backend::AgentValueOrigin::Sensitive
                ? AgentPolicy::Secret : AgentPolicy::Allow);
        if (declared == AgentPolicy::Hidden) policy.hidden = true;
        else if (declared == AgentPolicy::Deny) policy.denied = true;
        else if (declared == AgentPolicy::Secret) policy.mask = AgentPolicy::Secret;
        else if (declared == AgentPolicy::Redact && policy.mask != AgentPolicy::Secret) {
            policy.mask = AgentPolicy::Redact;
        }
        if (mount.output_mask == AgentPolicy::Secret) {
            policy.mask = AgentPolicy::Secret;
        } else if (mount.output_mask == AgentPolicy::Redact &&
                   policy.mask != AgentPolicy::Secret) {
            policy.mask = AgentPolicy::Redact;
        }
        if (!descriptor.confirmation_prompt.empty()) {
            if (policy.prompt.empty() || descriptor.confirmation_prompt == policy.prompt ||
                descriptor.confirmation_prompt.starts_with(policy.prompt + "; ")) {
                policy.prompt = descriptor.confirmation_prompt;
            } else {
                policy.prompt += "; " + descriptor.confirmation_prompt;
            }
        } else if (declared == AgentPolicy::Confirm && policy.prompt.empty()) {
            policy.prompt = "Confirm agent action";
        }
        return policy;
    }

    Handle mount(Mount binding) {
        if (binding.descriptor.origin == view_backend::AgentValueOrigin::Sensitive &&
            binding.descriptor.policy_kind == AgentPolicy::Allow) {
            throw std::invalid_argument("E_UI_SENSITIVE_EXPOSED");
        }
        if (binding.parent && !live_node(*binding.parent)) {
            throw std::invalid_argument("stale agent parent");
        }
        const auto policy = policy_for(binding);
        const uint32_t idx = free_indices.empty() ? next_idx++ : free_indices.back();
        if (!free_indices.empty()) free_indices.pop_back();
        const Handle handle{idx, next_generation++};
        auto node = std::make_shared<AgentNode>(
            AgentNode{std::move(binding), handle, next_order++, policy});
        nodes.emplace(idx, std::move(node));
        live_generations.emplace(handle.generation, idx);
        return handle;
    }

    bool unmount(Handle handle) {
        if (!is_live(handle)) return false;
        std::vector<Handle> retired;
        for (const auto& [_, node] : nodes) {
            if (node->handle == handle || descendant_of(*node, handle)) {
                retired.push_back(node->handle);
            }
        }
        for (const auto current : retired) {
            nodes.erase(current.idx);
            live_generations.erase(current.generation);
            free_indices.push_back(current.idx);
        }
        return true;
    }

    std::vector<std::shared_ptr<AgentNode>> ordered_nodes() const {
        std::vector<std::shared_ptr<AgentNode>> result;
        result.reserve(nodes.size());
        for (const auto& [_, node] : nodes) result.push_back(node);
        std::ranges::sort(result, {}, &AgentNode::order);
        return result;
    }

    Resolved semantic(std::string_view address, std::string_view action) const {
        Resolved result;
        std::vector<std::shared_ptr<AgentNode>> candidates;
        const auto all = ordered_nodes();
        const auto parts = address_parts(address);
        if (parts.empty()) return result;
        if (parts.size() > 1) {
            const auto& label = parts.back();
            const auto& section = parts;
            for (const auto& node : all) {
                if (node->policy.hidden) continue;
                const auto& chain = node->mount.descriptor.section_chain;
                if (chain.size() + 1 != section.size()) continue;
                bool matches = true;
                for (size_t i = 0; i < chain.size(); ++i) {
                    if (!folded_equal(chain[i], section[i])) {
                        matches = false;
                        break;
                    }
                }
                if (matches && folded_equal(node->mount.descriptor.label, label)) {
                    candidates.push_back(node);
                }
            }
        } else {
            const auto label = parts.front();
            for (const auto& node : all) {
                if (!node->policy.hidden && folded_equal(node->mount.descriptor.label, label)) {
                    candidates.push_back(node);
                }
            }
            if (candidates.empty()) {
                for (const auto& node : all) {
                    if (!node->policy.hidden && folded_equal(row_text(*node), label)) {
                        candidates.push_back(node);
                    }
                }
            }
            if (candidates.empty()) {
                for (const auto& node : all) {
                    if (!node->policy.hidden &&
                        folded_equal(node->mount.descriptor.component_kind, label)) {
                        candidates.push_back(node);
                    }
                }
            }
        }
        if (candidates.size() > 1) {
            std::vector<std::shared_ptr<AgentNode>> supported;
            for (const auto& node : candidates) {
                if (supports_action(*node, action)) supported.push_back(node);
            }
            if (!supported.empty()) candidates = std::move(supported);
        }
        if (candidates.empty()) {
            result.code = "target_not_found";
        } else if (candidates.size() > 1) {
            result.code = "ambiguous_target";
            result.candidates = std::move(candidates);
        } else {
            result.node = std::move(candidates.front());
        }
        return result;
    }

    Resolved resolve(const Json& reference, std::string_view action) const {
        if (const auto* address = std::get_if<std::string>(&reference.value)) {
            if (const auto generation = ref_generation(*address)) {
                const auto found = live_generations.find(*generation);
                if (found == live_generations.end()) return {.code = "stale_ref"};
                const auto node = live_node({found->second, *generation});
                if (!node || node->policy.hidden) return {.code = "stale_ref"};
                return {.node = node};
            }
            if (address->starts_with("d:")) return {.code = "stale_ref"};
            if (trim(*address).empty()) return {.code = "target_not_found"};
            return semantic(*address, action);
        }
        if (const auto* object = std::get_if<Json::Object>(&reference.value)) {
            (void)object;
            const auto idx = reference.at("idx").number<uint32_t>();
            const auto generation = reference.at("generation").number<uint64_t>();
            if (!idx || !generation || *generation == 0) return {.code = "stale_ref"};
            const auto node = live_node({*idx, *generation});
            if (!node || node->policy.hidden) return {.code = "stale_ref"};
            return {.node = node};
        }
        return {.code = "stale_ref"};
    }

    bool descendant_of(const AgentNode& node, Handle ancestor) const {
        auto parent = node.mount.parent;
        for (size_t depth = 0; parent && depth < 1024; ++depth) {
            if (*parent == ancestor) return true;
            const auto found = live_node(*parent);
            if (!found) break;
            parent = found->mount.parent;
        }
        return false;
    }

    std::vector<std::shared_ptr<AgentNode>> ancestors(const AgentNode& node) const {
        std::vector<std::shared_ptr<AgentNode>> result;
        auto parent = node.mount.parent;
        for (size_t depth = 0; parent && depth < 1024; ++depth) {
            auto current = live_node(*parent);
            if (!current) break;
            parent = current->mount.parent;
            result.push_back(std::move(current));
        }
        std::ranges::reverse(result);
        return result;
    }

    bool has_closed_disclosure(const AgentNode& node) const {
        return std::ranges::any_of(ancestors(node), [](const auto& parent) {
            return read_state(*parent).is_open == false;
        });
    }

    Decision request_reveal_approval(const AgentNode& node,
                                               const Invocation& invocation) {
        Decision decision = Decision::Deny;
        if (options.confirm) {
            try {
                decision = options.confirm(node.policy.prompt, invocation);
            } catch (...) {
                decision = Decision::Deny;
            }
        } else if (host && Platform::present_prompt(options)) {
            const std::string prompt = node.policy.prompt.empty()
                ? "Allow agent to reveal " + node.mount.descriptor.label + "?"
                : node.policy.prompt;
            host->present_confirmation(prompt);
        }
        return decision;
    }

    std::optional<AgentFailure> reveal_path(
        size_t index,
        const std::vector<std::shared_ptr<AgentNode>>& path,
        const std::shared_ptr<AgentNode>& target,
        DisclosureTransaction& changes,
        uint64_t turn) {
        const bool closed = std::ranges::any_of(path, [](const auto& parent) {
            return read_state(*parent).is_open == false;
        });
        if (!closed) return std::nullopt;

        for (const auto& parent : path) {
            if (!is_live(parent->handle)) {
                return AgentFailure{"target_not_found", index, {}};
            }
            if (read_state(*parent).is_open != false) continue;
            if (parent->policy.denied) {
                return AgentFailure{"policy_denied", index, {}};
            }
            if (!(parent->mount.descriptor.agent_flags & view_backend::FLAG_REVEALS_CHILDREN) ||
                !parent->mount.disclose) {
                return AgentFailure{"target_not_found", index, {}};
            }
            if (changes.opened.size() >= 24) {
                return AgentFailure{"reveal_limit", index, {}};
            }

            Invocation invocation{
                parent->handle, index, "reveal", {}, turn, true};
            const auto decision = request_reveal_approval(*parent, invocation);
            if (decision == Decision::Deny) {
                return AgentFailure{"approval_denied", index, {}};
            }
            if (decision == Decision::Cancel) {
                return AgentFailure{"cancelled", index, {}};
            }
            if (!is_live(parent->handle)) {
                return AgentFailure{"stale_ref", index, {}};
            }
            if (host && host->is_human_editing()) {
                return AgentFailure{"human_editing", index, {}};
            }

            if (!actions_available()) return AgentFailure{"unavailable", index, {}};
            std::function<void()> restore;
            try {
                restore = parent->mount.disclose(invocation);
            } catch (...) {
                return AgentFailure{"validation_failed", index, {}};
            }
            if (!restore) {
                return AgentFailure{"validation_failed", index, {}};
            }
            changes.opened.push_back({parent, std::move(restore)});
            if (!is_live(target->handle)) {
                return AgentFailure{"stale_ref", index, {}};
            }
            if (read_state(*parent).is_open != true) {
                return AgentFailure{"validation_failed", index, {}};
            }
        }
        return std::nullopt;
    }

    std::optional<AgentFailure> reveal_ancestors(size_t index,
                                                 const std::shared_ptr<AgentNode>& target,
                                                 DisclosureTransaction& changes,
                                                 uint64_t turn) {
        return reveal_path(index, ancestors(*target), target, changes, turn);
    }

    std::optional<AgentFailure> reveal_container(size_t index,
                                                 const std::shared_ptr<AgentNode>& container,
                                                 DisclosureTransaction& changes,
                                                 uint64_t turn) {
        auto path = ancestors(*container);
        path.push_back(container);
        return reveal_path(index, path, container, changes, turn);
    }

    std::string values_json(const std::map<uint64_t, std::string>& values) const {
        JsonFields fields;
        for (const auto& [generation, value] : values) {
            const auto found = live_generations.find(generation);
            if (found == live_generations.end()) continue;
            fields.emplace_back(agent_ref(generation), value);
        }
        return object_json(fields);
    }

    std::string receipt(uint64_t turn, const std::vector<std::string>& steps,
                        const std::map<uint64_t, std::string>& values,
                        const std::optional<AgentFailure>& failure = std::nullopt,
                        const std::vector<std::string>& reveals = {}) const {
        JsonFields fields{
            {"turn_id", std::to_string(turn)},
            {"ok", boolean_json(!failure)},
            {"steps", "[" + [&] {
                std::string joined;
                for (const auto& step : steps) {
                    if (!joined.empty()) joined += ',';
                    joined += step;
                }
                return joined;
            }() + "]"},
            {"reveals", array_json(reveals, [](const std::string& reveal) {
                return reveal;
            })},
            {"values", values_json(values)},
        };
        if (failure) {
            JsonFields failed{
                {"index", failure->index ? std::to_string(*failure->index) : "null"},
                {"code", json_quote(failure->code)},
            };
            failed.insert(failed.end(), failure->details.begin(), failure->details.end());
            fields.emplace_back("failed_step", object_json(failed));
        }
        return object_json(fields);
    }

    std::string step_json(size_t index, const AgentNode& node,
                          std::string_view action, bool committed) const {
        return object_json({
            {"index", std::to_string(index)},
            {"ref", json_quote(agent_ref(node.handle.generation))},
            {"action", json_quote(action)},
            {"committed", boolean_json(committed)},
        });
    }

    void record_value(std::map<uint64_t, std::string>& values, const AgentNode& node) const {
        if (node.policy.mask) {
            values[node.handle.generation] = json_quote("[redacted]");
            return;
        }
        const auto state = read_state(node);
        if (state.value) values[node.handle.generation] = literal_json(*state.value);
    }

    std::string snapshot() {
        const auto ordered = ordered_nodes();
        std::vector<std::string> entries;
        size_t omitted = 0;
        for (const auto& node : ordered) {
            if (node->policy.hidden) continue;
            if (entries.size() < 100) entries.push_back(agent_entry_json(*node));
            else ++omitted;
        }
        if (omitted) {
            entries.push_back(object_json({
                {"ref", json_quote("more")},
                {"component", json_quote("more")},
                {"more", std::to_string(omitted)},
            }));
        }
        return "[" + [&] {
            std::string joined;
            for (const auto& entry : entries) {
                if (!joined.empty()) joined += ',';
                joined += entry;
            }
            return joined;
        }() + "]";
    }

    static std::string query_failure(std::string_view code) {
        return object_json({{"ok", "false"}, {"code", json_quote(code)}});
    }

    std::string query(std::string_view request) {
        Json json;
        try {
            json = common::JsonReader(request).read();
        } catch (...) {
            return query_failure("invalid_structure");
        }
        if (!std::holds_alternative<Json::Object>(json.value)) {
            return query_failure("invalid_structure");
        }
        const auto text = json.at("text");
        if (!std::holds_alternative<std::monostate>(text.value) &&
            !std::holds_alternative<std::string>(text.value)) {
            return query_failure("invalid_structure");
        }
        size_t from = 0;
        if (!std::holds_alternative<std::monostate>(json.at("from").value)) {
            const auto value = json.at("from").number<size_t>();
            if (!value) return query_failure("invalid_structure");
            from = *value;
        }
        bool include_closed = false;
        if (!std::holds_alternative<std::monostate>(json.at("closed").value)) {
            const auto* value = std::get_if<bool>(&json.at("closed").value);
            if (!value) return query_failure("invalid_structure");
            include_closed = *value;
        }
        std::shared_ptr<AgentNode> within_node;
        if (!std::holds_alternative<std::monostate>(json.at("within").value)) {
            const auto resolved = resolve(json.at("within"), "");
            if (!resolved.node) return query_failure(resolved.code.empty() ? "target_not_found" : resolved.code);
            if (resolved.node->policy.hidden) return query_failure("stale_ref");
            within_node = resolved.node;
        }
        const std::string query_text = text.text();
        const std::string kind = json.at("kind").text();
        const auto in_scope = [&](const AgentNode& node) {
            return !within_node || descendant_of(node, within_node->handle);
        };
        const auto query_match = [&](const AgentNode& node) {
            if (node.policy.hidden || !in_scope(node)) return false;
            if (!kind.empty() &&
                !folded_equal(node.mount.descriptor.component_kind, kind)) {
                return false;
            }
            return query_text.empty() || query_text_matches(node, query_text);
        };

        struct QueryEntry {
            Handle handle;
            std::string json;
        };
        std::vector<QueryEntry> matches;
        std::unordered_set<uint64_t> seen;
        for (const auto& node : ordered_nodes()) {
            if (has_closed_disclosure(*node) || !query_match(*node) ||
                !is_live(node->handle)) {
                continue;
            }
            seen.insert(node->handle.generation);
            matches.push_back({node->handle, agent_entry_json(*node, matches.size() >= 50)});
        }

        if (include_closed) {
            std::vector<std::shared_ptr<AgentNode>> containers;
            for (const auto& node : ordered_nodes()) {
                if (node->policy.hidden ||
                    !(node->mount.descriptor.agent_flags & view_backend::FLAG_REVEALS_CHILDREN)) {
                    continue;
                }
                if (within_node && node->handle != within_node->handle &&
                    !descendant_of(*node, within_node->handle) &&
                    !descendant_of(*within_node, node->handle)) {
                    continue;
                }
                if (read_state(*node).is_open == false) containers.push_back(node);
            }

            DisclosureTransaction disclosures;
            for (const auto& container : containers) {
                if (disclosures.opened.size() >= 24) break;
                if (!is_live(container->handle) ||
                    read_state(*container).is_open != false) {
                    continue;
                }
                if (const auto failure = reveal_container(
                        disclosures.opened.size(), container, disclosures, next_turn)) {
                    return query_failure(failure->code);
                }

                size_t sampled = 0;
                for (const auto& child : ordered_nodes()) {
                    if (sampled == 3) break;
                    if (!is_live(child->handle) || child == container ||
                        !descendant_of(*child, container->handle) ||
                        has_closed_disclosure(*child) || !query_match(*child)) {
                        continue;
                    }
                    const auto path = ancestors(*child);
                    const auto reversed = path | std::views::reverse;
                    const auto nearest = std::ranges::find_if(
                        reversed, [&](const auto& parent) {
                            return std::ranges::find(containers, parent) != containers.end();
                        });
                    if (nearest == reversed.end() ||
                        *nearest != container ||
                        !is_live(child->handle) ||
                        !seen.insert(child->handle.generation).second) {
                        continue;
                    }
                    matches.push_back({
                        child->handle,
                        agent_entry_json(*child, matches.size() >= 50),
                    });
                    ++sampled;
                }
            }
            disclosures.rollback();
        }

        std::erase_if(matches, [&](const auto& entry) {
            return !is_live(entry.handle);
        });
        constexpr size_t limit = 50;
        std::vector<std::string> entries;
        for (size_t i = from; i < matches.size() && entries.size() < limit; ++i) {
            entries.push_back(std::move(matches[i].json));
        }
        JsonFields fields{{"entries", "[" + [&] {
            std::string joined;
            for (const auto& entry : entries) {
                if (!joined.empty()) joined += ',';
                joined += entry;
            }
            return joined;
        }() + "]"}};
        if (from + entries.size() < matches.size()) {
            fields.emplace_back("from", std::to_string(from + entries.size()));
        }
        return object_json(fields);
    }

    std::string act(std::string_view request) {
        const uint64_t turn = ++next_turn;
        if (!actions_available()) return receipt(turn, {}, {}, AgentFailure{"unavailable", {}, {}});
        Json json;
        try {
            json = common::JsonReader(request).read();
        } catch (...) {
            return receipt(turn, {}, {}, AgentFailure{
                .code = "invalid_structure",
                .index = std::nullopt,
            });
        }
        const auto* steps = std::get_if<Json::Array>(&json.at("steps").value);
        if (!std::holds_alternative<Json::Object>(json.value) || !steps) {
            return receipt(turn, {}, {}, AgentFailure{
                .code = "invalid_structure",
                .index = std::nullopt,
            });
        }

        struct Prepared {
            std::shared_ptr<AgentNode> node;
            std::string action;
            bool expects = false;
            std::vector<Literal> args;
        };

        std::vector<Prepared> prepared;
        prepared.reserve(steps->size());
        for (size_t index = 0; index < steps->size(); ++index) {
            const auto& step = (*steps)[index];
            if (!std::holds_alternative<Json::Object>(step.value)) {
                return receipt(turn, {}, {}, AgentFailure{"invalid_structure", index, {}});
            }
            const auto action = step.at("action").text();
            const auto* raw_args = std::get_if<Json::Array>(&step.at("args").value);
            const auto reference = step.at("ref");
            if (action.empty() || !raw_args ||
                !(std::holds_alternative<std::string>(reference.value) ||
                  std::holds_alternative<Json::Object>(reference.value))) {
                return receipt(turn, {}, {}, AgentFailure{"invalid_structure", index, {}});
            }
            auto resolved = resolve(reference, action);
            if (!resolved.node) {
                AgentFailure failure{resolved.code, index, {}};
                if (!resolved.candidates.empty()) {
                    failure.details.emplace_back("candidates", array_json(
                        resolved.candidates, [](const auto& node) {
                            return object_json({
                                {"ref", json_quote(agent_ref(node->handle.generation))},
                                {"label", json_quote(node->mount.descriptor.label)},
                                {"row", json_quote(row_text(*node))},
                            });
                        }));
                }
                return receipt(turn, {}, {}, failure);
            }
            const auto& node = resolved.node;
            if (node->policy.hidden) {
                return receipt(turn, {}, {}, AgentFailure{"target_not_found", index, {}});
            }

            Prepared current{node, action, action == "expect", {}};
            if (node->policy.denied ||
                (node->policy.mask == AgentPolicy::Secret &&
                 (current.expects || !secret_action(action)))) {
                return receipt(turn, {}, {}, AgentFailure{"policy_denied", index, {}});
            }

            const auto invalid = [&](std::optional<CodecId> codec,
                                     const view_backend::AgentValueDomain* domain) {
                JsonFields details;
                if (codec) {
                    details.emplace_back("expected_args", array_json(
                        std::span<const CodecId>(&*codec, 1),
                        [](CodecId value) {
                            return std::to_string(static_cast<uint16_t>(value));
                        }));
                }
                if (domain && domain->kind == AgentDomainKind::ClosedItems) {
                    details.emplace_back("allowed_values", array_json(
                        domain->items, item_json));
                }
                return receipt(turn, {}, {},
                               AgentFailure{"invalid_structure", index, std::move(details)});
            };

            if (current.expects) {
                if (node->policy.mask == AgentPolicy::Redact) {
                    if (raw_args->size() != 1 ||
                        !std::holds_alternative<std::string>((*raw_args)[0].value)) {
                        return invalid(CodecId::GermanString24, nullptr);
                    }
                    current.args.push_back(Literal{
                        CodecId::GermanString24, 0, (*raw_args)[0].text()});
                } else {
                    const auto codec = value_codec(node->mount.descriptor);
                    if (!codec || raw_args->size() != 1) return invalid(codec, nullptr);
                    auto value = codec_value((*raw_args)[0], *codec);
                    if (!value) return invalid(codec, nullptr);
                    current.args.push_back(std::move(*value));
                }
            } else {
                const auto& actions = node->mount.descriptor.actions;
                const auto action_it = std::ranges::find(actions, action,
                                                         &view_backend::AgentAction::name);
                if (action_it == actions.end()) {
                    return receipt(turn, {}, {},
                                   AgentFailure{"invalid_structure", index, {}});
                }
                if (raw_args->size() != action_it->args.size()) {
                    return receipt(turn, {}, {}, AgentFailure{
                        .code = "invalid_structure",
                        .index = index,
                        .details = {{"expected_args", array_json(
                            action_it->args, [](CodecId codec) {
                                return std::to_string(static_cast<uint16_t>(codec));
                            })}},
                    });
                }
                for (size_t arg = 0; arg < raw_args->size(); ++arg) {
                    auto value = codec_value((*raw_args)[arg], action_it->args[arg]);
                    if (!value) {
                        JsonFields details{{"expected_args", array_json(
                            action_it->args, [](CodecId codec) {
                                return std::to_string(static_cast<uint16_t>(codec));
                            })}};
                        return receipt(turn, {}, {},
                                       AgentFailure{"invalid_structure", index, std::move(details)});
                    }
                    if (arg == 0 && action_it->args.size() == 1 &&
                        node->mount.descriptor.value_domain.kind != AgentDomainKind::None &&
                        !in_domain(*value, node->mount.descriptor.value_domain)) {
                        JsonFields details;
                        if (node->mount.descriptor.value_domain.kind ==
                            AgentDomainKind::ClosedItems) {
                            details.emplace_back("allowed_values", array_json(
                                node->mount.descriptor.value_domain.items, item_json));
                        } else if (node->mount.descriptor.value_domain.kind ==
                                   AgentDomainKind::Number) {
                            const auto& domain = node->mount.descriptor.value_domain;
                            details.emplace_back("expected_range", object_json({
                                {"min", number_json(domain.min)},
                                {"max", number_json(domain.max)},
                                {"step", number_json(domain.step)},
                            }));
                        }
                        return receipt(turn, {}, {},
                                       AgentFailure{"invalid_structure", index, std::move(details)});
                    }
                    current.args.push_back(std::move(*value));
                }
            }
            prepared.push_back(std::move(current));
        }

        std::vector<std::string> step_entries;
        std::map<uint64_t, std::string> values;
        std::vector<std::string> reveal_entries;
        const auto fail = [&](size_t index, std::string code, JsonFields details = {}) {
            return receipt(turn, step_entries, values,
                           AgentFailure{std::move(code), index, std::move(details)},
                           reveal_entries);
        };

        for (size_t index = 0; index < prepared.size(); ++index) {
            const auto& step = prepared[index];
            if (!actions_available()) return fail(index, "unavailable");
            if (!is_live(step.node->handle)) return fail(index, "stale_ref");
            if (step.node->policy.hidden) return fail(index, "target_not_found");
            if (step.node->policy.denied) return fail(index, "policy_denied");
            if (step.node->policy.mask == AgentPolicy::Secret && step.expects) {
                return fail(index, "policy_denied");
            }
            if (!step.expects && host && host->is_human_editing()) {
                return fail(index, "human_editing");
            }

            if (step.expects && !step.node->policy.prompt.empty()) {
                Invocation invocation{
                    step.node->handle, index, step.action, step.args, turn, false};
                bool authorized = false;
                if (options.authorize_expect) {
                    try {
                        authorized = options.authorize_expect(invocation);
                    } catch (...) {
                        authorized = false;
                    }
                }
                if (!authorized) return fail(index, "policy_denied");
            }

            if (step.expects) {
                const auto state = read_state(*step.node);
                if (step.node->policy.mask == AgentPolicy::Redact) {
                    if (step.args.empty()) return fail(index, "invalid_structure");
                    const auto& predicate = step.args.front().text;
                    bool matched = false;
                    if (predicate == "is_set") matched = state_is_set(state);
                    else if (predicate == "is_open") matched = state.is_open.value_or(false);
                    else return fail(index, "policy_denied");
                    if (!matched) return fail(index, "expect_failed");
                } else {
                    if (!state.value || step.args.empty() ||
                        !(*state.value == step.args.front())) {
                        return fail(index, "expect_failed");
                    }
                }
                step_entries.push_back(step_json(index, *step.node, step.action, false));
                record_value(values, *step.node);
                continue;
            }

            DisclosureTransaction disclosures;
            if (const auto failure =
                    reveal_ancestors(index, step.node, disclosures, turn)) {
                return fail(index, failure->code, failure->details);
            }

            const auto before = read_state(*step.node);
            if (!step.node->policy.prompt.empty()) {
                Invocation invocation{
                    step.node->handle, index, step.action, step.args, turn, false};
                Decision decision = Decision::Deny;
                if (options.confirm) {
                    try {
                        decision = options.confirm(step.node->policy.prompt, invocation);
                    } catch (...) {
                        decision = Decision::Deny;
                    }
                } else if (host && Platform::present_prompt(options)) {
                    host->present_confirmation(step.node->policy.prompt);
                }
                if (decision == Decision::Deny) return fail(index, "approval_denied");
                if (decision == Decision::Cancel) return fail(index, "cancelled");
                if (!is_live(step.node->handle)) return fail(index, "stale_ref");
                if (host && host->is_human_editing()) return fail(index, "human_editing");
                if (read_state(*step.node).version != before.version) {
                    return fail(index, "validation_failed");
                }
            }

            if (!is_live(step.node->handle)) return fail(index, "stale_ref");
            if (has_closed_disclosure(*step.node)) {
                return fail(index, "validation_failed");
            }
            if (!step.node->mount.dispatch) return fail(index, "validation_failed");
            Invocation invocation{
                step.node->handle, index, step.action, step.args, turn, false};
            if (!actions_available()) return fail(index, "unavailable");
            if (host && host->is_human_editing()) return fail(index, "human_editing");
            if (!is_live(step.node->handle)) return fail(index, "stale_ref");
            Dispatch outcome;
            try {
                outcome = step.node->mount.dispatch(invocation);
            } catch (const std::exception& error) {
                return fail(index, "validation_failed",
                            {{"diagnostic", json_quote(step.node->policy.mask
                                ? std::string("[redacted]") : std::string(error.what()))}});
            } catch (...) {
                return fail(index, "validation_failed");
            }
            const bool committed = outcome.committed || !outcome.error.has_value();
            if (committed) {
                step_entries.push_back(step_json(index, *step.node, step.action, true));
            }
            if (outcome.error) {
                return fail(index, "validation_failed",
                            {{"diagnostic", json_quote(step.node->policy.mask
                                ? std::string("[redacted]") : *outcome.error)}});
            }
            record_value(values, *step.node);
            disclosures.retain = true;
            for (const auto& opened : disclosures.opened) {
                if (!is_live(opened.node->handle) ||
                    read_state(*opened.node).is_open != true) continue;
                reveal_entries.push_back(object_json({
                    {"index", std::to_string(index)},
                    {"section_chain", array_json(disclosure_path(*opened.node), json_quote)},
                }));
            }
        }
        return receipt(turn, step_entries, values, std::nullopt, reveal_entries);
    }
};

} // namespace kova::ui_host::apple_common

#undef KOVA_APPLE_LEGACY_CHARCONV
