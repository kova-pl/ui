import json
import os
import struct
import subprocess
import sys
import time
from pathlib import Path
from queue import Queue
from tempfile import TemporaryDirectory
from threading import Thread
from urllib.request import urlopen


# CTest discovers this same list so every check runs in exactly one group.
GROUPS = {
    "basic": ("basic", "base_controls", "props"),
    "reactive": ("reactive_capabilities", "dependency_ui_override"),
    "layout": ("flex_boundaries", "color_tokens", "call_spans"),
    "diagnostics": ("diagnostics", "viewpoint_diagnostics"),
    "preview": ("child_contract", "bare_view_refresh", "independent_preview_state"),
    "fields": ("reactive_fields", "each", "image"),
    "render": ("first_frame_constants", "gpu_view"),
}
if sys.argv[1:] == ["--list-groups"]:
    print(";".join(GROUPS))
    sys.exit(0)

COMPILER = Path(sys.argv[1]).resolve()
if len(sys.argv) == 2:
    WIRE_TEST = COMPILER.with_name("kova_view_wire_tests" + COMPILER.suffix)
    FIXTURES = Path(__file__).resolve().with_name("stage1_conformance")
    UI_TOOL = COMPILER.with_name("kova-ui" + COMPILER.suffix)
else:
    WIRE_TEST, FIXTURES = map(Path, sys.argv[2:4])
    UI_TOOL = Path(sys.argv[4]) if len(sys.argv) > 4 else COMPILER.with_name("kova-ui" + COMPILER.suffix)


def ui_env(env=None):
    return {**(os.environ if env is None else env), "KOVA_BIN": str(COMPILER)}


def compile_source(*args, expected=0, env=None, cwd=None):
    if args[0] == "ui":
        command = [UI_TOOL, *args[1:]]
        env = ui_env(env)
    else:
        command = [COMPILER, *args]
    result = subprocess.run(command, capture_output=True, text=True, env=env, cwd=cwd)
    assert result.returncode == expected, (args, result.stdout, result.stderr)
    return result.stdout


def read_diagnostics(text):
    # UI policy failures have a flat envelope. The compiler groups diagnostics
    # per target, including errors emitted before UI lowering begins.
    envelope = json.loads(text)
    if "targets" in envelope:
        target, = envelope["targets"]
        assert target["status"] == "fail", target
        return target["diagnostics"]
    return envelope["diagnostics"]


def emit_view(source, output, env=None):
    compile_source("ui", "check", source, f"--emit-view-hir={output}", env=env)
    subprocess.run([WIRE_TEST, "--round-trip", output], check=True)
    return [json.loads(line) for line in output.read_text().splitlines()]


def check_basic(temp):
    fixture = FIXTURES / "ui_view_basic.kova"
    analysis = temp / "analysis.json"
    compile_source("check", fixture, f"--emit-analysis={analysis}", "--analysis-filter=x.ui.view")
    report = json.loads(analysis.read_text())
    panel, = report["functions"]
    assert panel["qualified_name"] == "conformance.ui_view_basic.panel"
    assert panel["annotations"][0]["qualified_name"] == "x.ui.view"
    props, = [record for record in report["structs"] if record["link_name"] == "PanelProps"]
    assert [(field["name"], field["type"], field["has_default"]) for field in props["fields"]] == [
        ("title", "Rx[String]", False),
        ("opacity", "f32", True),
        ("bg", "ColorToken", True),
        ("items", "i32", True),
    ]
    for source in (fixture, FIXTURES / "core_i5_pos_view_local.kova"):
        snapshot = json.loads(compile_source("check", source, "--emit-sema-json"))
        assert not snapshot["diagnostics"], snapshot["diagnostics"]
        assert "ui_views" not in snapshot
    assert compile_source("run", fixture) == fixture.with_suffix(".stdout").read_text()

    unit, = emit_view(fixture, temp / "panel.jsonl")
    debug, = emit_view(fixture, temp / "panel-debug.jsonl", env={**os.environ, "KOVA_KIR_LOCS": "1"})
    assert unit == debug
    assert unit["schema"] == "kova.view_hir.v1"
    assert unit["module"] == "conformance.ui_view_basic" and unit["fn_name"] == "panel"
    assert unit["target_abi_id"] in (65540, 65544)
    entry, then, otherwise = unit["templates"]
    assert [node["primitive"] for node in entry["nodes"]] == [0, 3, 7, 6]
    assert [node["boundary_flags"] for node in entry["nodes"]] == [1, 3, 1, 0]
    root = entry["nodes"][0]
    assert root["dirty_tier"] == 3
    assert root["source_span"]["line"] == 22
    props = {p["property_id"]: p["value"]["bits"] for p in unit["style_constants"][root["style_idx"]]["props"]}

    def f32_bits(value):
        return struct.unpack("<I", struct.pack("<f", value))[0]

    assert props[7] == 2 and props[10] == f32_bits(120)
    assert props[16] == f32_bits(8) and props[18] == f32_bits(12)
    assert [bag["platform_mask"] for bag in root["platform_bags"]] == [1, 23]
    assert [(edge["kind"], edge["index"]) for edge in root["children"]] == [(1, 1), (0, 1)]
    assert root["children"][0]["else_template"] == 2
    assert root["children"][0]["expression"][0]["value"]["bits"] == 1
    assert then["nodes"][0]["boundary_flags"] == 0
    for branch, text in [(then, "Hello from ViewHIR"), (otherwise, "Hidden")]:
        leaf, = branch["nodes"]
        assert leaf["primitive"] == 1
        label, = [p["value"]["text"] for p in leaf["props"] if p["property_id"] == 9]
        assert label == text


def check_base_controls(temp):
    fixture = FIXTURES / "ui_base_controls.kova"
    assert compile_source("run", fixture) == fixture.with_suffix(".stdout").read_text()

    source = temp / "base.kova"
    source.write_text("package x.ui\nimport std.collections.{Vec}\nstruct LocalProps { children: Vec[[]i64] }\n")
    diagnostics = read_diagnostics(compile_source(
        "check", source, "--format=json", expected=1
    ))
    assert [d["code"] for d in diagnostics] == ["E0906"], diagnostics


def check_reactive_capabilities(temp):
    fixture = FIXTURES / "ui_reactive_graph.kova"
    assert compile_source("run", fixture) == fixture.with_suffix(".stdout").read_text()

    nested = subprocess.run(
        [COMPILER, "run", fixture], capture_output=True, text=True,
        env={**os.environ, "KOVA_TEST_REENTER_FLUSH": "1"},
    )
    assert nested.returncode != 0 and "E_UI_REENTRANT_FLUSH" in nested.stderr, nested

    def rejects(name, body, code, message):
        source = temp / f"rx_{name}.kova"
        source.write_text("import x.ui\n" + body + "\n")
        diagnostics = read_diagnostics(compile_source(
            "check", source, "--format=json", expected=1
        ))
        assert any(
            d["code"] == code and message in d["message"] and Path(d["file"]).name == source.name
            for d in diagnostics
        ), (name, diagnostics)

    for token in ("TrackCtx", "ReadCtx", "WriteCtx"):
        rejects(f"forge_{token}", f"fn probe() {{ let _ = {token} {{}} }}",
                "E0212", f"cannot construct struct `{token}` with private field")

    rejects("untracked", """
fn probe(read: ReadCtx, signal: SignalHandle) -> Option[i64] {
    return read.get_i64(signal)
}
""", "E0201", "unknown method `get_i64` on ReadCtx")

    rejects("read_write", """
fn probe(read: ReadCtx, signal: SignalHandle) {
    let _ = read.set_i64(signal, 2)
}
""", "E0201", "unknown method `set_i64` on ReadCtx")

    rejects("immutable_write", """
fn probe(write: WriteCtx, signal: SignalHandle) {
    let _ = write.set_i64(signal, 2)
}
""", "E0203", "requires a mutable receiver")

    rejects("compute_write", """
fn probe(mut write: WriteCtx, signal: SignalHandle) {
    let _ = write.create_memo(|cx: TrackCtx, _: i64| {
        let _ = cx.set_i64(signal, 2)
        return 0
    }, 0)
}
""", "E0201", "unknown method `set_i64` on TrackCtx")

    rejects("copy_owner", """
fn probe() {
    let graph = ReactiveGraph.create()
    let alias = graph
    alias.destroy()
    graph.destroy()
}
""", "E0713", "implicit copy of `@unique` value `graph`")

    rejects("bind_without_track", """
fn probe(read: ReadCtx) {
    let _ = Rx[i64].bind(3, read, |_: TrackCtx| 2)
}
""", "E0202", "expected TrackCtx, found ReadCtx")


def check_dependency_ui_override(temp):
    dependency = temp / "dependency"
    ui = dependency / "src/ui.kova"
    ui.parent.mkdir(parents=True)
    ui.write_text("""package x.ui

@annotation(targets: [.fn])
pub struct view {}

pub struct UiNode { pub text: String }
pub struct TextProps { pub text: String }
pub fn Text(props: TextProps) -> UiNode {
    return UiNode { text: "dependency label" }
}
""")
    (dependency / "mod.kova").write_text(
        'pub const mod_info = Mod { name: "custom_ui", version: "0.1.0" }\n'
    )
    for alias in ("x", "vendor"):
        app = temp / f"override-{alias}"
        source = app / "src/main.kova"
        source.parent.mkdir(parents=True)
        (app / "mod.kova").write_text(
            f'pub const mod_info = Mod {{ name: "app", deps: '
            f'.{{ {alias}: .{{ package: "custom_ui", path: "../dependency" }} }} }}\n'
        )
        source.write_text(f"""import {alias}.ui

@x.ui.view
fn screen() -> UiNode {{
    return Text(TextProps {{ text: "call-site label" }})
}}

fn main() {{
    println(screen().text)
}}
""")
        compile_source("fetch", app, cwd=app)
        assert compile_source("run", source) == "dependency label\n"
        analysis = app / "analysis.json"
        compile_source("check", source, f"--emit-analysis={analysis}", "--analysis-filter=x.ui.view")
        ui_source, = [item for item in json.loads(analysis.read_text())["sources"] if item["package"] == "x.ui"]
        assert ui_source.get("from_dependency") and not ui_source.get("from_bundled"), ui_source
        output = app / "view.jsonl"
        diagnostics = read_diagnostics(compile_source(
            "ui", "check", source, f"--emit-view-hir={output}", "--format=json", expected=1
        ))
        error, = diagnostics
        assert error["code"] == "E_UI_VIEW_HIR" and error["line"] == 5, error
        assert "overridden UI builder `Text`" in error["message"]
        assert not output.exists()


def check_flex_boundaries(temp):
    source = temp / "flex_boundaries.kova"
    source.write_text("""import x.ui

@x.ui.view
fn centered_row() -> UiNode {
    return Row(RowProps { style: Style { width: 160, height: 80, align: Align.Center }, children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("auto"), style: Style { flex: 1.0 } }),
        Container(ContainerProps { style: Style { flex: 1.0 }, children: UiChildren.from_slice([
            Text(TextProps { text: Rx.const("nested") }),
        ]) }),
        Text(TextProps { text: Rx.const("fixed"), style: Style { flex: 1.0, height: 20 } }),
    ]) })
}

@x.ui.view
fn centered_column() -> UiNode {
    return Column(ColumnProps { style: Style { width: 160, height: 80, align: Align.Center }, children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("auto"), style: Style { flex: 1.0 } }),
        Text(TextProps { text: Rx.const("fixed"), style: Style { flex: 1.0, width: 20 } }),
    ]) })
}

@x.ui.view
fn stretched_row() -> UiNode {
    return Row(RowProps { style: Style { width: 160, height: 80 }, children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("stretched"), style: Style { flex: 1.0 } }),
    ]) })
}

@x.ui.view
fn intrinsic_row() -> UiNode {
    return Row(RowProps { style: Style { width: 160 }, children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("auto"), style: Style { flex: 1.0 } }),
    ]) })
}
""")
    units = emit_view(source, temp / "flex_boundaries.jsonl")
    assert {
        unit["fn_name"]: [node["boundary_flags"] for node in unit["templates"][0]["nodes"]]
        for unit in units
    } == {
        "centered_row": [1, 0, 0, 0, 1],
        "centered_column": [1, 0, 1],
        "stretched_row": [1, 1],
        "intrinsic_row": [0, 0],
    }


def theme_import(slot):
    # FNV-1a 64 of x.ui.ThemeSlot. Each slot contains one RGBA u32.
    return {"owner_type_id": 13696243921683907190, "field_id": slot,
            "codec_id": 4, "offset": 4 * (slot - 1), "align": 4, "width": 4}


def assert_bindings(node, expected):
    bindings = []
    for binding in node["rx_bindings"]:
        read, = binding["expression"]
        bindings.append((binding["property_id"], read["op"], read["import_idx"]))
    assert bindings == expected, bindings


DEFAULT_THEME = [(4, 1, 0), (6, 1, 0)]
DEFAULT_TEXT_THEME = DEFAULT_THEME + [(5, 1, 1)]


def check_color_tokens(temp):
    source = temp / "colors.kova"
    source.write_text("""import x.ui

@x.ui.view
fn colors() -> UiNode {
    return Column(ColumnProps { children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("default") }),
        Text(TextProps {
            text: Rx.const("accent"),
            color: ColorToken.Accent,
            style: Style { bg: ColorToken.Accent, border_color: ColorToken.BorderSubtle },
        }),
    ]) })
}
""")
    unit, = emit_view(source, temp / "colors.jsonl")
    root, default, accent = unit["templates"][0]["nodes"]
    assert unit["field_imports"] == [theme_import(i) for i in (1, 2, 7, 6)]
    assert_bindings(root, DEFAULT_THEME)
    assert_bindings(default, DEFAULT_TEXT_THEME)
    assert_bindings(accent, [(4, 1, 2), (6, 1, 3), (5, 1, 2)])
    for node in (default, accent):
        style = unit["style_constants"][node["style_idx"]]["props"]
        assert not any(p["property_id"] in (4, 5, 6) for p in node["props"] + style)

    # Verify the runtime colors too, without requiring the compiler to hard-code Light.
    palette = temp / "palette.kova"
    palette.write_text("""import x.ui.theme.palette.{palette_resolve_slot_rgba}
fn main() -> i64 {
    assert_eq(palette_resolve_slot_rgba(2, false) ?? 0, 0x172033ff)
    assert_eq(palette_resolve_slot_rgba(7, false) ?? 0, 0x2563ebff)
    assert_eq(palette_resolve_slot_rgba(6, false) ?? 0, 0xdce2ecff)
    assert_eq(palette_resolve_slot_rgba(7, true) ?? 0, 0x93c5fdff)
    return 0
}
""")
    compile_source("run", palette)


def check_call_spans(temp):
    source = temp / "spans.kova"
    source.write_text("""import x.ui

@x.ui.view
fn spans() -> UiNode {
    return Column(ColumnProps { children: UiChildren.from_slice([
        Text(TextProps { text: Rx.const("same") }),
        Text(TextProps { text: Rx.const("same") }),
        When(WhenProps {
            cond: Rx.const(true),
            then_view: || Text(TextProps { text: Rx.const("same") }),
            else_view: || Text(TextProps { text: Rx.const("same") }),
        }),
    ]) })
}
""")
    unit, = emit_view(source, temp / "spans.jsonl")
    spans = [
        (node["source_span"]["line"], node["source_span"]["col"])
        for template in unit["templates"]
        for node in template["nodes"]
        if node["primitive"] == 1
    ]
    assert spans == [(6, 9), (7, 9), (10, 27), (11, 27)], spans


def check_diagnostics():
    cases = {
        "callback": ("E_UI_SUSPENDING_VIEW", "cannot call suspendable function `<indirect>`"),
        "effect_polymorphism": ("E0920", "`@effects_of` is retired in application source"),
        "extern": ("E_UI_VIEW_SUBSET", "a call to an extern C function"),
        "external_write": ("E_UI_VIEW_SUBSET", "a write to external mutable state"),
        "kind": ("E0801", "`@x.ui.view` cannot target enum"),
        "suspend": ("E_UI_SUSPENDING_VIEW", "cannot call suspendable function `ui_view_suspend_neg.wait`"),
        "unsafe": ("E_UI_VIEW_SUBSET", "an unsafe block"),
        "while": ("E_UI_VIEW_SUBSET", "a while loop"),
        "write_ctx_alias": ("E_UI_VIEW_SUBSET", "a write to external mutable state"),
    }
    for name, (code, message) in cases.items():
        source = FIXTURES / f"ui_view_{name}_neg.kova"
        diagnostics = read_diagnostics(compile_source(
            "ui", "check", source, "--format=json", expected=1
        ))
        assert any(
            d["code"] == code and message in d["message"]
            and Path(d["file"]).name == source.name and d["line"] > 0 and d["col"] > 0
            for d in diagnostics
        ), (name, diagnostics)

    compile_source("check", FIXTURES / "ui_view_builtin_fn.kova")

    for name in ("signal_get", "named_effect", "named_effect_alias", "pure_setter"):
        compile_source("check", FIXTURES / f"ui_view_{name}.kova")

    for name in ("core_i5_pos_view_local", "ui_view_tracked"):
        fixture = FIXTURES / f"{name}.kova"
        assert compile_source("run", fixture) == fixture.with_suffix(".stdout").read_text()
    assert compile_source("run", FIXTURES / "lang3_closures_sugar.kova") == ""

    # Kova v0.5.0 retired `@view struct` (v0.4 E0936) in favor of `@unique struct` + recursive
    # `drop_in_place[T]` (which permits `@unique` inside `Option[T]` / `Vec[T]`, retiring the
    # `Option[@view]` rule while preserving E0906 against raw slice storage in `Vec[[]T]`).
    # Keep genuine semantic negative assertions below rather than `@view` syntax retirement E0920:
    for name, code in [
        ("core_i5_neg_view_new", "E0714"),      # `new` cannot place an `@unique` value behind a shared reference
        ("core_i5_neg_view_escape", "E0712"),   # cannot return a borrowed slice or reference from a function
        ("core_i37_neg_view_storage", "E0906"), # cannot store a raw slice view in `Vec` (`Option[@unique]` is now valid)
        ("enum_dyn_trait_neg", "E0880"),        # `dyn` trait coercion / assoc-type / mutability negative diagnostics
        ("wb56_neg_comptime_view", "E0811"),    # `comptime` cannot construct `@unique` resource
    ]:
        diagnostics = read_diagnostics(compile_source(
            "check", FIXTURES / f"{name}.kova", "--format=json", expected=1
        ))
        assert any(d["code"] == code for d in diagnostics), (name, diagnostics)


def check_viewpoint_diagnostics():
    cases = {
        "v1_hardening_s0_frozen_view": ("E0902", [18]),
        "v1_hardening_s0_outer_view": ("E0903", [12]),
        "v1_hardening_s1_viewpoint_e0902": ("E0902", [10, 11, 12, 13, 14, 16]),
    }
    for name, (code, lines) in cases.items():
        source = FIXTURES / f"{name}.kova"
        diagnostics = read_diagnostics(compile_source(
            "check", source, "--format=json", expected=1
        ))
        assert [(d["code"], d["line"]) for d in diagnostics] == [
            (code, line) for line in lines
        ], (name, diagnostics)
        assert all(Path(d["file"]).name == source.name for d in diagnostics), (name, diagnostics)


def check_child_contract(temp):
    child = temp / "child.kova"
    child_source = """package child
import x.ui
@x.ui.view
pub fn title() -> UiNode {
    return Text(TextProps { text: Rx.const("first") })
}
"""
    child.write_text(child_source)
    parent = temp / "parent.kova"
    parent.write_text("""package parent
import child
import x.ui
@x.ui.view
fn page() -> UiNode {
    return Column(ColumnProps { children: UiChildren.from_slice([title()]) })
}
""")
    output = temp / "package.jsonl"
    exports = compile_source("check", child, "--emit-bmeta")
    contract = json.loads(exports)
    title, = contract["summary"]["fns"]
    assert title["name"] == "title"
    assert {"name": "x.ui.view", "args": []} in title["annotations"]

    def read_units():
        return {record["fn_name"]: record for record in emit_view(parent, output)}

    before = read_units()
    imported, = before["page"]["child_imports"]
    assert imported == {
        "name": "child.title",
        "child_view_id": before["title"]["view_id"],
        "bmeta_contract_hash": int(contract["fingerprint"], 16),
    }
    root, = before["page"]["templates"][0]["nodes"]
    assert [(child["kind"], child["index"]) for child in root["children"]] == [(3, 0)]
    child.write_text(child_source.replace("first", "second"))
    after = read_units()
    assert after["title"] != before["title"]
    assert after["page"] == before["page"]

    child.unlink()
    child.with_suffix(".bmeta").write_text(exports)
    assert read_units() == {"page": before["page"]}


def check_bare_view_refresh(temp):
    project = temp / "bare-view-refresh"
    project.mkdir()
    source = project / "main.kova"
    before = """import x.ui.{view, Text, TextProps, UiNode, Rx}

@view
fn page() -> UiNode {
    return Text(TextProps { text: Rx.const("bare view before") })
}
"""
    source.write_text(before)
    diagnostics = read_diagnostics(compile_source(
        "ui", "check", source, "--format=json", expected=1
    ))
    assert any(d["code"] == "E0920" and "`@view`" in d["message"] for d in diagnostics), diagnostics
    before = before.replace("@view", "@x.ui.view")
    source.write_text(before)
    scratch = temp / "preview-scratch"
    scratch.mkdir()
    with subprocess.Popen([UI_TOOL, "dev", project, "--agent-stream"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          env={**ui_env(), "TMPDIR": str(scratch)}) as process:
        line = Queue()
        reader = Thread(target=lambda: line.put(process.stdout.readline()), daemon=True)
        reader.start()
        try:
            first = line.get(timeout=30)
            assert first, process.stderr.read()
            ready = json.loads(first)
            assert ready["event"] == "dev_ready", ready
            url = f"http://127.0.0.1:{ready['port']}/"

            def preview(after=0):
                with urlopen(url, timeout=20) as response:
                    generation = int(response.headers["X-Kova-Generation"])
                    page = response.read()
                if generation <= after:
                    return generation, b""
                if b'<canvas id="kova-canvas"' in page:
                    # The page is a fixed shell. Its view payload is compiled separately.
                    artifact, = scratch.glob("kova-ui-*/web/*.view.json")
                    return generation, artifact.read_bytes()
                return generation, page

            generation, initial = preview()
            assert generation == ready["generation"] and b"bare view before" in initial
            edited = source.with_suffix(".new")
            edited.write_text(before.replace("bare view before", "bare view after"))
            edited.replace(source)
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                current, payload = preview(generation)
                if current > generation and b"bare view after" in payload:
                    assert b"bare view before" not in payload
                    break
                time.sleep(0.05)
            else:
                raise AssertionError("bare view body edit did not publish a Fast Refresh patch")
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
            reader.join(timeout=5)


def check_independent_preview_state(temp):
    project = temp / "independent-state"
    project.mkdir()
    entry = project / "main.kova"
    entry.write_text("""import x.ui

@x.ui.state
struct Independent {
    unsupported: u8,
}

@x.ui.view
fn page() -> UiNode {
    return Text(TextProps { text: Rx.const("preview") })
}
""")
    result = subprocess.run(
        [UI_TOOL, "dev", project, "--once", "--agent-stream"],
        capture_output=True, text=True, timeout=30, env=ui_env())
    assert result.returncode == 1, (result.stdout, result.stderr)
    assert "E_UI_STATE_LAYOUT" in result.stderr and "unsupported" in result.stderr, result.stderr
    assert "dev_ready" not in result.stdout, result.stdout


def check_reactive_fields(temp):
    project = temp / "reactive-preview"
    project.mkdir()
    source = project / "reactive.kova"
    source.write_text("""package reactive
import x.ui

struct State {
    enabled: bool,
    label: SignalHandle,
    branch: SignalHandle,
    caption: String = "Field initial value & static storage",
}

@x.ui.view
fn reactive(state: ref State) -> UiNode {
    return Column(ColumnProps { children: UiChildren.from_slice([
        Text(TextProps { text: Rx[String].from_signal(state.label, "Signal initial value & text") }),
        When(WhenProps {
            cond: Rx[bool].from_signal(state.branch, true),
            then_view: || Canvas(CanvasProps {}),
            else_view: || Canvas(CanvasProps {}),
        }),
        Text(TextProps { text: Rx.const(Rx[String].from_signal(state.label, "initial").peek_once()) }),
        Text(TextProps { text: Rx.const(state.caption) }),
    ]) })
}
""")
    unit, = emit_view(source, temp / "reactive.jsonl")
    assert unit["field_imports"][:2] == [theme_import(i) for i in (1, 2)]
    state_fields = unit["field_imports"][2:]
    assert [(f["codec_id"], f["field_id"], f["offset"], f["width"], f["align"]) for f in state_fields] == [
        (9, 1, 4, 8, 4),
        (9, 2, 12, 8, 4),
        (8, 3, 24, 24, 8),
    ]
    root, label, snapshot, caption = unit["templates"][0]["nodes"]
    assert_bindings(root, DEFAULT_THEME)
    assert_bindings(label, DEFAULT_TEXT_THEME + [(9, 2, 2)])
    assert_bindings(snapshot, DEFAULT_TEXT_THEME)
    assert_bindings(caption, DEFAULT_TEXT_THEME + [(9, 1, 4)])
    initial, = [p["value"]["text"] for p in snapshot["props"] if p["property_id"] == 9]
    assert initial == "initial"
    branch, = [edge for edge in root["children"] if edge["kind"] == 1]
    read, = branch["expression"]
    assert read["op"] == 2 and read["import_idx"] == 3

    web = temp / "reactive-web"
    compile_source("ui", "build", source, "--target=web", "-o", web)
    html = (web / "index.html").read_text(encoding="utf-8")
    if '<canvas id="kova-canvas"' in html:
        artifact, = web.glob("*.view.json")
        assert b"initial" in artifact.read_bytes()
        # Canvas has a static shell. Exercise the same view's initial data at runtime.
        runner = temp / "preview.kova"
        runner.write_text(source.read_text() + """
fn main() -> i64 {
    let state: ref State = new State {
        enabled: true,
        label: SignalHandle { idx: 1, generation: 1 },
        branch: SignalHandle { idx: 2, generation: 1 },
    }
    let root = reactive(state)
    let first = root.children.get(0) ?? { return 1 }
    let last = root.children.get(3) ?? { return 2 }
    let signal = first.text ?? { return 3 }
    let caption = last.text ?? { return 4 }
    println(signal.peek_once())
    println(caption.peek_once())
    return 0
}
""")
        assert compile_source("run", runner).splitlines() == [
            "Signal initial value & text", "Field initial value & static storage",
        ]
    else:
        assert "Signal initial value &amp; text" in html, html
        assert "Field initial value &amp; static storage" in html, html
    ready = json.loads(compile_source("ui", "dev", project, "--once", "--agent-stream"))
    assert ready["event"] == "dev_ready", ready


def check_each(temp):
    source = temp / "items.kova"
    source.write_text("""package items
import x.ui
@x.ui.view
fn rows() -> UiNode {
    let items = ListItems[i64].from_array[2]([1, 2])
    return Each(EachProps[i64, i64] {
        items: Rx.const(items),
        key: |item| item,
        render: |item| Text(TextProps { text: Rx.const("row") }),
    })
}
""")
    unit, = emit_view(source, temp / "items.jsonl")
    entry, repeated = unit["templates"]
    edge, = entry["nodes"][0]["children"]
    assert edge["kind"] == 2 and edge["index"] == repeated["template_id"]
    assert edge["expression"][0]["value"] == {"codec_id": 4, "bits": 2, "text": ""}
    assert repeated["nodes"][0]["primitive"] == 1


def check_image(temp):
    source = temp / "image.kova"
    source.write_text("""import x.ui
@x.ui.view
fn image() -> UiNode {
    return Image(ImageProps { src: Rx.const("image.png"), alt: "An image" })
}
""")
    unit, = emit_view(source, temp / "image.jsonl")
    node, = unit["templates"][0]["nodes"]
    assert node["primitive"] == 2
    assert {prop["value"]["text"] for prop in node["props"]} >= {"image.png", "An image"}


def check_first_frame_constants(temp):
    source = temp / "first_frame.kova"
    source.write_text("""import x.ui

@x.ui.view
fn first_frame() -> UiNode {
    return View(ViewProps {
        style: Style { display: Display.Grid, width: 40 * 4, grid_template_columns: "40px auto 1fr" },
        children: UiChildren.from_slice([Text(TextProps {
            text: Rx.const("Count: " + "00"),
            style: Style { font_variant_numeric: FontVariantNumeric.TabularNums },
        })]),
    })
}
""")
    unit, = emit_view(source, temp / "first_frame.jsonl")
    root, label = unit["templates"][0]["nodes"]
    grid = {p["property_id"]: p["value"] for p in unit["style_constants"][root["style_idx"]]["props"]}
    assert grid[33]["bits"] == 2 and grid[44]["text"] == "40px auto 1fr"
    assert struct.unpack("<f", struct.pack("<I", grid[10]["bits"])) == (160,)
    assert unit["field_imports"] == [theme_import(i) for i in (1, 2)]
    assert_bindings(root, DEFAULT_THEME)
    assert_bindings(label, DEFAULT_TEXT_THEME)
    assert any(p["property_id"] == 9 and p["value"]["text"] == "Count: 00" for p in label["props"])
    numeric = unit["style_constants"][label["style_idx"]]["props"]
    assert any(p["property_id"] == 43 and p["value"]["bits"] == 1 for p in numeric)


def check_gpu_view(temp):
    source = FIXTURES / "ui_gpu_view.kova"
    unit, = emit_view(source, temp / "gpu.jsonl")
    node, = unit["templates"][0]["nodes"]
    assert node["primitive"] == 6
    web = temp / "gpu-web"
    compile_source("ui", "build", source, "--target=web", "-o", web)
    html = (web / "index.html").read_text()
    assert "<canvas" in html


def check_props(temp):
    fixture = FIXTURES / "ui_props_basic.kova"
    assert compile_source("run", fixture) == fixture.with_suffix(".stdout").read_text()


checks = {name[6:]: fn for name, fn in globals().items() if name.startswith("check_")}
registered = [name for group in GROUPS.values() for name in group]
assert sorted(registered) == sorted(checks), "Every view test must be registered exactly once."

# Generated source files resolve the standalone x.ui package from an ancestor.
for group in ([sys.argv[5]] if len(sys.argv) > 5 else GROUPS):
    with TemporaryDirectory(prefix=".kova-ui-views-", dir=FIXTURES.parent) as work:
        for name in GROUPS[group]:
            print(f"Checking {name}", flush=True)
            if name in ("diagnostics", "viewpoint_diagnostics"):
                checks[name]()
            else:
                checks[name](Path(work))
