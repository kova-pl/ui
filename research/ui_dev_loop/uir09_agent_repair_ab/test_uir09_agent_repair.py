#!/usr/bin/env python3
"""Regression test suite for KOV-622 (UIR-09) paired Agent UI repair task experiment."""

from __future__ import annotations

import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import gi  # type: ignore  # noqa: E402

gi.require_version("Gtk", "3.0")
from gi.repository import Gtk  # type: ignore  # noqa: E402

from research.ui_dev_loop.uir09_agent_repair_ab.experiment_uir09 import (  # noqa: E402
    OUT_DIR,
    _run_single_trial,
)

ALLOWED_VERDICTS = {"采用", "否决", "证据不足", "不支持"}


def main() -> int:
    Gtk.init([])
    checks = 0

    suite = json.loads((OUT_DIR / "tasks_12.v1.json").read_text(encoding="utf-8"))
    committed = json.loads((OUT_DIR / "results_uir09.v1.json").read_text(encoding="utf-8"))

    # 1. Verify pre-registered 12 distinct tasks and 72 total raw runs (no task inflation)
    assert len(suite["tasks"]) == 12
    assert len({t["task_id"] for t in suite["tasks"]}) == 12
    assert committed["research_verdict"] in ALLOWED_VERDICTS
    assert committed["summary"]["independent_tasks_n"] == 12
    assert committed["summary"]["total_trials_run"] == 72
    checks += 5

    # 2. Verify clean sign-off, zero stale misjudgments, and positive paired median reductions + IQR reported
    s = committed["summary"]
    assert s["arm_a_clean_signoff_rate"] == 1.0
    assert s["arm_b_clean_signoff_rate"] == 1.0
    assert s["stale_frame_misjudgments_total"] == 0
    assert s["paired_wall_time_reduction_median_pct"] > 0.0
    assert s["paired_token_reduction_median_pct"] > 40.0
    assert s["arm_b_median_tool_calls"] < s["arm_a_median_tool_calls"]
    assert len(s["paired_wall_time_reduction_iqr_pct"]) == 2
    checks += 7

    # 3. Live smoke re-execution on T09 (hot-pass / cold-fail initializer trap) for both arms
    t09 = [t for t in suite["tasks"] if t["task_id"] == "T09_initializer_cold_seed_bug"][0]
    live_a = _run_single_trial(t09, "arm_a_conservative_restart_manual_nav", 0)
    live_b = _run_single_trial(t09, "arm_b_hybrid_preserve_barrier_bounded_replay", 0)
    assert live_a["clean_signoff_passed"] is True
    assert live_b["clean_signoff_passed"] is True
    assert live_b["tool_calls"] < live_a["tool_calls"]
    assert live_b["resets_or_fallbacks"] >= 2  # caught cold trap + final clean sign-off
    checks += 4

    print(f"test_uir09_agent_repair: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
