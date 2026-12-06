#!/usr/bin/env python3
"""KOV-623 (UIR-10): Programmatic Auditor for Master Adoption ADR, Evidence Links & Honesty Gates."""

from __future__ import annotations

import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
OUT_DIR = pathlib.Path(__file__).resolve().parent
ALLOWED_VERDICTS = {"采用", "否决", "证据不足", "不支持"}


def main() -> int:
    checks = 0
    matrix = json.loads((OUT_DIR / "support_fallback_matrix.v1.json").read_text(encoding="utf-8"))
    gates = json.loads((OUT_DIR / "downstream_handoff_gates.v1.json").read_text(encoding="utf-8"))
    adr_md = (OUT_DIR / "ADR-UIR-10.md").read_text(encoding="utf-8")

    # 1. Verify four-state verdict & strict anti-hype honesty invariants
    assert matrix["overall_research_verdict"] in ALLOWED_VERDICTS
    inv = matrix["honesty_invariants"]
    assert inv["one_ms_compile_claimed_as_end_to_end_ui"] is False
    assert inv["isolated_window_claimed_as_zero_graphics_server"] is False
    assert inv["cdp_subset_claimed_as_full_browser_compatible"] is False
    assert inv["dynamic_function_patching_enabled_by_default"] is False
    assert inv["auto_promoted_backlog_issues_to_ready"] is False
    checks += 6

    # 2. Verify every referenced upstream experiment JSON file exists & parses cleanly
    dims = {d["dimension"]: d for d in matrix["dimensions"]}
    assert len(dims) == 5
    for dim in matrix["dimensions"]:
        assert dim["verdict"] in ALLOWED_VERDICTS
        for rel_path in dim["evidence_refs"]:
            p = REPO_ROOT / rel_path
            assert p.is_file(), f"Missing referenced evidence file: {rel_path}"
            parsed = json.loads(p.read_text(encoding="utf-8"))
            assert isinstance(parsed, dict)
            checks += 1
        for rej in dim["unverified_or_rejected"]:
            assert rej["verdict"] in ALLOWED_VERDICTS
            assert len(rej["re_eval_condition"]) > 5
            checks += 1

    # 3. Verify explicit UIR-05 absence gate & downstream handoffs for KOV-624 / KOV-625 / KOV-629
    assert gates["backlog_schedule_preserved"] is True
    target_ids = {t["issue_id"] for t in gates["downstream_targets"]}
    assert target_ids == {"KOV-624", "KOV-625", "KOV-629"}
    f5_gate = [t for t in gates["downstream_targets"] if t["issue_id"] == "KOV-624"][0]
    assert any("KOV-630" in h and "UIR-05" in h for h in f5_gate["hard_prohibitions"])
    checks += 4

    # 4. Verify ADR markdown covers all critical anti-misrepresentation clauses
    for required_term in ("window_server_required", "full_browser_compatible: false", "UIR-05", "KOV-624", "KOV-629"):
        assert required_term in adr_md, f"Missing {required_term} in ADR-UIR-10.md"
        checks += 1

    print(f"verify_uir10_adr: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
