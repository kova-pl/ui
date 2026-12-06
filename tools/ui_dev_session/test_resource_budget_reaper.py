#!/usr/bin/env python3
"""KOV-625 (UI W2): Stress & Fault Regression Suite for UI Resource Budget, Backpressure & Reaper."""

from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import tempfile
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.launcher import allocate_run_namespace, atomic_write_json  # noqa: E402
from tools.ui_dev_session.resource_budget_reaper import (  # noqa: E402
    UiBudgetPolicy,
    UiResourceBudgetAndReaper,
)


def main() -> int:
    checks = 0
    policy = UiBudgetPolicy(
        max_active_runs=2,
        max_windows_per_run=2,
        max_in_flight_requests_per_run=3,
        max_cached_frames_per_run=2,
        max_cached_frame_bytes_per_run=4096,
        max_global_concurrent_encoders=1,
        max_evidence_bytes_per_run=8192,
        soft_advisory_texture_bytes_per_run=1024,
    )
    mgr = UiResourceBudgetAndReaper(policy)

    with tempfile.TemporaryDirectory() as tmp:
        state_root = pathlib.Path(tmp) / "state"
        wt_a = pathlib.Path(tmp) / "wt_a"
        wt_b = pathlib.Path(tmp) / "wt_b"
        wt_c = pathlib.Path(tmp) / "wt_c"
        for p in (wt_a, wt_b, wt_c):
            p.mkdir(parents=True)

        # Spawn a real owned background helper process for run_a so we test REAL SIGTERM reaping!
        child_proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"])
        try:
            ns_a = allocate_run_namespace(state_root, wt_a, "kova_w2", run_id="run_w2_a")
            ns_b = allocate_run_namespace(state_root, wt_b, "kova_w2", run_id="run_w2_b")
            ns_c = allocate_run_namespace(state_root, wt_c, "kova_w2", run_id="run_w2_c")
            atomic_write_json(ns_a.manifest_path, {"run_id": "run_w2_a"})
            atomic_write_json(ns_b.manifest_path, {"run_id": "run_w2_b"})

            # 1. Admission up to max_active_runs=2 succeeds; 3rd run explicitly rejected
            adm_a = mgr.register_run(ns_a, owner_pid=child_proc.pid, run_token="tok_a", lease_ttl_ms=5000.0)
            adm_b = mgr.register_run(ns_b, owner_pid=os.getpid(), run_token="tok_b", lease_ttl_ms=60000.0)
            adm_c = mgr.register_run(ns_c, owner_pid=os.getpid(), run_token="tok_c", lease_ttl_ms=60000.0)
            assert adm_a["admitted"] is True and adm_b["admitted"] is True
            assert adm_c["admitted"] is False and adm_c["decision"] == "rejected_max_active_runs"
            checks += 3

            # 2. Hard window cap vs soft advisory texture budget (never claiming arbitrary app heap limit!)
            w1 = mgr.register_window_and_texture("run_w2_b", estimated_texture_bytes=600)
            w2 = mgr.register_window_and_texture("run_w2_b", estimated_texture_bytes=700)  # exceeds soft 1024 -> degrades stride
            w3 = mgr.register_window_and_texture("run_w2_b", estimated_texture_bytes=100)  # exceeds hard max_windows=2
            assert w1["ok"] is True and w1["soft_advisory_exceeded"] is False
            assert w2["ok"] is True and w2["soft_advisory_exceeded"] is True
            assert w2["hard_arbitrary_app_heap_limit_claimed"] is False
            assert w3["ok"] is False and w3["reason"] == "HARD_LIMIT_MAX_WINDOWS"
            checks += 5

            # 3. Idle / budget degradation NEVER pauses business clock!
            mgr.set_idle_or_pressure_degradation("run_w2_b", degraded=True, stride=6)
            t1 = mgr.advance_business_clock("run_w2_b", ticks=5)
            t2 = mgr.advance_business_clock("run_w2_b", ticks=7)
            bill_mid = mgr.export_resource_bill()
            b_entry = [r for r in bill_mid["active_runs"] if r["application_run_id"] == "run_w2_b"][0]
            assert t1 == 5 and t2 == 12
            assert b_entry["clock_and_sampling"]["business_clock_paused"] is False
            assert b_entry["clock_and_sampling"]["screencast_stride"] == 6
            checks += 4

            # 4. Slow client frame retention is strictly bounded (max_cached_frames=2), and disconnect reclaims all!
            mgr.push_client_frame("run_w2_b", "slow_cli_1", 1500)
            mgr.push_client_frame("run_w2_b", "slow_cli_1", 1500)
            f3 = mgr.push_client_frame("run_w2_b", "slow_cli_1", 1500)
            assert f3["status"] == "cached_with_eviction"
            assert f3["cached_frame_count"] == 2
            disc = mgr.on_client_disconnect("run_w2_b", "slow_cli_1")
            assert disc["reclaimed_frames"] == 2 and disc["reclaimed_bytes"] == 3000
            checks += 4

            # 5. Encoder concurrency cap queues 2nd run and hands off cleanly upon release; evidence quota enforced
            e1 = mgr.acquire_encoder_slot("run_w2_a")
            e2 = mgr.acquire_encoder_slot("run_w2_b", allow_queue=True)
            assert e1["decision"] == "admitted_encoder"
            assert e2["decision"] == "queued_encoder"
            promoted = mgr.release_encoder_slot("run_w2_a")
            assert promoted == "run_w2_b"
            mgr.release_encoder_slot("run_w2_b")
            assert mgr.record_evidence_bytes("run_w2_b", 4096)["ok"] is True
            assert mgr.record_evidence_bytes("run_w2_b", 5000)["ok"] is False
            checks += 5

            # 6. Recycled-PID spoof protection: create run_spoof pointing at our own parent PID with wrong start_time_ns!
            #    First reap `run_w2_a` via verified owned child PID (confirming run_w2_b stays 100% untouched!)
            reap_a = mgr.reap_run("run_w2_a", reason="client_disconnect")
            child_proc.wait(timeout=3.0)
            assert reap_a["status"] == "reaped"
            assert reap_a["pid_action"] == "terminated_verified_owned_pid"
            assert not ns_a.manifest_path.exists()
            assert not ns_a.tmp_dir.exists()
            # Sibling `run_w2_b` manifest & tmp_dir are completely untouched!
            assert ns_b.manifest_path.exists() and ns_b.tmp_dir.exists()
            checks += 5

            # Now test PID-reuse spoof guard on a third run `run_w2_c` pointing to `os.getppid()` with forged start_time_ns=123
            adm_c2 = mgr.register_run(
                ns_c,
                owner_pid=os.getppid(),
                owner_start_time_ns=123,  # forged historical start time -> simulates recycled PID!
                run_token="tok_c",
                lease_ttl_ms=1.0,
            )
            assert adm_c2["admitted"] is True
            time.sleep(0.01)
            swept = mgr.sweep_expired_and_orphaned()
            assert len(swept) == 1 and swept[0]["run_id"] == "run_w2_c"
            assert swept[0]["pid_action"] == "refused_pid_reused_by_unrelated_process"
            # Verify parent process is still alive (not killed by recycled-PID spoof!)
            assert os.kill(os.getppid(), 0) is None
            checks += 4

            # 7. Final resource bill attributes every metric to run_id and keeps hard_arbitrary_app_heap_limit_claimed=False
            final_bill = mgr.export_resource_bill()
            assert final_bill["hard_arbitrary_app_heap_limit_claimed"] is False
            assert len(final_bill["active_runs"]) == 1
            assert final_bill["active_runs"][0]["application_run_id"] == "run_w2_b"
            assert len(final_bill["reaped_history"]) == 2
            checks += 4

            print(f"test_resource_budget_reaper: {checks} checks PASS")
            return 0
        finally:
            if child_proc.poll() is None:
                child_proc.kill()
                child_proc.wait(timeout=2.0)


if __name__ == "__main__":
    raise SystemExit(main())
