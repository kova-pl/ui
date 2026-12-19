#!/usr/bin/env python3
"""R6-05 regression tests for Sim Agent confirmation isolation, expect masking,
and indexed ViewHIR provenance in `kova-ui`.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parent.parent
EXE = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "kova-out/bin/kova-ui").resolve()


def entity_id(template_id: int, slot_id: int) -> str:
    return str((template_id << 32) | slot_id)


class McpClient:
    """Minimal line-delimited JSON-RPC stdio client for `kova-ui mcp`."""

    def __init__(self, view_path: Path, sidecar_path: Path | None = None) -> None:
        cmd = [str(EXE), "mcp", "--view", str(view_path)]
        if sidecar_path is not None:
            cmd.extend(["--sidecar", str(sidecar_path)])
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            bufsize=1,
        )
        self._next_id = 1
        init = self.rpc("initialize", {})
        assert "result" in init, init

    def close(self) -> None:
        if self.proc.stdin:
            try:
                self.proc.stdin.close()
            except OSError:
                pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)

    def __enter__(self) -> "McpClient":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def rpc(self, method: str, params: dict) -> dict:
        req_id = self._next_id
        self._next_id += 1
        line = json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        assert self.proc.stdin is not None and self.proc.stdout is not None
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        raw = self.proc.stdout.readline()
        assert raw, f"MCP server exited early (stderr={self.proc.stderr.read() if self.proc.stderr else ''})"
        resp = json.loads(raw)
        assert resp.get("id") == req_id, resp
        return resp

    def call_tool(self, name: str, arguments: dict | None = None) -> tuple[bool, dict | list | str]:
        resp = self.rpc("tools/call", {"name": name, "arguments": arguments or {}})
        assert "result" in resp, resp
        res = resp["result"]
        text = res["content"][0]["text"]
        try:
            payload = json.loads(text)
        except json.JSONDecodeError:
            payload = text
        return bool(res.get("isError", False)), payload


def make_policy_view_and_sidecar() -> tuple[str, str]:
    view = {
        "schema": "kova.view_hir.v1",
        "view_id": 7001,
        "templates": [{
            "template_id": 1,
            "nodes": [
                {"structural_slot_id": 1, "kind": "textbox", "label": "Title",
                 "source_span": {"file": "panel.kova", "line": 10, "col": 4}},
                {"structural_slot_id": 2, "kind": "button", "label": "Delete Account",
                 "source_span": {"file": "panel.kova", "line": 20, "col": 4}},
                {"structural_slot_id": 3, "kind": "textbox", "label": "API Secret",
                 "source_span": {"file": "panel.kova", "line": 30, "col": 4}},
                {"structural_slot_id": 4, "kind": "textbox", "label": "SSN",
                 "source_span": {"file": "panel.kova", "line": 40, "col": 4}},
                {"structural_slot_id": 5, "kind": "textbox", "label": "Masked Secret",
                 "source_span": {"file": "panel.kova", "line": 50, "col": 4}},
                {"structural_slot_id": 6, "kind": "textbox", "label": "Masked Redact",
                 "source_span": {"file": "panel.kova", "line": 60, "col": 4}},
                {"structural_slot_id": 7, "kind": "textbox", "label": "Admin Lock",
                 "source_span": {"file": "panel.kova", "line": 70, "col": 4}},
                {"structural_slot_id": 8, "kind": "textbox", "label": "Internal Token",
                 "source_span": {"file": "panel.kova", "line": 80, "col": 4}},
            ],
        }],
        "agent_descriptors": [
            {
                "template_id": 1, "structural_slot_id": 1, "component_kind": "textbox",
                "label": "Title", "policy_kind": "Allow",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 2, "component_kind": "button",
                "label": "Delete Account", "policy_kind": "Confirm",
                "confirmation_prompt": "Delete permanently?",
                "actions": [{"name": "press", "args": [], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 3, "component_kind": "textbox",
                "label": "API Secret", "policy_kind": "Secret",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 4, "component_kind": "textbox",
                "label": "SSN", "policy_kind": "Redact",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 5, "component_kind": "textbox",
                "label": "Masked Secret", "policy_kind": "Allow", "output_mask": "Secret",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 6, "component_kind": "textbox",
                "label": "Masked Redact", "policy_kind": "Allow", "output_mask": "Redact",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 7, "component_kind": "textbox",
                "label": "Admin Lock", "policy_kind": "Deny",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 8, "component_kind": "textbox",
                "label": "Internal Token", "policy_kind": "Hidden",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
        ],
    }
    view_raw = json.dumps(view)
    sidecar = {
        "schema": "kova.ui.agent.v1",
        "view_digest": hashlib.sha256(view_raw.encode("utf-8")).hexdigest(),
        "nodes": view["agent_descriptors"],
    }
    return view_raw, json.dumps(sidecar)


def test_confirmation_isolation_and_cli_compat(tmp: Path) -> None:
    view_raw, sidecar_raw = make_policy_view_and_sidecar()
    view_path = tmp / "policy_view.json"
    sidecar_path = tmp / "policy_sidecar.json"
    view_path.write_text(view_raw, encoding="utf-8")
    sidecar_path.write_text(sidecar_raw, encoding="utf-8")

    # 1. External MCP: ui.act & dev.replay MUST reject Confirm even with confirmed=true.
    with McpClient(view_path) as client:
        err, diag0 = client.call_tool("dev.diagnose", {})
        assert not err and isinstance(diag0, dict), diag0
        rev0 = diag0["state_revision"]

        confirm_req = json.dumps({
            "steps": [{"ref": "c2", "action": "press", "args": [], "confirmed": True}]
        })
        for tool_name in ("ui.act", "dev.replay"):
            is_err, receipt = client.call_tool(tool_name, {"request": confirm_req})
            assert is_err, f"{tool_name} must reject untrusted confirmed=true: {receipt}"
            assert isinstance(receipt, dict) and receipt["ok"] is False, receipt
            assert receipt["failed_step"] == {"index": 0, "code": "approval_denied"}, receipt

        # Confirm + expect still rejects with policy_denied.
        confirm_expect_req = json.dumps({
            "steps": [{"ref": "c2", "action": "expect", "args": ["anything"], "confirmed": True}]
        })
        is_err, receipt = client.call_tool("ui.act", {"request": confirm_expect_req})
        assert is_err and receipt["failed_step"]["code"] == "policy_denied", receipt

        # Multi-step batch pre-check failure MUST NOT apply partial business mutation.
        batch_req = json.dumps({
            "steps": [
                {"ref": "c1", "action": "set_value", "args": ["mutated-should-rollback"]},
                {"ref": "c2", "action": "press", "args": [], "confirmed": True},
            ]
        })
        is_err, receipt = client.call_tool("ui.act", {"request": batch_req})
        assert is_err and receipt["failed_step"] == {"index": 1, "code": "approval_denied"}, receipt

        # Verify no mutation, no journal entry, and state_revision unchanged.
        err, snap = client.call_tool("ui.snapshot")
        assert not err and isinstance(snap, list), snap
        c1 = [n for n in snap if n["ref"] == "c1"][0]
        assert c1.get("value", "") != "mutated-should-rollback", c1
        err, changes = client.call_tool("observe", {})
        assert not err and changes == [], changes
        err, diag1 = client.call_tool("dev.diagnose", {})
        assert not err and diag1["state_revision"] == rev0, (rev0, diag1)

    # 2. Local CLI trusted confirm scenario continues to work.
    confirm_req = json.dumps({
        "steps": [{"ref": "c2", "action": "press", "args": [], "confirmed": True}]
    })
    proc_ok = subprocess.run(
        [str(EXE), "sim", "--agent", str(view_path), "--sidecar", str(sidecar_path), "--act", confirm_req],
        capture_output=True, text=True, timeout=15,
    )
    assert proc_ok.returncode == 0, proc_ok
    cli_ok = json.loads(proc_ok.stdout.strip())
    assert cli_ok["ok"] is True and cli_ok["steps"][0]["committed"] is True, cli_ok

    # Local CLI without confirmed=true still rejects with approval_denied.
    unconfirmed_req = json.dumps({
        "steps": [{"ref": "c2", "action": "press", "args": []}]
    })
    proc_deny = subprocess.run(
        [str(EXE), "sim", "--agent", str(view_path), "--sidecar", str(sidecar_path), "--act", unconfirmed_req],
        capture_output=True, text=True, timeout=15,
    )
    assert proc_deny.returncode == 0, proc_deny
    cli_deny = json.loads(proc_deny.stdout.strip())
    assert cli_deny["ok"] is False and cli_deny["failed_step"]["code"] == "approval_denied", cli_deny


def test_expect_masking_consistency(tmp: Path) -> None:
    view_raw, _ = make_policy_view_and_sidecar()
    view_path = tmp / "mask_view.json"
    view_path.write_text(view_raw, encoding="utf-8")

    with McpClient(view_path) as client:
        # Populate normal + all 4 masked nodes with known values.
        setup_req = json.dumps({
            "steps": [
                {"ref": "c1", "action": "set_value", "args": ["hello"]},
                {"ref": "c3", "action": "set_value", "args": ["sec-val"]},
                {"ref": "c4", "action": "set_value", "args": ["red-val"]},
                {"ref": "c5", "action": "set_value", "args": ["om-sec-val"]},
                {"ref": "c6", "action": "set_value", "args": ["om-red-val"]},
            ]
        })
        is_err, setup = client.call_tool("ui.act", {"request": setup_req})
        assert not is_err and setup["ok"] is True, setup
        for ref in ("c3", "c4", "c5", "c6"):
            assert setup["values"][ref] == "[redacted]", setup

        # Normal unmasked Allow node: expect works for matching & reports mismatch on wrong value.
        ok_exp = json.dumps({"steps": [{"ref": "c1", "action": "expect", "args": ["hello"]}]})
        is_err, r = client.call_tool("ui.act", {"request": ok_exp})
        assert not is_err and r["ok"] is True, r

        bad_exp = json.dumps({"steps": [{"ref": "c1", "action": "expect", "args": ["wrong"]}]})
        is_err, r = client.call_tool("ui.act", {"request": bad_exp})
        assert is_err and r["failed_step"]["code"] == "expectation_failed", r

        # All 4 masked nodes MUST reject expect with unsupported_action regardless of value!
        for ref, actual in [
            ("c3", "sec-val"),
            ("c4", "red-val"),
            ("c5", "om-sec-val"),
            ("c6", "om-red-val"),
        ]:
            for guess in (actual, "completely-wrong", ""):
                req = json.dumps({"steps": [{"ref": ref, "action": "expect", "args": [guess]}]})
                is_err, r = client.call_tool("ui.act", {"request": req})
                assert is_err and r["ok"] is False, (ref, guess, r)
                assert r["failed_step"] == {"index": 0, "code": "unsupported_action"}, (ref, guess, r)

        # Preserve rejection precedence: Hidden -> target_not_found, Deny -> policy_denied, Confirm -> policy_denied.
        for ref, expected_code in [("c8", "target_not_found"), ("c7", "policy_denied"), ("c2", "policy_denied")]:
            req = json.dumps({"steps": [{"ref": ref, "action": "expect", "args": ["x"]}]})
            is_err, r = client.call_tool("ui.act", {"request": req})
            assert is_err and r["failed_step"]["code"] == expected_code, (ref, expected_code, r)

        # Atomic batch: Allow set_value followed by Redact expect must NOT mutate c1.
        atomic_req = json.dumps({
            "steps": [
                {"ref": "c1", "action": "set_value", "args": ["should-not-commit"]},
                {"ref": "c4", "action": "expect", "args": ["red-val"]},
            ]
        })
        is_err, r = client.call_tool("ui.act", {"request": atomic_req})
        assert is_err and r["failed_step"] == {"index": 1, "code": "unsupported_action"}, r
        err, snap = client.call_tool("ui.snapshot")
        assert not err
        c1 = [n for n in snap if n["ref"] == "c1"][0]
        assert c1["value"] == "hello", c1


def make_provenance_view(line_a: int, line_b: int, label_a: str = "Alpha") -> str:
    return json.dumps({
        "schema": "kova.view_hir.v1",
        "view_id": 8001,
        "templates": [
            # Preceding template missing template_id MUST be skipped, not abort indexing.
            {"nodes": [{"structural_slot_id": 99, "kind": "text", "label": "Orphan"}]},
            {
                "template_id": 1,
                "nodes": [
                    # Preceding node missing structural_slot_id MUST be skipped.
                    {"slot": 77, "kind": "text", "label": "MissingSlotId",
                     "source_span": {"file": "ignored.kova", "line": 3, "col": 1}},
                    # Valid node A
                    {"structural_slot_id": 1, "kind": "textbox", "label": label_a,
                     "source_span": {"file": "form.kova", "line": line_a, "col": 6}},
                    # Valid node B
                    {"structural_slot_id": 2, "kind": "textbox", "label": "Beta",
                     "source_span": {"file": "form.kova", "line": line_b, "col": 12}},
                    # Node with invalid span (line <= 0) -> must fallback when queried.
                    {"structural_slot_id": 3, "kind": "textbox", "label": "BadSpan",
                     "source_span": {"file": "form.kova", "line": 0, "col": 1}},
                ],
            },
        ],
        "agent_descriptors": [
            {
                "template_id": 1, "structural_slot_id": 1, "component_kind": "textbox",
                "label": label_a,
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 2, "component_kind": "textbox",
                "label": "Beta",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
            {
                "template_id": 1, "structural_slot_id": 3, "component_kind": "textbox",
                "label": "BadSpan",
                "actions": [{"name": "set_value", "args": [8], "callback_import": 0}],
            },
        ],
    })


def test_indexed_provenance_and_hot_refresh(tmp: Path) -> None:
    view_path = tmp / "prov_view.json"
    view_path.write_text(make_provenance_view(line_a=42, line_b=88), encoding="utf-8")

    eid_a = entity_id(1, 1)
    eid_b = entity_id(1, 2)
    eid_bad = entity_id(1, 3)
    eid_missing = entity_id(1, 999)

    with McpClient(view_path) as client:
        # Mutate both A and B to generate multiple causal samples.
        act_req = json.dumps({
            "steps": [
                {"ref": "c1", "action": "set_value", "args": ["v1"]},
                {"ref": "c2", "action": "set_value", "args": ["v2"]},
            ]
        })
        is_err, act = client.call_tool("ui.act", {"request": act_req})
        assert not is_err and act["ok"] is True, act

        # Preceding missing template_id & structural_slot_id MUST NOT break exact lookup for A or B.
        is_err, diag_a = client.call_tool("dev.diagnose", {"entity_id": eid_a})
        assert not is_err, diag_a
        assert diag_a["precision"] == "node" and diag_a["span_precision"] == "exact", diag_a
        assert diag_a["span"] == {"file": "form.kova", "line": 42, "col": 6}, diag_a
        for field in ("artifact_sha256", "state_revision", "frame_seq", "digest", "span_precision"):
            assert field in diag_a, f"missing {field}: {diag_a}"

        by_eid = {s["entity_id"]: s for s in diag_a["causal_diagnostics"]["samples"]}
        assert by_eid[eid_a]["span_precision"] == "exact" and by_eid[eid_a]["span"]["line"] == 42, by_eid
        assert by_eid[eid_b]["span_precision"] == "exact" and by_eid[eid_b]["span"]["line"] == 88, by_eid

        # Invalid span & missing target MUST fallback to file-level precision.
        for target in ("", eid_bad, eid_missing):
            is_err, fb = client.call_tool("dev.diagnose", {"entity_id": target} if target else {})
            assert not is_err, fb
            assert fb["precision"] == "file" and fb["span_precision"] == "fallback", (target, fb)
            assert fb["fallback_span"]["file"] == str(view_path), fb

        # Hot refresh: move line_a from 42 -> 105 and edit label_a so refresh dirty includes eid_a.
        view_path.write_text(make_provenance_view(line_a=105, line_b=120, label_a="Alpha Updated"), encoding="utf-8")
        is_err, diff = client.call_tool("dev.refresh", {})
        assert not is_err, diff
        assert len(diff["changed"]) == 1 and diff["changed"][0]["id"] == eid_a, diff

        is_err, hot_diag = client.call_tool("dev.diagnose", {"entity_id": eid_a})
        assert not is_err, hot_diag
        assert hot_diag["precision"] == "node" and hot_diag["span_precision"] == "exact", hot_diag
        assert hot_diag["span"] == {"file": "form.kova", "line": 105, "col": 6}, hot_diag
        dirty_samples = [
            s for s in hot_diag["causal_diagnostics"]["samples"]
            if s["reason"] == "SourceEditRefresh" and s["entity_id"] == eid_a
        ]
        assert len(dirty_samples) == 1 and dirty_samples[0]["span"]["line"] == 105, hot_diag

        is_err, hot_diag_b = client.call_tool("dev.diagnose", {"entity_id": eid_b})
        assert not is_err and hot_diag_b["span"] == {"file": "form.kova", "line": 120, "col": 12}, hot_diag_b

    # Cold start on the updated ViewHIR MUST produce identical provenance to hot refresh.
    with McpClient(view_path) as cold_client:
        is_err, cold_a = cold_client.call_tool("dev.diagnose", {"entity_id": eid_a})
        assert not is_err and cold_a["span"] == hot_diag["span"], (cold_a, hot_diag)
        is_err, cold_b = cold_client.call_tool("dev.diagnose", {"entity_id": eid_b})
        assert not is_err and cold_b["span"] == hot_diag_b["span"], (cold_b, hot_diag_b)


def test_single_parse_per_diagnose_contract() -> None:
    mcp_src = (ROOT / "x/tooling/mcp.kova").read_text(encoding="utf-8")
    # Ensure parse_json_doc is only called once inside build_provenance_index for provenance,
    # and never inside provenance_lookup or causal_diagnostics_json.
    m_build = re.search(r"fn build_provenance_index\b.*?\n\}", mcp_src, re.S)
    assert m_build is not None, "build_provenance_index missing from mcp.kova"
    assert m_build.group(0).count("parse_json_doc(") == 1, m_build.group(0)

    m_lookup = re.search(r"fn provenance_lookup\b.*?\n\}", mcp_src, re.S)
    assert m_lookup is not None and "parse_json_doc(" not in m_lookup.group(0)

    m_causal = re.search(r"fn causal_diagnostics_json\b.*?\n\}", mcp_src, re.S)
    assert m_causal is not None and "parse_json_doc(" not in m_causal.group(0)
    assert "build_provenance_index(" not in m_causal.group(0)


def main() -> int:
    test_single_parse_per_diagnose_contract()
    assert EXE.exists(), f"kova-ui executable not found at {EXE}; run `kova build --release` first"
    with tempfile.TemporaryDirectory(prefix="r6_sim_agent_") as tmpdir:
        tmp = Path(tmpdir)
        test_confirmation_isolation_and_cli_compat(tmp)
        test_expect_masking_consistency(tmp)
        test_indexed_provenance_and_hot_refresh(tmp)
    print("test_r6_sim_agent: all checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
