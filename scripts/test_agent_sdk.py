"""Use the standard Python MCP client and exercise the compiled component gates."""
import asyncio
import copy
import hashlib
import json
from pathlib import Path
import subprocess
import struct
import zlib
import sys
import time
import tempfile

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

EXE = Path(sys.argv[1] if len(sys.argv) > 1 else "kova-out/bin/kova-ui").resolve()


def timings(workload, samples):
    # Nearest rank on 20 warm observations. No extrapolation to desktop workloads.
    ordered = sorted(samples)
    assert len(ordered) == 20
    print(json.dumps(dict(workload=workload, samples=len(ordered),
                          p50_ms=round(ordered[9] / 1e6, 3), p95_ms=round(ordered[18] / 1e6, 3))),
          flush=True)


def component(label):
    return json.dumps({
        "schema": "kova.view_hir.v1", "view_id": 18446744073709551615,
        "templates": [{"template_id": 1, "nodes": [
            {"structural_slot_id": 1, "kind": "text", "label": label,
             "source_span": {"file": "save.kova", "line": 7, "col": 4}},
            {"slot": 2, "kind": "text", "label": "Cancel"}]}],
        "agent_descriptors": [
            {"template_id": 1, "structural_slot_id": slot, "component_kind": "button", "label": name}
            for slot, name in [(1, label), (2, "Cancel")]]})


async def exercise(path):
    params = StdioServerParameters(command=str(EXE), args=["mcp", "--view", str(path)])
    async with stdio_client(params) as (reader, writer):
        async with ClientSession(reader, writer) as client:
            await client.initialize()
            names = {t.name for t in (await client.list_tools()).tools}
            assert names == {"ui.snapshot", "ui.query", "ui.act", "ui.commands",
                             "observe", "dev.refresh", "dev.replay", "dev.diagnose"}

            async def call(name, **args):
                result = await client.call_tool(name, args)
                assert not result.isError, result
                return json.loads(result.content[0].text)

            before = await call("ui.snapshot")
            assert before[0]["label"] == "Save"
            query = await client.call_tool("ui.query", {"request": '{"text":"Save"}'})
            assert not query.isError and len(json.loads(query.content[0].text)["entries"]) == 1
            await call("observe")
            await call("ui.commands")
            for name in ("ui.act", "dev.replay"):
                assert (await client.call_tool(name, {"request": '{"steps":[{"ref":"unknown","action":"click"}]}'})).isError
            path.write_text("broken")
            assert (await client.call_tool("dev.refresh", {})).isError
            assert await call("ui.snapshot") == before
            path.write_text(component("Apply"))
            diff = await call("dev.refresh")
            assert len(diff["changed"]) == 1 and not diff["removed"], diff
            assert diff["changed"][0]["node"]["label"] == "Apply"
            assert (await call("dev.diagnose"))["digest"] == diff["digest"]
            hit = await client.call_tool("dev.diagnose", {"entity_id": diff["changed"][0]["id"]})
            assert json.loads(hit.content[0].text)["span"]["line"] == 7
            assert not (await call("dev.refresh"))["changed"]
            editable = json.loads(component("Apply"))
            editable["agent_descriptors"][0].update(
                component_kind="textbox", actions=[dict(name="set_value", args=[8], callback_import=0)])
            path.write_text(json.dumps(editable))
            await call("dev.refresh")
            commands = await call("ui.commands")
            assert commands == [dict(ref="c1", action="set_value", policy_kind="Allow", arg_codecs=[8])]
            request = json.dumps({"steps": [{"ref": "c1", "action": "set_value", "args": ["new title"]}]})
            assert (await call("dev.replay", request=request))["ok"]
            assert await call("observe") == []
            assert (await call("ui.act", request=request))["ok"]
            assert (await call("ui.snapshot"))[0]["value"] == "new title"
            events = await call("observe")
            assert len(events) == 1 and events[0]["value"] == "new title"
            assert await call("observe", after=events[0]["id"]) == []
            elapsed = []
            for n in range(20):
                start = time.perf_counter_ns()
                result = await call("ui.act", request=json.dumps(
                    {"steps": [{"ref": "c1", "action": "set_value", "args": [str(n)]}]}))
                snapshot = await call("ui.snapshot")
                elapsed.append(time.perf_counter_ns() - start)
                assert result["ok"] and snapshot[0]["value"] == str(n)
            timings("two controls, MCP act through snapshot", elapsed)
            path.write_text(component("Apply"))


def gates(path):
    case = dict(name="buttons", viewport=dict(x=0, y=0, w=120, h=48),
                boxes=[dict(id=name, parent=-1, x=x, y=0, w=52, h=40, interactive=True)
                       for name, x in [("apply", 0), ("cancel", 60)]],
                focus=["apply", "cancel"], counters=dict(heap_allocs=0, mount_ops=0, relayout_nodes=0),
                expected_snapshot=json.dumps([
                    dict(ref=ref, component="button", label=label, policy_kind="Allow")
                    for ref, label in [("c1", "Apply"), ("c2", "Cancel")]], separators=(",", ":")))
    spec = path.with_name("cases.json")

    def run(entry, command="sim"):
        spec.write_text(json.dumps(dict(view_digest=hashlib.sha256(path.read_bytes()).hexdigest(),
                                        limits=dict(mount_ops=0, relayout_nodes=0), cases=[entry])))
        proc = subprocess.run([EXE, command, "--component", path, "--cases", spec],
                              capture_output=True, text=True, timeout=15)
        assert proc.returncode in (0, 1), proc
        report = json.loads(proc.stdout)
        assert report["cases_passed"] == (proc.returncode == 0)
        assert not report["runtime_verified"]
        return report

    assert run(case)["cases_passed"] and run(case, "verify")["cases_passed"]
    for layer, inject in [
        ("L1", lambda c: c["boxes"][1].update(x=80)),
        ("L1", lambda c: c["boxes"][1].update(x=20)),
        ("L1", lambda c: c["boxes"][1].update(w=0)),
        ("L2", lambda c: c["focus"].pop()),
        ("L3", lambda c: c.update(expected_snapshot="[]")),
        ("L4", lambda c: c["counters"].update(heap_allocs=1)),
        ("L4", lambda c: c.pop("counters")),
    ]:
        bad = copy.deepcopy(case)
        inject(bad)
        report = run(bad)
        assert not report["cases_passed"] and not report["cases"][0][layer], report


async def source_refresh(root):
    source = root / "main.kova"
    out = root / "web"
    initial = """package main
import x.ui

@x.ui.view
pub fn hello() -> UiNode {
    return Text(TextProps { text: Rx[String].const("Welcome"), color: ColorToken.Accent })
}

fn main() -> i64 { return 0 }
"""
    source.write_text(initial)
    params = StdioServerParameters(command=str(EXE), args=["mcp", "--source", str(source), "--out", str(out)])
    async with stdio_client(params) as (reader, writer):
        async with ClientSession(reader, writer) as client:
            await client.initialize()
            def artifacts():
                files = [f.read_bytes() for f in out.rglob("*.view.json")]
                assert len(files) == 1 and json.loads(files[0])["schema"] == "kova.view_hir.v1", files[:1]
                return hashlib.sha256(files[0]).hexdigest()

            old = artifacts()
            html = (out / "index.html").read_text()
            assert "light-dark(#2563ebff,#93c5fdff)" in html, html[:1000]
            source.write_text("invalid syntax")
            assert (await client.call_tool("dev.refresh", {})).isError
            assert artifacts() == old
            source.write_text(initial.replace("Welcome", "Updated"))
            result = await client.call_tool("dev.refresh", {})
            assert not result.isError, result
            assert artifacts() != old
            receipt = json.loads(result.content[0].text)
            assert receipt["artifact_sha256"] == artifacts() and receipt["mount_us"] > 0, receipt
            elapsed = []
            for n in range(20):
                start = time.perf_counter_ns()
                source.write_text(initial.replace("Welcome", "Edited " + str(n)))
                result = await client.call_tool("dev.refresh", {})
                elapsed.append(time.perf_counter_ns() - start)
                assert not result.isError, result
                current = json.loads(result.content[0].text)["artifact_sha256"]
                print(f"source refresh {n + 1}: {elapsed[-1] / 1e6:.3f} ms", flush=True)
                assert current == artifacts() and current != receipt["artifact_sha256"]
                receipt["artifact_sha256"] = current
            timings("one Text, source edit through MCP refresh", elapsed)
    cold = root / "cold"
    subprocess.run([EXE, "build", source, "--target=web", "-o", cold], check=True, timeout=60)
    assert {p.name: p.read_bytes() for p in cold.glob("*.view.json")} == {
        p.name: p.read_bytes() for p in out.glob("*.view.json")}
    assert (cold / "index.html").read_bytes() == (out / "index.html").read_bytes()
    print("Source refresh and cold build agree on ViewHIR and HTML")


def accessibility_lint(root):
    source = root / "affordance.kova"
    for layout in ["View", "Row"]:
        source.write_text("""package main
import x.ui
pub fn save() -> void {}
@x.ui.view
pub fn panel() -> UiNode {
    return LAYOUT(LAYOUTProps { on_click: Some(save), children: UiChildren.from_slice([
        Text(TextProps { text: Rx[String].const("Save") })
    ]) })
}
fn main() -> i64 { return 0 }
""".replace("LAYOUT", layout))
        proc = subprocess.run([EXE, "lint", source, "--format=json"], capture_output=True,
                              text=True, timeout=45)
        assert proc.returncode == 0 and "W1229" in proc.stdout, proc
    print("Default W1229 caught unnamed interactive View and Row")


def png_evidence(root):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    ref = root / "reference.ppm"
    actual = root / "candidate.png"
    ref.write_bytes(b"P6\n2 1\n255\n\xff\x00\x00\x00\xff\x00")
    header = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 1, 8, 6, 0, 0, 0))
    raw = zlib.compress(b"\0\xff\0\0\xff\0\xff\0\xff", level=0)
    png = header + chunk(b"IDAT", raw) + chunk(b"IEND", b"")
    for payload, valid in [(png, True), (png[:-1], False), (png[:-1] + b"\0", False),
                           (header + chunk(b"IDAT", raw[:-1] + b"\0") + chunk(b"IEND", b""), False)]:
        actual.write_bytes(payload)
        proc = subprocess.run([EXE, "evidence", ref, actual, "--format=json"],
                              capture_output=True, text=True, timeout=15)
        assert (proc.returncode == 0) == valid and proc.returncode >= 0, proc


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "component.json"
        path.write_text(component("Save"))
        asyncio.run(asyncio.wait_for(exercise(path), timeout=45))
        gates(path)
        png_evidence(Path(tmp))
        asyncio.run(asyncio.wait_for(source_refresh(Path(tmp)), timeout=180))
    # Both examples declare main. Sibling .kova files form one package.
    with tempfile.TemporaryDirectory() as lint_tmp:
        accessibility_lint(Path(lint_tmp))
    print("External MCP client, atomic refresh, component checks and seven negative cases passed")
