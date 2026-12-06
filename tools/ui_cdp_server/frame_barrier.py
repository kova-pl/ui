#!/usr/bin/env python3
"""KOV-617 (UI F2): Code-publish -> Native-frame -> Agent observation barrier.

Guarantees:
  - Explicit lifecycle stages: build_ready -> code_published -> frame_ready -> capture_ready
  - Wait modes:
      * latest: resolves with newest capture_ready snapshot whose code_epoch >= requested epoch
      * exact_build: resolves ONLY for matching build_identity; never spoofs build C as build B,
        returning explicit status 'superseded', 'cancelled', or 'timeout'
  - Rapid-edit coalescing for non-checkpoint builds vs strict checkpoint protection
  - Continuous animation resolution without waiting for global UI idle
  - Image/DOM coherence verification with bounded retry on transient generation skew
  - Bounded snapshot ring buffer (fixed max_ring_size)
"""

from __future__ import annotations

import collections
import dataclasses
import threading
import time
from typing import Any, Callable

from tools.ui_cdp_server.cdp_server import NativeCdpServer


@dataclasses.dataclass
class BuildRecord:
    build_identity: str
    source_revision: str
    code_epoch: int
    is_checkpoint: bool = False
    stage: str = "build_ready"  # build_ready | code_published | frame_ready | capture_ready | superseded | cancelled
    superseded_by: str | None = None
    frame_id: int | None = None
    dom_generation: int | None = None
    capture_sha256: str | None = None
    t_build_ready_ns: int = 0
    t_code_published_ns: int = 0
    t_frame_ready_ns: int = 0
    t_capture_ready_ns: int = 0


class FrameObservationBarrier:
    """Thread-safe observation barrier coordinating builds, native frames, and Agent waits."""

    def __init__(self, max_ring_size: int = 32) -> None:
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._max_ring_size = max(4, max_ring_size)
        self._builds: dict[str, BuildRecord] = {}
        self._ring: collections.deque[dict[str, Any]] = collections.deque(maxlen=self._max_ring_size)
        self._latest_epoch: int = 0
        self._latest_build_identity: str | None = None
        self._latest_capture_ready: BuildRecord | None = None
        self._coalesced_count: int = 0
        self._coherence_retries: int = 0

    def register_build_ready(
        self,
        build_identity: str,
        source_revision: str,
        code_epoch: int,
        is_checkpoint: bool = False,
    ) -> BuildRecord:
        now = time.perf_counter_ns()
        with self._cond:
            # Rapid-edit coalescing: if a newer non-checkpoint build arrives while an older
            # non-checkpoint build is still at build_ready/code_published (not yet frame_ready),
            # mark the older non-checkpoint build superseded so we don't waste frames.
            for prev in self._builds.values():
                if (
                    prev.build_identity != build_identity
                    and prev.code_epoch < code_epoch
                    and not prev.is_checkpoint
                    and prev.stage in ("build_ready", "code_published")
                ):
                    prev.stage = "superseded"
                    prev.superseded_by = build_identity
                    self._coalesced_count += 1

            rec = BuildRecord(
                build_identity=build_identity,
                source_revision=source_revision,
                code_epoch=code_epoch,
                is_checkpoint=is_checkpoint,
                stage="build_ready",
                t_build_ready_ns=now,
            )
            self._builds[build_identity] = rec
            if code_epoch >= self._latest_epoch:
                self._latest_epoch = code_epoch
                self._latest_build_identity = build_identity
            self._cond.notify_all()
            return dataclasses.replace(rec)

    def mark_code_published(self, build_identity: str) -> BuildRecord:
        now = time.perf_counter_ns()
        with self._cond:
            rec = self._builds[build_identity]
            if rec.stage in ("superseded", "cancelled"):
                return dataclasses.replace(rec)
            rec.stage = "code_published"
            rec.t_code_published_ns = now
            self._cond.notify_all()
            return dataclasses.replace(rec)

    def cancel_build(self, build_identity: str) -> BuildRecord:
        with self._cond:
            rec = self._builds[build_identity]
            if rec.stage not in ("capture_ready", "superseded"):
                rec.stage = "cancelled"
            self._cond.notify_all()
            return dataclasses.replace(rec)

    def mark_frame_ready(
        self,
        build_identity: str,
        frame_id: int,
        dom_generation: int,
        capture_sha256: str,
        auto_capture_ready: bool = True,
    ) -> BuildRecord:
        """Signals that a real native frame has rendered for build_identity.

        Notice: continuous animations keep emitting new frame_ids; the barrier resolves
        on the FIRST committed frame_ready for this build without waiting for global idle.
        """
        now = time.perf_counter_ns()
        with self._cond:
            rec = self._builds[build_identity]
            if rec.stage in ("superseded", "cancelled"):
                return dataclasses.replace(rec)
            rec.frame_id = frame_id
            rec.dom_generation = dom_generation
            rec.capture_sha256 = capture_sha256
            rec.t_frame_ready_ns = now
            rec.stage = "capture_ready" if auto_capture_ready else "frame_ready"
            if auto_capture_ready:
                rec.t_capture_ready_ns = time.perf_counter_ns()
                self._latest_capture_ready = rec
                self._ring.append(dataclasses.asdict(rec))
            self._cond.notify_all()
            return dataclasses.replace(rec)

    def wait_for_barrier(
        self,
        wait_mode: str = "latest",
        build_identity: str | None = None,
        min_code_epoch: int | None = None,
        timeout_ms: float = 2000.0,
        coherence_probe: Callable[[BuildRecord], tuple[int, int]] | None = None,
        max_coherence_retries: int = 3,
    ) -> dict[str, Any]:
        """Wait for an observation-ready frame under 'latest' or 'exact_build' semantics.

        If `coherence_probe(rec)` is provided, it returns `(observed_image_frame_id, observed_dom_gen)`;
        if skewed against `(rec.frame_id, rec.dom_generation)`, retries cleanly up to `max_coherence_retries`.
        """
        if wait_mode not in ("latest", "exact_build"):
            return {"status": "error", "error_code": "INVALID_WAIT_MODE", "message": f"unsupported mode {wait_mode}"}
        if wait_mode == "exact_build" and not build_identity:
            return {"status": "error", "error_code": "MISSING_BUILD_IDENTITY", "message": "exact_build requires build_identity"}

        deadline = time.perf_counter() + timeout_ms / 1000.0
        with self._cond:
            while True:
                if wait_mode == "exact_build":
                    rec = self._builds.get(build_identity or "")
                    if rec is not None:
                        if rec.stage == "superseded":
                            return {
                                "status": "superseded",
                                "requested_build_identity": build_identity,
                                "superseded_by_build_identity": rec.superseded_by,
                                "latest_build_identity": self._latest_build_identity,
                            }
                        if rec.stage == "cancelled":
                            return {
                                "status": "cancelled",
                                "requested_build_identity": build_identity,
                            }
                        if rec.stage == "capture_ready":
                            matched = dataclasses.replace(rec)
                            break
                        # If a newer build already reached capture_ready and this non-checkpoint build
                        # never ran, report superseded rather than spoofing the newer build as requested.
                        if (
                            self._latest_capture_ready is not None
                            and self._latest_capture_ready.code_epoch > rec.code_epoch
                            and not rec.is_checkpoint
                        ):
                            rec.stage = "superseded"
                            rec.superseded_by = self._latest_capture_ready.build_identity
                            return {
                                "status": "superseded",
                                "requested_build_identity": build_identity,
                                "superseded_by_build_identity": rec.superseded_by,
                                "latest_build_identity": self._latest_build_identity,
                            }
                else:
                    # latest mode
                    target_epoch = min_code_epoch if min_code_epoch is not None else self._latest_epoch
                    if (
                        self._latest_capture_ready is not None
                        and self._latest_capture_ready.code_epoch >= target_epoch
                    ):
                        matched = dataclasses.replace(self._latest_capture_ready)
                        break

                remaining = deadline - time.perf_counter()
                if remaining <= 0:
                    return {
                        "status": "timeout",
                        "wait_mode": wait_mode,
                        "requested_build_identity": build_identity,
                        "latest_build_identity": self._latest_build_identity,
                    }
                self._cond.wait(timeout=min(remaining, 0.05))

        # Image / DOM coherence verification outside lock
        retries = 0
        if coherence_probe is not None:
            while True:
                img_fid, dom_gen = coherence_probe(matched)
                if img_fid == matched.frame_id and dom_gen == matched.dom_generation:
                    break
                retries += 1
                with self._lock:
                    self._coherence_retries += 1
                if retries > max_coherence_retries:
                    return {
                        "status": "coherence_mismatch",
                        "requested_build_identity": build_identity,
                        "expected": {"frame_id": matched.frame_id, "dom_generation": matched.dom_generation},
                        "observed": {"frame_id": img_fid, "dom_generation": dom_gen},
                        "retries": retries,
                    }
                time.sleep(0.002)

        return {
            "status": "ok",
            "wait_mode": wait_mode,
            "build_identity": matched.build_identity,
            "source_revision": matched.source_revision,
            "code_epoch": matched.code_epoch,
            "frame_id": matched.frame_id,
            "dom_generation": matched.dom_generation,
            "capture_sha256": matched.capture_sha256,
            "is_checkpoint": matched.is_checkpoint,
            "coherence_retries": retries,
            "timings_ns": {
                "build_ready": matched.t_build_ready_ns,
                "code_published": matched.t_code_published_ns,
                "frame_ready": matched.t_frame_ready_ns,
                "capture_ready": matched.t_capture_ready_ns,
            },
        }

    def get_ring_snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "max_ring_size": self._max_ring_size,
                "current_ring_size": len(self._ring),
                "coalesced_count": self._coalesced_count,
                "coherence_retries": self._coherence_retries,
                "latest_build_identity": self._latest_build_identity,
                "latest_epoch": self._latest_epoch,
                "entries": list(self._ring),
            }

    def attach_to_server(self, server: NativeCdpServer) -> None:
        def wait_handler(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            return self.wait_for_barrier(
                wait_mode=str(params.get("waitMode", "latest")),
                build_identity=params.get("buildIdentity"),
                min_code_epoch=int(params["minCodeEpoch"]) if params.get("minCodeEpoch") is not None else None,
                timeout_ms=float(params.get("timeoutMs", 2000.0)),
            )

        def history_handler(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            return self.get_ring_snapshot()

        server.register_handler("KovaDev.waitForFrameBarrier", wait_handler)
        server.register_handler("KovaDev.getBarrierHistory", history_handler)
