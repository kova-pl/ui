#include "kova/view_backend/wgsl.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <map>
#include <stdexcept>

namespace kova::view_backend {
namespace {

constexpr auto invalid = "E_UI_WGSL_INVALID";
constexpr auto too_large = "E_UI_WGSL_TOO_LARGE";

struct Token {
    std::string_view text;
    size_t offset;
};

bool digit(char c) { return c >= '0' && c <= '9'; }
bool alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

bool identifier(std::string_view text) { return !text.empty() && alpha(text.front()); }

bool number(std::string_view text) {
    return !text.empty() && (digit(text.front()) || (text.size() > 1 && text.front() == '.'));
}

[[noreturn]] void reject(Token at, std::string message, std::string_view code = invalid) {
    throw WgslError{code, std::move(message), at.offset, at.text.size()};
}

std::vector<Token> lex(std::string_view src) {
    std::vector<Token> tokens, opens;
    const auto at = [&](size_t i) { return i < src.size() ? src[i] : '\0'; };
    for (size_t i = 0; i < src.size();) {
        const size_t start = i++;
        const char c = src[start];
        if (std::string_view(" \t\r\n\v\f").find(c) != std::string_view::npos) continue;
        if (src.substr(start).starts_with("//")) {
            i = src.find_first_of("\r\n", i);
            if (i == src.npos) break;
            continue;
        }
        if (src.substr(start).starts_with("/*")) {
            unsigned depth = 1;
            for (++i; i < src.size() && depth;) {
                if (src.substr(i).starts_with("/*")) { ++depth; i += 2; }
                else if (src.substr(i).starts_with("*/")) { --depth; i += 2; }
                else ++i;
            }
            if (depth) reject({src.substr(start, 2), start}, "unterminated WGSL comment");
            continue;
        }
        if (alpha(c)) {
            while (alpha(at(i)) || digit(at(i))) ++i;
        } else if (digit(c) || (c == '.' && digit(at(i)))) {
            const bool hex = c == '0' && (at(i) == 'x' || at(i) == 'X');
            const auto digits = [&](size_t& pos) {
                const auto begin = pos;
                while (digit(at(pos)) || (hex && std::string_view("abcdefABCDEF").find(at(pos)) != src.npos))
                    ++pos;
                return pos != begin;
            };
            if (hex) ++i;
            bool has_digits = digits(i) || (!hex && c != '.');
            bool real = c == '.';
            if (!real && at(i) == '.') {
                ++i;
                real = true;
                has_digits = digits(i) || has_digits;
            }
            if (!has_digits) reject({src.substr(start, i - start), start}, "invalid numeric literal");
            if (hex ? (at(i) == 'p' || at(i) == 'P') : (at(i) == 'e' || at(i) == 'E')) {
                real = true;
                ++i;
                if (at(i) == '+' || at(i) == '-') ++i;
                const auto exponent = i;
                while (digit(at(i))) ++i;
                if (exponent == i) reject({src.substr(start, i - start), start}, "invalid numeric exponent");
            }
            if (at(i) == 'f' || (!real && (at(i) == 'i' || at(i) == 'u'))) ++i;
            if (alpha(at(i))) reject({src.substr(start, i - start + 1), start}, "invalid numeric suffix");
        } else if (std::string_view("{}()[]<>,:;.@=+-*/%&|^!~").find(c) != src.npos) {
            const auto pair = src.substr(start, 2);
            constexpr std::string_view operators[] = {
                "->", "==", "!=", "<=", ">=", "&&", "||", "++", "--",
                "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
            };
            if (std::ranges::find(operators, pair) != std::end(operators)) ++i;
        } else {
            reject({src.substr(start, 1), start}, "invalid character in WGSL");
        }
        const auto token = tokens.emplace_back(Token{src.substr(start, i - start), start});
        const auto open = std::string_view("{([").find(token.text);
        if (token.text.size() == 1 && open != src.npos) opens.push_back(token);
        const auto close = std::string_view("})]").find(token.text);
        if (token.text.size() == 1 && close != src.npos) {
            if (opens.empty() || opens.back().text.front() != "{(["[close])
                reject(token, "unmatched WGSL delimiter");
            opens.pop_back();
        }
    }
    if (!opens.empty()) reject(opens.back(), "unclosed WGSL delimiter");
    tokens.push_back({{}, src.size()});
    return tokens;
}

constexpr std::array type_names{"f32", "u32", "i32", "vec2f", "vec3f", "vec4f", "mat4x4f"};
constexpr std::array<uint32_t, type_names.size()> type_sizes{4, 4, 4, 8, 12, 16, 64};
constexpr std::array<uint32_t, type_names.size()> type_alignments{4, 4, 4, 8, 16, 16, 16};

std::optional<ShaderType> shader_type(std::string_view name) {
    const auto it = std::ranges::find(type_names, name);
    if (it == type_names.end()) return {};
    return static_cast<ShaderType>(it - type_names.begin());
}

uint32_t round_up(uint32_t n, uint32_t alignment) {
    return (n + alignment - 1) & ~(alignment - 1);
}

uint32_t integer(Token token) {
    auto spelling = token.text;
    if (spelling.ends_with('u') || spelling.ends_with('i')) spelling.remove_suffix(1);
    int base = 10;
    if (spelling.starts_with("0x") || spelling.starts_with("0X")) {
        spelling.remove_prefix(2);
        base = 16;
    }
    uint32_t value;
    const auto end = spelling.data() + spelling.size();
    const auto parsed = std::from_chars(spelling.data(), end, value, base);
    if (parsed.ec != std::errc{} || parsed.ptr != end) reject(token, "expected a WGSL integer literal");
    return value;
}

enum class BuiltinRule {
    FloatUnary,
    FloatVectorUnary,
    NumericUnary,
    SignedUnary,
    IntegerUnary,
    BoolReduction,
    FloatBinary,
    NumericBinary,
    Cross,
    Dot,
    Distance,
    FloatToScalar,
    MatrixToScalar,
    MatrixUnary,
    FloatTernary,
    VectorBinary,
    VectorTernary,
    Clamp,
    Mix,
    Refract,
    Select,
    ExtractBits,
    InsertBits,
    Ldexp,
};

struct Builtin {
    std::string_view name;
    unsigned arity;
    BuiltinRule rule;
};

constexpr Builtin builtins[] = {
    {"abs", 1, BuiltinRule::NumericUnary},
    {"acos", 1, BuiltinRule::FloatUnary},
    {"acosh", 1, BuiltinRule::FloatUnary},
    {"all", 1, BuiltinRule::BoolReduction},
    {"any", 1, BuiltinRule::BoolReduction},
    {"asin", 1, BuiltinRule::FloatUnary},
    {"asinh", 1, BuiltinRule::FloatUnary},
    {"atan", 1, BuiltinRule::FloatUnary},
    {"atan2", 2, BuiltinRule::FloatBinary},
    {"atanh", 1, BuiltinRule::FloatUnary},
    {"ceil", 1, BuiltinRule::FloatUnary},
    {"clamp", 3, BuiltinRule::Clamp},
    {"cos", 1, BuiltinRule::FloatUnary},
    {"cosh", 1, BuiltinRule::FloatUnary},
    {"countLeadingZeros", 1, BuiltinRule::IntegerUnary},
    {"countOneBits", 1, BuiltinRule::IntegerUnary},
    {"countTrailingZeros", 1, BuiltinRule::IntegerUnary},
    {"cross", 2, BuiltinRule::Cross},
    {"degrees", 1, BuiltinRule::FloatUnary},
    {"determinant", 1, BuiltinRule::MatrixToScalar},
    {"distance", 2, BuiltinRule::Distance},
    {"dot", 2, BuiltinRule::Dot},
    {"dpdx", 1, BuiltinRule::FloatUnary},
    {"dpdxCoarse", 1, BuiltinRule::FloatUnary},
    {"dpdxFine", 1, BuiltinRule::FloatUnary},
    {"dpdy", 1, BuiltinRule::FloatUnary},
    {"dpdyCoarse", 1, BuiltinRule::FloatUnary},
    {"dpdyFine", 1, BuiltinRule::FloatUnary},
    {"exp", 1, BuiltinRule::FloatUnary},
    {"exp2", 1, BuiltinRule::FloatUnary},
    {"extractBits", 3, BuiltinRule::ExtractBits},
    {"faceForward", 3, BuiltinRule::VectorTernary},
    {"firstLeadingBit", 1, BuiltinRule::IntegerUnary},
    {"firstTrailingBit", 1, BuiltinRule::IntegerUnary},
    {"floor", 1, BuiltinRule::FloatUnary},
    {"fma", 3, BuiltinRule::FloatTernary},
    {"fract", 1, BuiltinRule::FloatUnary},
    {"fwidth", 1, BuiltinRule::FloatUnary},
    {"fwidthCoarse", 1, BuiltinRule::FloatUnary},
    {"fwidthFine", 1, BuiltinRule::FloatUnary},
    {"insertBits", 4, BuiltinRule::InsertBits},
    {"inverseSqrt", 1, BuiltinRule::FloatUnary},
    {"ldexp", 2, BuiltinRule::Ldexp},
    {"length", 1, BuiltinRule::FloatToScalar},
    {"log", 1, BuiltinRule::FloatUnary},
    {"log2", 1, BuiltinRule::FloatUnary},
    {"max", 2, BuiltinRule::NumericBinary},
    {"min", 2, BuiltinRule::NumericBinary},
    {"mix", 3, BuiltinRule::Mix},
    {"normalize", 1, BuiltinRule::FloatVectorUnary},
    {"pow", 2, BuiltinRule::FloatBinary},
    {"quantizeToF16", 1, BuiltinRule::FloatUnary},
    {"radians", 1, BuiltinRule::FloatUnary},
    {"reflect", 2, BuiltinRule::VectorBinary},
    {"refract", 3, BuiltinRule::Refract},
    {"reverseBits", 1, BuiltinRule::IntegerUnary},
    {"round", 1, BuiltinRule::FloatUnary},
    {"saturate", 1, BuiltinRule::FloatUnary},
    {"select", 3, BuiltinRule::Select},
    {"sign", 1, BuiltinRule::SignedUnary},
    {"sin", 1, BuiltinRule::FloatUnary},
    {"sinh", 1, BuiltinRule::FloatUnary},
    {"smoothstep", 3, BuiltinRule::FloatTernary},
    {"sqrt", 1, BuiltinRule::FloatUnary},
    {"step", 2, BuiltinRule::FloatBinary},
    {"tan", 1, BuiltinRule::FloatUnary},
    {"tanh", 1, BuiltinRule::FloatUnary},
    {"transpose", 1, BuiltinRule::MatrixUnary},
    {"trunc", 1, BuiltinRule::FloatUnary},
};

const Builtin* builtin(std::string_view name) {
    const auto found = std::ranges::find(builtins, name, &Builtin::name);
    return found == std::end(builtins) ? nullptr : &*found;
}

int precedence(std::string_view op) {
    if (op == "||") return 1;
    if (op == "&&") return 2;
    if (op == "|") return 3;
    if (op == "^") return 4;
    if (op == "&") return 5;
    if (op == "==" || op == "!=") return 6;
    if (op == "<" || op == ">" || op == "<=" || op == ">=") return 7;
    if (op == "+" || op == "-") return 8;
    if (op == "*" || op == "/" || op == "%") return 9;
    return 0;
}

unsigned vector_width(std::string_view type) {
    return type == "vec2f" ? 2 : type == "vec3f" ? 3 : type == "vec4f" ? 4 : 0;
}

bool converts(std::string_view from, std::string_view to) {
    if (from.empty() || to.empty() || from == to) return true;
    if (from == "abstract-int") return to == "f32" || to == "u32" || to == "i32" || to == "abstract-float";
    return from == "abstract-float" && to == "f32";
}

bool float_type(std::string_view type) {
    return type == "f32" || type == "abstract-float" || type == "abstract-int" || vector_width(type);
}

bool numeric_type(std::string_view type) {
    return float_type(type) || type == "u32" || type == "i32";
}

bool integer_type(std::string_view type) {
    return type == "u32" || type == "i32" || type == "abstract-int";
}

bool signed_type(std::string_view type) {
    return float_type(type) || type == "i32";
}

bool u32_type(std::string_view type) {
    return type == "u32" || type == "abstract-int";
}

bool i32_type(std::string_view type) {
    return type == "i32" || type == "abstract-int";
}

std::string_view float_result(std::string_view type) {
    return type == "abstract-int" ? "abstract-float" : type;
}

std::string_view unify(std::string_view first, std::string_view second) {
    if (first.empty()) return second;
    if (second.empty() || first == second) return first;
    if (converts(first, second)) return second;
    if (converts(second, first)) return first;
    return {};
}

std::string_view builtin_result(const Builtin& function, std::span<const std::string_view> args,
                                Token callee) {
    const auto fail = [&] { reject(callee, "no matching WGSL builtin overload for `" +
                                         std::string(callee.text) + "`"); };
    const auto types = [&](std::initializer_list<size_t> indices, bool (*predicate)(std::string_view)) {
        for (const auto index : indices)
            if (!args[index].empty() && !predicate(args[index])) fail();
    };
    const auto same = [&](std::initializer_list<size_t> indices) -> std::optional<std::string_view> {
        std::string_view result;
        for (const auto index : indices) {
            const auto type = args[index];
            if (type.empty()) continue;
            if (result.empty()) {
                result = type;
                continue;
            }
            result = unify(result, type);
            if (result.empty()) return {};
        }
        return result;
    };
    const auto require_same = [&](std::initializer_list<size_t> indices) {
        const auto result = same(indices);
        if (!result) fail();
        return *result;
    };
    const auto require_vector = [&](size_t index) {
        if (!args[index].empty() && !vector_width(args[index])) fail();
    };

    using enum BuiltinRule;
    switch (function.rule) {
    case FloatUnary:
        types({0}, float_type);
        return float_result(args[0]);
    case FloatVectorUnary:
        types({0}, float_type);
        require_vector(0);
        return float_result(args[0]);
    case NumericUnary:
        types({0}, numeric_type);
        return args[0];
    case SignedUnary:
        types({0}, signed_type);
        return args[0];
    case IntegerUnary:
        types({0}, integer_type);
        return args[0];
    case BoolReduction:
        types({0}, [](std::string_view type) { return type == "bool"; });
        return "bool";
    case FloatBinary:
        types({0, 1}, float_type);
        return float_result(require_same({0, 1}));
    case NumericBinary:
        types({0, 1}, numeric_type);
        return require_same({0, 1});
    case Cross:
        types({0, 1}, [](std::string_view type) { return type == "vec3f"; });
        return "vec3f";
    case Dot:
        types({0, 1}, float_type);
        require_vector(0);
        require_vector(1);
        (void)require_same({0, 1});
        return "f32";
    case Distance:
        types({0, 1}, float_type);
        (void)require_same({0, 1});
        return "f32";
    case FloatToScalar:
        types({0}, float_type);
        return "f32";
    case MatrixToScalar:
        types({0}, [](std::string_view type) { return type == "mat4x4f"; });
        return "f32";
    case MatrixUnary:
        types({0}, [](std::string_view type) { return type == "mat4x4f"; });
        return "mat4x4f";
    case FloatTernary:
        types({0, 1, 2}, float_type);
        return float_result(require_same({0, 1, 2}));
    case VectorBinary:
        types({0, 1}, float_type);
        require_vector(0);
        require_vector(1);
        return float_result(require_same({0, 1}));
    case VectorTernary:
        types({0, 1, 2}, float_type);
        require_vector(0);
        require_vector(1);
        require_vector(2);
        return float_result(require_same({0, 1, 2}));
    case Clamp:
        types({0, 1, 2}, numeric_type);
        return require_same({0, 1, 2});
    case Mix: {
        types({0, 1, 2}, float_type);
        const auto value = require_same({0, 1});
        if (!args[2].empty() && vector_width(args[2]))
            (void)require_same({0, 2});
        return float_result(value);
    }
    case Refract:
        types({0, 1, 2}, float_type);
        require_vector(0);
        require_vector(1);
        if (!args[2].empty() && vector_width(args[2])) fail();
        return float_result(require_same({0, 1}));
    case Select: {
        const auto value = require_same({0, 1});
        types({2}, [](std::string_view type) { return type == "bool"; });
        return value;
    }
    case ExtractBits:
        types({0}, integer_type);
        types({1, 2}, u32_type);
        return args[0];
    case InsertBits:
        types({0, 1}, integer_type);
        types({2, 3}, u32_type);
        return require_same({0, 1});
    case Ldexp:
        types({0}, float_type);
        types({1}, i32_type);
        return float_result(args[0]);
    }
    return {};
}

class Parser {
public:
    explicit Parser(std::span<const Token> tokens) : tokens_(tokens) {}

    WgslValidation run() {
        // WGSL names have module scope. Read the uniform layout before
        // checking function bodies even when its declaration comes later.
        size_t uniform_start = tokens_.size(), uniform_end = 0;
        unsigned braces = 0;
        for (size_t i = 0; i < tokens_.size(); ++i) {
            const auto token = tokens_[i];
            if (token.text == "{") ++braces;
            else if (token.text == "}") --braces;
            else if (braces == 0 && token.text == "struct") {
                if (uniform_end) reject(token, "duplicate struct Uniforms");
                uniform_start = i;
                pos_ = i + 1;
                uniforms();
                uniform_end = pos_;
                i = pos_ - 1;
            }
        }
        pos_ = 0;
        while (!peek().text.empty()) {
            if (pos_ == uniform_start) pos_ = uniform_end;
            else if (take("fn")) function();
            else reject(peek(), "expected a WGSL function or struct Uniforms");
        }
        if (!functions_.contains("shade")) reject(peek(), "expected fn shade(uv: vec2f) -> vec4f");
        return std::move(result_);
    }

private:
    // Recursion follows user syntax, so keep nested expressions and blocks bounded.
    struct Nest {
        unsigned& count;
        Nest(unsigned& count, Token at) : count(count) {
            if (++count > 128) reject(at, "WGSL nesting limit exceeded");
        }
        ~Nest() { --count; }
    };

    Token peek(size_t ahead = 0) const {
        return tokens_[std::min(pos_ + ahead, tokens_.size() - 1)];
    }

    bool take(std::string_view text) {
        if (peek().text != text) return false;
        ++pos_;
        return true;
    }

    Token expect(std::string_view text) {
        const auto at = peek();
        if (!take(text)) reject(at, "expected `" + std::string(text) + "` in WGSL");
        return at;
    }

    Token name() {
        const auto at = peek();
        if (!identifier(at.text)) reject(at, "expected a WGSL identifier");
        ++pos_;
        return at;
    }

    uint32_t literal_integer() {
        const auto at = peek();
        if (!number(at.text)) reject(at, "expected a WGSL integer literal");
        ++pos_;
        return integer(at);
    }

    Token type(bool allow_bool = true) {
        const auto at = name();
        if (!shader_type(at.text) && !(allow_bool && at.text == "bool"))
            reject(at, "unsupported WGSL type");
        return at;
    }

    void uniforms() {
        const auto declaration = expect("Uniforms");
        expect("{");
        uint32_t offset = 0, struct_align = 16;
        while (!take("}")) {
            uint32_t align = 0, size = 0;
            while (take("@")) {
                const auto attribute = name();
                expect("(");
                const auto value = literal_integer();
                expect(")");
                if (value > kMaxShaderUniformBytes)
                    reject(attribute, "WGSL uniforms exceed 4096 bytes", too_large);
                if (attribute.text == "align" && !align && value && !(value & (value - 1))) align = value;
                else if (attribute.text == "size" && !size && value) size = value;
                else reject(attribute, "invalid or duplicate WGSL uniform attribute");
            }
            const auto field = name();
            expect(":");
            const bool array = take("array");
            if (array) expect("<");
            const auto element = type(false);
            if (!fields_.emplace(field.text, UniformType{element.text, array}).second)
                reject(field, "duplicate WGSL uniform field");
            const auto kind = *shader_type(element.text);
            const auto index = static_cast<size_t>(kind);
            const auto required_align = type_alignments[index];
            uint32_t count = 1, stride = type_sizes[index];
            if (array) {
                expect(",");
                count = literal_integer();
                expect(">");
                stride = round_up(stride, required_align);
                if (count == 0) reject(element, "WGSL uniform arrays must have a fixed positive length");
                if (count > kMaxShaderUniformBytes / stride)
                    reject(field, "WGSL uniforms exceed 4096 bytes", too_large);
                if (stride % 16 != 0)
                    reject(element, "WGSL uniform array elements must have a stride divisible by 16");
            }
            const auto required_size = stride * count;
            if ((align && align < required_align) || (size && size < required_size))
                reject(field, "WGSL uniform attribute is smaller than the type's alignment or size");
            align = std::max(align, required_align);
            struct_align = std::max(struct_align, align);
            offset = round_up(offset, align);
            result_.uniforms.push_back({std::string(field.text), kind, offset, count, stride, array});
            offset += std::max(size, required_size);
            if (round_up(offset, struct_align) > kMaxShaderUniformBytes)
                reject(field, "WGSL uniforms exceed 4096 bytes", too_large);
            if (!take(",") && peek().text != "}") expect(",");
        }
        if (!offset) reject(declaration, "struct Uniforms must have at least one field");
        result_.uniform_size = round_up(offset, struct_align);
    }

    void declare(Token id, std::string_view type = {}, bool writable = false) {
        constexpr std::string_view reserved[] = {
            "kova", "uniforms", "Uniforms", "shade", "fn", "struct", "if", "else", "for", "loop",
            "while", "var", "let", "const", "return", "break", "continue", "discard", "true", "false",
            "bool", "ptr", "array",
        };
        if (id.text.starts_with("_kova") || id.text.starts_with("__") || id.text == "_"
            || shader_type(id.text) || builtin(id.text)
            || std::ranges::find(reserved, id.text) != std::end(reserved))
            reject(id, "reserved WGSL identifier");
        if (scopes_.back().contains(id.text)) reject(id, "duplicate WGSL declaration");
        if (functions_.contains(id.text)) reject(id, "WGSL declaration shadows a function");
        scopes_.back().emplace(id.text, Variable{type, writable});
    }

    void function() {
        const auto fn = name();
        const bool shade = fn.text == "shade";
        if (functions_.contains(fn.text)) reject(fn, "duplicate WGSL function");
        scopes_.emplace_back();
        if (!shade) {
            declare(fn);
            scopes_.back().clear();
        }
        expect("(");
        std::vector<std::string_view> params;
        if (shade) {
            const auto uv = expect("uv");
            expect(":");
            expect("vec2f");
            declare(uv, "vec2f");
            params.push_back("vec2f");
            take(",");
        } else if (peek().text != ")") {
            do {
                const auto parameter = name();
                expect(":");
                const auto param_type = type().text;
                declare(parameter, param_type);
                params.push_back(param_type);
            } while (take(",") && peek().text != ")");
        }
        expect(")");
        expect("->");
        return_type_ = shade ? expect("vec4f").text : type().text;
        if (!block()) reject(fn, "WGSL function must return a value on every path");
        scopes_.pop_back();
        // Earlier definitions may be called. This also forbids recursive calls.
        functions_.emplace(fn.text, Function{return_type_, std::move(params)});
    }

    bool block() {
        Nest nest(depth_, peek());
        expect("{");
        scopes_.emplace_back();
        bool returns = false;
        while (!take("}")) {
            returns = statement() || returns;
        }
        scopes_.pop_back();
        return returns;
    }

    bool conditional() {
        Nest nest(depth_, peek());
        const auto condition = peek();
        if (!converts(expression(), "bool")) reject(condition, "WGSL if condition must be bool");
        const bool first = block();
        if (!take("else")) return false;
        const bool second = take("if") ? conditional() : block();
        return first && second;
    }

    void counted_loop() {
        expect("(");
        expect("var");
        const auto counter = name();
        std::string_view counter_type;
        if (take(":")) {
            const auto at = type();
            if (at.text != "u32" && at.text != "i32")
                reject(at, "WGSL loop counter must be i32 or u32");
            counter_type = at.text;
        }
        expect("=");
        const auto start = peek();
        if (literal_integer() != 0) reject(start, "WGSL loop must start at zero");
        const bool unsigned_counter = start.text.ends_with('u') || counter_type == "u32";
        expect(";");
        expect(counter.text);
        expect("<");
        const auto limit_token = peek();
        const auto limit = literal_integer();
        if ((!unsigned_counter && limit > 0x7fffffff) || limit == 0xffffffff)
            reject(limit_token, "WGSL loop bound exceeds the counter's safe range");
        expect(";");
        expect(counter.text);
        expect("++");
        expect(")");
        scopes_.emplace_back();
        declare(counter, unsigned_counter ? "u32" : "i32");
        counters_.push_back(counter.text);
        block();
        counters_.pop_back();
        scopes_.pop_back();
    }

    bool statement() {
        const auto at = peek();
        if (take("return")) {
            const auto value = peek();
            if (!converts(expression(), return_type_))
                reject(value, "WGSL return value does not match the function return type");
            expect(";");
            return true;
        }
        if (take("if")) return conditional();
        if (take("for")) { counted_loop(); return false; }
        if (at.text == "{") return block();
        if (at.text == "loop" || at.text == "while")
            reject(at, "ShaderView requires statically bounded WGSL loops");
        if (take("break") || take("continue")) {
            if (counters_.empty()) reject(at, "WGSL loop control outside a loop");
        } else if (take("discard")) {
            // Execution continues after discard, so the function still needs a return.
        } else if (take("let") || take("const") || take("var")) {
            const auto id = name();
            auto declared = take(":") ? type().text : std::string_view{};
            if (take("=")) {
                const auto value = peek();
                auto inferred = expression();
                if (!converts(inferred, declared)) reject(value, "WGSL initializer does not match the declared type");
                if (at.text != "const" && inferred == "abstract-int") inferred = "i32";
                if (at.text != "const" && inferred == "abstract-float") inferred = "f32";
                if (declared.empty()) declared = inferred;
            } else if (declared.empty() || at.text != "var") expect("=");
            declare(id, declared, at.text == "var");
        } else if (at.text != ";") {
            const auto target = name();
            if (peek().text == "(") {
                call(target);
            } else {
                std::string_view destination;
                if (target.text != "_") {
                    if (std::ranges::find(counters_, target.text) != counters_.end())
                        reject(target, "WGSL loop counter is read-only inside the loop");
                    const auto* variable = local(target);
                    if (!variable || !variable->writable) reject(target, "invalid WGSL assignment target");
                    destination = postfix(variable->type);
                }
                if (!take("++") && !take("--")) {
                    constexpr std::string_view assignments[] = {
                        "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
                    };
                    const auto op = peek();
                    if (std::ranges::find(assignments, op.text) == std::end(assignments))
                        reject(op, "expected WGSL assignment");
                    ++pos_;
                    const auto value = peek();
                    if (!converts(expression(), destination))
                        reject(value, "WGSL assignment does not match the destination type");
                }
            }
        }
        expect(";");
        return false;
    }

    struct Variable {
        std::string_view type;
        bool writable;
    };

    const Variable* local(Token id) const {
        for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope)
            if (const auto found = scope->find(id.text); found != scope->end()) return &found->second;
        return nullptr;
    }

    std::string_view call(Token callee) {
        const auto constructor = shader_type(callee.text);
        const auto builtin_function = builtin(callee.text);
        const auto function = functions_.find(callee.text);
        if (!constructor && callee.text != "bool" && !builtin_function && function == functions_.end())
            reject(callee, "unknown or recursive WGSL function or constructor");
        expect("(");
        unsigned args = 0, components = 0;
        std::string_view first;
        std::vector<std::string_view> arg_types;
        bool types_known = true;
        const auto width = vector_width(callee.text);
        if (peek().text != ")") {
            do {
                const auto token = peek();
                const auto arg = expression();
                if (!args) first = arg;
                arg_types.push_back(arg);
                if (function != functions_.end() && (args >= function->second.params.size()
                    || !converts(arg, function->second.params[args])))
                    reject(token, "argument does not match the WGSL function parameter");
                if (width && !vector_width(arg) && !converts(arg, "f32"))
                    reject(token, "WGSL float vector constructor requires float components");
                types_known &= !arg.empty();
                components += std::max(1u, vector_width(arg));
                ++args;
            } while (take(",") && peek().text != ")");
        }
        expect(")");
        if (width && types_known && args && components != width && (args != 1 || vector_width(first)))
            reject(callee, "wrong number of components in WGSL vector constructor");
        if (constructor || callee.text == "bool") {
            if (!width && callee.text != "mat4x4f" && args > 1)
                reject(callee, "WGSL scalar constructor takes at most one argument");
            return callee.text;
        }
        if (function != functions_.end()) {
            if (args != function->second.params.size()) reject(callee, "wrong number of WGSL function arguments");
            return function->second.result;
        }
        if (args != builtin_function->arity) reject(callee, "wrong number of WGSL builtin arguments");
        return builtin_result(*builtin_function, arg_types, callee);
    }

    std::string_view postfix(std::string_view type) {
        for (;;) {
            if (take(".")) {
                const auto field = name();
                if (const auto width = vector_width(type)) {
                    const auto letters = std::string_view("xyzw").substr(0, width);
                    const auto colors = std::string_view("rgba").substr(0, width);
                    if (field.text.size() > 4 || (field.text.find_first_not_of(letters) != field.text.npos
                                                 && field.text.find_first_not_of(colors) != field.text.npos))
                        reject(field, "invalid WGSL swizzle");
                    constexpr std::string_view swizzles[] = {"f32", "vec2f", "vec3f", "vec4f"};
                    type = swizzles[field.text.size() - 1];
                } else if (!type.empty()) {
                    reject(field, "WGSL value has no fields");
                }
            }
            else if (take("[")) {
                expression();
                expect("]");
                if (vector_width(type)) type = "f32";
                else if (type == "mat4x4f") type = "vec4f";
                else type = {};
            } else break;
        }
        return type;
    }

    std::string_view expression(int minimum = 1) {
        Nest nest(depth_, peek());
        const auto token = peek();
        std::string_view value;
        if (take("!") || take("-") || take("~")) {
            value = expression(10);
        } else {
            if (take("(")) {
                value = expression();
                expect(")");
            } else if (take("true") || take("false")) {
                value = "bool";
            } else if (number(token.text)) {
                ++pos_;
                const bool hex = token.text.starts_with("0x") || token.text.starts_with("0X");
                const bool real = token.text.find_first_of(hex ? ".pP" : ".eE") != token.text.npos;
                value = token.text.ends_with('u') ? "u32" : token.text.ends_with('i') ? "i32"
                    : token.text.ends_with('f') && (!hex || real) ? "f32"
                    : real ? "abstract-float" : "abstract-int";
            } else {
                if (token.text == "&" || token.text == "*" || token.text == "ptr")
                    reject(token, "pointers are forbidden in ShaderView WGSL");
                const auto id = name();
                if (peek().text == "(") value = call(id);
                else if (id.text == "kova" || id.text == "uniforms") {
                    expect(".");
                    const auto member = name();
                    if (id.text == "uniforms") {
                        const auto field = fields_.find(member.text);
                        if (field == fields_.end()) reject(member, "unknown member of uniforms");
                        if (field->second.array) {
                            expect("[");
                            expression();
                            expect("]");
                        }
                        value = field->second.element;
                    } else if (member.text == "size") value = "vec2f";
                    else if (member.text == "time" || member.text == "scale") {
                        value = "f32";
                        if (member.text == "time") result_.is_static = false;
                    } else reject(member, "unknown kova shader builtin");
                } else if (const auto* variable = local(id)) {
                    value = variable->type;
                } else {
                    reject(id, "unknown WGSL identifier");
                }
            }
            value = postfix(value);
        }
        while (const int rank = precedence(peek().text)) {
            if (rank < minimum) break;
            ++pos_;
            const auto right = expression(rank + 1);
            if (value.empty() || right.empty()) value = {};
            else if (rank <= 2 || rank == 6 || rank == 7) value = "bool";
            else if (converts(value, right) || vector_width(right)) value = right;
            else if (!converts(right, value) && !vector_width(value)) value = {};
        }
        return value;
    }

    std::span<const Token> tokens_;
    size_t pos_ = 0;
    unsigned depth_ = 0;
    std::string_view return_type_;
    struct UniformType { std::string_view element; bool array; };
    struct Function { std::string_view result; std::vector<std::string_view> params; };
    std::map<std::string_view, UniformType> fields_;
    std::map<std::string_view, Function> functions_;
    std::vector<std::map<std::string_view, Variable>> scopes_;
    std::vector<std::string_view> counters_;
    WgslValidation result_;
};

} // namespace

WgslValidation validate_wgsl(std::string_view source) {
    if (source.size() > kMaxShaderSourceBytes) {
        WgslValidation result;
        result.error = WgslError{too_large, "WGSL source exceeds 64 KiB", kMaxShaderSourceBytes, 1};
        return result;
    }
    try {
        const auto tokens = lex(source);
        return Parser(tokens).run();
    } catch (WgslError& error) {
        WgslValidation result;
        result.error = std::move(error);
        return result;
    }
}

uint32_t shader_type_size(ShaderType type) noexcept {
    return type_sizes[static_cast<size_t>(type)];
}

bool write_shader_uniform(std::span<const ShaderUniform> layout, std::span<std::byte> bytes,
                          std::string_view name, uint32_t index, const ShaderUniformValue& value) {
    static_assert(std::endian::native == std::endian::little);
    const auto field = std::ranges::find(layout, name, &ShaderUniform::name);
    if (field == layout.end() || static_cast<size_t>(field->type) != value.index() || index >= field->count)
        throw std::invalid_argument("unknown shader uniform, mismatched type, or out-of-range index");
    const auto offset = static_cast<size_t>(field->offset) + static_cast<size_t>(index) * field->stride;
    return std::visit([&](const auto& element) {
        const auto size = sizeof(element);
        if (offset > bytes.size() || size > bytes.size() - offset)
            throw std::invalid_argument("shader uniform exceeds the buffer");
        auto* destination = bytes.data() + offset;
        if (std::memcmp(destination, &element, size) == 0) return false;
        std::memcpy(destination, &element, size);
        return true;
    }, value);
}

std::string encode_shader_uniforms(std::span<const std::byte> bytes) {
    constexpr auto digits = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text += digits[value >> 4];
        text += digits[value & 15];
    }
    return text;
}

std::vector<std::byte> decode_shader_uniforms(std::string_view text) {
    if (text.size() % 2 || text.size() > kMaxShaderUniformBytes * 2)
        throw std::invalid_argument("invalid encoded shader uniform size");
    std::vector<std::byte> bytes(text.size() / 2);
    for (size_t i = 0; i < bytes.size(); ++i) {
        unsigned value = 0;
        const auto* begin = text.data() + i * 2;
        const auto parsed = std::from_chars(begin, begin + 2, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != begin + 2)
            throw std::invalid_argument("invalid encoded shader uniform byte");
        bytes[i] = static_cast<std::byte>(value);
    }
    return bytes;
}

SourceSpan map_wgsl_span(const WgslError& error, std::string file, std::string_view source,
                         std::span<const size_t> offsets) {
    SourceSpan span{std::move(file)};
    if (offsets.empty()) return span;
    const auto last = offsets.size() - 1;
    const auto start = std::min(error.offset, last);
    const auto finish = start + std::min(error.length, last - start);
    const auto locate = [&](size_t index, uint32_t& line, uint32_t& col) {
        line = col = 1;
        for (char c : source.substr(0, offsets[index])) {
            if (c == '\n') { ++line; col = 1; }
            else ++col;
        }
    };
    locate(start, span.line, span.col);
    locate(finish, span.end_line, span.end_col);
    return span;
}

} // namespace kova::view_backend
