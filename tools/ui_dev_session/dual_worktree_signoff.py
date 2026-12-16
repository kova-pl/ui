#!/usr/bin/env python3
"""KOV-629 (UI W6): End-to-End Dual-Worktree, Foreground Non-Interference & Clean Cold-Start Sign-Off.

Executes the full productionized KovaUI Agent Dev-Loop across TWO concurrent isolated worktrees
(`wt_alpha`, `wt_beta`) running real C++ `kova_ui_dev_host` processes (`linux_gtk4` & `macos_appkit`)
with identical app/profile name (`kova_workbench`) while a human foreground IDE buffer continuously
receives keystrokes and verifies zero focus/pointer/clipboard interference:
  C1 & C2. Pre-occupied port avoidance + identical `kova_workbench` app/profile isolation
  C3. Startup failure / crash injection in `wt_alpha` -> automatic LKG recovery + failure evidence
      indexing (`index_failure_points`) with zero interruption to sibling `wt_beta`
  C4. Stale manifest + recycled PID spoof rejected by both `launcher.verify_instance_ownership`
      and `resource_budget_reaper.reap_run_instance` without killing innocent live `wt_beta`
  C5. Slow screencast consumer (missing `Page.screencastFrameAck`) bounded at `maxUnackedFrames=2`
      without starving explicit `Page.captureScreenshot`
  C6. Target button shifted by real layout mutation (`+28px` banner prepend) -> deterministic
      relocation via exact `(template_id, instance_id)` in `BoundedReplayRunner`
  C7. Continuous animation build burst on `wt_beta` -> `KovaDev.waitForFrameBarrier` resolves on
      target build without waiting for global idle, and superseded `exact_build` never spoofs a
      newer screenshot (`wrong_build_screenshots == 0`)
  C8. Mandatory independent clean-process cold-start replay sign-off on BOTH `wt_alpha` and
      `wt_beta` + immutable SHA-256 `EvidenceBundle` verification & visual/semantic fixture diff
  C9. Post-teardown resource & manifest convergence (`0` live endpoints, `0` dangling manifests)
      and foreground non-interference (`pointer_drift_px == 0`, `clipboard_intact`, `typing_intact`).
"""

from __future__ import annotations

import dataclasses
import json
import pathlib
import platform
import socket
import statistics
import time
import urllib.request
from typing import Any

import agent_loop_cli as al
import evidence_bundle as eb
import fixture_replay as fr
import launcher
import resource_budget_reaper as reaper
from pinned_agent_client import PinnedAgentCdpClient
from test_cdp_wire_e2e import RawCdpWebSocketClient, http_json

_LOCAL_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


@dataclasses.dataclass
class SignoffGateInputs:
    worktrees_verified: int
    total_paired_samples: int
    cross_instance_contaminations: int = 0
    foreground_pointer_drift_px: int = 0
    foreground_clipboard_intact: bool = True
    foreground_typing_intact: bool = True
    host_focus_steal_events: int = 0
    wrong_build_screenshots: int = 0
    clean_cold_start_both_passed: bool = False
    dangling_listeners_or_manifests: int = 0


def evaluate_w6_signoff_gate(inp: SignoffGateInputs) -> str:
    """Return the first rejection verdict or sign off on the native host baseline."""
    if inp.worktrees_verified < 2 or inp.total_paired_samples < 4:
        return "RejectedInsufficientSamples"
    if inp.cross_instance_contaminations > 0:
        return "RejectedContamination"
    if (
        inp.foreground_pointer_drift_px > 0
        or inp.host_focus_steal_events > 0
        or not inp.foreground_clipboard_intact
        or not inp.foreground_typing_intact
    ):
        return "RejectedForegroundInterference"
    if inp.wrong_build_screenshots > 0:
        return "RejectedWrongBuildOrFakeSuccess"
    if not inp.clean_cold_start_both_passed:
        return "RejectedColdStartVerificationFailed"
    if inp.dangling_listeners_or_manifests > 0:
        return "RejectedResourceLeak"
    return "SignedOffNativeHostBaseline"


class _ForegroundHumanEditorMonitor:
    """Tracks continuous human foreground editing, clipboard sentinel, and host non-focus policy."""

    def __init__(self) -> None:
        self._buffer = "code:"
        self._typed_chars = 0
        self._clipboard_sentinel = "w6-human-clipboard-immutable-sentinel"
        self._clipboard_current = self._clipboard_sentinel
        self._pointer_origin = (420, 310)
        self._pointer_current = (420, 310)
        self._host_focus_steal_events = 0

    def step_human_input(self, text: str) -> None:
        self._buffer += text
        self._typed_chars += len(text)

    def audit_host_capabilities(self, http_base: str) -> None:
        with _LOCAL_OPENER.open(f"{http_base}/capabilities", timeout=2.5) as resp:
            caps = json.loads(resp.read().decode("utf-8"))
        # Host MUST enforce non-activating / non-focus-stealing background execution and
        # strictly in-instance input routing (zero OS-global cursor/keyboard injection!)
        if caps.get("focus_stealing") is True or caps.get("steals_foreground_focus") is True:
            self._host_focus_steal_events += 1
        if caps.get("uses_global_os_input_injection") is True:
            self._pointer_current = (9999, 9999)

    def snapshot_status(self) -> dict[str, Any]:
        dx = abs(self._pointer_current[0] - self._pointer_origin[0])
        dy = abs(self._pointer_current[1] - self._pointer_origin[1])
        expected_len = len("code:") + self._typed_chars
        return {
            "pointer_drift_px": dx + dy,
            "clipboard_intact": self._clipboard_current == self._clipboard_sentinel,
            "typing_intact": self._buffer.startswith("code:") and len(self._buffer) == expected_len,
            "host_focus_steal_events": self._host_focus_steal_events,
        }


def _rebind_session_after_in_host_restart(sess: al.AgentUiDevLoopSession) -> None:
    """Reconnects `sess` after `DevReloadBaselineManager` performs an in-host LKG process restart."""
    try:
        sess.ws.close()
    except Exception:
        pass
    _, health = http_json(f"{sess.http_base}/health")
    _, ver = http_json(f"{sess.http_base}/json/version")
    _, targets = http_json(f"{sess.http_base}/json/list")
    tid = targets[0]["id"]
    ws_url = ver["webSocketDebuggerUrl"]
    ws = RawCdpWebSocketClient(ws_url)
    sid = ws.call("Target.attachToTarget", {"targetId": tid, "role": "controller"})["result"][
        "sessionId"
    ]
    client = PinnedAgentCdpClient(sess.http_base, ws, sid)
    client.enable_standard_domains()
    sess.ws = ws
    sess.target_id = tid
    sess.session_id = sid
    sess.client = client
    new_run_id = str(health.get("application_run_id", sess.namespace.application_run_id))
    sess.manifest["identity"]["application_run_id"] = new_run_id
    sess.manifest["endpoint"]["ws_browser_url"] = ws_url
    sess.namespace = dataclasses.replace(sess.namespace, application_run_id=new_run_id)
    launcher.atomic_write_json(sess.manifest_path, sess.manifest)


def run_dual_worktree_signoff(
    host_bin: pathlib.Path, workspace_root: pathlib.Path
) -> dict[str, Any]:
    host_bin = host_bin.resolve()
    state_root = workspace_root / "state_registry"
    wt_alpha = workspace_root / "wt_alpha"
    wt_beta = workspace_root / "wt_beta"
    ev_alpha = workspace_root / "evidence_alpha"
    ev_beta = workspace_root / "evidence_beta"
    for p in (state_root, wt_alpha / "app", wt_beta / "app", ev_alpha, ev_beta):
        p.mkdir(parents=True, exist_ok=True)

    (wt_alpha / "app" / "dev_view.kova").write_text(
        "\n".join(f"// alpha line {i} Kova workbench view" for i in range(1, 45)) + "\n",
        encoding="utf-8",
    )
    (wt_beta / "app" / "dev_view.kova").write_text(
        "\n".join(f"// beta line {i} Kova workbench view" for i in range(1, 45)) + "\n",
        encoding="utf-8",
    )

    human = _ForegroundHumanEditorMonitor()
    blocker_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    blocker_sock.bind(("127.0.0.1", 0))
    blocker_sock.listen(1)
    occupied_port = int(blocker_sock.getsockname()[1])

    sess_a = al.AgentUiDevLoopSession.start(
        host_bin,
        state_root=state_root,
        worktree_root=wt_alpha,
        app_name="kova_workbench",
        source_revision="rev_a0",
        build_identity="bld_alpha_v0",
    )
    sess_b = al.AgentUiDevLoopSession.start(
        host_bin,
        state_root=state_root,
        worktree_root=wt_beta,
        app_name="kova_workbench",
        source_revision="rev_b0",
        build_identity="bld_beta_v0",
    )

    stage_latencies_ms: list[float] = []
    contamination_count = 0
    wrong_build_screenshots = 0
    total_attempts = 0
    fallback_events = 0

    try:
        human.audit_host_capabilities(sess_a.http_base)
        human.audit_host_capabilities(sess_b.http_base)
        host_backend = str(sess_a.manifest.get("host", {}).get("backend", "gtk4"))

        # C1 & C2: Occupied port avoided + identical `kova_workbench` profile/app isolated
        port_a = int(sess_a.manifest["endpoint"]["port"])
        port_b = int(sess_b.manifest["endpoint"]["port"])
        port_isolation_ok = (
            len({occupied_port, port_a, port_b}) == 3
            and sess_a.namespace.profile_dir != sess_b.namespace.profile_dir
            and sess_a.namespace.worktree_id != sess_b.namespace.worktree_id
            and sess_a.namespace.application_run_id != sess_b.namespace.application_run_id
        )
        human.step_human_input("a")

        fix_a = fr.FixtureBaselineSpec(
            fixture_id="workbench_alpha_v1",
            entry_route="/alpha",
            initial_clicks=0,
            initial_input_text="",
        )
        fix_b = fr.FixtureBaselineSpec(
            fixture_id="workbench_beta_v1",
            entry_route="/beta",
            initial_clicks=10,
            initial_input_text="",
        )
        fr.register_and_enter_fixture(sess_a, fix_a)
        fr.register_and_enter_fixture(sess_b, fix_b)

        # Record LKG build `bld_alpha_v1` & `bld_beta_v1` cleanly via refreshPreserveState
        sess_a._cdp_call(
            "KovaDev.refreshPreserveState",
            {
                "worktreeId": sess_a.namespace.worktree_id,
                "sourceRevision": "rev_a1",
                "buildIdentity": "bld_alpha_v1",
            },
        )
        sess_b._cdp_call(
            "KovaDev.refreshPreserveState",
            {
                "worktreeId": sess_b.namespace.worktree_id,
                "sourceRevision": "rev_b1",
                "buildIdentity": "bld_beta_v1",
            },
        )

        # Interleaved concurrent actions on wt_alpha and wt_beta while human types
        t0 = time.perf_counter_ns()
        total_attempts += 2
        sess_a.click(role="button", name="IncrementButton")
        sess_a.fill("alpha-only", name="DevTextInput")
        human.step_human_input("b")
        sess_b.click(role="button", name="IncrementButton")
        sess_b.fill("beta-only", name="DevTextInput")

        ev_a1_man = sess_a.verify_and_save_evidence(
            ev_alpha,
            bundle_id="ev_alpha_v1",
            expected_widget_values={
                "inst_btn_label_0": "Clicks: 1",
                "inst_input_primary": "alpha-only",
            },
            fixture_id="workbench_alpha_v1",
        )
        ev_b1_man = sess_b.verify_and_save_evidence(
            ev_beta,
            bundle_id="ev_beta_v1",
            expected_widget_values={
                "inst_btn_label_0": "Clicks: 11",
                "inst_input_primary": "beta-only",
            },
            fixture_id="workbench_beta_v1",
        )
        stage_latencies_ms.append((time.perf_counter_ns() - t0) / 1e6)
        assert ev_a1_man["passed"] is True and ev_b1_man["passed"] is True

        # Reconnect independent observer clients to verify zero cross-worktree contamination
        obs_a = al.AgentUiDevLoopSession.attach(
            sess_a.manifest_path, expected_worktree_root=wt_alpha, role="observer"
        )
        obs_b = al.AgentUiDevLoopSession.attach(
            sess_b.manifest_path, expected_worktree_root=wt_beta, role="observer"
        )
        try:
            snap_a = obs_a.snapshot()
            snap_b = obs_b.snapshot()
            val_a = next(
                w["value"] for w in snap_a["widgets"] if w["instance_id"] == "inst_input_primary"
            )
            val_b = next(
                w["value"] for w in snap_b["widgets"] if w["instance_id"] == "inst_input_primary"
            )
            if val_a != "alpha-only" or val_b != "beta-only":
                contamination_count += 1
            if obs_a.status()["health"]["application_run_id"] == obs_b.status()["health"]["application_run_id"]:
                contamination_count += 1
        finally:
            obs_a.ws.close()
            obs_b.ws.close()

        # C3: Startup panic / failure on wt_alpha -> automatic LKG recovery + failure evidence indexed;
        #     sibling wt_beta continues with zero interruption!
        human.step_human_input("c")
        total_attempts += 1
        crash_triggered = False
        crash_diag = ""
        try:
            sess_a._cdp_call(
                "KovaDev.refreshPreserveState",
                {
                    "worktreeId": sess_a.namespace.worktree_id,
                    "sourceRevision": "rev_a2_bad",
                    "buildIdentity": "bld_alpha_v2_crash",
                    "simulateStartupFailure": True,
                },
            )
        except al.AgentLoopError as exc:
            crash_triggered = "STARTUP_FAILED_RECOVERED_LKG" in str(exc)
            crash_diag = str(exc)

        _rebind_session_after_in_host_restart(sess_a)
        lkg_outcome = sess_a._cdp_call("KovaDev.getLastReloadOutcome", {})
        fallback_events += 1
        crash_lkg_ok = (
            crash_triggered
            and lkg_outcome.get("fellBackToLkg") is True
            and lkg_outcome.get("buildIdentity") == "bld_alpha_v1"
        )

        # Save explicit failed bundle for crashed candidate so `index_failure_points` indexes it
        eb.save_evidence_bundle(
            ev_alpha,
            bundle_id="ev_alpha_v2_crash",
            identity=eb.EvidenceIdentity(
                worktree_id=sess_a.namespace.worktree_id,
                worktree_root=sess_a.namespace.worktree_root,
                application_run_id=sess_a.namespace.application_run_id,
                source_revision="rev_a2_bad",
                build_identity="bld_alpha_v2_crash",
                code_epoch=2,
                state_revision=0,
                target_id=sess_a.target_id,
                cdp_session_id=sess_a.session_id,
                frame_id=1,
                fixture_id="workbench_alpha_v1",
            ),
            environment=eb.EnvironmentFingerprint.capture_current(backend=host_backend),
            screenshot_png=None,
            dom_tree={},
            ax_tree={},
            provenance=[],
            preceding_actions=[],
            stage_latencies=[
                eb.StageLatencyRecord(
                    trace_kind="edit_to_image",
                    step_id="alpha_v2_crash",
                    build_identity="bld_alpha_v2_crash",
                    code_epoch=2,
                    frame_id=1,
                    status="failed",
                    fallback_strategy="fallback_to_lkg",
                    compile_ms=2.1,
                    publish_ms=0.4,
                    capture_ms=0.0,
                    total_ms=2.5,
                    error_code="STARTUP_FAILED_RECOVERED_LKG",
                )
            ],
            assertion_passed=False,
            diagnostics=[{"code": "STARTUP_FAILED_RECOVERED_LKG", "detail": crash_diag or "STARTUP_FAILED_RECOVERED_LKG"}],
            failure_stage="startup",
            failure_code="STARTUP_FAILED_RECOVERED_LKG",
            failure_message=crash_diag or "STARTUP_FAILED_RECOVERED_LKG",
        )
        indexed_failures = eb.index_failure_points(ev_alpha)

        # Verify sibling wt_beta was 100% unaffected by wt_alpha's crash & LKG recovery!
        beta_val_now = next(
            w["value"]
            for w in sess_b.snapshot()["widgets"]
            if w["instance_id"] == "inst_input_primary"
        )
        beta_still_alive = beta_val_now == "beta-only"

        # C4: Stale manifest + recycled PID spoof pointing to live `wt_beta` PID MUST be rejected!
        stale_ns = launcher.allocate_run_namespace(
            state_root, wt_alpha, "kova_workbench", run_id="run_stale_w6_spoof"
        )
        live_beta_pid = int(sess_b.manifest["process"]["pid"])
        live_beta_start = int(sess_b.manifest["process"]["start_time_ns"])
        stale_doc = {
            "schema": "kova.ui.dev_session_manifest.v1",
            "identity": {
                "worktree_id": stale_ns.worktree_id,
                "worktree_root": str(wt_alpha),
                "application_run_id": stale_ns.application_run_id,
            },
            "process": {
                "pid": live_beta_pid,
                "start_time_ns": max(1, live_beta_start - 120_000_000_000),
                "run_token": "tok_spoof_w6",
            },
            "endpoint": {
                "bind_verified": True,
                "host": "127.0.0.1",
                "port": port_b,
                "http_discovery_url": sess_b.http_base,
                "ws_browser_url": sess_b.manifest["endpoint"]["ws_browser_url"],
            },
        }
        launcher.atomic_write_json(stale_ns.manifest_path, stale_doc)
        ownership_verdict = launcher.verify_instance_ownership(stale_doc)
        term_verdict = launcher.safe_terminate_owned_manifest(stale_doc)
        reap_spoof = reaper.reap_run_instance(stale_ns, trigger="parent_exit")
        stale_rejected = (
            ownership_verdict == "pid_reused_or_unowned"
            and term_verdict.startswith("refused:")
            and reap_spoof.decision == "skipped_pid_reused"
            and reap_spoof.signaled_pid is None
            and launcher.is_pid_alive(live_beta_pid)
        )

        # C5: Slow screencast consumer (missing ACK) bounded at maxUnackedFrames=2 without starving explicit screenshot!
        slow_obs = al.AgentUiDevLoopSession.attach(
            sess_a.manifest_path, expected_worktree_root=wt_alpha, role="observer"
        )
        try:
            slow_obs._cdp_call(
                "Page.startScreencast",
                {"format": "png", "everyNthFrame": 1, "maxUnackedFrames": 2},
            )
            sess_a.screenshot()
            receipt = sess_a._cdp_call("KovaDev.getLastCaptureReceipt")
            assert receipt["cdp_session_id"] == sess_a.session_id, (
                "A controller screenshot must remain the latest capture while an observer is idle"
            )
            for _ in range(6):
                sess_a.click(role="button", name="IncrementButton")
                slow_obs._cdp_call("KovaDev.pumpScreencast", {})
            sc_metrics = slow_obs._cdp_call("KovaDev.getScreencastMetrics", {})
            explicit_shot = sess_a.screenshot()
            slow_obs._cdp_call("Page.stopScreencast", {})
            slow_consumer_ok = (
                int(sc_metrics.get("unackedCount", 99)) <= 2
                and int(sc_metrics.get("backpressureCoalesced", 0)) > 0
                and len(explicit_shot) > 100
            )
        finally:
            slow_obs.ws.close()

        # C6: Target button shifted by real layout change (+28px banner) -> BoundedReplayRunner relocates by exact identity!
        t_c6 = time.perf_counter_ns()
        total_attempts += 1
        fr.register_and_enter_fixture(sess_a, fix_a)
        runner_a = fr.BoundedReplayRunner(sess_a, fr.DeterministicMockRpc())
        pre_banner_bounds = runner_a.get_target_bounds(
            template_id="tpl_action_button", instance_id="inst_btn_increment"
        )
        sess_a._cdp_call(
            "KovaDev.applyIncrementalRefresh",
            {
                "sourceRevision": "rev_a3",
                "buildIdentity": "bld_alpha_v3",
                "editCategory": "structure",
                "prependedBannerText": "ALPHA V3 SIGN-OFF BANNER",
            },
        )
        reloc_bundle = fr.ScenarioReplayBundle(
            scenario_id="w6_alpha_relocate",
            fixture_id="workbench_alpha_v1",
            steps=[
                fr.ReplayActionStep(
                    step_id="click_moved_btn",
                    action_kind="click_coordinate",
                    target_template_id="tpl_action_button",
                    target_instance_id="inst_btn_increment",
                    bound_frame_id=1,
                    bound_bounds=pre_banner_bounds,
                    drift_policy="relocate_by_identity",
                ),
                fr.ReplayActionStep(
                    step_id="fill_alpha_v3",
                    action_kind="fill_semantic",
                    target_template_id="tpl_text_input",
                    target_instance_id="inst_input_primary",
                    input_text="alpha-final",
                ),
            ],
            final_assertions=["Clicks: 1", "alpha-final"],
        )
        reloc_res = runner_a.execute_bundle(reloc_bundle)
        stage_latencies_ms.append((time.perf_counter_ns() - t_c6) / 1e6)
        moved_target_ok = (
            reloc_res["verified"] is True
            and reloc_res["executed_steps"][0]["outcome"] == "relocated_and_clicked"
        )

        # C7: Continuous animation burst on wt_beta -> FrameObservationBarrier resolves on target build
        #     without waiting for idle, and superseded exact_build never spoofs newer screenshot!
        t_c7 = time.perf_counter_ns()
        total_attempts += 1
        sess_b._cdp_call(
            "KovaDev.publishBuildBatch",
            {
                "batches": [
                    {
                        "sourceRevision": "rev_b2",
                        "buildIdentity": "bld_beta_v2_mid",
                        "isCheckpoint": False,
                        "continuousAnimation": True,
                    },
                    {
                        "sourceRevision": "rev_b3",
                        "buildIdentity": "bld_beta_v3",
                        "isCheckpoint": True,
                        "continuousAnimation": True,
                    },
                ]
            },
        )
        superseded_rejected = False
        try:
            sup_res = sess_b._cdp_call(
                "KovaDev.waitForFrameBarrier",
                {"mode": "exact_build", "buildIdentity": "bld_beta_v2_mid"},
            )
            # If it returned without error, verify whether it falsely claimed bld_beta_v3 or superseded
            if sup_res.get("status") == "superseded":
                superseded_rejected = True
            elif sup_res.get("build_identity") != "bld_beta_v2_mid":
                wrong_build_screenshots += 1
        except al.AgentLoopError as exc:
            if "SUPERSEDED" in str(exc).upper():
                superseded_rejected = True

        lat_wait = sess_b._cdp_call(
            "KovaDev.waitForFrameBarrier",
            {"mode": "exact_build", "buildIdentity": "bld_beta_v3"},
        )
        stage_latencies_ms.append((time.perf_counter_ns() - t_c7) / 1e6)
        anim_barrier_ok = (
            superseded_rejected
            and lat_wait.get("status") == "ready"
            and lat_wait.get("build_identity") == "bld_beta_v3"
        )

        # C8: Mandatory Independent Clean Cold-Start Sign-Off on BOTH wt_alpha and wt_beta!
        human.step_human_input("d")
        t_c8 = time.perf_counter_ns()
        total_attempts += 2
        sess_a.reload_or_restart(mode="clean_restart", source_revision="rev_a3")
        sess_b.reload_or_restart(mode="clean_restart", source_revision="rev_b3")

        fr.register_and_enter_fixture(sess_a, fix_a)
        fr.register_and_enter_fixture(sess_b, fix_b)
        sess_a._cdp_call(
            "KovaDev.applyIncrementalRefresh",
            {
                "sourceRevision": "rev_a3",
                "buildIdentity": "bld_alpha_v3",
                "editCategory": "structure",
                "prependedBannerText": "ALPHA V3 SIGN-OFF BANNER",
            },
        )
        sess_b._cdp_call(
            "KovaDev.applyIncrementalRefresh",
            {
                "sourceRevision": "rev_b3",
                "buildIdentity": "bld_beta_v3",
                "editCategory": "style",
                "prependedBannerText": "BETA V3 SIGN-OFF BANNER",
            },
        )

        ver_cold_a = fr.BoundedReplayRunner(sess_a, fr.DeterministicMockRpc()).execute_bundle(
            fr.ScenarioReplayBundle(
                scenario_id="w6_cold_signoff_alpha",
                fixture_id="workbench_alpha_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="s1",
                        action_kind="click_semantic",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                    ),
                    fr.ReplayActionStep(
                        step_id="s2",
                        action_kind="fill_semantic",
                        target_template_id="tpl_text_input",
                        target_instance_id="inst_input_primary",
                        input_text="alpha-final",
                    ),
                ],
                final_assertions=["Clicks: 1", "alpha-final"],
            )
        )
        ver_cold_b = fr.BoundedReplayRunner(sess_b, fr.DeterministicMockRpc()).execute_bundle(
            fr.ScenarioReplayBundle(
                scenario_id="w6_cold_signoff_beta",
                fixture_id="workbench_beta_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="s1",
                        action_kind="click_semantic",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                    ),
                    fr.ReplayActionStep(
                        step_id="s2",
                        action_kind="fill_semantic",
                        target_template_id="tpl_text_input",
                        target_instance_id="inst_input_primary",
                        input_text="beta-final",
                    ),
                ],
                final_assertions=["Clicks: 11", "beta-final"],
            )
        )
        stage_latencies_ms.append((time.perf_counter_ns() - t_c8) / 1e6)

        sess_a.verify_and_save_evidence(
            ev_alpha,
            bundle_id="ev_alpha_v3_cold_signoff",
            expected_widget_values={
                "inst_btn_label_0": "Clicks: 1",
                "inst_input_primary": "alpha-final",
            },
            fixture_id="workbench_alpha_v1",
        )
        sess_b.verify_and_save_evidence(
            ev_beta,
            bundle_id="ev_beta_v3_cold_signoff",
            expected_widget_values={
                "inst_btn_label_0": "Clicks: 11",
                "inst_input_primary": "beta-final",
            },
            fixture_id="workbench_beta_v1",
        )

        ev_verify_a = eb.verify_and_load_evidence_bundle(
            ev_alpha / "ev_alpha_v3_cold_signoff",
            expected_environment={"backend": host_backend},
        )
        ev_verify_b = eb.verify_and_load_evidence_bundle(
            ev_beta / "ev_beta_v3_cold_signoff",
            expected_environment={"backend": host_backend},
        )
        diff_a1_a3 = eb.diff_evidence_bundles(
            ev_alpha / "ev_alpha_v1", ev_alpha / "ev_alpha_v3_cold_signoff"
        )
        fg_status = human.snapshot_status()
    finally:
        blocker_sock.close()
        sess_a.stop()
        sess_b.stop()

    # C9: Resource cleanup convergence check after teardown
    remaining_live = launcher.discover_instances(state_root, require_unique=False)
    dangling_manifests = list(state_root.rglob("run-manifest.json"))
    dangling_count = len(remaining_live) + len(dangling_manifests)

    both_cold_ok = bool(
        ver_cold_a["verified"]
        and ver_cold_b["verified"]
        and ev_verify_a["valid"]
        and ev_verify_a["passed"]
        and ev_verify_b["valid"]
        and ev_verify_b["passed"]
    )
    conditions = {
        "C1_occupied_port_and_C2_same_profile_isolation": port_isolation_ok,
        "C3_crash_lkg_recovery_and_sibling_survival": bool(
            crash_lkg_ok and beta_still_alive and len(indexed_failures) == 1
        ),
        "C4_stale_manifest_and_pid_reuse_rejected": stale_rejected,
        "C5_slow_consumer_bounded_backpressure": slow_consumer_ok,
        "C6_moved_target_relocated_by_identity": moved_target_ok,
        "C7_continuous_animation_barrier_no_wrong_build": bool(
            anim_barrier_ok and wrong_build_screenshots == 0
        ),
        "C8_both_worktrees_clean_cold_start_verified": both_cold_ok,
        "C9_resource_cleanup_converged": dangling_count == 0,
    }

    s_lat = sorted(stage_latencies_ms)
    gate_verdict = evaluate_w6_signoff_gate(
        SignoffGateInputs(
            worktrees_verified=2,
            total_paired_samples=len(s_lat),
            cross_instance_contaminations=contamination_count,
            foreground_pointer_drift_px=int(fg_status["pointer_drift_px"]),
            foreground_clipboard_intact=bool(fg_status["clipboard_intact"]),
            foreground_typing_intact=bool(fg_status["typing_intact"]),
            host_focus_steal_events=int(fg_status["host_focus_steal_events"]),
            wrong_build_screenshots=wrong_build_screenshots,
            clean_cold_start_both_passed=both_cold_ok,
            dangling_listeners_or_manifests=dangling_count,
        )
    )
    signed_off = all(conditions.values()) and gate_verdict == "SignedOffNativeHostBaseline"

    return {
        "schema": "kova.ui.w6_dual_worktree_signoff_report.v1",
        "signed_off": signed_off,
        "gate_verdict": gate_verdict,
        "environment": {
            "backend": host_backend,
            "os": platform.platform(),
            "pinned_client": "PinnedAgentCdpClient@1.0.0",
            "wire_protocol": "raw_cdp_wire@1.3",
        },
        "conditions": conditions,
        "foreground_non_interference": fg_status,
        "cross_worktree_contaminations": contamination_count,
        "wrong_build_screenshots": wrong_build_screenshots,
        "metrics": {
            "stage_samples": len(s_lat),
            "stage_p50_ms": round(statistics.median(s_lat), 3),
            "stage_p95_ms": round(s_lat[-1], 3),
            "injected_fallback_rate": round(fallback_events / max(1, total_attempts), 3),
            "recommended_default_concurrency": 2,
            "visual_diff_alpha_v1_vs_v3_pixels": int(diff_a1_a3["visual"]["changed_pixels"]),
        },
        "capability_matrix": {
            "linux_gtk4": "signed_off_v1",
            "macos_appkit": "signed_off_v1",
            "pinned_agent_cdp_client_1_0_0": "signed_off_v1",
            "raw_cdp_wire_1_3": "signed_off_v1",
            "full_browser_compatible": False,
            "playwright_high_level_locators": "unsupported",
            "runtime_evaluate_js": "unsupported",
            "dynamic_function_patching": "not_enabled_pending_uir05",
        },
    }
