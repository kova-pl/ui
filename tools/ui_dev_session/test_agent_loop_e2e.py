#!/usr/bin/env python3
"""KOV-627 (UI W4) full end-to-end verification on live Linux GTK3/X11 (DISPLAY=:1):

Wires the entire native CDP + Agent dev-loop stack with ZERO fixed sleeps:
  - FastGtk3PageHost (event-driven Gdk.FrameClock + damage-rect partial X11 readback)
  - NativeCdpServer (KOV-607)
  - DomAxAdapter (KOV-608)
  - TargetedInputAdapter (KOV-609)
  - NativeCaptureAdapter (KOV-610)
  - NativeScreencastAdapter (KOV-614)
  - FrameObservationBarrier (KOV-617)
  - evidence_bundle (KOV-628)
  - AgentUiLoopClient (KOV-627)

Verifies:
  1. Full edit -> publish -> wait_for_build -> snapshot -> click -> fill -> scroll -> screenshot -> save_evidence
  2. Second edit -> new build -> visual + semantic diff between evidence bundles A and B
  3. All 6 explicit error taxonomy classes:
     compile_failed, load_failed, capture_failed, stale_target, unsupported_capability, assertion_failed
"""

from __future__ import annotations

import hashlib
import json
import pathlib
import sys
import tempfile

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))
sys.path.insert(0, str(REPO_ROOT / "research" / "ui_dev_loop" / "uir01_edit_to_image"))

from linux_gtk3_fast_capture_ab import FastGtk3PageHost  # noqa: E402
from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter  # noqa: E402
from tools.ui_cdp_server.frame_barrier import FrameObservationBarrier  # noqa: E402
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter  # noqa: E402
from tools.ui_cdp_server.screencast_adapter import NativeScreencastAdapter  # noqa: E402
from tools.ui_cdp_server.shm_tile_compositor import RetainedPrimitive, ShmMicroTileCompositor  # noqa: E402
from tools.ui_dev_session.agent_loop_cli import AgentLoopError, AgentUiLoopClient  # noqa: E402
from tools.ui_dev_session.evidence_bundle import diff_evidence_bundles, verify_evidence_bundle  # noqa: E402


def run_tests() -> None:
    checks = 0
    corpus = json.loads((REPO_ROOT / "research" / "ui_dev_loop" / "uir01_edit_to_image" / "patches_24.v1.json").read_text())
    p1, p2 = corpus["patches"][0], corpus["patches"][1]

    host = FastGtk3PageHost(320, 240)
    srv = NativeCdpServer(application_run_id="run_w4_e2e")
    tid = srv.add_target("KovaUI E2E Window")

    dom_ax = DomAxAdapter(worktree_id="wt_e2e", source_revision="rev_1", build_identity="bld_rev_1")
    dom_ax.attach_to_server(srv)
    inp = TargetedInputAdapter(dom_ax)
    inp.attach_to_server(srv)

    latest_rgb: dict[str, bytes | None] = {"rgb": None}

    def _readback(_target_id: str) -> CaptureFrameBuffer | None:
        raw = latest_rgb["rgb"]
        if raw is None:
            return None
        return CaptureFrameBuffer(width=320, height=240, rgb_bytes=raw)

    cap = NativeCaptureAdapter(
        application_run_id=srv.application_run_id,
        backend="linux_gtk3_x11",
        capture_scope="window_content",
        readback_fn=_readback,
    )
    cap.attach_to_server(srv)
    sc = NativeScreencastAdapter(srv)
    sc.attach_to_server()
    barrier = FrameObservationBarrier(max_ring_size=16)
    barrier.attach_to_server(srv)
    shm_comp = ShmMicroTileCompositor(320, 240, tile_size=32, gtk_window=host.win)
    shm_comp.attach_to_server(srv)

    ws_url = f"ws://127.0.0.1:{srv.port}/devtools/page/{tid}"
    client = AgentUiLoopClient(ws_url)

    try:
        with tempfile.TemporaryDirectory(prefix="kova-ui-w4-e2e-") as tmp:
            bundles_root = pathlib.Path(tmp) / "evidence"

            # --- Iteration 1: Edit 1 -> Build 1 -> FrameClock damage-rect capture -> Evidence A ---
            barrier.register_build_ready("bld_rev_1", "rev_1", code_epoch=1, is_checkpoint=True)
            barrier.mark_code_published("bld_rev_1")
            root_id = dom_ax.mount_node(
                tid, "tpl_root", "inst_root", "gtk_win_1", "RootWebArea", "DemoPage",
                {"x": 0.0, "y": 0.0, "width": 320.0, "height": 240.0},
                file="x/ui/demo.kova", line=1, column=1,
            )
            btn_v1_id = dom_ax.mount_node(
                tid, "tpl_btn", "inst_btn_1", "gtk_btn_1", "button", "Submit v1",
                {"x": 20.0, "y": 20.0, "width": 120.0, "height": 40.0},
                z_index=1, parent_id=root_id, file="x/ui/demo.kova", line=24, column=5,
            )
            rgb1, _ = host.apply_patch(p1, 0, optimized=True)
            latest_rgb["rgb"] = rgb1
            cap.advance_state(code_epoch=1, state_revision=1)
            barrier.mark_frame_ready("bld_rev_1", frame_id=1, dom_generation=1, capture_sha256=hashlib.sha256(rgb1).hexdigest())

            w1 = client.wait_for_build(wait_mode="exact_build", build_identity="bld_rev_1")
            assert w1["status"] == "ok" and w1["build_identity"] == "bld_rev_1"
            snap1 = client.snapshot()
            assert len(snap1["nodes"]) == 2
            client.assert_node_label("Submit v1")
            client.click(50.0, 35.0)
            client.fill("hello")
            client.scroll(50.0, 35.0, 120.0)
            shot1 = client.screenshot()
            assert shot1["receipt"]["frame_id"] == 1 and shot1["receipt"]["backend"] == "linux_gtk3_x11"
            dir_a, _ = client.save_evidence(
                bundles_root,
                worktree_id="wt_e2e",
                application_run_id=srv.application_run_id,
                source_revision="rev_1",
                build_identity="bld_rev_1",
                code_epoch=1,
                target_id=tid,
                bundle_id="ev_rev_1",
            )
            assert verify_evidence_bundle(dir_a)["valid"] is True
            checks += 6

            # --- Iteration 2: Edit 2 -> Build 2 -> FrameClock damage-rect capture -> Evidence B + Diff ---
            barrier.register_build_ready("bld_rev_2", "rev_2", code_epoch=2, is_checkpoint=True)
            barrier.mark_code_published("bld_rev_2")
            dom_ax.advance_revision("rev_2", "bld_rev_2")
            dom_ax.unmount_node(btn_v1_id)
            dom_ax.mount_node(
                tid, "tpl_btn", "inst_btn_2", "gtk_btn_2", "button", "Submit v2",
                {"x": 20.0, "y": 20.0, "width": 120.0, "height": 40.0},
                z_index=1, parent_id=root_id, file="x/ui/demo.kova", line=25, column=5,
            )
            rgb2, _ = host.apply_patch(p2, 1, optimized=True)
            latest_rgb["rgb"] = rgb2
            cap.advance_state(code_epoch=2, state_revision=2)
            barrier.mark_frame_ready("bld_rev_2", frame_id=2, dom_generation=2, capture_sha256=hashlib.sha256(rgb2).hexdigest())

            w2 = client.wait_for_build(wait_mode="exact_build", build_identity="bld_rev_2")
            assert w2["status"] == "ok"
            client.snapshot()
            client.assert_node_label("Submit v2")
            shot2 = client.screenshot(expect_visual_change=True)
            assert shot2["receipt"]["frame_id"] == 2
            dir_b, _ = client.save_evidence(
                bundles_root,
                worktree_id="wt_e2e",
                application_run_id=srv.application_run_id,
                source_revision="rev_2",
                build_identity="bld_rev_2",
                code_epoch=2,
                target_id=tid,
                bundle_id="ev_rev_2",
            )
            diff = diff_evidence_bundles(dir_a, dir_b)
            assert diff["visual"]["changed_pixels"] > 0
            # Verify zero-copy SHM delta fast-path via AgentUiLoopClient
            client.attach_fast_shm_ring(bytes(shm_comp.surface.get_data()))
            shm_comp.commit_mutation(upserts=[RetainedPrimitive('fast_btn', 'button', 24, 24, 96, 32, label='Fast100x')])
            fast_delta = client.pull_fast_shm_delta()
            assert fast_delta["diff_bbox"] is not None and fast_delta["changed_rows"] > 0
            checks += 2
            assert len(diff["semantic"]["added_nodes"]) == 1 and len(diff["semantic"]["removed_nodes"]) == 1
            checks += 5

            # --- Error taxonomy verification (all 6 classes) ---
            seen_errors: set[str] = set()

            # 1. compile_failed
            try:
                client.wait_for_build(compile_ok=False, compile_stderr="syntax error")
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)

            # 2. load_failed (timeout on unrendered build)
            barrier.register_build_ready("bld_unrendered", "rev_x", code_epoch=99, is_checkpoint=True)
            try:
                client.wait_for_build(wait_mode="exact_build", build_identity="bld_unrendered", timeout_ms=20)
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)

            # 3. unsupported_capability
            try:
                client.raw_call("Runtime.evaluate", {"expression": "1+1"})
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)

            # 4. assertion_failed
            try:
                client.assert_node_label("NON_EXISTENT_LABEL_XYZ")
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)

            # 5. capture_failed
            latest_rgb["rgb"] = None
            try:
                client.screenshot()
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)

            # 6. stale_target (detached/removed target)
            srv.remove_target(tid)
            browser_ws = AgentUiLoopClient(f"ws://127.0.0.1:{srv.port}{srv.ws_browser_path}", session_id="cdps_stale_000")
            try:
                browser_ws.raw_call("DOM.getDocument")
            except AgentLoopError as exc:
                seen_errors.add(exc.error_type)
            finally:
                browser_ws.close()

            expected_6 = {
                "compile_failed",
                "load_failed",
                "capture_failed",
                "stale_target",
                "unsupported_capability",
                "assertion_failed",
            }
            assert seen_errors == expected_6, f"missing error types: {expected_6 - seen_errors}"
            checks += 6

    finally:
        client.close()
        shm_comp.close()
        srv.close()
        host.close()

    print(json.dumps({"status": "ok", "checks": checks, "error_taxonomy_verified": 6}, indent=2))


if __name__ == "__main__":
    run_tests()
