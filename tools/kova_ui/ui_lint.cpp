#include "ui_lint.hpp"

#include "ui_fmt.hpp"
#include "kova/obs/agent_stream.hpp"
#include "kova/sema/json.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace kova::ui_tool {
namespace fs = std::filesystem;
namespace {

using sema::Json;
using Tokens = std::vector<SourceToken>;
constexpr auto npos = std::string_view::npos;

struct Literal {
    size_t open, close;
    size_t name_index;
    size_t depth;
};

struct Field {
    size_t name, first, end;
};

struct Declaration {
    size_t open, close;
};

struct UiDeclarations {
    std::vector<Declaration> views, props;
    std::set<std::string, std::less<>> suspending;
};

struct Warning {
    std::string_view rule, code;
    std::string message;
    size_t offset, length;
    bool error = false;
};

size_t skip_group(const Tokens& tokens, size_t i) {
    const auto match = tokens[i].match;
    return match != npos && match > i ? match + 1 : i + 1;
}

UiDeclarations find_declarations(const Tokens& tokens) {
    UiDeclarations result;
    bool view = false, suspending = false;
    for (size_t i = 0; i < tokens.size();) {
        const auto word = tokens[i].text;
        if (word == "@" && i + 1 < tokens.size()) {
            ++i;
            while (i + 2 < tokens.size() && (tokens[i + 1].text == "." || tokens[i + 1].text == "::") &&
                   tokens[i + 2].kind == SourceTokenKind::Word) i += 2;
            view |= tokens[i].text == "view";
            suspending |= tokens[i].text == "may_suspend";
            ++i;
            if (i < tokens.size() && tokens[i].text == "(") i = skip_group(tokens, i);
            continue;
        }
        if (word == "pub" || word == "extern" || tokens[i].kind == SourceTokenKind::Literal) {
            ++i;
            continue;
        }
        if ((word == "fn" || word == "struct") && i + 1 < tokens.size() &&
            tokens[i + 1].kind == SourceTokenKind::Word) {
            const auto name = tokens[i + 1].text;
            if (word == "fn" && suspending) result.suspending.emplace(name);
            auto open = i + 2;
            for (; open < tokens.size(); open = skip_group(tokens, open)) {
                const auto token = tokens[open].text;
                if (token == "{" || token == "}" || token == ";" || token == "@" || token == "pub" ||
                    token == "struct" || token == "fn" || token == "extern") break;
            }
            if (open < tokens.size() && tokens[open].text == "{" && tokens[open].match != npos) {
                const Declaration declaration{open, tokens[open].match};
                if (word == "fn" && view) result.views.push_back(declaration);
                if (word == "struct" && name.ends_with("Props")) result.props.push_back(declaration);
                i = declaration.close + 1;
            } else {
                i = open;
            }
        } else {
            ++i;
        }
        view = suspending = false;
    }
    return result;
}

std::vector<Literal> props_literals(const Tokens& tokens, const Declaration& view) {
    std::vector<Literal> literals;
    std::vector<size_t> enclosing;
    for (auto open = view.open + 1; open < view.close; ++open) {
        const auto& token = tokens[open];
        if (token.text != "{" || token.match == npos) continue;
        auto head = open - 1;
        if (tokens[head].text == "]") {
            const auto bracket = tokens[head].match;
            if (bracket == npos || bracket == 0) continue;
            head = bracket - 1;
        }
        if (head == 0 || tokens[head].kind != SourceTokenKind::Word ||
            !tokens[head].text.ends_with("Props")) continue;
        constexpr std::string_view contexts[] = {"(", "[", ",", "=", ":", "{", "return", "=>"};
        if (std::ranges::find(contexts, tokens[head - 1].text) == std::end(contexts)) continue;
        while (!enclosing.empty() && enclosing.back() < open) enclosing.pop_back();
        literals.push_back({open, token.match, head, enclosing.size() + 1});
        enclosing.push_back(token.match);
    }
    return literals;
}

std::vector<Field> collect_fields(const Tokens& tokens, size_t open, size_t close) {
    std::vector<Field> fields;
    const auto add = [&](size_t first, size_t end) {
        while (first < end && (tokens[first].text == "pub" || tokens[first].text == "mut" ||
               tokens[first].text == "own")) ++first;
        if (first == end || tokens[first].kind != SourceTokenKind::Word) return;
        if (first + 1 < end && tokens[first + 1].text == ":") fields.push_back({first, first + 2, end});
        else fields.push_back({first, first, first + 1});
    };
    auto first = open + 1;
    for (auto i = first; i < close; i = skip_group(tokens, i)) {
        if (tokens[i].text != ",") continue;
        add(first, i);
        first = i + 1;
    }
    add(first, close);
    return fields;
}

size_t find_token(const Tokens& tokens, const Field& field, std::string_view word, bool top_level) {
    for (auto i = field.first; i < field.end; i = top_level ? skip_group(tokens, i) : i + 1) {
        if (tokens[i].text == word) return i;
    }
    return npos;
}

struct PropsLiteral {
    std::string_view type_name, owner_name;
    size_t type_index, open, close;
    std::vector<Field> fields;
};

std::vector<PropsLiteral> find_props_literals(const Tokens& tokens, size_t begin, size_t end) {
    std::vector<PropsLiteral> literals;
    for (auto i = begin; i < end; ++i) {
        const auto& type = tokens[i];
        if (type.kind != SourceTokenKind::Word || !type.text.ends_with("Props") ||
            i + 1 >= tokens.size())
            continue;
        auto open = i + 1;
        if ((tokens[open].text == "[" || tokens[open].text == "<") && tokens[open].match != npos)
            open = tokens[open].match + 1;
        if (open >= tokens.size() || tokens[open].text != "{" || tokens[open].match == npos)
            continue;
        PropsLiteral literal;
        literal.type_name = type.text;
        literal.type_index = i;
        literal.open = open;
        literal.close = tokens[open].match;
        if (i > 1 && tokens[i - 1].text == "(" && tokens[i - 2].kind == SourceTokenKind::Word)
            literal.owner_name = tokens[i - 2].text;
        literal.fields = collect_fields(tokens, literal.open, literal.close);
        literals.push_back(std::move(literal));
    }
    return literals;
}

std::optional<size_t> call_open(const Tokens& tokens, size_t i) {
    if (tokens[i].kind != SourceTokenKind::Word) return {};
    auto open = i + 1;
    if (open < tokens.size() && (tokens[open].text == "[" || tokens[open].text == "<") &&
        tokens[open].match != npos)
        open = tokens[open].match + 1;
    if (open >= tokens.size() || tokens[open].text != "(" || tokens[open].match == npos) return {};
    return open;
}

const Field* named_field(const Tokens& tokens, const std::vector<Field>& fields, std::string_view name) {
    const auto found = std::ranges::find_if(fields, [&](const auto& field) {
        return tokens[field.name].text == name;
    });
    return found == fields.end() ? nullptr : &*found;
}

std::string_view trim_label(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    return text;
}

struct DecodedString {
    std::string text;
    bool formatted = false;
};

DecodedString decode_string(std::string_view token) {
    DecodedString result;
    if (token.starts_with("f\"") || token.starts_with("f'")) {
        result.formatted = true;
        token.remove_prefix(1);
    }
    if (token.size() < 2 || (token.front() != '"' && token.front() != '\'')) return result;
    const auto quote = token.front();
    if (token.back() != quote) return result;
    token.remove_prefix(1);
    token.remove_suffix(1);
    result.text.reserve(token.size());
    for (size_t i = 0; i < token.size(); ++i) {
        if (token[i] != '\\' || i + 1 == token.size()) {
            result.text += token[i];
            continue;
        }
        switch (token[++i]) {
            case 'n': result.text += '\n'; break;
            case 'r': result.text += '\r'; break;
            case 't': result.text += '\t'; break;
            case '\\': result.text += '\\'; break;
            case '"': result.text += '"'; break;
            case '\'': result.text += '\''; break;
            default:
                result.text += '\\';
                result.text += token[i];
                break;
        }
    }
    if (result.formatted || result.text.find('{') != std::string::npos) result.formatted = true;
    return result;
}

size_t statement_end(const Tokens& tokens, std::string_view source, size_t begin, size_t limit);
size_t assignment_operator(const Tokens& tokens, std::string_view source, size_t begin,
                           size_t limit);

struct LabelValue {
    std::string text;
    size_t token = npos;
    bool present = false;
    bool literal = false;
};

using ConstantLabels = std::map<std::string, LabelValue, std::less<>>;

bool constant_path(const Tokens& tokens, size_t first, size_t end) {
    bool word = false;
    for (auto i = first; i < end; ++i) {
        if (tokens[i].kind == SourceTokenKind::Word) word = true;
        else if (tokens[i].text != "." && tokens[i].text != "::") return false;
    }
    return word;
}

std::string_view path_name(const Tokens& tokens, size_t first, size_t end) {
    for (auto i = end; i > first; --i) {
        if (tokens[i - 1].kind == SourceTokenKind::Word) return tokens[i - 1].text;
    }
    return {};
}

LabelValue static_label(const Tokens& tokens, const Field& field,
                        const ConstantLabels* constants = nullptr) {
    LabelValue result;
    auto first = field.first;
    auto end = field.end;
    while (first < end && tokens[first].text == "(" && tokens[first].match != npos &&
           tokens[first].match + 1 == end) {
        ++first;
        --end;
    }
    result.present = first < end;
    if (!result.present) return result;

    if (end == first + 1 && tokens[first].kind == SourceTokenKind::Literal) {
        const auto decoded = decode_string(tokens[first].text);
        if (!decoded.text.empty() || tokens[first].text.starts_with("\"") ||
            tokens[first].text.starts_with("f\"")) {
            result.text = decoded.text;
            result.token = first;
            result.present = !trim_label(result.text).empty();
            result.literal = !decoded.formatted;
            return result;
        }
    }

    if (constants && constant_path(tokens, first, end)) {
        const auto found = constants->find(std::string(path_name(tokens, first, end)));
        if (found != constants->end()) {
            result.text = found->second.text;
            result.token = first;
            result.present = found->second.present;
            result.literal = found->second.literal;
            return result;
        }
    }

    for (auto i = first; i < end; ++i) {
        if (tokens[i].kind != SourceTokenKind::Literal) continue;
        const auto decoded = decode_string(tokens[i].text);
        if (decoded.text.empty() && !tokens[i].text.starts_with("\"") &&
            !tokens[i].text.starts_with("f\""))
            continue;
        result.text = decoded.text;
        result.token = i;
        break;
    }
    return result;
}

ConstantLabels collect_literal_constants(const Tokens& tokens, std::string_view source) {
    ConstantLabels constants;
    for (size_t pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].text != "const" || i + 1 >= tokens.size() ||
                tokens[i + 1].kind != SourceTokenKind::Word)
                continue;
            const auto name = i + 1;
            const auto assignment = assignment_operator(tokens, source, name + 1, tokens.size());
            if (assignment == npos || assignment + 1 >= tokens.size()) continue;
            const auto first = assignment + 1;
            const auto last = statement_end(tokens, source, first, tokens.size());
            const auto value = static_label(tokens, {name, first, last},
                                            pass == 0 ? nullptr : &constants);
            if (value.literal) constants[std::string(tokens[name].text)] = value;
        }
    }
    return constants;
}

LabelValue named_label(const Tokens& tokens, const std::vector<Field>& fields,
                       std::initializer_list<std::string_view> names,
                       const ConstantLabels* constants = nullptr) {
    for (const auto name : names) {
        if (const auto* field = named_field(tokens, fields, name))
            return static_label(tokens, *field, constants);
    }
    return {};
}

bool accessibility_name(const Tokens& tokens, const PropsLiteral& literal,
                        const ConstantLabels& constants) {
    constexpr std::string_view names[] = {
        "aria_label", "a11y_label", "accessibility_label", "accessible_name",
    };
    for (const auto& field : literal.fields) {
        const auto field_name = tokens[field.name].text;
        if (field_name == "children") continue;
        if (std::ranges::find(names, field_name) != std::end(names)) {
            if (static_label(tokens, field, &constants).present) return true;
        }
        for (auto i = field.first; i < field.end; ++i) {
            if (std::ranges::find(names, tokens[i].text) == std::end(names)) continue;
            const auto colon = find_token(tokens, {i, i + 1, field.end}, ":", false);
            if (colon == npos) continue;
            auto end = colon + 1;
            while (end < field.end && tokens[end].text != ",") ++end;
            if (static_label(tokens, {i, colon + 1, end}, &constants).present) return true;
        }
    }
    return false;
}

bool known_control(std::string_view name) {
    constexpr std::string_view controls[] = {
        "Button", "Input", "Select", "Switch", "Tabs", "Dialog", "Menu", "Popover",
        "Tree", "DataTable", "Checkbox", "RadioGroup", "Slider", "Combobox", "ComboBox",
        "PasswordInput", "OtpInput",
    };
    return std::ranges::find(controls, name) != std::end(controls);
}

bool layout_primitive(std::string_view name) {
    constexpr std::string_view controls[] = {
        "View", "Column", "Row", "Container", "Text", "Image", "Scroll", "VirtualList",
        "Canvas", "GpuView", "Overlay", "When", "Each", "Field", "FieldSet", "Section",
    };
    return std::ranges::find(controls, name) != std::end(controls);
}

bool action_field(std::string_view name) { return name.starts_with("on_"); }

bool has_action(const Tokens& tokens, const PropsLiteral& literal) {
    return std::ranges::any_of(literal.fields, [&](const auto& field) {
        return action_field(tokens[field.name].text);
    });
}

std::optional<size_t> policy_token(const Tokens& tokens, const std::vector<Field>& fields,
                                   std::string_view policy) {
    for (const auto& field : fields) {
        const auto name = tokens[field.name].text;
        if (name != "agent" && name != "agent_policy" && name != "policy") continue;
        for (auto i = field.first; i < field.end; ++i) {
            if (tokens[i].text == policy) return i;
        }
    }
    return {};
}

bool hidden_policy(const Tokens& tokens, const std::vector<Field>& fields) {
    return policy_token(tokens, fields, "Hidden").has_value();
}

bool section_owner(std::string_view owner, std::string_view type) {
    constexpr std::string_view sections[] = {
        "FieldSet", "FieldSetProps", "Section", "SectionProps", "Accordion", "AccordionProps",
        "Tabs", "TabsProps",
    };
    return std::ranges::find(sections, owner) != std::end(sections) ||
        std::ranges::find(sections, type) != std::end(sections);
}

bool field_owner(std::string_view owner, std::string_view type) {
    constexpr std::string_view fields[] = {
        "Field", "FieldProps", "FieldSet", "FieldSetProps", "FormField", "FormFieldProps",
        "Section", "SectionProps",
    };
    return std::ranges::find(fields, owner) != std::end(fields) ||
        std::ranges::find(fields, type) != std::end(fields);
}

bool keyed_row_owner(std::string_view owner, std::string_view type) {
    return owner == "Each" || owner == "VirtualList" ||
        type == "EachProps" || type.starts_with("VirtualListProps");
}

char fold_latin1(uint32_t codepoint) {
    if (codepoint >= 0x00c0 && codepoint <= 0x00c5) return 'a';
    if (codepoint >= 0x00c8 && codepoint <= 0x00cb) return 'e';
    if (codepoint >= 0x00cc && codepoint <= 0x00cf) return 'i';
    if (codepoint >= 0x00d2 && codepoint <= 0x00d6) return 'o';
    if (codepoint >= 0x00d9 && codepoint <= 0x00dc) return 'u';
    if (codepoint >= 0x00e0 && codepoint <= 0x00e5) return 'a';
    if (codepoint >= 0x00e8 && codepoint <= 0x00eb) return 'e';
    if (codepoint >= 0x00ec && codepoint <= 0x00ef) return 'i';
    if (codepoint >= 0x00f2 && codepoint <= 0x00f6) return 'o';
    if (codepoint >= 0x00f9 && codepoint <= 0x00fc) return 'u';
    switch (codepoint) {
        case 0x00c7: case 0x00e7: return 'c';
        case 0x00d0: case 0x00f0: return 'd';
        case 0x00d1: case 0x00f1: return 'n';
        case 0x00d8: case 0x00f8: return 'o';
        case 0x00dd: case 0x00fd: case 0x00ff: return 'y';
        case 0x00de: case 0x00fe: return 't';
        case 0x00df: return 's';
        case 0x00c6: case 0x00e6: return 'a';
        case 0x00d7: case 0x00f7: return 0;
        default: return 0;
    }
}

std::string normalize_label(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    bool separator = false;
    for (size_t i = 0; i < text.size();) {
        const auto ch = static_cast<unsigned char>(text[i]);
        if (ch < 0x80) {
            if (std::isalnum(ch)) {
                if (separator && !normalized.empty()) normalized += ' ';
                separator = false;
                normalized += static_cast<char>(std::tolower(ch));
            } else {
                separator = !normalized.empty();
            }
            ++i;
            continue;
        }
        const auto length = (ch & 0xe0) == 0xc0 ? 2 : (ch & 0xf0) == 0xe0 ? 3 : 4;
        if (i + length > text.size()) break;
        const auto codepoint =
            length == 2 ? ((ch & 0x1f) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3f)
            : length == 3 ? ((ch & 0x0f) << 12) |
                ((static_cast<unsigned char>(text[i + 1]) & 0x3f) << 6) |
                (static_cast<unsigned char>(text[i + 2]) & 0x3f)
            : 0;
        if (length == 2 && codepoint >= 0x00c0 && codepoint <= 0x00ff) {
            const auto folded = fold_latin1(codepoint);
            if (folded) {
                if (separator && !normalized.empty()) normalized += ' ';
                separator = false;
                normalized += folded;
                i += length;
                continue;
            }
        }
        if (codepoint >= 0x0300 && codepoint <= 0x036f) {
            i += length;
            continue;
        }
        if (separator && !normalized.empty()) normalized += ' ';
        separator = false;
        normalized.append(text.substr(i, length));
        i += length;
    }
    return normalized;
}

bool has_key(const Tokens& tokens, const PropsLiteral& literal) {
    return named_field(tokens, literal.fields, "key") != nullptr;
}

bool line_break_between(const Tokens& tokens, std::string_view source, size_t left, size_t right) {
    const auto begin = tokens[left].offset + tokens[left].text.size();
    const auto end = tokens[right].offset;
    return begin <= end && source.substr(begin, end - begin).find('\n') != std::string_view::npos;
}

bool expression_continues(std::string_view previous, std::string_view next) {
    constexpr std::string_view continuations[] = {
        "=", "=>", "->", ":", ".", "::", ",", "+", "-", "*", "/", "%", "|", "&",
        "<", ">", "orelse", "else", "catch",
    };
    return std::ranges::find(continuations, previous) != std::end(continuations) ||
        std::ranges::find(continuations, next) != std::end(continuations);
}

size_t statement_end(const Tokens& tokens, std::string_view source, size_t begin, size_t limit) {
    for (auto i = begin; i < limit;) {
        if (tokens[i].text == ";") return i;
        if (i > begin && line_break_between(tokens, source, i - 1, i) &&
            !expression_continues(tokens[i - 1].text, tokens[i].text))
            return i;
        i = skip_group(tokens, i);
    }
    return limit;
}

size_t assignment_operator(const Tokens& tokens, std::string_view source, size_t begin,
                           size_t limit) {
    for (auto i = begin; i < limit;) {
        if (tokens[i].text == "=") return i;
        if (i > begin && line_break_between(tokens, source, i - 1, i) &&
            !expression_continues(tokens[i - 1].text, tokens[i].text))
            return npos;
        i = skip_group(tokens, i);
    }
    return npos;
}

using LocalBindings = std::map<std::string, std::vector<Field>, std::less<>>;

LocalBindings collect_local_bindings(const Tokens& tokens, std::string_view source, size_t begin,
                                     size_t end) {
    LocalBindings bindings;
    for (auto i = begin; i < end; ++i) {
        if (tokens[i].text != "let") continue;
        auto name = i + 1;
        if (name < end && tokens[name].text == "mut") ++name;
        if (name >= end || tokens[name].kind != SourceTokenKind::Word) continue;
        const auto assignment = assignment_operator(tokens, source, name + 1, end);
        if (assignment == npos || assignment + 1 >= end) continue;
        const auto first = assignment + 1;
        const auto last = statement_end(tokens, source, first, end);
        bindings[std::string(tokens[name].text)].push_back({name, first, last});
    }
    return bindings;
}

struct SensitiveFacts {
    std::set<std::string, std::less<>> fields, types;
};

SensitiveFacts sensitive_facts(const Tokens& tokens) {
    SensitiveFacts facts;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].text != "@" || i + 1 >= tokens.size()) continue;
        auto marker = i + 1;
        while (marker + 2 < tokens.size() &&
               (tokens[marker + 1].text == "." || tokens[marker + 1].text == "::") &&
               tokens[marker + 2].kind == SourceTokenKind::Word)
            marker += 2;
        if (tokens[marker].text != "sensitive") continue;
        for (auto j = marker + 1; j < tokens.size() && j <= marker + 8; ++j) {
            if (tokens[j].text == "struct" || tokens[j].text == "enum") {
                if (j + 1 < tokens.size() && tokens[j + 1].kind == SourceTokenKind::Word)
                    facts.types.emplace(tokens[j + 1].text);
                break;
            }
            if (tokens[j].text == ":") {
                if (j > marker + 1 && tokens[j - 1].kind == SourceTokenKind::Word)
                    facts.fields.emplace(tokens[j - 1].text);
                break;
            }
            if (tokens[j].text == "," || tokens[j].text == ";" || tokens[j].text == "}") break;
        }
    }
    return facts;
}

bool range_references_sensitive(const Tokens& tokens, size_t begin, size_t end,
                                const SensitiveFacts& facts, const LocalBindings& bindings,
                                std::set<std::string_view, std::less<>>& resolving) {
    for (auto i = begin; i < end; ++i) {
        if (tokens[i].kind != SourceTokenKind::Word) continue;
        if (facts.fields.contains(tokens[i].text) || facts.types.contains(tokens[i].text))
            return true;
        const auto binding = bindings.find(std::string(tokens[i].text));
        if (binding == bindings.end() || !resolving.emplace(tokens[i].text).second) continue;
        for (const auto& value : binding->second) {
            if (range_references_sensitive(tokens, value.first, value.end, facts, bindings,
                                           resolving)) {
                resolving.erase(tokens[i].text);
                return true;
            }
        }
        resolving.erase(tokens[i].text);
    }
    return false;
}

bool references_sensitive(const Tokens& tokens, const PropsLiteral& literal,
                          const SensitiveFacts& facts, const LocalBindings& bindings) {
    std::set<std::string_view, std::less<>> resolving;
    for (const auto& field : literal.fields) {
        if (range_references_sensitive(tokens, field.first, field.end, facts, bindings, resolving))
            return true;
    }
    return false;
}

std::pair<size_t, size_t> policy_span(const Tokens& tokens, const std::vector<Field>& fields) {
    for (const auto& field : fields) {
        const auto name = tokens[field.name].text;
        if (name != "agent" && name != "agent_policy" && name != "policy") continue;
        for (auto i = field.first; i < field.end; ++i) {
            if (tokens[i].text != "Allow") continue;
            auto first = i;
            if (i >= 2 && tokens[i - 1].text == "." && tokens[i - 2].kind == SourceTokenKind::Word)
                first = i - 2;
            else if (i >= 1 && tokens[i - 1].text == ".")
                first = i - 1;
            return {tokens[first].offset,
                    tokens[i].offset + tokens[i].text.size() - tokens[first].offset};
        }
    }
    return {npos, 0};
}

bool keyed_list(std::string_view name) { return name == "EachProps" || name == "VirtualListProps"; }

bool has_key(const Tokens& tokens, const std::vector<Field>& fields) {
    return std::ranges::any_of(fields, [&](const auto& field) { return tokens[field.name].text == "key"; });
}

void add_warning(std::vector<Warning>& warnings, std::string_view rule, std::string_view code,
                 std::string message, const SourceToken& token, size_t length = 0, bool error = false) {
    warnings.push_back(
        {rule, code, std::move(message), token.offset, length ? length : token.text.size(), error});
}

void add_span(std::vector<Warning>& warnings, std::string_view rule, std::string_view code,
              std::string message, size_t offset, size_t length, bool error = false) {
    warnings.push_back({rule, code, std::move(message), offset, length, error});
}

void lint_handlers(const Tokens& tokens, const std::vector<Field>& fields, std::vector<Warning>& warnings) {
    for (const auto& field : fields) {
        const auto& name = tokens[field.name];
        if (!name.text.starts_with("on_")) continue;
        const auto arrow = find_token(tokens, field, "->", true);
        if (arrow == npos || arrow + 1 >= field.end || tokens[arrow + 1].text == "void") continue;
        add_warning(warnings, "ui-non-void-handler", "W1222",
            "`" + std::string(name.text) + "` returns `" + std::string(tokens[arrow + 1].text) +
            "`; event handlers must return `void`. Move blocking guards into a "
            "reactive `Rx[bool]` property such as `can_pop`.", name);
    }
}

void lint_props(const Tokens& tokens, const Literal& literal, std::vector<Warning>& warnings) {
    const auto& name = tokens[literal.name_index];
    const auto fields = collect_fields(tokens, literal.open, literal.close);
    if (literal.depth > 4) {
        add_warning(warnings, "ui-max-nesting-depth", "W1220",
            "View nesting depth " + std::to_string(literal.depth) +
            " exceeds 4; extract a named private `@view` helper function.", name);
    }
    if (keyed_list(name.text) && !has_key(tokens, fields)) {
        add_warning(warnings, "ui-missing-list-key", "W1223",
            "`" + std::string(name.text) + "` requires a stable `key:` field so "
            "dynamic lists rebuild by identity.", name);
    }
    for (const auto& field : fields) {
        const auto field_name = tokens[field.name].text;
        if (field_name == "children" && !keyed_list(name.text)) {
            for (const auto loop : {"for", "while"}) {
                const auto found = find_token(tokens, field, loop, false);
                if (found == npos) continue;
                add_warning(warnings, "ui-missing-list-key", "W1223",
                    "Loop-built `children` has no stable key; use `Each` or "
                    "`VirtualList` with a `key:` field.", tokens[found]);
                break;
            }
        }
        if (field_name.starts_with("on_")) continue;
        for (const auto compute : {"match", "for", "while"}) {
            const auto found = find_token(tokens, field, compute, true);
            if (found == npos) continue;
            add_warning(warnings, "ui-inline-complex-compute", "W1221",
                "Inline `" + std::string(compute) + "` in a Props field; hoist it to "
                "`let xxx = memo(|| ...)` at the top of the `@view` function.", tokens[found]);
            break;
        }
    }
    lint_handlers(tokens, fields, warnings);
}

LabelValue nested_collection_label(const Tokens& tokens, const PropsLiteral& literal,
                                   const ConstantLabels& constants) {
    for (const auto& field : literal.fields) {
        const auto name = tokens[field.name].text;
        if (name != "items" && name != "columns" && name != "nodes" && name != "options") continue;
        for (auto i = field.first; i < field.end; ++i) {
            if (tokens[i].text != "label" && tokens[i].text != "title") continue;
            if (i + 1 >= field.end || tokens[i + 1].text != ":") continue;
            auto end = i + 2;
            while (end < field.end && tokens[end].text != ",") ++end;
            auto label = static_label(tokens, {i, i + 2, end}, &constants);
            if (label.present) return label;
        }
    }
    return {};
}

LabelValue control_label(const Tokens& tokens, const PropsLiteral& literal,
                         const ConstantLabels& constants) {
    auto label = named_label(tokens, literal.fields, {"label", "title"}, &constants);
    if (!label.present) label = nested_collection_label(tokens, literal, constants);
    return label;
}

struct CallableIndex {
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> impl_methods;
    struct ImplRange {
        std::string_view type;
        size_t open, close;
    };
    std::vector<ImplRange> impls;
};

CallableIndex collect_callables(const Tokens& tokens) {
    CallableIndex result;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i].text == "fn" && i + 1 < tokens.size() &&
            tokens[i + 1].kind == SourceTokenKind::Word)
            continue;
        if (tokens[i].text != "impl") continue;
        auto type = i + 1;
        if (type < tokens.size() && tokens[type].text == "[" && tokens[type].match != npos)
            type = tokens[type].match + 1;
        while (type < tokens.size() && tokens[type].text == "[") {
            if (tokens[type].match == npos) break;
            type = tokens[type].match + 1;
        }
        if (type >= tokens.size() || tokens[type].kind != SourceTokenKind::Word) continue;
        const auto type_name = tokens[type].text;
        auto open = type + 1;
        while (open < tokens.size() && tokens[open].text != "{") ++open;
        if (open >= tokens.size() || tokens[open].match == npos) continue;
        auto& methods = result.impl_methods[std::string(type_name)];
        result.impls.push_back({type_name, open, tokens[open].match});
        for (auto j = open + 1; j < tokens[open].match; ++j) {
            if (tokens[j].text == "fn" && j + 1 < tokens.size() &&
                tokens[j + 1].kind == SourceTokenKind::Word)
                methods.emplace(tokens[j + 1].text);
        }
    }
    return result;
}

struct ActionRef {
    std::string name;
    std::string qualifier;
    size_t token = npos;
};

std::vector<ActionRef> action_refs(const Tokens& tokens, const Field& field) {
    std::vector<ActionRef> actions;
    auto first = field.first;
    auto end = field.end;
    for (auto i = first; i < end; ++i) {
        if (tokens[i].text != "[") continue;
        first = i + 1;
        end = tokens[i].match == npos ? end : tokens[i].match;
        break;
    }
    for (auto start = first; start < end;) {
        auto close = start;
        while (close < end && tokens[close].text != ",") close = skip_group(tokens, close);
        ActionRef action;
        std::vector<size_t> words;
        for (auto i = start; i < close; ++i) {
            if (tokens[i].kind == SourceTokenKind::Literal && tokens[i].text.starts_with("\"")) {
                const auto decoded = decode_string(tokens[i].text);
                action.name = decoded.text;
                action.token = i;
            } else if (tokens[i].kind == SourceTokenKind::Word && tokens[i].text != "Some" &&
                       tokens[i].text != "Option" && tokens[i].text != "AgentAction") {
                words.push_back(i);
            }
        }
        if (action.name.empty() && !words.empty()) {
            action.name = tokens[words.back()].text;
            action.token = words.back();
            if (words.size() >= 2 &&
                (tokens[words[words.size() - 2] + 1].text == "." ||
                 tokens[words[words.size() - 2] + 1].text == "::"))
                action.qualifier = tokens[words[words.size() - 2]].text;
        }
        if (!action.name.empty()) actions.push_back(std::move(action));
        start = close < end ? close + 1 : end;
    }
    return actions;
}

std::optional<std::string> associated_controller(const Tokens& tokens,
                                                 const CallableIndex& callables,
                                                 const std::vector<Field>& fields,
                                                 size_t spec_token) {
    for (const auto name : {"controller", "controller_type", "owner_controller"}) {
        const auto* field = named_field(tokens, fields, name);
        if (!field) continue;
        for (auto i = field->first; i < field->end; ++i) {
            if (tokens[i].kind == SourceTokenKind::Word &&
                callables.impl_methods.contains(std::string(tokens[i].text)))
                return std::string(tokens[i].text);
        }
        for (auto i = field->end; i > field->first; --i) {
            const auto& word = tokens[i - 1];
            if (word.kind == SourceTokenKind::Word && word.text.ends_with("Controller"))
                return std::string(word.text);
        }
    }

    if (spec_token != npos) {
        const auto spec = tokens[spec_token].text;
        constexpr std::string_view suffix = "AgentSpec";
        if (spec.ends_with(suffix) && spec.size() > suffix.size()) {
            const auto base = spec.substr(0, spec.size() - suffix.size());
            if (base.ends_with("Controller") &&
                callables.impl_methods.contains(std::string(base)))
                return std::string(base);
            auto controller = std::string(base);
            controller += "Controller";
            if (callables.impl_methods.contains(controller)) return controller;
            if (callables.impl_methods.contains(std::string(base))) return std::string(base);
        }
    }

    for (const auto& impl : callables.impls) {
        if (spec_token > impl.open && spec_token < impl.close) return std::string(impl.type);
    }
    return {};
}

bool field_has_reader(const Tokens& tokens, const Field& field) {
    for (auto i = field.first; i < field.end; ++i) {
        const auto& text = tokens[i].text;
        if (text == "None" || text == "null" || text == "Some" || text == "Option") continue;
        if (tokens[i].kind == SourceTokenKind::Word || tokens[i].kind == SourceTokenKind::Literal ||
            text == "|")
            return true;
    }
    return false;
}

void lint_agent_specs(const Tokens& tokens, std::vector<Warning>& warnings) {
    const auto callables = collect_callables(tokens);
    for (size_t i = 0; i < tokens.size(); ++i) {
        bool annotation = false;
        if (tokens[i].text == "agent" || tokens[i].text == "agent_spec") {
            auto path = i;
            while (path >= 2 && (tokens[path - 1].text == "." || tokens[path - 1].text == "::") &&
                   tokens[path - 2].kind == SourceTokenKind::Word)
                path -= 2;
            annotation = path > 0 && tokens[path - 1].text == "@" && i + 1 < tokens.size() &&
                (tokens[i + 1].text == "(" || tokens[i + 1].text == "{");
        }
        const bool named = tokens[i].text == "AgentSpec" || tokens[i].text.ends_with("AgentSpec");
        if (!annotation && !named) continue;
        if (i > 1 && (tokens[i - 1].text == "struct" ||
                      (tokens[i - 2].text == "struct" && tokens[i - 1].text == "pub")))
            continue;
        auto open = annotation ? i + 1 : i + 1;
        if (open >= tokens.size() || (tokens[open].text != "{" && tokens[open].text != "(") ||
            tokens[open].match == npos)
            continue;
        const auto close = tokens[open].match;
        const auto fields = collect_fields(tokens, open, close);
        const Field* actions = named_field(tokens, fields, "actions");
        if (!actions) actions = named_field(tokens, fields, "action_names");
        if (!actions) actions = named_field(tokens, fields, "agent_actions");
        const auto controller =
            associated_controller(tokens, callables, fields, named ? i : npos);
        if (actions) {
            for (const auto& action : action_refs(tokens, *actions)) {
                bool valid = false;
                if (!action.qualifier.empty()) {
                    const auto impl = callables.impl_methods.find(action.qualifier);
                    valid = impl != callables.impl_methods.end() &&
                        impl->second.contains(action.name) &&
                        (!controller || action.qualifier == *controller);
                } else if (controller) {
                    const auto impl = callables.impl_methods.find(*controller);
                    valid = impl != callables.impl_methods.end() &&
                        impl->second.contains(action.name);
                }
                if (valid || action.token == npos) continue;
                add_warning(warnings, "ui-agent-invalid-spec", "W1227",
                    "`AgentSpec` action `" + action.name +
                    "` is not declared by the associated `Controller`" +
                    (controller ? " `" + *controller + "`" : std::string{}) + ".",
                    tokens[action.token]);
            }
        }
        if (const auto* closed = named_field(tokens, fields, "closed")) {
            bool is_closed = false;
            for (auto j = closed->first; j < closed->end; ++j)
                is_closed |= tokens[j].text == "true";
            if (!is_closed) continue;
            bool domain = false;
            for (const auto name : {"domain", "value_domain", "enum_domain", "enum_values",
                                    "closed_domain", "options", "values"}) {
                if (const auto* field = named_field(tokens, fields, name)) {
                    domain |= field_has_reader(tokens, *field);
                }
            }
            if (const auto* items = named_field(tokens, fields, "items"))
                domain |= field_has_reader(tokens, *items);
            if (const auto* items = named_field(tokens, fields, "items_reader"))
                domain |= field_has_reader(tokens, *items);
            if (!domain) {
                add_warning(warnings, "ui-agent-invalid-spec", "W1227",
                    "`AgentSpec.closed` requires a static enum domain or an `items` reader.",
                    tokens[closed->name]);
            }
        }
    }
}

struct LabelOccurrence {
    size_t control_token;
    size_t label_token;
    std::string canonical;
    std::string section;
};

void lint_agent_surface(const Tokens& tokens, std::string_view source,
                        const UiDeclarations& declarations, std::vector<Warning>& warnings) {
    const auto sensitive = sensitive_facts(tokens);
    const auto constants = collect_literal_constants(tokens, source);
    for (const auto& view : declarations.views) {
        const auto bindings = collect_local_bindings(tokens, source, view.open + 1, view.close);
        const auto literals = find_props_literals(tokens, view.open + 1, view.close);
        for (const auto& literal : literals) {
            const auto policy = policy_span(tokens, literal.fields);
            if (policy.first == npos) continue;
            const bool password =
                literal.owner_name == "PasswordInput" || literal.owner_name == "OtpInput";
            if (!password && !references_sensitive(tokens, literal, sensitive, bindings)) continue;
            add_span(warnings, "ui-sensitive-exposed", "E_UI_SENSITIVE_EXPOSED",
                "sensitive UI data cannot use an explicit `AgentPolicy.Allow`; "
                "use `Secret` or `Hidden`.",
                policy.first, policy.second, true);
        }
        std::vector<LabelOccurrence> labelled;
        for (auto i = view.open + 1; i < view.close; ++i) {
            const auto open = call_open(tokens, i);
            if (!open) continue;
            const auto props = std::ranges::find_if(literals, [&](const auto& literal) {
                return literal.type_index == *open + 1;
            });
            if (props == literals.end()) continue;
            const auto name = tokens[i].text;
            if (!known_control(name) && (layout_primitive(name) || !has_action(tokens, *props)))
                continue;

            std::vector<const PropsLiteral*> ancestors;
            for (const auto& literal : literals) {
                if (literal.open < i && i < literal.close) ancestors.push_back(&literal);
            }
            std::ranges::sort(ancestors, {}, &PropsLiteral::open);

            bool hidden = hidden_policy(tokens, props->fields);
            bool in_keyed_rows = false;
            LabelValue field_label;
            std::string section;
            for (const auto* ancestor : ancestors) {
                hidden |= hidden_policy(tokens, ancestor->fields);
                if (keyed_row_owner(ancestor->owner_name, ancestor->type_name) && has_key(tokens, *ancestor))
                    in_keyed_rows = true;
                if (field_owner(ancestor->owner_name, ancestor->type_name)) {
                    const auto label =
                        named_label(tokens, ancestor->fields, {"label", "title"}, &constants);
                    if (label.present) field_label = label;
                }
                if (section_owner(ancestor->owner_name, ancestor->type_name)) {
                    const auto label =
                        named_label(tokens, ancestor->fields, {"label", "title"}, &constants);
                    if (!section.empty()) section += '/';
                    section += label.present ? normalize_label(label.text) : std::string{"<section>"};
                }
            }

            auto label = control_label(tokens, *props, constants);
            if (!label.present) label = field_label;
            if (!hidden && !label.present && !accessibility_name(tokens, *props, constants)) {
                add_warning(warnings, "ui-agent-unnamed-control", "W1225",
                    "`" + std::string(name) +
                    "` has no visible label, accessibility name, or named `Field`; "
                    "add a semantic label or mark it `AgentPolicy.Hidden`.",
                    tokens[i]);
            }
            if (!hidden && label.present && label.literal && !in_keyed_rows) {
                labelled.push_back({i, label.token, normalize_label(label.text), section});
            }
        }

        std::map<std::tuple<size_t, std::string, std::string>, std::vector<const LabelOccurrence*>> groups;
        for (const auto& occurrence : labelled) {
            if (occurrence.canonical.empty()) continue;
            groups[{view.open, occurrence.section, occurrence.canonical}].push_back(&occurrence);
        }
        for (const auto& [key, group] : groups) {
            if (group.size() < 2) continue;
            for (const auto* occurrence : group) {
                add_warning(warnings, "ui-agent-ambiguous-label", "W1226",
                    "multiple interactive controls in this section share the label `" +
                    occurrence->canonical + "`; add a verb or object qualifier.",
                    tokens[occurrence->label_token]);
            }
        }
    }
    lint_agent_specs(tokens, warnings);
}

struct StaticNumber {
    double value;
    size_t offset, length;
};

std::optional<StaticNumber> static_number(const Tokens& tokens, const Field* field) {
    if (!field || field->first >= field->end) return {};
    auto first = field->first;
    const bool negative = tokens[first].text == "-";
    if (negative) ++first;
    if (first + 1 != field->end || tokens[first].kind != SourceTokenKind::Literal) return {};
    const auto& token = tokens[first];
    auto text = std::string(token.text);
    std::erase(text, '_');
    const char* end = text.data() + text.size();
    double number = 0;
    if (text.size() > 2 && text[0] == '0' && std::string_view("xXoObB").find(text[1]) != npos) {
        const int base = text[1] == 'x' || text[1] == 'X' ? 16
                       : text[1] == 'o' || text[1] == 'O' ? 8 : 2;
        uint64_t integer;
        const auto result = std::from_chars(text.data() + 2, end, integer, base);
        if (result.ec != std::errc{} || result.ptr != end) return {};
        number = static_cast<double>(integer);
    } else {
        const auto result = std::from_chars(text.data(), end, number);
        if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(number)) return {};
    }
    const auto start = tokens[field->first].offset;
    return StaticNumber{negative ? -number : number, start, token.offset + token.text.size() - start};
}

std::vector<Field> inline_fields(const Tokens& tokens, const Field* field) {
    if (!field || field->first >= field->end) return {};
    const auto open = field->first + 1;
    if (open >= field->end || tokens[open].text != "{" || tokens[open].match + 1 != field->end) return {};
    return collect_fields(tokens, open, tokens[open].match);
}

bool touch_control(std::string_view name) {
    constexpr std::string_view controls[] = {
        "Button", "Input", "Select", "Switch", "Checkbox", "CheckBox", "Radio", "RadioButton",
        "Slider", "Stepper", "Combobox", "ComboBox", "PasswordInput", "OtpInput", "Link",
        "IconButton", "MenuItem", "Tab",
    };
    return std::ranges::find(controls, name) != std::end(controls);
}

bool interactive_role(const Tokens& tokens, const Field* role) {
    if (!role || !constant_path(tokens, role->first, role->end)) return false;
    constexpr std::string_view roles[] = {
        "Button", "Link", "TextBox", "MenuItem", "Option", "Tab", "TreeItem", "Switch",
        "Checkbox", "Radio", "Slider",
    };
    const auto name = path_name(tokens, role->first, role->end);
    return std::ranges::find(roles, name) != std::end(roles);
}

bool has_interaction(const Tokens& tokens, const PropsLiteral& props) {
    constexpr std::string_view handlers[] = {
        "on_click", "on_press", "on_tap", "on_change", "on_input", "on_select", "on_toggle",
        "on_activate", "on_key_down", "on_key",
    };
    for (const auto& field : props.fields) {
        if (std::ranges::find(handlers, tokens[field.name].text) == std::end(handlers)) continue;
        if (field.first == field.name || constant_path(tokens, field.first, field.end)) {
            if (path_name(tokens, field.first, field.end) == "None") continue;
        }
        return true;
    }
    return false;
}

std::optional<StaticNumber> small_touch_bound(const Tokens& tokens, const std::vector<Field>& fields,
                                              std::string_view dimension, std::string_view min_name,
                                              std::string_view max_name) {
    const auto* minimum_field = named_field(tokens, fields, min_name);
    const auto minimum = static_number(tokens, minimum_field);
    if (minimum_field && (!minimum || minimum->value >= 44)) return {};
    const auto size = static_number(tokens, named_field(tokens, fields, dimension));
    const auto maximum = static_number(tokens, named_field(tokens, fields, max_name));
    if (size && size->value >= 0 && size->value < 44) return size;
    if (maximum && maximum->value >= 0 && maximum->value < 44) return maximum;
    return {};
}

void lint_touch_bounds(const Tokens& tokens, const PropsLiteral& props, const std::vector<Field>& fields,
                       std::vector<Warning>& warnings) {
    const auto width = small_touch_bound(tokens, fields, "width", "min_width", "max_width");
    const auto height = small_touch_bound(tokens, fields, "height", "min_height", "max_height");
    if (!width && !height) return;
    const auto& first = width && height ? (width->offset < height->offset ? *width : *height)
                                        : (width ? *width : *height);
    const auto dimension = width && height ? "width and height" : width ? "width" : "height";
    add_span(warnings, "ui-mobile-touch-target", "W1228",
        "`" + std::string(props.owner_name) + "` has an explicit " + dimension +
        " below 44pt. Give the interactive target at least 44×44pt.",
        first.offset, first.length);
}

bool raw_color(const Tokens& tokens, const Field& field) {
    if (static_number(tokens, &field)) return true;
    if (field.first + 1 != field.end) return false;
    const auto color = decode_string(tokens[field.first].text);
    const auto value = trim_label(color.text);
    return !color.formatted && (value.starts_with('#') || value.starts_with("rgb(") ||
           value.starts_with("rgba(") || value.starts_with("hsl(") || value.starts_with("hsla("));
}

void lint_hardcoded_chrome(const Tokens& tokens, const std::vector<Field>& fields, bool control,
                          std::vector<Warning>& warnings) {
    constexpr std::string_view colors[] = {"bg", "color", "border_color", "fill", "stroke", "tint"};
    constexpr std::string_view dimensions[] = {"width", "height", "radius", "border_width", "font_size"};
    for (const auto& field : fields) {
        const auto name = tokens[field.name].text;
        const bool color = std::ranges::find(colors, name) != std::end(colors);
        const bool dimension = control && std::ranges::find(dimensions, name) != std::end(dimensions);
        if (!color && !dimension) continue;
        const auto number = static_number(tokens, &field);
        if ((!color || !raw_color(tokens, field)) && (!dimension || !number || number->value < 0)) continue;
        const auto& first = tokens[field.first];
        const auto& last = tokens[field.end - 1];
        add_span(warnings, "ui-hardcoded-tell", "W1229",
            "Hardcoded `" + std::string(name) + "` can override native appearance. Use a style token or the platform default.",
            first.offset, last.offset + last.text.size() - first.offset);
    }
}

void lint_native_affordances(const Tokens& tokens, std::string_view source,
                             const UiDeclarations& declarations, bool no_tells,
                             std::vector<Warning>& warnings) {
    const auto constants = no_tells ? collect_literal_constants(tokens, source) : ConstantLabels{};
    for (const auto& view : declarations.views) {
        for (const auto& props : find_props_literals(tokens, view.open + 1, view.close)) {
            const auto name = props.owner_name;
            if (name.empty()) continue;
            const auto style = inline_fields(tokens, named_field(tokens, props.fields, "style"));
            const bool native_control = touch_control(name);
            const bool semantic_role = interactive_role(tokens, named_field(tokens, props.fields, "role"));
            const bool handler = has_interaction(tokens, props);
            if (native_control || semantic_role || handler) {
                lint_touch_bounds(tokens, props, style, warnings);
                lint_touch_bounds(tokens, props, props.fields, warnings);
                for (auto platform : {"mobile", "ios", "android"}) {
                    const auto bag = inline_fields(tokens, named_field(tokens, props.fields, platform));
                    lint_touch_bounds(tokens, props, bag, warnings);
                    lint_touch_bounds(tokens, props, inline_fields(tokens, named_field(tokens, bag, "style")), warnings);
                }
            }
            if (!no_tells) continue;
            lint_hardcoded_chrome(tokens, style, native_control, warnings);
            lint_hardcoded_chrome(tokens, props.fields, native_control, warnings);
            if (handler && layout_primitive(name)) {
                const bool named = control_label(tokens, props, constants).present ||
                    named_label(tokens, props.fields, {"text"}, &constants).present ||
                    accessibility_name(tokens, props, constants);
                if (!semantic_role || !named) {
                    add_warning(warnings, "ui-hardcoded-tell", "W1229",
                        "Interactive `" + std::string(name) +
                        "` needs a semantic role and accessible name. Use a native control or supply both affordances.",
                        tokens[props.type_index]);
                }
            }
        }
    }
}

void load_effects(const KovaClient& client, const fs::path& file, const fs::path& analysis, UiDeclarations& ui) {
    if (client.check(file, analysis).status != 0 || !fs::is_regular_file(analysis)) return;
    try {
        const auto bytes = read_file(analysis);
        const auto document = sema::JsonReader(bytes).read();
        if (document.at("schema").text() != "kova.analysis.v1") return;
        for (const auto& fn : document.at("functions").items()) {
            if (fn.at("effects").at("may_suspend").flag()) ui.suspending.insert(fn.at("name").text());
            for (const auto& call : fn.at("calls").items()) {
                if (!call.at("may_suspend").flag()) continue;
                const auto name = call.at("callee").text();
                const auto separator = name.find_last_of(".:");
                ui.suspending.insert(separator == npos ? name : name.substr(separator + 1));
            }
        }
    } catch (const std::runtime_error&) {
        // Untyped or older compiler output still permits lexical checks.
    }
}

std::vector<Warning> lint_source(const KovaClient& client, const fs::path& file,
                                 const fs::path& analysis, std::string_view source, bool no_tells) {
    const auto scanned = scan_source(source);
    const auto& tokens = scanned.tokens;
    auto declarations = find_declarations(tokens);
    if (!declarations.views.empty()) load_effects(client, file, analysis, declarations);
    std::vector<Warning> warnings;
    for (const auto& props : declarations.props)
        lint_handlers(tokens, collect_fields(tokens, props.open, props.close), warnings);
    for (const auto& view : declarations.views) {
        const auto literals = props_literals(tokens, view);
        for (const auto& literal : literals) lint_props(tokens, literal, warnings);
        for (auto i = view.open + 1; i < view.close; ++i) {
            const auto& token = tokens[i];
            const auto text = token.text;
            const auto next = tokens[i + 1].text;
            if (text == "." && i + 2 < view.close && next == "map" && tokens[i + 2].text == "(") {
                const auto containing = std::find_if(literals.rbegin(), literals.rend(), [&](const auto& literal) {
                    return literal.open < i && i < literal.close;
                });
                if (containing == literals.rend() || !keyed_list(tokens[containing->name_index].text) ||
                    !has_key(tokens, collect_fields(tokens, containing->open, containing->close))) {
                    add_warning(warnings, "ui-missing-list-key", "W1223",
                        "Dynamic `.map(...)` inside `@view` has no stable identity; use "
                        "`Each` or `VirtualList` with a `key:` field.", token, 4);
                }
            }
            const bool known = next == "(" && (text == "sleep" || declarations.suspending.contains(text));
            const bool io = next == "." && (text == "http" || text == "fs" || text == "sql");
            if (known || io || text == "await" || (text == "@" && next == "may_suspend")) {
                add_warning(warnings, "ui-suspending-view", "W1224",
                    "`@view` functions must not suspend or block; move `" + std::string(text) +
                    "` into a non-view task and update the view through a signal.", token);
            }
        }
    }
    lint_agent_surface(tokens, source, declarations, warnings);
    lint_native_affordances(tokens, source, declarations, no_tells, warnings);
    std::ranges::stable_sort(warnings, {}, &Warning::offset);
    return warnings;
}

std::string warning_json(const Warning& warning, std::string_view file, const std::vector<size_t>& lines) {
    using obs::JsonValue;
    const auto line = std::upper_bound(lines.begin(), lines.end(), warning.offset);
    const auto line_number = static_cast<size_t>(line - lines.begin());
    const auto col = warning.offset - *(line - 1) + 1;
    const auto end = warning.offset + warning.length;
    const auto end_line = std::upper_bound(lines.begin(), lines.end(), end);
    const auto end_line_number = static_cast<size_t>(end_line - lines.begin());
    const auto end_col = end - *(end_line - 1) + 1;
    return JsonValue::object({
        {"rule", JsonValue::string(std::string(warning.rule))},
        {"code", JsonValue::string(std::string(warning.code))},
        {"message", JsonValue::string(warning.message)},
        {"severity", JsonValue::string(warning.error ? "error" : "warning")},
        {"file", JsonValue::string(std::string(file))},
        {"offset", JsonValue::integer(warning.offset)}, {"length", JsonValue::integer(warning.length)},
        {"line", JsonValue::integer(line_number)}, {"col", JsonValue::integer(col)},
        {"end_line", JsonValue::integer(end_line_number)}, {"end_col", JsonValue::integer(end_col)},
        {"fixable", JsonValue::boolean(false)}, {"fix_title", JsonValue::string({})},
        {"ack_status", JsonValue::string(warning.error ? "unwaivable" : "unacked")},
    }).serialize();
}

using WarningKey = std::tuple<std::string, std::string, size_t, size_t>;

void print_lint(const Json& diagnostic) {
    const auto file = fs::path(diagnostic.at("file").text());
    const auto relative = file.lexically_relative(fs::current_path());
    const auto shown = !relative.empty() && *relative.begin() != ".." ? relative : file;
    std::cout << shown.generic_string() << ':' << diagnostic.at("line").number<size_t>().value_or(0) << ':'
              << diagnostic.at("col").number<size_t>().value_or(0) << ": "
              << diagnostic.at("severity").text() << '[' << diagnostic.at("code").text() << ']';
    if (const auto rule = diagnostic.at("rule").text(); !rule.empty()) std::cout << ' ' << rule;
    std::cout << ": " << diagnostic.at("message").text() << '\n';
}

} // namespace

int run_lint(const KovaClient& client, const Arguments& args) {
    constexpr auto usage = "usage: kova-ui lint [file|dir|./...] [--format=json] [--deny-warnings] [--no-tells]\n";
    Arguments command{"lint", "--format=json"};
    bool json = false, deny_warnings = false, no_tells = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--no-tells") no_tells = true;
        else if (arg == "--format=json" || arg == "--json") json = true;
        else if (arg == "--format" && i + 1 < args.size() && args[i + 1] == "json") {
            json = true;
            ++i;
        } else {
            deny_warnings |= arg == "--deny-warnings";
            command.push_back(arg);
            if (arg == "--") {
                command.insert(command.end(), args.begin() + i + 1, args.end());
                break;
            }
        }
    }
    const auto base = client.run(command);
    std::cerr << base.err;
    Json report;
    try {
        report = sema::JsonReader(base.out).read();
        if (!std::holds_alternative<Json::Object>(report.value) ||
            !std::holds_alternative<Json::Array>(report.at("targets").value) ||
            !std::holds_alternative<Json::Array>(report.at("warnings").value))
            throw std::runtime_error("expected a lint report");
    } catch (const std::runtime_error& error) {
        std::cout << base.out;
        if (base.status == 0) std::cerr << "kova-ui: " << error.what() << '\n';
        return base.status != 0 ? base.status : 2;
    }

    std::set<WarningKey> seen;
    std::vector<std::string> warnings;
    for (const auto& warning : report.at("warnings").items()) {
        warnings.emplace_back(warning.source);
        seen.emplace(warning.at("file").text(), warning.at("code").text(),
                     warning.at("offset").number<size_t>().value_or(npos),
                     warning.at("length").number<size_t>().value_or(0));
    }
    std::set<WarningKey> seen_errors;
    std::vector<std::string> errors;
    for (const auto& error : report.at("errors").items()) {
        errors.emplace_back(error.source);
        seen_errors.emplace(error.at("file").text(), error.at("code").text(),
                            error.at("offset").number<size_t>().value_or(npos),
                            error.at("length").number<size_t>().value_or(0));
    }
    const ScratchDirectory scratch;
    const auto analysis = scratch.path() / "analysis.json";
    size_t local_warning_count = 0, local_error_count = 0;
    for (const auto& target : report.at("targets").items()) {
        const auto file = target.at("path").text();
        const auto source = read_file(file);
        const auto local = lint_source(client, file, analysis, source, no_tells);
        if (local.empty()) continue;
        std::vector<size_t> lines{0};
        for (size_t i = 0; i < source.size(); ++i) {
            if (source[i] == '\n') lines.push_back(i + 1);
        }
        for (const auto& warning : local) {
            if (warning.error) {
                if (seen_errors.emplace(file, std::string(warning.code), warning.offset,
                                        warning.length).second) {
                    errors.push_back(warning_json(warning, file, lines));
                    ++local_error_count;
                }
            } else if (seen.emplace(file, std::string(warning.code), warning.offset,
                                    warning.length).second) {
                warnings.push_back(warning_json(warning, file, lines));
                ++local_warning_count;
            }
        }
    }

    const bool clean = report.at("clean").flag() && local_error_count == 0 &&
        local_warning_count == 0;
    if (json) {
        const auto& members = std::get<Json::Object>(report.value);
        std::cout << '{';
        bool comma = false;
        for (const auto& [name, value] : members) {
            if (name == "warnings" || name == "warning_count" || name == "errors" ||
                name == "error_count" || name == "clean")
                continue;
            if (comma) std::cout << ',';
            comma = true;
            std::cout << obs::json_quote(name) << ':' << value.source;
        }
        if (comma) std::cout << ',';
        std::cout << "\"error_count\":" << errors.size() << ",\"warning_count\":"
                  << warnings.size() << ",\"clean\":" << (clean ? "true" : "false")
                  << ",\"warnings\":[";
        for (size_t i = 0; i < warnings.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << warnings[i];
        }
        std::cout << "],\"errors\":[";
        for (size_t i = 0; i < errors.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << errors[i];
        }
        std::cout << "]}\n";
    } else {
        for (const auto& error : errors) print_lint(sema::JsonReader(error).read());
        for (const auto& warning : warnings) print_lint(sema::JsonReader(warning).read());
        std::cout << "lint: checked " << report.at("targets").items().size() << " target(s), "
                  << errors.size() << " error(s), " << warnings.size() << " warning(s), "
                  << report.at("acked_count").number<size_t>().value_or(0) << " acknowledged\n";
    }
    if (base.status != 0) return base.status;
    if (!errors.empty()) return 1;
    return deny_warnings && local_warning_count > 0 ? 1 : 0;
}

} // namespace kova::ui_tool
