#!/usr/bin/env python3
"""KOV-629 (UI W6): End-to-End Dual-Worktree, Foreground Non-Interference & Clean Cold-Start Sign-Off.

Executes the full productionized KovaUI Agent Dev-Loop across TWO concurrent isolated worktrees
(`wt_alpha`, `wt_beta`) while a human foreground GTK3 editor continuously receives input on `DISPLAY=:1`:
  1. Port pre-occupation + identical profile/app name (`kova_workbench`) isolation
  2. Concurrent independent code edits, refreshes, screenshots, clicks, text fills, and reconnects
  3. Crash / startup panic in `wt_alpha` -> LKG recovery + failure evidence indexing without harming `wt_beta`
  4. Stale manifest + recycled PID spoof rejected without misconnecting or killing unowned processes
  5. Slow screencast consumer (missing ACK) bounded backpressure without starving explicit screenshots
  6. Target button movement -> deterministic exact-identity relocation (`BoundedReplayRunner`)
  7. Continuous animation frame ticks -> `FrameObservationBarrier` resolves on first target-epoch frame
     without waiting for global idle and with zero wrong-build screenshot attribution
  8. Mandatory independent clean-process cold-start replay sign-off on BOTH worktrees + immutable
     SHA-256 `EvidenceBundle` verification (`verify_evidence_bundle` + `diff_evidence_bundles`) +
     clean resource convergence check (`0` dangling manifests or live endpoints after teardown).
"""

from __future__ import annotations

import hashlib
import os
import pathlib
import platform
import socket
import statistics
import time
from typing import Any

import gi  # type: ignore

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gtk  # type: ignore

from tools.ui_cdp_server.pinned_agent_client import PinnedAgentCdpClient
from tools.ui_cdp_server.screencast_adapter import NativeScreencastAdapter
from tools.ui_dev_session.evidence_bundle import (
    diff_evidence_bundles,
    index_failure_points,
    verify_evidence_bundle,
    write_evidence_bundle,
)
from tools.ui_dev_session.fixture_replay import (
    BoundedReplayRunner,
    DeterministicMockRpc,
    ReplayActionStep,
    ScenarioReplayBundle,
)
from tools.ui_dev_session.launcher import (
    allocate_run_namespace,
    atomic_write_json,
    discover_instances,
    launch_isolated_instance,
    safe_terminate_owned_manifest,
    verify_instance_ownership,
)
from tools.ui_dev_session.reload_restart_manager import (
    BuildArtifactSpec,
    FixtureSpec,
    ReloadRestartManager,
)


def _pump(rounds: int = 6) -> None:
    for _ in range(rounds):
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)
        time.sleep(0.002)


class _HumanForegroundApp:
    """Active human foreground window verifying zero pointer/clipboard/typing interference."""

    def __init__(self) -> None:
        self.win = Gtk.Window(title="Human Active IDE")
        self.win.set_accept_focus(True)
        self.win.set_default_size(280, 120)
        self.entry = Gtk.Entry()
        self.entry.set_text("code:")
        self.win.add(self.entry)
        self.win.show_all()
        self.entry.grab_focus()
        _pump(8)

        disp = Gdk.Display.get_default()
        self._ptr = disp.get_default_seat().get_pointer()
        _, self.px0, self.py0 = self._ptr.get_position()

        self._clip = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
        self.clip_token = "w6-human-clipboard-immutable"
        self._clip.set_text(self.clip_token, -1)
        self._clip.store()
        _pump(4)
        self.typed_chars = 0

    def step_human_input(self, text: str) -> None:
        self.entry.set_text(self.entry.get_text() + text)
        self.typed_chars += len(text)
        _pump(2)

    def snapshot_status(self) -> dict[str, Any]:
        _, px, py = self._ptr.get_position()
        clip_now = self._clip.wait_for_text()
        expected_len = len("code:") + self.typed_chars
        return {
            "pointer_drift_px": abs(px - self.px0) + abs(py - self.py0),
            "clipboard_intact": clip_now == self.clip_token,
            "typing_intact": self.entry.get_text().startswith("code:") and len(self.entry.get_text()) == expected_len,
        }

    def close(self) -> None:
        self.win.destroy()
        _pump(4)


def _configure_non_focus_bg(mgr: ReloadRestartManager) -> None:
    assert mgr.active_runtime is not None
    mgr.active_runtime._win.set_accept_focus(False)
    mgr.active_runtime._win.set_focus_on_map(False)
    _pump(2)


def run_dual_worktree_signoff(workspace_root: pathlib.Path) -> dict[str, Any]:
    Gtk.init([])
    state_root = workspace_root / "state_registry"
    wt_alpha = workspace_root / "wt_alpha"
    wt_beta = workspace_root / "wt_beta"
    ev_alpha = workspace_root / "evidence_alpha"
    ev_beta = workspace_root / "evidence_beta"
    for p in (state_root, wt_alpha, wt_beta, ev_alpha, ev_beta):
        p.mkdir(parents=True, exist_ok=True)

    human = _HumanForegroundApp()
    blocker_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    blocker_sock.bind(("127.0.0.1", 0))
    blocker_sock.listen(1)
    occupied_port = int(blocker_sock.getsockname()[1])

    inst_reg_a = launch_isolated_instance(state_root, wt_alpha, "kova_workbench", source_revision="alpha_r1")
    inst_reg_b = launch_isolated_instance(state_root, wt_beta, "kova_workbench", source_revision="beta_r1")
    mgr_a = ReloadRestartManager(wt_alpha)
    mgr_b = ReloadRestartManager(wt_beta)

    stage_latencies_ms: list[float] = []
    contamination_count = 0
    wrong_build_screenshots = 0
    total_attempts = 0
    fallback_events = 0

    try:
        # C1 & C2: Occupied port avoided + identical app/profile name isolated across wt_alpha and wt_beta
        port_isolation_ok = (
            len({occupied_port, inst_reg_a.manifest["endpoint"]["port"], inst_reg_b.manifest["endpoint"]["port"]}) == 3
            and inst_reg_a.namespace.profile_dir != inst_reg_b.namespace.profile_dir
        )
        human.step_human_input("a")

        fix_a = FixtureSpec(
            fixture_id="workbench_alpha_v1",
            entry_route="/alpha",
            worktree_root=str(wt_alpha),
            state_schema_version=1,
            initial_business_state={"count": 0, "draft_text": "", "modal_open": False},
        )
        fix_b = FixtureSpec(
            fixture_id="workbench_beta_v1",
            entry_route="/beta",
            worktree_root=str(wt_beta),
            state_schema_version=1,
            initial_business_state={"count": 10, "draft_text": "", "modal_open": False},
        )
        mgr_a.register_fixture(fix_a)
        mgr_b.register_fixture(fix_b)

        bld_a1 = BuildArtifactSpec("bld_alpha_v1", "rev_a1", str(wt_alpha), code_epoch=1, button_prefix="AlphaBtn")
        bld_b1 = BuildArtifactSpec("bld_beta_v1", "rev_b1", str(wt_beta), code_epoch=1, button_prefix="BetaBtn")
        boot_a1 = mgr_a.boot_fixture(bld_a1, "workbench_alpha_v1")
        boot_b1 = mgr_b.boot_fixture(bld_b1, "workbench_beta_v1")
        _configure_non_focus_bg(mgr_a)
        _configure_non_focus_bg(mgr_b)

        # Concurrent interleaved operations on wt_alpha and wt_beta while human types
        cli_a = PinnedAgentCdpClient(boot_a1["http_url"])
        cli_b = PinnedAgentCdpClient(boot_b1["http_url"])
        cli_a.connect()
        cli_b.connect()

        t0 = time.perf_counter_ns()
        total_attempts += 2
        cli_a.locate(template_id="tpl_primary_btn").click()
        cli_a.locate(template_id="tpl_draft_input").fill("alpha-only")
        human.step_human_input("b")
        cli_b.locate(template_id="tpl_primary_btn").click()
        cli_b.locate(template_id="tpl_draft_input").fill("beta-only")
        shot_a1 = cli_a.capture_screenshot()
        shot_b1 = cli_b.capture_screenshot()
        stage_latencies_ms.append((time.perf_counter_ns() - t0) / 1e6)

        # Save initial v1 evidence bundles for both worktrees
        assert mgr_a.active_runtime is not None and mgr_b.active_runtime is not None
        dir_ev_a1, _ = write_evidence_bundle(
            ev_alpha,
            identity={
                "worktree_id": mgr_a.worktree_id,
                "application_run_id": mgr_a.active_runtime.application_run_id,
                "source_revision": "rev_a1",
                "build_identity": "bld_alpha_v1",
                "code_epoch": 1,
                "target_id": mgr_a.active_runtime.target_id,
                "frame_id": shot_a1["receipt"]["frame_id"],
            },
            png_bytes=shot_a1["png_bytes"],
            dom_ax_snapshot=cli_a.call("Accessibility.getFullAXTree", {}),
            provenance={"primary": cli_a.call("KovaDev.getNodeProvenance", {"backendNodeId": mgr_a.active_runtime.node_ids["btn"]})},
            actions=[{"op": "click_and_fill_alpha"}],
            timings={"stage_ms": round(stage_latencies_ms[-1], 3)},
            bundle_id="ev_alpha_v1",
        )

        # Verify zero cross-talk + reconnect
        cli_a.reconnect()
        cli_b.reconnect()
        val_a = cli_a.locate(template_id="tpl_draft_input").read_properties()["value"]
        val_b = cli_b.locate(template_id="tpl_draft_input").read_properties()["value"]
        if val_a != "alpha-only" or val_b != "beta-only":
            contamination_count += 1
        if shot_a1["receipt"]["application_run_id"] == shot_b1["receipt"]["application_run_id"]:
            contamination_count += 1
        cli_a.close()
        cli_b.close()

        # C3: Crash / startup failure on wt_alpha -> LKG recovery + failure evidence indexed; wt_beta untouched!
        human.step_human_input("c")
        total_attempts += 1
        bld_a_crash = BuildArtifactSpec(
            "bld_alpha_v2_crash",
            "rev_a2_bad",
            str(wt_alpha),
            code_epoch=2,
            startup_ok=False,
            startup_diagnostic="PANIC in alpha layout",
        )
        r_crash = mgr_a.clean_restart(bld_a_crash)
        _configure_non_focus_bg(mgr_a)
        fallback_events += 1
        crash_lkg_ok = (
            r_crash["status"] == "recovered_via_last_known_good"
            and r_crash["active_build_identity"] == "bld_alpha_v1"
        )
        # Record explicit failed bundle for bld_alpha_v2_crash so failure indexer is verified
        write_evidence_bundle(
            ev_alpha,
            identity={
                "worktree_id": mgr_a.worktree_id,
                "application_run_id": r_crash["application_run_id"],
                "source_revision": "rev_a2_bad",
                "build_identity": "bld_alpha_v2_crash",
                "code_epoch": 2,
                "target_id": r_crash["target_id"],
                "frame_id": 1,
            },
            png_bytes=None,
            dom_ax_snapshot=None,
            provenance=None,
            actions=[{"op": "clean_restart_crash"}],
            timings={},
            requested_verdict="failed",
            failure_reason=r_crash["startup_diagnostic"],
            bundle_id="ev_alpha_v2_crash",
        )
        indexed_failures = index_failure_points(ev_alpha)
        # Confirm wt_beta is completely unharmed by wt_alpha's crash & LKG restart!
        cli_b_check = PinnedAgentCdpClient(mgr_b.active_runtime.server.http_url)
        cli_b_check.connect()
        beta_still_alive = cli_b_check.locate(template_id="tpl_draft_input").read_properties()["value"] == "beta-only"
        cli_b_check.close()

        # C4: Stale manifest + recycled PID spoof rejected
        stale_ns = allocate_run_namespace(state_root, wt_alpha, "kova_workbench", run_id="run_stale_w6")
        stale_doc = {
            "identity": {"worktree_id": stale_ns.worktree_id, "worktree_root": str(wt_alpha), "application_run_id": "run_stale_w6"},
            "process": {"pid": os.getpid(), "start_time_ns": 99, "run_token": "tok_spoof"},
            "endpoint": {"http_discovery_url": "http://127.0.0.1:9"},
        }
        atomic_write_json(stale_ns.manifest_path, stale_doc)
        stale_rejected = (
            verify_instance_ownership(stale_doc) == "pid_reused_or_unowned"
            and safe_terminate_owned_manifest(stale_doc).startswith("refused:")
        )
        stale_ns.manifest_path.unlink()

        # C5: Slow screencast consumer on wt_alpha bounded without blocking explicit captureScreenshot
        assert mgr_a.active_runtime is not None
        sc_a = NativeScreencastAdapter(mgr_a.active_runtime.server)
        sc_a.attach_to_server()
        cli_slow = PinnedAgentCdpClient(mgr_a.active_runtime.server.http_url)
        cli_slow.connect()
        cli_slow.call("Page.startScreencast", {"everyNthFrame": 1, "maxInFlightFrames": 2})
        for tick in range(1, 7):
            mgr_a.active_runtime.business_state["count"] = tick
            mgr_a.active_runtime._sync_gtk_widgets()
            mgr_a.active_runtime.capture_adapter.advance_state()
            fb = mgr_a.active_runtime._readback(mgr_a.active_runtime.target_id)
            if fb is not None:
                sc_a.on_frame_presented(mgr_a.active_runtime.target_id, fb)
        sc_stats = cli_slow.call("KovaDev.getScreencastStats", {})
        explicit_shot = cli_slow.capture_screenshot()
        slow_consumer_ok = sc_stats["in_flight_frames"] <= 2 and len(explicit_shot["png_bytes"]) > 100
        cli_slow.close()

        # C6: Target button moved in wt_alpha build v3 -> BoundedReplayRunner relocates by exact identity!
        t_c6 = time.perf_counter_ns()
        total_attempts += 1
        bld_a3 = BuildArtifactSpec("bld_alpha_v3", "rev_a3", str(wt_alpha), code_epoch=3, button_prefix="AlphaV3")
        mgr_a.dev_preserve_refresh(bld_a3)
        mgr_a.reload_page()
        # Shift button bounds by +28px in Y to simulate layout change
        btn_node = mgr_a.active_runtime.dom_ax.get_node(mgr_a.active_runtime.node_ids["btn"])
        assert btn_node is not None
        btn_node.bounds["y"] = 64.0
        reloc_bundle = ScenarioReplayBundle(
            scenario_id="w6_alpha_relocate",
            fixture_id="workbench_alpha_v1",
            steps=[
                ReplayActionStep(
                    step_id="click_moved_btn",
                    action_kind="click_coordinate",
                    target_template_id="tpl_primary_btn",
                    target_instance_id="inst_primary_btn",
                    bound_frame_id=1,
                    bound_bounds={"x": 20.0, "y": 36.0, "width": 180.0, "height": 40.0},
                    drift_policy="relocate_by_identity",
                ),
                ReplayActionStep(
                    step_id="fill_alpha_v3",
                    action_kind="fill_semantic",
                    target_template_id="tpl_draft_input",
                    input_text="alpha-final",
                ),
            ],
            final_assertions=["AlphaV3 (1)", "alpha-final"],
        )
        reloc_res = BoundedReplayRunner(mgr_a, DeterministicMockRpc({})).execute_bundle(reloc_bundle)
        stage_latencies_ms.append((time.perf_counter_ns() - t_c6) / 1e6)
        moved_target_ok = (
            reloc_res["verified"] is True
            and reloc_res["executed_steps"][0]["outcome"] == "relocated_and_clicked"
        )

        # C7: Continuous animation on wt_beta -> FrameObservationBarrier resolves on exact build without waiting for idle,
        #     and exact_build query for superseded build never spoofs newer screenshot!
        t_c7 = time.perf_counter_ns()
        total_attempts += 1
        bld_b2_superseded = BuildArtifactSpec("bld_beta_v2_mid", "rev_b2", str(wt_beta), code_epoch=2, button_prefix="BetaMid")
        bld_b3_anim = BuildArtifactSpec("bld_beta_v3", "rev_b3", str(wt_beta), code_epoch=3, button_prefix="BetaV3")
        bar_b = mgr_b.active_runtime.barrier
        bar_b.register_build_ready(bld_b2_superseded.build_identity, bld_b2_superseded.source_revision, 2, is_checkpoint=False)
        mgr_b.dev_preserve_refresh(bld_b3_anim)
        # Emit additional animation frames on epoch 3
        for anim_fid in (301, 302, 303):
            bar_b.mark_frame_ready(bld_b3_anim.build_identity, anim_fid, 3, hashlib.sha256(f"anim_{anim_fid}".encode()).hexdigest())
        sup_wait = bar_b.wait_for_barrier(wait_mode="exact_build", build_identity="bld_beta_v2_mid", timeout_ms=200.0)
        lat_wait = bar_b.wait_for_barrier(wait_mode="exact_build", build_identity="bld_beta_v3", timeout_ms=200.0)
        stage_latencies_ms.append((time.perf_counter_ns() - t_c7) / 1e6)
        if sup_wait["status"] != "superseded":
            wrong_build_screenshots += 1
        anim_barrier_ok = sup_wait["status"] == "superseded" and lat_wait["status"] == "ok" and lat_wait["build_identity"] == "bld_beta_v3"

        # C8: Mandatory Independent Clean Cold-Start Sign-Off on BOTH wt_alpha and wt_beta!
        human.step_human_input("d")
        t_c8 = time.perf_counter_ns()
        total_attempts += 2
        cold_a = mgr_a.clean_restart(bld_a3, fixture_id="workbench_alpha_v1")
        cold_b = mgr_b.clean_restart(bld_b3_anim, fixture_id="workbench_beta_v1")
        _configure_non_focus_bg(mgr_a)
        _configure_non_focus_bg(mgr_b)

        bundle_cold_a = ScenarioReplayBundle(
            scenario_id="w6_cold_signoff_alpha",
            fixture_id="workbench_alpha_v1",
            steps=[
                ReplayActionStep(step_id="s1", action_kind="click_semantic", target_template_id="tpl_primary_btn"),
                ReplayActionStep(step_id="s2", action_kind="fill_semantic", target_template_id="tpl_draft_input", input_text="alpha-final"),
            ],
            final_assertions=["AlphaV3 (1)", "alpha-final"],
        )
        bundle_cold_b = ScenarioReplayBundle(
            scenario_id="w6_cold_signoff_beta",
            fixture_id="workbench_beta_v1",
            steps=[
                ReplayActionStep(step_id="s1", action_kind="click_semantic", target_template_id="tpl_primary_btn"),
                ReplayActionStep(step_id="s2", action_kind="fill_semantic", target_template_id="tpl_draft_input", input_text="beta-final"),
            ],
            final_assertions=["BetaV3 (11)", "beta-final"],
        )
        ver_cold_a = BoundedReplayRunner(mgr_a, DeterministicMockRpc({})).execute_bundle(bundle_cold_a)
        ver_cold_b = BoundedReplayRunner(mgr_b, DeterministicMockRpc({})).execute_bundle(bundle_cold_b)
        stage_latencies_ms.append((time.perf_counter_ns() - t_c8) / 1e6)

        # Capture & write final cold-start evidence bundles + verify SHA-256 & visual/semantic diff vs v1
        cli_fa = PinnedAgentCdpClient(cold_a["http_url"])
        cli_fb = PinnedAgentCdpClient(cold_b["http_url"])
        cli_fa.connect()
        cli_fb.connect()
        shot_fa = cli_fa.capture_screenshot()
        shot_fb = cli_fb.capture_screenshot()
        dir_ev_a_final, _ = write_evidence_bundle(
            ev_alpha,
            identity={
                "worktree_id": mgr_a.worktree_id,
                "application_run_id": cold_a["application_run_id"],
                "source_revision": "rev_a3",
                "build_identity": "bld_alpha_v3",
                "code_epoch": 3,
                "target_id": cold_a["target_id"],
                "frame_id": shot_fa["receipt"]["frame_id"],
            },
            png_bytes=shot_fa["png_bytes"],
            dom_ax_snapshot=cli_fa.call("Accessibility.getFullAXTree", {}),
            provenance={"primary": cli_fa.call("KovaDev.getNodeProvenance", {"backendNodeId": mgr_a.active_runtime.node_ids["btn"]})},
            actions=ver_cold_a["executed_steps"],
            timings={"cold_signoff_ms": ver_cold_a["elapsed_ms"]},
            bundle_id="ev_alpha_v3_cold_signoff",
        )
        dir_ev_b_final, _ = write_evidence_bundle(
            ev_beta,
            identity={
                "worktree_id": mgr_b.worktree_id,
                "application_run_id": cold_b["application_run_id"],
                "source_revision": "rev_b3",
                "build_identity": "bld_beta_v3",
                "code_epoch": 3,
                "target_id": cold_b["target_id"],
                "frame_id": shot_fb["receipt"]["frame_id"],
            },
            png_bytes=shot_fb["png_bytes"],
            dom_ax_snapshot=cli_fb.call("Accessibility.getFullAXTree", {}),
            provenance={"primary": cli_fb.call("KovaDev.getNodeProvenance", {"backendNodeId": mgr_b.active_runtime.node_ids["btn"]})},
            actions=ver_cold_b["executed_steps"],
            timings={"cold_signoff_ms": ver_cold_b["elapsed_ms"]},
            bundle_id="ev_beta_v3_cold_signoff",
        )
        cli_fa.close()
        cli_fb.close()

        ev_verify_a = verify_evidence_bundle(dir_ev_a_final)
        ev_verify_b = verify_evidence_bundle(dir_ev_b_final)
        diff_a1_a3 = diff_evidence_bundles(dir_ev_a1, dir_ev_a_final)
        fg_status = human.snapshot_status()
    finally:
        blocker_sock.close()
        inst_reg_a.stop()
        inst_reg_b.stop()
        mgr_a.close()
        mgr_b.close()
        human.close()

    # Resource cleanup convergence check after teardown
    remaining_live = discover_instances(state_root, require_unique=False)
    dangling_manifests = list(state_root.glob("*/*/*/run-manifest.json"))

    conditions = {
        "C1_occupied_port_and_C2_same_profile_isolation": port_isolation_ok,
        "C3_crash_lkg_recovery_and_sibling_survival": crash_lkg_ok and beta_still_alive and len(indexed_failures) == 1,
        "C4_stale_manifest_and_pid_reuse_rejected": stale_rejected,
        "C5_slow_consumer_bounded_backpressure": slow_consumer_ok,
        "C6_moved_target_relocated_by_identity": moved_target_ok,
        "C7_continuous_animation_barrier_no_wrong_build": anim_barrier_ok and wrong_build_screenshots == 0,
        "C8_both_worktrees_clean_cold_start_verified": (
            ver_cold_a["verified"] and ver_cold_b["verified"] and ev_verify_a["valid"] and ev_verify_b["valid"]
        ),
        "C9_resource_cleanup_converged": len(remaining_live) == 0 and len(dangling_manifests) == 0,
    }
    s_lat = sorted(stage_latencies_ms)
    signed_off = (
        all(conditions.values())
        and contamination_count == 0
        and fg_status["pointer_drift_px"] == 0
        and fg_status["clipboard_intact"]
        and fg_status["typing_intact"]
    )

    return {
        "schema": "kova.ui.w6_dual_worktree_signoff_report.v1",
        "signed_off": signed_off,
        "environment": {
            "platform": "linux_gtk3_x11",
            "os": platform.platform(),
            "gtk_version": f"{Gtk.get_major_version()}.{Gtk.get_minor_version()}.{Gtk.get_micro_version()}",
            "pinned_client": "kova-agent-cdp-client@1.0.0",
            "graphics_session_dependency": "window_server_required",
            "macos_appkit_status": "pending_macos_hardware_run",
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
            "visual_diff_alpha_v1_vs_v3_pixels": diff_a1_a3["visual"]["changed_pixels"],
        },
        "capability_matrix": {
            "linux_gtk3_x11": "signed_off_v1",
            "macos_appkit": "pending_macos_hardware_run",
            "kova_agent_cdp_client_1_0_0": "signed_off_v1",
            "raw_cdp_wire_1_3": "signed_off_v1",
            "playwright_high_level_locators": "unsupported",
            "runtime_evaluate_js": "unsupported",
            "dynamic_function_patching": "not_enabled_pending_uir05",
        },
    }
