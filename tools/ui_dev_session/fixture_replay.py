#!/usr/bin/env python3
"""KOV-626 (UI W3): Productized Fixture, State Recovery & Bounded Interaction Replay Engine.

Implements the UIR-07 adopted design on top of live native `kova_ui_dev_host` (`linux_gtk4` &
`macos_appkit`), KOV-618 (`DevReloadBaselineManager`), KOV-615 (`PinnedAgentCdpClient@1.0.0`),
and KOV-627 (`AgentUiDevLoopSession`):
  - Explicit scenario format (`kova.ui.w3_scenario_replay.v1`) combining `fixture_id`, optional
    `StateSchema` `business_checkpoint`, deterministic mock RPC responder (`DeterministicMockRpc`),
    and bounded `ReplayActionStep`s.
  - Explicit 4-tier classification of `preserve`, `checkpoint`, `replay`, and `reset`
    (`UNSUPPORTED_TRANSIENT_STATES`: `ime_composition_preedit`, `active_pointer_drag`,
    `native_popup_menu_grab`, `uncommitted_gpu_animation_tick`).
  - Coordinate steps bound to `(bound_frame_id, bound_bounds)`: on target layout movement, either
    deterministically relocates via exact `(template_id, instance_id)` (`relocate_by_identity`)
    or halts (`fail_on_drift`) — NEVER clicking stale coordinates blindly or guessing similarly
    named buttons!
  - Strict side-effect safety: never auto-retries or re-runs `non_idempotent_effect` or
    `unknown_effect` steps when already committed or outcome-unknown; records exact
    `halt_step_index`, `halt_reason`, and request evidence.
  - Dual-instance verification (`verify_dual_hot_and_clean`): runs identical scenario trace across
    an incrementally updated/reloaded instance and a fresh clean-restarted process generation,
    verifying real native RGBA/PNG pixels + AX tree (never process liveness alone!) and outputting
    an explainable structured diff.
"""

from __future__ import annotations

import base64
import copy
import dataclasses
import hashlib
import json
import time
import urllib.parse
import urllib.request
from typing import Any

import agent_loop_cli as al

_LOCAL_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))

UNSUPPORTED_TRANSIENT_STATES: tuple[str, ...] = (
    "ime_composition_preedit",
    "active_pointer_drag",
    "native_popup_menu_grab",
    "uncommitted_gpu_animation_tick",
)


@dataclasses.dataclass
class FixtureBaselineSpec:
    fixture_id: str
    entry_route: str = "/main"
    initial_clicks: int = 0
    initial_input_text: str = "initial"
    initial_scroll_y: float = 0.0
    initial_popup_open: bool = False


@dataclasses.dataclass
class DeterministicMockRpc:
    """Seeded, deterministic mock transport for reproducible async search & side-effect tracking."""

    canned_get_responses: dict[str, list[str]] = dataclasses.field(default_factory=dict)
    committed_mutations: set[str] = dataclasses.field(default_factory=set)
    unknown_outcome_requests: set[str] = dataclasses.field(default_factory=set)
    call_log: list[dict[str, Any]] = dataclasses.field(default_factory=list)

    def run_idempotent_search(self, query: str, virtual_tick_ms: int = 10) -> list[str]:
        hits = list(self.canned_get_responses.get(query, []))
        self.call_log.append(
            {
                "kind": "idempotent_query",
                "key": query,
                "virtual_tick_ms": virtual_tick_ms,
                "status": "ok",
                "results": hits,
            }
        )
        return hits

    def attempt_mutation(
        self, request_key: str, *, simulate_unknown_timeout: bool = False
    ) -> dict[str, Any]:
        if request_key in self.unknown_outcome_requests:
            ev = {
                "kind": "mutation_blocked",
                "key": request_key,
                "reason": "OUTCOME_UNKNOWN_NO_AUTO_RETRY",
            }
            self.call_log.append(ev)
            return ev
        if request_key in self.committed_mutations:
            ev = {
                "kind": "mutation_blocked",
                "key": request_key,
                "reason": "DUPLICATE_NON_IDEMPOTENT_BLOCKED",
            }
            self.call_log.append(ev)
            return ev
        if simulate_unknown_timeout:
            self.unknown_outcome_requests.add(request_key)
            ev = {
                "kind": "mutation_unknown",
                "key": request_key,
                "reason": "TRANSPORT_TIMEOUT_OUTCOME_UNKNOWN",
            }
            self.call_log.append(ev)
            return ev
        self.committed_mutations.add(request_key)
        ev = {"kind": "mutation_committed", "key": request_key, "status": "committed"}
        self.call_log.append(ev)
        return ev


@dataclasses.dataclass
class ReplayActionStep:
    step_id: str
    # Supported kinds:
    #   "click_semantic" | "click_coordinate" | "fill_semantic" | "scroll"
    #   | "open_popup" | "close_popup" | "async_search" | "external_mutation"
    action_kind: str
    target_template_id: str = ""
    target_instance_id: str = ""
    target_role: str = ""
    input_text: str = ""
    scroll_delta_y: float = 0.0
    # Coordinate binding metadata (used when action_kind == "click_coordinate")
    bound_frame_id: int | None = None
    bound_bounds: dict[str, float] | None = None
    drift_policy: str = "relocate_by_identity"  # "relocate_by_identity" | "fail_on_drift"
    # Side-effect & wait metadata
    idempotency: str = "pure_ui"  # "pure_ui" | "idempotent_query" | "non_idempotent_effect" | "unknown_effect"
    request_key: str = ""
    simulate_unknown_timeout: bool = False
    expect_ax_substring: str | None = None


@dataclasses.dataclass
class ScenarioReplayBundle:
    scenario_id: str
    fixture_id: str
    recovery_mode: str = "replay"  # "preserve" | "checkpoint" | "replay"
    business_checkpoint: dict[str, Any] | None = None
    pending_transient_states: list[str] = dataclasses.field(default_factory=list)
    steps: list[ReplayActionStep] = dataclasses.field(default_factory=list)
    final_assertions: list[str] = dataclasses.field(default_factory=list)

    def to_manifest(self) -> dict[str, Any]:
        return {
            "schema": "kova.ui.w3_scenario_replay.v1",
            "scenario_id": self.scenario_id,
            "fixture_id": self.fixture_id,
            "recovery_mode": self.recovery_mode,
            "has_business_checkpoint": self.business_checkpoint is not None,
            "step_count": len(self.steps),
            "state_classification": {
                "preserve": ["compatible_state_schema_fields"],
                "checkpoint": ["explicit_state_schema_snapshot"],
                "replay": [
                    "form_input",
                    "modal_disclosure",
                    "scroll_offset",
                    "focus",
                    "deterministic_idempotent_search",
                ],
                "reset": list(UNSUPPORTED_TRANSIENT_STATES),
            },
        }


def register_and_enter_fixture(
    session: al.AgentUiDevLoopSession, fixture: FixtureBaselineSpec
) -> dict[str, Any]:
    """Registers `fixture` on the live native host and boots/remounts into its baseline."""
    session._cdp_call(
        "KovaDev.registerFixture",
        {
            "fixtureId": fixture.fixture_id,
            "worktreeId": session.namespace.worktree_id,
            "entryRoute": fixture.entry_route,
            "initialClicks": int(fixture.initial_clicks),
            "initialInputText": str(fixture.initial_input_text),
            "initialScrollY": float(fixture.initial_scroll_y),
            "initialPopupOpen": bool(fixture.initial_popup_open),
        },
    )
    return session._cdp_call("KovaDev.enterFixture", {"fixtureId": fixture.fixture_id})


def _http_call(url: str, method: str = "GET") -> dict[str, Any]:
    req = urllib.request.Request(url, method=method)
    with _LOCAL_OPENER.open(req, timeout=3.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _extract_dom_attrs(node: dict[str, Any]) -> dict[str, str]:
    raw = node.get("attributes") or []
    return {str(raw[i]): str(raw[i + 1]) for i in range(0, len(raw) - 1, 2)}


def _format_agent_loop_error(exc: al.AgentLoopError) -> str:
    if exc.cdp_code:
        return f"{exc.failure_class}:cdp={exc.cdp_code}"
    return exc.failure_class


class BoundedReplayRunner:
    """Executes bounded scenario recovery & replay against a live `kova_ui_dev_host` instance."""

    def __init__(
        self, session: al.AgentUiDevLoopSession, mock_rpc: DeterministicMockRpc
    ) -> None:
        self.session = session
        self.mock_rpc = mock_rpc

    def _dispatch_host_action(self, action: str, payload: str = "") -> dict[str, Any]:
        qs = urllib.parse.urlencode(
            {
                "run_id": self.session.namespace.application_run_id,
                "target_id": self.session.target_id,
                "session_id": self.session.session_id,
                "action": action,
                "payload": payload,
            }
        )
        return _http_call(f"{self.session.http_base}/dispatch?{qs}", method="POST")

    def _read_host_snapshot(self) -> dict[str, Any]:
        qs = urllib.parse.urlencode({"target_id": self.session.target_id})
        return _http_call(f"{self.session.http_base}/snapshot?{qs}", method="GET")

    def _locate_strict(self, step: ReplayActionStep) -> dict[str, Any]:
        """Resolves exact `(template_id, instance_id, role)` via DOM/BoxModel — NEVER guesses similar buttons!"""
        doc = self.session._cdp_call("DOM.getDocument", {})["root"]
        exact_matches: list[dict[str, Any]] = []

        def walk(node: dict[str, Any]) -> None:
            attrs = _extract_dom_attrs(node)
            tpl = attrs.get("data-kova-template-id", "")
            inst = attrs.get("data-kova-instance-id", "")
            role = attrs.get("data-kova-role", "")
            if step.target_template_id and tpl != step.target_template_id:
                pass
            elif step.target_instance_id and inst != step.target_instance_id:
                pass
            elif step.target_role and role != step.target_role:
                pass
            elif step.target_template_id or step.target_instance_id or step.target_role:
                if int(node.get("backendNodeId", 0)) > 0:
                    exact_matches.append(node)
            for ch in node.get("children") or []:
                walk(ch)

        walk(doc)
        if not exact_matches:
            return {"ok": False, "halt_reason": "TARGET_IDENTITY_NOT_FOUND"}
        if len(exact_matches) > 1:
            return {"ok": False, "halt_reason": "TARGET_IDENTITY_AMBIGUOUS"}

        bid = int(exact_matches[0]["backendNodeId"])
        quads = self.session._cdp_call("DOM.getContentQuads", {"backendNodeId": bid}).get(
            "quads", []
        )
        if not quads:
            return {"ok": False, "halt_reason": "TARGET_ZERO_BOUNDS"}
        q = quads[0]
        bounds = {
            "x": float(q[0]),
            "y": float(q[1]),
            "width": float(q[2]) - float(q[0]),
            "height": float(q[5]) - float(q[1]),
        }
        return {"ok": True, "backend_node_id": bid, "bounds": bounds}

    def get_target_bounds(
        self, *, template_id: str = "", instance_id: str = ""
    ) -> dict[str, float]:
        loc = self._locate_strict(
            ReplayActionStep(
                step_id="_probe",
                action_kind="click_semantic",
                target_template_id=template_id,
                target_instance_id=instance_id,
            )
        )
        if not loc["ok"]:
            raise RuntimeError(f"cannot locate target bounds: {loc}")
        return dict(loc["bounds"])

    def _collect_ax_text_blob(self) -> str:
        ax_nodes = self.session._cdp_call("Accessibility.getFullAXTree", {}).get("nodes", [])
        parts: list[str] = []
        for n in ax_nodes:
            nm = str((n.get("name") or {}).get("value", ""))
            val = str((n.get("value") or {}).get("value", ""))
            parts.append(f"{nm}:{val}")
        snap = self._read_host_snapshot()
        if snap.get("popup_open"):
            parts.append("ModalPopup:open")
        return " | ".join(parts)

    def execute_bundle(self, bundle: ScenarioReplayBundle) -> dict[str, Any]:
        t0 = time.perf_counter_ns()
        reset_transients: list[str] = []

        # 1. Inspect and explicitly clear non-serializable transient input/IME/gesture state
        for tr in bundle.pending_transient_states:
            if tr in UNSUPPORTED_TRANSIENT_STATES and tr not in reset_transients:
                reset_transients.append(tr)

        gs = self.session._cdp_call("KovaDev.getGestureState", {})
        if int(gs.get("pressedButtonsMask", 0)) != 0 or int(gs.get("pressedKeyCount", 0)) > 0:
            self.session._cdp_call("KovaDev.cancelAllGestures", {})
            if "active_pointer_drag" not in reset_transients:
                reset_transients.append("active_pointer_drag")

        # 2. Apply explicit StateSchema business checkpoint if recovery_mode == "checkpoint"
        search_state: dict[str, Any] = {"query": "", "results": []}
        if bundle.recovery_mode == "checkpoint" and bundle.business_checkpoint is not None:
            cp = bundle.business_checkpoint
            cp_fx = FixtureBaselineSpec(
                fixture_id=f"{bundle.fixture_id}__cp",
                entry_route=str(cp.get("entry_route", "/checkpoint")),
                initial_clicks=int(cp.get("button_clicks", 0)),
                initial_input_text=str(cp.get("input_text", "initial")),
                initial_scroll_y=float(cp.get("scroll_y", 0.0)),
                initial_popup_open=bool(cp.get("popup_open", False)),
            )
            register_and_enter_fixture(self.session, cp_fx)

        # 3. Synchronize with KOV-617 frame observation barrier (zero fixed sleeps!)
        try:
            bar = self.session._cdp_call("KovaDev.waitForFrameBarrier", {"mode": "latest"})
        except al.AgentLoopError as exc:
            return {
                "status": "halted",
                "verified": False,
                "halt_step_index": 0,
                "halt_reason": f"FRAME_BARRIER_FAILED:{_format_agent_loop_error(exc)}",
            }

        executed_steps: list[dict[str, Any]] = []
        halt_step_index: int | None = None
        halt_reason: str | None = None

        for idx, step in enumerate(bundle.steps):
            # A. Side-effect idempotency hard gate (never auto-retry unknown or committed non-idempotent effects!)
            if step.idempotency in ("non_idempotent_effect", "unknown_effect"):
                key = step.request_key or step.step_id
                if key in self.mock_rpc.unknown_outcome_requests:
                    self.mock_rpc.attempt_mutation(key)
                    halt_step_index = idx
                    halt_reason = "SIDE_EFFECT_OUTCOME_UNKNOWN_NO_RETRY"
                    break
                if key in self.mock_rpc.committed_mutations:
                    self.mock_rpc.attempt_mutation(key)
                    halt_step_index = idx
                    halt_reason = "DUPLICATE_NON_IDEMPOTENT_SIDE_EFFECT_BLOCKED"
                    break

            if step.action_kind == "external_mutation":
                key = step.request_key or step.step_id
                mut = self.mock_rpc.attempt_mutation(
                    key, simulate_unknown_timeout=step.simulate_unknown_timeout
                )
                if mut.get("kind") != "mutation_committed":
                    halt_step_index = idx
                    halt_reason = str(mut.get("reason", "EXTERNAL_MUTATION_HALT"))
                    break
                executed_steps.append(
                    {"step_index": idx, "step_id": step.step_id, "outcome": "mutation_committed"}
                )
                continue

            if step.action_kind == "async_search":
                hits = self.mock_rpc.run_idempotent_search(step.input_text)
                search_state = {"query": step.input_text, "results": hits}
                header_summary = f"Search[{step.input_text}]={','.join(hits)}"
                self._dispatch_host_action("header.set_text", header_summary)
                executed_steps.append(
                    {
                        "step_index": idx,
                        "step_id": step.step_id,
                        "outcome": "search_replayed",
                        "hits": hits,
                    }
                )
            elif step.action_kind == "open_popup":
                self._dispatch_host_action("popup.open", step.input_text or "Confirm Dialog")
                executed_steps.append(
                    {"step_index": idx, "step_id": step.step_id, "outcome": "popup_opened"}
                )
            elif step.action_kind == "close_popup":
                self._dispatch_host_action("popup.close", "")
                executed_steps.append(
                    {"step_index": idx, "step_id": step.step_id, "outcome": "popup_closed"}
                )
            elif step.action_kind == "scroll":
                scroll_loc = self._locate_strict(
                    ReplayActionStep(
                        step_id=step.step_id,
                        action_kind="scroll",
                        target_template_id=step.target_template_id or "tpl_virtual_list",
                        target_instance_id=step.target_instance_id or "inst_scroll_0",
                    )
                )
                if not scroll_loc["ok"]:
                    halt_step_index = idx
                    halt_reason = str(scroll_loc["halt_reason"])
                    break
                sb = scroll_loc["bounds"]
                cx = sb["x"] + sb["width"] * 0.5
                cy = sb["y"] + sb["height"] * 0.5
                try:
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {
                            "type": "mouseWheel",
                            "x": cx,
                            "y": cy,
                            "deltaX": 0.0,
                            "deltaY": float(step.scroll_delta_y),
                        },
                    )
                except al.AgentLoopError as exc:
                    halt_step_index = idx
                    halt_reason = f"ACTION_REJECTED:{_format_agent_loop_error(exc)}"
                    break
                executed_steps.append(
                    {"step_index": idx, "step_id": step.step_id, "outcome": "scrolled"}
                )
            elif step.action_kind in ("click_coordinate", "click_semantic", "fill_semantic"):
                loc = self._locate_strict(step)
                if not loc["ok"]:
                    halt_step_index = idx
                    halt_reason = str(loc["halt_reason"])
                    break
                bid = int(loc["backend_node_id"])
                live_bounds = loc["bounds"]

                if step.action_kind == "click_coordinate":
                    if step.bound_bounds is None:
                        halt_step_index = idx
                        halt_reason = "MISSING_BOUND_BOUNDS"
                        break
                    drifted = any(
                        abs(float(live_bounds[k]) - float(step.bound_bounds[k])) > 1.0
                        for k in ("x", "y", "width", "height")
                    )
                    if drifted and step.drift_policy == "fail_on_drift":
                        halt_step_index = idx
                        halt_reason = "COORDINATE_TARGET_DRIFTED"
                        break
                    cx = live_bounds["x"] + live_bounds["width"] * 0.5
                    cy = live_bounds["y"] + live_bounds["height"] * 0.5
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mousePressed", "x": cx, "y": cy, "button": "left"},
                    )
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"},
                    )
                    executed_steps.append(
                        {
                            "step_index": idx,
                            "step_id": step.step_id,
                            "outcome": "relocated_and_clicked"
                            if drifted
                            else "clicked_bound_coords",
                            "drifted": drifted,
                            "clicked_bounds": live_bounds,
                        }
                    )
                elif step.action_kind == "click_semantic":
                    cx = live_bounds["x"] + live_bounds["width"] * 0.5
                    cy = live_bounds["y"] + live_bounds["height"] * 0.5
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mousePressed", "x": cx, "y": cy, "button": "left"},
                    )
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"},
                    )
                    executed_steps.append(
                        {"step_index": idx, "step_id": step.step_id, "outcome": "clicked_semantic"}
                    )
                elif step.action_kind == "fill_semantic":
                    # Replace input text deterministically using real targeted input + host sync
                    cx = live_bounds["x"] + live_bounds["width"] * 0.5
                    cy = live_bounds["y"] + live_bounds["height"] * 0.5
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mousePressed", "x": cx, "y": cy, "button": "left"},
                    )
                    self.session._cdp_call(
                        "Input.dispatchMouseEvent",
                        {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"},
                    )
                    self._dispatch_host_action("input.set_text", "")
                    self.session._cdp_call("Input.insertText", {"text": step.input_text})
                    executed_steps.append(
                        {
                            "step_index": idx,
                            "step_id": step.step_id,
                            "outcome": "filled_semantic",
                            "backend_node_id": bid,
                        }
                    )
            else:
                halt_step_index = idx
                halt_reason = f"UNSUPPORTED_ACTION_KIND:{step.action_kind}"
                break

            if step.expect_ax_substring is not None:
                ax_blob_step = self._collect_ax_text_blob()
                if step.expect_ax_substring not in ax_blob_step:
                    halt_step_index = idx
                    halt_reason = f"STEP_WAIT_ASSERTION_FAILED:{step.expect_ax_substring}"
                    break

        # 4. Final verification: NEVER judge recovery by process liveness alone!
        frame_ok = False
        png_sha = ""
        rgba_sha = ""
        last_fid = -1
        try:
            raw_b64 = self.session._cdp_call("Page.captureScreenshot", {"format": "png"})["data"]
            png_bytes = base64.b64decode(raw_b64)
            receipt = self.session._cdp_call("KovaDev.getLastCaptureReceipt", {})
            frame_ok = (
                len(png_bytes) > 100
                and int(receipt.get("encoded_width", 0)) > 0
                and bool(receipt.get("ok", True))
            )
            png_sha = hashlib.sha256(png_bytes).hexdigest()
            rgba_sha = str(receipt.get("rgba_sha256", ""))
            last_fid = int(receipt.get("frame_id", -1))
        except al.AgentLoopError:
            frame_ok = False

        ax_blob = self._collect_ax_text_blob()
        missing_assertions = [a for a in bundle.final_assertions if a not in ax_blob]
        if halt_reason is None and missing_assertions:
            halt_step_index = len(executed_steps)
            halt_reason = f"FINAL_ASSERTION_FAILED:{missing_assertions}"
        if halt_reason is None and not frame_ok:
            halt_step_index = len(executed_steps)
            halt_reason = "CAPTURE_VERIFICATION_FAILED"

        snap_now = self._read_host_snapshot()
        business_state = {
            "button_clicks": int(snap_now.get("button_clicks", 0)),
            "input_text": str(snap_now.get("input_text", "")),
            "popup_open": bool(snap_now.get("popup_open", False)),
            "search_query": search_state["query"],
            "search_results": list(search_state["results"]),
        }
        scroll_y = round(float(snap_now.get("scroll_y", 0.0)), 3)
        bar_after = self.session._cdp_call("KovaDev.waitForFrameBarrier", {"mode": "latest"})
        elapsed_ms = round((time.perf_counter_ns() - t0) / 1e6, 3)
        verified = halt_reason is None and frame_ok and len(missing_assertions) == 0

        return {
            "status": "verified" if verified else "halted",
            "verified": verified,
            "scenario_id": bundle.scenario_id,
            "fixture_id": bundle.fixture_id,
            "application_run_id": self.session.namespace.application_run_id,
            "build_identity": str(bar_after.get("build_identity", bar.get("build_identity", ""))),
            "executed_steps": executed_steps,
            "halt_step_index": halt_step_index,
            "halt_reason": halt_reason,
            "reset_transient_states": reset_transients,
            "unsupported_transient_catalog": list(UNSUPPORTED_TRANSIENT_STATES),
            "business_state": copy.deepcopy(business_state),
            "scroll": {"x": 0.0, "y": scroll_y},
            "frame_id": last_fid,
            "png_sha256": png_sha,
            "rgba_sha256": rgba_sha,
            "request_evidence": list(self.mock_rpc.call_log),
            "elapsed_ms": elapsed_ms,
        }


def verify_dual_hot_and_clean(
    session: al.AgentUiDevLoopSession,
    fixture: FixtureBaselineSpec,
    *,
    updated_source_revision: str,
    updated_build_identity: str,
    candidate_sha256: str = "",
    bundle: ScenarioReplayBundle,
    canned_get_responses: dict[str, list[str]] | None = None,
) -> dict[str, Any]:
    """Runs `bundle` on both (1) an updated/reloaded live instance and (2) a fresh clean-restarted
    process generation, returning both verified receipts and an explainable structured diff.
    """
    # Run 1: Hot update to updated_build_identity -> enter fixture baseline -> replay bundle
    if candidate_sha256:
        session.wait_for_build(mode="exact_build", build_identity=updated_build_identity,
                               include_image=False, include_semantic_delta=False)
    else:
        session._cdp_call(
            "KovaDev.refreshPreserveState",
            {
                "worktreeId": session.namespace.worktree_id,
                "sourceRevision": updated_source_revision,
                "buildIdentity": updated_build_identity,
                "allowResetFallback": True,
            },
        )
    register_and_enter_fixture(session, fixture)
    rpc_hot = DeterministicMockRpc(canned_get_responses=dict(canned_get_responses or {}))
    hot_res = BoundedReplayRunner(session, rpc_hot).execute_bundle(bundle)

    # A restart must open the same artifact from disk. Never patch the cold
    # process with a second hot refresh to force build identity parity.
    restart = session.reload_or_restart(
        mode="clean_restart", source_revision=updated_source_revision,
        candidate=updated_build_identity if candidate_sha256 else "",
    )
    register_and_enter_fixture(session, fixture)
    rpc_cold = DeterministicMockRpc(canned_get_responses=dict(canned_get_responses or {}))
    cold_res = BoundedReplayRunner(session, rpc_cold).execute_bundle(bundle)

    explained_diffs: list[str] = []
    unexplained_regressions: list[str] = []
    if not candidate_sha256 or restart.get("artifact_sha256") != candidate_sha256:
        unexplained_regressions.append("cold_candidate_unverified")
    if hot_res["application_run_id"] == cold_res["application_run_id"]:
        unexplained_regressions.append("cold_process_not_rotated")
    if hot_res["application_run_id"] != cold_res["application_run_id"]:
        explained_diffs.append("application_run_id_rotated_on_clean_restart")
    if hot_res["business_state"] != cold_res["business_state"]:
        unexplained_regressions.append(
            f"business_state_mismatch: hot={hot_res['business_state']} vs cold={cold_res['business_state']}"
        )
    if hot_res["scroll"] != cold_res["scroll"]:
        unexplained_regressions.append(
            f"scroll_mismatch: hot={hot_res['scroll']} vs cold={cold_res['scroll']}"
        )
    for arm, result in (("hot", hot_res), ("cold", cold_res)):
        if result.get("verified") is not True:
            unexplained_regressions.append(f"{arm}_verification_failed")
    if hot_res["verified"] != cold_res["verified"]:
        unexplained_regressions.append(
            f"verdict_mismatch: hot={hot_res['verified']} vs cold={cold_res['verified']}"
        )

    pixel_identical = (
        bool(hot_res["rgba_sha256"])
        and hot_res["rgba_sha256"] == cold_res["rgba_sha256"]
        and hot_res["png_sha256"] == cold_res["png_sha256"]
    )
    if not pixel_identical:
        unexplained_regressions.append(
            f"pixel_mismatch: hot={hot_res['rgba_sha256']} vs cold={cold_res['rgba_sha256']}"
        )

    return {
        "hot_updated_run": hot_res,
        "clean_restarted_run": cold_res,
        "pixel_identical": pixel_identical,
        "business_state_identical": hot_res["business_state"] == cold_res["business_state"],
        "explained_differences": explained_diffs,
        "unexplained_regressions": unexplained_regressions,
    }
