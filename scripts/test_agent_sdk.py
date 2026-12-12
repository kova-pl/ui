"""Use the standard Python MCP client and exercise the compiled component gates."""
import asyncio
import copy
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

EXE = Path(sys.argv[1] if len(sys.argv) > 1 else "kova-out/bin/kova-ui").resolve()


def component(label):
    return json.dumps({
        "schema": "kova.view_hir.v1", "view_id": 1,
        "templates": [{"template_id": 1, "nodes": [
            {"slot": 1, "kind": "text", "label": label},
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

            async def call(name):
                result = await client.call_tool(name, {})
                assert not result.isError, result
                return json.loads(result.content[0].text)

            before = await call("ui.snapshot")
            assert before[0]["label"] == "Save"
            path.write_text("broken")
            assert (await client.call_tool("dev.refresh", {})).isError
            assert await call("ui.snapshot") == before
            path.write_text(component("Apply"))
            diff = await call("dev.refresh")
            assert len(diff["changed"]) == 1 and not diff["removed"], diff
            assert diff["changed"][0]["node"]["label"] == "Apply"
            assert (await call("dev.diagnose"))["digest"] == diff["digest"]
            assert not (await call("dev.refresh"))["changed"]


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
        assert report["verified"] == (proc.returncode == 0)
        return report

    assert run(case)["verified"] and run(case, "verify")["verified"]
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
        assert not report["verified"] and not report["cases"][0][layer], report


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "component.json"
        path.write_text(component("Save"))
        asyncio.run(asyncio.wait_for(exercise(path), timeout=45))
        gates(path)
    print("External MCP client, atomic refresh, component checks and seven negative cases passed")
