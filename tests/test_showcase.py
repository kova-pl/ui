import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


UI_TOOL = Path(sys.argv[1]).resolve()
SHOWCASE = Path(sys.argv[2]).resolve()
KOVA_BIN = Path(sys.argv[3]).resolve()
SOURCE = SHOWCASE / "main.kova"


def run(*args, expected=0, env=None):
    result = subprocess.run(
        [str(UI_TOOL), *map(str, args)],
        capture_output=True,
        text=True,
        env={**os.environ, "KOVA_BIN": str(KOVA_BIN), **(env or {})},
        timeout=60,
    )
    assert result.returncode == expected, (args, result.stdout, result.stderr)
    return result


def owner_type_id(name):
    # ViewHIR v1 encodes the qualified owner name with FNV-1a 64.
    digest = 14695981039346656037
    for byte in name.encode("utf-8"):
        digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return digest


def check_imports(unit, catalog):
    state, = catalog["ui_state_schemas"]
    assert state["declaring_type"] == "examples.showcase.ShowcaseState"
    fields = state["fields"]
    assert [field["field_name"] for field in fields] == [
        "count", "running", "mode", "note", "title",
    ]
    assert [field["is_signal"] for field in fields] == [True] * 4 + [False]

    # Theme tokens are separate field reads. Count and verify both owners so
    # replacing a state read with a palette read cannot satisfy the test.
    expected = [
        (owner_type_id(state["declaring_type"]), index, field["codec_id"],
         field["offset"], field["width"], field["align"])
        for index, field in enumerate(fields)
    ]
    expected.extend(
        (owner_type_id("x.ui.ThemeSlot"), slot, 4, (slot - 1) * 4, 4, 4)
        for slot in range(1, 8)
    )
    actual = [
        (item["owner_type_id"], item["field_id"], item["codec_id"],
         item["offset"], item["width"], item["align"])
        for item in unit["field_imports"]
    ]
    assert sorted(actual) == sorted(expected), actual
    assert sorted(item["name"] for item in unit["callback_imports"]) == [
        "examples.showcase.choose_canvas",
        "examples.showcase.choose_gpu",
        "examples.showcase.choose_shader",
        "examples.showcase.increment_count",
        "examples.showcase.toggle_running",
        "examples.showcase.update_note",
    ]


def check_view(temp):
    hir_path = temp / "showcase.jsonl"
    schema_path = temp / "showcase.schema.jsonl"
    checked = run(
        "check", SOURCE,
        f"--emit-view-hir={hir_path}",
        f"--emit-state-schemas={schema_path}",
        "--format=json",
    )
    assert checked.stdout.strip() in ("", "{}", '{"diagnostics":[]}'), checked.stdout

    units = [json.loads(line) for line in hir_path.read_text().splitlines() if line]
    unit, = units
    assert unit["module"] == "examples.showcase"
    assert unit["fn_name"] == "showcase"

    nodes = [node for template in unit["templates"] for node in template["nodes"]]
    assert any(node["primitive"] == 6 for node in nodes), "Canvas/GPU primitives missing"
    assert any(node["primitive"] == 5 for node in nodes), "interactive input missing"
    assert any(
        prop["property_id"] == 50 for node in nodes for prop in node["props"]
    ), "shader source missing"
    assert any(node["event_bindings"] for node in nodes), "interactive callbacks missing"
    assert any(node["rx_bindings"] for node in nodes), "reactive bindings missing"

    schemas = [json.loads(line) for line in schema_path.read_text().splitlines() if line]
    assert len(schemas) == 1
    check_imports(unit, schemas[0])
    return hir_path, unit


def check_hosts(temp):
    dev = run(
        "dev", SHOWCASE, "--once", "--agent-stream",
        env={"KOVA_CACHE_DIR": str(temp / ".kova-cache")},
    )
    assert json.loads(dev.stdout)["event"] == "dev_ready", dev.stdout

    native_cache = os.environ.get("KOVA_CACHE_DIR") or str(temp / ".kova-cache")
    native = subprocess.run(
        [str(KOVA_BIN), "run", str(SOURCE)],
        capture_output=True,
        text=True,
        env={**os.environ, "KOVA_CACHE_DIR": native_cache},
        timeout=120,
    )
    assert native.returncode == 0, (native.stdout, native.stderr)
    assert native.stdout.splitlines() == [
        "Live count: 12",
        "Runtime: Paused",
        "Surface: Canvas",
        "Note: Ship the perceptual review.",
        "Live count: 13",
        "Runtime: Running",
        "Surface: ShaderView",
        "Note: Reviewed",
    ], native.stdout


# ViewHIR v1 property IDs from x/view_backend/view_hir_types.kova.
STYLE = {
    7: "shadow", 8: "radius", 10: "width", 11: "height", 12: "min_width",
    14: "max_width", 16: "padding", 18: "gap", 19: "flex", 20: "direction",
    21: "align", 22: "justify", 25: "border_width",
}


def check_scene(unit, module):
    """Follow actual child edges so an unused style or callback cannot pass."""
    nodes = unit["templates"][0]["nodes"]
    assert sum(node["primitive"] == 5 for node in nodes) == 1
    assert sum(len(node["event_bindings"]) for node in nodes) == 8

    def children(node):
        return [nodes[c["index"]] for c in node["children"] if c["kind"] == 0]

    def style(node, **expected):
        actual = {}
        for prop in unit["style_constants"][node["style_idx"]]["props"]:
            name = STYLE.get(prop["property_id"])
            if name in expected:
                v = prop["value"]
                bits = v["bits"]
                if name in ("direction", "align", "justify", "shadow"):
                    assert v["codec_id"] == 10
                    actual[name] = bits
                else:
                    assert v["codec_id"] == 6
                    actual[name], = struct.unpack("<f", struct.pack("<I", bits))
        assert actual == expected, (node["structural_slot_id"], actual, expected)

    def value(node, prop):
        v, = [p["value"] for p in node["props"] if p["property_id"] == prop]
        return v

    def label(node, text, font):
        assert node["primitive"] == 1
        assert value(node, 9)["text"] == text and text.encode() in module, text
        assert value(node, 23)["bits"] == font, text

    def binding(node, prop, op, owner, field):
        expr, = [b["expression"] for b in node["rx_bindings"] if b["property_id"] == prop]
        read, = expr
        assert read["op"] == op
        source = unit["field_imports"][read["import_idx"]]
        assert (source["owner_type_id"], source["field_id"]) == (owner_type_id(owner), field)

    def event(node, event_id, name):
        listener, = node["event_bindings"]
        assert listener["event_id"] == event_id
        target = unit["callback_imports"][listener["callback_idx"]]["name"]
        assert target == f"examples.showcase.{name}" and target.encode() in module, target

    page = nodes[0]
    header, kpis, body, footer = children(page)
    assert all(n["primitive"] == 0 for n in (page, header, kpis, body))
    # Flex directions Column / Row, Align.Center, Justify.SpaceBetween.
    style(page, direction=1, max_width=928, gap=16)
    style(header, direction=0, align=2, justify=3)
    title = children(children(header)[0])[0]
    state, = unit["ui_state_schemas"]
    assert state["declaring_type"] == "examples.showcase.ShowcaseState"
    field = state["fields"][4]
    assert field["field_name"] == "title" and field["has_default"]
    assert bytes(field["default_value"]).decode() == "Kova UI Showcase"
    assert title["primitive"] == 1 and value(title, 23)["bits"] == 3
    binding(title, 9, 1, state["declaring_type"], 4)

    controls, preview = children(body)
    style(controls, direction=1, min_width=256, flex=1, padding=16, shadow=1)
    heading, increment, toggle, canvas, shader, gpu, notes = children(controls)
    # FontToken.TitleMd and Caption correspond to the former 20px and 12px rules.
    label(heading, "Controls", 2)
    style(increment, align=2, justify=1, radius=8)
    for node, text, action in (
        (increment, "Increment", "increment_count"),
        (toggle, "Toggle runtime", "toggle_running"),
        (canvas, "Canvas lane", "choose_canvas"),
        (shader, "Shader lane", "choose_shader"),
        (gpu, "GpuView lane", "choose_gpu"),
    ):
        label(children(node)[0], text, 0)
        event(node, 0, action)

    caption, note = children(notes)
    label(caption, "Note", 1)
    assert note["primitive"] == 5
    style(note, border_width=1, radius=8)
    binding(note, 4, 1, "x.ui.ThemeSlot", 4)  # Surface
    binding(note, 6, 1, "x.ui.ThemeSlot", 3)  # FgSecondary
    binding(note, 9, 2, state["declaring_type"], 3)
    event(note, 1, "update_note")

    section, shader_group, lanes = children(preview)
    label(section, "Canvas · Shader · GpuView", 2)
    caption, surface = children(shader_group)
    label(caption, "ShaderView", 1)
    style(surface, width=528, height=180)
    source = value(surface, 50)["text"]
    assert "fn shade(uv: vec2f)" in source and source.encode() in module
    canvas_lane, gpu_lane = children(lanes)
    for group, name, action in (
        (canvas_lane, "Canvas", "choose_canvas"),
        (gpu_lane, "GpuView", "choose_gpu"),
    ):
        caption, surface = children(group)
        label(caption, name, 1)
        assert surface["primitive"] == 6
        style(surface, width=256, height=96)
        event(surface, 0, action)


def main():
    assert SOURCE.is_file()
    with TemporaryDirectory(prefix="kova-showcase-") as work:
        temp = Path(work)
        _, unit = check_view(temp)
        web = temp / "web"
        run("build", SOURCE, "--target=web", "-o", web)
        html = (web / "index.html").read_text()
        assert html.count("<canvas") == 1 and '<canvas id="kova-canvas">' in html
        assert 'src="./kova-ui-resume.mjs"' in html
        assert "background-color:light-dark(#f5f7fbff,#111827ff)" in html
        assert not (web / "app.css").exists()
        assert not re.search(r"<(?:input|button|span|div)\b|data-kova-(?:on-|wgsl)", html, re.I)
        assert "Kova UI Showcase" not in html and "Ship the perceptual review." not in html
        assert (web / "kova-ui-shader.mjs").stat().st_size > 0
        artifact, = web.glob("*.kview")
        assert artifact.stem == str(unit["view_id"])
        module = artifact.read_bytes()
        assert module.startswith(b"KVW1")
        check_scene(unit, module)
        check_hosts(temp)


if __name__ == "__main__":
    main()
