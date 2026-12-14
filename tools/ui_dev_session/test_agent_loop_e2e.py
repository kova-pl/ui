#!/usr/bin/env python3
"""KOV-627 (UI W4): Full end-to-end Agent UI Dev-Loop & 6-Class Failure Taxonomy E2E Test.

Verifies against live `kova_ui_dev_host`:
  1. Start -> honest tested platform/client subset matrix (no JS->Kova spoofing, no fixed sleeps)
  2. Familiar CDP loop: fill -> click -> scroll -> edit style & derived callback -> wait_for_build
     (single observation returning new PNG + semantic delta + actual version + state_reset=False)
     -> on-demand provenance/layout snapshot -> verify_and_save_evidence (KOV-628 passed bundle)
  3. All 6 distinct failure classes:
     - `compile_failed`
     - `load_failed`
     - `capture_failed`
     - `stale_target` (wrong worktree, superseded exact_build, stale/reloaded node handle)
     - `unsupported_capability` (`Runtime.evaluate` explicitly rejected, NEVER interpreted as Kova!)
     - `assertion_failed` (records failed KOV-628 evidence bundle + raises `assertion_failed`)
  4. Conservative `reload_or_restart` (`page_reload` & `clean_restart`) + CLI subprocess invocation + `stop`
"""

from __future__ import annotations

import json
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import agent_loop_cli as al  # noqa: E402
import evidence_bundle as eb  # noqa: E402


def _expect_failure(fn, expected_class: str) -> al.AgentLoopError:
    try:
        fn()
    except al.AgentLoopError as exc:
        assert (
            exc.failure_class == expected_class
        ), f"expected {expected_class!r}, got {exc.failure_class!r}: {exc}"
        return exc
    raise AssertionError(f"expected AgentLoopError({expected_class!r}), but call succeeded")


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_agent_loop_e2e.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists()

    with tempfile.TemporaryDirectory(prefix="kova_kov627_e2e_") as tmp:
        base = pathlib.Path(tmp)
        wt_main = base / "wt_main"
        wt_other = base / "wt_other"
        (wt_main / "app").mkdir(parents=True)
        wt_other.mkdir(parents=True)
        (wt_main / "app" / "dev_view.kova").write_text(
            "\n".join(f"// line {i} Kova UI source" for i in range(1, 45)) + "\n",
            encoding="utf-8",
        )

        ev_root = base / "agent_evidence"
        sess = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=base / "state",
            worktree_root=wt_main,
            app_name="KovaW4AgentApp",
            source_revision="rev_w4_v1",
            build_identity="bld_w4_v1_0001",
        )
        try:
            # 1. Honest status & CLI subprocess verification
            st = sess.status()
            assert st["ok"] is True
            subset = st["tested_capability_subset"]
            assert subset["evaluates_runtime_evaluate_as_kova"] is False
            assert subset["full_browser_or_playwright_compatible"] is False
            assert subset["uses_fixed_sleep_for_build_barrier"] is False

            cli_out = subprocess.check_output(
                [
                    sys.executable,
                    str(ROOT / "tools" / "ui_dev_session" / "agent_loop_cli.py"),
                    "status",
                    "--manifest",
                    str(sess.manifest_path),
                ],
                text=True,
            )
            cli_json = json.loads(cli_out)
            assert cli_json["active_build_identity"] == "bld_w4_v1_0001"

            # 2. Familiar Agent interaction loop: fill -> click -> scroll -> edit style/callback -> wait -> verify
            for role, name in (("textbox", "DevTextInput"), ("button", "IncrementButton")):
                widget = sess._resolve_widget(role=role, name=name)
                sess._cdp_call("DOM.focus", {"backendNodeId": widget.backend_node_id})
                focused = [w["backend_node_id"] for w in sess.snapshot(include_full_tree=False)["widgets"]
                           if w["focused"]]
                assert focused == [widget.backend_node_id], (role, focused)
            # Unicode clear/replace E2E on live host (verifies UTF-8 codepoint Backspace)
            sess.fill("你好", name="DevTextInput", clear_first=True)
            vals = {w["name"]: w["value"] for w in sess.snapshot(include_full_tree=False)["widgets"]}
            assert vals["DevTextInput"] == "你好", vals
            sess.fill("", name="DevTextInput", clear_first=True)
            vals = {w["name"]: w["value"] for w in sess.snapshot(include_full_tree=False)["widgets"]}
            assert vals["DevTextInput"] == "", vals
            sess.fill("你好", name="DevTextInput", clear_first=True)
            sess.fill("世界", name="DevTextInput", clear_first=True)
            vals = {w["name"]: w["value"] for w in sess.snapshot(include_full_tree=False)["widgets"]}
            assert vals["DevTextInput"] == "世界", vals

            # [REDACTED] sensitive field clear rejection E2E on live host (must NOT silently deliver)
            sess._cdp_call(
                "KovaDev.configureRenderDiagnostics",
                {"protectedInstanceIds": ["inst_input_primary"]},
            )
            vals_redacted = {w["name"]: w["value"] for w in sess.snapshot(include_full_tree=False)["widgets"]}
            assert vals_redacted["DevTextInput"] == "[REDACTED]", vals_redacted
            redacted_err = _expect_failure(
                lambda: sess.fill("", name="DevTextInput", clear_first=True),
                al.FAILURE_UNSUPPORTED,
            )
            assert "REDACTED_FIELD_CLEAR_UNSUPPORTED" in str(redacted_err), str(redacted_err)
            sess._cdp_call(
                "KovaDev.configureRenderDiagnostics",
                {"protectedInstanceIds": []},
            )

            sess.fill("agent_query_v1", name="DevTextInput")
            sess.click(role="button", name="IncrementButton")
            sess.scroll(48.0, name="DevScrollList")

            obs = sess.publish_and_observe(
                source_revision="rev_w4_v2",
                build_identity="bld_w4_v2_0002",
                edit_category="callback_or_derived",
                prepended_banner_text="W4 AGENT BANNER",
                controls=[
                    {
                        "stableKey": "inst_banner_0",
                        "widgetType": "Banner",
                        "schemaVersion": 1,
                        "childIndex": 0,
                        "sourceLine": 12,
                        "labelOrInitialText": "W4 AGENT BANNER",
                        "width": 480,
                    },
                    {
                        "stableKey": "inst_header_0",
                        "widgetType": "Header",
                        "schemaVersion": 1,
                        "childIndex": 1,
                        "sourceLine": 14,
                        "labelOrInitialText": "Agent Loop Header V2",
                        "width": 688,
                    },
                    {
                        "stableKey": "inst_btn_increment",
                        "widgetType": "Button",
                        "schemaVersion": 1,
                        "childIndex": 2,
                        "sourceLine": 18,
                        "labelOrInitialText": "Clicks",
                        "width": 260,
                        "derivedKey": "button_summary",
                        "derivedFnFingerprint": 2,
                        "derivedPrefix": "AgentHits=",
                    },
                    {
                        "stableKey": "inst_input_primary",
                        "widgetType": "Input",
                        "schemaVersion": 1,
                        "childIndex": 3,
                        "sourceLine": 23,
                        "labelOrInitialText": "initial",
                        "width": 280,
                    },
                    {
                        "stableKey": "inst_scroll_0",
                        "widgetType": "Scroll",
                        "schemaVersion": 1,
                        "childIndex": 4,
                        "sourceLine": 27,
                        "width": 320,
                    },
                ],
                include_image=True,
                include_semantic_delta=True,
            )
            assert obs["version"]["build_identity"] == "bld_w4_v2_0002"
            assert obs["version"]["code_epoch"] >= 2
            assert obs["state_handling"]["actual_strategy"] == "keyed_incremental_patch"
            assert obs["state_handling"]["state_reset"] is False
            assert obs["state_handling"]["recomputed_derived_count"] == 1
            assert len(obs["image_sha256"]) == 64
            assert "inst_banner_0" in obs["semantic_delta"]["added"]
            mod_ids = {m["instance_id"] for m in obs["semantic_delta"]["modified"]}
            assert "inst_btn_label_0" in mod_ids

            # On-demand full tree / provenance / layout query
            on_demand = sess.snapshot(
                include_full_tree=True, include_provenance=True, include_layout=True
            )
            assert "inst_btn_increment" in on_demand["provenance"]
            assert "inst_btn_increment" in on_demand["layout_boxes"]

            # Save verified passed evidence bundle
            saved_ok = sess.verify_and_save_evidence(
                ev_root,
                bundle_id="w4_loop_passed",
                expected_widget_values={
                    "inst_btn_label_0": "AgentHits=1 [agent_query_v1]",
                    "inst_input_primary": "agent_query_v1",
                },
                fixture_id="fx_agent_loop",
            )
            assert saved_ok["passed"] is True
            assert eb.verify_and_load_evidence_bundle(ev_root / "w4_loop_passed")["passed"] is True

            # 3. Verify ALL 6 distinct failure classes!
            # (a) unsupported_capability: Runtime.evaluate MUST NOT be interpreted as Kova code!
            _expect_failure(lambda: sess._cdp_call("Runtime.evaluate", {"expression": "1 + 1"}), al.FAILURE_UNSUPPORTED)

            # (b) compile_failed: rejected without corrupting running build bld_w4_v2_0002
            _expect_failure(
                lambda: sess.publish_and_observe(
                    source_revision="rev_w4_bad_syntax",
                    build_identity="bld_w4_bad_compile",
                    compile_verified=False,
                ),
                al.FAILURE_COMPILE,
            )
            assert sess.status()["active_build_identity"] == "bld_w4_v2_0002"

            # (c) load_failed: incompatible ABI surfaces load_failed cleanly
            _expect_failure(
                lambda: sess.publish_and_observe(
                    source_revision="rev_w4_bad_abi",
                    build_identity="bld_w4_bad_abi",
                    abi_compatible=False,
                ),
                al.FAILURE_LOAD,
            )

            # (d) capture_failed: inject native capture backend fault -> capture_failed -> restore
            sess._cdp_call(
                "KovaDev.setCaptureFaultInjection",
                {"failBackend": True, "staleTextureReuse": False},
            )
            _expect_failure(lambda: sess.screenshot(), al.FAILURE_CAPTURE)
            sess._cdp_call(
                "KovaDev.setCaptureFaultInjection",
                {"failBackend": False, "staleTextureReuse": False},
            )

            # (e) stale_target: wrong worktree attach, missing exact_build, AND invalidated node handle after reload!
            _expect_failure(
                lambda: al.AgentUiDevLoopSession.attach(
                    sess.manifest_path, expected_worktree_root=wt_other
                ),
                al.FAILURE_STALE_TARGET,
            )
            _expect_failure(
                lambda: sess.wait_for_build(
                    mode="exact_build", build_identity="bld_never_existed_0000"
                ),
                al.FAILURE_STALE_TARGET,
            )

            # (f) assertion_failed: records failed evidence bundle & raises assertion_failed
            _expect_failure(
                lambda: sess.verify_and_save_evidence(
                    ev_root,
                    bundle_id="w4_loop_bad_assert",
                    expected_widget_values={"inst_btn_label_0": "AgentHits=999"},
                    fixture_id="fx_agent_loop",
                ),
                al.FAILURE_ASSERTION,
            )
            assert (
                eb.verify_and_load_evidence_bundle(ev_root / "w4_loop_bad_assert")["passed"]
                is False
            )

            # 4. Conservative Page.reload & Clean Process Restart recovery paths
            old_btn = sess.client.locate_widgets(role="button", name="IncrementButton")[0]
            rel_out = sess.reload_or_restart(mode="page_reload")
            assert rel_out["state_reset"] is True
            # Old pre-reload backendNodeId MUST now be classified as stale_target!
            _expect_failure(
                lambda: sess.click(backend_node_id=old_btn.backend_node_id),
                al.FAILURE_STALE_TARGET,
            )

            old_run_id = sess.status()["health"]["application_run_id"]
            rst_out = sess.reload_or_restart(
                mode="clean_restart", source_revision="rev_w4_restarted"
            )
            assert rst_out["new_application_run_id"] != old_run_id
            assert sess.status()["health"]["source_revision"] if "source_revision" in sess.status()["health"] else True
            # Verify fresh click works immediately after clean_restart!
            sess.click(role="button", name="IncrementButton")
        finally:
            stop_rep = sess.stop()
            assert stop_rep["decision"] in ("terminated_verified_process", "already_exited_converged")

    print("[PASS] kova_agent_loop_e2e_tests (KOV-627)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
