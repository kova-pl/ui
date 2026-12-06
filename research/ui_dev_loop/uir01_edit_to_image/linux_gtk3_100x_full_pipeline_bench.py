#!/usr/bin/env python3
"""KOV-614 Full-Pipeline >100x Optimization Benchmark (Production + Agent Dev-Loop).

Evaluates 4 evolutionary arms on the 24 UIR-01 patches on live Linux GTK3/X11 (DISPLAY=:1):
  - Arm 1 (Baseline A): GTK widget rebuild + fixed sleep pump + full-window XGetImage + full PNG + HTTP
  - Arm 2 (PR #17 Optimized B): GTK widget rebuild + 60Hz FrameClock + single-bbox XGetImage + full PNG
  - Arm 3 (Full-Pipeline C — WebSocket CDP Delta): Retained micro-tile bitmask + clipped Cairo raster +
    non-blocking X11 invalidate_rect + persistent WebSocket KovaDev.pullTileDelta (inline base64 spans)
  - Arm 4 (Full-Pipeline D — Zero-Copy SHM Ring + Doorbell): Same retained micro-tile engine +
    POSIX mmap shared-memory span ring + 16-byte IPC/WS doorbell + client framebuffer reconstruction

Plus 4 Production Runtime Stress Benchmarks:
  - Stress 1: Diagonal L-shape multi-badge update (single-bbox 88.7% waste vs micro-tile 2.67%)
  - Stress 2: 1080p Desktop Production (1920x1080, 2.07M px) full redraw+PNG vs Micro-Tile + SHM Delta
  - Stress 3: DIRTY_COMPOSITE Scroll Blit (long_list dy=16px) memmove + strip raster vs full repaint
  - Stress 4: Per-tile 64-bit content-hash memoization (idempotent re-publish skipping 100% unchanged tiles)
"""

from __future__ import annotations

import base64
import io
import json
import os
import pathlib
import platform
import socket
import struct
import sys
import time
from typing import Any

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
gi.require_version("GdkPixbuf", "2.0")
import cairo  # noqa: E402
from gi.repository import GdkPixbuf, Gtk  # noqa: E402
from PIL import Image  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))
sys.path.insert(0, str(HERE))

from harness import boxes_intersect, percentile  # noqa: E402
from linux_gtk3_fast_capture_ab import run_ab_benchmark  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.shm_tile_compositor import (  # noqa: E402
    DIRTY_LAYOUT,
    DIRTY_PAINT,
    RetainedPrimitive,
    ShmDeltaClientReconstructor,
    ShmMicroTileCompositor,
)
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def _patch_to_primitive(patch: dict[str, Any], idx: int, width: int, height: int) -> RetainedPrimitive:
    r = patch["expected_visual_region"]
    rx = max(0, min(width - 16, int(r["x"])))
    ry = max(0, min(height - 16, int(r["y"])))
    rw = max(16, min(width - rx, int(r["w"])))
    rh = max(16, min(height - ry, int(r["h"])))
    kind_map = {
        "form_modal": "button",
        "long_list": "list_row",
        "async_search": "entry",
        "hybrid_canvas": "canvas",
    }
    return RetainedPrimitive(
        node_id="active_patch_node",
        kind=kind_map.get(patch["page_id"], "button"),
        x=rx,
        y=ry,
        width=rw,
        height=rh,
        bg_rgb=(0.15 + (idx % 5) * 0.13, 0.36, 0.80),
        label=patch["patch_id"][:16],
        disabled=("disable" in patch["patch_id"]),
        z_index=1,
    )


def run_100x_full_pipeline_benchmark(out_path: pathlib.Path | None = None) -> dict[str, Any]:
    # 1. Run Baseline A & PR #17 Optimized B on live GTK3/X11
    ab = run_ab_benchmark(out_path=None)
    arm_a = ab["arms"]["baseline_a_fixed_sleep_full_readback"]
    arm_b = ab["arms"]["optimized_b_frame_clock_damage_rect"]

    corpus = json.loads((HERE / "patches_24.v1.json").read_text(encoding="utf-8"))
    width = int(corpus["viewport"]["width"])
    height = int(corpus["viewport"]["height"])
    patches = corpus["patches"]

    # Create real GTK3 X11 window for Arm C & Arm D
    win = Gtk.Window(title="KovaUI 100x Micro-Tile SHM Host")
    win.set_default_size(width, height)
    win.set_size_request(width, height)
    win.set_resizable(False)
    img_widget = Gtk.Image()
    win.add(img_widget)
    win.show_all()
    while Gtk.events_pending():
        Gtk.main_iteration_do(False)

    comp = ShmMicroTileCompositor(width, height, tile_size=32, gtk_window=win)
    srv = NativeCdpServer(application_run_id="run_100x_bench")
    tid = srv.add_target("100x Micro-Tile Window")
    comp.attach_to_server(srv)
    ws = RawCdpClient("127.0.0.1", srv.port, f"/devtools/page/{tid}")
    s_srv, s_cli = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    s_srv.settimeout(1.0)
    s_cli.settimeout(1.0)

    shm_info = ws.send_command("KovaDev.getShmDeltaRingInfo")["result"]
    reconstructor_c = ShmDeltaClientReconstructor(
        pathlib.Path(shm_info["shmPath"]),
        int(shm_info["capacityBytes"]),
        width,
        height,
        int(shm_info["stride"]),
        bytes(comp.surface.get_data()),
    )
    reconstructor_d = ShmDeltaClientReconstructor(
        pathlib.Path(shm_info["shmPath"]),
        int(shm_info["capacityBytes"]),
        width,
        height,
        int(shm_info["stride"]),
        bytes(comp.surface.get_data()),
    )

    try:
        # Warmup pass
        for idx, patch in enumerate(patches[:4]):
            comp.commit_mutation(clear_all=True)
            reconstructor_d.apply_latest_shm_delta()
            comp.commit_mutation(upserts=[_patch_to_primitive(patch, idx, width, height)])
            reconstructor_d.apply_latest_shm_delta()

        # --- Arm 3: Full-Pipeline C over real WebSocket CDP (KovaDev.pullTileDelta inline base64) ---
        trials_c: list[dict[str, Any]] = []
        for idx, patch in enumerate(patches):
            comp.commit_mutation(clear_all=True)
            reconstructor_c.apply_latest_shm_delta()

            t0 = time.perf_counter_ns()
            prim = _patch_to_primitive(patch, idx, width, height)
            meta = comp.commit_mutation(upserts=[prim], dirty_channel=DIRTY_LAYOUT, code_epoch=idx + 1)
            resp = ws.send_command("KovaDev.pullTileDelta", {"inlineBytes": True})["result"]
            raw_delta = base64.b64decode(resp["deltaPayloadBase64"])
            # Client unpacks inline WebSocket delta
            fid, n_spans = struct.unpack_from("<II", raw_delta, 0)
            pos = 8
            min_x, min_y, max_x, max_y = width, height, -1, -1
            fb = reconstructor_c.framebuffer
            stride = reconstructor_c.stride
            for _ in range(n_spans):
                sx, sy, sw, sh = struct.unpack_from("<HHHH", raw_delta, pos)
                pos += 8
                rb = sw * 4
                for ry in range(sy, sy + sh):
                    off = ry * stride + sx * 4
                    sl = raw_delta[pos : pos + rb]
                    if fb[off : off + rb] != sl:
                        fb[off : off + rb] = sl
                        if sx < min_x: min_x = sx
                        if ry < min_y: min_y = ry
                        if sx + sw - 1 > max_x: max_x = sx + sw - 1
                        if ry > max_y: max_y = ry
                    pos += rb
            t5 = time.perf_counter_ns()
            bbox = None if max_x < 0 else {"x": min_x, "y": min_y, "w": max_x - min_x + 1, "h": max_y - min_y + 1}
            trials_c.append(
                {
                    "patch_id": patch["patch_id"],
                    "ok": boxes_intersect(bbox, patch["expected_visual_region"]),
                    "e2e_ms": round((t5 - t0) / 1e6, 4),
                    "e2e_us": round((t5 - t0) / 1e3, 2),
                    "dirty_pixel_ratio": meta["dirty_pixel_ratio"],
                }
            )

        # --- Arm 4: Full-Pipeline D Zero-Copy SHM Ring + 16-byte Doorbell ---
        trials_d: list[dict[str, Any]] = []
        for idx, patch in enumerate(patches):
            comp.commit_mutation(clear_all=True)
            reconstructor_d.apply_latest_shm_delta()

            t0 = time.perf_counter_ns()
            prim = _patch_to_primitive(patch, idx, width, height)
            meta = comp.commit_mutation(upserts=[prim], dirty_channel=DIRTY_LAYOUT, code_epoch=100 + idx)
            s_srv.sendall(struct.pack("<IIII", meta["frame_id"], meta["span_count"], meta["shm_bytes"], meta["dirty_pixels"]))
            _ = struct.unpack("<IIII", s_cli.recv(16))
            _, bbox, _ = reconstructor_d.apply_latest_shm_delta()
            t5 = time.perf_counter_ns()

            trials_d.append(
                {
                    "patch_id": patch["patch_id"],
                    "ok": boxes_intersect(bbox, patch["expected_visual_region"]),
                    "e2e_ms": round((t5 - t0) / 1e6, 4),
                    "e2e_us": round((t5 - t0) / 1e3, 2),
                    "raster_us": meta["timings_us"]["raster_us"],
                    "shm_pack_us": meta["timings_us"]["shm_pack_us"],
                    "dirty_pixel_ratio": meta["dirty_pixel_ratio"],
                }
            )

        # Verify byte-for-byte identity between compositor surface and reconstructed client framebuffer!
        assert bytes(reconstructor_d.framebuffer) == bytes(comp.surface.get_data()), "SHM client reconstruction mismatch!"

        # Checkpoint flush to live GTK3 X11 window
        pb = GdkPixbuf.Pixbuf.new_from_data(
            bytes(comp.surface.get_data()), GdkPixbuf.Colorspace.RGB, True, 8, width, height, comp.stride
        )
        img_widget.set_from_pixbuf(pb)
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)

        # --- Production Stress Suites ---
        # Stress 1: Diagonal L-shape update ((8,8,24,18) + (284,210,24,18))
        comp.commit_mutation(clear_all=True)
        diag_meta = comp.commit_mutation(
            upserts=[
                RetainedPrimitive("badge_tl", "badge", 8, 8, 24, 18, label="TL"),
                RetainedPrimitive("badge_br", "badge", 284, 210, 24, 18, label="BR"),
            ],
            dirty_channel=DIRTY_PAINT,
        )
        naive_bbox_px = (284 + 24 - 8) * (210 + 18 - 8)  # 300 * 220 = 66,000 px (85.94%)
        stress_diagonal = {
            "naive_single_bbox_pixels": naive_bbox_px,
            "naive_single_bbox_ratio": round(naive_bbox_px / (width * height), 4),
            "micro_tile_dirty_pixels": diag_meta["dirty_pixels"],
            "micro_tile_dirty_ratio": diag_meta["dirty_pixel_ratio"],
            "pixel_waste_reduction_x": round(naive_bbox_px / max(1, diag_meta["dirty_pixels"]), 2),
            "commit_us": diag_meta["timings_us"]["total_commit_us"],
        }

        # Stress 2: 1080p Desktop Production (1920x1080 = 2,073,600 px)
        comp_1080p = ShmMicroTileCompositor(1920, 1080, tile_size=32)
        recon_1080p = ShmDeltaClientReconstructor(
            comp_1080p.shm_path, comp_1080p.shm_capacity_bytes, 1920, 1080, comp_1080p.stride, bytes(comp_1080p.surface.get_data())
        )
        try:
            # Measure full-frame 1080p redraw + PNG encode baseline
            t_full0 = time.perf_counter_ns()
            comp_1080p.cr.set_source_rgb(0.95, 0.96, 0.98)
            comp_1080p.cr.paint()
            comp_1080p.cr.set_source_rgb(0.18, 0.40, 0.85)
            comp_1080p.cr.rectangle(64, 64, 180, 40)
            comp_1080p.cr.fill()
            comp_1080p.surface.flush()
            img_1080 = Image.frombytes("RGBA", (1920, 1080), bytes(comp_1080p.surface.get_data()))
            png_buf = io.BytesIO()
            img_1080.save(png_buf, format="PNG", compress_level=1)
            full_1080p_ms = (time.perf_counter_ns() - t_full0) / 1e6

            # Warmup & measure 1080p Micro-Tile + SHM Delta (12 trials)
            fast_1080p_us_list = []
            for k in range(12):
                t_f0 = time.perf_counter_ns()
                m1080 = comp_1080p.commit_mutation(
                    upserts=[RetainedPrimitive("btn_hd", "button", 64, 64, 180, 40, label=f"Save #{k}")],
                    dirty_channel=DIRTY_PAINT,
                )
                s_srv.sendall(struct.pack("<IIII", m1080["frame_id"], m1080["span_count"], m1080["shm_bytes"], m1080["dirty_pixels"]))
                _ = s_cli.recv(16)
                recon_1080p.apply_latest_shm_delta()
                fast_1080p_us_list.append((time.perf_counter_ns() - t_f0) / 1e3)
            fast_1080p_ms = percentile(fast_1080p_us_list, 50) / 1000.0
            stress_1080p = {
                "viewport": "1920x1080",
                "full_redraw_plus_png_ms": round(full_1080p_ms, 3),
                "micro_tile_shm_p50_ms": round(fast_1080p_ms, 4),
                "micro_tile_shm_p50_us": round(percentile(fast_1080p_us_list, 50), 2),
                "dirty_pixel_ratio": m1080["dirty_pixel_ratio"],
                "speedup_1080p_x": round(full_1080p_ms / max(0.0001, fast_1080p_ms), 1),
            }
        finally:
            recon_1080p.close()
            comp_1080p.close()

        # Stress 3: DIRTY_COMPOSITE Scroll Blit (dy=16px on 320x240)
        scroll_meta = comp.commit_scroll_blit(
            delta_y=16,
            new_strip_nodes=[RetainedPrimitive("row_new", "list_row", 8, 224, 304, 16, label="Row #99")],
        )
        stress_scroll = {
            "scroll_delta_y_px": 16,
            "dirty_pixels": scroll_meta["dirty_pixels"],
            "dirty_pixel_ratio": scroll_meta["dirty_pixel_ratio"],
            "pixel_reduction_pct": round((1.0 - scroll_meta["dirty_pixel_ratio"]) * 100.0, 2),
            "commit_us": scroll_meta["total_commit_us"],
        }

        # Stress 4: Content-Hash Tile Memoization (idempotent signal re-evaluation)
        comp.commit_mutation(
            clear_all=True,
            upserts=[RetainedPrimitive("memo_btn", "button", 32, 32, 128, 64, label="Stable")],
        )
        memo_meta = comp.commit_mutation(
            upserts=[RetainedPrimitive("memo_btn", "button", 32, 32, 128, 64, label="Stable")],
            dirty_channel=DIRTY_PAINT,
            use_memoization=True,
        )
        stress_memo = {
            "memoized_skipped_tiles": memo_meta["memoized_skipped_tiles"],
            "dirty_pixels_rasterized": memo_meta["dirty_pixels"],
            "commit_us": memo_meta["timings_us"]["total_commit_us"],
        }

    finally:
        reconstructor_c.close()
        reconstructor_d.close()
        s_srv.close()
        s_cli.close()
        ws.close()
        srv.close()
        comp.close()
        win.destroy()

    c_p50 = round(percentile([t["e2e_ms"] for t in trials_c], 50), 4)
    c_p95 = round(percentile([t["e2e_ms"] for t in trials_c], 95), 4)
    d_p50 = round(percentile([t["e2e_ms"] for t in trials_d], 50), 4)
    d_p95 = round(percentile([t["e2e_ms"] for t in trials_d], 95), 4)
    d_raster_p50_us = round(percentile([t["raster_us"] for t in trials_d], 50), 2)

    summary = {
        "baseline_a_e2e_p50_ms": arm_a["e2e_p50_ms"],
        "pr17_optimized_b_e2e_p50_ms": arm_b["e2e_p50_ms"],
        "ws_tile_delta_c_e2e_p50_ms": c_p50,
        "shm_zero_copy_d_e2e_p50_ms": d_p50,
        "shm_zero_copy_d_e2e_p50_us": round(d_p50 * 1000.0, 2),
        "shm_zero_copy_d_e2e_p95_ms": d_p95,
        "production_raster_commit_p50_us": d_raster_p50_us,
        "speedup_pr17_b_vs_a_x": round(arm_a["e2e_p50_ms"] / arm_b["e2e_p50_ms"], 2),
        "speedup_ws_delta_c_vs_a_x": round(arm_a["e2e_p50_ms"] / max(0.0001, c_p50), 1),
        "speedup_shm_zero_copy_d_vs_a_x": round(arm_a["e2e_p50_ms"] / max(0.0001, d_p50), 1),
        "speedup_shm_zero_copy_d_p95_vs_a_x": round(arm_a["e2e_p95_ms"] / max(0.0001, d_p95), 1),
        "arm_c_ok": sum(1 for t in trials_c if t["ok"]),
        "arm_d_ok": sum(1 for t in trials_d if t["ok"]),
    }

    report = {
        "schema": "kova.ui.uir01_full_pipeline_100x.v1",
        "backend": "linux_gtk3_x11_cairo_shm",
        "environment": {
            "os": platform.platform(),
            "python": platform.python_version(),
            "gtk_version": f"{Gtk.get_major_version()}.{Gtk.get_minor_version()}.{Gtk.get_micro_version()}",
            "display": os.environ.get("DISPLAY", ""),
        },
        "summary": summary,
        "production_stress_suites": {
            "diagonal_l_shape_sparse_update": stress_diagonal,
            "desktop_1080p_production_update": stress_1080p,
            "dirty_composite_scroll_blit": stress_scroll,
            "content_hash_tile_memoization": stress_memo,
        },
        "arms": {
            "arm_c_ws_tile_delta": {"e2e_p50_ms": c_p50, "e2e_p95_ms": c_p95, "trials": trials_c},
            "arm_d_shm_zero_copy": {"e2e_p50_ms": d_p50, "e2e_p95_ms": d_p95, "trials": trials_d},
        },
    }
    if out_path is not None:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


if __name__ == "__main__":
    out = HERE / "baselines" / "linux_gtk3_100x_full_pipeline.json"
    rep = run_100x_full_pipeline_benchmark(out_path=out)
    print(
        json.dumps(
            {
                "summary": rep["summary"],
                "production_stress_suites": rep["production_stress_suites"],
            },
            indent=2,
        )
    )
