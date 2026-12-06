#!/usr/bin/env python3
"""KOV-604 (UIR-01) Harness Verification & Fault Injection Test Suite."""

from __future__ import annotations

import json
import pathlib
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from harness import run_uir01_experiment  # noqa: E402


def main() -> int:
    checks = 0
    # 1. Verify schema and 24-patch corpus
    schema = json.loads((HERE / "timing_schema.v1.json").read_text(encoding="utf-8"))
    assert schema["title"] == "kova.ui.uir01_timing_trace.v1"
    patches = json.loads((HERE / "patches_24.v1.json").read_text(encoding="utf-8"))["patches"]
    assert len(patches) == 24
    pages = {p["page_id"] for p in patches}
    assert pages == {"form_modal", "long_list", "async_search", "hybrid_canvas"}
    checks += 3

    with tempfile.TemporaryDirectory(prefix="kova-ui-uir01-test-") as tmp:
        tmp_path = pathlib.Path(tmp)
        wt = tmp_path / "wt-uir01"
        wt.mkdir()

        # 2. Full 24-patch cold+warm run (48 trials)
        out_ok = tmp_path / "out_ok"
        summary = run_uir01_experiment(tmp_path / "state", wt, out_ok)
        assert summary["total_trials"] == 48
        assert summary["ok_trials"] == 48
        assert summary["failed_trials"] == 0
        assert summary["verdict"] == "inconclusive_pending_macos_appkit_hardware_run"
        assert summary["by_mode"]["cold"]["n"] == 24
        assert summary["by_mode"]["warm"]["n"] == 24
        assert (out_ok / "traces.csv").exists()
        assert (out_ok / "traces.jsonl").exists()
        checks += 8

        # 3. Verify every trace has monotonic t0 <= t1 <= t2 <= t3 <= t4 <= t5 & matched pixel region
        lines = (out_ok / "traces.jsonl").read_text(encoding="utf-8").strip().splitlines()
        assert len(lines) == 48
        for line in lines:
            t = json.loads(line)
            assert t["t0_edit_commit_ns"] <= t["t1_artifact_ready_ns"] <= t["t2_code_applied_ns"]
            assert t["t2_code_applied_ns"] <= t["t3_frame_capture_ready_ns"] <= t["t4_image_encoded_ns"] <= t["t5_client_received_ns"]
            assert t["expected_region_matched"] is True
            assert t["changed_pixel_bbox"] is not None
        checks += 48

        # 4. Fault injection: bumped frame_id with stale texture MUST be caught
        out_fault = tmp_path / "out_fault"
        fault_summary = run_uir01_experiment(
            tmp_path / "state_fault",
            wt,
            out_fault,
            inject_stale_fault_patch="P04_form_modal_open",
        )
        assert fault_summary["failed_trials"] == 2  # cold + warm for P04
        fault_traces = [json.loads(l) for l in (out_fault / "traces.jsonl").read_text(encoding="utf-8").splitlines()]
        p04 = [t for t in fault_traces if t["patch_id"] == "P04_form_modal_open"]
        assert len(p04) == 2
        assert all(t["status"] == "stale_texture_with_new_version" for t in p04)
        checks += 3

    print(
        f"PASS uir01-edit-to-image (KOV-604): 24 patches x 2 modes = 48 trials, "
        f"cold p50={summary['by_mode']['cold']['e2e_p50_ms']}ms, "
        f"warm p50={summary['by_mode']['warm']['e2e_p50_ms']}ms, "
        f"stale-texture fault caught, {checks} checks"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
