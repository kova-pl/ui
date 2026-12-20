#!/usr/bin/env python3
"""KOV-626 (UI W3): Cross-Platform Native Host E2E Suite for Fixture, Recovery & Bounded Replay.

Verifies against live Kova `kova_ui_dev_host` (`linux_gtk4` & `macos_appkit`):
  1. Dual verification (`verify_dual_hot_and_clean`: hot update vs clean process restart) of
     form input + deterministic async search + modal popup + scroll -> 100% RGBA/PNG pixel parity,
     identical business state & scroll offset, and explainable `application_run_id` rotation.
  2. Explicit `StateSchema` `business_checkpoint` recovery (`recovery_mode="checkpoint"`).
  3. Frame-bound coordinate action after real layout shift (`prependedBannerText` shifts button
     down by +28 px in Y):
       - `fail_on_drift` halts cleanly at `halt_step_index == 0` with `COORDINATE_TARGET_DRIFTED`;
       - `relocate_by_identity` re-anchors via exact `(template_id, instance_id)` and clicks!
  4. Zero similar-button guessing when exact `template_id` is absent (`TARGET_IDENTITY_NOT_FOUND`).
  5. Strict non-idempotent & unknown-outcome side-effect guards (never auto-retries; preserves
     exact `halt_step_index`, `halt_reason`, and `request_evidence`).
  6. Never treats `process_alive` alone as recovery success (both capture faults and failed AX
     assertions fail verification), and explicitly resets hanging pointer gestures & IME preedit.
"""

from __future__ import annotations

import base64
import pathlib
import sys
import tempfile
import types
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import agent_loop_cli as al  # noqa: E402
import edit_batch_builder as ebb  # noqa: E402
import fixture_replay as fr  # noqa: E402



class _FakeReplaySession:
    def __init__(
        self,
        *,
        barrier_error: al.AgentLoopError | None = None,
        scroll_error: al.AgentLoopError | None = None,
    ) -> None:
        self.namespace = types.SimpleNamespace(application_run_id="run_unit_halt_1")
        self.target_id = "target_unit_1"
        self.session_id = "session_unit_1"
        self.http_base = "http://127.0.0.1:0"
        self._barrier_error = barrier_error
        self._scroll_error = scroll_error
        self._barrier_calls = 0

    def _cdp_call(self, method: str, params: dict) -> dict:
        if method == "KovaDev.getGestureState":
            return {"pressedButtonsMask": 0, "pressedKeyCount": 0}
        if method == "KovaDev.waitForFrameBarrier":
            self._barrier_calls += 1
            if self._barrier_error is not None and self._barrier_calls == 1:
                raise self._barrier_error
            return {"build_identity": "bld_unit_halt_1"}
        if method == "DOM.getDocument":
            return {
                "root": {
                    "backendNodeId": 11,
                    "attributes": [
                        "data-kova-template-id",
                        "tpl_virtual_list",
                        "data-kova-instance-id",
                        "inst_scroll_0",
                    ],
                    "children": [],
                }
            }
        if method == "DOM.getContentQuads":
            return {"quads": [[10.0, 20.0, 210.0, 20.0, 210.0, 120.0, 10.0, 120.0]]}
        if method == "Input.dispatchMouseEvent" and params.get("type") == "mouseWheel":
            if self._scroll_error is not None:
                raise self._scroll_error
            return {}
        if method == "Page.captureScreenshot":
            return {"data": base64.b64encode(b"\x89PNG" + b"0" * 128).decode("ascii")}
        if method == "KovaDev.getLastCaptureReceipt":
            return {
                "encoded_width": 320,
                "ok": True,
                "rgba_sha256": "unit_rgba_sha",
                "frame_id": 7,
            }
        if method == "Accessibility.getFullAXTree":
            return {"nodes": []}
        raise AssertionError(f"unexpected CDP call: {method}({params})")


class _UnitReplayRunner(fr.BoundedReplayRunner):
    def _dispatch_host_action(self, action: str, payload: str = "") -> dict:
        return {"ok": True, "action": action, "payload": payload}

    def _read_host_snapshot(self) -> dict:
        return {
            "button_clicks": 0,
            "input_text": "",
            "popup_open": False,
            "scroll_y": 0.0,
        }


class FixtureReplayHaltErrorTests(unittest.TestCase):
    def test_frame_barrier_failure_preserves_failure_class_and_cdp_code(self) -> None:
        sess = _FakeReplaySession(
            barrier_error=al.AgentLoopError(
                al.FAILURE_CAPTURE, "frame barrier timed out", cdp_code=-32004
            )
        )
        bundle = fr.ScenarioReplayBundle(
            scenario_id="scen_unit_barrier_fail_cdp",
            fixture_id="fix_unit",
            steps=[fr.ReplayActionStep(step_id="s0_scroll", action_kind="scroll", scroll_delta_y=32.0)],
        )
        res = _UnitReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(bundle)
        self.assertEqual(res["status"], "halted")
        self.assertIs(res["verified"], False)
        self.assertEqual(res["halt_step_index"], 0)
        self.assertEqual(res["halt_reason"], f"FRAME_BARRIER_FAILED:{al.FAILURE_CAPTURE}:cdp=-32004")

    def test_frame_barrier_failure_without_cdp_code_uses_failure_class(self) -> None:
        sess = _FakeReplaySession(
            barrier_error=al.AgentLoopError(al.FAILURE_LOAD, "host not ready")
        )
        bundle = fr.ScenarioReplayBundle(
            scenario_id="scen_unit_barrier_fail_plain",
            fixture_id="fix_unit",
            steps=[],
        )
        res = _UnitReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(bundle)
        self.assertEqual(res["status"], "halted")
        self.assertIs(res["verified"], False)
        self.assertEqual(res["halt_step_index"], 0)
        self.assertEqual(res["halt_reason"], f"FRAME_BARRIER_FAILED:{al.FAILURE_LOAD}")

    def test_scroll_dispatch_failure_preserves_step_index_and_cdp_code(self) -> None:
        sess = _FakeReplaySession(
            scroll_error=al.AgentLoopError(
                al.FAILURE_STALE_TARGET, "stale scroll target", cdp_code=-32002
            )
        )
        bundle = fr.ScenarioReplayBundle(
            scenario_id="scen_unit_scroll_fail_idx1",
            fixture_id="fix_unit",
            steps=[
                fr.ReplayActionStep(step_id="s0_open", action_kind="open_popup", input_text="Info"),
                fr.ReplayActionStep(step_id="s1_scroll", action_kind="scroll", scroll_delta_y=48.0),
                fr.ReplayActionStep(step_id="s2_close", action_kind="close_popup"),
            ],
        )
        res = _UnitReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(bundle)
        self.assertEqual(res["status"], "halted")
        self.assertIs(res["verified"], False)
        self.assertEqual(res["halt_step_index"], 1)
        self.assertEqual(res["halt_reason"], f"ACTION_REJECTED:{al.FAILURE_STALE_TARGET}:cdp=-32002")
        self.assertEqual([s["step_id"] for s in res["executed_steps"]], ["s0_open"])

    def test_scroll_dispatch_failure_without_cdp_code_at_step_zero(self) -> None:
        sess = _FakeReplaySession(
            scroll_error=al.AgentLoopError(al.FAILURE_UNSUPPORTED, "mouseWheel unsupported")
        )
        bundle = fr.ScenarioReplayBundle(
            scenario_id="scen_unit_scroll_fail_idx0",
            fixture_id="fix_unit",
            steps=[
                fr.ReplayActionStep(step_id="s0_scroll", action_kind="scroll", scroll_delta_y=24.0),
            ],
        )
        res = _UnitReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(bundle)
        self.assertEqual(res["status"], "halted")
        self.assertIs(res["verified"], False)
        self.assertEqual(res["halt_step_index"], 0)
        self.assertEqual(res["halt_reason"], f"ACTION_REJECTED:{al.FAILURE_UNSUPPORTED}")
        self.assertEqual(res["executed_steps"], [])


def run_halt_error_unit_tests() -> int:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(FixtureReplayHaltErrorTests)
    result = unittest.TestResult()
    suite.run(result)
    assert result.wasSuccessful(), f"halt-error unit tests failed: {result.failures + result.errors}"
    return result.testsRun


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_fixture_replay.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing binary: {host_bin}"

    checks = run_halt_error_unit_tests()
    with tempfile.TemporaryDirectory(prefix="kova_kov626_e2e_") as tmp:
        base = pathlib.Path(tmp)
        wt = base / "wt_w3"
        (wt / "app").mkdir(parents=True)
        (wt / "app" / "dev_view.kova").write_text(
            """package app.dev_view
import x.ui
@x.ui.view
pub fn workspace() -> UiNode {
    return Text(TextProps { text: Rx.const("Workspace") })
}
""",
            encoding="utf-8",
        )

        sess = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=base / "state",
            worktree_root=wt,
            app_name="KovaW3FixtureApp",
            source_revision="rev_w3_v1",
            build_identity="bld_w3_v1_0001",
        )
        try:
            fix = fr.FixtureBaselineSpec(
                fixture_id="w3_order_workspace_v1",
                entry_route="/workspace",
                initial_clicks=0,
                initial_input_text="",
                initial_scroll_y=0.0,
                initial_popup_open=False,
            )
            fr.register_and_enter_fixture(sess, fix)

            # 1. Dual verification (hot update vs clean restart) of form + async search + popup + scroll
            bundle_ok = fr.ScenarioReplayBundle(
                scenario_id="scen_form_modal_scroll_search",
                fixture_id="w3_order_workspace_v1",
                recovery_mode="replay",
                steps=[
                    fr.ReplayActionStep(
                        step_id="s1_click_btn",
                        action_kind="click_semantic",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                        expect_ax_substring="Clicks: 1",
                    ),
                    fr.ReplayActionStep(
                        step_id="s2_fill_draft",
                        action_kind="fill_semantic",
                        target_template_id="tpl_text_input",
                        target_instance_id="inst_input_primary",
                        input_text="kovar-ui-w3",
                        expect_ax_substring="kovar-ui-w3",
                    ),
                    fr.ReplayActionStep(
                        step_id="s3_async_search",
                        action_kind="async_search",
                        idempotency="idempotent_query",
                        input_text="kovar",
                        expect_ax_substring="Search[kovar]=item_alpha,item_beta",
                    ),
                    fr.ReplayActionStep(
                        step_id="s4_scroll",
                        action_kind="scroll",
                        scroll_delta_y=64.0,
                    ),
                    fr.ReplayActionStep(
                        step_id="s5_open_modal",
                        action_kind="open_popup",
                        input_text="Confirm Dialog",
                        expect_ax_substring="ModalPopup:open",
                    ),
                ],
                final_assertions=[
                    "Clicks: 1",
                    "kovar-ui-w3",
                    "Search[kovar]=item_alpha,item_beta",
                    "ModalPopup:open",
                ],
            )
            assert bundle_ok.to_manifest()["schema"] == "kova.ui.w3_scenario_replay.v1"

            adapter = ebb.UiEditBatchBuildAdapter(sess, view_entry="app/dev_view.kova")
            batch, frozen = adapter.submit_batch(
                declared_files=["app/dev_view.kova"], batch_id="workspace_v2", is_checkpoint=True,
            )
            assert frozen is not None, batch
            ready = adapter.compile_and_register_artifact(batch, frozen)
            assert ready["stage"] == "artifact_ready" and ready["artifactSha256"], ready
            loaded = adapter.load_ready(compose_frame=True)
            assert loaded["frameRefreshed"] and loaded["activeBuildIdentity"] == ready["buildIdentity"], loaded
            dual = fr.verify_dual_hot_and_clean(
                sess,
                fix,
                updated_source_revision=loaded["activeSourceRevision"],
                updated_build_identity=ready["buildIdentity"],
                candidate_sha256=ready["artifactSha256"],
                bundle=bundle_ok,
                canned_get_responses={"kovar": ["item_alpha", "item_beta"]},
            )
            assert dual["hot_updated_run"]["verified"] is True, dual
            assert dual["clean_restarted_run"]["verified"] is True
            assert dual["business_state_identical"] is True
            assert dual["pixel_identical"] is True
            assert dual["unexplained_regressions"] == [], dual["unexplained_regressions"]
            assert "application_run_id_rotated_on_clean_restart" in dual["explained_differences"]
            assert dual["clean_restarted_run"]["business_state"]["search_results"] == [
                "item_alpha",
                "item_beta",
            ]
            assert dual["clean_restarted_run"]["scroll"]["y"] == 64.0
            checks += 9

            # 2. Explicit StateSchema business_checkpoint recovery (`recovery_mode="checkpoint"`)
            cp_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_checkpoint_restore",
                fixture_id="w3_order_workspace_v1",
                recovery_mode="checkpoint",
                business_checkpoint={
                    "entry_route": "/workspace/checkout",
                    "button_clicks": 5,
                    "input_text": "checkpoint_draft",
                    "scroll_y": 32.0,
                    "popup_open": False,
                },
                steps=[
                    fr.ReplayActionStep(
                        step_id="cp_click_once",
                        action_kind="click_semantic",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                        expect_ax_substring="Clicks: 6",
                    )
                ],
                final_assertions=["Clicks: 6", "checkpoint_draft"],
            )
            cp_res = fr.BoundedReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(
                cp_bundle
            )
            assert cp_res["verified"] is True
            assert cp_res["business_state"]["button_clicks"] == 6
            assert cp_res["scroll"]["y"] == 32.0
            checks += 3

            # 3. Frame-bound coordinate action after REAL layout shift (+28px prepended banner):
            fr.register_and_enter_fixture(sess, fix)
            runner = fr.BoundedReplayRunner(sess, fr.DeterministicMockRpc())
            orig_btn_bounds = runner.get_target_bounds(
                template_id="tpl_action_button", instance_id="inst_btn_increment"
            )
            # Prepend banner -> shifts button down in Y by +28 px on both GTK4 and macOS AppKit!
            sess._cdp_call(
                "KovaDev.applyIncrementalRefresh",
                {
                    "sourceRevision": "rev_w3_v3_shifted",
                    "buildIdentity": "bld_w3_v3_shifted",
                    "editCategory": "structure",
                    "prependedBannerText": "W3 LAYOUT SHIFT BANNER",
                },
            )
            shifted_btn_bounds = runner.get_target_bounds(
                template_id="tpl_action_button", instance_id="inst_btn_increment"
            )
            assert shifted_btn_bounds["y"] > orig_btn_bounds["y"] + 10.0

            # (a) fail_on_drift halts cleanly without clicking stale coordinates!
            drift_fail_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_coord_drift_fail",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="c_stale",
                        action_kind="click_coordinate",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                        bound_frame_id=1,
                        bound_bounds=orig_btn_bounds,
                        drift_policy="fail_on_drift",
                    )
                ],
            )
            r_drift_fail = runner.execute_bundle(drift_fail_bundle)
            assert r_drift_fail["verified"] is False
            assert r_drift_fail["halt_step_index"] == 0
            assert r_drift_fail["halt_reason"] == "COORDINATE_TARGET_DRIFTED"
            assert r_drift_fail["business_state"]["button_clicks"] == 0
            checks += 4

            # (b) relocate_by_identity re-anchors via exact template_id + instance_id and clicks!
            drift_reloc_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_coord_drift_relocate",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="c_reloc",
                        action_kind="click_coordinate",
                        target_template_id="tpl_action_button",
                        target_instance_id="inst_btn_increment",
                        bound_frame_id=1,
                        bound_bounds=orig_btn_bounds,
                        drift_policy="relocate_by_identity",
                    )
                ],
                final_assertions=["Clicks: 1"],
            )
            r_drift_reloc = runner.execute_bundle(drift_reloc_bundle)
            assert r_drift_reloc["verified"] is True
            assert r_drift_reloc["executed_steps"][0]["outcome"] == "relocated_and_clicked"
            assert r_drift_reloc["business_state"]["button_clicks"] == 1
            checks += 3

            # 4. Never guess similar buttons (`role="button"`) when exact `template_id` is absent
            fr.register_and_enter_fixture(sess, fix)
            no_guess_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_no_similar_button_guess",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="missing_btn",
                        action_kind="click_semantic",
                        target_template_id="tpl_deleted_confirm_btn",
                        target_role="button",
                    )
                ],
            )
            r_no_guess = fr.BoundedReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(
                no_guess_bundle
            )
            assert r_no_guess["verified"] is False
            assert r_no_guess["halt_reason"] == "TARGET_IDENTITY_NOT_FOUND"
            assert r_no_guess["business_state"]["button_clicks"] == 0
            checks += 3

            # 5. Never auto-retry unknown outcomes or duplicate non-idempotent side effects
            rpc_fx = fr.DeterministicMockRpc()
            side_effect_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_non_idempotent_guard",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="step0_fill",
                        action_kind="fill_semantic",
                        target_template_id="tpl_text_input",
                        target_instance_id="inst_input_primary",
                        input_text="invoice-7",
                    ),
                    fr.ReplayActionStep(
                        step_id="step1_charge_card",
                        action_kind="external_mutation",
                        idempotency="non_idempotent_effect",
                        request_key="charge_inv_7",
                    ),
                ],
            )
            fr.register_and_enter_fixture(sess, fix)
            first_exec = fr.BoundedReplayRunner(sess, rpc_fx).execute_bundle(side_effect_bundle)
            assert first_exec["verified"] is True
            fr.register_and_enter_fixture(sess, fix)
            second_exec = fr.BoundedReplayRunner(sess, rpc_fx).execute_bundle(side_effect_bundle)
            assert second_exec["verified"] is False
            assert second_exec["halt_step_index"] == 1
            assert second_exec["halt_reason"] == "DUPLICATE_NON_IDEMPOTENT_SIDE_EFFECT_BLOCKED"
            assert any(
                e.get("reason") == "DUPLICATE_NON_IDEMPOTENT_BLOCKED"
                for e in second_exec["request_evidence"]
            )
            checks += 5

            rpc_unk = fr.DeterministicMockRpc()
            unk_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_unknown_outcome_guard",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    fr.ReplayActionStep(
                        step_id="step0_unknown_mut",
                        action_kind="external_mutation",
                        idempotency="unknown_effect",
                        request_key="webhook_99",
                        simulate_unknown_timeout=True,
                    )
                ],
            )
            fr.register_and_enter_fixture(sess, fix)
            r_unk1 = fr.BoundedReplayRunner(sess, rpc_unk).execute_bundle(unk_bundle)
            assert (
                r_unk1["verified"] is False
                and r_unk1["halt_reason"] == "TRANSPORT_TIMEOUT_OUTCOME_UNKNOWN"
            )
            r_unk2 = fr.BoundedReplayRunner(sess, rpc_unk).execute_bundle(unk_bundle)
            assert (
                r_unk2["verified"] is False
                and r_unk2["halt_reason"] == "SIDE_EFFECT_OUTCOME_UNKNOWN_NO_RETRY"
            )
            checks += 4

            # 6. Process alive + hanging pointer drag + broken assertion/capture MUST NOT pass,
            #    and both hanging pointer drag & IME preedit are recorded in reset_transient_states!
            fr.register_and_enter_fixture(sess, fix)
            # Leave a real mouse button pressed on the native host before starting recovery
            sess._cdp_call(
                "Input.dispatchMouseEvent",
                {"type": "mousePressed", "x": 10.0, "y": 10.0, "button": "left"},
            )
            fail_assert_bundle = fr.ScenarioReplayBundle(
                scenario_id="scen_not_by_pid_alone",
                fixture_id="w3_order_workspace_v1",
                pending_transient_states=["ime_composition_preedit"],
                steps=[],
                final_assertions=["NonExistentExpectedBanner"],
            )
            r_pid = fr.BoundedReplayRunner(sess, fr.DeterministicMockRpc()).execute_bundle(
                fail_assert_bundle
            )
            assert r_pid["verified"] is False
            assert "FINAL_ASSERTION_FAILED" in str(r_pid["halt_reason"])
            assert "active_pointer_drag" in r_pid["reset_transient_states"]
            assert "ime_composition_preedit" in r_pid["reset_transient_states"]

            # Also verify capture failure fails recovery even when AX assertions pass!
            sess._cdp_call(
                "KovaDev.setCaptureFaultInjection",
                {"failBackend": True, "staleTextureReuse": False},
            )
            r_cap_fail = fr.BoundedReplayRunner(
                sess, fr.DeterministicMockRpc()
            ).execute_bundle(
                fr.ScenarioReplayBundle(
                    scenario_id="scen_capture_fail_not_ok",
                    fixture_id="w3_order_workspace_v1",
                    steps=[],
                )
            )
            sess._cdp_call(
                "KovaDev.setCaptureFaultInjection",
                {"failBackend": False, "staleTextureReuse": False},
            )
            assert r_cap_fail["verified"] is False
            assert r_cap_fail["halt_reason"] == "CAPTURE_VERIFICATION_FAILED"
            checks += 6
        finally:
            sess.stop()

    print(f"[PASS] kova_fixture_replay_tests (KOV-626): {checks} checks PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
