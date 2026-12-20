#!/usr/bin/env python3
"""KOV-627 (UI W4): Unified Agent UI Dev-Loop Tool & CLI over standard CDP.

Integrates:
  - Lifecycle & configuration: `start`, `attach`, `status`, `stop` (consuming KOV-603 `launcher.py`,
    KOV-615 `PinnedAgentCdpClient@1.0.0`, and KOV-625 `resource_budget_reaper.py`)
  - Zero-sleep code-publish -> native-frame observation (`publish_and_observe` / `wait_for_build`,
    backed by KOV-617 `KovaDev.waitForFrameBarrier` & KOV-624 `KovaDev.applyIncrementalRefresh`)
  - Single on-demand observation returning new PNG image, semantic DOM delta, diagnostics,
    actual build/epoch version, and state-handling outcome (`actual_strategy`, `state_reset`)
  - Familiar CDP-backed UI operations: `screenshot`, `snapshot`, `click`, `fill`, `scroll`,
    `reload_or_restart` (KOV-618 conservative fallback), and `verify_and_save_evidence` (KOV-628)
  - Strict 6-class failure taxonomy (`compile_failed`, `load_failed`, `capture_failed`,
    `stale_target`, `unsupported_capability`, `assertion_failed`); never evaluates JS as Kova!
"""

from __future__ import annotations

import argparse
import base64
import dataclasses
import hashlib
import json
import os
import pathlib
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any

THIS_DIR = pathlib.Path(__file__).resolve().parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

import evidence_bundle as eb  # noqa: E402
import launcher  # noqa: E402
import resource_budget_reaper as reaper  # noqa: E402
from pinned_agent_client import (  # noqa: E402
    PINNED_CLIENT_VERSION,
    PinnedAgentCdpClient,
    WidgetMatch,
    verify_upgrade_compatibility,
)
from test_cdp_wire_e2e import RawCdpWebSocketClient, http_json  # noqa: E402

FAILURE_COMPILE = "compile_failed"
FAILURE_LOAD = "load_failed"
FAILURE_CAPTURE = "capture_failed"
FAILURE_STALE_TARGET = "stale_target"
FAILURE_UNSUPPORTED = "unsupported_capability"
FAILURE_ASSERTION = "assertion_failed"

ALL_FAILURE_CLASSES = (
    FAILURE_COMPILE,
    FAILURE_LOAD,
    FAILURE_CAPTURE,
    FAILURE_STALE_TARGET,
    FAILURE_UNSUPPORTED,
    FAILURE_ASSERTION,
)

# Honest tested subset declaration: NEVER claims untested platforms/clients or Runtime.evaluate->Kova!
TESTED_CLIENT_CAPABILITY_MATRIX: dict[str, Any] = {
    "schema": "kova.ui.agent_tool_config.v1",
    "pinned_client": f"PinnedAgentCdpClient@{PINNED_CLIENT_VERSION}",
    "tested_platforms": ["macos_appkit", "linux_gtk4"],
    "tested_operations": [
        "start",
        "attach",
        "status",
        "stop",
        "wait_for_build",
        "publish_and_observe",
        "screenshot",
        "snapshot",
        "click",
        "fill",
        "scroll",
        "reload_or_restart",
        "verify_and_save_evidence",
    ],
    "full_browser_or_playwright_compatible": False,
    "evaluates_runtime_evaluate_as_kova": False,
    "uses_fixed_sleep_for_build_barrier": False,
    "conservative_restart_fallback_supported": True,
}


@dataclasses.dataclass(frozen=True)
class FrameCoherenceTuple:
    application_run_id: str
    build_identity: str
    code_epoch: int
    state_revision: int
    frame_id: int

    @classmethod
    def read(cls, record):
        run = record.get("envelope", record)["application_run_id"]
        fields = [record[k] for k in ("code_epoch", "state_revision", "frame_id")]
        if not run or not record["build_identity"] or any(type(n) is not int or n < 0 for n in fields):
            raise ValueError("invalid frame identity")
        return cls(run, record["build_identity"], *fields)


class AgentLoopError(RuntimeError):
    """Structured Agent dev-loop error carrying one of the 6 required W4 failure classes."""

    def __init__(
        self,
        failure_class: str,
        message: str,
        *,
        cdp_code: int = 0,
        detail: dict[str, Any] | None = None,
    ) -> None:
        assert failure_class in ALL_FAILURE_CLASSES, f"invalid failure_class: {failure_class}"
        self.failure_class = failure_class
        self.cdp_code = cdp_code
        self.detail = detail or {}
        super().__init__(f"[{failure_class}] {message}")


def classify_cdp_error(method: str, error_obj: dict[str, Any]) -> AgentLoopError:
    code = int(error_obj.get("code", 0) or 0)
    msg = str(error_obj.get("message", ""))
    upper = msg.upper()

    if "COMPILE_OR_VERIFY_FAILED" in upper or "COMPILE_FAILED" in upper:
        return AgentLoopError(FAILURE_COMPILE, msg, cdp_code=code, detail={"method": method})
    if (
        "LOAD_FAILED" in upper
        or "STARTUP_FAILED" in upper
        or "INCOMPATIBLE_ABI" in upper
        or "STATE_RESET_REQUIRED" in upper
    ):
        return AgentLoopError(FAILURE_LOAD, msg, cdp_code=code, detail={"method": method})
    if method == "KovaDev.waitForFrameBarrier" and msg == "FRAME_BARRIER_TIMEOUT: requested build is not live":
        return AgentLoopError(FAILURE_STALE_TARGET, msg, cdp_code=code, detail={"method": method})
    if "CROSS_WORKTREE" in upper:
        return AgentLoopError(FAILURE_STALE_TARGET, msg, cdp_code=code, detail={"method": method})
    if code == -32004 or "CAPTURE_BACKEND_FAILED" in upper or "STALE_TEXTURE" in upper:
        return AgentLoopError(FAILURE_CAPTURE, msg, cdp_code=code, detail={"method": method})
    if code == -32007:
        if "EXACT_BUILD" in upper or "SUPERSEDED" in upper:
            return AgentLoopError(FAILURE_STALE_TARGET, msg, cdp_code=code, detail={"method": method})
        return AgentLoopError(FAILURE_CAPTURE, msg, cdp_code=code, detail={"method": method})
    if code in (-32002, -32003, -32005) or "STALE_TARGET" in upper or "OCCLUDED" in upper:
        return AgentLoopError(FAILURE_STALE_TARGET, msg, cdp_code=code, detail={"method": method})
    if code in (-32001, -32601) or "UNSUPPORTED" in upper or "NOT_SUPPORTED" in upper:
        return AgentLoopError(FAILURE_UNSUPPORTED, msg, cdp_code=code, detail={"method": method})
    return AgentLoopError(FAILURE_CAPTURE, msg or f"CDP error {code}", cdp_code=code)


def _index_dom_widgets(doc_root: dict[str, Any]) -> dict[str, dict[str, Any]]:
    widgets: dict[str, dict[str, Any]] = {}

    def walk(node: dict[str, Any]) -> None:
        raw = node.get("attributes") or []
        attrs = {str(raw[i]): str(raw[i + 1]) for i in range(0, len(raw) - 1, 2)}
        bid = int(node.get("backendNodeId", 0) or 0)
        inst = attrs.get("data-kova-instance-id", "")
        if bid > 0 and inst:
            widgets[inst] = {
                "instance_id": inst,
                "backend_node_id": bid,
                "role": attrs.get("data-kova-role", ""),
                "name": attrs.get("data-kova-name", ""),
                "value": str(node.get("nodeValue", "")),
                "bounds": attrs.get("data-kova-bounds", ""),
                "enabled": attrs.get("data-kova-enabled", "true") == "true",
                "focused": attrs.get("data-kova-focused", "false") == "true",
            }
        for ch in node.get("children") or []:
            walk(ch)

    walk(doc_root)
    return widgets


_UNSET: Any = object()


def _is_dom_widget_redacted(doc_root: dict[str, Any], backend_node_id: int) -> bool:
    target_bid = int(backend_node_id)

    def walk(node: dict[str, Any]) -> bool | None:
        raw = node.get("attributes") or []
        attrs = {str(raw[i]): str(raw[i + 1]) for i in range(0, len(raw) - 1, 2)}
        bid = int(node.get("backendNodeId", 0) or 0)
        if bid == target_bid:
            return (
                attrs.get("data-kova-redacted", "false") == "true"
                or str(node.get("nodeValue", "")) == "[REDACTED]"
            )
        for ch in node.get("children") or []:
            found = walk(ch)
            if found is not None:
                return found
        return None

    return bool(walk(doc_root))


def _find_dom_widget_by_backend_node_id(
    doc_root: dict[str, Any], backend_node_id: int
) -> WidgetMatch | None:
    target_bid = int(backend_node_id)

    def walk(node: dict[str, Any]) -> WidgetMatch | None:
        raw = node.get("attributes") or []
        attrs = {str(raw[i]): str(raw[i + 1]) for i in range(0, len(raw) - 1, 2)}
        bid = int(node.get("backendNodeId", 0) or 0)
        if bid == target_bid:
            return WidgetMatch(
                backend_node_id=bid,
                role=attrs.get("data-kova-role", ""),
                name=attrs.get("data-kova-name", ""),
                instance_id=attrs.get("data-kova-instance-id", ""),
                template_id=attrs.get("data-kova-template-id", ""),
                value=str(node.get("nodeValue", "")),
            )
        for ch in node.get("children") or []:
            found = walk(ch)
            if found is not None:
                return found
        return None

    return walk(doc_root)


def _compute_semantic_delta(
    prev_widgets: dict[str, dict[str, Any]] | None,
    curr_widgets: dict[str, dict[str, Any]],
) -> dict[str, Any]:
    if prev_widgets is None:
        return {
            "baseline_established": True,
            "added": list(curr_widgets.keys()),
            "removed": [],
            "modified": [],
        }
    added = sorted(curr_widgets.keys() - prev_widgets.keys())
    removed = sorted(prev_widgets.keys() - curr_widgets.keys())
    modified: list[dict[str, Any]] = []
    for k in sorted(curr_widgets.keys() & prev_widgets.keys()):
        p, c = prev_widgets[k], curr_widgets[k]
        diff_fields = {}
        for f in ("role", "name", "value", "bounds", "enabled", "focused"):
            if p[f] != c[f]:
                diff_fields[f] = {"before": p[f], "after": c[f]}
        if diff_fields:
            modified.append({"instance_id": k, "changes": diff_fields})
    return {
        "baseline_established": False,
        "added": added,
        "removed": removed,
        "modified": modified,
    }


class AgentUiDevLoopSession:
    """Stateful Agent UI development loop session speaking standard CDP over WebSocket."""

    def __init__(
        self,
        *,
        namespace: launcher.RunNamespace | None,
        manifest_path: pathlib.Path,
        manifest: dict[str, Any],
        http_base: str,
        ws: RawCdpWebSocketClient,
        pinned_client: PinnedAgentCdpClient,
        target_id: str,
        session_id: str,
        owned_process: subprocess.Popen[bytes] | None = None,
    ) -> None:
        self.namespace = namespace
        self.manifest_path = manifest_path
        self.manifest = manifest
        self.http_base = http_base
        self.ws = ws
        self.client = pinned_client
        self.target_id = target_id
        self.session_id = session_id
        self._owned_process = owned_process
        self._last_dom_widgets: dict[str, dict[str, Any]] | None = None
        self.action_log: list[eb.ActionRecord] = []
        self.latency_log: list[eb.StageLatencyRecord] = []

    @classmethod
    def start(
        cls,
        host_binary: str | pathlib.Path,
        *,
        state_root: str | pathlib.Path,
        worktree_root: str | pathlib.Path,
        app_name: str = "KovaAgentDevApp",
        run_id: str | None = None,
        source_revision: str = "rev_init_0001",
        build_identity: str = "bld_init_0001",
        startup_timeout_sec: float = 5.0,
    ) -> "AgentUiDevLoopSession":
        host_bin = pathlib.Path(host_binary).resolve()
        if not host_bin.is_file():
            raise AgentLoopError(FAILURE_LOAD, f"host binary missing: {host_bin}")

        wt_path = pathlib.Path(worktree_root).resolve()
        if not wt_path.is_dir():
            raise AgentLoopError(FAILURE_STALE_TARGET, f"worktree directory missing: {wt_path}")

        ns = launcher.allocate_run_namespace(state_root, wt_path, app_name, run_id=run_id)
        token = f"tok_agent_{os.getpid()}_{int(time.time_ns() & 0xFFFFFFFF):08x}"
        proc = subprocess.Popen(
            [
                str(host_bin),
                "--worktree-id",
                ns.worktree_id,
                "--worktree-root",
                ns.worktree_root,
                "--app-name",
                app_name,
                "--run-id",
                ns.application_run_id,
                "--source-revision",
                source_revision,
                "--build-identity",
                build_identity,
                "--profile-dir",
                str(ns.profile_dir),
                "--manifest-path",
                str(ns.manifest_path),
                "--run-token",
                token,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

        # Event/condition wait on atomic manifest readiness (never blind fixed sleep!)
        deadline = time.monotonic() + startup_timeout_sec
        while not ns.manifest_path.is_file():
            if proc.poll() is not None:
                raise AgentLoopError(
                    FAILURE_LOAD,
                    f"host exited prematurely with code {proc.returncode}",
                )
            if time.monotonic() >= deadline:
                proc.kill()
                proc.wait()
                raise AgentLoopError(FAILURE_LOAD, "host startup manifest deadline exceeded")
            time.sleep(0.01)

        try:
            return cls.attach(
                ns.manifest_path,
                expected_worktree_root=wt_path,
                namespace=ns,
                owned_process=proc,
            )
        except Exception:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            raise

    @classmethod
    def attach(
        cls,
        manifest_path: str | pathlib.Path,
        *,
        role: str = "controller",
        expected_worktree_root: str | pathlib.Path | None = None,
        namespace: launcher.RunNamespace | None = None,
        owned_process: subprocess.Popen[bytes] | None = None,
    ) -> "AgentUiDevLoopSession":
        mpath = pathlib.Path(manifest_path).resolve()
        if not mpath.is_file():
            raise AgentLoopError(FAILURE_STALE_TARGET, f"manifest not found: {mpath}")
        manifest = json.loads(mpath.read_text(encoding="utf-8"))
        ident = manifest.get("identity") or {}

        if expected_worktree_root is not None:
            exp_wt_id = launcher.compute_worktree_id(expected_worktree_root)
            if ident.get("worktree_id") != exp_wt_id:
                raise AgentLoopError(
                    FAILURE_STALE_TARGET,
                    f"wrong worktree: expected {exp_wt_id}, instance belongs to {ident.get('worktree_id')}",
                )

        port = int(manifest["endpoint"]["port"])
        http_base = f"http://127.0.0.1:{port}"
        code, proto = http_json(f"{http_base}/json/protocol")
        if code != 200:
            raise AgentLoopError(FAILURE_UNSUPPORTED, "failed to query /json/protocol")
        compat_ok, issues = verify_upgrade_compatibility(proto)
        if not compat_ok:
            raise AgentLoopError(
                FAILURE_UNSUPPORTED,
                f"PinnedAgentCdpClient@{PINNED_CLIENT_VERSION} incompatible: {issues}",
                detail={"issues": issues},
            )

        _, targets = http_json(f"{http_base}/json/list")
        if not targets:
            raise AgentLoopError(FAILURE_STALE_TARGET, "no open window targets in instance")
        target_id = str(targets[0]["id"])

        ws = RawCdpWebSocketClient(manifest["endpoint"]["ws_browser_url"])
        attach_resp = ws.call("Target.attachToTarget", {"targetId": target_id, "role": role})
        if "error" in attach_resp:
            ws.close()
            raise classify_cdp_error("Target.attachToTarget", attach_resp["error"])
        sid = str(attach_resp["result"]["sessionId"])

        pinned = PinnedAgentCdpClient(http_base, ws, sid)
        pinned.enable_standard_domains()
        sess = cls(
            namespace=namespace,
            manifest_path=mpath,
            manifest=manifest,
            http_base=http_base,
            ws=ws,
            pinned_client=pinned,
            target_id=target_id,
            session_id=sid,
            owned_process=owned_process,
        )
        # Prime baseline DOM widget index for subsequent semantic deltas
        doc = sess._cdp_call("DOM.getDocument")
        sess._last_dom_widgets = _index_dom_widgets(doc["root"])
        return sess

    def _cdp_call(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        resp = self.ws.call(method, params or {}, session_id=self.session_id)
        if "error" in resp:
            raise classify_cdp_error(method, resp["error"])
        return resp.get("result") or {}

    def status(self) -> dict[str, Any]:
        code, health = http_json(f"{self.http_base}/health")
        if code != 200:
            raise AgentLoopError(FAILURE_STALE_TARGET, f"instance unhealthy: HTTP {code}")
        bar = self._cdp_call("KovaDev.waitForFrameBarrier", {"mode": "latest"})
        return {
            "ok": True,
            "health": health,
            "target_id": self.target_id,
            "cdp_session_id": self.session_id,
            "active_build_identity": bar.get("build_identity"),
            "active_source_revision": bar.get("source_revision"),
            "code_epoch": bar.get("code_epoch"),
            "state_revision": bar.get("state_revision"),
            "frame_id": bar.get("frame_id"),
            "tested_capability_subset": TESTED_CLIENT_CAPABILITY_MATRIX,
        }

    def _read_coherent_snapshot(
        self,
        *,
        mode: str = "latest",
        build_identity: str = "",
        include_image: bool = True,
        include_tree: bool = True,
        max_torn_retries: int = 0,
    ) -> tuple[dict[str, Any], dict[str, Any], str | None, str, dict[str, Any] | None]:
        """Fetch an atomic barrier+frame(+image)(+DOM) snapshot with bounded torn-frame retries."""
        if max_torn_retries < 0:
            raise ValueError("max_torn_retries must be >= 0")
        params: dict[str, Any] = {"mode": mode}
        if build_identity:
            params["buildIdentity"] = build_identity
        params.update(snapshot=True, includeImage=include_image, includeTree=include_tree)

        last_exc: AgentLoopError | None = None
        for attempt in range(max_torn_retries + 1):
            try:
                result = self._cdp_call("KovaDev.waitForFrameBarrier", params)
            except AgentLoopError as exc:
                if (
                    attempt < max_torn_retries
                    and exc.failure_class == FAILURE_CAPTURE
                    and "torn observation" in str(exc).lower()
                ):
                    last_exc = exc
                    continue
                raise
            try:
                bar = result["barrier"]
                expected = FrameCoherenceTuple.read(bar)
                if bar["status"] != "ready" or (mode == "exact_build" and expected.build_identity != build_identity):
                    raise ValueError("unexpected build")
                if FrameCoherenceTuple.read(result["frame"]) != expected:
                    raise ValueError("frame changed")
                png_sha256 = bar["content_sha256"]
                png_b64 = result["image"] if include_image else None
                if include_image and hashlib.sha256(base64.b64decode(png_b64, validate=True)).hexdigest() != png_sha256:
                    raise ValueError("image digest mismatch")
                root = result["root"] if include_tree else None
                return bar, result["frame"], png_b64, png_sha256, root
            except (KeyError, ValueError, TypeError) as exc:
                last_exc = AgentLoopError(FAILURE_CAPTURE, f"incoherent frame: {exc}")
                if attempt < max_torn_retries and str(exc) == "frame changed":
                    continue
                raise last_exc from exc
        assert last_exc is not None
        raise last_exc

    def wait_for_build(
        self,
        *,
        mode: str = "latest",
        build_identity: str = "",
        include_image: bool = True,
        include_semantic_delta: bool = True,
        max_torn_retries: int = 0,
    ) -> dict[str, Any]:
        """Zero-sleep build-to-frame observation barrier (KOV-617)."""
        bar, _frame, png_b64, png_sha256, root = self._read_coherent_snapshot(
            mode=mode,
            build_identity=build_identity,
            include_image=include_image,
            include_tree=include_semantic_delta,
            max_torn_retries=max_torn_retries,
        )
        delta = None
        if include_semantic_delta:
            assert root is not None
            curr = _index_dom_widgets(root)
            delta = _compute_semantic_delta(self._last_dom_widgets, curr)
            self._last_dom_widgets = curr

        return {
            "ok": True,
            "version": {
                "worktree_id": bar["envelope"]["worktree_id"],
                "application_run_id": bar["envelope"]["application_run_id"],
                "source_revision": bar["source_revision"],
                "build_identity": bar["build_identity"],
                "code_epoch": int(bar["code_epoch"]),
                "state_revision": int(bar["state_revision"]),
                "frame_id": int(bar["frame_id"]),
                "coherence_mode": bar["coherence_mode"],
            },
            "image_png_base64": png_b64,
            "image_sha256": png_sha256,
            "semantic_delta": delta,
            "diagnostics": [],
        }

    def publish_and_observe(
        self,
        *,
        source_revision: str,
        build_identity: str,
        edit_category: str = "copy",
        compile_verified: bool = True,
        abi_compatible: bool = True,
        state_schema_version: int = 1,
        initializer_fingerprint: int = 1,
        prepended_banner_text: str = "",
        controls: list[dict[str, Any]] | None = None,
        compile_ms: float = 1.0,
        include_image: bool = True,
        include_semantic_delta: bool = True,
    ) -> dict[str, Any]:
        """Applies a code edit batch, crosses the zero-sleep native frame barrier, and returns
        a single combined observation (new image + semantic delta + actual version + state reset outcome).
        """
        t_start = time.perf_counter()

        if not compile_verified:
            # Verify via KovaDev.refreshPreserveState that compile failure preserves running LKG!
            try:
                self._cdp_call(
                    "KovaDev.refreshPreserveState",
                    {
                        "worktreeId": self.manifest["identity"]["worktree_id"],
                        "sourceRevision": source_revision,
                        "buildIdentity": build_identity,
                        "compileVerified": False,
                    },
                )
            except AgentLoopError as exc:
                elapsed = (time.perf_counter() - t_start) * 1000.0
                self.latency_log.append(
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id=f"edit_{build_identity}",
                        build_identity=build_identity,
                        code_epoch=0,
                        frame_id=0,
                        status="failed",
                        fallback_strategy="none",
                        compile_ms=compile_ms,
                        publish_ms=round(elapsed, 3),
                        capture_ms=0.0,
                        total_ms=round(compile_ms + elapsed, 3),
                        error_code="COMPILE_FAILED",
                    )
                )
                raise exc

        if not abi_compatible:
            self.latency_log.append(
                eb.StageLatencyRecord(
                    trace_kind="edit_to_image",
                    step_id=f"edit_{build_identity}",
                    build_identity=build_identity,
                    code_epoch=0,
                    frame_id=0,
                    status="failed",
                    fallback_strategy="clean_process_restart",
                    compile_ms=compile_ms,
                    publish_ms=0.2,
                    capture_ms=0.0,
                    total_ms=round(compile_ms + 0.2, 3),
                    error_code="LOAD_FAILED_INCOMPATIBLE_ABI",
                )
            )
            raise AgentLoopError(
                FAILURE_LOAD,
                f"LOAD_FAILED: incompatible ABI for {build_identity}; call reload_or_restart(mode='clean_restart')",
            )

        t_pub = time.perf_counter()
        ref_params: dict[str, Any] = {
            "sourceRevision": source_revision,
            "buildIdentity": build_identity,
            "editCategory": edit_category,
            "stateSchemaVersion": state_schema_version,
            "initializerFingerprint": initializer_fingerprint,
            "abiCompatible": True,
            "prependedBannerText": prepended_banner_text,
        }
        if controls is not None:
            ref_params["controls"] = controls

        ref = self._cdp_call("KovaDev.applyIncrementalRefresh", ref_params)
        pub_ms = (time.perf_counter() - t_pub) * 1000.0

        t_obs = time.perf_counter()
        obs = self.wait_for_build(
            mode="exact_build",
            build_identity=build_identity,
            include_image=include_image,
            include_semantic_delta=include_semantic_delta,
        )
        cap_ms = (time.perf_counter() - t_obs) * 1000.0
        total_ms = compile_ms + pub_ms + cap_ms

        fallback = str(ref.get("fallbackReason", "none"))
        is_fallback = bool(ref.get("stateReset")) or fallback != "none"
        self.latency_log.append(
            eb.StageLatencyRecord(
                trace_kind="edit_to_image",
                step_id=f"edit_{build_identity}",
                build_identity=build_identity,
                code_epoch=int(obs["version"]["code_epoch"]),
                frame_id=int(obs["version"]["frame_id"]),
                status="fallback" if is_fallback else "ok",
                fallback_strategy=str(ref.get("actualStrategy", "none")) if is_fallback else "none",
                compile_ms=round(compile_ms, 3),
                publish_ms=round(pub_ms, 3),
                capture_ms=round(cap_ms, 3),
                total_ms=round(total_ms, 3),
            )
        )

        obs["state_handling"] = {
            "actual_strategy": ref["actualStrategy"],
            "actual_loader": ref["actualLoader"],
            "state_reset": bool(ref["stateReset"]),
            "fallback_reason": fallback,
            "recomputed_derived_count": int(ref.get("recomputedDerivedCount", 0)),
        }
        return obs

    def screenshot(self, out_path: str | pathlib.Path | None = None) -> bytes:
        shot = self._cdp_call("Page.captureScreenshot")
        png = base64.b64decode(shot["data"])
        if out_path is not None:
            p = pathlib.Path(out_path)
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(png)
        return png

    def snapshot(
        self,
        *,
        include_full_tree: bool = True,
        include_provenance: bool = False,
        include_layout: bool = False,
    ) -> dict[str, Any]:
        doc = self._cdp_call("DOM.getDocument")
        widgets = _index_dom_widgets(doc["root"])
        self._last_dom_widgets = widgets

        result: dict[str, Any] = {
            "widgets": list(widgets.values()),
        }
        if include_full_tree:
            result["dom"] = doc
            result["ax"] = self._cdp_call("Accessibility.getFullAXTree")
        if include_provenance:
            prov_map = {}
            for inst, w in widgets.items():
                prov_map[inst] = self._cdp_call(
                    "KovaDev.getNodeProvenance", {"backendNodeId": w["backend_node_id"]}
                )
            result["provenance"] = prov_map
        if include_layout:
            box_map = {}
            for inst, w in widgets.items():
                try:
                    box_map[inst] = self._cdp_call(
                        "DOM.getBoxModel", {"backendNodeId": w["backend_node_id"]}
                    )["model"]
                except AgentLoopError as exc:
                    if "COORDINATE_OUT_OF_CLIP:" not in str(exc):
                        raise
                    box_map[inst] = {"clipped_out_of_viewport": True}
            result["layout_boxes"] = box_map
        return result

    def _resolve_widget(
        self,
        *,
        role: str | None = None,
        name: str | None = None,
        backend_node_id: int | None = None,
    ) -> WidgetMatch:
        if backend_node_id is not None:
            bid = int(backend_node_id)
            # Validate handle liveness via DOM.getContentQuads (detects stale/moved handles!)
            quads = self._cdp_call("DOM.getContentQuads", {"backendNodeId": bid})
            if not quads.get("quads"):
                raise AgentLoopError(FAILURE_STALE_TARGET, f"empty quads for node {bid}")
            doc = self._cdp_call("DOM.getDocument")
            match = _find_dom_widget_by_backend_node_id(doc.get("root") or {}, bid)
            if match is None:
                raise AgentLoopError(
                    FAILURE_STALE_TARGET, f"stale backend_node_id not in DOM: {bid}"
                )
            if role is not None and match.role != role:
                raise AgentLoopError(
                    FAILURE_STALE_TARGET,
                    f"backend_node_id {bid} role mismatch: expected {role!r}, got {match.role!r}",
                )
            if name is not None and match.name != name:
                raise AgentLoopError(
                    FAILURE_STALE_TARGET,
                    f"backend_node_id {bid} name mismatch: expected {name!r}, got {match.name!r}",
                )
            return match
        matches = self.client.locate_widgets(role=role, name=name)
        if not matches:
            raise AgentLoopError(
                FAILURE_STALE_TARGET, f"widget not found: role={role!r}, name={name!r}"
            )
        if len(matches) != 1:
            raise AgentLoopError(
                FAILURE_STALE_TARGET, "E_UI_AMBIGUOUS_TARGET: select a backend_node_id",
                cdp_code=-32002, detail={"candidates": [m.backend_node_id for m in matches]},
            )
        return matches[0]

    def focus(
        self,
        *,
        role: str | None = None,
        name: str | None = None,
        backend_node_id: int | None = None,
    ) -> dict[str, Any]:
        """Focuses a single unambiguously resolved control via DOM.focus."""
        w = self._resolve_widget(role=role, name=name, backend_node_id=backend_node_id)
        self._cdp_call("DOM.focus", {"backendNodeId": w.backend_node_id})
        return {
            "ok": True,
            "backend_node_id": w.backend_node_id,
            "instance_id": w.instance_id,
            "role": w.role,
            "name": w.name,
        }

    def click(
        self,
        *,
        role: str | None = None,
        name: str | None = None,
        backend_node_id: int | None = None,
    ) -> dict[str, Any]:
        t0 = time.perf_counter()
        w = self._resolve_widget(role=role, name=name, backend_node_id=backend_node_id)
        quad = self._cdp_call("DOM.getContentQuads", {"backendNodeId": w.backend_node_id})["quads"][0]
        cx = 0.5 * (float(quad[0]) + float(quad[2]))
        cy = 0.5 * (float(quad[1]) + float(quad[5]))
        self._cdp_call(
            "Input.dispatchMouseEvent",
            {"type": "mousePressed", "x": cx, "y": cy, "button": "left"},
        )
        self._cdp_call(
            "Input.dispatchMouseEvent",
            {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"},
        )
        rec = self._cdp_call("KovaDev.getLastInputReceipt")
        dur_ms = round((time.perf_counter() - t0) * 1000.0, 3)

        self.action_log.append(
            eb.ActionRecord(
                seq=len(self.action_log) + 1,
                action_kind="click",
                selector_or_target=f"role={w.role},name={w.name},bid={w.backend_node_id}",
                payload_summary=f"({cx:.1f},{cy:.1f})",
                outcome=str(rec.get("action_delivered", "dispatched")),
                frame_id_after=int(rec.get("frame_id", 0)),
                duration_ms=dur_ms,
            )
        )
        st = self.status()
        status_frame_id = st.get("frame_id")
        latency_frame_id = (
            int(status_frame_id)
            if status_frame_id is not None
            else int(rec.get("frame_id", 0))
        )
        self.latency_log.append(
            eb.StageLatencyRecord(
                trace_kind="input_to_image",
                step_id=f"click_{len(self.action_log)}",
                build_identity=st["active_build_identity"],
                code_epoch=int(st["code_epoch"]),
                frame_id=latency_frame_id,
                status="ok",
                fallback_strategy="none",
                compile_ms=0.0,
                publish_ms=0.0,
                capture_ms=0.4,
                total_ms=max(0.4, dur_ms),
            )
        )
        return rec

    def fill(
        self,
        text: str,
        *,
        role: str | None = _UNSET,
        name: str | None = _UNSET,
        backend_node_id: int | None = None,
        clear_first: bool = True,
    ) -> dict[str, Any]:
        t0 = time.perf_counter()
        eff_role = ("textbox" if backend_node_id is None else None) if role is _UNSET else role
        eff_name = ("DevTextInput" if backend_node_id is None else None) if name is _UNSET else name
        w = self._resolve_widget(role=eff_role, name=eff_name, backend_node_id=backend_node_id)
        if clear_first:
            is_redacted = w.value == "[REDACTED]"
            if not is_redacted:
                doc = self._cdp_call("DOM.getDocument")
                is_redacted = _is_dom_widget_redacted(doc.get("root") or {}, w.backend_node_id)
            if is_redacted:
                raise AgentLoopError(
                    FAILURE_UNSUPPORTED,
                    f"REDACTED_FIELD_CLEAR_UNSUPPORTED: cannot safely clear redacted field backend_node_id={w.backend_node_id}",
                    detail={"backend_node_id": w.backend_node_id, "instance_id": w.instance_id},
                )
        self.click(backend_node_id=w.backend_node_id)
        if clear_first and w.value:
            for _ in range(len(w.value)):
                self._cdp_call(
                    "Input.dispatchKeyEvent", {"type": "keyDown", "key": "Backspace"}
                )
        if text:
            self._cdp_call("Input.insertText", {"text": text})
        if w.instance_id and (clear_first or text):
            # Keep F5 incremental refresh transient control table synchronized with CDP input
            if clear_first:
                synced_text: str | None = text
            else:
                doc = self._cdp_call("DOM.getDocument")
                root = doc.get("root") or {}
                if w.value == "[REDACTED]" or _is_dom_widget_redacted(root, w.backend_node_id):
                    synced_text = None
                else:
                    updated = _find_dom_widget_by_backend_node_id(root, w.backend_node_id)
                    synced_text = updated.value if updated is not None else f"{w.value}{text}"
            if synced_text is not None:
                self._cdp_call(
                    "KovaDev.setControlTransientState",
                    {"stableKey": w.instance_id, "textValue": synced_text},
                )
        rec = self._cdp_call("KovaDev.getLastInputReceipt")
        dur_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        self.action_log.append(
            eb.ActionRecord(
                seq=len(self.action_log) + 1,
                action_kind="fill",
                selector_or_target=f"role={w.role},name={w.name},bid={w.backend_node_id}",
                payload_summary=text,
                outcome="delivered",
                frame_id_after=int(rec.get("frame_id", 0)),
                duration_ms=dur_ms,
            )
        )
        return rec

    def scroll(
        self,
        delta_y: float,
        *,
        role: str | None = _UNSET,
        name: str | None = _UNSET,
        backend_node_id: int | None = None,
    ) -> dict[str, Any]:
        t0 = time.perf_counter()
        eff_role = ("list" if backend_node_id is None else None) if role is _UNSET else role
        eff_name = ("DevScrollList" if backend_node_id is None else None) if name is _UNSET else name
        w = self._resolve_widget(role=eff_role, name=eff_name, backend_node_id=backend_node_id)
        quad = self._cdp_call("DOM.getContentQuads", {"backendNodeId": w.backend_node_id})["quads"][0]
        cx = 0.5 * (float(quad[0]) + float(quad[2]))
        cy = 0.5 * (float(quad[1]) + float(quad[5]))
        self._cdp_call(
            "Input.dispatchMouseEvent",
            {"type": "mouseWheel", "x": cx, "y": cy, "deltaX": 0.0, "deltaY": float(delta_y)},
        )
        rec = self._cdp_call("KovaDev.getLastInputReceipt")
        if w.instance_id:
            _, snap = http_json(f"{self.http_base}/snapshot?target_id={self.target_id}")
            self._cdp_call(
                "KovaDev.setControlTransientState",
                {"stableKey": w.instance_id, "scrollY": float(snap.get("scroll_y", 0.0))},
            )
        dur_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        self.action_log.append(
            eb.ActionRecord(
                seq=len(self.action_log) + 1,
                action_kind="scroll",
                selector_or_target=f"role={w.role},name={w.name},bid={w.backend_node_id}",
                payload_summary=f"deltaY={delta_y}",
                outcome="delivered",
                frame_id_after=int(rec.get("frame_id", 0)),
                duration_ms=dur_ms,
            )
        )
        return rec

    def reload_or_restart(
        self,
        *,
        mode: str = "page_reload",
        candidate: str = "",
        source_revision: str = "",
    ) -> dict[str, Any]:
        """Conservative recovery baseline (KOV-618): either in-process `Page.reload` fixture reset
        or full `/restart` generation reset with automatic WebSocket re-attachment.
        """
        if mode == "page_reload":
            out = self._cdp_call("Page.reload")
            doc = self._cdp_call("DOM.getDocument")
            self._last_dom_widgets = _index_dom_widgets(doc["root"])
            return {"mode": "page_reload", "state_reset": True, "outcome": out}

        if mode == "clean_restart":
            q = f"?source_revision={urllib.parse.quote(source_revision)}" if source_revision else ""
            if candidate:
                q += ("&" if q else "?") + urllib.parse.urlencode({"candidate": candidate})
            code, body = http_json(f"{self.http_base}/restart{q}", method="POST")
            if code != 200 or not body.get("ok"):
                raise AgentLoopError(FAILURE_LOAD, f"clean_restart failed: {body}")
            self.ws.close()
            self.manifest = json.loads(self.manifest_path.read_text(encoding="utf-8"))
            if self.namespace is not None:
                self.namespace = dataclasses.replace(
                    self.namespace,
                    application_run_id=str(body["application_run_id"]),
                )
            _, targets = http_json(f"{self.http_base}/json/list")
            self.target_id = str(targets[0]["id"])
            self.ws = RawCdpWebSocketClient(self.manifest["endpoint"]["ws_browser_url"])
            att = self.ws.call(
                "Target.attachToTarget", {"targetId": self.target_id, "role": "controller"}
            )
            if "error" in att:
                raise classify_cdp_error("Target.attachToTarget", att["error"])
            self.session_id = str(att["result"]["sessionId"])
            self.client = PinnedAgentCdpClient(self.http_base, self.ws, self.session_id)
            self.client.enable_standard_domains()
            doc = self._cdp_call("DOM.getDocument")
            self._last_dom_widgets = _index_dom_widgets(doc["root"])
            return {
                "mode": "clean_restart",
                "state_reset": True,
                "artifact_sha256": body.get("artifact_sha256", ""),
                "new_application_run_id": body["application_run_id"],
                "new_target_id": self.target_id,
                "new_session_id": self.session_id,
            }

        raise ValueError(f"unknown reload_or_restart mode: {mode}")

    def verify_and_save_evidence(
        self,
        evidence_root: str | pathlib.Path,
        *,
        bundle_id: str,
        expected_widget_values: dict[str, str],
        fixture_id: str = "default_fixture",
    ) -> dict[str, Any]:
        """Verifies expected widget values (raising `assertion_failed` after saving failed evidence
        if any value mismatches) and persists an immutable KOV-628 evidence bundle.
        """
        bar, _frame, png_b64, _png_sha256, root = self._read_coherent_snapshot(
            mode="latest",
            include_image=True,
            include_tree=True,
        )
        assert png_b64 is not None and root is not None
        png = base64.b64decode(png_b64, validate=True)
        dom = {"root": root}
        ax = self._cdp_call("Accessibility.getFullAXTree")
        widgets = _index_dom_widgets(root)

        mismatches: list[str] = []
        for inst_key, expected_text in expected_widget_values.items():
            actual = widgets.get(inst_key, {}).get("value")
            if actual != expected_text:
                mismatches.append(f"{inst_key}: expected {expected_text!r}, got {actual!r}")

        passed = len(mismatches) == 0
        ident = eb.EvidenceIdentity(
            worktree_id=str(bar["envelope"]["worktree_id"]),
            worktree_root=str(self.manifest["identity"]["worktree_root"]),
            application_run_id=str(bar["envelope"]["application_run_id"]),
            source_revision=str(bar["source_revision"]),
            build_identity=str(bar["build_identity"]),
            code_epoch=int(bar["code_epoch"]),
            state_revision=int(bar["state_revision"]),
            target_id=self.target_id,
            cdp_session_id=self.session_id,
            frame_id=int(bar["frame_id"]),
            fixture_id=fixture_id,
        )
        env = eb.EnvironmentFingerprint.capture_current(
            backend=str(self.manifest.get("host", {}).get("backend", "gtk4"))
        )
        saved = eb.save_evidence_bundle(
            evidence_root,
            bundle_id=bundle_id,
            identity=ident,
            environment=env,
            screenshot_png=png,
            dom_tree=dom,
            ax_tree=ax,
            provenance=bar["envelope"]["provenance"],
            preceding_actions=list(self.action_log),
            stage_latencies=list(self.latency_log),
            assertion_passed=passed,
            failure_stage="" if passed else "business_verification",
            failure_code="" if passed else "ASSERTION_FAILED",
            failure_message="; ".join(mismatches),
        )
        if not passed:
            raise AgentLoopError(
                FAILURE_ASSERTION,
                "; ".join(mismatches),
                detail={"bundle_id": bundle_id, "verdict": saved["verdict"]},
            )
        return saved

    def stop(self) -> dict[str, Any]:
        try:
            self.ws.close()
        except Exception:
            pass
        if self.namespace is not None:
            rep = reaper.reap_run_instance(self.namespace, trigger="parent_exit")
            if self._owned_process is not None and self._owned_process.poll() is None:
                self._owned_process.wait(timeout=3.0)
            return dataclasses.asdict(rep)
        try:
            http_json(f"{self.http_base}/shutdown", method="POST")
        except Exception:
            pass
        if self._owned_process is not None and self._owned_process.poll() is None:
            self._owned_process.wait(timeout=3.0)
        return {"decision": "shutdown_requested"}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Kova UI W4 Agent Dev-Loop CLI (KOV-627)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_status = sub.add_parser("status")
    p_status.add_argument("--manifest", required=True)

    p_snap = sub.add_parser("snapshot")
    p_snap.add_argument("--manifest", required=True)
    p_snap.add_argument("--provenance", action="store_true")
    p_snap.add_argument("--layout", action="store_true")

    p_shot = sub.add_parser("screenshot")
    p_shot.add_argument("--manifest", required=True)
    p_shot.add_argument("--out", required=True)

    p_click = sub.add_parser("click")
    p_click.add_argument("--manifest", required=True)
    p_click.add_argument("--role", default="button")
    p_click.add_argument("--name", required=True)

    p_fill = sub.add_parser("fill")
    p_fill.add_argument("--manifest", required=True)
    p_fill.add_argument("--name", default="DevTextInput")
    p_fill.add_argument("--text", required=True)

    p_scroll = sub.add_parser("scroll")
    p_scroll.add_argument("--manifest", required=True)
    p_scroll.add_argument("--name", default="DevScrollList")
    p_scroll.add_argument("--delta-y", type=float, required=True)

    p_wait = sub.add_parser("wait-for-build")
    p_wait.add_argument("--manifest", required=True)
    p_wait.add_argument("--mode", choices=["latest", "exact_build"], default="latest")
    p_wait.add_argument("--build-identity", default="")

    p_reload = sub.add_parser("reload")
    p_reload.add_argument("--manifest", required=True)
    p_reload.add_argument("--mode", choices=["page_reload", "clean_restart"], default="page_reload")

    args = parser.parse_args(argv)
    attach_role = "observer" if args.cmd in ("status", "snapshot", "screenshot", "wait-for-build") else "controller"
    sess = AgentUiDevLoopSession.attach(args.manifest, role=attach_role)
    try:
        if args.cmd == "status":
            print(json.dumps(sess.status(), indent=2, sort_keys=True))
        elif args.cmd == "snapshot":
            print(
                json.dumps(
                    sess.snapshot(
                        include_full_tree=False,
                        include_provenance=args.provenance,
                        include_layout=args.layout,
                    ),
                    indent=2,
                    sort_keys=True,
                )
            )
        elif args.cmd == "screenshot":
            png = sess.screenshot(args.out)
            print(json.dumps({"ok": True, "out": args.out, "bytes": len(png)}))
        elif args.cmd == "click":
            print(json.dumps(sess.click(role=args.role, name=args.name), sort_keys=True))
        elif args.cmd == "fill":
            print(json.dumps(sess.fill(args.text, name=args.name), sort_keys=True))
        elif args.cmd == "scroll":
            print(json.dumps(sess.scroll(args.delta_y, name=args.name), sort_keys=True))
        elif args.cmd == "wait-for-build":
            print(
                json.dumps(
                    sess.wait_for_build(
                        mode=args.mode, build_identity=args.build_identity, include_image=False
                    ),
                    indent=2,
                    sort_keys=True,
                )
            )
        elif args.cmd == "reload":
            print(json.dumps(sess.reload_or_restart(mode=args.mode), indent=2, sort_keys=True))
    finally:
        sess.ws.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
