import json
import os
from pathlib import Path
import re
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


def main():
    assert SOURCE.is_file()
    with TemporaryDirectory(prefix="kova-showcase-") as work:
        temp = Path(work)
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

        web = temp / "web"
        run("build", SOURCE, "--target=web", "-o", web)
        html = (web / "index.html").read_text()
        css = (web / "app.css").read_text()
        assert "Kova UI Showcase" in html
        assert "Ship the perceptual review." in html
        assert "Canvas · Shader · GpuView" in html
        for label in ("ShaderView", "Canvas", "GpuView", "Note"):
            assert f">{label}</span>" in html, label
        assert "data-kova-on-click=" in html
        assert "data-kova-on-input=" in html
        assert "data-kova-wgsl=" in html
        assert "<canvas" in html
        assert (web / "kova-ui-shader.mjs").is_file()
        rules = dict(re.findall(r"\.([\w-]+)\{([^}]+)\}", css))
        for token in (
            "display:flex", "flex:1", "gap:16px", "max-width:928px", "min-width:256px",
            "width:528px", "width:256px", "padding:16px", "border-radius:8px",
            "box-shadow:0 1px 2px #0003", "align-items:center", "justify-content:center",
            "justify-content:space-between", "font-size:12px", "font-size:20px",
        ):
            assert token in rules.values(), token
        inputs = re.findall(r'<input\b[^>]*\bclass="([^"]+)"', html)
        note_classes, = inputs
        note_styles = {rules[token] for token in note_classes.split()}
        assert {"background-color:#f5f7fbff", "border-color:#526078ff", "border-width:1px"} <= note_styles
        assert any(web.glob("*.kview")), "web build did not emit a KView module"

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


if __name__ == "__main__":
    main()
