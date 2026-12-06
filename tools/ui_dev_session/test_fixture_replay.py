#!/usr/bin/env python3
"""KOV-626 (UI W3): GTK3/X11 Regression Suite for Productized Fixture, Recovery & Bounded Replay."""

from __future__ import annotations

import pathlib
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.fixture_replay import (  # noqa: E402
    BoundedReplayRunner,
    DeterministicMockRpc,
    ReplayActionStep,
    ScenarioReplayBundle,
    verify_dual_hot_and_clean,
)
from tools.ui_dev_session.reload_restart_manager import (  # noqa: E402
    BuildArtifactSpec,
    FixtureSpec,
    ReloadRestartManager,
)


def main() -> int:
    checks = 0
    with tempfile.TemporaryDirectory() as wt:
        mgr = ReloadRestartManager(wt)
        try:
            fix = FixtureSpec(
                fixture_id="w3_order_workspace_v1",
                entry_route="/workspace",
                worktree_root=wt,
                state_schema_version=1,
                initial_business_state={"count": 0, "draft_text": "", "modal_open": False},
            )
            mgr.register_fixture(fix)
            bld1 = BuildArtifactSpec("bld_w3_v1", "7d12709", wt, code_epoch=1, button_prefix="Confirm")
            bld2 = BuildArtifactSpec("bld_w3_v2", "7d12709_v2", wt, code_epoch=2, button_prefix="Confirm")
            mgr.boot_fixture(bld1, "w3_order_workspace_v1")

            # 1. Dual verification (hot update vs clean restart) of form + async search + scroll + modal
            bundle_ok = ScenarioReplayBundle(
                scenario_id="scen_form_modal_scroll_search",
                fixture_id="w3_order_workspace_v1",
                recovery_mode="replay",
                steps=[
                    ReplayActionStep(
                        step_id="s1_click_btn",
                        action_kind="click_semantic",
                        target_template_id="tpl_primary_btn",
                        target_instance_id="inst_primary_btn",
                        expect_ax_substring="Confirm (1)",
                    ),
                    ReplayActionStep(
                        step_id="s2_fill_draft",
                        action_kind="fill_semantic",
                        target_template_id="tpl_draft_input",
                        input_text="kovar-ui-w3",
                        expect_ax_substring="kovar-ui-w3",
                    ),
                    ReplayActionStep(
                        step_id="s3_async_search",
                        action_kind="async_search",
                        idempotency="idempotent_query",
                        input_text="kovar",
                    ),
                    ReplayActionStep(
                        step_id="s4_open_modal",
                        action_kind="click_semantic",
                        target_template_id="tpl_toggle_modal",
                        expect_ax_substring="Confirm Dialog",
                    ),
                    ReplayActionStep(
                        step_id="s5_scroll",
                        action_kind="scroll",
                        scroll_delta_y=64.0,
                    ),
                ],
                final_assertions=["Confirm (1)", "kovar-ui-w3", "Confirm Dialog"],
            )

            dual = verify_dual_hot_and_clean(
                mgr,
                bld2,
                bundle_ok,
                canned_Get_responses={"kovar": ["item_alpha", "item_beta"]},
            )
            assert dual["hot_updated_run"]["verified"] is True
            assert dual["clean_restarted_run"]["verified"] is True
            assert dual["business_state_identical"] is True
            assert dual["pixel_identical"] is True
            assert dual["unexplained_regressions"] == []
            assert "application_run_id_rotated_on_clean_restart" in dual["explained_differences"]
            assert dual["clean_restarted_run"]["business_state"]["search_results"] == ["item_alpha", "item_beta"]
            assert dual["clean_restarted_run"]["scroll"]["y"] == 64.0
            checks += 8

            # 2. Coordinate action bound to stale layout bounds:
            #    (a) `fail_on_drift` halts cleanly with COORDINATE_TARGET_DRIFTED;
            #    (b) `relocate_by_identity` re-anchors via exact template_id + instance_id and succeeds!
            mgr.reload_page()
            drift_fail_bundle = ScenarioReplayBundle(
                scenario_id="scen_coord_drift_fail",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    ReplayActionStep(
                        step_id="c_stale",
                        action_kind="click_coordinate",
                        target_template_id="tpl_primary_btn",
                        target_instance_id="inst_primary_btn",
                        bound_frame_id=1,
                        bound_bounds={"x": 200.0, "y": 200.0, "width": 180.0, "height": 40.0},
                        drift_policy="fail_on_drift",
                    )
                ],
            )
            r_drift_fail = BoundedReplayRunner(mgr, DeterministicMockRpc({})).execute_bundle(drift_fail_bundle)
            assert r_drift_fail["verified"] is False
            assert r_drift_fail["halt_step_index"] == 0
            assert r_drift_fail["halt_reason"] == "COORDINATE_TARGET_DRIFTED"
            checks += 3

            mgr.reload_page()
            drift_reloc_bundle = ScenarioReplayBundle(
                scenario_id="scen_coord_drift_relocate",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    ReplayActionStep(
                        step_id="c_reloc",
                        action_kind="click_coordinate",
                        target_template_id="tpl_primary_btn",
                        target_instance_id="inst_primary_btn",
                        bound_frame_id=1,
                        bound_bounds={"x": 200.0, "y": 200.0, "width": 180.0, "height": 40.0},
                        drift_policy="relocate_by_identity",
                    )
                ],
                final_assertions=["Confirm (1)"],
            )
            r_drift_reloc = BoundedReplayRunner(mgr, DeterministicMockRpc({})).execute_bundle(drift_reloc_bundle)
            assert r_drift_reloc["verified"] is True
            assert r_drift_reloc["executed_steps"][0]["outcome"] == "relocated_and_clicked"
            checks += 2

            # 3. Never guess similar buttons when exact template_id is absent
            mgr.reload_page()
            no_guess_bundle = ScenarioReplayBundle(
                scenario_id="scen_no_similar_button_guess",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    ReplayActionStep(
                        step_id="missing_btn",
                        action_kind="click_semantic",
                        target_template_id="tpl_deleted_confirm_btn",
                        target_role="button",
                    )
                ],
            )
            r_no_guess = BoundedReplayRunner(mgr, DeterministicMockRpc({})).execute_bundle(no_guess_bundle)
            assert r_no_guess["verified"] is False
            assert r_no_guess["halt_reason"] == "TARGET_IDENTITY_NOT_FOUND"
            assert mgr.active_runtime is not None and mgr.active_runtime.business_state["count"] == 0
            checks += 3

            # 4. Never auto-retry unknown outcomes or duplicate non-idempotent side effects; record evidence!
            rpc_fx = DeterministicMockRpc({})
            side_effect_bundle = ScenarioReplayBundle(
                scenario_id="scen_non_idempotent_guard",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    ReplayActionStep(
                        step_id="step0_fill",
                        action_kind="fill_semantic",
                        target_template_id="tpl_draft_input",
                        input_text="invoice-7",
                    ),
                    ReplayActionStep(
                        step_id="step1_charge_card",
                        action_kind="external_mutation",
                        idempotency="non_idempotent_effect",
                        request_key="charge_inv_7",
                    ),
                ],
            )
            mgr.reload_page()
            first_exec = BoundedReplayRunner(mgr, rpc_fx).execute_bundle(side_effect_bundle)
            assert first_exec["verified"] is True
            # Second replay with same committed mutation registry MUST halt at step 1 without re-charging!
            mgr.reload_page()
            second_exec = BoundedReplayRunner(mgr, rpc_fx).execute_bundle(side_effect_bundle)
            assert second_exec["verified"] is False
            assert second_exec["halt_step_index"] == 1
            assert second_exec["halt_reason"] == "DUPLICATE_NON_IDEMPOTENT_SIDE_EFFECT_BLOCKED"
            assert any(e.get("reason") == "DUPLICATE_NON_IDEMPOTENT_BLOCKED" for e in second_exec["request_evidence"])
            checks += 5

            # Unknown-outcome timeout also halts and refuses subsequent auto-retry
            rpc_unk = DeterministicMockRpc({})
            unk_bundle = ScenarioReplayBundle(
                scenario_id="scen_unknown_outcome_guard",
                fixture_id="w3_order_workspace_v1",
                steps=[
                    ReplayActionStep(
                        step_id="step0_unknown_mut",
                        action_kind="external_mutation",
                        idempotency="unknown_effect",
                        request_key="webhook_99",
                        simulate_unknown_timeout=True,
                    )
                ],
            )
            mgr.reload_page()
            r_unk1 = BoundedReplayRunner(mgr, rpc_unk).execute_bundle(unk_bundle)
            assert r_unk1["verified"] is False and r_unk1["halt_reason"] == "TRANSPORT_TIMEOUT_OUTCOME_UNKNOWN"
            r_unk2 = BoundedReplayRunner(mgr, rpc_unk).execute_bundle(unk_bundle)
            assert r_unk2["verified"] is False and r_unk2["halt_reason"] == "SIDE_EFFECT_OUTCOME_UNKNOWN_NO_RETRY"
            checks += 4

            # 5. Process alive + broken capture/assertion MUST NOT pass recovery verification,
            #    and transient IME preedit is explicitly reported in reset_transient_states!
            mgr.reload_page()
            assert mgr.active_runtime is not None
            mgr.active_runtime.transient_ime_preedit = "pin'yin"
            fail_assert_bundle = ScenarioReplayBundle(
                scenario_id="scen_not_by_pid_alone",
                fixture_id="w3_order_workspace_v1",
                steps=[],
                final_assertions=["NonExistentExpectedBanner"],
            )
            r_pid = BoundedReplayRunner(mgr, DeterministicMockRpc({})).execute_bundle(fail_assert_bundle)
            assert r_pid["verified"] is False
            assert "FINAL_ASSERTION_FAILED" in str(r_pid["halt_reason"])
            assert "ime_composition_preedit" in r_pid["reset_transient_states"]
            checks += 3

            print(f"test_fixture_replay: {checks} checks PASS")
            return 0
        finally:
            mgr.close()


if __name__ == "__main__":
    raise SystemExit(main())
