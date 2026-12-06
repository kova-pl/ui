#!/usr/bin/env python3
"""KOV-617 (UI F2) verification suite:
  1. build_ready -> code_published -> frame_ready -> capture_ready lifecycle & CDP RPC
  2. exact_build never spoofs build C as build B (returns explicit 'superseded')
  3. cancelled and timeout explicit error/status paths
  4. Rapid-edit coalescing vs checkpoint protection (checkpoint never dropped)
  5. Continuous animation resolves on first post-publish frame without waiting for global idle
  6. Image/DOM coherence retry recovers cleanly from transient generation skew
  7. Bounded snapshot ring buffer never exceeds max_ring_size
"""

from __future__ import annotations

import json
import pathlib
import sys
import threading
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.frame_barrier import FrameObservationBarrier  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def run_tests() -> None:
    checks = 0
    barrier = FrameObservationBarrier(max_ring_size=5)

    # 1. Rapid-edit coalescing: build A (non-checkpoint) -> build B (checkpoint) -> build C (non-checkpoint)
    barrier.register_build_ready("bld_A", "rev_1", code_epoch=1, is_checkpoint=False)
    barrier.mark_code_published("bld_A")
    barrier.register_build_ready("bld_B", "rev_2", code_epoch=2, is_checkpoint=True)
    barrier.mark_code_published("bld_B")
    barrier.register_build_ready("bld_C", "rev_3", code_epoch=3, is_checkpoint=False)
    barrier.mark_code_published("bld_C")

    # bld_A must be superseded by bld_B; bld_B is a checkpoint so it MUST NOT be coalesced by bld_C
    res_a = barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_A", timeout_ms=200)
    assert res_a["status"] == "superseded" and res_a["superseded_by_build_identity"] == "bld_B"
    checks += 2

    # Render bld_C first; waiting exact_build for bld_B must NOT spoof bld_C as bld_B
    barrier.mark_frame_ready("bld_C", frame_id=10, dom_generation=10, capture_sha256="sha_c")
    res_b_timeout = barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_B", timeout_ms=40)
    assert res_b_timeout["status"] == "timeout"  # checkpoint preserved, not spoofed as bld_C!
    checks += 1

    # Now bld_B finishes its checkpoint frame -> exact_build resolves cleanly with bld_B
    barrier.mark_frame_ready("bld_B", frame_id=11, dom_generation=11, capture_sha256="sha_b")
    res_b_ok = barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_B", timeout_ms=200)
    assert res_b_ok["status"] == "ok" and res_b_ok["build_identity"] == "bld_B" and res_b_ok["is_checkpoint"] is True
    checks += 2

    # 2. Cancelled build returns explicit 'cancelled'
    barrier.register_build_ready("bld_D", "rev_4", code_epoch=4, is_checkpoint=True)
    barrier.cancel_build("bld_D")
    res_d = barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_D", timeout_ms=100)
    assert res_d["status"] == "cancelled"
    checks += 1

    # 3. Continuous animation: background thread ticks frames endlessly; barrier resolves immediately on first frame
    barrier.register_build_ready("bld_ANIM", "rev_5", code_epoch=5, is_checkpoint=False)
    barrier.mark_code_published("bld_ANIM")
    stop_anim = threading.Event()

    def _anim_loop() -> None:
        fid = 20
        while not stop_anim.is_set():
            barrier.mark_frame_ready("bld_ANIM", frame_id=fid, dom_generation=20, capture_sha256=f"sha_anim_{fid}")
            fid += 1
            time.sleep(0.005)

    t = threading.Thread(target=_anim_loop, daemon=True)
    t.start()
    try:
        t0 = time.perf_counter()
        res_anim = barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_ANIM", timeout_ms=500)
        elapsed_ms = (time.perf_counter() - t0) * 1000.0
        assert res_anim["status"] == "ok" and elapsed_ms < 250.0
        checks += 2
    finally:
        stop_anim.set()
        t.join(timeout=1.0)

    # 4. Image/DOM coherence retry: first 2 probes return skewed dom_generation, 3rd succeeds
    probe_calls = {"n": 0}

    def _skewed_probe(rec) -> tuple[int, int]:
        probe_calls["n"] += 1
        if probe_calls["n"] < 3:
            return (rec.frame_id, rec.dom_generation - 1)  # transient skew
        return (rec.frame_id, rec.dom_generation)

    res_coh = barrier.wait_for_barrier(
        wait_mode="latest",
        min_code_epoch=5,
        timeout_ms=200,
        coherence_probe=_skewed_probe,
        max_coherence_retries=3,
    )
    assert res_coh["status"] == "ok" and res_coh["coherence_retries"] == 2
    checks += 2

    # 5. Bounded snapshot ring buffer never exceeds max_ring_size=5 even after 12 builds
    for i in range(6, 18):
        bid = f"bld_ring_{i}"
        barrier.register_build_ready(bid, f"rev_{i}", code_epoch=i)
        barrier.mark_code_published(bid)
        barrier.mark_frame_ready(bid, frame_id=100 + i, dom_generation=100 + i, capture_sha256=f"sha_{i}")
    hist = barrier.get_ring_snapshot()
    assert hist["current_ring_size"] == 5 and hist["max_ring_size"] == 5
    checks += 2

    # 6. CDP WebSocket RPC integration (KovaDev.waitForFrameBarrier + KovaDev.getBarrierHistory)
    srv = NativeCdpServer(application_run_id="run_f2_barrier")
    tid = srv.add_target("Barrier Window")
    barrier.attach_to_server(srv)
    ws = RawCdpClient("127.0.0.1", srv.port, f"/devtools/page/{tid}")
    try:
        rpc_res = ws.send_command("KovaDev.waitForFrameBarrier", {"waitMode": "latest", "minCodeEpoch": 17})["result"]
        assert rpc_res["status"] == "ok" and rpc_res["build_identity"] == "bld_ring_17"
        rpc_hist = ws.send_command("KovaDev.getBarrierHistory")["result"]
        assert rpc_hist["current_ring_size"] == 5
        checks += 2
    finally:
        ws.close()
        srv.close()

    print(json.dumps({"status": "ok", "checks": checks}, indent=2))


if __name__ == "__main__":
    run_tests()
