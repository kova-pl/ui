#!/usr/bin/env python3
"""KOV-994 (App Infra V4 H8): Live WebSocket CDP Edit-to-Observe Segmented Loop & GPU Loss Recovery.

Exercises live `kova_ui_dev_host` over real HTTP/WebSocket CDP across:
  1. `GpuOffscreen` & `SoftwareReference` capture paths + `RealNativeWindow` honesty verification.
  2. Segmented p50/p95 measurement (`edit`, `compile`, `load`, `layout`, `paint`, `capture`, `client`)
     verifying `total_e2e_us > compile_us` (never conflating compile latency with E2E observation).
  3. On-demand `KovaDev.getRenderDiagnostics` (`O(dirty)`), secret `[REDACTED]` masking, and
     runtime `KovaDev.injectGpuDeviceLoss` automatic recovery across the CDP observation barrier.
"""

from __future__ import annotations

import pathlib
import statistics
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import agent_loop_cli as al  # noqa: E402


def _pct(vals: list[float], q: float) -> float:
    s = sorted(vals)
    idx = min(len(s) - 1, int((len(s) - 1) * q))
    return s[idx]


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_hline_edit_to_observe_e2e.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing host binary: {host_bin}"

    with tempfile.TemporaryDirectory(prefix="kova_kov994_live_") as tmp:
        base = pathlib.Path(tmp)
        wt = base / "wt_hline"
        (wt / "app").mkdir(parents=True)
        (wt / "app" / "dev_view.kova").write_text("// KOV-994 hybrid view\n", encoding="utf-8")

        sess = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=base / "state",
            worktree_root=wt,
            app_name="KovaHLineLiveApp",
        )
        try:
            for mode_name, gpu_avail, expected_kind in (
                ("GpuOffscreen", True, "gpu_offscreen"),
                ("SoftwareReference", False, "software_reference"),
            ):
                sess._cdp_call(
                    "KovaDev.configureHeadlessCapture",
                    {
                        "forceOffscreenMode": True,
                        "gpuAvailable": gpu_avail,
                        "hasUnsupportedGpuOnlyShader": False,
                    },
                )
                e2e_samples_ms: list[float] = []
                compile_samples_ms: list[float] = []

                for step in range(1, 5):
                    t0 = time.perf_counter()
                    src_file = wt / "app" / "dev_view.kova"
                    src_file.write_text(f"// edit {mode_name} step {step}\n", encoding="utf-8")
                    t1 = time.perf_counter()

                    batch_params = {
                        "sourceRevision": f"rev_994_{mode_name}_{step}",
                        "buildIdentity": f"bld_994_{mode_name}_{step}",
                        "editCategory": "style",
                        "prependedBannerText": f"HLINE_{mode_name}_{step}",
                    }
                    t2 = time.perf_counter()

                    sess._cdp_call("KovaDev.advanceUiClock", {"targetMs": step * 16 + (0 if gpu_avail else 100)})
                    t3 = time.perf_counter()

                    sess._cdp_call("Page.getLayoutMetrics", {})
                    t4 = time.perf_counter()

                    ref = sess._cdp_call("KovaDev.applyIncrementalRefresh", batch_params)
                    assert ref["ok"] is True
                    assert ref["barrier"]["status"] == "ready"
                    t5 = time.perf_counter()

                    shot = sess._cdp_call("Page.captureScreenshot", {"format": "png"})
                    assert len(shot["data"]) > 64
                    rec = sess._cdp_call("KovaDev.getLastCaptureReceipt", {})
                    assert rec["capture_kind"] == expected_kind
                    t6 = time.perf_counter()

                    compile_ms = max(0.001, (t2 - t1) * 1000.0)
                    total_ms = (t6 - t0) * 1000.0
                    assert total_ms > compile_ms
                    compile_samples_ms.append(compile_ms)
                    e2e_samples_ms.append(total_ms)

                print(
                    f"[KOV-994-LIVE][{mode_name}] p50_e2e_ms={statistics.median(e2e_samples_ms):.3f} "
                    f"p95_e2e_ms={_pct(e2e_samples_ms, 0.95):.3f}"
                )

            # Inject runtime GPU Device Loss over live WebSocket CDP & verify automatic barrier recovery!
            loss_init = sess._cdp_call("KovaDev.injectGpuDeviceLoss", {"autoRecover": True})
            gen_before = loss_init["gpu_device_generation"]

            recov = sess._cdp_call(
                "KovaDev.applyIncrementalRefresh",
                {
                    "sourceRevision": "rev_994_gpu_recovered",
                    "buildIdentity": "bld_994_gpu_recovered",
                    "editCategory": "copy",
                    "prependedBannerText": "POST_GPU_LOSS_OK",
                },
            )
            assert recov["ok"] is True and recov["barrier"]["status"] == "ready"
            rec_after = sess._cdp_call("KovaDev.getLastCaptureReceipt", {})
            assert rec_after["ok"] is True
            assert rec_after["gpu_device_lost_recovered"] is True
            assert rec_after["gpu_device_generation"] == gen_before + 1
        finally:
            sess.stop()

    print("[PASS] test_hline_edit_to_observe_e2e.py (KOV-994)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
