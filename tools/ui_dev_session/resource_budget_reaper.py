#!/usr/bin/env python3
"""KOV-625 (UI W2): UI Resource Budget Ledger, Slow-Client Backpressure & Targeted Ownership Reaper.

Consumes KOV-355 (F-08 C-lock ticket envelope semantics) & KOV-603 (UI W1 RunNamespace isolation):
  1. Tracks per-run accounting across windows, readback/textures, cached snapshot frames, concurrent
     encoders, in-flight CDP requests, and evidence disk bytes; rolls up into a global ledger while
     strictly distinguishing enforceable hard buffer/concurrency limits from soft advisory memory hints
     (`hard_arbitrary_app_heap_limit_claimed = False`).
  2. Constrains in-flight requests, cached frames, and encoder concurrency: when budget is tight,
     deterministically queues, degrades observation sampling (`every_nth_frame`), or rejects — while
     NEVER pausing the application's business clock (`business_clock_ticks` continues monotonically).
  3. Reclaims retained client frame/texture slots immediately on slow-client timeout or disconnect.
  4. Reaps owned process / endpoint / window / temp / IPC / lease artifacts on client disconnect,
     parent-process exit, application crash, or lease expiry — verifying `(pid, start_time_ns, run_token)`
     so recycled PIDs or sibling instances are NEVER killed, and NEVER killing by process name.
"""

from __future__ import annotations

import collections
import dataclasses
import os
import pathlib
import shutil
import signal
import threading
import time
from typing import Any, Callable

from tools.ui_dev_session.launcher import (
    RunNamespace,
    get_process_start_time_ns,
    is_pid_alive,
)


@dataclasses.dataclass(frozen=True)
class UiBudgetPolicy:
    max_active_runs: int = 4
    max_windows_per_run: int = 4
    max_in_flight_requests_per_run: int = 8
    max_cached_frames_per_run: int = 2
    max_cached_frame_bytes_per_run: int = 512 * 1024
    max_global_concurrent_encoders: int = 2
    max_evidence_bytes_per_run: int = 32 * 1024 * 1024
    soft_advisory_texture_bytes_per_run: int = 16 * 1024 * 1024


@dataclasses.dataclass
class RunBudgetEntry:
    application_run_id: str
    worktree_id: str
    namespace: RunNamespace
    owner_pid: int
    owner_start_time_ns: int
    run_token: str
    parent_pid: int
    parent_start_time_ns: int
    lease_expires_at_ns: int
    teardown_hook: Callable[[], None] | None = None

    # Enforceable counters
    windows_open: int = 0
    in_flight_requests: int = 0
    cached_frames: collections.deque[tuple[str, int]] = dataclasses.field(default_factory=collections.deque)  # (client_id, bytes)
    active_encoders: int = 0
    evidence_bytes: int = 0

    # Soft advisory counters (never claimed as hard OS heap limits!)
    soft_readback_texture_bytes: int = 0
    soft_advisory_warnings: int = 0

    # Observation degradation vs business clock
    observation_mode: str = "full_rate"  # "full_rate" | "degraded_idle_or_pressure"
    screencast_stride: int = 1
    business_clock_ticks: int = 0
    business_clock_paused: bool = False

    # Audit counters
    evicted_slow_frames: int = 0
    queued_encode_requests: int = 0
    rejected_requests: int = 0
    reaped: bool = False
    reap_reason: str | None = None


class UiResourceBudgetAndReaper:
    """Centralized per-host UI budget ledger, backpressure controller, and ownership-verified reaper."""

    def __init__(self, policy: UiBudgetPolicy | None = None) -> None:
        self.policy = policy or UiBudgetPolicy()
        self._lock = threading.RLock()
        self._runs: dict[str, RunBudgetEntry] = {}
        self._global_active_encoders = 0
        self._encoder_wait_queue: collections.deque[str] = collections.deque()
        self._historical_ledger: list[dict[str, Any]] = []

    def register_run(
        self,
        namespace: RunNamespace,
        *,
        owner_pid: int,
        owner_start_time_ns: int | None = None,
        run_token: str,
        parent_pid: int | None = None,
        parent_start_time_ns: int | None = None,
        lease_ttl_ms: float = 60_000.0,
        teardown_hook: Callable[[], None] | None = None,
    ) -> dict[str, Any]:
        with self._lock:
            active_runs = [r for r in self._runs.values() if not r.reaped]
            if len(active_runs) >= self.policy.max_active_runs:
                return {
                    "admitted": False,
                    "decision": "rejected_max_active_runs",
                    "max_active_runs": self.policy.max_active_runs,
                }
            ppid = parent_pid if parent_pid is not None else os.getppid()
            p_start = parent_start_time_ns if parent_start_time_ns is not None else get_process_start_time_ns(ppid)
            o_start = owner_start_time_ns if owner_start_time_ns is not None else get_process_start_time_ns(owner_pid)
            entry = RunBudgetEntry(
                application_run_id=namespace.application_run_id,
                worktree_id=namespace.worktree_id,
                namespace=namespace,
                owner_pid=owner_pid,
                owner_start_time_ns=o_start,
                run_token=run_token,
                parent_pid=ppid,
                parent_start_time_ns=p_start,
                lease_expires_at_ns=time.time_ns() + int(lease_ttl_ms * 1_000_000),
                teardown_hook=teardown_hook,
            )
            self._runs[namespace.application_run_id] = entry
            return {"admitted": True, "decision": "admitted_full", "application_run_id": namespace.application_run_id}

    def renew_lease(self, run_id: str, lease_ttl_ms: float = 60_000.0) -> bool:
        with self._lock:
            entry = self._runs.get(run_id)
            if entry is None or entry.reaped:
                return False
            entry.lease_expires_at_ns = time.time_ns() + int(lease_ttl_ms * 1_000_000)
            return True

    def advance_business_clock(self, run_id: str, ticks: int = 1) -> int:
        """Advances the application business clock — never paused even when observation is degraded!"""
        with self._lock:
            entry = self._runs[run_id]
            assert entry.business_clock_paused is False
            entry.business_clock_ticks += ticks
            return entry.business_clock_ticks

    def set_idle_or_pressure_degradation(self, run_id: str, degraded: bool, stride: int = 4) -> dict[str, Any]:
        """Throttles observation sampling rate without pausing the business clock."""
        with self._lock:
            entry = self._runs[run_id]
            entry.observation_mode = "degraded_idle_or_pressure" if degraded else "full_rate"
            entry.screencast_stride = max(1, stride) if degraded else 1
            entry.business_clock_paused = False
            return {
                "observation_mode": entry.observation_mode,
                "screencast_stride": entry.screencast_stride,
                "business_clock_paused": entry.business_clock_paused,
                "business_clock_ticks": entry.business_clock_ticks,
            }

    def register_window_and_texture(self, run_id: str, estimated_texture_bytes: int) -> dict[str, Any]:
        with self._lock:
            entry = self._runs[run_id]
            if entry.windows_open >= self.policy.max_windows_per_run:
                entry.rejected_requests += 1
                return {"ok": False, "reason": "HARD_LIMIT_MAX_WINDOWS"}
            entry.windows_open += 1
            entry.soft_readback_texture_bytes += estimated_texture_bytes
            if entry.soft_readback_texture_bytes > self.policy.soft_advisory_texture_bytes_per_run:
                entry.soft_advisory_warnings += 1
                entry.observation_mode = "degraded_idle_or_pressure"
                entry.screencast_stride = max(entry.screencast_stride, 4)
            return {
                "ok": True,
                "windows_open": entry.windows_open,
                "soft_advisory_exceeded": entry.soft_advisory_warnings > 0,
                "hard_arbitrary_app_heap_limit_claimed": False,
            }

    def push_client_frame(self, run_id: str, client_id: str, frame_bytes: int) -> dict[str, Any]:
        """Enforces bounded cached frame count & byte cap per run; evicts oldest unacked frame on slow client."""
        with self._lock:
            entry = self._runs[run_id]
            if frame_bytes > self.policy.max_cached_frame_bytes_per_run:
                entry.rejected_requests += 1
                return {"status": "rejected_frame_too_large"}
            evicted = 0
            while len(entry.cached_frames) >= self.policy.max_cached_frames_per_run or (
                sum(sz for _, sz in entry.cached_frames) + frame_bytes > self.policy.max_cached_frame_bytes_per_run
            ):
                entry.cached_frames.popleft()
                entry.evicted_slow_frames += 1
                evicted += 1
            entry.cached_frames.append((client_id, frame_bytes))
            return {
                "status": "cached_with_eviction" if evicted > 0 else "cached",
                "cached_frame_count": len(entry.cached_frames),
                "cached_frame_bytes": sum(sz for _, sz in entry.cached_frames),
                "evicted_now": evicted,
            }

    def on_client_disconnect(self, run_id: str, client_id: str) -> dict[str, Any]:
        """Immediately frees all retained frames/buffers held for `client_id`."""
        with self._lock:
            entry = self._runs.get(run_id)
            if entry is None:
                return {"reclaimed_frames": 0, "reclaimed_bytes": 0}
            kept: collections.deque[tuple[str, int]] = collections.deque()
            reclaimed_frames = 0
            reclaimed_bytes = 0
            for cid, sz in entry.cached_frames:
                if cid == client_id:
                    reclaimed_frames += 1
                    reclaimed_bytes += sz
                else:
                    kept.append((cid, sz))
            entry.cached_frames = kept
            return {"reclaimed_frames": reclaimed_frames, "reclaimed_bytes": reclaimed_bytes}

    def acquire_encoder_slot(self, run_id: str, *, allow_queue: bool = True) -> dict[str, Any]:
        with self._lock:
            entry = self._runs[run_id]
            if entry.in_flight_requests >= self.policy.max_in_flight_requests_per_run:
                entry.rejected_requests += 1
                return {"decision": "rejected_in_flight_cap"}
            entry.in_flight_requests += 1
            if self._global_active_encoders < self.policy.max_global_concurrent_encoders:
                self._global_active_encoders += 1
                entry.active_encoders += 1
                return {"decision": "admitted_encoder"}
            if allow_queue:
                self._encoder_wait_queue.append(run_id)
                entry.queued_encode_requests += 1
                return {"decision": "queued_encoder", "queue_depth": len(self._encoder_wait_queue)}
            entry.in_flight_requests -= 1
            entry.rejected_requests += 1
            return {"decision": "rejected_encoder_busy"}

    def release_encoder_slot(self, run_id: str) -> str | None:
        with self._lock:
            entry = self._runs.get(run_id)
            if entry is not None:
                entry.active_encoders = max(0, entry.active_encoders - 1)
                entry.in_flight_requests = max(0, entry.in_flight_requests - 1)
            self._global_active_encoders = max(0, self._global_active_encoders - 1)
            while self._encoder_wait_queue:
                next_rid = self._encoder_wait_queue.popleft()
                next_entry = self._runs.get(next_rid)
                if next_entry is not None and not next_entry.reaped:
                    self._global_active_encoders += 1
                    next_entry.active_encoders += 1
                    return next_rid
            return None

    def record_evidence_bytes(self, run_id: str, delta_bytes: int) -> dict[str, Any]:
        with self._lock:
            entry = self._runs[run_id]
            if entry.evidence_bytes + delta_bytes > self.policy.max_evidence_bytes_per_run:
                entry.rejected_requests += 1
                return {"ok": False, "reason": "HARD_LIMIT_EVIDENCE_QUOTA_EXCEEDED"}
            entry.evidence_bytes += delta_bytes
            return {"ok": True, "evidence_bytes": entry.evidence_bytes}

    def reap_run(self, run_id: str, *, reason: str, provided_token: str | None = None) -> dict[str, Any]:
        """Ownership-verified targeted cleanup of a single `run_id` (NEVER kills by name or recycled PID!)."""
        with self._lock:
            entry = self._runs.get(run_id)
            if entry is None:
                return {"status": "unknown_run"}
            if entry.reaped:
                return {"status": "already_reaped", "reason": entry.reap_reason}
            if provided_token is not None and provided_token != entry.run_token:
                return {"status": "refused_token_mismatch"}

            # Verify process ownership before sending any OS signal!
            pid_action = "none"
            pid = entry.owner_pid
            if pid == os.getpid():
                pid_action = "skipped_self_process_used_teardown_hook"
            elif is_pid_alive(pid):
                actual_start = get_process_start_time_ns(pid)
                if abs(actual_start - entry.owner_start_time_ns) <= 1_000_000_000:
                    try:
                        os.kill(pid, signal.SIGTERM)
                        pid_action = "terminated_verified_owned_pid"
                    except ProcessLookupError:
                        pid_action = "already_exited"
                else:
                    pid_action = "refused_pid_reused_by_unrelated_process"
            else:
                pid_action = "already_dead"

            # Reclaim encoders, cached frames, temp/ipc/locks & manifest belonging ONLY to `entry.namespace`
            self._global_active_encoders = max(0, self._global_active_encoders - entry.active_encoders)
            entry.active_encoders = 0
            entry.in_flight_requests = 0
            reclaimed_frames = len(entry.cached_frames)
            entry.cached_frames.clear()
            entry.windows_open = 0
            entry.soft_readback_texture_bytes = 0

            if entry.teardown_hook is not None:
                try:
                    entry.teardown_hook()
                except Exception:
                    pass

            for transient_dir in (entry.namespace.tmp_dir, entry.namespace.ipc_dir, entry.namespace.locks_dir):
                if transient_dir.exists():
                    shutil.rmtree(transient_dir, ignore_errors=True)
            if entry.namespace.manifest_path.exists():
                entry.namespace.manifest_path.unlink()

            entry.reaped = True
            entry.reap_reason = reason
            bill_item = self._serialize_entry(entry)
            bill_item["pid_action"] = pid_action
            bill_item["reclaimed_frames_on_reap"] = reclaimed_frames
            self._historical_ledger.append(bill_item)
            return {"status": "reaped", "reason": reason, "pid_action": pid_action, "reclaimed_frames": reclaimed_frames}

    def sweep_expired_and_orphaned(self, now_ns: int | None = None) -> list[dict[str, Any]]:
        """Scans active runs for expired leases, dead owner PIDs, or exited/recycled parent PIDs."""
        cur_ns = now_ns if now_ns is not None else time.time_ns()
        actions: list[dict[str, Any]] = []
        with self._lock:
            run_ids = [rid for rid, e in self._runs.items() if not e.reaped]
        for rid in run_ids:
            with self._lock:
                e = self._runs[rid]
                lease_expired = cur_ns >= e.lease_expires_at_ns
                parent_dead = not is_pid_alive(e.parent_pid) or (
                    abs(get_process_start_time_ns(e.parent_pid) - e.parent_start_time_ns) > 1_000_000_000
                )
                owner_dead = e.owner_pid != os.getpid() and not is_pid_alive(e.owner_pid)
            if lease_expired:
                actions.append({"run_id": rid, **self.reap_run(rid, reason="lease_expired")})
            elif parent_dead:
                actions.append({"run_id": rid, **self.reap_run(rid, reason="parent_process_exited")})
            elif owner_dead:
                actions.append({"run_id": rid, **self.reap_run(rid, reason="application_crashed")})
        return actions

    def _serialize_entry(self, e: RunBudgetEntry) -> dict[str, Any]:
        return {
            "application_run_id": e.application_run_id,
            "worktree_id": e.worktree_id,
            "reaped": e.reaped,
            "reap_reason": e.reap_reason,
            "enforceable_usage": {
                "windows_open": e.windows_open,
                "in_flight_requests": e.in_flight_requests,
                "cached_frames": len(e.cached_frames),
                "cached_frame_bytes": sum(sz for _, sz in e.cached_frames),
                "active_encoders": e.active_encoders,
                "evidence_bytes": e.evidence_bytes,
            },
            "soft_advisory_usage": {
                "estimated_readback_texture_bytes": e.soft_readback_texture_bytes,
                "soft_advisory_warnings": e.soft_advisory_warnings,
                "hard_arbitrary_app_heap_limit_claimed": False,
            },
            "clock_and_sampling": {
                "observation_mode": e.observation_mode,
                "screencast_stride": e.screencast_stride,
                "business_clock_ticks": e.business_clock_ticks,
                "business_clock_paused": e.business_clock_paused,
            },
            "backpressure_counters": {
                "evicted_slow_frames": e.evicted_slow_frames,
                "queued_encode_requests": e.queued_encode_requests,
                "rejected_requests": e.rejected_requests,
            },
        }

    def export_resource_bill(self) -> dict[str, Any]:
        """Exports run-attributed resource ledger separating hard limits from soft advisory metrics."""
        with self._lock:
            active = [self._serialize_entry(e) for e in self._runs.values() if not e.reaped]
            return {
                "schema": "kova.ui.w2_resource_ledger.v1",
                "hard_arbitrary_app_heap_limit_claimed": False,
                "policy": dataclasses.asdict(self.policy),
                "global_active_encoders": self._global_active_encoders,
                "global_encoder_queue_depth": len(self._encoder_wait_queue),
                "active_runs": active,
                "reaped_history": list(self._historical_ledger),
            }
