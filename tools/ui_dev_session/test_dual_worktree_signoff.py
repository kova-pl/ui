#!/usr/bin/env python3
"""KOV-629 (UI W6): End-to-End Dual-Worktree, Foreground Non-Interference & Cold-Start Sign-Off Test."""

from __future__ import annotations

import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import dual_worktree_signoff as w6  # noqa: E402


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_dual_worktree_signoff.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing binary: {host_bin}"

    # 1. Verify negative gate guards (reject single-worktree / insufficient-sample / resource-leak sign-offs)
    assert (
        w6.evaluate_w6_signoff_gate(
            w6.SignoffGateInputs(
                worktrees_verified=1,
                total_paired_samples=6,
                clean_cold_start_both_passed=True,
            )
        )
        == "RejectedInsufficientSamples"
    )
    assert (
        w6.evaluate_w6_signoff_gate(
            w6.SignoffGateInputs(
                worktrees_verified=2,
                total_paired_samples=2,
                clean_cold_start_both_passed=True,
            )
        )
        == "RejectedInsufficientSamples"
    )
    assert (
        w6.evaluate_w6_signoff_gate(
            w6.SignoffGateInputs(
                worktrees_verified=2,
                total_paired_samples=5,
                clean_cold_start_both_passed=True,
                dangling_listeners_or_manifests=1,
            )
        )
        == "RejectedResourceLeak"
    )

    # 2. Execute full live dual-worktree sign-off across real `kova_ui_dev_host` subprocesses
    with tempfile.TemporaryDirectory(prefix="kova_kov629_w6_") as tmp:
        report = w6.run_dual_worktree_signoff(host_bin, pathlib.Path(tmp))

    assert report["schema"] == "kova.ui.w6_dual_worktree_signoff_report.v1"
    for cond_name, passed in report["conditions"].items():
        assert passed is True, f"W6 condition failed: {cond_name} -> {report}"

    assert report["signed_off"] is True, f"W6 signoff failed: {report}"
    assert report["gate_verdict"] == "SignedOffNativeHostBaseline"
    assert report["cross_worktree_contaminations"] == 0
    assert report["wrong_build_screenshots"] == 0
    assert report["foreground_non_interference"]["pointer_drift_px"] == 0
    assert report["foreground_non_interference"]["clipboard_intact"] is True
    assert report["foreground_non_interference"]["typing_intact"] is True
    assert report["foreground_non_interference"]["host_focus_steal_events"] == 0
    assert report["metrics"]["stage_samples"] >= 4
    assert report["metrics"]["visual_diff_alpha_v1_vs_v3_pixels"] > 0
    assert report["capability_matrix"]["full_browser_compatible"] is False
    assert report["capability_matrix"]["runtime_evaluate_js"] == "unsupported"

    print(
        f"[PASS] kova_dual_worktree_signoff_tests (KOV-629): backend={report['environment']['backend']} "
        f"p50={report['metrics']['stage_p50_ms']}ms diff_px={report['metrics']['visual_diff_alpha_v1_vs_v3_pixels']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
