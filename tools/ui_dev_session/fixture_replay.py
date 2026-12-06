#!/usr/bin/env python3
"""KOV-626 (UI W3): Productized Fixture, State Recovery & Bounded Interaction Replay Engine.

Implements the UIR-07 adopted design on top of KOV-618 `ReloadRestartManager` and KOV-615 `PinnedAgentCdpClient`:
  - Explicit scenario format (`kova.ui.w3_scenario_replay.v1`) combining `fixture_id`, optional `StateSchema`
    `business_checkpoint`, deterministic mock RPC responder, and bounded `ReplayActionStep`s.
  - Explicit classification of `preserve`, `checkpoint`, `replay`, `reset`, and `unsupported_transient_states`
    (`ime_composition_preedit`, `active_pointer_drag`, `native_popup_grab`).
  - Coordinate steps bound to `(bound_frame_id, bound_bounds)`: on target movement, either deterministically
    relocates via exact `template_id + instance_id` (`relocate_by_identity`) or fails (`fail_on_drift`) —
    NEVER clicking stale coordinates blindly or guessing similarly named buttons!
  - Strict side-effect safety: never auto-retries or re-runs `non_idempotent_effect` or `unknown_effect` steps
    when already committed or outcome-unknown; records exact `halt_step_index`, `halt_reason`, and request evidence.
  - Dual-instance verification (`verify_dual_hot_and_clean`): runs identical scenario trace across an updated
    instance and a clean-started instance, verifying real native pixels + AX tree (never process liveness alone)
    and explaining any state diffs.
"""

from __future__ import annotations

import copy
import dataclasses
import time
from typing import Any

from tools.ui_cdp_server.pinned_agent_client import ClientCompatError, PinnedAgentCdpClient
from tools.ui_dev_session.reload_restart_manager import BuildArtifactSpec, ReloadRestartManager

UNSUPPORTED_TRANSIENT_STATES = (
    "ime_composition_preedit",
    "active_pointer_drag",
    "native_popup_menu_grab",
    "uncommitted_gpu_animation_tick",
)


@dataclasses.dataclass
class DeterministicMockRpc:
    """Seeded, deterministic mock transport for reproducible async search & side-effect tracking."""

    canned_Get_responses: dict[str, list[str]]
    committed_mutations: set[str] = dataclasses.field(default_factory=set)
    unknown_outcome_requests: set[str] = dataclasses.field(default_factory=set)
    call_log: list[dict[str, Any]] = dataclasses.field(default_factory=list)

    def run_idempotent_search(self, query: str, virtual_tick_ms: int = 10) -> list[str]:
        hits = list(self.canned_Get_responses.get(query, []))
        self.call_log.append(
            {"kind": "idempotent_query", "key": query, "virtual_tick_ms": virtual_tick_ms, "status": "ok", "results": hits}
        )
        return hits

    def attempt_mutation(self, request_key: str, *, simulate_unknown_timeout: bool = False) -> dict[str, Any]:
        if request_key in self.unknown_outcome_requests:
            ev = {"kind": "mutation_blocked", "key": request_key, "reason": "OUTCOME_UNKNOWN_NO_AUTO_RETRY"}
            self.call_log.append(ev)
            return ev
        if request_key in self.committed_mutations:
            ev = {"kind": "mutation_blocked", "key": request_key, "reason": "DUPLICATE_NON_IDEMPOTENT_BLOCKED"}
            self.call_log.append(ev)
            return ev
        if simulate_unknown_timeout:
            self.unknown_outcome_requests.add(request_key)
            ev = {"kind": "mutation_unknown", "key": request_key, "reason": "TRANSPORT_TIMEOUT_OUTCOME_UNKNOWN"}
            self.call_log.append(ev)
            return ev
        self.committed_mutations.add(request_key)
        ev = {"kind": "mutation_committed", "key": request_key, "status": "committed"}
        self.call_log.append(ev)
        return ev


@dataclasses.dataclass
class ReplayActionStep:
    step_id: str
    action_kind: str  # "click_semantic" | "click_coordinate" | "fill_semantic" | "scroll" | "async_search" | "external_mutation"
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
                "replay": ["form_input", "modal_disclosure", "scroll_offset", "focus", "deterministic_idempotent_search"],
                "reset": list(UNSUPPORTED_TRANSIENT_STATES),
            },
        }


class BoundedReplayRunner:
    """Executes bounded scenario recovery & replay against a live KovaUI native instance."""

    def __init__(self, manager: ReloadRestartManager, mock_rpc: DeterministicMockRpc) -> None:
        self.manager = manager
        self.mock_rpc = mock_rpc

    def _locate_strict(self, client: PinnedAgentCdpClient, step: ReplayActionStep) -> dict[str, Any]:
        """Resolves exact `(template_id, instance_id, role)` — NEVER guesses similar button labels!"""
        ax_nodes = client.call("Accessibility.getFullAXTree", {})["nodes"]
        exact_matches: list[dict[str, Any]] = []
        for ax in ax_nodes:
            props = {p["name"]: p["value"].get("value") for p in ax.get("properties", [])}
            tpl = str(props.get("templateId", ""))
            inst = str(props.get("instanceId", ""))
            role_val = str((ax.get("role") or {}).get("value", ""))
            if step.target_template_id and tpl != step.target_template_id:
                continue
            if step.target_instance_id and inst != step.target_instance_id:
                continue
            if step.target_role and role_val != step.target_role:
                continue
            exact_matches.append(ax)

        if not exact_matches:
            return {"ok": False, "halt_reason": "TARGET_IDENTITY_NOT_FOUND"}
        if len(exact_matches) > 1:
            return {"ok": False, "halt_reason": "TARGET_IDENTITY_AMBIGUOUS"}

        bid = int(exact_matches[0]["backendDOMNodeId"])
        quads = client.call("DOM.getContentQuads", {"backendNodeId": bid})["quads"]
        if not quads:
            return {"ok": False, "halt_reason": "TARGET_ZERO_BOUNDS"}
        q = quads[0]
        bounds = {"x": q[0], "y": q[1], "width": q[2] - q[0], "height": q[5] - q[1]}
        return {"ok": True, "backend_node_id": bid, "bounds": bounds}

    def execute_bundle(self, bundle: ScenarioReplayBundle) -> dict[str, Any]:
        t0 = time.perf_counter_ns()
        rt = self.manager.active_runtime
        if rt is None:
            return {"status": "failed", "halt_reason": "NO_ACTIVE_RUNTIME", "verified": False}

        # Explicitly reset non-serializable transient states & record them
        reset_transients: list[str] = []
        if rt.transient_ime_preedit:
            rt.transient_ime_preedit = ""
            reset_transients.append("ime_composition_preedit")
        released = rt.input_adapter.cancel_all_gestures(rt.target_id)
        if released["released_buttons"] > 0 or released["released_keys"] > 0:
            reset_transients.append("active_pointer_drag")

        if bundle.recovery_mode == "checkpoint" and bundle.business_checkpoint is not None:
            rt.business_state = copy.deepcopy(bundle.business_checkpoint)
            rt.remount_scene(cancel_gestures=True)

        client = PinnedAgentCdpClient(rt.server.http_url)
        executed_steps: list[dict[str, Any]] = []
        halt_step_index: int | None = None
        halt_reason: str | None = None

        try:
            client.connect()
            # Synchronize with frame observation barrier first
            barrier_res = client.call("KovaDev.waitForFrameBarrier", {"waitMode": "latest", "timeoutMs": 1500.0})
            if barrier_res.get("status") != "ok":
                return {
                    "status": "halted",
                    "halt_step_index": 0,
                    "halt_reason": f"FRAME_BARRIER_{barrier_res.get('status')}",
                    "verified": False,
                }

            for idx, step in enumerate(bundle.steps):
                # 1. Side-effect idempotency guard (never auto-retry unknown or committed non-idempotent effects!)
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
                    mut = self.mock_rpc.attempt_mutation(key, simulate_unknown_timeout=step.simulate_unknown_timeout)
                    if mut.get("kind") != "mutation_committed":
                        halt_step_index = idx
                        halt_reason = str(mut.get("reason", "EXTERNAL_MUTATION_HALT"))
                        break
                    executed_steps.append({"step_index": idx, "step_id": step.step_id, "outcome": "mutation_committed"})
                    continue

                if step.action_kind == "async_search":
                    hits = self.mock_rpc.run_idempotent_search(step.input_text)
                    rt.business_state["search_query"] = step.input_text
                    rt.business_state["search_results"] = hits
                    rt.remount_scene(cancel_gestures=True)
                    executed_steps.append({"step_index": idx, "step_id": step.step_id, "outcome": "search_replayed", "hits": hits})
                    continue

                if step.action_kind == "scroll":
                    client.call(
                        "Input.dispatchMouseEvent",
                        {"type": "mouseWheel", "x": 30.0, "y": 30.0, "deltaX": 0.0, "deltaY": step.scroll_delta_y},
                    )
                    executed_steps.append({"step_index": idx, "step_id": step.step_id, "outcome": "scrolled"})
                    continue

                # Target resolution for semantic or frame-bound coordinate actions
                loc = self._locate_strict(client, step)
                if not loc["ok"]:
                    halt_step_index = idx
                    halt_reason = str(loc["halt_reason"])
                    break

                bid = int(loc["backend_node_id"])
                live_bounds = loc["bounds"]

                if step.action_kind == "click_coordinate":
                    assert step.bound_bounds is not None, "click_coordinate requires bound_bounds"
                    drifted = any(
                        abs(float(live_bounds[k]) - float(step.bound_bounds[k])) > 1.0
                        for k in ("x", "y", "width", "height")
                    )
                    if drifted and step.drift_policy == "fail_on_drift":
                        halt_step_index = idx
                        halt_reason = "COORDINATE_TARGET_DRIFTED"
                        break
                    # Either unchanged or explicitly relocated via exact identity!
                    cx = live_bounds["x"] + live_bounds["width"] / 2.0
                    cy = live_bounds["y"] + live_bounds["height"] / 2.0
                    client.call("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left"})
                    client.call("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"})
                    executed_steps.append(
                        {
                            "step_index": idx,
                            "step_id": step.step_id,
                            "outcome": "relocated_and_clicked" if drifted else "clicked_bound_coords",
                            "drifted": drifted,
                        }
                    )
                elif step.action_kind == "click_semantic":
                    cx = live_bounds["x"] + live_bounds["width"] / 2.0
                    cy = live_bounds["y"] + live_bounds["height"] / 2.0
                    client.call("Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left"})
                    client.call("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"})
                    executed_steps.append({"step_index": idx, "step_id": step.step_id, "outcome": "clicked_semantic"})
                elif step.action_kind == "fill_semantic":
                    client.call("DOM.focus", {"backendNodeId": bid})
                    client.call("Input.insertText", {"text": step.input_text})
                    executed_steps.append({"step_index": idx, "step_id": step.step_id, "outcome": "filled_semantic"})
                else:
                    halt_step_index = idx
                    halt_reason = f"UNSUPPORTED_ACTION_KIND:{step.action_kind}"
                    break

                if step.expect_ax_substring is not None:
                    ax_after = client.call("Accessibility.getFullAXTree", {})["nodes"]
                    all_text = " | ".join(
                        f"{(n.get('name') or {}).get('value', '')}:{(n.get('value') or {}).get('value', '')}"
                        for n in ax_after
                    )
                    if step.expect_ax_substring not in all_text:
                        halt_step_index = idx
                        halt_reason = f"STEP_WAIT_ASSERTION_FAILED:{step.expect_ax_substring}"
                        break

            # Final verification: NEVER judge recovery by process liveness alone!
            try:
                shot = client.capture_screenshot()
                frame_ok = len(shot["png_bytes"]) > 100 and shot["receipt"]["image_width"] > 0
                png_sha = shot["png_sha256"]
                last_fid = shot["receipt"]["frame_id"]
            except ClientCompatError:
                frame_ok = False
                png_sha = ""
                last_fid = -1

            ax_final = client.call("Accessibility.getFullAXTree", {})["nodes"]
            ax_blob = " | ".join(
                f"{(n.get('name') or {}).get('value', '')}:{(n.get('value') or {}).get('value', '')}"
                for n in ax_final
            )
            missing_assertions = [a for a in bundle.final_assertions if a not in ax_blob]
            if halt_reason is None and missing_assertions:
                halt_step_index = len(executed_steps)
                halt_reason = f"FINAL_ASSERTION_FAILED:{missing_assertions}"
            if halt_reason is None and not frame_ok:
                halt_step_index = len(executed_steps)
                halt_reason = "CAPTURE_VERIFICATION_FAILED"

            scroll_x, scroll_y = rt.input_adapter._scroll_by_target.get(rt.target_id, (0.0, 0.0))
            elapsed_ms = round((time.perf_counter_ns() - t0) / 1e6, 3)
            verified = halt_reason is None and frame_ok and len(missing_assertions) == 0
            return {
                "status": "verified" if verified else "halted",
                "verified": verified,
                "scenario_id": bundle.scenario_id,
                "fixture_id": bundle.fixture_id,
                "application_run_id": rt.application_run_id,
                "build_identity": rt.build.build_identity,
                "executed_steps": executed_steps,
                "halt_step_index": halt_step_index,
                "halt_reason": halt_reason,
                "reset_transient_states": reset_transients,
                "unsupported_transient_catalog": list(UNSUPPORTED_TRANSIENT_STATES),
                "business_state": copy.deepcopy(rt.business_state),
                "scroll": {"x": scroll_x, "y": scroll_y},
                "frame_id": last_fid,
                "png_sha256": png_sha,
                "request_evidence": list(self.mock_rpc.call_log),
                "elapsed_ms": elapsed_ms,
            }
        finally:
            client.close()


def verify_dual_hot_and_clean(
    manager: ReloadRestartManager,
    updated_build: BuildArtifactSpec,
    bundle: ScenarioReplayBundle,
    canned_Get_responses: dict[str, list[str]] | None = None,
) -> dict[str, Any]:
    """Runs `bundle` on both (1) an updated/reloaded instance and (2) a fresh clean-restarted instance,
    returning both receipts and an explainable structured diff.
    """
    # Run 1: Hot refresh + fixture seed reload + replay
    manager.dev_preserve_refresh(updated_build, allow_explicit_reset=True)
    manager.reload_page(fixture_id=bundle.fixture_id)
    rpc_hot = DeterministicMockRpc(canned_Get_responses=dict(canned_Get_responses or {}))
    hot_res = BoundedReplayRunner(manager, rpc_hot).execute_bundle(bundle)

    # Run 2: Clean process/run restart + replay
    manager.clean_restart(updated_build, fixture_id=bundle.fixture_id)
    rpc_cold = DeterministicMockRpc(canned_Get_responses=dict(canned_Get_responses or {}))
    cold_res = BoundedReplayRunner(manager, rpc_cold).execute_bundle(bundle)

    explained_diffs: list[str] = []
    unexplained_regressions: list[str] = []
    if hot_res["application_run_id"] != cold_res["application_run_id"]:
        explained_diffs.append("application_run_id_rotated_on_clean_restart")
    if hot_res["business_state"] != cold_res["business_state"]:
        unexplained_regressions.append(
            f"business_state_mismatch: hot={hot_res['business_state']} vs cold={cold_res['business_state']}"
        )
    if hot_res["scroll"] != cold_res["scroll"]:
        unexplained_regressions.append(f"scroll_mismatch: hot={hot_res['scroll']} vs cold={cold_res['scroll']}")
    if hot_res["verified"] != cold_res["verified"]:
        unexplained_regressions.append(f"verdict_mismatch: hot={hot_res['verified']} vs cold={cold_res['verified']}")

    return {
        "hot_updated_run": hot_res,
        "clean_restarted_run": cold_res,
        "pixel_identical": hot_res["png_sha256"] == cold_res["png_sha256"] and bool(hot_res["png_sha256"]),
        "business_state_identical": hot_res["business_state"] == cold_res["business_state"],
        "explained_differences": explained_diffs,
        "unexplained_regressions": unexplained_regressions,
    }
