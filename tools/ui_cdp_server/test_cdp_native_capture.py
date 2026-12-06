#!/usr/bin/env python3
"""KOV-610 (UI N6): Real Linux GTK3/X11 Page.captureScreenshot + frame identity wire-level test."""

from __future__ import annotations

import base64
import io
import pathlib
import sys
import time

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, Gtk  # noqa: E402
from PIL import Image  # noqa: E402

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def _pump_gtk(n: int = 8) -> None:
    for _ in range(n):
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)
        time.sleep(0.004)


def main() -> int:
    checks = 0
    width, height = 320, 240
    win = Gtk.Window(title="KovaUI N6 Real GTK3 Capture")
    win.set_default_size(width, height)
    win.set_size_request(width, height)
    win.set_resizable(False)
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    btn = Gtk.Button(label="Initial Button")
    entry = Gtk.Entry()
    entry.set_text("hello")
    box.pack_start(btn, False, False, 8)
    box.pack_start(entry, False, False, 8)
    win.add(box)
    win.show_all()
    _pump_gtk(12)

    simulate_backend_failure = {"fail": False}
    freeze_stale_buffer: dict[str, CaptureFrameBuffer | None] = {"buf": None}

    def gtk_readback(_target_id: str) -> CaptureFrameBuffer | None:
        if simulate_backend_failure["fail"]:
            return None
        if freeze_stale_buffer["buf"] is not None:
            return freeze_stale_buffer["buf"]
        gdk_win = win.get_window()
        if gdk_win is None:
            return None
        pb = Gdk.pixbuf_get_from_window(gdk_win, 0, 0, width, height)
        if pb is None:
            return None
        mode = "RGBA" if pb.get_n_channels() == 4 else "RGB"
        img = Image.frombytes(mode, (pb.get_width(), pb.get_height()), pb.get_pixels(), "raw", mode, pb.get_rowstride(), 1)
        return CaptureFrameBuffer(width=width, height=height, rgb_bytes=img.convert("RGB").tobytes(), device_scale_factor=1.0)

    srv = NativeCdpServer(application_run_id="run_n6_gtk3_0001")
    cap = NativeCaptureAdapter(
        application_run_id=srv.application_run_id,
        backend="linux_gtk3_x11",
        capture_scope="window",
        readback_fn=gtk_readback,
        missing_system_effects=["compositor_drop_shadow", "os_menu_bar"],
    )
    cap.attach_to_server(srv)

    try:
        tid = srv.add_target("Real GTK3 Window")
        client = RawCdpClient("127.0.0.1", srv.port, srv.ws_browser_path)
        try:
            sid = client.send_command("Target.attachToTarget", {"targetId": tid})["result"]["sessionId"]

            # 1. Page.getLayoutMetrics matches real GTK3 window size
            m = client.send_command("Page.getLayoutMetrics", {}, session_id=sid)["result"]
            assert m["cssLayoutViewport"]["clientWidth"] == 320.0
            assert m["cssLayoutViewport"]["clientHeight"] == 240.0
            checks += 2

            # 2. Full-window real GTK3 Page.captureScreenshot (standard CDP response has ONLY 'data')
            r1 = client.send_command("Page.captureScreenshot", {}, session_id=sid)["result"]
            assert list(r1.keys()) == ["data"]
            img1 = Image.open(io.BytesIO(base64.b64decode(r1["data"])))
            assert img1.size == (320, 240)
            rec1 = client.send_command("KovaDev.getLastCaptureReceipt", {}, session_id=sid)["result"]
            assert rec1["frame_id"] == 1 and rec1["backend"] == "linux_gtk3_x11"
            assert "compositor_drop_shadow" in rec1["missing_system_effects"]
            checks += 4

            # 3. Cropped + scaled screenshot matches coordinate contract
            r_crop = client.send_command(
                "Page.captureScreenshot",
                {"clip": {"x": 10, "y": 10, "width": 160, "height": 100, "scale": 0.5}},
                session_id=sid,
            )["result"]
            img_crop = Image.open(io.BytesIO(base64.b64decode(r_crop["data"])))
            assert img_crop.size == (80, 50)
            checks += 1

            # 4. Mutate real GTK3 widgets -> new frame_id & distinct pixel hash
            btn.set_label("UPDATED BUTTON LABEL!!!")
            entry.set_text("kova-ui-updated-state")
            win.queue_draw()
            _pump_gtk(8)
            cap.advance_state(state_revision=1)
            r2 = client.send_command("Page.captureScreenshot", {"expectVisualChange": True}, session_id=sid)["result"]
            assert "data" in r2
            rec2 = client.send_command("KovaDev.getLastCaptureReceipt", {}, session_id=sid)["result"]
            assert rec2["frame_id"] == 3 and rec2["content_sha256"] != rec1["content_sha256"]
            checks += 2

            # 5. Stale texture with bumped state_revision is REJECTED
            freeze_stale_buffer["buf"] = gtk_readback(tid)
            cap.advance_state(state_revision=2)
            r_stale = client.send_command("Page.captureScreenshot", {"expectVisualChange": True}, session_id=sid)
            assert "error" in r_stale and r_stale["error"]["code"] == -32004
            freeze_stale_buffer["buf"] = None
            checks += 1

            # 6. Native capture backend failure returns explicit error (no fake placeholder fallback!)
            simulate_backend_failure["fail"] = True
            r_fail = client.send_command("Page.captureScreenshot", {}, session_id=sid)
            assert "error" in r_fail and r_fail["error"]["code"] == -32004
            simulate_backend_failure["fail"] = False
            checks += 1

            # 7. Cancelled explicit capture request is rejected cleanly
            cap.cancel_request("req_cancel_42")
            r_can = client.send_command("Page.captureScreenshot", {"requestId": "req_cancel_42"}, session_id=sid)
            assert "error" in r_can and r_can["error"]["code"] == -32007
            checks += 1
        finally:
            client.close()

        # 8. Pure Kova hygiene check
        kova_src = (REPO_ROOT / "x/ui/cdp_capture.kova").read_text(encoding="utf-8")
        code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
        assert "fn is_fresh_frame_receipt" in kova_src
        for forbidden in ("::", "orelse", "++"):
            assert forbidden not in code_only
        checks += 4
    finally:
        srv.close()
        win.destroy()
        _pump_gtk(4)

    print(f"PASS ui-n6-native-capture-gtk3 (KOV-610): real GTK3 X11 Page.captureScreenshot, {checks} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
