#!/usr/bin/env python3
"""KOV-1517 External Standard MCP Client + Incremental Diff + 1-Hop Causal E2E Sign-off.

Exercises:
  1. External standard Python `mcp` SDK client (`ClientSession` + `stdio_client`) against
     Pure-Kova `kova-ui mcp`:
     - Capability discovery (`initialize` -> `full_browser_compatible == False`,
       `runtime_evaluate_supported == False`, `causal_trace_hops == 1`;
       `tools/list` -> exact 8 verbs).
     - Real multi-node `.kova` source edit -> `dev.refresh(include_screenshot=True)` compiles
       a real `.view.json` (`ViewHIR`), returns same-frame atomic `frame_barrier`, optional `screenshot`,
       7-stage `timings_us` (with 1,500ms falsification threshold), and server-side incremental
       semantic Diff containing ONLY the changed node (`unchanged_count >= 1`).
     - `ui.act` + `dev.diagnose` pinpointing 1-hop causal diagnostics
       (`ChangeMeta.id -> write_signal -> ComponentRenderSample`) and exact node source line
       (`precision == "node"`, `span_precision == "exact"`), plus fallback verification
       (`precision == "file"`, `span_precision == "fallback"`).
     - `dev.replay` fresh-mount verification without mutating the live session journal.
  2. Native `kova_ui_dev_host` CDP verification (when host binary path is passed):
     - `DOM.getDocument(withMetadata=True)` -> button click -> `DOM.getDocument(since_state_revision=...)`
       returns `baseline == False` and only the changed node(s) (`unchanged_count > 0`, `len(nodes) < total_nodes`).
     - `KovaDev.recordDirtyRenderSample(lastChangeId=..., signalName=...)` ->
       `KovaDev.getRenderDiagnostics` returns `slowestChangeId`, `lastChangeId`, `signalName`, and `provenance`.
     - `edit_batch_builder.py` real `.view.json` hot-load records 7-stage `timingsUs`.
"""

from __future__ import annotations

import asyncio
import hashlib
import json
import os
import pathlib
import sys
import tempfile
import time

from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client


def percentile_ms(samples_ns: list[int], rank_idx: int) -> float:
    ordered = sorted(samples_ns)
    return round(ordered[min(rank_idx, len(ordered) - 1)] / 1e6, 3)


async def test_external_mcp_source_and_causal(kova_ui_exe: pathlib.Path) -> dict:
    with tempfile.TemporaryDirectory(prefix="kov1517_mcp_") as tmp:
        root = pathlib.Path(tmp)
        source = root / "panel.kova"
        out_dir = root / "view_hir_out"
        initial_src = """package main
import x.ui

@x.ui.view
pub fn panel() -> UiNode {
    return Column(ColumnProps {
        children: UiChildren.from_slice([
            Text(TextProps { text: Rx[String].const("Header Stable"), color: ColorToken.Accent }),
            Text(TextProps { text: Rx[String].const("Counter: 0"), color: ColorToken.FgPrimary }),
        ])
    })
}

fn main() -> i64 { return 0 }
"""
        source.write_text(initial_src, encoding="utf-8")

        # 1. Source-mode external MCP client: real .view.json compile + atomic dev.refresh + 7-stage timings
        params = StdioServerParameters(
            command=str(kova_ui_exe),
            args=["mcp", "--source", str(source), "--out", str(out_dir)],
            env=dict(os.environ),
        )
        source_timings_list = []
        async with stdio_client(params) as (reader, writer):
            async with ClientSession(reader, writer) as client:
                init = await client.initialize()
                exp = (init.capabilities.experimental or {}).get("kova", {})
                assert exp.get("full_browser_compatible") is False, init
                assert exp.get("runtime_evaluate_supported") is False, init
                assert exp.get("causal_trace_hops") == 1, init
                assert exp.get("schema") == "kova.ui.agent.v1", init

                tools = (await client.list_tools()).tools
                names = {t.name for t in tools}
                assert names == {
                    "ui.snapshot",
                    "ui.query",
                    "ui.act",
                    "ui.commands",
                    "observe",
                    "dev.refresh",
                    "dev.replay",
                    "dev.diagnose",
                }, names

                def read_view_hir_sha() -> str:
                    view_hirs = list(out_dir.rglob("*.view.json"))
                    assert len(view_hirs) == 1, view_hirs
                    raw = view_hirs[0].read_bytes()
                    assert json.loads(raw)["schema"] == "kova.view_hir.v1"
                    return hashlib.sha256(raw).hexdigest()

                sha0 = read_view_hir_sha()

                # Edit only the second Text node; first Text ("Header Stable") stays unchanged.
                t_edit0 = time.perf_counter_ns()
                source.write_text(
                    initial_src.replace("Counter: 0", "Counter: 1"),
                    encoding="utf-8",
                )
                edit_us = max(1, (time.perf_counter_ns() - t_edit0) // 1000)

                res = await client.call_tool(
                    "dev.refresh",
                    {"include_screenshot": True, "edit_us": edit_us},
                )
                assert not res.isError, res
                ref = json.loads(res.content[0].text)
                sha1 = read_view_hir_sha()
                assert sha1 != sha0, "expected real .view.json artifact to change after source edit"
                assert ref["artifact_sha256"] == sha1, ref
                assert ref["incremental"] is True, ref

                # Frame barrier & optional screenshot bound to same state_revision + frame_seq
                fb = ref["frame_barrier"]
                assert fb["barrier_satisfied"] is True and fb["same_frame_atomic"] is True, fb
                assert fb["state_revision"] == ref["state_revision"], fb
                assert fb["artifact_sha256"] == sha1, fb
                shot = ref["screenshot"]
                assert shot is not None, ref
                assert shot["state_revision"] == fb["state_revision"], shot
                assert shot["frame_seq"] == fb["frame_seq"], shot
                assert shot["artifact_sha256"] == sha1, shot

                # 7-stage microsecond timings check
                t_us = ref["timings_us"]
                for k in ("edit_us", "compile_us", "load_us", "layout_us", "paint_us", "capture_us", "client_us", "total_us"):
                    assert k in t_us, f"missing timing field {k}: {t_us}"
                assert t_us["edit_us"] == edit_us, t_us
                assert t_us["compile_us"] > 0 and t_us["load_us"] > 0 and t_us["capture_us"] > 0, t_us
                assert t_us["falsification_threshold_ms"] == 1500, t_us
                source_timings_list.append(t_us)

                # Measure 5 warm source edits for P50 7-stage report
                wall_samples = []
                for idx in range(5):
                    t0 = time.perf_counter_ns()
                    source.write_text(
                        initial_src.replace("Counter: 0", f"Counter: {idx + 2}"),
                        encoding="utf-8",
                    )
                    r = await client.call_tool("dev.refresh", {"include_screenshot": True, "edit_us": 50})
                    wall_samples.append(time.perf_counter_ns() - t0)
                    assert not r.isError, r
                    source_timings_list.append(json.loads(r.content[0].text)["timings_us"])

                # Fallback precision check on unqualified dev.diagnose
                diag_fallback = json.loads((await client.call_tool("dev.diagnose", {})).content[0].text)
                assert diag_fallback["full_browser_compatible"] is False, diag_fallback
                assert diag_fallback["precision"] == "file", diag_fallback
                assert diag_fallback["span_precision"] == "fallback", diag_fallback
                assert diag_fallback["causal_diagnostics"]["hops"] == 1, diag_fallback

        # 2. Multi-control ViewHIR MCP session: single-node incremental Diff + 1-Hop causal ui.act -> dev.diagnose
        view_path = root / "controls.json"

        def make_view(title_label: str) -> str:
            return json.dumps({
                "schema": "kova.view_hir.v1",
                "view_id": 9001,
                "templates": [{
                    "template_id": 1,
                    "nodes": [
                        {
                            "structural_slot_id": 1,
                            "kind": "textbox",
                            "label": title_label,
                            "source_span": {"file": "settings_panel.kova", "line": 42, "col": 8},
                        },
                        {
                            "structural_slot_id": 2,
                            "kind": "button",
                            "label": "Cancel",
                            "source_span": {"file": "settings_panel.kova", "line": 51, "col": 8},
                        },
                        {
                            "structural_slot_id": 3,
                            "kind": "button",
                            "label": "Reset",
                            "source_span": {"file": "settings_panel.kova", "line": 58, "col": 8},
                        },
                    ],
                }],
                "agent_descriptors": [
                    {
                        "template_id": 1,
                        "structural_slot_id": 1,
                        "component_kind": "textbox",
                        "label": title_label,
                        "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
                    },
                    {"template_id": 1, "structural_slot_id": 2, "component_kind": "button", "label": "Cancel"},
                    {"template_id": 1, "structural_slot_id": 3, "component_kind": "button", "label": "Reset"},
                ],
            })

        view_path.write_text(make_view("Title"), encoding="utf-8")
        vparams = StdioServerParameters(command=str(kova_ui_exe), args=["mcp", "--view", str(view_path)], env=dict(os.environ))
        async with stdio_client(vparams) as (reader, writer):
            async with ClientSession(reader, writer) as client:
                await client.initialize()

                # Single-node edit in a 3-control tree -> incremental diff MUST return only 1 changed node!
                view_path.write_text(make_view("Document Title"), encoding="utf-8")
                diff_res = await client.call_tool("dev.refresh", {"include_screenshot": True, "edit_us": 25})
                assert not diff_res.isError, diff_res
                diff = json.loads(diff_res.content[0].text)
                assert diff["total_nodes"] == 3, diff
                assert len(diff["changed"]) == 1, diff
                assert diff["unchanged_count"] == 2, diff
                assert diff["changed"][0]["node"]["label"] == "Document Title", diff
                changed_eid = diff["changed"][0]["id"]

                # Replay on fresh mount must NOT pollute live journal
                act_req = json.dumps({"steps": [{"ref": "c1", "action": "set_value", "args": ["Alpha"]}]})
                replay = json.loads((await client.call_tool("dev.replay", {"request": act_req})).content[0].text)
                assert replay["ok"] is True, replay
                assert json.loads((await client.call_tool("observe", {})).content[0].text) == []

                # Live ui.act mutates signal -> 1-Hop causal sample recorded -> dev.diagnose pinpoints signal & line 42!
                act = json.loads((await client.call_tool("ui.act", {"request": act_req})).content[0].text)
                assert act["ok"] is True, act

                diag = json.loads((await client.call_tool("dev.diagnose", {"entity_id": changed_eid})).content[0].text)
                assert diag["precision"] == "node" and diag["span_precision"] == "exact", diag
                assert diag["span"]["file"] == "settings_panel.kova" and diag["span"]["line"] == 42, diag
                cd = diag["causal_diagnostics"]
                assert cd["hops"] == 1, cd
                assert cd["dirty_attributed_count"] >= 1, cd
                assert cd["slowest_change_id"] == 1, cd
                sig_samples = [s for s in cd["samples"] if s["last_change_id"] == 1]
                assert len(sig_samples) == 1, cd
                assert sig_samples[0]["signal"] == "Document Title.value", sig_samples[0]
                assert sig_samples[0]["reason"] == "ReactiveSignalMutated", sig_samples[0]
                assert sig_samples[0]["span_precision"] == "exact", sig_samples[0]
                assert sig_samples[0]["span"]["line"] == 42, sig_samples[0]

        compile_us_sorted = sorted(t["compile_us"] for t in source_timings_list)
        p50_compile_ms = round(compile_us_sorted[len(compile_us_sorted) // 2] / 1000.0, 3)
        return {
            "mcp_e2e_ok": True,
            "source_refresh_samples": len(source_timings_list),
            "p50_compile_ms": p50_compile_ms,
            "falsification_triggered": p50_compile_ms > 1500.0,
            "sample_7stage_timings_us": source_timings_list[-1],
        }


def test_cdp_incremental_and_causal(host_bin: pathlib.Path, kova_ui_exe: pathlib.Path) -> dict:
    repo_root = pathlib.Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(repo_root / "tools" / "ui_dev_session"))
    import agent_loop_cli as al
    import edit_batch_builder as ebb

    os.environ["KOVA_UI_BIN"] = str(kova_ui_exe)

    with tempfile.TemporaryDirectory(prefix="kov1517_cdp_") as tmp:
        base = pathlib.Path(tmp)
        wt = base / "wt"
        wt.mkdir(parents=True, exist_ok=True)
        (wt / "main.kova").write_text(
            """package main
import x.ui

@x.ui.view
pub fn hello() -> UiNode {
    return Text(TextProps { text: Rx[String].const("LiveHostV1"), color: ColorToken.Accent })
}

fn main() -> i64 { return 0 }
""",
            encoding="utf-8",
        )

        sess = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=base / "state",
            worktree_root=wt,
            app_name="Kov1517Host",
            source_revision="src_boot",
            build_identity="bld_boot",
        )
        try:
            # 1. Server-side incremental Diff via DOM.getDocument(since_state_revision)
            full = sess._cdp_call("DOM.getDocument", {"withMetadata": True})
            assert full["baseline"] is True, full
            total_nodes = full["total_nodes"]
            assert total_nodes >= 2 and len(full["nodes"]) == total_nodes, full
            rev0 = full["state_revision"]

            # The first box is the root. Clicking it produces an empty diff.
            def named(name):
                for n in full["nodes"]:
                    attrs = n["node"]["attributes"]
                    if dict(zip(attrs[::2], attrs[1::2])).get("data-kova-name") == name:
                        return n
                raise AssertionError(f"missing control {name}")

            btn_node = named("IncrementButton")
            label = named("IncrementLabel")
            box = btn_node["box"]
            cx, cy = box[0] + box[2] / 2.0, box[1] + box[3] / 2.0
            sess._cdp_call("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left", "clickCount": 1})
            sess._cdp_call("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left", "clickCount": 1})

            inc = sess._cdp_call("DOM.getDocument", {"since_state_revision": rev0})
            assert inc["baseline"] is False and inc["state_revision"] > rev0, inc
            changed = {n["id"]: n["node"] for n in inc["nodes"]}
            assert btn_node["id"] in changed, inc
            assert changed[label["id"]]["nodeValue"] == "Clicks: 1", inc
            assert len(changed) + inc["unchanged_count"] == total_nodes, inc
            assert inc["total_nodes"] == total_nodes, inc
            assert inc["unchanged_count"] > 0 and len(inc["nodes"]) < total_nodes, inc

            # 2. 1-Hop causal render diagnostics over CDP
            sess._cdp_call("KovaDev.configureRenderDiagnostics", {"enabled": True, "clearEntries": True})
            nid = int(btn_node["id"])
            sess._cdp_call(
                "KovaDev.recordDirtyRenderSample",
                {
                    "backendNodeId": nid,
                    "instanceId": "inst_btn_increment",
                    "paintInvalidationReason": "ReactiveSignalMutated",
                    "lastChangeId": 77,
                    "signalName": "counter.value",
                    "cpuLayoutUs": 110,
                    "cpuRasterUs": 65,
                    "gpuPassUs": 25,
                    "atlasBytes": 512,
                    "bufferBytes": 256,
                },
            )
            rdiag = sess._cdp_call("KovaDev.getRenderDiagnostics", {})
            assert rdiag["enabled"] is True and rdiag["dirtyCount"] == 1, rdiag
            assert rdiag["slowestChangeId"] == 77, rdiag
            entry = rdiag["entries"][0]
            assert entry["lastChangeId"] == 77 and entry["signalName"] == "counter.value", entry
            assert "provenance" in entry and entry["provenance"]["span_precision"] in ("exact", "fallback"), entry

            # 3. Real .view.json edit-batch build & hot-load with 7-stage timingsUs
            adapter = ebb.UiEditBatchBuildAdapter(sess)
            sub, snap = adapter.submit_batch(
                declared_files=["main.kova"],
                batch_id="b_kov1517_1",
                expected_base_revision="src_boot",
            )
            assert sub["stage"] == "submitted" and snap is not None, sub
            rdy = adapter.compile_and_register_artifact(sub, snap)
            assert rdy["stage"] == "artifact_ready", rdy
            assert len(rdy["artifactSha256"]) == 64, rdy
            loaded = adapter.load_ready(compose_frame=True)
            assert loaded["ok"] is True and loaded["loadedCount"] == 1 and loaded["frameRefreshed"] is True, loaded
            trace = adapter.get_trace()
            last_rec = trace["trace"][-1]
            t_us = last_rec["timingsUs"]
            assert t_us["editUs"] > 0 and t_us["compileUs"] > 0 and t_us["loadUs"] > 0, t_us
            assert t_us["layoutUs"] > 0 and t_us["paintUs"] > 0, t_us
            assert t_us["falsificationThresholdMs"] == 1500, t_us

            return {
                "cdp_incremental_ok": True,
                "cdp_total_nodes": total_nodes,
                "cdp_changed_nodes": len(inc["nodes"]),
                "cdp_unchanged_nodes": inc["unchanged_count"],
                "cdp_causal_slowest_change_id": rdiag["slowestChangeId"],
                "cdp_view_hir_timings_us": t_us,
            }
        finally:
            sess.stop()


def main() -> int:
    kova_ui_exe = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "kova-out/bin/kova-ui").resolve()
    host_bin = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
    assert kova_ui_exe.is_file(), f"missing kova-ui binary: {kova_ui_exe}"

    report: dict = {}
    report.update(asyncio.run(asyncio.wait_for(test_external_mcp_source_and_causal(kova_ui_exe), timeout=180)))
    if host_bin is not None:
        assert host_bin.is_file(), f"missing kova_ui_dev_host binary: {host_bin}"
        report.update(test_cdp_incremental_and_causal(host_bin, kova_ui_exe))

    print(json.dumps(report, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
