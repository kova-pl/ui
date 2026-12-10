#include "../tools/kova_ui/state_snap.hpp"
#include "../tools/kova_ui/ui_check.hpp"
#include "../tools/kova_ui/view_hir_lowerer.hpp"

#include "kova/runtime/rt_kview_vm.h"
#include "kova/ui/canvas.hpp"
#include "kova/ui/sim_window.hpp"
#include "kova/view_backend/html_emitter.hpp"
#include "kova/view_backend/kview_verifier.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {

namespace fs = std::filesystem;
using kova::sema::JsonReader;
using kova::ui_tool::LowerResult;
using kova::ui_tool::lower_analysis_file;
using kova::ui_tool::lower_analysis_json;
using namespace kova::view_backend;

constexpr auto kControls = R"json({
  "schema":"kova.analysis.v1","pointer_bytes":8,
  "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
  "functions":[{
    "name":"panel","package":"controls","link_name":"panel",
    "annotations":[{"qualified_name":"x.ui.view"}],
    "span":{"file":"controls.kova","line":3,"col":1},
    "kir_body":[["FN","panel","struct:UiNode"],["RET",["call","Column",["struct","ColumnProps",
      "children=",["SLICE_LITERAL","struct:UiNode",
        ["call","Image",["struct","ImageProps",
          "src=",["call","$impl.Rx.const$str",["str","\"/img?a=1&b=2\""]],
          "alt=",["str","\"A \\\"photo\\\"\""]]],
        ["call","Input",["struct","InputProps",
          "value=",["call","$impl.Rx.const$str",["str","\"Initial\""]],
          "placeholder=",["str","\"Type <here>\""],
          "on_input=",["wrap","some","opt:",["closure:",[["str"]],":",["void"]],
            ["CLOSURE",["closure:",[["str"]],":",["void"]],"changed"]]]]]]]]]
  }],
  "symbols":[
    {"name":"Column","link_name":"Column","package":"x.ui","span":{"source_id":1}},
    {"name":"Image","link_name":"Image","package":"x.ui","span":{"source_id":1}},
    {"name":"Input","link_name":"Input","package":"x.ui","span":{"source_id":1}},
    {"name":"changed","link_name":"changed","package":"controls","pub":true,
     "params":[{"type":"String","type_ref":"str"}],"return_type":"void","return_type_ref":"void"}
  ]
})json";

void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void check_lowered(const LowerResult& result) {
    if (result.ok()) return;
    for (const auto& diagnostic : result.diagnostics)
        std::cerr << diagnostic.file << ':' << diagnostic.line << ':' << diagnostic.col << ' '
                  << diagnostic.code << ' ' << diagnostic.message << '\n';
    check(false, "analysis lowering failed");
}

std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    check(bool(file), "could not open " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string render(const ViewHirUnit& unit, const ViewHostRegistry& registry, const SsrDataSource& data) {
    const auto& input = unit.templates.at(0).nodes.at(2);
    const SsrEventBinding input_event{{0, input.structural_slot_id}, 1, 0, "input", {}};
    const auto view = compile_view_hir_to_ssr(unit, {.events = std::span(&input_event, 1), .host_registry = &registry});
    std::array<char, 8192> storage{};
    SsrBuffer out(storage);
    check(render_ssr_stream(view, data, out) == SsrRenderResult::Ok, "could not render controls to HTML");
    return std::string(out.written());
}

void check_virtual_accessibility() {
    std::string analysis = R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
      "functions":[{
        "name":"chapter","package":"reader","link_name":"chapter",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "span":{"file":"reader.kova","line":3,"col":1},
        "kir_body":[["FN","chapter","struct:UiNode"],["RET",["call","Canvas",["struct","CanvasProps",
          "role=",["enum","Role","Heading","2"],
          "heading_level=",["wrap","some","opt:u8",["scalar","u8","6"]],
          "role_description=",["str","\"Document section\""],
          "virtual_accessibility=",["wrap","some","opt:",["closure:",[],":",["struct:ListItems"]],
            ["CLOSURE",["closure:",[],":",["struct:ListItems"]],"read"]]
        ]]]]
      }],
      "symbols":[{"name":"Canvas","link_name":"Canvas","package":"x.ui","span":{"source_id":1}}]
    })json";
    const auto result = lower_analysis_json(analysis);
    check_lowered(result);
    const auto& unit = result.views.at(0);
    const auto view = compile_view_hir_to_ssr(unit);
    std::array<char, 1024> buffer;
    SsrBuffer out(buffer);
    check(render_ssr_stream(view, {}, out) == SsrRenderResult::Ok, "could not render accessible canvas");
    check(out.written().find("data-kova-virtual-accessibility role=\"heading\" aria-level=\"6\" "
                             "aria-roledescription=\"Document section\"") != std::string_view::npos,
          "lowered Canvas omits accessibility properties");
    const auto level = analysis.find("\"u8\",\"6\"");
    check(level != analysis.npos, "fixture heading level missing");
    analysis.replace(level, std::string_view("\"u8\",\"6\"").size(), "\"u8\",\"7\"");
    check(!lower_analysis_json(analysis).ok(), "lowerer accepted out-of-range heading");
}

void check_controls(const LowerResult& result) {
    check_lowered(result);
    check(result.views.size() == 1, "expected one view");
    const auto& unit = result.views.front();
    check(parse_view_hir_json(result.view_hir_jsonl) == unit, "ViewHIR JSON round trip");
    const auto& nodes = unit.templates.at(0).nodes;
    check(nodes.size() == 3 && nodes[1].primitive == PrimitiveKind::Image && nodes[2].primitive == PrimitiveKind::Input,
          "control primitive tags");
    check(std::ranges::any_of(nodes[1].props, [](const PropertyWrite& prop) {
        return prop.property_id == PropertyId::Src && prop.dirty_tier == DirtyTier::DIRTY_PAINT;
    }), "image source property");
    check(nodes[2].event_bindings == std::vector<EventBinding>{{1, 0}}, "input event ID");
    check(unit.callback_imports.size() == 1 && unit.callback_imports[0].role == CallbackRole::EventVoid,
          "input callback role");

    ViewHostRegistry registry;
    registry.target_abi_id = unit.target_abi_id;
    registry.state_layout_fingerprint = unit.state_layout_fingerprint;
    registry.callback_imports.push_back({unit.callback_imports[0], {CodecId::GermanString24}, {}});
    const auto wire = encode_kview_module(unit, {.include_source_map = true});
    const auto verified = verify_kview_module(wire, registry, false);
    check(bool(verified), verified.diagnostic);
    KovaKviewModule module{};
    const auto verify = [](void* context, const uint8_t* bytes, size_t size, bool sandbox) {
        return bool(verify_kview_module({bytes, size}, *static_cast<ViewHostRegistry*>(context), sandbox));
    };
    check(kova_kview_prepare_native(&module, wire.data(), wire.size(), verify, &registry) == KOVA_KVIEW_OK,
          "could not prepare controls from KVW1");
    KovaKviewBinding binding{&module, nullptr, 0, 0};
    KovaKviewHost native_host{};
    native_host.platform_mask = PLATFORM_SIM;
    native_host.context = &registry;
    native_host.resolve_callback = [](void* context, uint64_t id, uint64_t signature,
                                      KovaKviewCallbackRole role, KovaKviewCallback* out) {
        const auto& callback = static_cast<ViewHostRegistry*>(context)->callback_imports.front().import;
        if (id != callback.callback_id || signature != callback.signature_id || role != KOVA_KVIEW_EVENT_VOID)
            return false;
        static constexpr KovaKviewCodec parameters[] = {KOVA_KVIEW_STRING};
        out->parameters = parameters;
        out->parameter_count = std::size(parameters);
        out->invoke = [](void*, KovaKviewLocation, const KovaKviewValue*, size_t, KovaKviewValue*) { return true; };
        return true;
    };
    std::array<std::byte, 8192> arena{};
    KovaKviewFrame frame{};
    check(kova_kview_execute(&binding, &native_host, nullptr, arena.data(), arena.size(), &frame) == KOVA_KVIEW_OK,
          "KVW1 control execution");
    const std::span ops(frame.ops, frame.op_count);
    const auto has_property = [&](PropertyId id, std::string_view value) {
        return std::ranges::any_of(ops, [&](const auto& op) {
            return op.kind == KOVA_KVIEW_SET_PROP && op.property_id == static_cast<uint16_t>(id)
                && std::string_view(op.data.value.text.data, op.data.value.text.length) == value;
        });
    };
    check(has_property(PropertyId::Src, "/img?a=1&b=2"), "KVW1 image source");
    check(has_property(PropertyId::Placeholder, "Type <here>"), "KVW1 input placeholder");

    const auto html = render(unit, registry, {});
    check(html.find("src=\"/img?a=1&amp;b=2\" alt=\"A &quot;photo&quot;\"") != html.npos, "SSR image");
    check(html.find("placeholder=\"Type &lt;here&gt;\" value=\"Initial\"") != html.npos, "SSR input attributes");
    check(html.find("data-kova-on-input=") != html.npos, "SSR input event");

    auto unsafe_url = unit;
    for (auto& prop : unsafe_url.templates[0].nodes[1].props)
        if (prop.property_id == PropertyId::Src) prop.value.text = "javascript:alert(1)";
    const auto sanitized = render(unsafe_url, registry, {});
    check(sanitized.find("src=\"\"") != sanitized.npos, "SSR rejects unsafe image URLs");

    kova::ui::HirHostBindings host;
    bool dispatched = false;
    host.event_ids[static_cast<size_t>(kova::ui::EventKind::Input)] = 1;
    host.dispatch_event = [&](auto&, const CallbackImport& callback, const auto& event) {
        dispatched = true;
        check(callback == unit.callback_imports.front() && event.text == "Edited", "SimWindow input dispatch");
    };
    kova::ui::SimWindow sim({400, 200});
    sim.mount_view_hir(unit, std::move(host));
    const auto image = sim.layout().node(sim.layout().root()).first_child;
    const auto input = sim.layout().node(image).next_sibling;
    check(sim.layout().node(image).primitive == PrimitiveKind::Image, "SimWindow image mounted");
    check(sim.layout().node(input).primitive == PrimitiveKind::Input, "SimWindow input mounted");
    sim.input_text(input, "Edited");
    check(dispatched, "SimWindow routed input event");
}

void check_legacy_view() {
    std::string legacy = kControls;
    constexpr std::string_view modern = R"("qualified_name":"x.ui.view")";
    legacy.replace(legacy.find(modern), modern.size(), R"("name":"view","qualified_name":"view")");
    constexpr std::string_view provenance = R"(,"from_bundled":true)";
    legacy.erase(legacy.find(provenance), provenance.size());
    check(lower_analysis_json(legacy).views.empty(), "bare identity accepted without confirmed fallback");
    check_controls(lower_analysis_json(legacy, {
        .verify_bundled_source = [](const auto& source) {
            return source.at("id").template number<int64_t>() == 1;
        },
        .legacy_bare_views = true,
    }));
    const int64_t bundled[] = {1};
    check_controls(lower_analysis_json(legacy, {.legacy_bare_views = true, .trusted_ui_sources = bundled}));
}

void check_empty_owned_lists() {
    const std::string analysis = R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
      "functions":[{
        "name":"empty","package":"x.ui","link_name":"empty",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "span":{"file":"empty.kova","line":3,"col":1},
        "kir_body":[["FN","empty","struct:UiNode"],["RET",["call","Column",["struct","ColumnProps",
          "children=",["SLICE_LITERAL","slice:struct:UiNode",
            ["call","Container",["struct","ContainerProps",
              "children=",["struct","UiChildren","count=",["scalar","i64","0"],
                "head=",["wrap","none","opt:",["closure:",[],":",["struct:UiChild"]]]]]],
            ["call","ShaderView",["str","\"fn shade(uv: vec2f) -> vec4f { return vec4f(1.0); }\""],
              ["struct","ShaderProps","children=",["struct","UiChildren"],
                "uniforms=",["struct","Uniforms",
                  "head=",["wrap","none","opt:",["closure:",[],":",["struct:UniformEntry"]]]]]]]]]]]
      }],
      "symbols":[
        {"name":"Column","link_name":"Column","package":"x.ui","span":{"source_id":1}},
        {"name":"Container","link_name":"Container","package":"x.ui","span":{"source_id":1}},
        {"name":"ShaderView","link_name":"ShaderView","package":"x.ui","span":{"source_id":1}}
      ]
    })json";
    const auto result = lower_analysis_json(analysis);
    check_lowered(result);
    const auto& nodes = result.views.at(0).templates.at(0).nodes;
    check(nodes.size() == 3 && nodes[1].children.empty() && nodes[2].children.empty(),
          "empty UiChildren produces no child edges");
    check(std::ranges::any_of(nodes[2].props, [](const auto& prop) {
        return prop.property_id == PropertyId::ShaderSource;
    }), "empty Uniforms preserves the shader source");
    check(std::ranges::none_of(nodes[2].props, [](const auto& prop) {
        return prop.property_id == PropertyId::ShaderUniforms;
    }), "empty Uniforms produces no uniform bytes for a shader without uniforms");

    const auto reject = [&](std::string_view literal, std::string_view dynamic,
                            std::string_view code, std::string_view message) {
        auto source = analysis;
        const auto at = source.find(literal);
        check(at != source.npos, "owned list fixture");
        source.replace(at, literal.size(), dynamic);
        const auto failed = lower_analysis_json(source);
        check(std::ranges::any_of(failed.diagnostics, [&](const auto& diagnostic) {
            return diagnostic.code == code && diagnostic.message.find(message) != std::string::npos;
        }), "dynamic owned list diagnostic");
    };
    reject(R"(["scalar","i64","0"])", R"(["var","runtime_count"])",
           "E_UI_VIEW_HIR", "dynamic children");
    reject(R"(["wrap","none","opt:",["closure:",[],":",["struct:UniformEntry"]]])",
           R"(["var","runtime_head"])", "E_UI_WGSL_INVALID", "literal list of initial uniforms");
}

void check_baked_first_frame() {
    std::string source = kControls;
    const auto replace = [&](std::string_view original, std::string_view replacement) {
        const auto at = source.find(original);
        check(at != source.npos, "constant fixture");
        source.replace(at, original.size(), replacement);
    };
    replace(R"(["str","\"Initial\""])", R"(["bin","++",["str","\"First \""],["str","\"frame\""]])");
    replace(R"(["struct","ColumnProps",)", R"(["struct","ColumnProps",
        "style=",["struct","Style","width=",["bin","+",["scalar","f32","40.5"],["int","3"]]],)");
    const auto result = lower_analysis_json(source);
    check_lowered(result);
    const auto& unit = result.views.front();
    const auto& nodes = unit.templates.front().nodes;
    check(nodes[2].rx_bindings.empty(), "static text emitted as a first-frame property");
    check(std::ranges::any_of(nodes[2].props, [](const auto& prop) {
        return prop.property_id == PropertyId::Text && prop.value.text == "First frame";
    }), "literal concatenation was baked");
    check(std::ranges::any_of(unit.style_constants.at(nodes[0].style_idx).props, [](const auto& prop) {
        return prop.property_id == PropertyId::Width && prop.value.bits == std::bit_cast<uint32_t>(43.5f);
    }), "literal arithmetic was baked into the style table");
    const std::array signal{ExprInstruction{ExprOp::ReadSignal, {}, 0}};
    check(!fold_literal_expression(signal), "signal reads remain dynamic");
}

void check_declarative_layout() {
    std::string source = kControls;
    constexpr std::string_view marker = R"(["struct","ColumnProps",)";
    source.insert(source.find(marker) + marker.size(), R"(
        "style=",["struct","Style",
          "display=",["enum","Display","Grid","2"],
          "grid_template_columns=",["str","\"40px 1fr\""],
          "grid_template_rows=",["str","\"50px\""],
          "column_gap=",["int","4"],
          "use_safe_area=",["bool","1"],
          "use_keyboard_inset=",["bool","1"]],)");
    constexpr std::string_view input_marker = R"(["struct","InputProps",)";
    source.insert(source.find(input_marker) + input_marker.size(), R"(
        "style=",["struct","Style","font_variant_numeric=",["enum","FontVariantNumeric","TabularNums","1"]],)");
    const auto result = lower_analysis_json(source);
    check_lowered(result);
    const auto& unit = result.views.front();
    kova::ui::HirHostBindings bindings;
    bindings.event_ids[static_cast<size_t>(kova::ui::EventKind::Input)] = 1;
    bindings.dispatch_event = [](auto&, const auto&, const auto&) {};
    kova::ui::SimWindow sim({160, 100});
    sim.set_environment({{6, 4, 10, 8}, {18}});
    sim.mount_view_hir(unit, std::move(bindings));
    const auto image = sim.layout().node(sim.layout().root()).first_child;
    const auto input = sim.layout().node(image).next_sibling;
    check(sim.layout().node(image).bounds == kova::ui::Rect{8, 6, 40, 50}, "native grid first cell");
    check(sim.layout().node(input).bounds == kova::ui::Rect{52, 6, 104, 50}, "native grid fraction");
    check(sim.layout().node(input).style.font_variant_numeric == kova::ui::FontVariantNumeric::TabularNums,
          "numeric font variant reaches the layout engine");

    ViewHostRegistry registry;
    registry.target_abi_id = unit.target_abi_id;
    registry.state_layout_fingerprint = unit.state_layout_fingerprint;
    registry.callback_imports.push_back({unit.callback_imports[0], {CodecId::GermanString24}, {}});
    const auto wire = encode_kview_module(unit);
    check(bool(verify_kview_module(wire, registry, false)), "layout styles round-trip through KVW1");
    const auto& label = unit.templates.front().nodes[2];
    const SsrEventBinding input_event{{0, label.structural_slot_id}, 1, 0, "input", {}};
    const auto web = compile_view_hir_to_ssr(unit, {.events = std::span(&input_event, 1), .host_registry = &registry});
    for (auto css : {"display:grid", "grid-template-columns:40px 1fr", "column-gap:4px",
                     "font-variant-numeric:tabular-nums", "env(safe-area-inset-bottom,0px)",
                     "env(keyboard-inset-height,0px)"}) {
        check(web.css().find(css) != std::string_view::npos, css);
    }
}

void check_canvas_tape() {
    const auto result = lower_analysis_json(R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
      "functions":[{"name":"chart","package":"charts","link_name":"chart",
        "annotations":[{"qualified_name":"x.ui.view"}],
        "kir_body":[["FN","chart","struct:UiNode"],["RET",["call","Canvas",["struct","CanvasProps",
          "style=",["struct","Style","width=",["int","48"],"height=",["int","24"],
            "repaint_boundary=",["int","1"]]]]]]}],
      "symbols":[{"name":"Canvas","link_name":"Canvas","package":"x.ui","span":{"source_id":1}}]
    })json");
    check_lowered(result);
    const auto& unit = result.views.at(0);
    const auto& view = unit.templates.at(0);
    const auto& node = view.nodes.at(0);
    check(node.primitive == PrimitiveKind::Canvas && node.dirty_tier == DirtyTier::DIRTY_LAYOUT &&
          (node.boundary_flags & BOUNDARY_REPAINT_LAYER), "lowered Canvas geometry and repaint boundary");

    kova::ui::CanvasRecorder recorder;
    recorder.rect(0, 0, 12, 12);
    recorder.fill();
    const auto tape = recorder.snapshot_tape();
    const std::array records{KviewCanvasTape{view.template_id, node.structural_slot_id, tape}};
    const auto wire = encode_kview_module(unit, {.canvas_tapes = records});
    ViewHostRegistry registry;
    registry.target_abi_id = unit.target_abi_id;
    registry.state_layout_fingerprint = unit.state_layout_fingerprint;
    const auto verified = verify_kview_module(wire, registry, false);
    check(bool(verified), verified.diagnostic);
    const auto assets = render_ssg(compile_view_hir_to_ssr(unit, {.canvas_tapes = records}));
    check(assets && assets->html.find("data-kova-canvas-tape=") != std::string::npos &&
          assets->css.find("contain:size layout paint") != std::string::npos,
          "lowered Canvas tape needs a contained bitmap");
}

void check_align_self_boundaries() {
    for (const bool stretch : {false, true}) {
        std::string source = kControls;
        constexpr std::string_view parent = R"(["struct","ColumnProps",)";
        source.insert(source.find(parent) + parent.size(), stretch ? R"(
            "style=",["struct","Style","width=",["int","160"],"align=",["enum","Align","Center","2"]],)" : R"(
            "style=",["struct","Style","width=",["int","160"],"align=",["enum","Align","Stretch","0"]],)");
        constexpr std::string_view input = R"(["struct","InputProps",)";
        source.insert(source.find(input) + input.size(), stretch ? R"(
            "style=",["struct","Style","height=",["int","20"],"align_self=",["enum","Align","Stretch","0"]],)" : R"(
            "style=",["struct","Style","height=",["int","20"],"align_self=",["enum","Align","Center","2"]],)");
        const auto result = lower_analysis_json(source);
        check_lowered(result);
        const auto& node = result.views.front().templates.front().nodes.at(2);
        check(bool(node.boundary_flags & BOUNDARY_RELAYOUT_RIGID) == stretch,
              "rigidity must use the child's alignment override");
    }
}

void check_align_auto() {
    std::string source = kControls;
    constexpr std::string_view parent = R"(["struct","ColumnProps",)";
    source.insert(source.find(parent) + parent.size(), R"(
        "style=",["struct","Style","align=",["enum","Align","Auto","5"]],)");
    const auto rejected = lower_analysis_json(source);
    check(!rejected.ok() && rejected.views.empty() && rejected.view_hir_jsonl.empty(),
          "Align.Auto in Style.align must be rejected before mounting");
    check(rejected.diagnostics.at(0).code == "E_UI_VIEW_HIR" &&
          rejected.diagnostics.at(0).message.find("Style.align_self") != std::string::npos,
          "Align.Auto diagnostic must identify the supported field");

    source = kControls;
    constexpr std::string_view input = R"(["struct","InputProps",)";
    source.insert(source.find(input) + input.size(), R"(
        "style=",["struct","Style","align_self=",["enum","Align","Auto","5"]],)");
    const auto accepted = lower_analysis_json(source);
    check_lowered(accepted);
    kova::ui::HirHostBindings bindings;
    bindings.event_ids[static_cast<size_t>(kova::ui::EventKind::Input)] = 1;
    bindings.dispatch_event = [](auto&, const auto&, const auto&) {};
    kova::ui::SimWindow sim({160, 100});
    sim.mount_view_hir(accepted.views.front(), std::move(bindings));
    const auto image = sim.layout().node(sim.layout().root()).first_child;
    const auto id = sim.layout().node(image).next_sibling;
    check(sim.layout().node(id).style.align_self == kova::ui::Align::Auto,
          "Align.Auto remains valid for Style.align_self");
}

void check_rich_input_diagnostics() {
    constexpr std::string_view props = R"(["struct","InputProps",)";
    const auto with_field = [&](std::string_view field, std::string_view value) {
        std::string source = kControls;
        source.insert(source.find(props) + props.size(),
                      "\"" + std::string(field) + "=\"," + std::string(value) + ',');
        return lower_analysis_json(source);
    };
    for (const auto* field : {"on_key", "on_pointer", "on_wheel", "on_context_menu", "on_drop", "cursor"}) {
        check_lowered(with_field(field, R"(["wrap","none","opt:","void"])"));
        const auto rejected = with_field(field, R"(["wrap","some","opt:","void",["var","binding"]])");
        check(!rejected.ok() && rejected.views.empty() && rejected.view_hir_jsonl.empty(), field);
        check(rejected.diagnostics.size() == 1 && rejected.diagnostics.front().code == "E_UI_VIEW_HIR" &&
              rejected.diagnostics.front().message.find("`" + std::string(field) + "`") != std::string::npos,
              "diagnostic must identify the unsupported input or cursor property");
    }
    check(!with_field("on_pointer", R"(["var","maybe_handler"])").ok(),
          "an unresolved optional could contain an input handler");
}

void check_click_change_diagnostics() {
    for (const std::string builder : {"Row", "Container"}) {
        const auto lower = [&](std::string_view callback) {
            return lower_analysis_json(R"json({
              "schema":"kova.analysis.v1","pointer_bytes":8,
              "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
              "functions":[{
                "name":"clickable","package":"test","link_name":"clickable",
                "annotations":[{"qualified_name":"x.ui.view"}],
                "kir_body":[["FN","clickable","struct:UiNode"],["RET",["call","ui_builder",
                  ["struct",")json" + builder + R"json(Props","on_click_change=",)json" + std::string(callback) + R"json(]]]]
              }],
              "symbols":[
                {"name":")json" + builder + R"json(","link_name":"ui_builder","package":"x.ui","span":{"source_id":1}},
                {"name":"changed","link_name":"changed","package":"test","pub":true,
                 "params":[{"type":"ChangeMeta","type_ref":"struct:ChangeMeta"}],"return_type":"void"}
              ]
            })json");
        };
        const auto accepted = lower(R"(["wrap","none","opt:",["closure:",[["struct:ChangeMeta"]],":",["void"]]])");
        check_lowered(accepted);
        check(accepted.views.at(0).templates.at(0).nodes.at(0).event_bindings.empty(),
              builder + " with no on_click_change should have no event binding");

        const auto rejected = lower(R"(["wrap","some","opt:",["closure:",[["struct:ChangeMeta"]],":",["void"]],
            ["CLOSURE",["closure:",[["struct:ChangeMeta"]],":",["void"]],"changed"]])");
        check(!rejected.ok() && rejected.views.empty() && rejected.view_hir_jsonl.empty(),
              builder + " must reject on_click_change without emitting ViewHIR");
        check(rejected.diagnostics.size() == 1 && rejected.diagnostics.front().code == "E_UI_VIEW_HIR" &&
              rejected.diagnostics.front().message.find("`on_click_change`") != std::string::npos,
              "diagnostic must identify on_click_change");
    }
}

void check_diagnostics() {
    check(!lower_analysis_json("[]").ok(), "invalid schema");
    check(!lower_analysis_json("{").ok(), "invalid JSON");
    const auto result = lower_analysis_json(R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "functions":[{
        "name":"bad","package":"test","link_name":"bad",
        "annotations":[{"qualified_name":"x.ui.view"},{"qualified_name":"effects_of"}],
        "params":[{"name":"state","type_ref":"i64"}],
        "span":{"file":"bad.kova","line":1,"col":1},
        "effects":{"may_suspend":true,"has_while":true,"has_unsafe":true,"has_extern_c":true,
          "while_spans":[{"file":"bad.kova","line":2,"col":3,"end_line":2,"end_col":11}],
          "unsafe_spans":[{"file":"bad.kova","line":3,"col":4}],
          "extern_spans":[{"file":"bad.kova","line":5,"col":6}]},
        "calls":[{"callee":"test.wait","may_suspend":true,"span":{"file":"bad.kova","line":5,"col":6}}],
        "kir_body":[["FN","bad","void","state:i64"],["SET",["var","state"],["int","1"]]]
      }]
    })json");
    check(result.diagnostics.size() == 6, "expected all six policy diagnostics");
    check(result.diagnostics[0].code == "E0802", "effect polymorphism");
    check(result.diagnostics[1].code == "E_UI_SUSPENDING_VIEW" && result.diagnostics[1].line == 5,
          "suspension call span");
    check(result.diagnostics[2].code == "E_UI_VIEW_SUBSET" && result.diagnostics[2].end_col == 11,
          "while span");
    check(!result.ok() && result.views.empty() && result.view_hir_jsonl.empty(), "policy blocks output");

    const auto state = lower_analysis_json(R"json({
      "schema":"kova.analysis.v1","pointer_bytes":4,
      "structs":[{"qualified_name":"test.InvalidState","type_ref":"struct:InvalidState",
        "annotations":[{"qualified_name":"x.ui.state","span":{"file":"bad.kova","line":1}}],
        "fields":[{"name":"ptr","type":"*mut i64","type_ref":"ptr_mut:i64"}]}]
    })json");
    check(!state.ok() && state.state_catalog.diagnostics.size() == 1, "invalid state layout diagnostic");
    check(state.diagnostics[0].code == "E_UI_STATE_LAYOUT" && state.diagnostics[0].file == "bad.kova",
          "state layout diagnostic location");

    auto overridden = std::string(kControls);
    constexpr std::string_view builder = R"("name":"Image","link_name":"Image","package":"x.ui")";
    const auto offset = overridden.find(builder);
    check(offset != overridden.npos, "override fixture");
    overridden.replace(offset, builder.size(), R"("name":"Image","link_name":"Image","package":"test")");
    const auto override = lower_analysis_json(overridden);
    check(!override.ok() && override.diagnostics[0].message.starts_with("overridden UI builder"), "override rejected");

    const auto ignored_state = lower_analysis_json(R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "structs":[{"qualified_name":"test.Ignored","is_generic":true,
        "annotations":[{"qualified_name":"x.ui.state"}]}]
    })json", {.emit_state_schemas = false});
    check(ignored_state.ok() && ignored_state.state_catalog.catalog_jsonl.empty(), "state option");

    const auto bad_default = lower_analysis_json(R"json({
      "schema":"kova.analysis.v1","pointer_bytes":8,
      "structs":[
        {"qualified_name":"x.ui.SignalHandle","type_ref":"struct:SignalHandle"},
        {"qualified_name":"test.Store","type_ref":"struct:Store","annotations":[{"qualified_name":"x.ui.state"}],
         "fields":[{"name":"signal","type_ref":"struct:SignalHandle","has_default":true,
                    "default_value":["struct","SignalHandle","idx=",["int","1"],"generation=",["int","0"]]}]}
      ]
    })json");
    check(!bad_default.ok() && bad_default.diagnostics.at(0).code == "E_UI_STATE_DEFAULT", "signal default diagnostic");

    const auto ctx = JsonReader(R"json({
      "functions":[{
        "annotations":[{"qualified_name":"x.ui.view"}],
        "calls":[{"callee":"x.ui.WriteCtx.peek_i64","link_name":"$method.WriteCtx.peek_i64"},
          {"callee":"x.ui.WriteCtx.set_i64","link_name":"$method.WriteCtx.set_i64.$place",
           "span":{"file":"write.kova","line":2,"col":4}}]
      }]
    })json").read();
    const auto writes = kova::ui_tool::check_ui_policy(ctx);
    check(writes.size() == 1 && writes.front().code == "E_UI_VIEW_SUBSET" && writes.front().line == 2,
          "WriteCtx write diagnosed at the call");
}

void check_reactive_controls(const LowerResult& result) {
    check_lowered(result);
    const auto& unit = result.views.at(0);
    const auto& nodes = unit.templates.at(0).nodes;
    check(unit.field_imports.size() == 2 && unit.field_imports[0].offset == 0 && unit.field_imports[1].offset == 8,
          "reactive control field layouts");
    const auto check_binding = [](const ViewNode& node, PropertyId id, uint32_t index) {
        const auto& binding = node.rx_bindings.at(0);
        check(binding.property_id == id && binding.expression.size() == 1
            && binding.expression[0] == ExprInstruction{ExprOp::ReadSignal, {}, index}, "control signal binding");
    };
    check_binding(nodes.at(1), PropertyId::Src, 0);
    check_binding(nodes.at(2), PropertyId::Text, 1);

    ViewHostRegistry registry;
    registry.target_abi_id = unit.target_abi_id;
    registry.state_layout_fingerprint = unit.state_layout_fingerprint;
    registry.field_imports = unit.field_imports;
    registry.callback_imports.push_back({unit.callback_imports.at(0), {CodecId::GermanString24}, {}});
    for (const auto& field : unit.field_imports)
        registry.signal_value_codecs[{field.owner_type_id, field.field_id}] = CodecId::GermanString24;
    check(bool(verify_kview_module(encode_kview_module(unit), registry, false)), "reactive controls KVW1");

    constexpr std::array<uint64_t, 2> handles{1, 2};
    SsrDataSource data{.state = std::as_bytes(std::span(handles))};
    data.read_signal = [](void*, uint64_t handle, const SsrRowScope*, SsrValue& out) noexcept {
        out = {CodecId::GermanString24, 0, handle == 1 ? "/signal?a=1&b=2" : "Signal & value"};
        return handle == 1 || handle == 2;
    };
    const auto html = render(unit, registry, data);
    check(html.find("src=\"/signal?a=1&amp;b=2\"") != html.npos, "reactive SSR image URL");
    check(html.find("value=\"Signal &amp; value\"") != html.npos, "reactive SSR input value");

    kova::ui::SimWindow sim({400, 200});
    const auto image_signal = sim.create_signal({CodecId::GermanString24, 0, "/image"});
    const auto input_signal = sim.create_signal({CodecId::GermanString24, 0, "Signal"});
    kova::ui::HirHostBindings host;
    host.resolve_signal = [&](const FieldImport& field) { return field.field_id == 0 ? image_signal : input_signal; };
    host.dispatch_event = [](auto&, const auto&, const auto&) {};
    host.event_ids[static_cast<size_t>(kova::ui::EventKind::Input)] = 1;
    sim.mount_view_hir(unit, std::move(host));
    sim.set_signal(image_signal, {CodecId::GermanString24, 0, "/updated"});
    sim.set_signal(input_signal, {CodecId::GermanString24, 0, "Updated"});
    (void)sim.commit();
    check(sim.layout().node(sim.layout().root()).first_child != kova::ui::kNoNode, "reactive controls mounted");
}

void check_comparison(std::string_view expected, std::string_view actual) {
    if (expected == actual) return;
    const auto mismatch = std::mismatch(expected.begin(), expected.end(), actual.begin(), actual.end());
    const auto offset = static_cast<size_t>(mismatch.first - expected.begin());
    std::cerr << "At byte " << offset << "\nexpected " << expected.substr(offset, 120)
              << "\nactual   " << actual.substr(offset, 120) << '\n';
    check(false, "ViewHIR JSONL differs from oracle");
}

// Each analysis export is named <manifest case>.json. The manifest determines
// which captures contain oracle output, including state catalogs without views.
void check_oracle(const fs::path& baseline, const fs::path& analysis) {
    const auto manifest_bytes = read(baseline / "manifest.json");
    const auto manifest = JsonReader(manifest_bytes).read();
    size_t checked = 0;
    for (const auto& entry : manifest.at("cases").items()) {
        const auto& capture = entry.at("primary").at("view_hir");
        if (capture.at("bytes").number<size_t>().value_or(0) == 0) continue;
        const auto name = entry.at("case").text();
        const auto expected = read(baseline / capture.at("relative_path").text());
        const auto exported = read(analysis / (name + ".json"));
        const auto actual = lower_analysis_json(exported);
        std::cerr << "Comparing " << name << '\n';
        check_lowered(actual);
        check_comparison(expected, actual.view_hir_jsonl);
        ++checked;
    }
    check(checked > 0, "no non-empty oracle fixtures");
    std::cout << "Matched " << checked << " ViewHIR/state fixtures byte-for-byte\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        check_controls(lower_analysis_json(kControls));
        check_virtual_accessibility();
        check_legacy_view();
        check_empty_owned_lists();
        check_baked_first_frame();
        check_declarative_layout();
        check_canvas_tape();
        check_align_self_boundaries();
        check_align_auto();
        check_rich_input_diagnostics();
        check_click_change_diagnostics();
        check_diagnostics();
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (argc == 4 && mode == "--oracle") check_oracle(argv[2], argv[3]);
        else if (argc == 4 && mode == "--compare") {
            const auto actual = lower_analysis_file(argv[2]);
            check_lowered(actual);
            check_comparison(read(argv[3]), actual.view_hir_jsonl);
        } else if (argc == 3 && mode == "--controls") check_controls(lower_analysis_file(argv[2]));
        else if (argc == 3 && mode == "--reactive-controls") check_reactive_controls(lower_analysis_file(argv[2]));
        else check(argc == 1, "usage: test_kova_ui_lowerer [--oracle BASELINE ANALYSIS_DIR | "
            "--compare ANALYSIS GOLDEN | --controls ANALYSIS | --reactive-controls ANALYSIS]");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
