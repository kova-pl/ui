#!/usr/bin/env python3
"""KOV-625 (UI W2): Real multi-subprocess OS reaper & PID-reuse anti-collateral regression."""

from __future__ import annotations

import json
import os
import pathlib
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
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


def _unused_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def run_ownership_hardening_tests() -> None:
    """Tests PID reuse, unreachable /health, start-time read failure, self-PID, and cross-instance guards."""
    with tempfile.TemporaryDirectory(prefix="kova_reaper_hardening_") as tmp:
        base = pathlib.Path(tmp)
        state_root = base / "state"
        wt_a = base / "wt_alpha"
        wt_b = base / "wt_beta"
        wt_a.mkdir()
        wt_b.mkdir()

        # Spawn an innocent live subprocess that does NOT serve /health
        innocent = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(30)"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            innocent_start_ns = launcher.get_process_start_time_ns(innocent.pid)
            assert innocent_start_ns is not None and innocent_start_ns > 0

            # A. Unreachable /health MUST NOT be treated as owned even when PID & start_time_ns match
            ns_unreach = launcher.allocate_run_namespace(
                state_root, wt_a, "Kova.App Space", run_id="run_unreach_01"
            )
            closed_port = _unused_loopback_port()
            unreach_manifest = {
                "identity": {
                    "worktree_id": ns_unreach.worktree_id,
                    "worktree_root": ns_unreach.worktree_root,
                    "application_run_id": ns_unreach.application_run_id,
                },
                "process": {
                    "pid": innocent.pid,
                    "start_time_ns": innocent_start_ns,
                    "run_token": "tok_unreach_secret",
                },
                "endpoint": {
                    "host": "127.0.0.1",
                    "port": closed_port,
                    "http_discovery_url": f"http://127.0.0.1:{closed_port}",
                },
            }
            launcher.atomic_write_json(ns_unreach.manifest_path, unreach_manifest)
            rep_unreach = reaper.reap_run_instance(ns_unreach, trigger="parent_exit")
            assert rep_unreach.decision == "skipped_endpoint_unreachable"
            assert rep_unreach.signaled_pid is None
            assert rep_unreach.lease_converged is True
            assert innocent.poll() is None, "innocent process must not be killed when /health is unreachable"

            # B. PID reuse with mismatched /health token/worktree even when start_time_ns matches
            ns_reused = launcher.allocate_run_namespace(
                state_root, wt_a, "Kova.App Space", run_id="run_reused_health_01"
            )
            fake_health_manifest = {
                "identity": {
                    "worktree_id": launcher.compute_worktree_id(wt_b),
                    "worktree_root": str(wt_b),
                    "application_run_id": "run_other_owner",
                    "targets": [],
                },
                "host": {"product": "KovaUI/0.4.3-dev", "protocol_version": "1.3"},
                "endpoint": {"host": "127.0.0.1", "port": 0, "ws_browser_url": ""},
                "process": {
                    "pid": innocent.pid,
                    "start_time_ns": innocent_start_ns,
                    "run_token": "tok_other_owner",
                },
            }
            srv = launcher._BoundDiscoveryServer(fake_health_manifest)
            srv_port = int(srv.server_address[1])
            fake_health_manifest["endpoint"]["port"] = srv_port
            srv_thread = threading.Thread(target=srv.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
            srv_thread.start()
            try:
                reused_manifest = {
                    "identity": {
                        "worktree_id": ns_reused.worktree_id,
                        "worktree_root": ns_reused.worktree_root,
                        "application_run_id": ns_reused.application_run_id,
                    },
                    "process": {
                        "pid": innocent.pid,
                        "start_time_ns": innocent_start_ns,
                        "run_token": "tok_expected_owner",
                    },
                    "endpoint": {
                        "host": "127.0.0.1",
                        "port": srv_port,
                        "http_discovery_url": f"http://127.0.0.1:{srv_port}",
                    },
                }
                launcher.atomic_write_json(ns_reused.manifest_path, reused_manifest)
                rep_reused = reaper.reap_run_instance(ns_reused, trigger="lease_expired")
                assert rep_reused.decision == "skipped_pid_reused"
                assert rep_reused.signaled_pid is None
                assert rep_reused.lease_converged is True
                assert innocent.poll() is None, "innocent process must not be killed on /health identity mismatch"
            finally:
                srv.shutdown()
                srv.server_close()
                srv_thread.join(timeout=2.0)

            # C. Start-time read failure returns unverifiable and never signals
            ns_st_fail = launcher.allocate_run_namespace(
                state_root, wt_a, "Kova.App Space", run_id="run_start_fail_01"
            )
            st_fail_manifest = {
                "identity": {
                    "worktree_id": ns_st_fail.worktree_id,
                    "worktree_root": ns_st_fail.worktree_root,
                    "application_run_id": ns_st_fail.application_run_id,
                },
                "process": {
                    "pid": innocent.pid,
                    "start_time_ns": innocent_start_ns,
                    "run_token": "tok_start_fail",
                },
                "endpoint": {
                    "host": "127.0.0.1",
                    "port": closed_port,
                },
            }
            launcher.atomic_write_json(ns_st_fail.manifest_path, st_fail_manifest)
            with mock.patch.object(launcher, "get_process_start_time_ns", return_value=None):
                verdict, vpid = reaper.verify_manifest_process_ownership(
                    st_fail_manifest,
                    expected_worktree_id=ns_st_fail.worktree_id,
                    expected_run_id=ns_st_fail.application_run_id,
                )
                assert verdict == "skipped_start_time_unverifiable"
                assert vpid == innocent.pid
                rep_st_fail = reaper.reap_run_instance(ns_st_fail, trigger="app_crash")
                assert rep_st_fail.decision == "skipped_start_time_unverifiable"
                assert rep_st_fail.signaled_pid is None
                assert innocent.poll() is None

            # D. Self-PID manifest MUST be refused before sending any signal
            self_inst = launcher.launch_isolated_instance(
                state_root=state_root,
                worktree_root=wt_a,
                app_name="Self.Pid App",
            )
            try:
                assert int(self_inst.manifest["process"]["pid"]) == os.getpid()
                with mock.patch.object(os, "kill", side_effect=AssertionError("os.kill must not be called on self PID")):
                    rep_self = reaper.reap_run_instance(self_inst.namespace, trigger="lease_expired")
                    assert rep_self.decision == "skipped_self_process"
                    assert rep_self.signaled_pid is None

                # Defense-in-depth: even if ownership check were bypassed, reap_run_instance refuses os.getpid()
                launcher.atomic_write_json(self_inst.namespace.manifest_path, self_inst.manifest)
                with (
                    mock.patch.object(
                        reaper,
                        "verify_manifest_process_ownership",
                        return_value=("owned_verified_alive", os.getpid()),
                    ),
                    mock.patch.object(os, "kill", side_effect=AssertionError("os.kill must not be called on self PID")),
                ):
                    rep_self_guard = reaper.reap_run_instance(self_inst.namespace, trigger="parent_exit")
                    assert rep_self_guard.decision == "skipped_self_process"
                    assert rep_self_guard.signaled_pid is None
            finally:
                self_inst.stop()

            # E. Cross-instance manifest leaves sibling worktree untouched
            ns_cross = launcher.allocate_run_namespace(state_root, wt_a, "KovaAppA", run_id="run_cross_01")
            cross_manifest = {
                "identity": {
                    "worktree_id": launcher.compute_worktree_id(wt_b),
                    "worktree_root": str(wt_b),
                    "application_run_id": "run_sibling_01",
                },
                "process": {
                    "pid": innocent.pid,
                    "start_time_ns": innocent_start_ns,
                    "run_token": "tok_sibling",
                },
                "endpoint": {"host": "127.0.0.1", "port": closed_port},
            }
            launcher.atomic_write_json(ns_cross.manifest_path, cross_manifest)
            rep_cross = reaper.reap_run_instance(ns_cross, trigger="lease_expired")
            assert rep_cross.decision == "skipped_cross_instance"
            assert rep_cross.signaled_pid is None
            assert rep_cross.lease_converged is False
            assert ns_cross.manifest_path.exists()
            assert innocent.poll() is None

            # F. Null run_token in manifest & /health MUST NOT coerce to "None" and signal
            ns_null_tok = launcher.allocate_run_namespace(state_root, wt_a, "KovaAppA", run_id="run_null_tok_01")
            null_health_manifest = {
                "identity": {
                    "worktree_id": ns_null_tok.worktree_id,
                    "worktree_root": ns_null_tok.worktree_root,
                    "application_run_id": ns_null_tok.application_run_id,
                    "targets": [],
                },
                "host": {"product": "KovaUI/0.4.3-dev", "protocol_version": "1.3"},
                "endpoint": {"host": "127.0.0.1", "port": 0, "ws_browser_url": ""},
                "process": {
                    "pid": innocent.pid,
                    "start_time_ns": innocent_start_ns,
                    "run_token": None,
                },
            }
            srv_null = launcher._BoundDiscoveryServer(null_health_manifest)
            srv_null_port = int(srv_null.server_address[1])
            null_health_manifest["endpoint"]["port"] = srv_null_port
            srv_null_thread = threading.Thread(
                target=srv_null.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True
            )
            srv_null_thread.start()
            try:
                launcher.atomic_write_json(ns_null_tok.manifest_path, null_health_manifest)
                rep_null_tok = reaper.reap_run_instance(ns_null_tok, trigger="lease_expired")
                assert rep_null_tok.decision == "skipped_token_mismatch"
                assert rep_null_tok.signaled_pid is None
                assert innocent.poll() is None, "null run_token must never bypass token check"

                # G. Valid manifest run_token vs /health returning null run_token -> skipped_pid_reused
                ns_health_null = launcher.allocate_run_namespace(
                    state_root, wt_a, "KovaAppA", run_id="run_null_tok_01"
                )
                valid_manifest_null_health = {
                    "identity": {
                        "worktree_id": ns_health_null.worktree_id,
                        "worktree_root": ns_health_null.worktree_root,
                        "application_run_id": ns_health_null.application_run_id,
                    },
                    "process": {
                        "pid": innocent.pid,
                        "start_time_ns": innocent_start_ns,
                        "run_token": "tok_real_secret",
                    },
                    "endpoint": {"host": "127.0.0.1", "port": srv_null_port},
                }
                launcher.atomic_write_json(ns_health_null.manifest_path, valid_manifest_null_health)
                rep_health_null = reaper.reap_run_instance(ns_health_null, trigger="lease_expired")
                assert rep_health_null.decision == "skipped_pid_reused"
                assert rep_health_null.signaled_pid is None
                assert innocent.poll() is None
            finally:
                srv_null.shutdown()
                srv_null.server_close()
                srv_null_thread.join(timeout=2.0)

            # H. Boolean pid / start_time_ns in JSON must be rejected (never treated as PID 1)
            ns_bool = launcher.allocate_run_namespace(state_root, wt_a, "KovaAppA", run_id="run_bool_pid_01")
            bool_pid_manifest = {
                "identity": {
                    "worktree_id": ns_bool.worktree_id,
                    "worktree_root": ns_bool.worktree_root,
                    "application_run_id": ns_bool.application_run_id,
                },
                "process": {
                    "pid": True,
                    "start_time_ns": innocent_start_ns,
                    "run_token": "tok_bool_test",
                },
                "endpoint": {"host": "127.0.0.1", "port": closed_port},
            }
            launcher.atomic_write_json(ns_bool.manifest_path, bool_pid_manifest)
            with mock.patch.object(os, "kill", side_effect=AssertionError("os.kill must not be called for bool pid")):
                rep_bool = reaper.reap_run_instance(ns_bool, trigger="parent_exit")
                assert rep_bool.decision == "skipped_token_mismatch"
                assert rep_bool.signaled_pid is None

            # I. Corrupt JSON and non-dict JSON manifests do not raise uncaught exceptions and still converge
            for idx, bad_payload in enumerate(("{corrupt json", "[]\n", "null\n", '"string"\n')):
                ns_bad = launcher.allocate_run_namespace(
                    state_root, wt_a, "KovaAppA", run_id=f"run_corrupt_{idx}"
                )
                ns_bad.manifest_path.write_text(bad_payload, encoding="utf-8")
                with mock.patch.object(os, "kill", side_effect=AssertionError("os.kill must not be called on corrupt manifest")):
                    rep_bad = reaper.reap_run_instance(ns_bad, trigger="lease_expired")
                    assert rep_bad.decision == "skipped_token_mismatch"
                    assert rep_bad.signaled_pid is None
                    assert rep_bad.lease_converged is True
                    assert not ns_bad.manifest_path.exists()
                    assert not ns_bad.tmp_dir.exists()
        finally:
            if innocent.poll() is None:
                innocent.kill()
                innocent.wait()


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_resource_budget_reaper.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing binary: {host_bin}"

    run_ownership_hardening_tests()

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


class TestResourceBudgetReaperHardening(unittest.TestCase):
    def test_ownership_hardening_guards(self) -> None:
        run_ownership_hardening_tests()


if __name__ == "__main__":
    raise SystemExit(main())
