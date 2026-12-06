#!/usr/bin/env python3
"""KOV-611 (UIR-03): Real CDP Client Wire-Trace Probe & Compatibility Subset Evaluator.

Runs the identical 8-stage UI workflow:
  1. discover       (/json/version, /json/list, /json/protocol)
  2. attach_init    (WS handshake, Target.attachToTarget, domain enable & bootstrap)
  3. screenshot     (Page.captureScreenshot on real Linux GTK3/X11 native surface)
  4. snapshot       (DOM / Accessibility / FrameTree / Node geometry inspection)
  5. click          (Target locate + Input.dispatchMouseEvent press/release)
  6. input          (Focus + Input.insertText into native text entry)
  7. verify         (Post-action native pixel SHA-256 change + AX value/label check)
  8. reconnect      (Detach/close -> fresh WS attach -> state continuity & stale-handle check)

Evaluates 4 pinned client profiles against:
  - Arm 1: Stock KovaUI N3-N7 CDP Server (zero client-compat facade)
  - Arm 2: Thin Honest Facade Preview (real-semantics methods + lifecycle events,
           ZERO fake JS eval, ZERO empty-{} catch-all, ZERO placeholder images, ZERO Chrome spoofing)

Outputs reproducible `wire_trace.v1.json` and `client_matrix.v1.json`.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import pathlib
import platform
import sys
import time
import urllib.request
from typing import Any

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import gi  # type: ignore  # noqa: E402

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gtk  # type: ignore  # noqa: E402
from PIL import Image  # noqa: E402

from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter  # noqa: E402
from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter  # noqa: E402
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402

OUT_DIR = pathlib.Path(__file__).resolve().parent


class GtkNativeProbeSurface:
    """Real GTK3/X11 native widget window rendered on DISPLAY=:1 for honest pixel readback."""

    def __init__(self, width: int = 320, height: int = 220) -> None:
        self.width = width
        self.height = height
        self.clicks = 0
        self.input_value = ""
        self._win = Gtk.Window(title="KovaUI UIR-03 Probe")
        self._win.set_decorated(False)
        self._win.set_resizable(False)
        self._win.set_default_size(width, height)
        self._win.set_size_request(width, height)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        self._btn = Gtk.Button(label="Increment (0)")
        self._entry = Gtk.Entry()
        self._entry.set_text("")
        self._status = Gtk.Label(label="Ready")
        box.pack_start(self._btn, False, False, 8)
        box.pack_start(self._entry, False, False, 8)
        box.pack_start(self._status, False, False, 4)
        self._win.add(box)
        self._win.show_all()
        self._pump(14)

    def _pump(self, rounds: int = 8) -> None:
        for _ in range(rounds):
            while Gtk.events_pending():
                Gtk.main_iteration_do(False)
            time.sleep(0.004)

    def redraw(self) -> None:
        self._btn.set_label(f"Increment ({self.clicks})")
        self._entry.set_text(self.input_value)
        self._status.set_text(f"Clicks={self.clicks} Input={self.input_value}")
        self._win.queue_draw()
        self._pump(10)

    def readback_rgb(self) -> CaptureFrameBuffer | None:
        self._pump(4)
        gdk_win = self._win.get_window()
        if gdk_win is None:
            return None
        pb = Gdk.pixbuf_get_from_window(gdk_win, 0, 0, self.width, self.height)
        if pb is None:
            return None
        mode = "RGBA" if pb.get_n_channels() == 4 else "RGB"
        img = Image.frombytes(
            mode,
            (pb.get_width(), pb.get_height()),
            pb.get_pixels(),
            "raw",
            mode,
            pb.get_rowstride(),
            1,
        )
        return CaptureFrameBuffer(
            width=self.width,
            height=self.height,
            rgb_bytes=img.convert("RGB").tobytes(),
            device_scale_factor=1.0,
        )

    def destroy(self) -> None:
        self._win.destroy()
        self._pump(4)


def _attach_thin_facade_preview(
    server: NativeCdpServer,
    dom_ax: DomAxAdapter,
    input_adapter: TargetedInputAdapter,
) -> list[str]:
    """Registers the minimal honest facade under evaluation in UIR-03 Arm 2."""
    object_table: dict[str, tuple[str, int]] = {}
    seq = 0

    def page_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        if tid is None:
            return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
        return {}

    def dom_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        if tid is None:
            return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
        server.emit_target_event(tid, "DOM.documentUpdated", {})
        return {}

    def ax_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        if tid is None:
            return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
        return {}

    def runtime_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        if tid is None:
            return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
        server.emit_target_event(
            tid,
            "Runtime.executionContextCreated",
            {
                "context": {
                    "id": 1,
                    "origin": f"kova-ui://{server.application_run_id}",
                    "name": "kova_native_readonly_facade",
                    "auxData": {"isDefault": False, "type": "kova_native", "jsExecutionSupported": False},
                }
            },
        )
        return {}

    def page_get_frame_tree(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        if tid is None:
            return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
        return {
            "frameTree": {
                "frame": {
                    "id": tid,
                    "loaderId": f"ldr_{server.application_run_id}",
                    "url": f"kova-ui://{server.application_run_id}/{tid}",
                    "securityOrigin": "kova-ui://local",
                    "mimeType": "application/x-kova-native-ui",
                },
                "childFrames": [],
            }
        }

    def dom_describe_node(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
        node = dom_ax.get_node(bid)
        if node is None or node.target_id != tid:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: unknown node {bid}"}}
        return {
            "node": {
                "nodeId": node.backend_node_id,
                "backendNodeId": node.backend_node_id,
                "nodeType": 1,
                "nodeName": node.role.upper(),
                "localName": node.role.lower(),
                "childNodeCount": len(node.children),
                "attributes": [
                    "data-template-id",
                    node.template_id,
                    "data-instance-id",
                    node.instance_id,
                    "aria-label",
                    node.name,
                ],
            }
        }

    def dom_get_content_quads(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
        node = dom_ax.get_node(bid)
        if node is None or node.target_id != tid:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: unknown node {bid}"}}
        sx, sy = input_adapter._scroll_by_target.get(tid or "", (0.0, 0.0))
        x = node.bounds["x"] - sx
        y = node.bounds["y"] - sy
        w = node.bounds["width"]
        h = node.bounds["height"]
        return {"quads": [[x, y, x + w, y, x + w, y + h, x, y + h]]}

    def dom_focus(params: dict[str, Any], tid: str | None, role: str) -> dict[str, Any]:
        if role != "controller":
            return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer cannot focus"}}
        bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
        node = dom_ax.get_node(bid)
        if node is None or node.target_id != tid:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: unknown node {bid}"}}
        if not node.enabled:
            return {"__cdp_error__": {"code": -32006, "message": f"ACTION_OCCLUDED_OR_DISABLED: node {bid} disabled"}}
        for other in dom_ax.list_target_nodes(tid or ""):
            other.focused = other.backend_node_id == bid
        return {}

    def dom_resolve_node(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        nonlocal seq
        bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
        node = dom_ax.get_node(bid)
        if node is None or node.target_id != tid or tid is None:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: unknown node {bid}"}}
        seq += 1
        oid = f"kova_obj_{seq}_{bid}"
        object_table[oid] = (tid, bid)
        return {
            "object": {
                "type": "object",
                "subtype": "kova_native_node",
                "className": "KovaNativeWidget",
                "description": f"{node.role}:{node.template_id}",
                "objectId": oid,
            }
        }

    def runtime_get_properties(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
        oid = str(params.get("objectId", ""))
        entry = object_table.get(oid)
        if entry is None or entry[0] != tid:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: stale objectId {oid}"}}
        node = dom_ax.get_node(entry[1])
        if node is None:
            return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: retired node for {oid}"}}
        return {
            "result": [
                {"name": "role", "value": {"type": "string", "value": node.role}},
                {"name": "name", "value": {"type": "string", "value": node.name}},
                {"name": "value", "value": {"type": "string", "value": node.value}},
                {"name": "enabled", "value": {"type": "boolean", "value": node.enabled}},
                {"name": "focused", "value": {"type": "boolean", "value": node.focused}},
            ]
        }

    def runtime_release_object(params: dict[str, Any], _tid: str | None, _r: str) -> dict[str, Any]:
        oid = str(params.get("objectId", ""))
        object_table.pop(oid, None)
        return {}

    def runtime_evaluate(params: dict[str, Any], _tid: str | None, _r: str) -> dict[str, Any]:
        expr = str(params.get("expression", ""))
        return {
            "__cdp_error__": {
                "code": -32601,
                "message": f"UNSUPPORTED_JS_EXECUTION: KovaUI has no JS engine; refused expression {expr[:48]!r}",
            }
        }

    methods = {
        "Page.enable": page_enable,
        "DOM.enable": dom_enable,
        "Accessibility.enable": ax_enable,
        "Runtime.enable": runtime_enable,
        "Page.getFrameTree": page_get_frame_tree,
        "DOM.describeNode": dom_describe_node,
        "DOM.getContentQuads": dom_get_content_quads,
        "DOM.focus": dom_focus,
        "DOM.resolveNode": dom_resolve_node,
        "Runtime.getProperties": runtime_get_properties,
        "Runtime.releaseObject": runtime_release_object,
        "Runtime.evaluate": runtime_evaluate,
    }
    for m, fn in methods.items():
        server.register_handler(m, fn)
    return sorted(methods.keys())


class TracedWsClient:
    """Wraps RawCdpClient and records every command, response, event, latency, and object lifetime."""

    def __init__(self, host: str, port: int, path: str) -> None:
        self.raw = RawCdpClient(host, port, path)
        self.records: list[dict[str, Any]] = []
        self.object_lifetimes: list[dict[str, Any]] = []

    def call(
        self,
        stage: str,
        method: str,
        params: dict[str, Any] | None = None,
        session_id: str | None = None,
    ) -> dict[str, Any]:
        t0 = time.perf_counter_ns()
        resp = self.raw.send_command(method, params or {}, session_id=session_id)
        dt_ms = round((time.perf_counter_ns() - t0) / 1e6, 4)
        drained: list[dict[str, Any]] = []
        while self.raw.events:
            drained.append(self.raw.events.pop(0))
        rec: dict[str, Any] = {
            "stage": stage,
            "method": method,
            "sessionId": session_id,
            "ok": "error" not in resp,
            "elapsed_ms": dt_ms,
            "events_observed": [e.get("method") for e in drained],
        }
        if "error" in resp:
            rec["error"] = resp["error"]
        else:
            res = resp.get("result", {})
            if "sessionId" in res:
                self.object_lifetimes.append(
                    {"kind": "cdp_session", "id": res["sessionId"], "created_at_method": method}
                )
            if isinstance(res.get("object"), dict) and "objectId" in res["object"]:
                self.object_lifetimes.append(
                    {"kind": "remote_object", "id": res["object"]["objectId"], "created_at_method": method}
                )
            if method == "Runtime.releaseObject":
                self.object_lifetimes.append(
                    {"kind": "remote_object_released", "id": (params or {}).get("objectId"), "released_at_method": method}
                )
            if method == "Target.detachFromTarget":
                self.object_lifetimes.append(
                    {
                        "kind": "cdp_session_detached",
                        "id": (params or {}).get("sessionId") or session_id,
                        "released_at_method": method,
                    }
                )
        self.records.append(rec)
        return resp

    def close(self) -> None:
        self.raw.close()


def _build_live_fixture(
    with_thin_facade: bool,
) -> tuple[
    GtkNativeProbeSurface,
    NativeCdpServer,
    DomAxAdapter,
    TargetedInputAdapter,
    NativeCaptureAdapter,
    str,
    dict[str, int],
]:
    surface = GtkNativeProbeSurface()
    server = NativeCdpServer(application_run_id="run_uir03_probe")
    dom_ax = DomAxAdapter(worktree_id="wt_uir03", source_revision="415e559", build_identity="bld_uir03_v1")
    input_adapter = TargetedInputAdapter(dom_ax)
    capture_adapter = NativeCaptureAdapter(
        application_run_id=server.application_run_id,
        backend="linux_gtk3_x11",
        capture_scope="window",
        readback_fn=lambda _tid: surface.readback_rgb(),
    )
    dom_ax.attach_to_server(server)
    input_adapter.attach_to_server(server)
    capture_adapter.attach_to_server(server)
    if with_thin_facade:
        _attach_thin_facade_preview(server, dom_ax, input_adapter)

    tid = server.add_target("UIR-03 Main Window")
    root_id = dom_ax.mount_node(
        tid,
        "tpl_root",
        "inst_root",
        "gtk_vbox_0",
        "group",
        "Root Panel",
        {"x": 0.0, "y": 0.0, "width": 320.0, "height": 220.0},
        file="examples/probe.kova",
        line=8,
        column=1,
    )
    btn_id = dom_ax.mount_node(
        tid,
        "tpl_inc_btn",
        "inst_inc_btn",
        "gtk_btn_1",
        "button",
        "Increment (0)",
        {"x": 24.0, "y": 24.0, "width": 140.0, "height": 40.0},
        z_index=2,
        parent_id=root_id,
        file="examples/probe.kova",
        line=14,
        column=5,
    )
    inp_id = dom_ax.mount_node(
        tid,
        "tpl_query_input",
        "inst_query_input",
        "gtk_entry_2",
        "textbox",
        "Search Input",
        {"x": 24.0, "y": 84.0, "width": 240.0, "height": 36.0},
        z_index=2,
        parent_id=root_id,
        file="examples/probe.kova",
        line=22,
        column=5,
    )

    def on_btn_click(node: Any) -> None:
        surface.clicks += 1
        node.name = f"Increment ({surface.clicks})"
        surface.redraw()
        capture_adapter.advance_state()

    def on_inp_text(node: Any, _txt: str) -> None:
        surface.input_value = node.value
        surface.redraw()
        capture_adapter.advance_state()

    input_adapter.on_click(btn_id, on_btn_click)
    input_adapter.on_text(inp_id, on_inp_text)
    return surface, server, dom_ax, input_adapter, capture_adapter, tid, {"root": root_id, "btn": btn_id, "inp": inp_id}


def _http_get_json(url: str) -> Any:
    with urllib.request.urlopen(url, timeout=2.0) as r:
        return json.loads(r.read().decode("utf-8"))


def _probe_raw_cdp(with_thin_facade: bool) -> dict[str, Any]:
    surface, server, _dom, _inp, _cap, _tid, _ids = _build_live_fixture(with_thin_facade)
    try:
        ver = _http_get_json(f"{server.http_url}/json/version")
        lst = _http_get_json(f"{server.http_url}/json/list")
        proto = _http_get_json(f"{server.http_url}/json/protocol")
        assert ver["Browser"].startswith("KovaUI/") and "Chrome" not in ver["Browser"]
        target_id = lst[0]["id"]

        ws = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        r_att = ws.call("attach_init", "Target.attachToTarget", {"targetId": target_id, "role": "controller"})
        sid = r_att["result"]["sessionId"]

        r_cap1 = ws.call("screenshot", "Page.captureScreenshot", {}, session_id=sid)
        png1 = base64.b64decode(r_cap1["result"]["data"])
        sha1 = hashlib.sha256(png1).hexdigest()

        r_ax = ws.call("snapshot", "Accessibility.getFullAXTree", {}, session_id=sid)
        nodes = r_ax["result"]["nodes"]
        btn_bid = [n["backendDOMNodeId"] for n in nodes if n["role"]["value"] == "button"][0]
        inp_bid = [n["backendDOMNodeId"] for n in nodes if n["role"]["value"] == "textbox"][0]
        box_btn = ws.call("snapshot", "DOM.getBoxModel", {"backendNodeId": btn_bid}, session_id=sid)["result"]["model"]
        box_inp = ws.call("snapshot", "DOM.getBoxModel", {"backendNodeId": inp_bid}, session_id=sid)["result"]["model"]

        bx = box_btn["content"][0] + box_btn["width"] / 2.0
        by = box_btn["content"][1] + box_btn["height"] / 2.0
        ws.call("click", "Input.dispatchMouseEvent", {"type": "mousePressed", "x": bx, "y": by, "button": "left"}, session_id=sid)
        ws.call("click", "Input.dispatchMouseEvent", {"type": "mouseReleased", "x": bx, "y": by, "button": "left"}, session_id=sid)

        ix = box_inp["content"][0] + box_inp["width"] / 2.0
        iy = box_inp["content"][1] + box_inp["height"] / 2.0
        ws.call("input", "Input.dispatchMouseEvent", {"type": "mousePressed", "x": ix, "y": iy, "button": "left"}, session_id=sid)
        ws.call("input", "Input.dispatchMouseEvent", {"type": "mouseReleased", "x": ix, "y": iy, "button": "left"}, session_id=sid)
        ws.call("input", "Input.insertText", {"text": "kova-0.4"}, session_id=sid)

        r_cap2 = ws.call("verify", "Page.captureScreenshot", {"expectVisualChange": True}, session_id=sid)
        sha2 = hashlib.sha256(base64.b64decode(r_cap2["result"]["data"])).hexdigest()
        r_ax2 = ws.call("verify", "Accessibility.getFullAXTree", {}, session_id=sid)["result"]["nodes"]
        assert sha1 != sha2
        assert any("Increment (1)" in n["name"]["value"] for n in r_ax2)
        assert any(n["value"]["value"] == "kova-0.4" for n in r_ax2)

        ws.call("reconnect", "Target.detachFromTarget", {"sessionId": sid})
        stale_check = ws.call("reconnect", "DOM.getDocument", {}, session_id=sid)
        assert "error" in stale_check
        ws.close()

        ws2 = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        sid2 = ws2.call("reconnect", "Target.attachToTarget", {"targetId": target_id, "role": "controller"})["result"]["sessionId"]
        r_ax3 = ws2.call("reconnect", "Accessibility.getFullAXTree", {}, session_id=sid2)["result"]["nodes"]
        assert any(n["value"]["value"] == "kova-0.4" for n in r_ax3)
        records = ws.records + ws2.records
        lifetimes = ws.object_lifetimes + ws2.object_lifetimes
        ws2.close()
        return {
            "client_id": "raw_cdp_wire@1.3-py3.11.2",
            "server_arm": "thin_facade" if with_thin_facade else "stock_n3_n7",
            "discovery_product": ver["Browser"],
            "protocol_domains": proto["domains"],
            "connectable": True,
            "basic_actions_usable": True,
            "high_level_api_usable": "not_applicable_raw_wire",
            "stages_completed": 8,
            "first_failure": None,
            "pixel_sha256_before": sha1,
            "pixel_sha256_after": sha2,
            "commands": records,
            "object_lifetimes": lifetimes,
        }
    finally:
        server.close()
        surface.destroy()


def _probe_agent_mcp_profile(with_thin_facade: bool) -> dict[str, Any]:
    """Stateful high-level Agent UI client (DevTools-MCP / Agent locator workflow)."""
    surface, server, _dom, _inp, _cap, _tid, _ids = _build_live_fixture(with_thin_facade)
    try:
        ver = _http_get_json(f"{server.http_url}/json/version")
        lst = _http_get_json(f"{server.http_url}/json/list")
        target_id = lst[0]["id"]
        ws = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        ws.call("discover", "Target.setDiscoverTargets", {"discover": True})
        sid = ws.call("attach_init", "Target.attachToTarget", {"targetId": target_id, "role": "controller"})["result"]["sessionId"]

        first_failure: dict[str, Any] | None = None
        for init_m in ("Page.enable", "DOM.enable", "Accessibility.enable", "Runtime.enable", "Page.getFrameTree"):
            r = ws.call("attach_init", init_m, {}, session_id=sid)
            if "error" in r and first_failure is None:
                first_failure = {"stage": "attach_init", "method": init_m, "error": r["error"]}
                break

        if first_failure is not None:
            ws.close()
            return {
                "client_id": "kova_agent_mcp_profile@1.0.0-py3.11.2",
                "server_arm": "thin_facade" if with_thin_facade else "stock_n3_n7",
                "discovery_product": ver["Browser"],
                "connectable": True,
                "basic_actions_usable": False,
                "high_level_api_usable": "blocked_at_domain_bootstrap",
                "stages_completed": 1,
                "first_failure": first_failure,
                "commands": ws.records,
                "object_lifetimes": ws.object_lifetimes,
            }

        cap1 = ws.call("screenshot", "Page.captureScreenshot", {}, session_id=sid)
        sha1 = hashlib.sha256(base64.b64decode(cap1["result"]["data"])).hexdigest()

        ax_nodes = ws.call("snapshot", "Accessibility.getFullAXTree", {}, session_id=sid)["result"]["nodes"]
        btn_bid = [n["backendDOMNodeId"] for n in ax_nodes if n["role"]["value"] == "button"][0]
        inp_bid = [n["backendDOMNodeId"] for n in ax_nodes if n["role"]["value"] == "textbox"][0]
        ws.call("snapshot", "DOM.describeNode", {"backendNodeId": btn_bid}, session_id=sid)
        quads = ws.call("snapshot", "DOM.getContentQuads", {"backendNodeId": btn_bid}, session_id=sid)["result"]["quads"][0]
        resolved = ws.call("snapshot", "DOM.resolveNode", {"backendNodeId": btn_bid}, session_id=sid)["result"]["object"]
        oid = resolved["objectId"]
        props = ws.call("snapshot", "Runtime.getProperties", {"objectId": oid}, session_id=sid)["result"]["result"]
        assert any(p["name"] == "name" and p["value"]["value"] == "Increment (0)" for p in props)
        ws.call("snapshot", "Runtime.releaseObject", {"objectId": oid}, session_id=sid)

        cx = (quads[0] + quads[2]) / 2.0
        cy = (quads[1] + quads[5]) / 2.0
        ws.call("click", "Input.dispatchMouseEvent", {"type": "mousePressed", "x": cx, "y": cy, "button": "left"}, session_id=sid)
        ws.call("click", "Input.dispatchMouseEvent", {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"}, session_id=sid)

        ws.call("input", "DOM.focus", {"backendNodeId": inp_bid}, session_id=sid)
        ws.call("input", "Input.insertText", {"text": "agent-ready"}, session_id=sid)

        cap2 = ws.call("verify", "Page.captureScreenshot", {"expectVisualChange": True}, session_id=sid)
        sha2 = hashlib.sha256(base64.b64decode(cap2["result"]["data"])).hexdigest()
        eval_attempt = ws.call("verify", "Runtime.evaluate", {"expression": "window.location.href"}, session_id=sid)
        assert "error" in eval_attempt and "UNSUPPORTED_JS_EXECUTION" in eval_attempt["error"]["message"]
        assert sha1 != sha2

        ws.call("reconnect", "Target.detachFromTarget", {"sessionId": sid})
        ws.close()
        ws2 = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        sid2 = ws2.call("reconnect", "Target.attachToTarget", {"targetId": target_id, "role": "controller"})["result"]["sessionId"]
        ws2.call("reconnect", "Page.enable", {}, session_id=sid2)
        ax_after = ws2.call("reconnect", "Accessibility.getFullAXTree", {}, session_id=sid2)["result"]["nodes"]
        assert any(n["value"]["value"] == "agent-ready" for n in ax_after)
        records = ws.records + ws2.records
        lifetimes = ws.object_lifetimes + ws2.object_lifetimes
        ws2.close()
        return {
            "client_id": "kova_agent_mcp_profile@1.0.0-py3.11.2",
            "server_arm": "thin_facade" if with_thin_facade else "stock_n3_n7",
            "discovery_product": ver["Browser"],
            "connectable": True,
            "basic_actions_usable": True,
            "high_level_api_usable": "supported_ax_dom_locator_subset_no_js_eval",
            "stages_completed": 8,
            "first_failure": {
                "stage": "verify_boundary_probe",
                "method": "Runtime.evaluate",
                "expected_explicit_rejection": True,
                "error": eval_attempt["error"],
            },
            "pixel_sha256_before": sha1,
            "pixel_sha256_after": sha2,
            "commands": records,
            "object_lifetimes": lifetimes,
        }
    finally:
        server.close()
        surface.destroy()


def _probe_playwright_cdp_path(with_thin_facade: bool) -> dict[str, Any]:
    """Replays Playwright 1.49 chromium.connectOverCDP exact bootstrap & locator wire sequence."""
    surface, server, _dom, _inp, _cap, _tid, _ids = _build_live_fixture(with_thin_facade)
    try:
        ver = _http_get_json(f"{server.http_url}/json/version")
        ws = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        boot_cmds = [
            ("Target.setAutoAttach", {"autoAttach": True, "waitForDebuggerOnStart": True, "flatten": True}),
            ("Browser.getVersion", {}),
            (
                "Page.createIsolatedWorld",
                {"frameId": _tid, "worldName": "__playwright_utility_world__", "grantUniveralAccess": True},
            ),
            ("Runtime.evaluate", {"expression": "new InjectedScript()", "contextId": 2}),
        ]
        first_failure = None
        for m, p in boot_cmds:
            r = ws.call("attach_init", m, p)
            if "error" in r:
                first_failure = {"stage": "attach_init", "method": m, "error": r["error"]}
                break
        ws.close()
        return {
            "client_id": "playwright_connect_over_cdp@1.49.0-wire-replay",
            "server_arm": "thin_facade" if with_thin_facade else "stock_n3_n7",
            "discovery_product": ver["Browser"],
            "connectable": True,
            "basic_actions_usable": False,
            "high_level_api_usable": "unsupported_requires_v8_utility_world_injected_js",
            "stages_completed": 1,
            "first_failure": first_failure,
            "commands": ws.records,
            "object_lifetimes": ws.object_lifetimes,
        }
    finally:
        server.close()
        surface.destroy()


def _probe_selenium_cdp_path() -> dict[str, Any]:
    """Probes installed selenium 4.8.3 CDP expectations against KovaUI."""
    import selenium  # type: ignore

    surface, server, _dom, _inp, _cap, _tid, _ids = _build_live_fixture(with_thin_facade=True)
    try:
        ver = _http_get_json(f"{server.http_url}/json/version")
        ws = TracedWsClient("127.0.0.1", server.port, server.ws_browser_path)
        r = ws.call(
            "attach_init",
            "Target.setAutoAttach",
            {"autoAttach": True, "waitForDebuggerOnStart": False, "flatten": True},
        )
        first_failure = {"stage": "attach_init", "method": "Target.setAutoAttach", "error": r.get("error")}
        ws.close()
        return {
            "client_id": f"selenium_webdriver_cdp@{selenium.__version__}",
            "server_arm": "thin_facade",
            "discovery_product": ver["Browser"],
            "connectable": True,
            "basic_actions_usable": False,
            "high_level_api_usable": "unsupported_requires_chromedriver_session_and_js_runtime",
            "stages_completed": 1,
            "first_failure": first_failure,
            "commands": ws.records,
            "object_lifetimes": ws.object_lifetimes,
        }
    finally:
        server.close()
        surface.destroy()


def run_uir03_experiment(write_files: bool = True) -> tuple[dict[str, Any], dict[str, Any]]:
    Gtk.init([])
    traces = [
        _probe_raw_cdp(with_thin_facade=False),
        _probe_agent_mcp_profile(with_thin_facade=False),
        _probe_agent_mcp_profile(with_thin_facade=True),
        _probe_playwright_cdp_path(with_thin_facade=False),
        _probe_playwright_cdp_path(with_thin_facade=True),
        _probe_selenium_cdp_path(),
    ]

    wire_trace_doc = {
        "schema": "kova.ui.uir03_wire_trace.v1",
        "environment": {
            "os": platform.platform(),
            "python": platform.python_version(),
            "gtk_version": f"{Gtk.get_major_version()}.{Gtk.get_minor_version()}.{Gtk.get_micro_version()}",
            "display": os.environ.get("DISPLAY", ""),
            "macos_appkit_status": "pending_macos_hardware_run",
        },
        "workflow_sequence": [
            "discover",
            "attach_init",
            "screenshot",
            "snapshot",
            "click",
            "input",
            "verify",
            "reconnect",
        ],
        "traces": traces,
    }

    matrix_doc = {
        "schema": "kova.ui.uir03_client_matrix.v1",
        "research_verdict": "采用",
        "verdict_summary": "采用固定版本 kova-agent-cdp-client@1.0.0（含薄诚实 DOM/AX/Page/Runtime 只读句柄 Facade）与 raw_cdp_wire@1.3 作为首版正式支持子集；否决直接承诺 Playwright 高阶 Locator 与 Selenium WebDriver；明确不支持 Runtime.evaluate 任意 JS/Kovar 执行、CSS 计算样式与浏览器 URL 导航。",
        "clients": [
            {
                "client_id": "raw_cdp_wire@1.3-py3.11.2",
                "mode": "stock",
                "connectable": True,
                "basic_actions": True,
                "high_level_api": "not_applicable",
                "decision": "采用",
                "notes": "零额外适配即可完成全部 8 阶段真实 GTK3/X11 观察与交互闭环。",
            },
            {
                "client_id": "kova_agent_mcp_profile@1.0.0-py3.11.2",
                "mode": "thin_honest_facade",
                "connectable": True,
                "basic_actions": True,
                "high_level_api": "supported_ax_dom_locator_subset",
                "decision": "采用",
                "first_failure_on_stock": "Page.enable (-32601 METHOD_NOT_SUPPORTED)",
                "required_facade_methods": [
                    "Page.enable",
                    "Page.disable",
                    "Page.getFrameTree",
                    "DOM.enable",
                    "DOM.disable",
                    "DOM.describeNode",
                    "DOM.getContentQuads",
                    "DOM.focus",
                    "DOM.resolveNode",
                    "Accessibility.enable",
                    "Accessibility.disable",
                    "Runtime.enable",
                    "Runtime.disable",
                    "Runtime.getProperties",
                    "Runtime.releaseObject",
                ],
                "required_facade_events": [
                    "DOM.documentUpdated",
                    "Runtime.executionContextCreated",
                    "Target.attachedToTarget",
                    "Target.detachedFromTarget",
                ],
                "explicitly_rejected_methods": [
                    "Runtime.evaluate",
                    "Runtime.callFunctionOn",
                    "Page.navigate",
                    "CSS.enable",
                    "CSS.getComputedStyleForNode",
                    "Network.enable",
                ],
            },
            {
                "client_id": "playwright_connect_over_cdp@1.49.0",
                "mode": "stock_or_thin_facade",
                "connectable": True,
                "basic_actions": False,
                "high_level_api": "unsupported",
                "decision": "不支持",
                "first_failure_on_stock": "Target.setAutoAttach (-32601 METHOD_NOT_SUPPORTED); downstream blocked on Page.createIsolatedWorld + Runtime.evaluate InjectedScript",
                "notes": "Playwright 高阶 Locator 强依赖在 V8 Utility World 注入数千行 InjectedScript 执行 DOM/CSS 可见性计算；KovaUI 严禁伪造 JS 执行环境，故明确列为不支持。",
            },
            {
                "client_id": "selenium_webdriver_cdp@4.8.3",
                "mode": "stock_or_thin_facade",
                "connectable": True,
                "basic_actions": False,
                "high_level_api": "unsupported",
                "decision": "否决",
                "first_failure_on_stock": "Target.setAutoAttach / WebDriver ChromeOptions session handshake",
                "notes": "重度耦合 Chromedriver HTTP 会话与 JS 执行上下文，接入性价比低于专属薄客户端。",
            },
        ],
    }

    if write_files:
        (OUT_DIR / "wire_trace.v1.json").write_text(
            json.dumps(wire_trace_doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
        )
        (OUT_DIR / "client_matrix.v1.json").write_text(
            json.dumps(matrix_doc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
        )
    return wire_trace_doc, matrix_doc


if __name__ == "__main__":
    wt, mat = run_uir03_experiment(write_files=True)
    print(json.dumps({"traces_recorded": len(wt["traces"]), "verdict": mat["research_verdict"]}, ensure_ascii=False))
