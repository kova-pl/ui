#!/usr/bin/env python3
"""KOV-628 (UI W5): Live native host evidence bundle, provenance immutability, anti-false-pass
& visual/semantic fixture diff E2E regression.
"""

from __future__ import annotations

import json
import pathlib
import stat
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import evidence_bundle as eb  # noqa: E402
import launcher  # noqa: E402
from pinned_agent_client import PinnedAgentCdpClient  # noqa: E402
from test_cdp_wire_e2e import RawCdpWebSocketClient, http_json  # noqa: E402


def _wait_manifest(path: pathlib.Path, timeout: float = 5.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                pass
        time.sleep(0.02)
    raise TimeoutError(f"manifest not published: {path}")


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_evidence_bundle.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists()

    with tempfile.TemporaryDirectory(prefix="kova_kov628_e2e_") as tmp:
        base = pathlib.Path(tmp)
        wt_dir = base / "worktree"
        (wt_dir / "app").mkdir(parents=True)
        src_file = wt_dir / "app" / "dev_view.kova"
        orig_lines = [f"// line {i}: original_v1_button_spec" for i in range(1, 45)]
        orig_lines[17] = 'Button("IncrementButton", width: 180) // V1_ORIG_SOURCE'
        src_file.write_text("\n".join(orig_lines) + "\n", encoding="utf-8")

        ns = launcher.allocate_run_namespace(base / "state", wt_dir, "KovaEvidenceApp", run_id="run_w5_01")
        ev_root = base / "evidence_store"

        proc = subprocess.Popen(
            [
                str(host_bin),
                "--worktree-id",
                ns.worktree_id,
                "--worktree-root",
                ns.worktree_root,
                "--app-name",
                "KovaEvidenceApp",
                "--run-id",
                ns.application_run_id,
                "--source-revision",
                "rev_w5_v1",
                "--build-identity",
                "bld_w5_v1_0001",
                "--profile-dir",
                str(ns.profile_dir),
                "--manifest-path",
                str(ns.manifest_path),
                "--run-token",
                "tok_w5_0001",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            man = _wait_manifest(ns.manifest_path)
            port = man["endpoint"]["port"]
            http_base = f"http://127.0.0.1:{port}"
            _, targets = http_json(f"{http_base}/json/list")
            tid = targets[0]["id"]

            ws = RawCdpWebSocketClient(man["endpoint"]["ws_browser_url"])
            sid = ws.call("Target.attachToTarget", {"targetId": tid, "role": "controller"})["result"][
                "sessionId"
            ]
            client = PinnedAgentCdpClient(http_base, ws, sid)
            client.enable_standard_domains()

            # 1. Capture baseline Bundle V1 from live native host
            bar_v1 = ws.call(
                "KovaDev.waitForFrameBarrier", {"mode": "latest"}, session_id=sid
            )["result"]
            png_v1 = client.capture_png()
            dom_v1 = ws.call("DOM.getDocument", {}, session_id=sid)["result"]
            ax_v1 = ws.call("Accessibility.getFullAXTree", {}, session_id=sid)["result"]
            host_backend = str(man.get("host", {}).get("backend", "gtk4"))
            env = eb.EnvironmentFingerprint.capture_current(backend=host_backend)

            ident_v1 = eb.EvidenceIdentity(
                worktree_id=ns.worktree_id,
                worktree_root=ns.worktree_root,
                application_run_id=ns.application_run_id,
                source_revision=bar_v1["source_revision"],
                build_identity=bar_v1["build_identity"],
                code_epoch=int(bar_v1["code_epoch"]),
                state_revision=int(bar_v1["state_revision"]),
                target_id=tid,
                cdp_session_id=sid,
                frame_id=int(bar_v1["frame_id"]),
                fixture_id="fx_counter_main",
            )
            saved_v1 = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v1_baseline",
                identity=ident_v1,
                environment=env,
                screenshot_png=png_v1,
                dom_tree=dom_v1,
                ax_tree=ax_v1,
                provenance=bar_v1["envelope"]["provenance"],
                preceding_actions=[],
                stage_latencies=[
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="boot_v1",
                        build_identity=ident_v1.build_identity,
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id,
                        status="ok",
                        fallback_strategy="none",
                        compile_ms=4.2,
                        publish_ms=0.5,
                        capture_ms=1.1,
                        total_ms=5.8,
                    )
                ],
                assertion_passed=True,
            )
            assert saved_v1["passed"] is True

            # 2. Mutate workspace source file AFTER saving V1 -> saved V1 provenance MUST NOT change!
            mut_lines = list(orig_lines)
            mut_lines[17] = 'Button("IncrementButton", width: 300) // V2_MUTATED_WORKSPACE'
            src_file.write_text("\n".join(mut_lines) + "\n", encoding="utf-8")

            loaded_v1 = eb.verify_and_load_evidence_bundle(
                ev_root / "bundle_v1_baseline",
                expected_identity={"build_identity": "bld_w5_v1_0001", "target_id": tid},
                expected_environment={"backend": host_backend},
            )
            assert loaded_v1["valid"] is True and loaded_v1["passed"] is True
            btn_prov_v1 = [
                p for p in loaded_v1["frozen_provenance"] if p.get("instance_id") == "inst_btn_increment"
            ][0]
            assert "V1_ORIG_SOURCE" in btn_prov_v1["frozen_snippet"]
            assert "V2_MUTATED_WORKSPACE" not in btn_prov_v1["frozen_snippet"]

            # 3. Perform real click + incremental refresh to V2 and capture Bundle V2 on same fixture
            t0 = time.perf_counter()
            btn_widget = client.locate_widgets(role="button", name="IncrementButton")[0]
            client.click_widget(btn_widget)
            click_ms = (time.perf_counter() - t0) * 1000.0

            t1 = time.perf_counter()
            ref_v2 = ws.call(
                "KovaDev.applyIncrementalRefresh",
                {
                    "sourceRevision": "rev_w5_v2",
                    "buildIdentity": "bld_w5_v2_0002",
                    "editCategory": "style",
                    "prependedBannerText": "V2 EVIDENCE BANNER",
                },
                session_id=sid,
            )["result"]
            edit_ms = (time.perf_counter() - t1) * 1000.0

            png_v2 = client.capture_png()
            dom_v2 = ws.call("DOM.getDocument", {}, session_id=sid)["result"]
            ax_v2 = ws.call("Accessibility.getFullAXTree", {}, session_id=sid)["result"]
            bar_v2 = ref_v2["barrier"]

            ident_v2 = eb.EvidenceIdentity(
                worktree_id=ns.worktree_id,
                worktree_root=ns.worktree_root,
                application_run_id=ns.application_run_id,
                source_revision=bar_v2["sourceRevision"],
                build_identity=bar_v2["buildIdentity"],
                code_epoch=int(bar_v2["codeEpoch"]),
                state_revision=int(bar_v2["stateRevision"]),
                target_id=tid,
                cdp_session_id=sid,
                frame_id=int(bar_v2["frameId"]),
                fixture_id="fx_counter_main",
            )
            eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v2_updated",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=bar_v2["envelope"]["provenance"],
                preceding_actions=[
                    eb.ActionRecord(
                        seq=1,
                        action_kind="click",
                        selector_or_target="role=button,name=IncrementButton",
                        payload_summary="left_click",
                        outcome="delivered",
                        frame_id_after=ident_v2.frame_id,
                        duration_ms=round(click_ms, 3),
                    )
                ],
                stage_latencies=[
                    eb.StageLatencyRecord(
                        trace_kind="input_to_image",
                        step_id="click_1",
                        build_identity=ident_v1.build_identity,
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id + 1,
                        status="ok",
                        fallback_strategy="none",
                        compile_ms=0.0,
                        publish_ms=0.2,
                        capture_ms=0.9,
                        total_ms=max(0.5, round(click_ms, 3)),
                    ),
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="edit_failed_compile",
                        build_identity="bld_w5_bad",
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id + 1,
                        status="failed",
                        fallback_strategy="none",
                        compile_ms=3.1,
                        publish_ms=0.0,
                        capture_ms=0.0,
                        total_ms=3.1,
                        error_code="COMPILE_FAILED",
                    ),
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="edit_v2_fallback",
                        build_identity=ident_v2.build_identity,
                        code_epoch=ident_v2.code_epoch,
                        frame_id=ident_v2.frame_id,
                        status="fallback",
                        fallback_strategy="clean_reset_rebuild",
                        compile_ms=4.0,
                        publish_ms=0.6,
                        capture_ms=1.2,
                        total_ms=max(1.0, round(edit_ms, 3)),
                    ),
                ],
                assertion_passed=True,
            )

            # 4. Verify independent CSV + JSONL latency summarization (including failures & fallbacks!)
            lat_stats = eb.summarize_stage_latencies(ev_root / "bundle_v2_updated")
            assert lat_stats["edit_to_image"]["total_count"] == 2
            assert lat_stats["edit_to_image"]["failed_count"] == 1
            assert lat_stats["edit_to_image"]["fallback_count"] == 1
            assert lat_stats["input_to_image"]["total_count"] == 1
            assert lat_stats["input_to_image"]["ok_count"] == 1

            # 5. Verify same-fixture visual (RGBA pixel diff bbox) & semantic (DOM/AX) diffing
            diff = eb.diff_evidence_bundles(
                ev_root / "bundle_v1_baseline", ev_root / "bundle_v2_updated"
            )
            assert diff["comparable"] is True
            assert diff["visual"]["changed_pixels"] > 0
            assert diff["visual"]["diff_bounding_box"]["width"] > 0
            added_keys = {n["key"] for n in diff["semantic"]["added_nodes"]}
            mod_keys = {n["key"] for n in diff["semantic"]["modified_nodes"]}
            assert "inst_banner_0" in added_keys
            assert "inst_btn_label_0" in mod_keys

            # 6. Anti-false-pass checks: disconnected, missing artifact, quota-truncated, & mismatched identity
            disc_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v3_disconnected",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=bar_v2["envelope"]["provenance"],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,  # Even when caller passes True, disconnected MUST fail!
                disconnected=True,
            )
            assert disc_man["passed"] is False
            assert disc_man["verdict"] == "failed_incomplete_run"

            miss_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v4_missing_png",
                identity=ident_v2,
                environment=env,
                screenshot_png=None,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=[],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,
            )
            assert miss_man["passed"] is False
            assert miss_man["verdict"] == "failed_missing_artifact"

            quota_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v5_quota_truncated",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=[],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,
                quota_max_bytes=128,  # Tiny quota triggers explicit truncation failure
            )
            assert quota_man["passed"] is False
            assert quota_man["verdict"] == "failed_quota_truncated"

            # Identity & environment mismatch check on valid bundle_v2_updated MUST fail explicitly
            mismatch_load = eb.verify_and_load_evidence_bundle(
                ev_root / "bundle_v2_updated",
                expected_identity={"build_identity": "bld_wrong_9999"},
            )
            assert mismatch_load["valid"] is False and mismatch_load["passed"] is False
            assert mismatch_load["verdict"] == "failed_identity_or_env_mismatch"

            # Tampering with a file on disk MUST be caught by SHA-256 integrity verifier
            tamper_target = ev_root / "bundle_v3_disconnected" / "env" / "environment.json"
            tamper_target.chmod(stat.S_IWUSR | stat.S_IRUSR)
            tamper_target.write_text('{"tampered": true}\n', encoding="utf-8")
            tampered_load = eb.verify_and_load_evidence_bundle(ev_root / "bundle_v3_disconnected")
            assert tampered_load["valid"] is False
            assert any("sha256_mismatch" in e for e in tampered_load["errors"])

            # 7. Failure-point indexing must surface all 3 failing bundles (v3, v4, v5)
            fail_idx = eb.index_failure_points(ev_root)
            fail_ids = {f["bundle_id"] for f in fail_idx}
            assert fail_ids == {
                "bundle_v3_disconnected",
                "bundle_v4_missing_png",
                "bundle_v5_quota_truncated",
            }

            ws.close()
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=3.0)

    print("[PASS] kova_evidence_bundle_tests (KOV-628)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
