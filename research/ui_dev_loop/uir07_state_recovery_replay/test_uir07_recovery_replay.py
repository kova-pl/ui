#!/usr/bin/env python3
"""Regression test suite for KOV-620 (UIR-07) state recovery & bounded replay experiment."""

from __future__ import annotations

import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from research.ui_dev_loop.uir07_state_recovery_replay.experiment_uir07 import (  # noqa: E402
    OUT_DIR,
    run_uir07_experiment,
)

ALLOWED_VERDICTS = {"采用", "否决", "证据不足", "不支持"}


def main() -> int:
    checks = 0
    doc = run_uir07_experiment(write_files=False)

    assert doc["research_verdict"] in ALLOWED_VERDICTS
    assert doc["environment"]["macos_appkit_status"] == "pending_macos_hardware_run"
    assert len(doc["state_classification"]) >= 6
    checks += 3

    by_arm_scen = {(r["arm"], r["scenario"]): r for r in doc["arm_comparison_runs"]}
    for arm in ("in_place_preserve", "business_checkpoint", "clean_start_replay"):
        assert by_arm_scen[(arm, "S1_form_draft")]["business_state_ok"] is True
        assert by_arm_scen[(arm, "S2_modal_open")]["business_state_ok"] is True
        checks += 2

    # Pixel consistency across all 3 arms for S1/S2
    sha_pres = by_arm_scen[("in_place_preserve", "S1_form_draft")]["pixel_sha256"]
    sha_ckpt = by_arm_scen[("business_checkpoint", "S1_form_draft")]["pixel_sha256"]
    sha_repl = by_arm_scen[("clean_start_replay", "S1_form_draft")]["pixel_sha256"]
    assert sha_pres == sha_ckpt == sha_repl
    checks += 2

    # Expected diff vs full interactive recovery on S3 scroll
    assert by_arm_scen[("business_checkpoint", "S3_selection_focus_scroll")]["expected_state_diff"] == "scroll_and_focus_outside_business_schema"
    assert by_arm_scen[("clean_start_replay", "S3_selection_focus_scroll")]["interactive_state_ok"] is True
    assert by_arm_scen[("clean_start_replay", "S3_selection_focus_scroll")]["agent_reintervention_turns"] == 0
    checks += 3

    edges = {e["scenario"]: e for e in doc["edge_and_safety_runs"]}
    assert edges["S4_async_and_non_idempotent_side_effect"]["duplicate_non_idempotent_effects"] == 0
    assert edges["S4_async_and_non_idempotent_side_effect"]["halted_before_non_idempotent_step"] is True
    assert edges["S5_initializer_cold_start_bug_detection"]["hot_masked_cold_bug"] is True
    assert edges["S5_initializer_cold_start_bug_detection"]["clean_start_caught_bug"] is True
    assert edges["S6_target_missing_no_similar_button_guess"]["refused_similar_button_guess"] is True
    assert edges["S7_native_transient_ime_and_pointer_drag"]["ime_preedit_after_refresh"] == ""
    assert edges["S7_native_transient_ime_and_pointer_drag"]["active_buttons_after_refresh"] == []
    checks += 7

    committed = json.loads((OUT_DIR / "results_uir07.v1.json").read_text(encoding="utf-8"))
    assert committed["schema"] == "kova.ui.uir07_recovery_replay_results.v1"
    checks += 1

    print(f"test_uir07_recovery_replay: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
