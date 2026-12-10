#!/usr/bin/env python3
"""KOV-625 (UI W2): Real multi-subprocess OS reaper & PID-reuse anti-collateral regression."""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import launcher  # noqa: E402
import resource_budget_reaper as reaper  # noqa: E402

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _wait_manifest(path: pathlib.Path, timeout: float = 5.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                pass
        time.sleep(0.02)
    raise TimeoutError(f"manifest not published: {path}")


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_resource_budget_reaper.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing binary: {host_bin}"

    with tempfile.TemporaryDirectory(prefix="kova_kov625_e2e_") as tmp:
        base = pathlib.Path(tmp)
        state_root = base / "state"
        wt_a = base / "wt_alpha"
        wt_b = base / "wt_beta"
        wt_a.mkdir()
        wt_b.mkdir()
        ledger_path = base / "run_resource_ledger.jsonl"

        ns_a = launcher.allocate_run_namespace(state_root, wt_a, "KovaAppA", run_id="run_alpha_01")
        ns_b = launcher.allocate_run_namespace(state_root, wt_b, "KovaAppB", run_id="run_beta_01")

        proc_a = subprocess.Popen(
            [
                str(host_bin),
                "--worktree-id",
                ns_a.worktree_id,
                "--worktree-root",
                ns_a.worktree_root,
                "--app-name",
                "KovaAppA",
                "--run-id",
                ns_a.application_run_id,
                "--profile-dir",
                str(ns_a.profile_dir),
                "--manifest-path",
                str(ns_a.manifest_path),
                "--run-token",
                "tok_alpha_secret",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        proc_b = subprocess.Popen(
            [
                str(host_bin),
                "--worktree-id",
                ns_b.worktree_id,
                "--worktree-root",
                ns_b.worktree_root,
                "--app-name",
                "KovaAppB",
                "--run-id",
                ns_b.application_run_id,
                "--profile-dir",
                str(ns_b.profile_dir),
                "--manifest-path",
                str(ns_b.manifest_path),
                "--run-token",
                "tok_beta_secret",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            man_a = _wait_manifest(ns_a.manifest_path)
            man_b = _wait_manifest(ns_b.manifest_path)

            # 1. Reaping instance A on lease_expired MUST terminate proc_a, clean tmp/ipc/locks,
            #    and leave sibling worktree instance B 100% alive and serving /health!
            rep_a = reaper.reap_run_instance(
                ns_a,
                trigger="lease_expired",
                budget_ticket_id="tkt_kov355_alpha",
                ledger_jsonl_path=ledger_path,
            )
            proc_a.wait(timeout=3.0)
            assert rep_a.decision == "terminated_verified_process"
            assert rep_a.signaled_pid == proc_a.pid
            assert rep_a.killed_by_process_name is False
            assert rep_a.lease_converged is True
            assert rep_a.hard_arbitrary_app_heap_limit_claimed is False
            assert not ns_a.manifest_path.exists()
            assert not ns_a.tmp_dir.exists()

            # Verify sibling instance B is completely unharmed!
            assert proc_b.poll() is None
            with _OPENER.open(
                f"http://127.0.0.1:{man_b['endpoint']['port']}/health", timeout=2.0
            ) as resp:
                hb = json.loads(resp.read().decode("utf-8"))
                assert hb["application_run_id"] == "run_beta_01"

            # 2. PID-reuse spoofing test: write a stale manifest for dead run_gamma pointing to
            #    LIVE proc_b.pid (same binary name `kova_ui_dev_host`!) with an older start_time_ns.
            #    Reaper MUST refuse to signal proc_b (`skipped_pid_reused`) while still converging!
            ns_c = launcher.allocate_run_namespace(state_root, wt_a, "KovaAppA", run_id="run_gamma_stale")
            spoof_manifest = dict(man_a)
            spoof_manifest["identity"] = {
                "worktree_id": ns_c.worktree_id,
                "worktree_root": ns_c.worktree_root,
                "application_run_id": ns_c.application_run_id,
            }
            spoof_manifest["process"] = {
                "pid": proc_b.pid,
                "start_time_ns": max(1, int(man_b["process"]["start_time_ns"]) - 60_000_000_000),
                "run_token": "tok_beta_secret",
            }
            launcher.atomic_write_json(ns_c.manifest_path, spoof_manifest)

            rep_c = reaper.reap_run_instance(
                ns_c,
                trigger="parent_exit",
                budget_ticket_id="tkt_kov355_gamma",
                ledger_jsonl_path=ledger_path,
            )
            assert rep_c.decision == "skipped_pid_reused"
            assert rep_c.signaled_pid is None
            assert rep_c.lease_converged is True
            assert proc_b.poll() is None, "PID-reuse guard failed: innocent process was killed!"

            # 3. Cleanly reap instance B on parent_exit and verify JSONL ledger entries
            rep_b = reaper.reap_run_instance(
                ns_b,
                trigger="parent_exit",
                budget_ticket_id="tkt_kov355_beta",
                ledger_jsonl_path=ledger_path,
            )
            proc_b.wait(timeout=3.0)
            assert rep_b.decision == "terminated_verified_process"

            lines = [json.loads(ln) for ln in ledger_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
            assert len(lines) == 3
            assert [x["application_run_id"] for x in lines] == [
                "run_alpha_01",
                "run_gamma_stale",
                "run_beta_01",
            ]
            assert all(x["hard_arbitrary_app_heap_limit_claimed"] is False for x in lines)
        finally:
            for p in (proc_a, proc_b):
                if p.poll() is None:
                    p.kill()
                    p.wait()

    print("[PASS] kova_resource_budget_reaper_tests (KOV-625)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
