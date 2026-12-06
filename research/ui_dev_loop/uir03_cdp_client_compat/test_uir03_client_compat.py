#!/usr/bin/env python3
"""Regression test suite for KOV-611 (UIR-03) real CDP client compatibility trace."""

from __future__ import annotations

import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from research.ui_dev_loop.uir03_cdp_client_compat.probe_clients import OUT_DIR, run_uir03_experiment  # noqa: E402

ALLOWED_VERDICTS = {"采用", "否决", "证据不足", "不支持"}


def main() -> int:
    checks = 0
    wt, mat = run_uir03_experiment(write_files=False)

    # 1. Verify four-state research verdict and honest environment metadata
    assert mat["research_verdict"] in ALLOWED_VERDICTS
    assert wt["environment"]["macos_appkit_status"] == "pending_macos_hardware_run"
    checks += 2

    by_key = {(t["client_id"], t["server_arm"]): t for t in wt["traces"]}

    # 2. Raw CDP wire client succeeds 8/8 on stock server with real pixel change
    raw_stock = by_key[("raw_cdp_wire@1.3-py3.11.2", "stock_n3_n7")]
    assert raw_stock["connectable"] is True
    assert raw_stock["basic_actions_usable"] is True
    assert raw_stock["stages_completed"] == 8
    assert raw_stock["pixel_sha256_before"] != raw_stock["pixel_sha256_after"]
    assert "Chrome" not in raw_stock["discovery_product"]
    checks += 5

    # 3. High-level Agent MCP profile fails on stock at exact first failure Page.enable,
    #    and succeeds 8/8 with thin honest facade while still rejecting Runtime.evaluate!
    agent_stock = by_key[("kova_agent_mcp_profile@1.0.0-py3.11.2", "stock_n3_n7")]
    assert agent_stock["connectable"] is True
    assert agent_stock["basic_actions_usable"] is False
    assert agent_stock["first_failure"]["method"] == "Page.enable"
    assert agent_stock["first_failure"]["error"]["code"] == -32601
    checks += 4

    agent_facade = by_key[("kova_agent_mcp_profile@1.0.0-py3.11.2", "thin_facade")]
    assert agent_facade["stages_completed"] == 8
    assert agent_facade["basic_actions_usable"] is True
    assert agent_facade["pixel_sha256_before"] != agent_facade["pixel_sha256_after"]
    assert agent_facade["first_failure"]["method"] == "Runtime.evaluate"
    assert agent_facade["first_failure"]["expected_explicit_rejection"] is True
    # Object handle creation + release tracked
    kinds = [o["kind"] for o in agent_facade["object_lifetimes"]]
    assert "remote_object" in kinds and "remote_object_released" in kinds
    assert "cdp_session" in kinds and "cdp_session_detached" in kinds
    checks += 7

    # 4. Playwright & Selenium traces record exact first failure without fake JS env
    pw = by_key[("playwright_connect_over_cdp@1.49.0-wire-replay", "thin_facade")]
    assert pw["basic_actions_usable"] is False
    assert pw["first_failure"]["method"] == "Target.setAutoAttach"
    checks += 2

    # 5. Committed JSON artifacts match schema
    committed_wt = json.loads((OUT_DIR / "wire_trace.v1.json").read_text(encoding="utf-8"))
    committed_mat = json.loads((OUT_DIR / "client_matrix.v1.json").read_text(encoding="utf-8"))
    assert committed_wt["schema"] == "kova.ui.uir03_wire_trace.v1"
    assert committed_mat["schema"] == "kova.ui.uir03_client_matrix.v1"
    assert all(c["decision"] in ALLOWED_VERDICTS for c in committed_mat["clients"])
    checks += 3

    print(f"test_uir03_client_compat: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
