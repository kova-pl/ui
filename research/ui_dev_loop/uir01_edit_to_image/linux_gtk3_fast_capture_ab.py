#!/usr/bin/env python3
"""KOV-614 / UIR-01 Optimization A/B Benchmark:
Event-driven GTK3 FrameClock frame-ready notification + X11 damage-rect partial readback
vs. Baseline A (fixed-sleep GTK pump + full-window Gdk.pixbuf_get_from_window).

Runs all 24 pre-registered UIR-01 patches on live Linux GTK3/X11 (DISPLAY=:1) and measures:
  - layout + frame-ready wait latency (no blind sleep loops)
  - X11 readback pixel count & latency (damage-rect union vs full viewport)
  - PNG encode + localhost HTTP delivery + end-to-end p50/p95 speedup
  - Pixel-diff region accuracy (24/24 expected region match)
"""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import platform
import sys
import tempfile
import time
import urllib.request
from typing import Any

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
import cairo  # noqa: E402
from gi.repository import Gdk, GdkPixbuf, GLib, Gtk  # noqa: E402
from PIL import Image  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))
sys.path.insert(0, str(HERE))

from harness import boxes_intersect, compute_diff_bbox, encode_rgb_png, percentile  # noqa: E402
from linux_gtk3_baseline import _capture_gtk_rgb, _pump_gtk  # noqa: E402
from tools.ui_dev_session.launcher import compute_build_identity, launch_isolated_instance  # noqa: E402


def _rect_union(
    a: tuple[int, int, int, int] | None,
    b: tuple[int, int, int, int] | None,
    width: int,
    height: int,
    pad: int = 4,
) -> tuple[int, int, int, int]:
    """Compute clamped union bounding box (x, y, w, h) with small GTK theme/shadow padding."""
    rects = [r for r in (a, b) if r is not None]
    if not rects:
        return (0, 0, width, height)
    x0 = max(0, min(r[0] for r in rects) - pad)
    y0 = max(0, min(r[1] for r in rects) - pad)
    x1 = min(width, max(r[0] + r[2] for r in rects) + pad)
    y1 = min(height, max(r[1] + r[3] for r in rects) + pad)
    return (x0, y0, max(1, x1 - x0), max(1, y1 - y0))


def _capture_gtk_damage_rect(
    win: Gtk.Window,
    rect: tuple[int, int, int, int],
) -> Image.Image:
    """Read back ONLY the dirty damage rectangle from the live X11/GDK window."""
    gdk_win = win.get_window()
    assert gdk_win is not None, "GTK window is not realized"
    x, y, w, h = rect
    pixbuf = Gdk.pixbuf_get_from_window(gdk_win, x, y, w, h)
    assert pixbuf is not None, "Gdk.pixbuf_get_from_window(damage_rect) returned None"
    n_ch = pixbuf.get_n_channels()
    rowstride = pixbuf.get_rowstride()
    raw = pixbuf.get_pixels()
    mode = "RGBA" if n_ch == 4 else "RGB"
    img = Image.frombytes(mode, (pixbuf.get_width(), pixbuf.get_height()), raw, "raw", mode, rowstride, 1)
    if img.size != (w, h):
        img = img.resize((w, h))
    return img.convert("RGB")


class FastGtk3PageHost:
    """Real GTK3 native window supporting both Baseline A and Optimized B capture paths."""

    def __init__(self, width: int, height: int) -> None:
        self.width = width
        self.height = height
        self.win = Gtk.Window(title="KovaUI KOV-614 Event-Driven Damage-Rect Host")
        self.win.set_default_size(width, height)
        self.win.set_size_request(width, height)
        self.win.set_resizable(False)
        self.fixed = Gtk.Fixed()
        self.fixed.set_size_request(width, height)
        self.win.add(self.fixed)
        self.active_widget: Gtk.Widget | None = None
        self.active_rect: tuple[int, int, int, int] | None = None
        self.win.show_all()
        _pump_gtk(10)
        # Seed full-frame RGB cache once after initial realization
        self._cached_img = Image.frombytes("RGB", (width, height), _capture_gtk_rgb(self.win, width, height))
        self._frame_clock = self.win.get_frame_clock()

    def wait_frame_ready_event_driven(self, timeout_ms: int = 120) -> dict[str, Any]:
        """True event-driven frame-ready wait via Gdk.FrameClock::after-paint on GLib.MainContext.

        Uses blocking GLib.MainContext.default().iteration(True) with a GLib.timeout_add
        safety guard: zero blind sleeps, zero busy polling, wakes at the exact instant GTK
        completes layout + paint and flushes X11.
        """
        t_start = time.perf_counter_ns()
        state = {"done": False, "source": "timeout"}
        ctx = GLib.MainContext.default()
        handler_id: int | None = None

        if self._frame_clock is not None:
            def _on_after_paint(_clock: Any) -> None:
                state["done"] = True
                state["source"] = "gdk_frame_clock_after_paint"

            handler_id = self._frame_clock.connect("after-paint", _on_after_paint)
            self._frame_clock.request_phase(Gdk.FrameClockPhase.LAYOUT | Gdk.FrameClockPhase.PAINT)

        def _on_timeout() -> bool:
            state["done"] = True
            return False

        timeout_id = GLib.timeout_add(timeout_ms, _on_timeout)
        iterations = 0
        try:
            while not state["done"]:
                ctx.iteration(True)
                iterations += 1
        finally:
            GLib.source_remove(timeout_id)
            if handler_id is not None and self._frame_clock is not None:
                self._frame_clock.disconnect(handler_id)

        # Ensure X11 draw commands are flushed before partial damage-rect readback
        display = Gdk.Display.get_default()
        if display is not None:
            display.flush()
            display.sync()

        return {
            "wait_ms": (time.perf_counter_ns() - t_start) / 1e6,
            "source": state["source"],
            "iterations": iterations,
        }

    def _build_widget(self, patch: dict[str, Any], idx: int) -> tuple[Gtk.Widget, tuple[int, int, int, int]]:
        r = patch["expected_visual_region"]
        page_id = patch["page_id"]
        w = max(16, min(self.width - r["x"], r["w"]))
        h = max(16, min(self.height - r["y"], r["h"]))

        if page_id == "form_modal":
            widget: Gtk.Widget = Gtk.Button(label=patch["patch_id"][:14])
            if "disable" in patch["patch_id"]:
                widget.set_sensitive(False)
        elif page_id == "long_list":
            lb = Gtk.ListBox()
            row = Gtk.ListBoxRow()
            row.add(Gtk.Label(label=f"Row {idx}: {patch['category']}"))
            lb.add(row)
            widget = lb
        elif page_id == "async_search":
            entry = Gtk.Entry()
            entry.set_text(f"q={patch['patch_id'][:10]}")
            widget = entry
        else:
            surf = cairo.ImageSurface(cairo.FORMAT_RGB24, w, h)
            cr = cairo.Context(surf)
            cr.set_source_rgb(0.15 + (idx % 5) * 0.12, 0.35, 0.78)
            cr.rectangle(0, 0, w, h)
            cr.fill()
            cr.set_source_rgb(1.0, 1.0, 1.0)
            cr.set_line_width(2.0)
            cr.rectangle(2, 2, max(1, w - 4), max(1, h - 4))
            cr.stroke()
            surf.flush()
            bgra = bytes(surf.get_data())
            rgb = bytearray(w * h * 3)
            for i in range(w * h):
                rgb[i * 3] = bgra[i * 4 + 2]
                rgb[i * 3 + 1] = bgra[i * 4 + 1]
                rgb[i * 3 + 2] = bgra[i * 4]
            pb = GdkPixbuf.Pixbuf.new_from_bytes(
                GLib.Bytes.new(bytes(rgb)), GdkPixbuf.Colorspace.RGB, False, 8, w, h, w * 3
            )
            widget = Gtk.Image.new_from_pixbuf(pb)

        widget.set_size_request(w, h)
        return widget, (int(r["x"]), int(r["y"]), w, h)

    def reset_blank(self, optimized: bool) -> bytes:
        prev_rect = self.active_rect
        if self.active_widget is not None:
            self.fixed.remove(self.active_widget)
            self.active_widget = None
            self.active_rect = None
        self.win.queue_draw()
        if not optimized:
            _pump_gtk(6)
            rgb = _capture_gtk_rgb(self.win, self.width, self.height)
            self._cached_img = Image.frombytes("RGB", (self.width, self.height), rgb)
            return rgb

        self.wait_frame_ready_event_driven()
        dmg = _rect_union(prev_rect, None, self.width, self.height)
        patch_img = _capture_gtk_damage_rect(self.win, dmg)
        self._cached_img.paste(patch_img, (dmg[0], dmg[1]))
        return self._cached_img.tobytes()

    def apply_patch(self, patch: dict[str, Any], idx: int, optimized: bool) -> tuple[bytes, dict[str, Any]]:
        prev_rect = self.active_rect
        if self.active_widget is not None:
            self.fixed.remove(self.active_widget)
            self.active_widget = None
            self.active_rect = None

        widget, new_rect = self._build_widget(patch, idx)
        self.fixed.put(widget, new_rect[0], new_rect[1])
        self.active_widget = widget
        self.active_rect = new_rect
        self.win.show_all()

        if not optimized:
            self.win.queue_draw()
            t_wait0 = time.perf_counter_ns()
            _pump_gtk(6)
            t_wait1 = time.perf_counter_ns()
            rgb = _capture_gtk_rgb(self.win, self.width, self.height)
            t_read1 = time.perf_counter_ns()
            self._cached_img = Image.frombytes("RGB", (self.width, self.height), rgb)
            return rgb, {
                "wait_ms": (t_wait1 - t_wait0) / 1e6,
                "readback_ms": (t_read1 - t_wait1) / 1e6,
                "damage_rect": {"x": 0, "y": 0, "w": self.width, "h": self.height},
                "readback_pixels": self.width * self.height,
                "frame_ready_source": "fixed_sleep_pump",
            }

        dmg = _rect_union(prev_rect, new_rect, self.width, self.height)
        self.win.queue_draw_area(dmg[0], dmg[1], dmg[2], dmg[3])
        wait_info = self.wait_frame_ready_event_driven()
        t_read0 = time.perf_counter_ns()
        patch_img = _capture_gtk_damage_rect(self.win, dmg)
        self._cached_img.paste(patch_img, (dmg[0], dmg[1]))
        rgb = self._cached_img.tobytes()
        t_read1 = time.perf_counter_ns()
        return rgb, {
            "wait_ms": wait_info["wait_ms"],
            "readback_ms": (t_read1 - t_read0) / 1e6,
            "damage_rect": {"x": dmg[0], "y": dmg[1], "w": dmg[2], "h": dmg[3]},
            "readback_pixels": dmg[2] * dmg[3],
            "frame_ready_source": wait_info["source"],
        }

    def close(self) -> None:
        self.win.destroy()
        _pump_gtk(2)


def run_ab_benchmark(out_path: pathlib.Path | None = None) -> dict[str, Any]:
    corpus = json.loads((HERE / "patches_24.v1.json").read_text(encoding="utf-8"))
    width = int(corpus["viewport"]["width"])
    height = int(corpus["viewport"]["height"])
    total_pixels = width * height
    patches = corpus["patches"]

    results_by_arm: dict[str, dict[str, Any]] = {}
    with tempfile.TemporaryDirectory(prefix="kova-ui-ab-") as tmp:
        tmp_path = pathlib.Path(tmp)
        wt = tmp_path / "wt-ab"
        wt.mkdir()
        inst = launch_isolated_instance(
            state_root=tmp_path / "state",
            worktree_root=wt,
            app_name="uir01_linux_gtk3_ab",
            source_revision="31a820f",
            backend="gtk4",
        )
        host = FastGtk3PageHost(width, height)
        try:
            for arm_name, optimized in (
                ("baseline_a_fixed_sleep_full_readback", False),
                ("optimized_b_frame_clock_damage_rect", True),
            ):
                trials: list[dict[str, Any]] = []
                for idx, patch in enumerate(patches):
                    base_rgb = host.reset_blank(optimized=optimized)
                    t0 = time.perf_counter_ns()
                    src_rev = hashlib.sha256(f"{arm_name}:{patch['patch_id']}:{idx}".encode()).hexdigest()[:12]
                    _ = compute_build_identity(f"{src_rev}:{patch['edit_summary']}".encode())
                    t1 = time.perf_counter_ns()

                    after_rgb, cap_meta = host.apply_patch(patch, idx, optimized=optimized)
                    diff_bbox = compute_diff_bbox(width, height, base_rgb, after_rgb)
                    t3 = time.perf_counter_ns()

                    png_bytes = encode_rgb_png(width, height, after_rgb)
                    png_path = inst.namespace.screenshots_dir / f"{arm_name}_{patch['patch_id']}.png"
                    png_path.write_bytes(png_bytes)
                    t4 = time.perf_counter_ns()

                    with urllib.request.urlopen(
                        inst.manifest["endpoint"]["http_discovery_url"] + "/json/version", timeout=1.0
                    ) as resp:
                        _ = resp.read()
                    assert png_path.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"
                    t5 = time.perf_counter_ns()

                    matched = boxes_intersect(diff_bbox, patch["expected_visual_region"])
                    trials.append(
                        {
                            "patch_id": patch["patch_id"],
                            "page_id": patch["page_id"],
                            "ok": diff_bbox is not None and matched,
                            "e2e_ms": round((t5 - t0) / 1e6, 4),
                            "layout_and_readback_ms": round((t3 - t1) / 1e6, 4),
                            "wait_ms": round(cap_meta["wait_ms"], 4),
                            "readback_ms": round(cap_meta["readback_ms"], 4),
                            "png_encode_ms": round((t4 - t3) / 1e6, 4),
                            "http_deliver_ms": round((t5 - t4) / 1e6, 4),
                            "readback_pixels": cap_meta["readback_pixels"],
                            "pixel_ratio": round(cap_meta["readback_pixels"] / total_pixels, 4),
                            "damage_rect": cap_meta["damage_rect"],
                            "frame_ready_source": cap_meta["frame_ready_source"],
                        }
                    )

                e2es = [t["e2e_ms"] for t in trials]
                lrs = [t["layout_and_readback_ms"] for t in trials]
                waits = [t["wait_ms"] for t in trials]
                reads = [t["readback_ms"] for t in trials]
                px_ratios = [t["pixel_ratio"] for t in trials]
                results_by_arm[arm_name] = {
                    "count": len(trials),
                    "ok_count": sum(1 for t in trials if t["ok"]),
                    "e2e_p50_ms": round(percentile(e2es, 50), 4),
                    "e2e_p95_ms": round(percentile(e2es, 95), 4),
                    "layout_and_readback_p50_ms": round(percentile(lrs, 50), 4),
                    "wait_p50_ms": round(percentile(waits, 50), 4),
                    "readback_p50_ms": round(percentile(reads, 50), 4),
                    "avg_readback_pixel_ratio": round(sum(px_ratios) / len(px_ratios), 4),
                    "trials": trials,
                }
        finally:
            host.close()
            inst.stop()

    a = results_by_arm["baseline_a_fixed_sleep_full_readback"]
    b = results_by_arm["optimized_b_frame_clock_damage_rect"]
    speedup_e2e_p50 = round(a["e2e_p50_ms"] / max(0.001, b["e2e_p50_ms"]), 2)
    speedup_e2e_p95 = round(a["e2e_p95_ms"] / max(0.001, b["e2e_p95_ms"]), 2)
    pixel_reduction_pct = round((1.0 - b["avg_readback_pixel_ratio"]) * 100.0, 2)

    report = {
        "schema": "kova.ui.uir01_linux_damage_rect_ab.v1",
        "backend": "linux_gtk3_x11",
        "environment": {
            "os": platform.platform(),
            "python": platform.python_version(),
            "gtk_version": f"{Gtk.get_major_version()}.{Gtk.get_minor_version()}.{Gtk.get_micro_version()}",
            "display": os.environ.get("DISPLAY", ""),
            "viewport": {"width": width, "height": height},
        },
        "comparison": {
            "baseline_a_e2e_p50_ms": a["e2e_p50_ms"],
            "optimized_b_e2e_p50_ms": b["e2e_p50_ms"],
            "e2e_p50_speedup_x": speedup_e2e_p50,
            "baseline_a_e2e_p95_ms": a["e2e_p95_ms"],
            "optimized_b_e2e_p95_ms": b["e2e_p95_ms"],
            "e2e_p95_speedup_x": speedup_e2e_p95,
            "baseline_a_layout_readback_p50_ms": a["layout_and_readback_p50_ms"],
            "optimized_b_layout_readback_p50_ms": b["layout_and_readback_p50_ms"],
            "readback_pixel_reduction_pct": pixel_reduction_pct,
            "baseline_a_ok": a["ok_count"],
            "optimized_b_ok": b["ok_count"],
        },
        "arms": results_by_arm,
    }
    if out_path is not None:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


if __name__ == "__main__":
    out = HERE / "baselines" / "linux_gtk3_damage_rect_ab.json"
    rep = run_ab_benchmark(out_path=out)
    print(json.dumps({"environment": rep["environment"], "comparison": rep["comparison"]}, indent=2))
