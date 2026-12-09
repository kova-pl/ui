#include "ui_check.hpp"

#include "kova/common/sha256.hpp"
#include "kova/view_backend/wgsl.hpp"

#include <fstream>
#include <set>

namespace kova::ui_tool {
namespace {

using namespace detail;
using view_backend::SourceSpan;
namespace fs = std::filesystem;

struct Scope {
    std::set<std::string, std::less<>> parameters;
    std::map<std::string, std::string, std::less<>> local_types;
    std::map<std::string, const Json*, std::less<>> values;
};

bool external_place(const Json& place, const Scope& scope, bool projected = false) {
    const auto op = operand(place, 0).text();
    if (op == "var") {
        const auto name = operand(place, 1).text();
        if (scope.parameters.contains(name)) return true;
        const auto local = scope.local_types.find(name);
        if (local == scope.local_types.end()) return true;
        const auto& type = local->second;
        return projected && (type.starts_with("ref:") || type.starts_with("ptr_mut:")
                          || type.starts_with("slice_mut:"));
    }
    if (op == "field" || op == "deref" || op == "SLICE_BYTE" || op == "SLICE_INDEX"
        || op == "ARRAY_INDEX" || op == "index" || op == "REF_ADDR" || op == "PTR_PLACE")
        return external_place(operand(place, 1), scope, true);
    return op == "global" || op == "GLOBAL";
}

class Policy {
public:
    explicit Policy(const Json& document) {
        for (auto table : {"symbols", "functions"}) {
            for (const auto& function : document.at(table).items()) {
                functions_[function.at("link_name").text()] = &function;
                identities_[function.at("qualified_name").text()] = &function;
            }
        }
    }

    void check(const Json& view) {
        const auto* marker = annotation(view, "x.ui.view");
        if (!marker) return;
        span_ = source_span(view.at("span"));
        if (span_.file.empty()) span_ = source_span(marker->at("span"));
        checked_closures_.clear();
        if (const auto* effects = annotation(view, "effects_of"))
            add("E0802", "`@view` requires unconditional `@no_suspend`", source_span(effects->at("span")));
        check_function(view, {}, false);
    }

    std::vector<Diagnostic> diagnostics;

private:
    void add(std::string code, std::string message, SourceSpan span = {}) {
        diagnostics.push_back(diagnostic(std::move(code), std::move(message), span.file.empty() ? span_ : span));
    }

    void subset(std::string operation, SourceSpan span = {}) {
        add("E_UI_VIEW_SUBSET", "`@view` function cannot contain " + operation, std::move(span));
    }

    void check_function(const Json& function, Scope scope, bool closure) {
        const auto& effects = function.at("effects");
        const auto& calls = function.at("calls").items();
        if (effects.at("may_suspend").flag()) {
            bool found = false;
            for (const auto& call : calls) {
                if (!call.at("may_suspend").flag()) continue;
                add("E_UI_SUSPENDING_VIEW", "`@view` function cannot call suspendable function `"
                    + call.at("callee").text("<indirect>") + "`", source_span(call.at("span")));
                found = true;
            }
            if (!found) add("E_UI_SUSPENDING_VIEW", "`@view` function may suspend");
        }
        struct Effect { const char* flag; const char* spans; const char* operation; };
        for (const auto& effect : {
            Effect{"has_while", "while_spans", "a while loop"},
            Effect{"has_unsafe", "unsafe_spans", "an unsafe block"},
            Effect{"has_extern_c", "extern_spans", "a call to an extern C function"},
        }) {
            if (!effects.at(effect.flag).flag()) continue;
            const auto& spans = effects.at(effect.spans).items();
            if (spans.empty()) subset(effect.operation);
            for (const auto& span : spans) subset(effect.operation, source_span(span));
        }

        const auto& body = function.at("kir_body").items();
        const auto& header = operand(function.at("kir_body"), 0).items();
        for (const auto& param : function.at("params").items())
            scope.parameters.insert(param.at("name").text());
        for (size_t i = 3; i < header.size(); ++i) {
            const auto param = header[i].text();
            const auto colon = param.find(':');
            if (colon == std::string::npos) continue;
            const auto name = param.substr(0, colon);
            const auto type = param.substr(colon + 1);
            if (closure) scope.local_types[name] = type;
            else scope.parameters.insert(name);
        }
        for (size_t i = 1; i < body.size(); ++i) visit(body[i], scope);
        for (const auto& call : calls) {
            if (writes_external(call, scope))
                subset("a write to external mutable state", source_span(call.at("span")));
        }
    }

    bool writes_external(const Json& call, const Scope& scope) const {
        const auto identity = call.at("callee").text();
        const auto link = call.at("link_name").text();
        if (identity.starts_with("x.ui.WriteCtx.") && link.ends_with(".$place")) return true;
        auto found = identities_.find(identity);
        if (found == identities_.end()) return false;
        const auto& term = call.at("term");
        const auto& params = found->second->at("params").items();
        for (size_t i = 0; i < params.size(); ++i) {
            const auto type = params[i].at("type").text();
            if ((type.starts_with("ref mut ") || type.starts_with("mut "))
                && (type.ends_with("WriteCtx") || external_place(operand(term, i + 2), scope, true)))
                return true;
        }
        return link.ends_with(".$place") && external_place(operand(term, 2), scope, true);
    }

    void check_closure(const Json& term, const Scope& scope) {
        const auto op = operand(term, 0).text();
        if (op == "var") {
            const auto it = scope.values.find(operand(term, 1).text());
            if (it != scope.values.end() && it->second != &term
                && operand(*it->second, 0).text() != "var")
                check_closure(*it->second, scope);
            return;
        }
        if (op != "CLOSURE" && op != "FN_ADDR") return;
        for (size_t i = 2; i < term.items().size(); ++i) {
            const auto target = operand(term, i).text();
            if (!target.starts_with("$closure.")) continue;
            const auto function = functions_.find(target);
            if (function != functions_.end() && checked_closures_.insert(target).second)
                check_function(*function->second, scope, true);
            return;
        }
    }

    void visit(const Json& term, Scope& scope) {
        const auto op = operand(term, 0).text();
        if (op == "CLOSURE" || op == "FN_ADDR") return;
        if ((op == "set" || op == "SET") && external_place(operand(term, 1), scope))
            subset("a write to external mutable state");
        if ((op == "update" || op == "UPDATE") && external_place(operand(term, 2), scope))
            subset("a write to external mutable state");
        if (op == "call") {
            const auto link = operand(term, 1).text();
            if (link.starts_with("$impl.Rx.bind$")) check_closure(operand(term, 4), scope);
            if (link == "memo" || link.ends_with(".memo")) check_closure(operand(term, 2), scope);
        }
        if (op == "struct" || op == "struct_spread") {
            const auto type = operand(term, 1).text();
            for (size_t i = op == "struct" ? 2 : 3; i + 1 < term.items().size(); i += 2) {
                const auto field = operand(term, i).text();
                if ((type == "WhenProps" && (field == "then_view=" || field == "else_view="))
                    || (type.starts_with("EachProps") && field == "render=")
                    || (type.starts_with("VirtualListProps") && field == "render_row="))
                    check_closure(operand(term, i + 1), scope);
            }
        }
        for (const auto& child : term.items()) visit(child, scope);
        if (op == "LET" || op == "let") {
            const auto name = operand(term, 1).text();
            scope.local_types[name] = operand(term, 2).text();
            scope.values[name] = &operand(term, 3);
        }
    }

    SourceSpan span_;
    std::set<std::string, std::less<>> checked_closures_;
    std::map<std::string, const Json*, std::less<>> functions_, identities_;
};

struct ShaderSource {
    fs::path path;
    std::string text;
};

ShaderSource load_shader_source(fs::path base, const fs::path& file, std::string_view digest) {
    for (;;) {
        const auto path = (base / file).lexically_normal();
        std::ifstream stream(path, std::ios::binary);
        if (stream) {
            std::string text{std::istreambuf_iterator<char>(stream), {}};
            if (digest.empty() || common::sha256_hex(text) == digest) return {path, std::move(text)};
        }
        if (file.is_absolute() || base == base.parent_path()) return {};
        base = base.parent_path();
    }
}

// The checked call begins at the callee. Locate the literal's spelling to
// retain the Kova byte offset of every WGSL byte, including decoded escapes.
std::vector<size_t> shader_offsets(std::string_view call, size_t start, std::string_view wgsl) {
    const auto skip_trivia = [&](size_t pos) {
        for (;;) {
            pos = call.find_first_not_of(" \t\r\n", pos);
            if (pos == call.npos) return call.size();
            if (!call.substr(pos).starts_with("//")) return pos;
            pos = call.find('\n', pos);
        }
    };
    auto p = call.find('(');
    if (p == call.npos) return {};
    p = skip_trivia(p + 1);
    while (p < call.size() && call[p] == '(') p = skip_trivia(p + 1);
    if (p == call.size() || call[p++] != '"') return {};
    std::vector<size_t> offsets;
    offsets.reserve(wgsl.size() + 1);
    for (; p < call.size() && call[p] != '"'; ++p) {
        offsets.push_back(start + p);
        if (call[p] == '\\' && ++p == call.size()) return {};
    }
    if (p == call.size() || offsets.size() != wgsl.size()) return {};
    offsets.push_back(start + p);
    return offsets;
}

} // namespace

std::vector<Diagnostic> check_ui_policy(const sema::Json& analysis_doc) {
    Policy policy(analysis_doc);
    for (const auto& function : analysis_doc.at("functions").items()) policy.check(function);
    return std::move(policy.diagnostics);
}

std::vector<Diagnostic> check_ui_shaders(std::string_view bytes, const fs::path& entry) {
    const auto document = sema::JsonReader(bytes).read();
    const auto base = fs::absolute(fs::is_directory(entry) ? entry : entry.parent_path()).lexically_normal();
    std::map<uint32_t, const Json*> sources;
    for (const auto& source : document.at("sources").items())
        if (const auto id = source.at("id").number<uint32_t>()) sources.emplace(*id, &source);
    std::map<uint32_t, ShaderSource> loaded;
    std::set<std::tuple<std::string, uint32_t, uint32_t>> checked;
    std::vector<Diagnostic> diagnostics;
    for (const auto& function : document.at("functions").items()) {
        for (const auto& call : function.at("calls").items()) {
            if (call.at("callee").text() != "x.ui.ShaderView") continue;
            const auto& location = call.at("span");
            auto span = source_span(location);
            if (!checked.emplace(span.file, span.line, span.col).second) continue;
            const auto& arg = operand(call.at("term"), 2);
            const auto wgsl = operand(arg, 0).text() == "str" ? decode_kir_string(operand(arg, 1).text())
                                                              : std::nullopt;
            if (!wgsl) {
                diagnostics.push_back(diagnostic("E_UI_WGSL_INVALID",
                    "ShaderView requires a WGSL string literal as its first argument", span));
                continue;
            }
            const auto result = view_backend::validate_wgsl(*wgsl);
            if (result) continue;
            const auto id = location.at("source_id").number<uint32_t>();
            const auto offset = location.at("offset").number<size_t>();
            const auto end = location.at("end_offset").number<size_t>();
            if (id && offset && end && *offset < *end) {
                auto [it, inserted] = loaded.try_emplace(*id);
                if (inserted) {
                    const auto found = sources.find(*id);
                    const auto hash = found == sources.end() ? std::string{}
                        : found->second->at("content_sha256").text();
                    it->second = load_shader_source(base, span.file, hash);
                }
                const auto& source = it->second;
                if (!source.path.empty() && *end <= source.text.size()) {
                    const auto spelling = std::string_view(source.text).substr(*offset, *end - *offset);
                    const auto offsets = shader_offsets(spelling, *offset, *wgsl);
                    if (!offsets.empty())
                        span = view_backend::map_wgsl_span(*result.error, span.file, source.text, offsets);
                }
            }
            diagnostics.push_back(diagnostic(std::string(result.error->code), result.error->message, span));
        }
    }
    return diagnostics;
}

} // namespace kova::ui_tool
