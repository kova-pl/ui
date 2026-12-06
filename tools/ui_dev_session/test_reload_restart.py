#!/usr/bin/env python3
"""KOV-618 (UI F3): GTK3/X11 Regression Suite for Page.reload, Clean Restart & Fixture Baseline."""

from __future__ import annotations

import pathlib
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.pinned_agent_client import ClientCompatError, PinnedAgentCdpClient  # noqa: E402
from tools.ui_dev_session.reload_restart_manager import (  # noqa: E402
    BuildArtifactSpec,
    FixtureSpec,
    ReloadRestartManager,
)


def main() -> int:
    checks = 0
    with tempfile.TemporaryDirectory() as wt_a, tempfile.TemporaryDirectory() as wt_b:
        mgr = ReloadRestartManager(wt_a)
        try:
            fix_main = FixtureSpec(
                fixture_id="checkout_form_v1",
                entry_route="/checkout",
                worktree_root=wt_a,
                state_schema_version=1,
                initial_business_state={"count": 2, "draft_text": "seed-item", "modal_open": False},
            )
            mgr.register_fixture(fix_main)

            bld_v1 = BuildArtifactSpec(
                build_identity="bld_f3_v1",
                source_revision="dc90188",
                worktree_root=wt_a,
                code_epoch=1,
                state_schema_version=1,
                button_prefix="Add",
            )
            boot = mgr.boot_fixture(bld_v1, "checkout_form_v1")
            assert boot["status"] == "ok"
            checks += 1

            client = PinnedAgentCdpClient(boot["http_url"])
            client.connect()

            # Mutate business state + record external side effect + transient IME preedit
            btn = client.locate(template_id="tpl_primary_btn")
            old_btn_bid = btn.backend_node_id
            btn.click()
            client.locate(template_id="tpl_draft_input").fill("-edited")
            mgr.record_external_side_effect("pay_tx_01", "POST /api/orders committed")
            assert mgr.active_runtime is not None
            mgr.active_runtime.transient_ime_preedit = "zhong'wen"
            assert client.locate(template_id="tpl_primary_btn").read_properties()["name"] == "Add (3)"
            assert client.locate(template_id="tpl_draft_input").read_properties()["value"] == "seed-item-edited"
            checks += 2

            # 1. Conservative Page.reload resets fixture seed, retires old nodeId, clears IME,
            #    and explicitly reports external_side_effects_rolled_back=False!
            reload_res = client.call("Page.reload", {})
            assert reload_res["state_reset"] is True
            assert reload_res["external_side_effects_rolled_back"] is False
            assert reload_res["committed_external_effects_count"] == 1
            assert mgr.active_runtime.transient_ime_preedit == ""
            try:
                client.call("DOM.describeNode", {"backendNodeId": old_btn_bid})
                raise AssertionError("Old backendNodeId must be retired after Page.reload")
            except ClientCompatError as exc:
                assert exc.category == "stale_target"
            assert client.locate(template_id="tpl_primary_btn").read_properties()["name"] == "Add (2)"
            assert client.locate(template_id="tpl_draft_input").read_properties()["value"] == "seed-item"
            checks += 6

            # Mutate state again before testing dev_preserve_refresh
            client.locate(template_id="tpl_primary_btn").click()
            client.locate(template_id="tpl_draft_input").fill("-hot")

            # 2. Compile failure leaves active build & live state 100% intact
            bld_bad_compile = BuildArtifactSpec(
                build_identity="bld_f3_broken_compile",
                source_revision="dc90188_dirty",
                worktree_root=wt_a,
                code_epoch=2,
                compile_ok=False,
                compile_diagnostic="E0402: type mismatch in checkout.kova:41",
            )
            r_comp = mgr.dev_preserve_refresh(bld_bad_compile)
            assert r_comp["status"] == "compile_or_validation_failed"
            assert r_comp["active_build_preserved"] is True
            assert r_comp["state_reset"] is False
            assert client.locate(template_id="tpl_draft_input").read_properties()["value"] == "seed-item-hot"
            checks += 4

            # 3. Compatible dev_preserve_refresh updates UI build prefix while preserving business state
            bld_v2_compat = BuildArtifactSpec(
                build_identity="bld_f3_v2",
                source_revision="dc90188_v2",
                worktree_root=wt_a,
                code_epoch=3,
                state_schema_version=1,
                button_prefix="BuyNow",
            )
            r_pres = mgr.dev_preserve_refresh(bld_v2_compat)
            assert r_pres["status"] == "refreshed_state_preserved"
            assert r_pres["state_reset"] is False
            assert client.locate(template_id="tpl_primary_btn").read_properties()["name"] == "BuyNow (3)"
            assert client.locate(template_id="tpl_draft_input").read_properties()["value"] == "seed-item-hot"
            checks += 4

            # 4. Incompatible schema update refuses silent state loss unless explicit reset is authorized
            bld_v3_incompat = BuildArtifactSpec(
                build_identity="bld_f3_v3_schema2",
                source_revision="dc90188_v3",
                worktree_root=wt_a,
                code_epoch=4,
                state_schema_version=2,
                supports_hot_preserve=False,
                button_prefix="Schema2Btn",
            )
            r_blocked = mgr.dev_preserve_refresh(bld_v3_incompat, allow_explicit_reset=False)
            assert r_blocked["status"] == "restart_or_reset_required"
            assert r_blocked["active_build_preserved"] is True
            assert r_blocked["state_reset"] is False
            assert client.locate(template_id="tpl_primary_btn").read_properties()["name"] == "BuyNow (3)"
            checks += 4

            # 5. Clean restart onto bld_v3_incompat invalidates old run/target/client and boots fresh endpoint
            old_run_id = boot["application_run_id"]
            r_clean = mgr.clean_restart(bld_v3_incompat)
            assert r_clean["status"] == "restarted_clean"
            assert r_clean["application_run_id"] != old_run_id
            assert r_clean["state_reset"] is True
            assert r_clean["external_side_effects_rolled_back"] is False
            client.close()

            client2 = PinnedAgentCdpClient(r_clean["http_url"])
            client2.connect()
            assert client2.locate(template_id="tpl_primary_btn").read_properties()["name"] == "Schema2Btn (2)"
            client2.close()
            checks += 5

            # 6. Startup crash on bld_v4_crash automatically recovers onto Last-Known-Good (bld_v3_incompat)
            bld_v4_crash = BuildArtifactSpec(
                build_identity="bld_f3_v4_crash",
                source_revision="dc90188_v4",
                worktree_root=wt_a,
                code_epoch=5,
                state_schema_version=2,
                startup_ok=False,
                startup_diagnostic="PANIC: nil theme resource in init_window()",
            )
            r_lkg = mgr.clean_restart(bld_v4_crash)
            assert r_lkg["status"] == "recovered_via_last_known_good"
            assert r_lkg["fell_back_to_lkg"] is True
            assert r_lkg["active_build_identity"] == "bld_f3_v3_schema2"
            assert r_lkg["state_reset"] is True
            client3 = PinnedAgentCdpClient(r_lkg["http_url"])
            client3.connect()
            shot_lkg = client3.capture_screenshot()
            assert len(shot_lkg["png_bytes"]) > 200
            client3.close()
            checks += 5

            # 7. Cross-worktree build artifact is strictly rejected
            bld_other_wt = BuildArtifactSpec(
                build_identity="bld_other_wt",
                source_revision="other",
                worktree_root=wt_b,
                code_epoch=6,
            )
            r_xwt = mgr.clean_restart(bld_other_wt)
            assert r_xwt["status"] == "rejected_cross_worktree"
            assert r_xwt["error_code"] == "CROSS_WORKTREE_FORBIDDEN"
            checks += 2

            print(f"test_reload_restart: {checks} checks PASS")
            return 0
        finally:
            mgr.close()


if __name__ == "__main__":
    raise SystemExit(main())
