#!/usr/bin/env python3
"""KOV-625 (UI W2): OS-level targeted resource & process reaper + run-attributed ledger.

Consumes KOV-603 (`launcher.py`) run namespaces & KOV-355 budget ticket semantics:
  - Reaps owned dev-host processes across `client_disconnect`, `parent_exit`, `app_crash`, and `lease_expired`
  - Verifies `(worktree_id, application_run_id, pid, start_time_ns, run_token)` before sending any OS signal
  - NEVER kills by process name (`pkill`/`killall` forbidden); immune to PID-reuse spoofing
  - Never touches sibling worktree instances
  - Appends converged run-attributed resource bill to JSONL ledger (`hard_arbitrary_app_heap_limit_claimed = False`)
"""

from __future__ import annotations

import dataclasses
import json
import os
import pathlib
import shutil
import signal
import time
import urllib.error
import urllib.request
from typing import Any

import launcher

_LOCAL_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}), launcher._NoRedirectHandler())
# Allow 2.0s tolerance for macOS `ps -o lstart=` 1-second resolution vs sub-second `/proc/pid/stat` on Linux.
DEFAULT_START_TIME_TOLERANCE_NS = 5_000_000_000


@dataclasses.dataclass(frozen=True)
class ReapReport:
    trigger: str
    worktree_id: str
    application_run_id: str
    budget_ticket_id: str
    decision: str  # terminated_verified_process | already_exited_converged | skipped_pid_reused | skipped_token_mismatch | skipped_cross_instance | skipped_endpoint_unreachable | skipped_start_time_unverifiable | skipped_self_process
    signaled_pid: int | None
    killed_by_process_name: bool
    lease_converged: bool
    cleaned_temp_dirs: list[str]
    hard_arbitrary_app_heap_limit_claimed: bool = False


def _probe_live_health(port: int) -> dict[str, Any] | None:
    if isinstance(port, bool) or not isinstance(port, int) or port <= 0 or port > 65535:
        return None
    req = urllib.request.Request(f"http://127.0.0.1:{port}/health", method="GET")
    try:
        with _LOCAL_OPENER.open(req, timeout=0.6) as resp:
            if getattr(resp, "status", None) == 200:
                data = json.loads(resp.read().decode("utf-8"))
                if isinstance(data, dict):
                    return data
    except Exception:
        return None
    return None


def verify_manifest_process_ownership(
    manifest: dict[str, Any],
    *,
    expected_worktree_id: str,
    expected_run_id: str,
    start_time_tolerance_ns: int = DEFAULT_START_TIME_TOLERANCE_NS,
) -> tuple[str, int]:
    """Verifies whether `manifest['process']['pid']` is still the exact owned Kova dev-host instance."""
    if not isinstance(manifest, dict):
        return ("skipped_token_mismatch", 0)

    raw_ident = manifest.get("identity")
    raw_proc = manifest.get("process")
    raw_ep = manifest.get("endpoint")
    ident = raw_ident if isinstance(raw_ident, dict) else {}
    proc = raw_proc if isinstance(raw_proc, dict) else {}
    ep = raw_ep if isinstance(raw_ep, dict) else {}

    m_wt = launcher._require_nonempty_str(ident.get("worktree_id"))
    m_run = launcher._require_nonempty_str(ident.get("application_run_id"))
    if not m_wt or not m_run or m_wt != expected_worktree_id or m_run != expected_run_id:
        return ("skipped_cross_instance", 0)

    pid = launcher._require_positive_int(proc.get("pid"))
    expected_start_ns = launcher._require_positive_int(proc.get("start_time_ns"))
    port = launcher._require_positive_int(ep.get("port"))
    expected_token = launcher._require_nonempty_str(proc.get("run_token"))

    if pid <= 0 or not expected_token:
        return ("skipped_token_mismatch", 0)

    if pid == os.getpid():
        return ("skipped_self_process", pid)

    if not launcher.is_pid_alive(pid):
        return ("already_exited_converged", pid)

    # 1. Verify kernel process start_time_ns to defeat PID-reuse spoofing!
    live_start_ns = launcher.get_process_start_time_ns(pid)
    if expected_start_ns <= 0 or live_start_ns is None or live_start_ns <= 0:
        return ("skipped_start_time_unverifiable", pid)
    if abs(live_start_ns - expected_start_ns) > max(0, start_time_tolerance_ns):
        return ("skipped_pid_reused", pid)

    # 2. Require live /health cross-verification of (worktree_id, application_run_id, run_token, pid, start_time_ns)
    health = _probe_live_health(port)
    if health is None:
        return ("skipped_endpoint_unreachable", pid)

    health_pid = launcher._require_positive_int(health.get("pid"))
    health_start_ns = launcher._require_positive_int(health.get("start_time_ns"))
    health_token = launcher._require_nonempty_str(health.get("run_token"))
    health_run_id = launcher._require_nonempty_str(health.get("application_run_id"))
    health_wt_id = launcher._require_nonempty_str(health.get("worktree_id"))

    if (
        health_pid != pid
        or health_token != expected_token
        or health_run_id != expected_run_id
        or health_wt_id != expected_worktree_id
        or health_start_ns <= 0
        or abs(health_start_ns - expected_start_ns) > max(0, start_time_tolerance_ns)
    ):
        return ("skipped_pid_reused", pid)

    return ("owned_verified_alive", pid)


def reap_run_instance(
    run_namespace: launcher.RunNamespace,
    *,
    trigger: str,
    budget_ticket_id: str = "tkt_kov355_default",
    ledger_jsonl_path: str | pathlib.Path | None = None,
    sigterm_timeout_sec: float = 2.0,
    start_time_tolerance_ns: int = DEFAULT_START_TIME_TOLERANCE_NS,
) -> ReapReport:
    """Terminates ONLY the verified owned process for `run_namespace` and cleans ephemeral artifacts."""
    if trigger not in ("client_disconnect", "parent_exit", "app_crash", "lease_expired"):
        raise ValueError(f"unsupported cleanup trigger: {trigger}")

    manifest_path = run_namespace.manifest_path
    signaled_pid: int | None = None
    decision = "already_exited_converged"

    if manifest_path.exists():
        manifest: Any = None
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError, UnicodeDecodeError):
            manifest = None

        if not isinstance(manifest, dict):
            decision = "skipped_token_mismatch"
        else:
            verdict, pid = verify_manifest_process_ownership(
                manifest,
                expected_worktree_id=run_namespace.worktree_id,
                expected_run_id=run_namespace.application_run_id,
                start_time_tolerance_ns=start_time_tolerance_ns,
            )
            if verdict == "skipped_cross_instance":
                return ReapReport(
                    trigger=trigger,
                    worktree_id=run_namespace.worktree_id,
                    application_run_id=run_namespace.application_run_id,
                    budget_ticket_id=budget_ticket_id,
                    decision="skipped_cross_instance",
                    signaled_pid=None,
                    killed_by_process_name=False,
                    lease_converged=False,
                    cleaned_temp_dirs=[],
                )
            if verdict in (
                "skipped_pid_reused",
                "skipped_token_mismatch",
                "skipped_endpoint_unreachable",
                "skipped_start_time_unverifiable",
                "skipped_self_process",
            ):
                decision = verdict
            elif verdict == "owned_verified_alive" and trigger != "client_disconnect":
                if pid == os.getpid():
                    decision = "skipped_self_process"
                else:
                    # Send SIGTERM strictly to the verified PID (NEVER by process name!)
                    try:
                        os.kill(pid, signal.SIGTERM)
                        signaled_pid = pid
                    except ProcessLookupError:
                        pass
                    deadline = time.monotonic() + max(0.1, sigterm_timeout_sec)
                    while time.monotonic() < deadline and launcher.is_pid_alive(pid):
                        time.sleep(0.02)
                    if launcher.is_pid_alive(pid) and pid != os.getpid():
                        # Re-verify start_time_ns right before SIGKILL escalation
                        raw_proc = manifest.get("process")
                        proc_dict = raw_proc if isinstance(raw_proc, dict) else {}
                        expected_start_ns = launcher._require_positive_int(proc_dict.get("start_time_ns"))
                        recheck_start_ns = launcher.get_process_start_time_ns(pid)
                        if (
                            recheck_start_ns is not None
                            and recheck_start_ns > 0
                            and expected_start_ns > 0
                            and abs(recheck_start_ns - expected_start_ns) <= max(0, start_time_tolerance_ns)
                        ):
                            try:
                                os.kill(pid, getattr(signal, "SIGKILL", signal.SIGTERM))
                            except ProcessLookupError:
                                pass
                    decision = "terminated_verified_process"

    cleaned: list[str] = []
    if trigger != "client_disconnect":
        if manifest_path.exists():
            try:
                manifest_path.unlink()
            except OSError:
                pass
        for ephemeral_dir in (run_namespace.tmp_dir, run_namespace.ipc_dir, run_namespace.locks_dir):
            if ephemeral_dir.exists():
                shutil.rmtree(ephemeral_dir, ignore_errors=True)
                cleaned.append(str(ephemeral_dir))

    report = ReapReport(
        trigger=trigger,
        worktree_id=run_namespace.worktree_id,
        application_run_id=run_namespace.application_run_id,
        budget_ticket_id=budget_ticket_id,
        decision=decision,
        signaled_pid=signaled_pid,
        killed_by_process_name=False,
        lease_converged=(trigger != "client_disconnect"),
        cleaned_temp_dirs=cleaned,
        hard_arbitrary_app_heap_limit_claimed=False,
    )

    if ledger_jsonl_path is not None:
        lp = pathlib.Path(ledger_jsonl_path)
        lp.parent.mkdir(parents=True, exist_ok=True)
        entry = {
            "schema": "kova.ui.resource_reap_ledger.v1",
            "trigger": report.trigger,
            "worktree_id": report.worktree_id,
            "application_run_id": report.application_run_id,
            "budget_ticket_id": report.budget_ticket_id,
            "decision": report.decision,
            "signaled_pid": report.signaled_pid,
            "killed_by_process_name": False,
            "lease_converged": report.lease_converged,
            "hard_arbitrary_app_heap_limit_claimed": False,
            "cleaned_temp_dirs": report.cleaned_temp_dirs,
            "timestamp_ns": time.time_ns(),
        }
        with lp.open("a", encoding="utf-8") as f:
            f.write(json.dumps(entry, sort_keys=True) + "\n")

    return report
