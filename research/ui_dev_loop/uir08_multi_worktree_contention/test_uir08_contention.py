#!/usr/bin/env python3
"""Regression test suite for KOV-621 (UIR-08) multi-worktree isolation & contention experiment."""

from __future__ import annotations

import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from research.ui_dev_loop.uir08_multi_worktree_contention.experiment_uir08 import (  # noqa: E402
    OUT_DIR,
    run_uir08_experiment,
)

ALLOWED_VERDICTS = {"采用", "否决", "证据不足", "不支持"}


def main() -> int:
    checks = 0
    doc = run_uir08_experiment(write_files=False)

    assert doc["research_verdict"] in ALLOWED_VERDICTS
    assert doc["environment"]["macos_appkit_status"] == "pending_macos_hardware_run"
    assert len(doc["resource_isolation_table"]) == 6
    checks += 3

    levels = {c["concurrency"]: c for c in doc["scaling_curve"]}
    assert set(levels.keys()) == {1, 2, 4}
    for n, row in levels.items():
        assert row["cross_worktree_contamination_count"] == 0, f"Contamination at N={n}"
        fg = row["foreground_invariants"]
        assert fg["pointer_drift_px"] == 0, f"Pointer drifted at N={n}"
        assert fg["clipboard_intact"] is True
        assert fg["human_entry_intact"] is True
        checks += 4

    for f in doc["fault_injections"]:
        assert f["passed"] is True, f"Fault injection failed: {f}"
        checks += 1

    committed = json.loads((OUT_DIR / "results_uir08.v1.json").read_text(encoding="utf-8"))
    assert committed["schema"] == "kova.ui.uir08_multi_worktree_contention.v1"
    checks += 1

    print(f"test_uir08_contention: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
