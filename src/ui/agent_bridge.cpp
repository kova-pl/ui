#include "kova/ui/agent_bridge.hpp"

#include "kova/common/json.hpp"
#include "kova/obs/agent_stream.hpp"

#include <unicode/brkiter.h>
#include <unicode/normalizer2.h>
#include <unicode/uchar.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <thread>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <ranges>
#include <stdexcept>

namespace kova::ui {
namespace {

using namespace view_backend;
using enum AgentPolicy;
using obs::json_quote;
using common::Json;
using Fields = std::vector<std::pair<std::string, std::string>>;

constexpr std::string_view redaction = "[redacted]";
constexpr std::string_view state_read_failure = "state read failed";
constexpr size_t snapshot_limit = 100;
constexpr size_t reveal_limit = 24;
constexpr size_t probe_sample_limit = 3;

std::string array_json(auto&& items, auto encode) {
    std::string out = "[";
    for (const auto& item : items) {
        if (out.size() > 1) out += ',';
        out += std::invoke(encode, item);
    }
    return out + ']';
}

std::string object_json(const Fields& fields) {
    std::string out = "{";
    for (const auto& [key, value] : fields) {
        if (out.size() > 1) out += ',';
        out += json_quote(key) + ':' + value;
    }
    return out + '}';
}

const char* boolean(bool value) { return value ? "true" : "false"; }

std::string float_json(auto value) {
    char digits[64];
    if (!std::isfinite(value)) return "null";
    const auto result = std::to_chars(digits, digits + sizeof(digits), value);
    return result.ec == std::errc{} ? std::string(digits, result.ptr) : "null";
}

std::string value_json(const std::optional<Literal>& value) {
    if (!value) return "null";
    switch (value->codec_id) {
        case CodecId::Bool: return boolean(value->bits != 0);
        case CodecId::I32: return std::to_string(std::bit_cast<int32_t>(uint32_t(value->bits)));
        case CodecId::I64: return json_quote(std::to_string(std::bit_cast<int64_t>(value->bits)));
        case CodecId::U32:
        case CodecId::EnumTag32: return std::to_string(uint32_t(value->bits));
        case CodecId::U64: return json_quote(std::to_string(value->bits));
        case CodecId::F32: return float_json(std::bit_cast<float>(uint32_t(value->bits)));
        case CodecId::F64: return float_json(std::bit_cast<double>(value->bits));
        case CodecId::GermanString24: return json_quote(value->text);
        case CodecId::SignalHandle8: return "null";
    }
    return "null";
}

std::string item_value_json(const AgentItem& item) {
    return std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) return json_quote(value);
        else if constexpr (std::is_same_v<T, bool>) return boolean(value);
        else return std::to_string(value);
    }, item.value);
}

bool is_pure_ascii(std::string_view s) noexcept {
    size_t i = 0;
    const size_t n = s.size();
    const auto* ptr = reinterpret_cast<const unsigned char*>(s.data());
    for (; i + 8 <= n; i += 8) {
        uint64_t word = 0;
        std::memcpy(&word, ptr + i, 8);
        if (word & 0x8080808080808080ull) return false;
    }
    for (; i < n; ++i) {
        if (ptr[i] & 0x80u) return false;
    }
    return true;
}

constexpr char ascii_lower(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
}

constexpr bool is_ascii_alpha(unsigned char c) noexcept {
    const unsigned char lower = static_cast<unsigned char>(c | 0x20u);
    return lower >= 'a' && lower <= 'z';
}

constexpr bool is_ascii_digit(unsigned char c) noexcept {
    return c >= '0' && c <= '9';
}

constexpr bool is_ascii_newline(unsigned char c) noexcept {
    return c >= '\n' && c <= '\r';
}

constexpr bool is_ascii_mid_letter_q(unsigned char c) noexcept {
    return c == ':' || c == '.' || c == '\'';
}

constexpr bool is_ascii_mid_num_q(unsigned char c) noexcept {
    return c == ',' || c == ';' || c == '.' || c == '\'';
}

// Exact UAX #29 Root-locale word boundary predicate for pure ASCII strings (0x00..0x7F).
bool is_ascii_word_boundary(std::string_view s, size_t pos) noexcept {
    if (pos == 0 || pos >= s.size()) return true; // WB1, WB2
    const auto l = static_cast<unsigned char>(s[pos - 1]);
    const auto r = static_cast<unsigned char>(s[pos]);
    if (l == '\r' && r == '\n') return false; // WB3
    if (is_ascii_newline(l) || is_ascii_newline(r)) return true; // WB3a, WB3b
    if (l == ' ' && r == ' ') return false; // WB3d
    const bool l_alpha = is_ascii_alpha(l), r_alpha = is_ascii_alpha(r);
    if (l_alpha && r_alpha) return false; // WB5
    if (l_alpha && is_ascii_mid_letter_q(r) && pos + 1 < s.size() &&
        is_ascii_alpha(static_cast<unsigned char>(s[pos + 1]))) return false; // WB6
    if (pos >= 2 && is_ascii_alpha(static_cast<unsigned char>(s[pos - 2])) &&
        is_ascii_mid_letter_q(l) && r_alpha) return false; // WB7
    const bool l_digit = is_ascii_digit(l), r_digit = is_ascii_digit(r);
    if (l_digit && r_digit) return false; // WB8
    if ((l_alpha && r_digit) || (l_digit && r_alpha)) return false; // WB9, WB10
    if (pos >= 2 && is_ascii_digit(static_cast<unsigned char>(s[pos - 2])) &&
        is_ascii_mid_num_q(l) && r_digit) return false; // WB11
    if (l_digit && is_ascii_mid_num_q(r) && pos + 1 < s.size() &&
        is_ascii_digit(static_cast<unsigned char>(s[pos + 1]))) return false; // WB12
    if ((l_alpha || l_digit || l == '_') && r == '_') return false; // WB13a
    if (l == '_' && (r_alpha || r_digit)) return false; // WB13b
    return true; // WB999
}

icu::UnicodeString fold(std::string_view text) {
    UErrorCode status = U_ZERO_ERROR;
    const auto* normalizer = icu::Normalizer2::getNFDInstance(status);
    if (U_FAILURE(status)) throw std::runtime_error("Unicode normalization unavailable");
    auto input = icu::UnicodeString::fromUTF8(text);
    icu::UnicodeString decomposed;
    normalizer->normalize(input.foldCase(), decomposed, status);
    if (U_FAILURE(status)) throw std::runtime_error("Unicode normalization failed");
    icu::UnicodeString result;
    for (int32_t i = 0; i < decomposed.length();) {
        const auto ch = decomposed.char32At(i);
        const auto type = u_charType(ch);
        if (type != U_NON_SPACING_MARK && type != U_COMBINING_SPACING_MARK && type != U_ENCLOSING_MARK)
            result.append(ch);
        i += U16_LENGTH(ch);
    }
    return result;
}

bool fold_equals(std::string_view a, std::string_view b) {
    if (is_pure_ascii(a) && is_pure_ascii(b)) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (ascii_lower(static_cast<unsigned char>(a[i])) !=
                ascii_lower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    }
    return fold_equals(a, b);
}

class WordMatch {
public:
    explicit WordMatch(std::string_view text) {
        if (text.empty()) {
            empty_ = true;
            return;
        }
        if (is_pure_ascii(text)) {
            ascii_needle_.resize(text.size());
            for (size_t i = 0; i < text.size(); ++i) {
                ascii_needle_[i] = ascii_lower(static_cast<unsigned char>(text[i]));
            }
            has_ascii_needle_ = true;
            return;
        }
        needle_ = fold(text);
        icu_ready_ = true;
        if (needle_.isEmpty()) {
            empty_ = true;
            return;
        }
        init_boundaries();
        bool folded_ascii = true;
        for (int32_t i = 0; i < needle_.length(); ++i) {
            if (needle_.charAt(i) >= 0x80) {
                folded_ascii = false;
                break;
            }
        }
        if (folded_ascii) {
            ascii_needle_.resize(static_cast<size_t>(needle_.length()));
            for (int32_t i = 0; i < needle_.length(); ++i) {
                ascii_needle_[static_cast<size_t>(i)] = static_cast<char>(needle_.charAt(i));
            }
            has_ascii_needle_ = true;
        }
    }

    bool in(std::string_view text) const {
        if (empty_ || text.empty()) return false;
        if (is_pure_ascii(text)) {
            if (!has_ascii_needle_) return false;
            return match_ascii(text);
        }
        if (!icu_ready_) {
            needle_ = icu::UnicodeString::fromUTF8(ascii_needle_);
            init_boundaries();
            icu_ready_ = true;
        }
        const auto haystack = fold(text);
        boundaries_->setText(haystack);
        for (int32_t at = haystack.indexOf(needle_); at >= 0; at = haystack.indexOf(needle_, at + 1)) {
            if (boundaries_->isBoundary(at) && boundaries_->isBoundary(at + needle_.length())) return true;
        }
        return false;
    }

private:
    void init_boundaries() const {
        UErrorCode status = U_ZERO_ERROR;
        boundaries_.reset(icu::BreakIterator::createWordInstance(icu::Locale::getRoot(), status));
        if (U_FAILURE(status)) throw std::runtime_error("Unicode word boundaries unavailable");
    }

    bool match_ascii(std::string_view haystack) const noexcept {
        const size_t m = ascii_needle_.size();
        if (haystack.size() < m) return false;
        const char first = ascii_needle_[0];
        const size_t limit = haystack.size() - m;
        const auto* h_ptr = reinterpret_cast<const unsigned char*>(haystack.data());
        for (size_t pos = 0; pos <= limit; ++pos) {
            if (ascii_lower(h_ptr[pos]) != first) continue;
            bool eq = true;
            for (size_t k = 1; k < m; ++k) {
                if (ascii_lower(h_ptr[pos + k]) != ascii_needle_[k]) {
                    eq = false;
                    break;
                }
            }
            if (eq && is_ascii_word_boundary(haystack, pos) && is_ascii_word_boundary(haystack, pos + m)) {
                return true;
            }
        }
        return false;
    }

    bool empty_ = false;
    bool has_ascii_needle_ = false;
    mutable bool icu_ready_ = false;
    std::string ascii_needle_;
    mutable icu::UnicodeString needle_;
    mutable std::unique_ptr<icu::BreakIterator> boundaries_;
};

std::string ref(AgentHandle handle) { return "c" + std::to_string(handle.generation); }

std::optional<uint64_t> ref_generation(std::string_view text) {
    if (text.size() < 2 || text.front() != 'c' ||
        !std::ranges::all_of(text.substr(1), [](char c) { return c >= '0' && c <= '9'; })) return {};
    uint64_t generation = 0;
    const auto result = std::from_chars(text.data() + 1, text.data() + text.size(), generation);
    if (result.ec != std::errc{} || ref({0, generation}) != text) return 0;
    return generation;
}

struct Policy {
    bool hidden = false;
    bool denied = false;
    std::optional<AgentPolicy> mask;
    std::string prompt;
};

Policy attenuate(Policy parent, const AgentSchemaNode& schema) {
    const auto& d = schema.descriptor;
    parent.hidden |= d.policy_kind == Hidden;
    parent.denied |= d.policy_kind == Deny;
    if (d.policy_kind == Secret || schema.output_mask == Secret) parent.mask = Secret;
    else if (!parent.mask && (d.policy_kind == Redact || schema.output_mask == Redact)) parent.mask = Redact;
    if (!d.confirmation_prompt.empty()) {
        if (parent.prompt.empty() || d.confirmation_prompt == parent.prompt ||
            d.confirmation_prompt.starts_with(parent.prompt + "; ")) {
            parent.prompt = d.confirmation_prompt;
        } else {
            parent.prompt += "; " + d.confirmation_prompt;
        }
    }
    return parent;
}

std::string_view policy_name(const Policy& policy) {
    if (policy.denied) return "Deny";
    if (policy.mask == Secret) return "Secret";
    if (policy.mask == Redact) return "Redact";
    return policy.prompt.empty() ? "Allow" : "Confirm";
}

bool secret_action(std::string_view name) { return name == "set_value" || name == "clear"; }

struct Node {
    AgentHandle handle;
    const AgentSchemaNode& schema;
    AgentMount binding;
    Policy policy;
    struct Gesture {
        ChangeMeta meta;
        std::optional<Literal> initial;
    };
    std::optional<Gesture> gesture;
    std::map<std::string, CommandRegistration, std::less<>> commands;

    const AgentNodeDescriptor& descriptor() const { return schema.descriptor; }
    std::optional<AgentState> try_read() const {
        if (!binding.read) return AgentState{};
        try {
            return binding.read();
        } catch (...) {
            return std::nullopt;
        }
    }
    AgentState read() const {
        if (auto state = try_read()) return std::move(*state);
        return AgentState{.error = std::string(state_read_failure)};
    }
};

using NodePtr = std::shared_ptr<Node>;

struct Resolution {
    std::vector<NodePtr> matches;
    std::string_view code;
};

std::string_view trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == s.npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

std::vector<std::string_view> address_parts(std::string_view text) {
    std::vector<std::string_view> parts;
    for (auto separator = text.find('>'); separator != text.npos; separator = text.find('>')) {
        parts.push_back(trim(text.substr(0, separator)));
        text.remove_prefix(separator + 1);
    }
    parts.push_back(trim(text));
    return parts;
}

bool kind_is(const Node& node, std::string_view kind) {
    return fold_equals(node.descriptor().component_kind, kind);
}

bool supports(const Node& node, std::string_view action) {
    if (action.empty()) return true;
    if (node.policy.denied) return false;
    if (node.policy.mask == Secret && !secret_action(action)) return false;
    const auto& actions = node.descriptor().actions;
    return action == "expect" || std::ranges::find(actions, action, &AgentAction::name) != actions.end();
}

std::vector<std::string> disclosure_path(const Node& node) {
    auto path = node.descriptor().section_chain;
    const auto& label = node.descriptor().label;
    if (path.empty() || path.back() != label) path.push_back(label);
    return path;
}

const AgentAction* declared_action(const Node& node, std::string_view name) {
    const auto& actions = node.descriptor().actions;
    const auto found = std::ranges::find(actions, name, &AgentAction::name);
    return found == actions.end() ? nullptr : &*found;
}

std::optional<CodecId> value_codec(const Node& node) {
    if (node.binding.value_codec) return node.binding.value_codec;
    const auto* setter = declared_action(node, "set_value");
    if (setter && setter->args.size() == 1) return setter->args.front();
    if (node.descriptor().value_domain.kind == AgentDomainKind::Bool) return CodecId::Bool;
    if (node.descriptor().value_domain.kind == AgentDomainKind::Text) return CodecId::GermanString24;
    return {};
}

bool object_shape(const Json& json, std::initializer_list<std::string_view> keys, bool exact = true) {
    if (!json.is_object()) return false;
    const auto object = json.fields();
    if (exact && object.size() != keys.size()) return false;
    for (const auto& [name, _] : object) {
        if (std::ranges::find(keys, name) == keys.end()) return false;
    }
    return true;
}

bool utf8(std::string_view text) {
    if (text.size() > INT32_MAX) return false;
    if (is_pure_ascii(text)) return true;
    for (int32_t offset = 0, end = int32_t(text.size()); offset < end;) {
        UChar32 codepoint;
        U8_NEXT(text.data(), offset, end, codepoint);
        if (codepoint < 0) return false;
    }
    return true;
}

std::optional<AgentAddress> parse_address(const Json& json) {
    if (json.is_string()) {
        const auto text = json.text_view();
        if (!trim(text).empty() && utf8(text)) return AgentAddress{std::string(text)};
    } else if (object_shape(json, {"idx", "generation"})) {
        const auto idx = json.at("idx").number<uint32_t>();
        const auto generation = json.at("generation").number<uint64_t>();
        if (idx && generation) return AgentAddress{AgentHandle{*idx, *generation}};
    }
    return {};
}

template<class T>
std::optional<T> decimal_string(const Json& json) {
    if (!json.is_string()) return {};
    const auto str = json.text_view();
    T value;
    const auto result = std::from_chars(str.data(), str.data() + str.size(), value);
    if (result.ec != std::errc{} || result.ptr != str.data() + str.size() ||
        str != std::to_string(value)) return {};
    return value;
}

std::optional<Literal> codec_value(const Json& json, CodecId codec) {
    switch (codec) {
        case CodecId::Bool:
            if (json.is_bool()) return Literal{codec, json.flag(), {}};
            break;
        case CodecId::I32:
            if (auto value = json.number<int32_t>()) return Literal{codec, uint32_t(*value), {}};
            break;
        case CodecId::U32:
        case CodecId::EnumTag32:
            if (auto value = json.number<uint32_t>()) return Literal{codec, *value, {}};
            break;
        case CodecId::I64:
            if (auto value = decimal_string<int64_t>(json)) return Literal{codec, uint64_t(*value), {}};
            break;
        case CodecId::U64:
            if (auto value = decimal_string<uint64_t>(json)) return Literal{codec, *value, {}};
            break;
        case CodecId::F32:
            if (auto value = json.number<float>(); value && std::isfinite(*value))
                return Literal{codec, std::bit_cast<uint32_t>(*value), {}};
            break;
        case CodecId::F64:
            if (auto value = json.number<double>(); value && std::isfinite(*value))
                return Literal{codec, std::bit_cast<uint64_t>(*value), {}};
            break;
        case CodecId::GermanString24:
            if (json.is_string()) {
                const auto value = json.text_view();
                if (utf8(value)) return Literal{codec, 0, std::string(value)};
            }
            break;
        case CodecId::SignalHandle8: break;
    }
    return {};
}

std::optional<long double> numeric_value(const Literal& value) {
    switch (value.codec_id) {
        case CodecId::I32: return std::bit_cast<int32_t>(uint32_t(value.bits));
        case CodecId::I64: return std::bit_cast<int64_t>(value.bits);
        case CodecId::U32:
        case CodecId::EnumTag32: return uint32_t(value.bits);
        case CodecId::U64: return value.bits;
        case CodecId::F32: return std::bit_cast<float>(uint32_t(value.bits));
        case CodecId::F64: return std::bit_cast<double>(value.bits);
        default: return {};
    }
}

bool equal_value(const std::optional<Literal>& actual, const Literal& expected) {
    if (!actual || actual->codec_id != expected.codec_id) return false;
    if (expected.codec_id == CodecId::F32 || expected.codec_id == CodecId::F64)
        return numeric_value(*actual) == numeric_value(expected);
    return *actual == expected;
}

bool in_domain(const Literal& value, const AgentValueDomain& domain) {
    const auto numeric = numeric_value(value);
    switch (domain.kind) {
        case AgentDomainKind::None: return value.codec_id != CodecId::EnumTag32;
        case AgentDomainKind::Bool: return value.codec_id == CodecId::Bool;
        case AgentDomainKind::Text: return value.codec_id == CodecId::GermanString24;
        case AgentDomainKind::ClosedItems:
            return std::ranges::any_of(domain.items, [&](const auto& item) {
                return std::visit([&](const auto& option) {
                    using T = std::decay_t<decltype(option)>;
                    if constexpr (std::is_same_v<T, std::string>)
                        return value.codec_id == CodecId::GermanString24 && value.text == option;
                    else if constexpr (std::is_same_v<T, bool>)
                        return value.codec_id == CodecId::Bool && (value.bits != 0) == option;
                    else {
                        switch (value.codec_id) {
                            case CodecId::I32: return std::bit_cast<int32_t>(uint32_t(value.bits)) == option;
                            case CodecId::I64: return std::bit_cast<int64_t>(value.bits) == option;
                            case CodecId::EnumTag32:
                            case CodecId::U32:
                            case CodecId::U64: return option >= 0 && value.bits == uint64_t(option);
                            default: return numeric && *numeric == static_cast<long double>(option);
                        }
                    }
                }, item.value);
            });
        case AgentDomainKind::Number: {
            if (!numeric || value.codec_id == CodecId::EnumTag32) return false;
            const auto next = *numeric;
            const long double min = domain.min, max = domain.max, step = domain.step;
            const long double grid = min + std::round((next - min) / step) * step;
            if (value.codec_id == CodecId::F32) {
                return next >= static_cast<float>(min) && next <= static_cast<float>(max) &&
                       next == static_cast<float>(grid);
            }
            if (value.codec_id == CodecId::F64) {
                const auto grid_value = static_cast<double>(grid);
                const auto tolerance = std::min(step / 4, 2 * std::numeric_limits<double>::epsilon() *
                    std::max({std::fabs(next), std::fabs(grid), std::fabs(min)}));
                return next >= min && next <= max && std::fabs(next - grid_value) <= tolerance;
            }
            return next >= min && next <= max && next == grid;
        }
    }
    return false;
}

struct Failure {
    std::string_view code;
    Fields details;
};

Failure failed(std::string_view code, const Node& node, const std::optional<std::string>& detail = {}) {
    if (node.policy.mask && detail) return {code, {{"diagnostic", json_quote(redaction)}}};
    return {code, detail ? Fields{{"diagnostic", json_quote(*detail)}} : Fields{}};
}

Failure invalid_args(const Node& node, std::span<const CodecId> codecs, bool check_domain) {
    if (node.policy.mask) return failed("invalid_structure", node, std::string(redaction));
    Fields details{{"expected_args", array_json(codecs, [](CodecId codec) {
        return std::to_string(static_cast<unsigned>(codec));
    })}};
    const auto& domain = node.descriptor().value_domain;
    if (check_domain && domain.kind == AgentDomainKind::ClosedItems)
        details.emplace_back("allowed_values", array_json(domain.items, item_value_json));
    if (check_domain && domain.kind == AgentDomainKind::Number) {
        details.emplace_back("expected_range", object_json({{"min", float_json(domain.min)},
            {"max", float_json(domain.max)}, {"step", float_json(domain.step)}}));
    }
    return {"invalid_structure", std::move(details)};
}

struct PreparedStep {
    NodePtr node;
    std::string action;
    std::vector<Literal> args;
};

struct Receipt {
    uint64_t id;
    std::vector<std::string> steps;
    std::vector<std::string> reveals;
    std::vector<AgentHandle> values;

    std::string json(const Fields& filtered_values, std::optional<size_t> index = {},
                     std::optional<Failure> failure = {}) const {
        Fields fields{{"turn_id", std::to_string(id)}, {"ok", boolean(!failure)},
                      {"steps", array_json(steps, std::identity{})},
                      {"reveals", array_json(reveals, std::identity{})}, {"values", object_json(filtered_values)}};
        if (failure) {
            auto details = std::move(failure->details);
            details.insert(details.begin(), {{"index", index ? std::to_string(*index) : "null"},
                                              {"code", json_quote(failure->code)}});
            fields.emplace_back("failed_step", object_json(details));
        }
        return object_json(fields);
    }

    void step(size_t index, const PreparedStep& step, bool committed, bool add_value) {
        steps.push_back(object_json({{"index", std::to_string(index)}, {"ref", json_quote(ref(step.node->handle))},
            {"action", json_quote(step.action)}, {"committed", boolean(committed)}}));
        if (add_value && std::ranges::find(values, step.node->handle) == values.end())
            values.push_back(step.node->handle);
    }
};

struct Disclosures {
    struct Opened {
        NodePtr node;
        std::function<void()> restore;
    };
    std::vector<Opened> opened;
    bool retain = false;

    ~Disclosures() { rollback(); }

    void rollback() {
        if (retain) return;
        for (const auto& item : opened | std::views::reverse) {
            try { item.restore(); }
            catch (...) { /* Host cleanup is best effort if a controller has disappeared. */ }
        }
        opened.clear();
    }
};

struct FieldPart {
    uint32_t template_id;
    uint32_t structural_slot_id;
    std::string key;
    auto operator<=>(const FieldPart&) const = default;
};
struct Field {
    std::vector<FieldPart> path;
    bool presence = false;
    auto operator<=>(const Field&) const = default;
};

std::string source_json(ChangeMeta meta) {
    constexpr std::string_view names[]{"Mouse", "Touch", "Pen", "Keyboard", "Shortcut",
                                       "Virtual", "Programmatic", "Agent", "Human"};
    if (meta.source == ChangeSource::Agent)
        return object_json({{"kind", json_quote("Agent")}, {"turn_id", std::to_string(meta.turn_id)}});
    return json_quote(names[static_cast<size_t>(meta.source)]);
}

std::string_view reason_name(ChangeReason reason) {
    constexpr std::string_view names[]{"TriggerPress", "TriggerHover", "TriggerFocus", "ItemPress",
        "Press", "ClosePress", "ClearPress", "RemovePress", "ListNavigation", "InputChange",
        "OutsidePress", "EscapeKey", "FocusOut", "WindowBlur", "ParentClose", "SubmenuSwitch",
        "Swipe", "Back", "Shortcut", "CommandPalette", "FindInPage", "ItemRemoved", "Reset",
        "Restore", "ActionResolved", "Timeout", "Unmount", "Imperative"};
    return names[static_cast<size_t>(reason)];
}

ChangeReason reason_for(std::string_view action, const Node& node) {
    if (action == "set_value") {
        if (node.descriptor().value_domain.kind == AgentDomainKind::ClosedItems)
            return ChangeReason::ItemPress;
        if (node.descriptor().value_domain.kind == AgentDomainKind::Bool)
            return ChangeReason::Press;
        return ChangeReason::InputChange;
    }
    if (action.starts_with("set_")) return ChangeReason::InputChange;
    if (action == "clear") return ChangeReason::ClearPress;
    if (action == "press") return ChangeReason::Press;
    if (action == "remove") return ChangeReason::ItemRemoved;
    return ChangeReason::Imperative;
}

struct Change {
    uint64_t id;
    Field field;
    std::optional<Field> collection;
    uint64_t generation;
    std::string ref_id;
    std::string label;
    std::string key;
    std::optional<Literal> previous;
    std::optional<Literal> value;
    ChangeMeta meta;
    bool redacted;
    bool reverted = false;

    std::string json() const {
        return object_json({{"id", std::to_string(id)}, {"ref_id", json_quote(ref_id)},
            {"label", json_quote(label)}, {"key", json_quote(key)},
            {"previous", redacted ? json_quote(redaction) : value_json(previous)},
            {"value", redacted ? json_quote(redaction) : value_json(value)},
            {"source", source_json(meta)}, {"reason", json_quote(reason_name(meta.reason))},
            {"reverted", boolean(reverted)}, {"redacted", boolean(redacted)}});
    }
};

struct UndoReceipt {
    uint64_t turn_id;
    std::vector<uint64_t> reverted;
    std::vector<std::string> skipped;
    std::vector<std::string> restored;

    void skip(uint64_t id, std::string_view code) {
        skipped.push_back(object_json({{"entry_id", std::to_string(id)}, {"code", json_quote(code)}}));
    }

    std::string json() const {
        return object_json({{"turn_id", std::to_string(turn_id)},
                            {"reverted_entry_ids", array_json(reverted, [](uint64_t id) { return std::to_string(id); })},
                            {"skipped", array_json(skipped, std::identity{})},
                            {"restored_keyed_items", array_json(restored, std::identity{})}});
    }
};

AgentSidecar load_kview(std::span<const uint8_t> bytes, const ViewHostRegistry& registry,
                        bool sandbox_mode, std::string_view sidecar) {
    AgentSidecar agents;
    const auto verified = verify_kview_module(bytes, registry, sandbox_mode, sidecar, agents);
    if (!verified) throw std::invalid_argument(verified.diagnostic);
    return agents;
}

AgentSidecar load_hir(std::string_view hir, std::string_view sidecar) {
    auto verified = verify_view_hir_agent_sidecar(hir, sidecar);
    verified.nodes = project_agent_schema(parse_view_hir_json(hir));
    return verified;
}

} // namespace

struct AgentBridge::Impl {
    Impl(AgentSidecar sidecar, AgentHost callbacks, uint64_t generation_base)
        : schema(std::move(sidecar.nodes)), host(std::move(callbacks)), next_generation(generation_base) {
        if (next_generation == 0) throw std::invalid_argument("agent generation space exhausted");
        if (!host.monotonic_now) host.monotonic_now = std::chrono::steady_clock::now;
        host.max_approval_age = std::clamp(host.max_approval_age, std::chrono::milliseconds(0),
                                          std::chrono::milliseconds(std::chrono::minutes(5)));
    }

    const std::vector<AgentSchemaNode> schema;
    AgentHost host;
    CommandRegistry command_registry;
    std::recursive_mutex mutex;
    std::condition_variable_any ready;
    std::thread::id turn_owner;
    uint64_t issued = 1;
    uint64_t serving = 1;
    uint64_t next_mutation_turn = 1;
    std::optional<GhostPreviewOverlay> preview;
    std::optional<std::stop_source> preview_cancel;
    bool preview_cancel_requested = false;

    struct Turn {
        explicit Turn(Impl& state, bool may_mutate = false)
            : state(state), lock(state.mutex) {
            if (state.turn_owner == std::this_thread::get_id())
                throw std::logic_error("agent tools cannot reenter an active turn");
            const auto ticket = state.issued++;
            state.ready.wait(lock, [&] { return ticket == state.serving; });
            state.turn_owner = std::this_thread::get_id();
            if (may_mutate) begin_mutation();
        }

        void begin_mutation() {
            if (id == 0) id = state.next_mutation_turn++;
        }

        ~Turn() {
            state.turn_owner = {};
            ++state.serving;
            lock.unlock();
            state.ready.notify_all();
        }

        Impl& state;
        std::unique_lock<std::recursive_mutex> lock;
        uint64_t id = 0;
    };
    struct PeerKey {
        std::optional<AgentHandle> parent;
        uint32_t template_id;
        uint32_t structural_slot_id;
        std::string key;
        bool operator==(const PeerKey&) const = default;
    };
    struct PeerKeyHash {
        size_t operator()(const PeerKey& k) const noexcept {
            uint64_t h = 14695981039346656037ull;
            const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
            mix(k.parent ? k.parent->generation : 0ull);
            mix(k.parent ? k.parent->idx + 1ull : 0ull);
            mix(k.template_id);
            mix(k.structural_slot_id);
            mix(std::hash<std::string_view>{}(k.key));
            return static_cast<size_t>(h);
        }
    };
    std::vector<NodePtr> slots;
    std::vector<uint32_t> free_slots;
    std::map<uint64_t, NodePtr> view;
    std::unordered_map<PeerKey, NodePtr, PeerKeyHash> peer_index;
    uint64_t next_generation;
    std::vector<Change> journal;
    std::map<Field, uint64_t> revisions;
    std::map<Field, size_t> surviving_writes;

    const AgentSchemaNode* descriptor(uint32_t tid, uint32_t slot) const {
        const auto found = std::ranges::lower_bound(schema, std::pair{tid, slot}, {}, [](const auto& node) {
            return std::pair{node.descriptor.template_id, node.descriptor.structural_slot_id};
        });
        return found != schema.end() && found->descriptor.template_id == tid &&
               found->descriptor.structural_slot_id == slot ? &*found : nullptr;
    }

    NodePtr live(AgentHandle handle) const {
        if (handle.idx >= slots.size()) return {};
        const auto& node = slots[handle.idx];
        return node && node->handle == handle ? node : nullptr;
    }

    std::vector<NodePtr> ancestors(const Node& node) const {
        std::vector<NodePtr> result;
        auto parent = node.binding.parent;
        while (parent) {
            auto current = live(*parent);
            if (!current) break;
            parent = current->binding.parent;
            result.push_back(std::move(current));
        }
        std::ranges::reverse(result);
        return result;
    }

    Field field(const Node& node) const {
        Field result;
        auto append = [&](const Node& current) {
            const auto& d = current.descriptor();
            result.path.push_back({d.template_id, d.structural_slot_id, current.binding.key});
        };
        for (const auto& parent : ancestors(node)) append(*parent);
        append(node);
        return result;
    }

    NodePtr find_field(const Field& key) const {
        for (const auto& [generation, node] : view)
            if (!node->policy.hidden && field(*node).path == key.path) return node;
        return {};
    }

    uint64_t revision(const Field& key) const {
        const auto it = revisions.find(key);
        return it != revisions.end() ? it->second : 0;
    }

    void record(const Node& node, Field identity, std::optional<Literal> previous,
                std::optional<Literal> value, ChangeMeta meta, const NodePtr& owner = {},
                bool restoration_attempt = false) {
        if (!meta.committed || node.policy.hidden) return;
        // Restoration is a committed controller write initiated by history.
        if (meta.source == ChangeSource::Agent && meta.reason == ChangeReason::Restore) {
            meta.source = ChangeSource::Programmatic;
            restoration_attempt = true;
        }
        identity.presence = bool(owner);
        const bool masked = node.policy.mask.has_value();
        const auto id = uint64_t(journal.size()) + 1;
        const auto& display = owner ? *owner : node;
        const auto key = owner ? (masked ? std::string(redaction) : node.binding.key + ".present")
                               : masked ? "value" : node.binding.history_key;
        if (meta.source != ChangeSource::Agent && !restoration_attempt)
            surviving_writes[identity] = journal.size();
        revisions[identity] = id;
        journal.push_back({id, std::move(identity), owner ? std::optional(field(*owner)) : std::nullopt,
            node.handle.generation, ref(display.handle), display.descriptor().label, key,
            masked ? std::nullopt : std::move(previous), masked ? std::nullopt : std::move(value), meta, masked});
    }

    bool within(const Node& node, const NodePtr& root) const {
        if (!root || node.handle == root->handle) return true;
        return std::ranges::any_of(ancestors(node), [&](const auto& parent) { return parent == root; });
    }

    bool active(const Node& node, const AgentState& state) const {
        return !node.policy.hidden && state.shown &&
            std::ranges::all_of(ancestors(node), [](const auto& parent) {
                const auto info = parent->read();
                return info.shown && info.is_open != false;
            });
    }

    using CommandAccess = std::variant<CommandState, Failure>;

    CommandAccess command_access(const Node& node, const CommandInfo& command) const {
        const auto policy = command.state.policy;
        if (policy == Hidden) return failed("target_not_found", node);
        // A live command can restrict a compiled capability. Masked
        // commands need the corresponding data policy on the descriptor.
        if (policy == Deny || ((policy == Secret || policy == Redact) && node.policy.mask != policy))
            return failed("policy_denied", node);
        auto access = command.state;
        if (policy == Confirm && access.confirmation_prompt.empty())
            access.confirmation_prompt = "Run " + command.label + '?';
        return access;
    }

    CommandAccess command_access(const Node& node, std::string_view action) const {
        const auto binding = node.commands.find(action);
        if (binding == node.commands.end()) return CommandState{};
        const auto command = command_registry.active(binding->second);
        if (!command) return failed("command_unavailable", node);
        return command_access(node, *command);
    }

    std::string row(const Node& node) const {
        const auto slot = node.descriptor().row_text_slot;
        if (!slot || node.policy.mask) return {};
        const auto found = peer_index.find(
            {node.binding.parent, node.descriptor().template_id, *slot, node.binding.key});
        if (found == peer_index.end()) return {};
        const auto& peer = *found->second;
        if (peer.policy.mask || peer.policy.hidden || !agent_value_is_public(peer.schema)) return {};
        const auto value = peer.read().value;
        if (value && value->codec_id == CodecId::GermanString24) return value->text;
        return {};
    }

    std::string public_value(const Node& node, const AgentState& state) const {
        return node.policy.mask ? json_quote(redaction) : value_json(state.value);
    }

    std::string entry(const Node& node, const AgentState& state, bool has_live_ref = true) const {
        const auto& d = node.descriptor();
        Fields fields{{"component", json_quote(d.component_kind)},
                      {"label", json_quote(d.label)}, {"policy_kind", json_quote(policy_name(node.policy))}};
        if (has_live_ref) fields.insert(fields.begin(), {"ref", json_quote(ref(node.handle))});
        else fields.emplace_back("off_page", "true");
        if (node.policy.denied && node.policy.mask)
            fields.emplace_back("output_mask", json_quote(*node.policy.mask == Secret ? "Secret" : "Redact"));
        if (!d.section_chain.empty())
            fields.emplace_back("section_chain", array_json(d.section_chain, json_quote));
        const auto row_text = row(node);
        if (!row_text.empty()) fields.emplace_back("row", json_quote(row_text));
        const bool is_default = state.value && state.value->codec_id == CodecId::Bool &&
                                node.binding.default_boolean == (state.value->bits != 0);
        if (node.policy.mask || (state.value && !is_default)) fields.emplace_back("value", public_value(node, state));
        if (state.is_set) fields.emplace_back(node.policy.mask == Secret ? "filled" : "is_set", boolean(*state.is_set));
        if (state.is_open) fields.emplace_back("is_open", boolean(*state.is_open));
        if (state.error) fields.emplace_back("error", json_quote(node.policy.mask ? redaction : *state.error));
        if (!node.policy.prompt.empty()) fields.emplace_back("confirmation_prompt", json_quote(node.policy.prompt));
        std::vector<std::string> actions;
        if (has_live_ref) for (const auto& action : d.actions)
            if (supports(node, action.name) &&
                std::holds_alternative<CommandState>(command_access(node, action.name)))
                actions.push_back(action.name);
        if (!actions.empty() || node.policy.denied) fields.emplace_back("actions", array_json(actions, json_quote));
        const auto& items = d.value_domain.items;
        if (!node.policy.mask && items.size() > 10) fields.emplace_back("more", std::to_string(items.size()));
        else if (!node.policy.mask && !items.empty()) {
            fields.emplace_back("items", array_json(items, [](const AgentItem& item) {
                return object_json({{"value", item_value_json(item)}, {"label", json_quote(item.label)}});
            }));
        }
        return object_json(fields);
    }

    bool include(const Node& node, const AgentState& state) const {
        return active(node, state) && !(state.is_open == false && state.repeats_trigger && kind_is(node, "Tooltip")) &&
               !(!state.error && node.policy.mask != Secret && kind_is(node, "Field"));
    }

    bool popup(const Node& node, const AgentState& state) const {
        if (state.is_open != false && state.popup) return true;
        return std::ranges::any_of(ancestors(node), [](const auto& parent) {
            const auto info = parent->read();
            return info.popup && info.is_open != false;
        });
    }

    std::string candidates(const Resolution& result) const {
        return array_json(result.matches, [&](const NodePtr& candidate) {
            const auto& node = *candidate;
            Fields fields{{"label", json_quote(node.descriptor().label)}};
            if (active(node, node.read())) fields.emplace_back("ref", json_quote(ref(node.handle)));
            const auto row_text = row(node);
            if (!row_text.empty()) fields.emplace_back("row", json_quote(row_text));
            return object_json(fields);
        });
    }

    Resolution resolve(const AgentAddress& address, std::string_view action = {}, bool label_only = false) const {
        auto exact = [](const NodePtr& node) -> Resolution {
            if (!node) return {{}, "stale_ref"};
            if (node->policy.hidden) return {{}, "target_not_found"};
            return {{node}, {}};
        };
        if (const auto* handle = std::get_if<AgentHandle>(&address)) return exact(live(*handle));
        const auto& text = std::get<std::string>(address);
        if (const auto generation = ref_generation(text)) {
            const auto found = view.find(*generation);
            return exact(found == view.end() ? nullptr : found->second);
        }
        if (text.starts_with("d:")) return {{}, "stale_ref"};

        const auto parts = address_parts(text);
        const WordMatch match(parts.back());
        std::vector<NodePtr> dialogs;
        if (!label_only) for (const auto& [generation, node] : view) {
            if (node->policy.hidden || !kind_is(*node, "Dialog")) continue;
            const auto state = node->read();
            if (state.is_open == true && active(*node, state)) dialogs.push_back(node);
        }
        std::optional<Resolution> unsupported;
        for (int level = 2; level <= (label_only ? 2 : 5); ++level) {
            std::vector<NodePtr> matches;
            for (const auto& [generation, node] : view) {
                if (node->policy.hidden) continue;
                const auto& d = node->descriptor();
                switch (level) {
                    case 2:
                        if (parts.size() > 1) {
                            if (parts.size() != d.section_chain.size() + 1) break;
                            const auto sections = std::span(parts).first(parts.size() - 1);
                            if (!std::ranges::equal(sections, d.section_chain, [](auto a, const auto& b) {
                                    return fold(a) == fold(b);
                                })) break;
                        }
                        if (match.in(d.label) || (!label_only && match.in(row(*node)))) matches.push_back(node);
                        break;
                    case 3:
                        if (!node->policy.mask && parts.size() == 1) {
                            if (std::ranges::any_of(d.value_domain.items, [&](const auto& item) {
                                    return match.in(item.label);
                                })) matches.push_back(node);
                        }
                        break;
                    case 4:
                        if (kind_is(*node, text)) matches.push_back(node);
                        break;
                    case 5:
                        if (dialogs.size() == 1 && kind_is(*node, "Button") && !node->policy.mask &&
                            within(*node, dialogs[0])) {
                            const auto state = node->read();
                            if (active(*node, state) && state.button_text.value_or(d.label) == text)
                                matches.push_back(node);
                        }
                        break;
                }
            }
            if (matches.empty()) continue;
            std::vector<NodePtr> supported;
            std::ranges::copy_if(matches, std::back_inserter(supported),
                [&](const auto& candidate) { return supports(*candidate, action); });
            if (supported.size() == 1) return {std::move(supported), {}};
            if (supported.size() > 1) return {std::move(supported), "ambiguous_target"};
            if (matches.size() == 1 && (matches[0]->policy.denied || matches[0]->policy.mask == Secret)) return {std::move(matches), {}};
            const auto code = matches.size() == 1 ? "invalid_structure" : "ambiguous_target";
            if (!unsupported) unsupported = Resolution{std::move(matches), code};
        }
        return unsupported ? std::move(*unsupported) : Resolution{{}, "target_not_found"};
    }

    std::variant<PreparedStep, Failure> prepare(const Json& step) const {
        if (!object_shape(step, {"ref", "action", "args"}))
            return Failure{"invalid_structure", {{"expected", json_quote("{ref, action, args}")}}};
        const auto address = parse_address(step.at("ref"));
        const auto action = step.at("action").text();
        const auto args_json = step.at("args");
        if (!address || action.empty() || !utf8(action) || !args_json.is_array())
            return Failure{"invalid_structure", {{"expected", json_quote("{ref, action: string, args: array}")}}};
        const auto resolved = resolve(*address, action);
        if (resolved.code == "ambiguous_target")
            return Failure{resolved.code, {{"candidates", candidates(resolved)}}};
        if (resolved.matches.empty()) return Failure{resolved.code, {}};

        const auto node = resolved.matches.front();
        if (node->policy.denied || (node->policy.mask == Secret && !secret_action(action)))
            return failed("policy_denied", *node);
        const auto access = command_access(*node, action);
        if (const auto* failure = std::get_if<Failure>(&access)) return *failure;

        std::vector<CodecId> codecs;
        const auto codec = value_codec(*node);
        const bool assertion = action == "expect";
        const bool predicate = assertion && node->policy.mask == Redact;
        if (assertion) {
            if (!predicate && !codec) return failed("invalid_structure", *node);
            codecs.push_back(predicate ? CodecId::GermanString24 : *codec);
        } else if (const auto* declared = declared_action(*node, action)) {
            codecs = declared->args;
        } else {
            return failed("invalid_structure", *node, "action must be declared by the target");
        }
        // A domain constrains the value being written, while a collection's
        // restore/remove arguments identify items by key.
        const bool value_argument = codec ? !codecs.empty() && codecs.front() == codec : codecs.size() == 1;
        const bool check_domain = !assertion && action != "restore" && action != "remove" &&
            (action == "set_value" || value_argument || node->descriptor().value_domain.kind == AgentDomainKind::ClosedItems);
        const auto args = args_json.items();
        if (args.size() != codecs.size()) return invalid_args(*node, codecs, check_domain);

        PreparedStep result{node, action, {}};
        for (size_t i = 0; i < codecs.size(); ++i) {
            auto value = codec_value(args[i], codecs[i]);
            if (!value || (((i == 0 && check_domain) || codecs[i] == CodecId::EnumTag32) &&
                           !in_domain(*value, node->descriptor().value_domain))) {
                return invalid_args(*node, codecs, check_domain || codecs[i] == CodecId::EnumTag32);
            }
            if (predicate && value->text != "is_set" && value->text != "is_open")
                return invalid_args(*node, codecs, false);
            result.args.push_back(std::move(*value));
        }
        return result;
    }

    AgentInvocation invocation(const PreparedStep& step, const Turn& turn, size_t index,
                               ChangeReason reason, bool reveal = false) const {
        const auto* action = declared_action(*step.node, step.action);
        return {step.node->handle, index, step.action, step.args, {ChangeSource::Agent, reason, true, turn.id},
                step.node->read().version, reveal, action ? std::optional(action->callback_import) : std::nullopt};
    }

    struct Stamp {
        AgentHandle handle;
        uint64_t version;
        uint64_t revision;
        std::optional<Literal> value;
        std::optional<bool> open;
        bool shown;
        bool operator==(const Stamp&) const = default;
    };

    std::vector<Stamp> stamp(const NodePtr& node) const {
        auto path = ancestors(*node);
        path.push_back(node);
        std::vector<Stamp> result;
        for (const auto& current : path) {
            auto state = current->read();
            result.push_back({current->handle, state.version, revision(field(*current)),
                              current->policy.mask ? std::nullopt : std::move(state.value), state.is_open, state.shown});
        }
        return result;
    }

    std::optional<Failure> approve(Turn& turn, const NodePtr& node, const AgentInvocation& call,
                                   std::stop_token cancel, std::string_view command_prompt = {}) {
        if (cancel.stop_requested()) return failed("cancelled", *node);
        std::string prompt = node->policy.prompt;
        if (!command_prompt.empty() && command_prompt != prompt) {
            if (!prompt.empty()) prompt += "; ";
            prompt += command_prompt;
        }
        if (!call.reveal && !host.require_approval && prompt.empty()) return {};
        if (!host.allow) return failed("approval_denied", *node);

        const auto before = stamp(node);
        const auto start = host.monotonic_now();
        if (host.max_approval_age.count() == 0) return failed("approval_expired", *node);
        std::stop_source stop;
        // Link caller cancellation and banner cancellation to the same approval.
        std::stop_callback propagate(cancel, [&] { stop.request_stop(); });
        GhostPreviewOverlay overlay{.target = node->handle, .anchor_node = node->binding.preview_node,
            .target_label = node->descriptor().label, .action_label = std::string(call.action),
            .prompt = prompt, .redacted = node->policy.mask.has_value(),
            .cancel = stop.get_token()};
        if (node->binding.preview_rect) {
            try { overlay.anchor_rect = node->binding.preview_rect(); }
            catch (...) { /* The semantic handle still identifies the anchor. */ }
        }
        if (!overlay.redacted) {
            overlay.clears_value = call.action == "clear";
            if (overlay.clears_value || (call.action.starts_with("set_") && call.args.size() == 1)) {
                overlay.previous_value = node->read().value;
                if (!call.args.empty()) overlay.proposed_value = call.args.front();
            }
        }
        const auto notify = [&](const std::optional<GhostPreviewOverlay>& state) {
            if (!host.ghost_preview_changed) return;
            try { host.ghost_preview_changed(state); }
            catch (...) { /* Rendering failures must not leave a pending preview. */ }
        };
        preview = overlay;
        preview_cancel = stop;
        auto decision = AgentDecision::Deny;
        turn.lock.unlock();
        notify(preview);
        try {
            if (!stop.stop_requested())
                decision = host.allow(call, prompt, start + host.max_approval_age, overlay.cancel);
        }
        catch (...) { /* An absent or interrupted host decision denies the operation. */ }
        turn.lock.lock();
        const bool banner_cancelled = std::exchange(preview_cancel_requested, false);
        preview.reset();
        preview_cancel.reset();
        if (host.ghost_preview_changed) {
            turn.lock.unlock();
            notify(std::nullopt);
            turn.lock.lock();
        }

        if (banner_cancelled || stop.stop_requested() || decision == AgentDecision::Cancel)
            return failed("cancelled", *node);
        if (host.monotonic_now() - start >= host.max_approval_age) return failed("approval_expired", *node);
        if (decision != AgentDecision::Allow) return failed("approval_denied", *node);
        if (!live(node->handle)) return failed("stale_ref", *node);
        if (before != stamp(node)) return failed("validation_failed", *node, "target changed during approval");
        return {};
    }

    std::optional<Failure> open(Turn& turn, size_t index, const NodePtr& node, Disclosures& changes,
                                std::stop_token cancel) {
        if (!(node->descriptor().agent_flags & FLAG_REVEALS_CHILDREN) || !node->binding.disclose)
            return failed("target_not_found", *node);
        if (node->policy.denied) return failed("policy_denied", *node);
        if (changes.opened.size() == reveal_limit) return failed("reveal_limit", *node);
        const auto before = node->read();
        turn.begin_mutation();
        const AgentInvocation call{node->handle, index, "reveal", {},
            {ChangeSource::Agent, ChangeReason::Imperative, true, turn.id}, before.version, true};
        if (auto failure = approve(turn, node, call, cancel)) return failure;
        try {
            auto restore = node->binding.disclose(call);
            if (restore) {
                changes.opened.push_back({node, std::move(restore)});
                if (live(node->handle) && node->read().is_open == true) return {};
            }
        } catch (...) { /* Host disclosure failure has a fixed public code. */ }
        return failed("validation_failed", *node);
    }

    std::optional<Failure> reveal(Turn& turn, size_t index, const NodePtr& node, Disclosures& changes,
                                  std::stop_token cancel) {
        const auto path = ancestors(*node);
        if (std::ranges::none_of(path, [](const auto& ancestor) { return ancestor->read().is_open == false; }))
            return {};
        const auto before = stamp(node).back();
        for (const auto& parent : path) {
            if (!live(parent->handle) || !active(*parent, parent->read()))
                return failed("target_not_found", *node);
            if (parent->read().is_open == false) {
                if (auto failure = open(turn, index, parent, changes, cancel)) return failure;
            }
        }
        if (!live(node->handle)) return failed("stale_ref", *node);
        const auto after = stamp(node).back();
        if (before.version != after.version || before.revision != after.revision || before.value != after.value)
            return failed("validation_failed", *node, "target changed during disclosure");
        return {};
    }

    struct Execution {
        bool committed = false;
        std::optional<Failure> failure;
        std::optional<AgentHandle> restored;
    };

    Execution execute(Turn& turn, size_t index, const PreparedStep& step, Disclosures& changes,
                      std::stop_token cancel, ChangeReason reason,
                      const std::function<bool()>& guard = {}) {
        const auto& node = *step.node;
        if (!live(node.handle)) return {false, failed("stale_ref", node)};
        if (cancel.stop_requested()) return {false, failed("cancelled", node)};
        if (node.policy.denied) return {false, failed("policy_denied", node)};
        auto access = command_access(node, step.action);
        if (const auto* failure = std::get_if<Failure>(&access)) return {false, *failure};

        if (step.action == "expect") {
            const bool guarded = !node.policy.prompt.empty() || host.require_approval ||
                                 std::get<CommandState>(access).policy == Confirm;
            if (guarded &&
                (!host.authorize_expect || !host.authorize_expect(invocation(step, turn, index, reason)))) {
                return {false, failed("policy_denied", node)};
            }
            const auto state = node.try_read();
            if (!state) return {false, failed("validation_failed", node, std::string(state_read_failure))};
            const auto& arg = step.args.front();
            const bool matches = node.policy.mask == Redact
                ? (arg.text == "is_set" ? state->is_set : state->is_open) == true
                : equal_value(state->value, arg);
            return {false, matches ? std::nullopt : std::optional(failed("expect_failed", node))};
        }

        if (auto failure = reveal(turn, index, step.node, changes, cancel)) return {false, failure};
        const auto target_state = node.try_read();
        if (!target_state) return {false, failed("validation_failed", node, std::string(state_read_failure))};
        if (!active(node, *target_state)) return {false, failed("target_not_found", node)};
        const auto call = invocation(step, turn, index, reason);
        const auto binding = node.commands.find(step.action);
        if (binding != node.commands.end()) access = command_access(node, step.action);
        if (const auto* failure = std::get_if<Failure>(&access)) return {false, *failure};
        const auto approved_command = std::get<CommandState>(access);
        const auto prompt = approved_command.policy == Confirm
            ? std::string_view(approved_command.confirmation_prompt) : "";
        if (auto failure = approve(turn, step.node, call, cancel, prompt)) return {false, failure};
        if (binding != node.commands.end()) {
            const auto current = command_access(node, step.action);
            if (const auto* failure = std::get_if<Failure>(&current)) return {false, *failure};
            if (std::get<CommandState>(current) != approved_command)
                return {false, failed("validation_failed", node, "command changed during approval")};
        }
        if ((guard && !guard()) || !node.binding.dispatch)
            return {false, failed("validation_failed", node)};
        if (host.allow_dispatch && !host.allow_dispatch(call))
            return {false, failed("human_editing", node)};

        const auto key = field(node);
        const auto before_revision = revision(key);
        std::optional<Literal> before;
        if (node.policy.mask != Secret) {
            const auto state = node.try_read();
            if (!state) return {false, failed("validation_failed", node, std::string(state_read_failure))};
            before = state->value;
        }
        AgentDispatch result;
        bool dispatched = false;
        std::optional<Failure> boundary_failure;
        const auto enter_controller = [&] {
            if (cancel.stop_requested()) return;
            dispatched = true;
            result = node.binding.dispatch(call, cancel);
        };
        const auto dispatch_on_ui = [&] {
            {
                const std::lock_guard lock(mutex);
                if (!live(node.handle)) {
                    boundary_failure = failed("stale_ref", node);
                    return;
                }
                if (guard && !guard()) {
                    boundary_failure = failed("validation_failed", node);
                    return;
                }
                if (host.allow_dispatch && !host.allow_dispatch(call)) {
                    boundary_failure = failed("human_editing", node);
                    return;
                }
            }
            if (cancel.stop_requested()) return;
            if (binding == node.commands.end()) {
                enter_controller();
                return;
            }
            command_registry.with_active_command(binding->second, [&](std::optional<CommandInfo> current) {
                if (!current) {
                    boundary_failure = failed("command_unavailable", node);
                    return;
                }
                const auto access_at_entry = command_access(node, *current);
                if (const auto* failure = std::get_if<Failure>(&access_at_entry)) {
                    boundary_failure = *failure;
                    return;
                }
                if (std::get<CommandState>(access_at_entry) != approved_command) {
                    boundary_failure = failed("validation_failed", node, "command changed before dispatch");
                    return;
                }
                enter_controller();
            });
        };
        try {
            if (node.binding.validate) result.error = node.binding.validate(call);
        } catch (...) {
            result.error = "controller rejected the action";
        }
        if (!result.error && !cancel.stop_requested()) {
            turn.lock.unlock();
            try {
                if (host.dispatch_to_ui) host.dispatch_to_ui(dispatch_on_ui);
                else dispatch_on_ui();
                if (auto await_commit = std::move(result.await_commit)) result = await_commit();
            } catch (...) {
                result.error = "controller rejected the action";
            }
            turn.lock.lock();
        }
        if (boundary_failure) return {false, std::move(boundary_failure)};

        const auto current = live(node.handle);
        if (!current) return {result.committed, failed("stale_ref", node)};

        // Once authorized, acknowledge a blind write independently of its
        // private validation result, commit notification and value readback.
        if (node.policy.mask == Secret) {
            if (!dispatched && cancel.stop_requested()) return {false, failed("cancelled", node)};
            record(*current, key, {}, {}, call.change);
            return {true, {}};
        }

        if (!result.committed)
            return {false, failed(cancel.stop_requested() ? "cancelled" : "validation_failed", node, result.error)};
        const auto after_state = current->try_read();
        if (!after_state) return {true, failed("validation_failed", *current, std::string(state_read_failure))};
        const auto after = after_state->value;
        if (before != after && revision(key) == before_revision)
            record(*current, key, before, after, call.change);

        if (result.error) return {true, failed("validation_failed", node, result.error)};
        if (step.action == "set_value" || step.action == "clear" ||
            (step.action.starts_with("set_") && step.args.size() == 1 && step.args[0].codec_id == value_codec(node))) {
            if (!live(node.handle)) return {true, failed("stale_ref", node)};
            const bool filled = after_state->value &&
                (after_state->value->codec_id != CodecId::GermanString24 || !after_state->value->text.empty());
            const bool applied = step.action == "clear" ? !after_state->is_set.value_or(filled)
                : !step.args.empty() && equal_value(after_state->value, step.args.front());
            if (!applied) return {true, failed("validation_failed", node, "write postcondition failed")};
        }
        return {true, {}, result.restored};
    }

    std::string changes_json(uint64_t after_id, bool human_only) const {
        return array_json(journal | std::views::filter([&](const auto& change) {
            return change.id > after_id && (!human_only || change.meta.source != ChangeSource::Agent);
        }), &Change::json);
    }

    std::vector<std::vector<size_t>> undo_groups(ChangeSource source) const {
        std::vector<std::vector<size_t>> groups;
        std::map<Field, size_t> by_field;
        for (size_t i = 0; i < journal.size(); ++i) {
            const auto& change = journal[i];
            if (change.reverted || change.meta.source != source) continue;
            const auto [it, inserted] = by_field.emplace(change.field, groups.size());
            if (inserted) groups.emplace_back();
            groups[it->second].push_back(i);
        }
        return groups;
    }

    std::optional<Failure> restore_field(Turn& turn, size_t index, const Change& latest,
                                        const std::optional<Literal>& wanted, UndoReceipt& receipt,
                                        std::stop_token cancel) {
        const auto current = find_field(latest.field);
        const bool removed = latest.collection.has_value();
        const auto expected_revision = revision(latest.field);
        auto guard = [&] {
            if (revision(latest.field) != expected_revision) return false;
            if (removed) return !find_field(latest.field);
            return !current->gesture || current->gesture->meta.source == ChangeSource::Agent;
        };

        if (removed && current && current->handle.generation != latest.generation) return {};
        if (removed && !current && expected_revision != latest.id) {
            // A later committed removal is the surviving human decision.
            const auto& later = journal[expected_revision - 1];
            if (later.collection && later.meta.source != ChangeSource::Agent &&
                equal_value(later.value, Literal{CodecId::Bool, 0, {}})) return {};
        }

        const auto target = removed ? find_field(*latest.collection) : current;
        if (!target) return Failure{"unavailable", {}};
        if (target->policy.mask) return Failure{"redacted", {}};
        if (!guard()) return Failure{"validation_failed", {}};
        if (!removed && ((!wanted && !target->read().value) ||
                          (wanted && equal_value(target->read().value, *wanted)))) return {};

        const std::string action = removed ? "restore" : wanted ? "set_value" : "clear";
        const auto* declared = declared_action(*target, action);
        if (removed && (!declared || declared->args != std::vector{CodecId::GermanString24}))
            return Failure{target->policy.denied ? "policy_denied" : "unavailable", {}};
        const auto args = removed ? "[" + json_quote(latest.field.path.back().key) + ']' :
                          wanted ? "[" + value_json(wanted) + ']' : "[]";
        const auto request = object_json({{"ref", json_quote(ref(target->handle))},
                                         {"action", json_quote(action)}, {"args", args}});
        auto step = prepare(common::JsonReader(request).read());
        if (const auto* failure = std::get_if<Failure>(&step)) return *failure;

        Disclosures temporary;
        const auto outcome = execute(turn, index, std::get<PreparedStep>(step), temporary,
                                     cancel, ChangeReason::Restore, guard);
        if (outcome.failure) return outcome.failure;
        if (removed) {
            const auto restored = outcome.restored ? live(*outcome.restored) : nullptr;
            if (!restored || restored->handle.generation <= latest.generation || field(*restored).path != latest.field.path)
                return Failure{"validation_failed", {}};
            receipt.restored.push_back(object_json({{"entry_id", std::to_string(latest.id)},
                {"ref_id", json_quote(latest.ref_id)}, {"key", json_quote(latest.field.path.back().key)},
                {"action", json_quote("restore")}, {"generation", std::to_string(restored->handle.generation)}}));
            record(*restored, latest.field, Literal{CodecId::Bool, 0, {}}, Literal{CodecId::Bool, 1, {}},
                   {ChangeSource::Programmatic, ChangeReason::Restore}, target, true);
        }
        return {};
    }

    UndoReceipt undo(Turn& turn, ChangeSource source, std::stop_token cancel) {
        UndoReceipt result{turn.id};
        const auto groups = undo_groups(source);
        for (size_t index = 0; index < groups.size(); ++index) {
            const auto& entries = groups[index];
            const auto latest = journal[entries.back()];
            const auto first = journal[entries.front()];
            std::optional<Failure> failure;
            if (cancel.stop_requested()) failure = Failure{"cancelled", {}};
            else if (std::ranges::any_of(entries, [&](size_t entry) { return journal[entry].redacted; }))
                failure = Failure{"redacted", {}};
            else {
                // Read the surviving write immediately before restoring this field.
                // Earlier dispatches can release the lock for human input.
                const auto surviving = surviving_writes.find(first.field);
                const auto wanted = surviving == surviving_writes.end() ? first.previous
                                                                        : journal[surviving->second].value;
                failure = restore_field(turn, index, latest, wanted, result, cancel);
            }
            for (const auto entry : entries | std::views::reverse) {
                auto& change = journal[entry];
                if (failure) result.skip(change.id, failure->code);
                else {
                    change.reverted = true;
                    result.reverted.push_back(change.id);
                }
            }
        }
        std::ranges::sort(result.reverted);
        return result;
    }

    std::string query(Turn& turn, const AgentQuery& request, std::stop_token cancel);

    Fields receipt_values(const Receipt& result) const {
        Fields values;
        for (const auto handle : result.values) {
            if (const auto node = live(handle)) {
                if (node->policy.mask) values.emplace_back(ref(handle), json_quote(redaction));
                else if (auto value = node->read().value) values.emplace_back(ref(handle), value_json(value));
            }
        }
        return values;
    }

    bool matches_query(const Node& node, const AgentState& state, const AgentQuery& request,
                       const WordMatch& match) const {
        if (!include(node, state) || (!request.kind.empty() && !kind_is(node, request.kind))) return false;
        const auto& d = node.descriptor();
        return request.text.empty() || match.in(d.label) || match.in(row(node)) ||
            (!node.policy.mask && std::ranges::any_of(d.value_domain.items, [&](const auto& item) {
                return match.in(item.label);
            }));
    }

    struct CollectedEntry {
        std::optional<AgentHandle> handle;
        std::string json;
        std::string detached;
    };

    struct QueryPage {
        std::vector<CollectedEntry> entries;
        std::optional<size_t> from;
        std::optional<std::string> failure;
    };

    std::vector<std::string> resolved_entries(std::vector<CollectedEntry> entries) const {
        std::vector<std::string> result;
        for (auto& item : entries) {
            if (item.handle && !live(*item.handle)) item.json = std::move(item.detached);
            if (!item.json.empty()) result.push_back(std::move(item.json));
        }
        return result;
    }

    std::string query_page_json(QueryPage result) const {
        if (result.failure) return std::move(*result.failure);
        auto entries = resolved_entries(std::move(result.entries));
        Fields fields{{"entries", array_json(entries, std::identity{})}};
        if (result.from) fields.emplace_back("from", std::to_string(*result.from));
        return object_json(fields);
    }

    std::optional<QueryPage> virtual_entries(const AgentQuery& request, const NodePtr& root,
                                             bool probed = false) const {
        if (!root || !live(root->handle) || root->policy.mask ||
            !(root->binding.virtual_source || root->binding.virtual_page) ||
            !(root->descriptor().agent_flags & FLAG_VIRTUAL_SOURCE)) return {};
        const auto root_state = root->read();
        if (!active(*root, root_state) || root_state.is_open == false) return {};
        const auto limit = probed ? probe_sample_limit : VirtualDataSource::page_size;
        AgentVirtualPage page;
        try {
            page = root->binding.virtual_source ? root->binding.virtual_source->page(request.from, limit)
                                                : root->binding.virtual_page(request.from, limit);
        } catch (...) {
            return QueryPage{.failure = object_json({{"code", json_quote("source_failed")}})};
        }
        const WordMatch match(request.text);
        QueryPage result;
        if (page.from && *page.from > request.from) result.from = page.from;
        for (const auto& item : std::span(page.rows).first(std::min(limit, page.rows.size()))) {
            const auto node = item.mounted ? live(*item.mounted) : nullptr;
            if (node && node != root && within(*node, root) &&
                node->descriptor().template_id == item.template_id &&
                node->descriptor().structural_slot_id == item.structural_slot_id) {
                const auto state = node->read();
                if (matches_query(*node, state, request, match) ||
                    (!node->policy.mask && include(*node, state) && match.in(item.label) &&
                     (request.kind.empty() || kind_is(*node, request.kind))))
                    result.entries.push_back({node->handle, entry(*node, state), entry(*node, state, false)});
            } else if (!item.mounted && (request.text.empty() || match.in(item.label))) {
                const auto* schema = descriptor(item.template_id, item.structural_slot_id);
                if (!schema || !agent_value_is_public(*schema)) continue;
                const auto& d = schema->descriptor;
                if (!request.kind.empty() && !fold_equals(request.kind, d.component_kind)) continue;
                result.entries.push_back({{}, object_json({{"component", json_quote(d.component_kind)},
                    {"label", json_quote(item.label)}, {"off_page", "true"}}), {}});
            }
        }
        return result;
    }

    std::string query_entries(const AgentQuery& request, const NodePtr& root) const {
        const WordMatch match(request.text);
        std::vector<std::string> entries;
        for (const auto& [generation, node] : view) {
            if (node->policy.hidden || !within(*node, root)) continue;
            const auto state = node->read();
            if (!matches_query(*node, state, request, match)) continue;
            entries.push_back(entry(*node, state));
        }
        return object_json({{"entries", array_json(entries, std::identity{})}});
    }
};

AgentVirtualPage VirtualDataSource::page(size_t from, size_t limit) const {
    if (!row_count || !row_at) throw std::invalid_argument("incomplete virtual data source");
    AgentVirtualPage page;
    const auto count = row_count();
    if (from >= count || limit == 0) return page;
    const auto size = std::min({count - from, limit, page_size});
    page.rows.reserve(size);
    for (size_t offset = 0; offset < size; ++offset) page.rows.push_back(row_at(from + offset));
    if (size < count - from) page.from = from + size;
    return page;
}

AgentBridge::AgentBridge(std::string_view hir, std::string_view sidecar, AgentHost host,
                         uint64_t generation_base)
    : impl_(std::make_unique<Impl>(load_hir(hir, sidecar), std::move(host), generation_base)) {}

AgentBridge::AgentBridge(std::span<const uint8_t> kview, const ViewHostRegistry& registry,
                         bool sandbox_mode, std::string_view sidecar, AgentHost host,
                         uint64_t generation_base)
    : impl_(std::make_unique<Impl>(load_kview(kview, registry, sandbox_mode, sidecar),
                                   std::move(host), generation_base)) {}

AgentBridge::~AgentBridge() = default;

AgentHandle AgentBridge::mount(AgentMount mount) {
    const std::lock_guard lock(impl_->mutex);
    const auto schema = impl_->descriptor(mount.template_id, mount.structural_slot_id);
    if (!schema) throw std::invalid_argument("unknown agent descriptor");
    const auto parent = mount.parent ? impl_->live(*mount.parent) : nullptr;
    if (mount.parent && !parent) throw std::invalid_argument("stale agent parent");
    Impl::PeerKey peer_key{mount.parent, schema->descriptor.template_id,
                           schema->descriptor.structural_slot_id, mount.key};
    if (impl_->peer_index.contains(peer_key)) throw std::invalid_argument("duplicate agent mount key");
    if (impl_->next_generation == 0 ||
        (impl_->free_slots.empty() && impl_->slots.size() >= kNoIndex)) {
        throw std::overflow_error("agent handle space exhausted");
    }
    const auto index = impl_->free_slots.empty() ? uint32_t(impl_->slots.size()) : impl_->free_slots.back();
    const AgentHandle handle{index, impl_->next_generation++};
    auto policy = attenuate(parent ? parent->policy : Policy{}, *schema);
    auto node = std::make_shared<Node>(Node{handle, *schema, std::move(mount), std::move(policy)});
    try {
        for (auto& binding : node->binding.commands) {
            if (!declared_action(*node, binding.action)) throw std::invalid_argument("undeclared command action");
            const auto [entry, inserted] = node->commands.emplace(binding.action, 0);
            if (!inserted) throw std::invalid_argument("duplicate command action");
            entry->second = impl_->command_registry.add(std::move(binding.command));
        }
    } catch (...) {
        for (const auto& [action, registration] : node->commands) impl_->command_registry.remove(registration);
        throw;
    }
    node->binding.commands.clear();
    if (index == impl_->slots.size()) impl_->slots.push_back(node);
    else {
        impl_->free_slots.pop_back();
        impl_->slots[index] = node;
    }
    impl_->view.emplace(handle.generation, node);
    impl_->peer_index.emplace(std::move(peer_key), node);
    return handle;
}

bool AgentBridge::unmount(AgentHandle handle) {
    const std::lock_guard lock(impl_->mutex);
    const auto node = impl_->live(handle);
    if (!node) return false;
    std::vector<AgentHandle> retired;
    for (const auto& [generation, candidate] : impl_->view)
        if (impl_->within(*candidate, node)) retired.push_back(candidate->handle);
    for (const auto old : retired) {
        const auto& dead = *impl_->slots[old.idx];
        impl_->peer_index.erase({dead.binding.parent, dead.descriptor().template_id,
                                 dead.descriptor().structural_slot_id, dead.binding.key});
        for (const auto& [action, registration] : dead.commands)
            impl_->command_registry.remove(registration);
        impl_->view.erase(old.generation);
        impl_->slots[old.idx].reset();
        impl_->free_slots.push_back(old.idx);
    }
    return true;
}

bool AgentBridge::is_live(AgentHandle handle) const {
    const std::lock_guard lock(impl_->mutex);
    return bool(impl_->live(handle));
}

uint64_t AgentBridge::next_generation() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->next_generation;
}

std::optional<GhostPreviewOverlay> AgentBridge::ghost_preview() const {
    const std::lock_guard lock(impl_->mutex);
    return impl_->preview;
}

bool AgentBridge::cancel_ghost_preview() {
    std::optional<std::stop_source> stop;
    {
        const std::lock_guard lock(impl_->mutex);
        if (!impl_->preview_cancel || std::exchange(impl_->preview_cancel_requested, true)) return false;
        stop = impl_->preview_cancel;
    }
    stop->request_stop();
    return true;
}

CommandRegistry& AgentBridge::command_registry() noexcept { return impl_->command_registry; }

std::string AgentBridge::commands(std::string_view text) {
    const Impl::Turn turn(*impl_);
    if (!utf8(text)) return object_json({{"code", json_quote("invalid_structure")}});
    struct Target { CommandRegistration reg; const Node* node; const std::string* action; };
    std::vector<Target> targets;
    for (const auto& [generation, node] : impl_->view) {
        if (!node->policy.hidden && !node->policy.mask && !node->policy.denied && !node->commands.empty() &&
            node->binding.dispatch && impl_->include(*node, node->read())) {
            for (const auto& [action, registration] : node->commands)
                targets.push_back({registration, node.get(), &action});
        }
    }
    std::sort(targets.begin(), targets.end(), [](const Target& a, const Target& b) { return a.reg < b.reg; });
    std::vector<std::string> entries;
    for (const auto& command : impl_->command_registry.search(text)) {
        const auto target = std::lower_bound(targets.begin(), targets.end(), command.registration,
            [](const Target& t, CommandRegistration r) { return t.reg < r; });
        if (target == targets.end() || target->reg != command.registration ||
            (command.state.policy != Allow && command.state.policy != Confirm)) continue;
        const auto& node = *target->node;
        const auto& action = *target->action;
        const bool confirm = command.state.policy == Confirm || !node.policy.prompt.empty() || impl_->host.require_approval;
        entries.push_back(object_json({{"id", json_quote(command.id)}, {"label", json_quote(command.label)},
            {"shortcut", json_quote(command.shortcut)}, {"ref", json_quote(ref(node.handle))},
            {"action", json_quote(action)}, {"policy_kind", json_quote(confirm ? "Confirm" : "Allow")}}));
    }
    return object_json({{"commands", array_json(entries, std::identity{})}});
}

void AgentBridge::record_change(AgentHandle handle, std::optional<Literal> previous,
                                std::optional<Literal> value, ChangeMeta change) {
    const std::lock_guard lock(impl_->mutex);
    const auto node = impl_->live(handle);
    if (!node || node->policy.hidden || (node->policy.mask == Secret && change.source == ChangeSource::Agent)) return;
    const bool same_gesture = node->gesture && node->gesture->meta.source == change.source &&
                              node->gesture->meta.turn_id == change.turn_id;
    if (!change.committed) {
        if (!same_gesture) node->gesture = Node::Gesture{change, node->policy.mask ? std::nullopt : std::move(previous)};
        return;
    }
    if (same_gesture) previous = std::move(node->gesture->initial);
    node->gesture.reset();
    impl_->record(*node, impl_->field(*node), std::move(previous), std::move(value), change);
}

void AgentBridge::record_removal(AgentHandle item, AgentHandle collection, ChangeMeta change) {
    const std::lock_guard lock(impl_->mutex);
    const auto node = impl_->live(item);
    const auto owner = impl_->live(collection);
    if (!node || node->policy.hidden || !owner || node->binding.key.empty() ||
        item == collection || !impl_->within(*node, owner)) return;
    change.reason = ChangeReason::ItemRemoved;
    impl_->record(*node, impl_->field(*node), Literal{CodecId::Bool, 1, {}},
                  Literal{CodecId::Bool, 0, {}}, change, owner);
}

std::string AgentBridge::accessibility_tree_json() const {
    const auto inspect = impl_->host.inspect_accessibility;
    if (!inspect) return "null";
    const auto dispatch = impl_->host.dispatch_to_ui;
    if (!dispatch) return inspect();
    std::string result;
    dispatch([&] { result = inspect(); });
    return result;
}

std::string AgentBridge::snapshot() {
    const Impl::Turn turn(*impl_);
    std::vector<std::pair<NodePtr, AgentState>> entries;
    std::vector<std::vector<std::string>> closed;
    for (const auto& [generation, node] : impl_->view) {
        if (node->policy.hidden) continue;
        auto state = node->read();
        if (state.is_open == false && (node->descriptor().agent_flags & FLAG_REVEALS_CHILDREN) &&
            impl_->active(*node, state)) closed.push_back(disclosure_path(*node));
        if (impl_->include(*node, state)) entries.emplace_back(node, std::move(state));
    }
    std::ranges::stable_partition(entries, [&](const auto& entry) {
        return impl_->popup(*entry.first, entry.second);
    });
    std::vector<std::string> result;
    for (const auto& [node, state] : std::span(entries).first(std::min(snapshot_limit, entries.size()))) {
        result.push_back(impl_->entry(*node, state));
    }
    if (entries.size() > snapshot_limit) {
        result.push_back(object_json({{"ref", json_quote("more")}, {"component", json_quote("more")},
                                      {"more", std::to_string(entries.size() - snapshot_limit)}}));
    }
    if (!closed.empty()) {
        result.push_back(object_json({{"ref", json_quote("closed")}, {"component", json_quote("closed")},
            {"closed", array_json(closed, [](const auto& path) { return array_json(path, json_quote); })}}));
    }
    return array_json(result, std::identity{});
}

std::string AgentBridge::query(std::string_view request, std::stop_token cancel) {
    Impl::Turn turn(*impl_);
    AgentQuery query_request;
    try {
        const auto json = common::JsonReader(request).read();
        if (!object_shape(json, {"text", "kind", "within", "from", "closed", "probe_closed"}, false))
            throw std::invalid_argument("query shape");
        for (const auto& [key, value] : json.fields()) {
            if (key == "within") {
                query_request.within = parse_address(value);
                if (!query_request.within) throw std::invalid_argument("query within");
            } else if (key == "from") {
                const auto from = value.number<size_t>();
                if (!from) throw std::invalid_argument("query cursor");
                query_request.from = *from;
            } else if (key == "closed" || key == "probe_closed") {
                if (!value.is_bool()) throw std::invalid_argument("query closed");
                (key == "closed" ? query_request.closed : query_request.probe_closed) = value.flag();
            } else {
                if (!value.is_string() || !utf8(value.text_view())) throw std::invalid_argument("query text");
                (key == "text" ? query_request.text : query_request.kind) = value.text();
            }
        }
    } catch (const std::runtime_error&) {
        return object_json({{"code", json_quote("invalid_structure")}});
    } catch (const std::invalid_argument&) {
        return object_json({{"code", json_quote("invalid_structure")}});
    }
    return impl_->query(turn, query_request, cancel);
}

std::string AgentBridge::query(const AgentQuery& request, std::stop_token cancel) {
    Impl::Turn turn(*impl_);
    return impl_->query(turn, request, cancel);
}

std::string AgentBridge::Impl::query(Turn& turn, const AgentQuery& request, std::stop_token cancel) {
    if (cancel.stop_requested()) return object_json({{"code", json_quote("cancelled")}});
    NodePtr root;
    if (request.within) {
        const auto resolved = resolve(*request.within, {}, true);
        if (!resolved.code.empty()) {
            Fields fields{{"code", json_quote(resolved.code)}};
            if (resolved.code == "ambiguous_target") fields.emplace_back("candidates", candidates(resolved));
            return object_json(fields);
        }
        root = resolved.matches.front();
    }
    auto page = virtual_entries(request, root);
    if (!request.closed && !request.probe_closed)
        return page ? query_page_json(std::move(*page)) : query_entries(request, root);
    if (page && page->failure) return query_page_json(std::move(*page));

    const WordMatch match(request.text);
    bool has_virtual_page = page.has_value();
    auto result = std::move(page).value_or(QueryPage{});
    if (!has_virtual_page) {
        for (const auto& [generation, node] : view) {
            if (node->policy.hidden) continue;
            const auto state = node->read();
            if (within(*node, root) && matches_query(*node, state, request, match))
                result.entries.push_back({node->handle, entry(*node, state)});
        }
    }
    Disclosures temporary;
    // Parents mount before their children. Re-seek by generation after
    // disclosure so containers mounted lazily by the host can also be probed.
    uint64_t visited = 0;
    while (temporary.opened.size() < reveal_limit) {
        const auto next = view.upper_bound(visited);
        if (next == view.end()) break;
        const auto node = next->second;
        visited = next->first;
        if (cancel.stop_requested()) return object_json({{"code", json_quote("cancelled")}});
        if (node->policy.hidden || node->policy.denied || !node->binding.disclose ||
            !(node->descriptor().agent_flags & FLAG_REVEALS_CHILDREN) ||
            !(within(*node, root) || (root && within(*root, node)))) continue;
        const auto state = node->read();
        if (state.is_open != false || !active(*node, state)) continue;
        if (const auto failure = open(turn, temporary.opened.size(), node, temporary, cancel)) {
            auto details = failure->details;
            details.emplace_back("code", json_quote(failure->code));
            return object_json(details);
        }
        if (!has_virtual_page) {
            if (auto revealed = virtual_entries(request, root, true)) {
                if (revealed->failure) return query_page_json(std::move(*revealed));
                result = std::move(*revealed);
                has_virtual_page = true;
                continue;
            }
        }
        size_t sampled = 0;
        for (const auto& [generation, child] : view) {
            if (sampled == probe_sample_limit) break;
            if (child->policy.hidden || child == node || !within(*child, node) ||
                !within(*child, root)) continue;
            const auto state = child->read();
            if (!include(*child, state)) continue;
            ++sampled;
            if (!matches_query(*child, state, request, match)) continue;
            if (has_virtual_page && std::ranges::any_of(result.entries, [&](const auto& item) {
                    return item.handle == child->handle;
                })) continue;
            result.entries.push_back({child->handle, entry(*child, state), entry(*child, state, false)});
        }
    }
    temporary.rollback();
    return query_page_json(std::move(result));
}

std::string AgentBridge::act(std::string_view request, std::stop_token cancel) {
    Impl::Turn turn(*impl_, true);
    Receipt result{turn.id};
    Json json;
    try { json = common::JsonReader(request).read(); }
    catch (const std::runtime_error&) { return result.json({}, {}, Failure{"invalid_structure", {}}); }
    const auto steps_json = json.at("steps");
    if (!object_shape(json, {"steps"}) || !steps_json.is_array())
        return result.json({}, {}, Failure{"invalid_structure", {{"expected", json_quote("{steps: array}")}}});

    const auto steps = steps_json.items();
    std::vector<PreparedStep> preflight;
    preflight.reserve(steps.size());
    size_t i = 0;
    for (const auto step_json : steps) {
        auto step = impl_->prepare(step_json);
        if (const auto* failure = std::get_if<Failure>(&step)) return result.json({}, i, *failure);
        preflight.push_back(std::get<PreparedStep>(std::move(step)));
        ++i;
    }

    for (size_t index = 0; index < preflight.size(); ++index) {
        const auto& step = preflight[index];
        Disclosures temporary;
        const auto executed = impl_->execute(
            turn, index, step, temporary, cancel, reason_for(step.action, *step.node));
        if (executed.failure) {
            temporary.rollback();
            if (executed.committed) result.step(index, step, true, false);
            return result.json(impl_->receipt_values(result), index, executed.failure);
        }
        temporary.retain = true;
        for (const auto& item : temporary.opened) {
            if (!impl_->live(item.node->handle) || item.node->read().is_open != true) continue;
            result.reveals.push_back(object_json({{"index", std::to_string(index)},
                {"section_chain", array_json(disclosure_path(*item.node), json_quote)}}));
        }
        result.step(index, step, executed.committed, true);
    }
    return result.json(impl_->receipt_values(result));
}

std::string AgentBridge::observe(uint64_t after_id) {
    const Impl::Turn turn(*impl_);
    return impl_->changes_json(after_id, true);
}

std::string AgentBridge::history() {
    const Impl::Turn turn(*impl_);
    return impl_->changes_json(0, false);
}

std::string AgentBridge::undo_source(UndoSource source, std::stop_token cancel) {
    switch (source) {
        case UndoSource::Agent: {
            Impl::Turn turn(*impl_, true);
            return impl_->undo(turn, ChangeSource::Agent, cancel).json();
        }
    }
    throw std::invalid_argument("unknown undo source");
}

} // namespace kova::ui
