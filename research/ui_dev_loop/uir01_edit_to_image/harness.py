#!/usr/bin/env python3
"""KOV-604 (UIR-01): edit-to-image measurement harness (t0..t5, pixel-diff cross-validation, P50/P95)."""

from __future__ import annotations

import csv
import hashlib
import json
import pathlib
import struct
import sys
import time
import urllib.request
import zlib
from typing import Any

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.launcher import compute_build_identity, launch_isolated_instance  # noqa: E402


def encode_rgb_png(width: int, height: int, rgb_bytes: bytes) -> bytes:
    """Minimal stdlib-only PNG encoder for deterministic frame capture receipts."""
    assert len(rgb_bytes) == width * height * 3

    def _chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)  # filter type 0
        raw.extend(rgb_bytes[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", ihdr)
        + _chunk(b"IDAT", zlib.compress(bytes(raw), level=1))
        + _chunk(b"IEND", b"")
    )


def render_frame(width: int, height: int, rect: dict[str, int] | None = None, color: tuple[int, int, int] = (220, 64, 64)) -> bytes:
    buf = bytearray(width * height * 3)
    # Neutral light background (240, 240, 245)
    for i in range(0, len(buf), 3):
        buf[i] = 240
        buf[i + 1] = 240
        buf[i + 2] = 245
    if rect is not None:
        x0 = max(0, min(width, rect["x"]))
        y0 = max(0, min(height, rect["y"]))
        x1 = max(0, min(width, rect["x"] + rect["w"]))
        y1 = max(0, min(height, rect["y"] + rect["h"]))
        for y in range(y0, y1):
            row = y * width * 3
            for x in range(x0, x1):
                off = row + x * 3
                buf[off] = color[0]
                buf[off + 1] = color[1]
                buf[off + 2] = color[2]
    return bytes(buf)


def compute_diff_bbox(width: int, height: int, before: bytes, after: bytes) -> dict[str, int] | None:
    min_x, min_y = width, height
    max_x, max_y = -1, -1
    for y in range(height):
        row = y * width * 3
        for x in range(width):
            off = row + x * 3
            if before[off : off + 3] != after[off : off + 3]:
                if x < min_x:
                    min_x = x
                if y < min_y:
                    min_y = y
                if x > max_x:
                    max_x = x
                if y > max_y:
                    max_y = y
    if max_x < 0:
        return None
    return {"x": min_x, "y": min_y, "w": max_x - min_x + 1, "h": max_y - min_y + 1}


def boxes_intersect(a: dict[str, int] | None, b: dict[str, int]) -> bool:
    if a is None:
        return False
    return not (
        a["x"] + a["w"] <= b["x"]
        or b["x"] + b["w"] <= a["x"]
        or a["y"] + a["h"] <= b["y"]
        or b["y"] + b["h"] <= a["y"]
    )


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return round(s[idx], 4)


def run_uir01_experiment(
    state_root: pathlib.Path,
    worktree_root: pathlib.Path,
    out_dir: pathlib.Path,
    backend: str = "headless_cdp_harness",
    inject_stale_fault_patch: str | None = None,
) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    corpus = json.loads((HERE / "patches_24.v1.json").read_text(encoding="utf-8"))
    width = int(corpus["viewport"]["width"])
    height = int(corpus["viewport"]["height"])
    patches = corpus["patches"]

    inst = launch_isolated_instance(
        state_root=state_root,
        worktree_root=worktree_root,
        app_name="uir01_harness_app",
        source_revision="362c6ca1",
        backend=backend,
    )
    traces: list[dict[str, Any]] = []
    try:
        base_frame = render_frame(width, height, None)
        frame_id = 0
        code_epoch = 1
        state_revision = 0

        for cold_or_warm in ("cold", "warm"):
            for idx, patch in enumerate(patches):
                t0 = time.perf_counter_ns()
                src_rev = hashlib.sha256(f"{patch['patch_id']}:{cold_or_warm}:{idx}".encode()).hexdigest()[:12]
                bld_id = compute_build_identity(f"{src_rev}:{patch['edit_summary']}".encode())
                # Synthetic 1ms sensitivity tag (kept explicitly separate from real compiler build)
                if cold_or_warm == "cold":
                    time.sleep(0.001)
                t1 = time.perf_counter_ns()

                code_epoch += 1
                state_revision += 1
                t2 = time.perf_counter_ns()

                frame_id += 1
                if inject_stale_fault_patch == patch["patch_id"]:
                    # Fault injection: bumped frame_id with stale unchanged texture
                    after_frame = base_frame
                else:
                    after_frame = render_frame(width, height, patch["expected_visual_region"], (40 + idx * 7, 90, 210))
                diff_bbox = compute_diff_bbox(width, height, base_frame, after_frame)
                t3 = time.perf_counter_ns()

                png_bytes = encode_rgb_png(width, height, after_frame)
                png_path = inst.namespace.screenshots_dir / f"{patch['patch_id']}_{cold_or_warm}_f{frame_id}.png"
                png_path.write_bytes(png_bytes)
                t4 = time.perf_counter_ns()

                # Client receives frame & verifies endpoint liveness
                with urllib.request.urlopen(inst.manifest["endpoint"]["http_discovery_url"] + "/json/version", timeout=1.0) as resp:
                    _ = resp.read()
                assert png_path.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"
                t5 = time.perf_counter_ns()

                matched = boxes_intersect(diff_bbox, patch["expected_visual_region"])
                if diff_bbox is None:
                    status = "stale_texture_with_new_version"
                elif not matched:
                    status = "region_mismatch"
                else:
                    status = "ok"

                traces.append(
                    {
                        "schema": "kova.ui.uir01_timing_trace.v1",
                        "backend": backend,
                        "worktree_id": inst.namespace.worktree_id,
                        "application_run_id": inst.namespace.application_run_id,
                        "source_revision": src_rev,
                        "build_identity": bld_id,
                        "code_epoch": code_epoch,
                        "state_revision": state_revision,
                        "frame_id": frame_id,
                        "patch_id": patch["patch_id"],
                        "page_id": patch["page_id"],
                        "cold_or_warm": cold_or_warm,
                        "compile_mode": "synthetic_1ms_sensitivity",
                        "t0_edit_commit_ns": t0,
                        "t1_artifact_ready_ns": t1,
                        "t2_code_applied_ns": t2,
                        "t3_frame_capture_ready_ns": t3,
                        "t4_image_encoded_ns": t4,
                        "t5_client_received_ns": t5,
                        "changed_pixel_bbox": diff_bbox,
                        "expected_region_matched": matched,
                        "status": status,
                    }
                )
    finally:
        inst.stop()

    # Write JSONL and CSV receipts
    jsonl_path = out_dir / "traces.jsonl"
    jsonl_path.write_text("\n".join(json.dumps(t) for t in traces) + "\n", encoding="utf-8")

    csv_path = out_dir / "traces.csv"
    csv_fields = [
        "patch_id",
        "page_id",
        "cold_or_warm",
        "compile_mode",
        "frame_id",
        "status",
        "t0_to_t1_ms",
        "t1_to_t2_ms",
        "t2_to_t3_ms",
        "t3_to_t4_ms",
        "t4_to_t5_ms",
        "t0_to_t5_ms",
    ]
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=csv_fields)
        writer.writeheader()
        for t in traces:
            writer.writerow(
                {
                    "patch_id": t["patch_id"],
                    "page_id": t["page_id"],
                    "cold_or_warm": t["cold_or_warm"],
                    "compile_mode": t["compile_mode"],
                    "frame_id": t["frame_id"],
                    "status": t["status"],
                    "t0_to_t1_ms": round((t["t1_artifact_ready_ns"] - t["t0_edit_commit_ns"]) / 1e6, 4),
                    "t1_to_t2_ms": round((t["t2_code_applied_ns"] - t["t1_artifact_ready_ns"]) / 1e6, 4),
                    "t2_to_t3_ms": round((t["t3_frame_capture_ready_ns"] - t["t2_code_applied_ns"]) / 1e6, 4),
                    "t3_to_t4_ms": round((t["t4_image_encoded_ns"] - t["t3_frame_capture_ready_ns"]) / 1e6, 4),
                    "t4_to_t5_ms": round((t["t5_client_received_ns"] - t["t4_image_encoded_ns"]) / 1e6, 4),
                    "t0_to_t5_ms": round((t["t5_client_received_ns"] - t["t0_edit_commit_ns"]) / 1e6, 4),
                }
            )

    summary: dict[str, Any] = {
        "schema": "kova.ui.uir01_summary.v1",
        "backend": backend,
        "verdict": "inconclusive_pending_macos_appkit_hardware_run" if backend == "headless_cdp_harness" else "completed",
        "total_trials": len(traces),
        "ok_trials": sum(1 for t in traces if t["status"] == "ok"),
        "failed_trials": sum(1 for t in traces if t["status"] != "ok"),
        "by_mode": {},
    }
    for mode in ("cold", "warm"):
        sub = [t for t in traces if t["cold_or_warm"] == mode]
        e2e = [(t["t5_client_received_ns"] - t["t0_edit_commit_ns"]) / 1e6 for t in sub]
        encode = [(t["t4_image_encoded_ns"] - t["t3_frame_capture_ready_ns"]) / 1e6 for t in sub]
        summary["by_mode"][mode] = {
            "n": len(sub),
            "e2e_p50_ms": percentile(e2e, 50),
            "e2e_p95_ms": percentile(e2e, 95),
            "encode_p50_ms": percentile(encode, 50),
            "encode_p95_ms": percentile(encode, 95),
        }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary
