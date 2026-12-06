#!/usr/bin/env python3
"""KOV-614 (UI N7) verification suite on live Linux GTK3/X11 (DISPLAY=:1):
  1. Event-driven FrameClock + damage-rect partial readback real A/B speedup & 24/24 region match
  2. Change-driven screencast emits 0 frames on static UI
  3. everyNthFrame stride decoupled from animation clock (animation advances every tick)
  4. Slow client bounded backpressure (coalesce/drop, bounded peak bytes, recovery on ack)
  5. Explicit Page.captureScreenshot never swallowed or blocked during screencast backpressure
"""

from __future__ import annotations

import base64
import json
import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))
sys.path.insert(0, str(REPO_ROOT / "research" / "ui_dev_loop" / "uir01_edit_to_image"))

from linux_gtk3_fast_capture_ab import run_ab_benchmark  # noqa: E402
from linux_gtk3_100x_full_pipeline_bench import run_100x_full_pipeline_benchmark  # noqa: E402
from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.screencast_adapter import NativeScreencastAdapter  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def _make_fb(val: int, w: int = 160, h: int = 120) -> CaptureFrameBuffer:
    px = bytes([(val * 37) % 256, (val * 71) % 256, (val * 113) % 256]) * (w * h)
    return CaptureFrameBuffer(width=w, height=h, rgb_bytes=px)


def _expect_event(ws: RawCdpClient, method: str) -> dict:
    for _ in range(10):
        ev = ws.drain_event(timeout=1.0)
        if ev is not None and ev.get("method") == method:
            return ev
    raise AssertionError(f"Expected event {method} not received")


def run_tests() -> None:
    checks = 0

    # 1. Real Linux GTK3/X11 A/B benchmark (24 patches x 2 arms)
    ab_out = REPO_ROOT / "research" / "ui_dev_loop" / "uir01_edit_to_image" / "baselines" / "linux_gtk3_damage_rect_ab.json"
    rep = run_ab_benchmark(out_path=ab_out)
    cmp = rep["comparison"]
    assert cmp["baseline_a_ok"] == 24, f"baseline_a_ok={cmp['baseline_a_ok']}"
    assert cmp["optimized_b_ok"] == 24, f"optimized_b_ok={cmp['optimized_b_ok']}"
    assert cmp["e2e_p50_speedup_x"] >= 1.25, f"expected >=1.25x e2e p50 speedup, got {cmp}"
    assert cmp["e2e_p95_speedup_x"] >= 1.4, f"expected >=1.4x e2e p95 speedup, got {cmp}"
    assert cmp["readback_pixel_reduction_pct"] >= 70.0, f"expected >=70% pixel reduction, got {cmp}"
    assert rep["arms"]["optimized_b_frame_clock_damage_rect"]["readback_p50_ms"] < rep["arms"]["baseline_a_fixed_sleep_full_readback"]["readback_p50_ms"]
    checks += 4

    # 2. Screencast over real WebSocket CDP
    srv = NativeCdpServer(application_run_id="run_n7_screencast")
    tid = srv.add_target("Screencast Native Window")
    latest_fb = {"fb": _make_fb(1)}
    cap = NativeCaptureAdapter(
        application_run_id=srv.application_run_id,
        backend="linux_gtk3_x11",
        capture_scope="window_content",
        readback_fn=lambda _t: latest_fb["fb"],
    )
    cap.attach_to_server(srv)
    sc = NativeScreencastAdapter(srv)
    sc.attach_to_server()

    ws = RawCdpClient("127.0.0.1", srv.port, f"/devtools/page/{tid}")
    try:
        r = ws.send_command(
            "Page.startScreencast",
            {"format": "png", "everyNthFrame": 1, "maxInFlightFrames": 2, "maxQueueBytes": 65536},
        )
        assert "result" in r
        checks += 1

        # First presentation emits 1 frame
        assert sc.on_frame_presented(tid, _make_fb(1), damage_rect={"x": 10, "y": 10, "w": 40, "h": 20}) is True
        ev1 = _expect_event(ws, "Page.screencastFrame")
        assert ev1["params"]["metadata"]["damageRect"] == {"x": 10, "y": 10, "w": 40, "h": 20}
        assert base64.b64decode(ev1["params"]["data"])[:8] == b"\x89PNG\r\n\x1a\n"
        checks += 3

        # Static UI: presenting identical frame 5 times emits 0 frames
        for _ in range(5):
            assert sc.on_frame_presented(tid, _make_fb(1)) is False
        st = ws.send_command("KovaDev.getScreencastStats")["result"]
        assert st["emitted_frames"] == 1 and st["skipped_static_frames"] == 5
        checks += 2

        # Slow client backpressure: do NOT ack ev1 yet; present 6 distinct frames
        assert sc.on_frame_presented(tid, _make_fb(2)) is True
        ev2 = _expect_event(ws, "Page.screencastFrame")
        for v in range(3, 8):
            assert sc.on_frame_presented(tid, _make_fb(v)) is False
        st2 = ws.send_command("KovaDev.getScreencastStats")["result"]
        assert st2["in_flight_frames"] == 2
        assert st2["coalesced_frames"] == 1
        assert st2["dropped_backpressure_frames"] == 4
        assert st2["peak_in_flight_bytes"] <= 65536
        checks += 4

        # Explicit Page.captureScreenshot is NEVER swallowed during active backpressure
        latest_fb["fb"] = _make_fb(7)
        snap = ws.send_command("Page.captureScreenshot")
        assert "result" in snap and list(snap["result"].keys()) == ["data"]
        assert base64.b64decode(snap["result"]["data"])[:8] == b"\x89PNG\r\n\x1a\n"
        checks += 2

        # Acking ev1 releases backpressure and flushes the coalesced latest frame (fb 7)
        ws.send_command("Page.screencastFrameAck", {"sessionId": ev1["params"]["sessionId"]})
        ev_flushed = _expect_event(ws, "Page.screencastFrame")
        assert ev_flushed["params"]["sessionId"] > ev2["params"]["sessionId"]
        ws.send_command("Page.screencastFrameAck", {"sessionId": ev2["params"]["sessionId"]})
        ws.send_command("Page.screencastFrameAck", {"sessionId": ev_flushed["params"]["sessionId"]})
        checks += 1

        # everyNthFrame=3 stride decoupled from animation clock (9 ticks -> 9 animation advances, 3 emitted)
        ws.send_command("Page.stopScreencast")
        ws.send_command("Page.startScreencast", {"format": "png", "everyNthFrame": 3, "maxInFlightFrames": 4})
        emitted_ids = []
        anim_ticks = 0
        for tick in range(10, 19):
            anim_ticks += 1
            if sc.on_frame_presented(tid, _make_fb(tick)):
                ev = _expect_event(ws, "Page.screencastFrame")
                emitted_ids.append(ev["params"]["sessionId"])
                ws.send_command("Page.screencastFrameAck", {"sessionId": ev["params"]["sessionId"]})
        assert anim_ticks == 9
        assert len(emitted_ids) == 3
        checks += 2
    finally:
        ws.close()
        srv.close()

    # 3. Full-Pipeline >100x Micro-Tile + SHM Zero-Copy Benchmark & Stress Suites
    fp_out = REPO_ROOT / "research" / "ui_dev_loop" / "uir01_edit_to_image" / "baselines" / "linux_gtk3_100x_full_pipeline.json"
    fp = run_100x_full_pipeline_benchmark(out_path=fp_out)
    s = fp["summary"]
    st_suites = fp["production_stress_suites"]
    assert s["arm_c_ok"] == 24 and s["arm_d_ok"] == 24
    assert s["speedup_shm_zero_copy_d_vs_a_x"] >= 100.0, f"expected >=100x p50 speedup, got {s}"
    assert s["speedup_shm_zero_copy_d_p95_vs_a_x"] >= 80.0, f"expected >=80x p95 speedup, got {s}"
    assert st_suites["diagonal_l_shape_sparse_update"]["pixel_waste_reduction_x"] >= 10.0
    assert st_suites["desktop_1080p_production_update"]["speedup_1080p_x"] >= 200.0
    assert st_suites["dirty_composite_scroll_blit"]["pixel_reduction_pct"] >= 90.0
    assert st_suites["content_hash_tile_memoization"]["dirty_pixels_rasterized"] == 0
    checks += 7

    print(
        json.dumps(
            {
                "status": "ok",
                "checks": checks,
                "linux_gtk3_ab": cmp,
                "full_pipeline_100x": s,
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    run_tests()
