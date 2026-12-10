#include "kova/ui/sim_window.hpp"
#include "kova/sema/json.hpp"
#include "kova/view_backend/kview_wire.hpp"
#include "kova/view_backend/kview_verifier.hpp"
#include "kova_client.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <source_location>

namespace {

using namespace kova::ui;
using namespace kova::view_backend;

constexpr auto static_shader = R"(
struct Uniforms {
    brightness: f32,
    tint: vec3f,
    mode: u32,
    colors: array<vec4f, 2>,
    transform: mat4x4f,
}
fn shade(uv: vec2f) -> vec4f {
    // kova.time is only in a comment.
    /* /* kova.time */ kova.time */
    return vec4f(uv * kova.scale, uniforms.brightness, 1.0);
}
)";
constexpr auto animated_shader = R"(
fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, sin(kova /* frame */ . time), 1.0);
}
)";

void require(bool pass, std::string_view message,
             const std::source_location& at = std::source_location::current()) {
    if (!pass) throw std::runtime_error(std::to_string(at.line()) + ": " + std::string(message));
}

void validation() {
    constexpr std::string_view invalid = "E_UI_WGSL_INVALID", too_large = "E_UI_WGSL_TOO_LARGE";
    const auto checked = validate_wgsl(static_shader);
    require(checked && checked.is_static, "static WGSL with nested comments");
    require(checked.uniform_size == 128 && checked.uniforms.size() == 5, "uniform struct layout");
    require(checked.uniforms[0].offset == 0 && checked.uniforms[1].offset == 16 &&
            checked.uniforms[2].offset == 28 && checked.uniforms[3].offset == 32 &&
            checked.uniforms[3].stride == 16 && checked.uniforms[4].offset == 64,
            "uniform field offsets and array stride");
    require(!validate_wgsl(animated_shader).is_static, "time token across comment");
    const auto rejects = [&](std::string_view source, std::string_view code = "E_UI_WGSL_INVALID") {
        const auto result = validate_wgsl(source);
        require(!result && result.error->code == code, source.substr(0, 120));
    };
    rejects("fn helper(x: f32) -> f32 { return x; }");
    rejects("fn shade(uv: vec2f) -> f32 { return 1.0; }");
    rejects("fn shade(uv: vec2f) -> vec4f { return uv; }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.0, 1.0; }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(kova.speed); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(true); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(clamp(uv)); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(sin(true), 0.0, 0.0, 1.0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(sin(1u), 0.0, 0.0, 1.0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(abs(true), 0.0, 0.0, 1.0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { return vec4f(clamp(uv, 0.0, 1.0), 0.0, 0.0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { let u: vec5f = uv; return vec4f(0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { loop {} return vec4f(0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { while true {} return vec4f(0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { for (;;) {} return vec4f(0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { for (var i = 0; i < 4; i++) { i--; } return vec4f(0); }");
    rejects("fn shade(uv: vec2f) -> vec4f { let p = &uv; return vec4f(0); }");
    rejects("struct Uniforms { a: array<vec4f> }");
    rejects("struct Uniforms { a: array<f32, 4> }");
    rejects("struct Uniforms { @align(4) a: vec4f }");
    rejects("struct Uniforms { @size(8) a: vec4f }");
    rejects("struct Uniforms { a: array<mat4x4f, 65> }", too_large);
    require(static_cast<bool>(validate_wgsl(
        "fn shade(uv: vec2f) -> vec4f { var n = 0; for (var i = 0; i < 4; i++) { n += i; }"
        " return vec4f(uv, f32(n), 1.0); }")), "bounded loops");
    require(static_cast<bool>(validate_wgsl(
        "fn shade(uv: vec2f) -> vec4f { return vec4f(uniforms.tint[0], 1.0); }"
        "struct Uniforms { tint: array<vec3f, 2> }")), "uniform vector width and forward layout");
    require(static_cast<bool>(validate_wgsl(
        "fn shade(uv: vec2f) -> vec4f { return vec4f(mix(uv, vec2f(1), 0.25), 0.0, 1.0); }")),
        "valid WGSL builtin overload");
    require(static_cast<bool>(validate_wgsl(
        "fn shade(uv: vec2f) -> vec4f { return vec4f(sin(uv), 0.0, 1.0); }")),
        "vector WGSL builtin overload");
    const auto max_uniforms = validate_wgsl(std::string("struct Uniforms { a: array<mat4x4f, 64> }") +
                                           animated_shader);
    require(max_uniforms && max_uniforms.uniform_size == kMaxShaderUniformBytes, "4096-byte boundary");

    std::string max_source = animated_shader;
    max_source.resize(kMaxShaderSourceBytes, ' ');
    require(static_cast<bool>(validate_wgsl(max_source)), "64 KiB boundary");
    max_source.push_back(' ');
    rejects(max_source, too_large);

    const std::string kova_source = "pub fn draw() {\n    ShaderView(\"// comment\\ninvalid\", props)\n}";
    const auto body = kova_source.find("// comment");
    const auto escaped = kova_source.find("\\n");
    const auto end = kova_source.find('"', body);
    std::vector<size_t> offsets;
    for (auto i = body; i <= end; ++i) {
        offsets.push_back(i);
        if (i == escaped) ++i;
    }
    const auto error = validate_wgsl("// comment\ninvalid").error.value();
    const auto span = map_wgsl_span(error, "example.kova", kova_source, offsets);
    require(error.code == invalid && span.file == "example.kova" && span.line == 2 &&
            span.col == kova_source.find("invalid") - kova_source.find('\n') &&
            span.end_col - span.col == 7, "decoded WGSL maps to Kova's original spelling");
}

class Recorder final : public ShaderCompositor {
public:
    std::string calls;
    ShaderBuiltins builtins{};
    ShaderClip clip{};
    std::vector<std::byte> uniform_bytes;
    bool available = true;

    void paint_background(NodeId) override { calls += 'B'; }
    bool render_shader(NodeId, const ShaderFrame& frame) override {
        calls += 'R';
        builtins = frame.kova;
        uniform_bytes.assign(frame.uniforms.begin(), frame.uniforms.end());
        return available;
    }
    void paint_shader(NodeId, const ShaderClip& shape) override {
        calls += 'S';
        clip = shape;
    }
    void paint_children(NodeId) override { calls += 'C'; }
};

void compositing() {
    LayoutPipeline layout({120, 120});
    NodeSpec scroller;
    scroller.primitive = PrimitiveKind::Scroll;
    scroller.style.height = 100;
    const auto root = layout.create_node(kNoNode, scroller);
    NodeSpec card;
    card.style.width = card.style.height = 80;
    card.style.paint.radius = 20;
    const auto node = layout.create_node(root, card);
    NodeSpec button;
    button.role = Role::Button;
    layout.create_node(node, button);
    layout.set_shader(node, std::make_unique<ShaderView>(static_shader));
    (void)layout.commit();
    auto& shader = *layout.shader(node);
    Recorder recorder;
    const auto draw = [&](std::string_view order, float scale = 2) {
        recorder.calls.clear();
        shader.composite(node, recorder, 7, scale);
        require(recorder.calls == order, recorder.calls);
    };
    require(shader.is_static() && shader.needs_frame() && !shader.needs_continuous_redraw(), "static first frame");
    draw("BRSC");
    require(!shader.needs_frame() && recorder.builtins.size == std::array{80.0f, 80.0f} &&
            recorder.builtins.time == 7 && recorder.builtins.scale == 2, "frame builtins");
    require(!recorder.clip.contains(0, 0) && recorder.clip.contains(5, 5) &&
            recorder.clip.contains(40, 0) && !recorder.clip.contains(80, 40),
            "continuous corner curve and edge clipping");
    draw("BSC");
    shader.set_uniform("brightness", 1.0f);
    require(shader.needs_frame(), "changed uniform wakes static shader");
    draw("BRSC");
    float brightness = 0;
    std::memcpy(&brightness, recorder.uniform_bytes.data(), sizeof(brightness));
    require(brightness == 1, "packed typed uniform");
    shader.set_uniform("brightness", 1.0f);
    require(!shader.needs_frame(), "identical bytes preserve cached frame");
    bool type_error = false;
    try { shader.set_uniform("brightness", uint32_t{1}); }
    catch (const std::invalid_argument&) { type_error = true; }
    require(type_error, "wrong uniform type");
    shader.set_visible(false);
    shader.set_uniform("brightness", 0.5f);
    require(!shader.needs_frame(), "occluded dirty shader sleeps");
    draw("BC");
    shader.set_visible(true);
    draw("BRSC");

    card.style.width = 60;
    card.style.paint.radius = 100;
    layout.set_style(node, card.style);
    (void)layout.commit();
    require(shader.needs_frame() && shader.clip().corner_radius == 30, "resize redraw and clamp radius");
    draw("BRSC");
    draw("BRSC", 1);
    draw("BSC", 1);

    layout.set_shader(node, std::make_unique<ShaderView>(animated_shader));
    auto& dynamic = *layout.shader(node);
    require(dynamic.needs_continuous_redraw(), "visible animated shader requests frames");
    scroller.style.composite.scroll_y = 200;
    layout.set_style(root, scroller.style);
    (void)layout.commit();
    require(!dynamic.needs_continuous_redraw() && !dynamic.needs_frame(), "scroll viewport culls shader");
    recorder.calls.clear();
    dynamic.composite(node, recorder, 8, 2);
    require(recorder.calls == "BC", "offscreen shader skips rendering and compositing");
    scroller.style.composite.scroll_y = 0;
    scroller.style.composite.opacity = 0;
    layout.set_style(root, scroller.style);
    (void)layout.commit();
    require(!dynamic.needs_continuous_redraw(), "invisible ancestor sleeps shader");
    scroller.style.composite.opacity = 1;
    layout.set_style(root, scroller.style);
    (void)layout.commit();
    require(dynamic.needs_continuous_redraw(), "shader resumes when visible");
}

void cli(const std::filesystem::path& tool) {
    using namespace kova::ui_tool;
    const ScratchDirectory files;
    const auto source = files.path() / "shader.kova";
    const auto hir = files.path() / "shader.jsonl";
    const std::string prefix = R"(import x.ui
@x.ui.view
fn card() -> UiNode {
    return ShaderView(")";
    const std::string suffix = R"(", ShaderProps {
        style: Style { width: 120, height: 80, radius: 18 },
        uniforms: Uniforms.from_slice([
            ShaderUniform { name: "color", value: ShaderUniformValue.Vec4f([0.25, 0.4, 0.75, 1.0]) },
        ]),
        children: UiChildren.from_slice([Text(TextProps { text: Rx.const("Native child") })]),
    })
}
)";
    const std::string layout = "struct Uniforms { color: vec4f, }\\n";
    const auto valid = prefix + layout + "fn shade(uv: vec2f) -> vec4f { return uniforms.color; }" + suffix;
    write_file(source, valid);
    const auto check = run_process(tool, {"check", source.string(), "--emit-view-hir=" + hir.string()});
    require(check.status == 0, check.err);
    const auto units = parse_view_hir_records(read_file(hir));
    require(units.size() == 1, "shader lowered to ViewHIR");
    const auto& unit = units.front();
    const auto wire = encode_kview_module(unit);
    const ViewHostRegistry registry{.target_abi_id = unit.target_abi_id,
                                    .state_layout_fingerprint = unit.state_layout_fingerprint};
    const auto verified = verify_kview_module(wire, registry, false);
    require(static_cast<bool>(verified), verified.diagnostic);
    SimWindow window({120, 80});
    window.mount_view_hir(units.front());
    const auto root = window.layout().root();
    require(window.layout().node(root).first_child != kNoNode, "native child mounted");
    auto* mounted = window.shader(root);
    require(mounted && mounted->is_static() && mounted->clip().corner_radius == 18, "shader layer mounted");
    Recorder recorder;
    mounted->composite(root, recorder, 0, 1);
    std::array<float, 4> color;
    require(recorder.uniform_bytes.size() == sizeof(color), "uniform bytes reach the compositor");
    std::memcpy(color.data(), recorder.uniform_bytes.data(), sizeof(color));
    require(color == std::array{0.25f, 0.4f, 0.75f, 1.0f} && recorder.calls == "BRSC",
            "Kova uniform values and layer order reach the compositor");
    const auto web = files.path() / "web";
    const auto built = run_process(tool, {"build", source.string(), "--target=web", "-o", web.string()});
    require(built.status == 0, built.err);
    const auto html = read_file(web / "index.html");
    const auto css = read_file(web / "app.css");
    const auto layer = html.find("<canvas");
    const auto child = html.find("Native child");
    require(layer != html.npos && child != html.npos && layer < child &&
            html.find("data-kova-shader-static") != html.npos &&
            html.find("kova-ui-shader.mjs") != html.npos &&
            std::filesystem::is_regular_file(web / "kova-ui-shader.mjs"), "web emits the shader before its children");
    require(css.find("isolation:isolate") != css.npos && css.find("z-index:-1") != css.npos,
            "web shader stacks inside the container background");

    const auto malformed = prefix + layout + "fn shade(uv: vec2f) -> f32 { return 0.0; }" + suffix;
    write_file(source, malformed);
    const auto error_offset = malformed.find("-> f32") + 3;
    const auto line_start = malformed.rfind('\n', error_offset) + 1;
    const auto line = std::count(malformed.begin(), malformed.begin() + line_start, '\n') + 1;
    const auto column = error_offset - line_start + 1;
    const auto result = run_process(tool, {"check", source.string(), "--format=json"});
    require(result.status == 1, result.out + result.err);
    const auto report = kova::sema::JsonReader(result.out).read();
    const auto& errors = report.at("diagnostics").items();
    require(errors.size() == 1 && errors.front().at("file").text() == "shader.kova" &&
            errors.front().at("code").text() == "E_UI_WGSL_INVALID" &&
            errors.front().at("line").number<size_t>() == static_cast<size_t>(line) &&
            errors.front().at("col").number<size_t>() == column, result.out);
    for (const auto& target : {Arguments{}, Arguments{"--target=web"}}) {
        Arguments build{"build", source.string()};
        build.insert(build.end(), target.begin(), target.end());
        const auto rejected = run_process(tool, build);
        require(rejected.status == 1 && rejected.err.find("E_UI_WGSL_INVALID") != std::string::npos,
                rejected.err);
    }

    auto invalid_uniform = valid;
    const auto uniform_name = invalid_uniform.find("name: \"color\"");
    require(uniform_name != std::string::npos, "missing shader uniform fixture");
    invalid_uniform.replace(uniform_name, 13, "name: \"missing\"");
    write_file(source, invalid_uniform);
    for (const auto& target : {Arguments{}, Arguments{"--target=web"}}) {
        Arguments build{"build", source.string()};
        build.insert(build.end(), target.begin(), target.end());
        const auto rejected = run_process(tool, build);
        require(rejected.status == 1 && rejected.err.find("E_UI_WGSL_INVALID") != std::string::npos,
                rejected.err);
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        validation();
        compositing();
        if (argc == 2) cli(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
