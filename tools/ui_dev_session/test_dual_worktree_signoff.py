#!/usr/bin/env python3
"""KOV-629 (UI W6): End-to-End Dual-Worktree & Clean Cold-Start Sign-Off Regression Test."""

from __future__ import annotations

import json
import pathlib
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.dual_worktree_signoff import run_dual_worktree_signoff  # noqa: E402


def main() -> int:
    checks = 0
    with tempfile.TemporaryDirectory() as tmp:
        report = run_dual_worktree_signoff(pathlib.Path(tmp))

    assert report["signed_off"] is True, f"W6 sign-off failed: {json.dumps(report, indent=2)}"
    checks += 1

    for cond_name, passed in report["conditions"].items():
        assert passed is True, f"Condition failed: {cond_name}"
        checks += 1

    fg = report["foreground_non_interference"]
    assert fg["pointer_drift_px"] == 0
    assert fg["clipboard_intact"] is True
    assert fg["typing_intact"] is True
    assert report["cross_worktree_contaminations"] == 0
    assert report["wrong_build_screenshots"] == 0
    checks += 5

    assert report["metrics"]["stage_samples"] >= 4  # never sign off on a single fastest sample
    assert report["metrics"]["visual_diff_alpha_v1_vs_v3_pixels"] > 0
    assert report["capability_matrix"]["linux_gtk3_x11"] == "signed_off_v1"
    assert report["capability_matrix"]["macos_appkit"] == "pending_macos_hardware_run"
    assert report["capability_matrix"]["runtime_evaluate_js"] == "unsupported"
    checks += 5

    print(f"test_dual_worktree_signoff: {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
