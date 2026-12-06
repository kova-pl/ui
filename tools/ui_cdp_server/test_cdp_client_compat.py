#!/usr/bin/env python3
"""KOV-615 (UI N8): End-to-End GTK3/X11 Test for Pinned Agent Client CDP Compatibility Subset."""

from __future__ import annotations

import pathlib
import sys
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import gi  # type: ignore  # noqa: E402

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gtk  # type: ignore  # noqa: E402
from PIL import Image  # noqa: E402

from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.client_compat_facade import ClientCompatFacade  # noqa: E402
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter  # noqa: E402
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter  # noqa: E402
from tools.ui_cdp_server.pinned_agent_client import (  # noqa: E402
    ClientCompatError,
    PinnedAgentCdpClient,
    verify_upgrade_compatibility,
)


def _pump(rounds: int = 8) -> None:
    for _ in range(rounds):
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)
        time.sleep(0.004)


def main() -> int:
    Gtk.init([])
    checks = 0
    width, height = 340, 240
    win = Gtk.Window(title="KovaUI N8 Compat E2E")
    win.set_decorated(False)
    win.set_resizable(False)
    win.set_default_size(width, height)
    win.set_size_request(width, height)
    vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
    gtk_btn = Gtk.Button(label="Submit Order (0)")
    gtk_entry = Gtk.Entry()
    gtk_entry.set_text("")
    vbox.pack_start(gtk_btn, False, False, 8)
    vbox.pack_start(gtk_entry, False, False, 8)
    win.add(vbox)
    win.show_all()
    _pump(12)

    state = {"submits": 0, "note": ""}

    def readback(_tid: str) -> CaptureFrameBuffer | None:
        _pump(4)
        gdk_win = win.get_window()
        if gdk_win is None:
            return None
        pb = Gdk.pixbuf_get_from_window(gdk_win, 0, 0, width, height)
        if pb is None:
            return None
        mode = "RGBA" if pb.get_n_channels() == 4 else "RGB"
        img = Image.frombytes(mode, (pb.get_width(), pb.get_height()), pb.get_pixels(), "raw", mode, pb.get_rowstride(), 1)
        return CaptureFrameBuffer(width=width, height=height, rgb_bytes=img.convert("RGB").tobytes())

    srv = NativeCdpServer(application_run_id="run_n8_compat_01")
    dom_ax = DomAxAdapter("wt_n8", "ca261de", "bld_n8_01")
    inp = TargetedInputAdapter(dom_ax)
    cap = NativeCaptureAdapter(srv.application_run_id, "linux_gtk3_x11", "window", readback)
    facade = ClientCompatFacade(srv, dom_ax, inp)

    dom_ax.attach_to_server(srv)
    inp.attach_to_server(srv)
    cap.attach_to_server(srv)
    facade.attach()

    tid = srv.add_target("N8 Order Form")
    root_id = dom_ax.mount_node(tid, "tpl_form", "inst_form", "gtk_box_0", "group", "Order Form", {"x": 0.0, "y": 0.0, "width": 340.0, "height": 240.0}, file="examples/order.kova", line=5, column=1)
    btn_id = dom_ax.mount_node(tid, "tpl_submit", "inst_submit", "gtk_btn_1", "button", "Submit Order (0)", {"x": 20.0, "y": 20.0, "width": 180.0, "height": 42.0}, z_index=2, parent_id=root_id, file="examples/order.kova", line=12, column=3)
    entry_id = dom_ax.mount_node(tid, "tpl_note", "inst_note", "gtk_entry_2", "textbox", "Order Note", {"x": 20.0, "y": 80.0, "width": 260.0, "height": 38.0}, z_index=2, parent_id=root_id, file="examples/order.kova", line=18, column=3)

    def on_submit(node: object) -> None:
        state["submits"] += 1
        dom_ax.get_node(btn_id).name = f"Submit Order ({state['submits']})"  # type: ignore[union-attr]
        gtk_btn.set_label(f"Submit Order ({state['submits']})")
        win.queue_draw()
        _pump(8)
        cap.advance_state()

    def on_note(node: object, _t: str) -> None:
        state["note"] = dom_ax.get_node(entry_id).value  # type: ignore[union-attr]
        gtk_entry.set_text(state["note"])
        win.queue_draw()
        _pump(8)
        cap.advance_state()

    inp.on_click(btn_id, on_submit)
    inp.on_text(entry_id, on_note)

    client = PinnedAgentCdpClient(srv.http_url)
    try:
        # 1. Connect -> domain bootstrap -> frameTree + initialization events
        boot = client.connect()
        assert boot["frame_tree"]["frame"]["mimeType"] == "application/x-kova-native-ui"
        ev_names = [e.get("method") for e in client.observed_events]
        assert "DOM.documentUpdated" in ev_names
        assert "Runtime.executionContextCreated" in ev_names
        ctx_ev = [e for e in client.observed_events if e.get("method") == "Runtime.executionContextCreated"][0]
        assert ctx_ev["params"]["context"]["auxData"]["jsExecutionSupported"] is False
        checks += 4

        # 2. Observe initial screenshot & high-level WidgetLocator
        shot0 = client.capture_screenshot()
        btn_loc = client.locate(role="button", name_contains="Submit Order")
        note_loc = client.locate(template_id="tpl_note")
        props0 = btn_loc.read_properties()
        assert props0["name"] == "Submit Order (0)"
        assert props0["templateId"] == "tpl_submit"
        checks += 3

        # 3. Act via high-level locators (click + fill) -> Verify native pixels & AX state
        btn_loc.click()
        note_loc.fill("ship-express")
        shot1 = client.capture_screenshot(expect_visual_change=True)
        assert shot1["png_sha256"] != shot0["png_sha256"]
        assert client.locate(template_id="tpl_submit").read_properties()["name"] == "Submit Order (1)"
        assert client.locate(template_id="tpl_note").read_properties()["value"] == "ship-express"
        checks += 3

        # 4. Scroll shifts DOM.getContentQuads accurately (real semantics, never static dummy)
        q_before = client.locate(template_id="tpl_note").quad
        client.call("Input.dispatchMouseEvent", {"type": "mouseWheel", "x": 50.0, "y": 50.0, "deltaX": 0.0, "deltaY": 30.0})
        q_after = client.locate(template_id="tpl_note").quad
        assert abs((q_before[1] - q_after[1]) - 30.0) < 1e-6
        checks += 2

        # 5. RemoteObject lifetime: released or generation-bumped objectId fails with stale_target
        raw_obj = client.call("DOM.resolveNode", {"backendNodeId": btn_id})["object"]
        oid = raw_obj["objectId"]
        facade.notify_document_updated(tid)
        try:
            client.call("Runtime.getProperties", {"objectId": oid})
            raise AssertionError("Expected stale objectId after notify_document_updated")
        except ClientCompatError as exc:
            assert exc.category == "stale_target"
            checks += 2

        # 6. Unsupported JS/CSS/navigation fail explicitly (never evaluate as Kovar or return {})
        for bad_method, bad_params in (
            ("Runtime.evaluate", {"expression": "1 + 1"}),
            ("Runtime.callFunctionOn", {"functionDeclaration": "function(){}"}),
            ("Page.navigate", {"url": "https://example.com"}),
            ("CSS.getComputedStyleForNode", {"nodeId": btn_id}),
            ("Network.enable", {}),
        ):
            try:
                client.call(bad_method, bad_params)
                raise AssertionError(f"Expected {bad_method} to fail explicitly")
            except ClientCompatError as exc:
                assert exc.category == "unsupported_capability"
                checks += 1

        # 7. Full Reconnect preserves live native state and creates fresh sessionId
        old_sid = client.session_id
        reconn = client.reconnect()
        assert reconn["session_id"] != old_sid
        assert client.locate(template_id="tpl_note").read_properties()["value"] == "ship-express"
        checks += 2

        # 8. Client upgrade breakage detector catches version drift, removed method, or illegal JS flag
        manifest = facade.get_support_manifest()
        assert verify_upgrade_compatibility(manifest)["compatible"] is True
        drifted_ver = dict(manifest, pinned_client_profile=dict(manifest["pinned_client_profile"], locked_version="2.0.0"))
        assert not verify_upgrade_compatibility(drifted_ver)["compatible"]
        broken_methods = dict(manifest, supported_facade_methods=["Page.enable"])
        res_broken = verify_upgrade_compatibility(broken_methods)
        assert not res_broken["compatible"] and any("missing_required_methods" in i for i in res_broken["issues"])
        checks += 3

        print(f"test_cdp_client_compat: {checks} checks PASS")
        return 0
    finally:
        client.close()
        srv.close()
        win.destroy()
        _pump(4)


if __name__ == "__main__":
    raise SystemExit(main())
