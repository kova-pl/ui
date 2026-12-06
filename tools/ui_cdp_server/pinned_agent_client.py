#!/usr/bin/env python3
"""KOV-615 (UI N8): Pinned High-Level Agent CDP Client (v1.0.0) & Upgrade Regression Detector.

Provides stateful high-level UI Agent operations (NOT raw CDP pass-through):
  - Discovery + version/protocol-subset lock verification (`verify_upgrade_compatibility`)
  - Stateful domain initialization (`Page`, `DOM`, `Accessibility`, `Runtime`) + event tracking
  - Semantic widget locators (`locate_by_role`, `locate_by_template`) backed by AX + DOM.describeNode + ContentQuads
  - High-level actions (`WidgetLocator.click`, `WidgetLocator.fill`, `WidgetLocator.read_properties`)
  - Native screenshot capture + SHA-256 visual verification
  - Clean session detach & full reconnect recovery
"""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import json
import urllib.parse
import urllib.request
from typing import Any

from tools.ui_cdp_server.client_compat_facade import (
    PROTOCOL_SUBSET_SHA256,
    SUPPORTED_EVENTS,
    SUPPORTED_FACADE_METHODS,
    SUPPORTED_STOCK_METHODS,
)
from tools.ui_cdp_server.ws_transport import RawCdpClient

PINNED_CLIENT_ID = "kova-agent-cdp-client"
PINNED_CLIENT_VERSION = "1.0.0"


class ClientCompatError(RuntimeError):
    def __init__(self, category: str, message: str, raw_error: dict[str, Any] | None = None) -> None:
        super().__init__(f"[{category}] {message}")
        self.category = category
        self.message = message
        self.raw_error = raw_error or {}


def verify_upgrade_compatibility(
    server_manifest: dict[str, Any],
    *,
    expected_client_version: str = PINNED_CLIENT_VERSION,
    expected_subset_sha256: str = PROTOCOL_SUBSET_SHA256,
    required_methods: set[str] | None = None,
    required_events: set[str] | None = None,
) -> dict[str, Any]:
    """Detects breaking client/server upgrades before running Agent workflows."""
    issues: list[str] = []
    prof = server_manifest.get("pinned_client_profile", {})
    if prof.get("locked_version") != expected_client_version:
        issues.append(
            f"client_version_drift: expected {expected_client_version}, server locks {prof.get('locked_version')}"
        )
    if prof.get("protocol_subset_sha256") != expected_subset_sha256:
        issues.append(
            f"protocol_subset_sha256_mismatch: expected {expected_subset_sha256[:12]}, got {str(prof.get('protocol_subset_sha256'))[:12]}"
        )
    if server_manifest.get("js_execution_supported") is not False:
        issues.append("illegal_js_execution_flag: native KovaUI must keep js_execution_supported=False")

    req_m = required_methods or (set(SUPPORTED_STOCK_METHODS) | set(SUPPORTED_FACADE_METHODS))
    srv_m = set(server_manifest.get("supported_stock_methods", [])) | set(
        server_manifest.get("supported_facade_methods", [])
    )
    missing_m = sorted(req_m - srv_m)
    if missing_m:
        issues.append(f"missing_required_methods: {missing_m}")

    req_e = required_events or set(SUPPORTED_EVENTS)
    srv_e = set(server_manifest.get("supported_events", []))
    missing_e = sorted(req_e - srv_e)
    if missing_e:
        issues.append(f"missing_required_events: {missing_e}")

    return {"compatible": len(issues) == 0, "issues": issues}


@dataclasses.dataclass
class WidgetLocator:
    """High-level stateful locator resolved from AX + DOM.describeNode + DOM.getContentQuads."""

    client: "PinnedAgentCdpClient"
    backend_node_id: int
    role: str
    name: str
    template_id: str
    instance_id: str
    quad: list[float]

    @property
    def center(self) -> tuple[float, float]:
        return ((self.quad[0] + self.quad[2]) / 2.0, (self.quad[1] + self.quad[5]) / 2.0)

    def click(self) -> dict[str, Any]:
        cx, cy = self.center
        p = self.client.call(
            "Input.dispatchMouseEvent",
            {"type": "mousePressed", "x": cx, "y": cy, "button": "left", "clickCount": 1},
        )
        r = self.client.call(
            "Input.dispatchMouseEvent",
            {"type": "mouseReleased", "x": cx, "y": cy, "button": "left", "clickCount": 1},
        )
        return {"pressed": p, "released": r, "center": [cx, cy]}

    def fill(self, text: str) -> dict[str, Any]:
        self.client.call("DOM.focus", {"backendNodeId": self.backend_node_id})
        return self.client.call("Input.insertText", {"text": text})

    def read_properties(self) -> dict[str, Any]:
        obj = self.client.call("DOM.resolveNode", {"backendNodeId": self.backend_node_id})["object"]
        oid = obj["objectId"]
        try:
            props_raw = self.client.call("Runtime.getProperties", {"objectId": oid})["result"]
            return {p["name"]: p["value"].get("value") for p in props_raw}
        finally:
            self.client.call("Runtime.releaseObject", {"objectId": oid})


class PinnedAgentCdpClient:
    """Locked v1.0.0 Agent client consuming KovaUI's N8 CDP compatibility subset."""

    def __init__(self, http_discovery_url: str) -> None:
        self.http_discovery_url = http_discovery_url.rstrip("/")
        self._ws: RawCdpClient | None = None
        self.session_id: str | None = None
        self.target_id: str | None = None
        self.frame_tree: dict[str, Any] | None = None
        self.observed_events: list[dict[str, Any]] = []
        self.method_log: list[str] = []

    def _http_get(self, path: str) -> Any:
        with urllib.request.urlopen(f"{self.http_discovery_url}{path}", timeout=2.0) as resp:
            return json.loads(resp.read().decode("utf-8"))

    def connect(self, target_id: str | None = None) -> dict[str, Any]:
        ver = self._http_get("/json/version")
        if "Chrome/" in ver.get("Browser", ""):
            raise ClientCompatError("spoofed_product", f"Refusing spoofed Browser string: {ver.get('Browser')}")
        targets = self._http_get("/json/list")
        if not targets:
            raise ClientCompatError("no_target", "No native window targets published in /json/list")
        chosen = targets[0]["id"] if target_id is None else target_id

        parsed = urllib.parse.urlparse(ver["webSocketDebuggerUrl"])
        self._ws = RawCdpClient(parsed.hostname or "127.0.0.1", parsed.port or 80, parsed.path)
        self.target_id = chosen

        self.call("Target.setDiscoverTargets", {"discover": True}, session_scoped=False)
        att = self.call("Target.attachToTarget", {"targetId": chosen, "role": "controller"}, session_scoped=False)
        self.session_id = att["sessionId"]

        # Verify server compatibility manifest & upgrade lock
        manifest = self.call("KovaDev.getClientCompatManifest", {})
        compat = verify_upgrade_compatibility(manifest)
        if not compat["compatible"]:
            raise ClientCompatError("upgrade_incompatible", "; ".join(compat["issues"]), manifest)

        # Enable standard domains in deterministic order
        for m in ("Page.enable", "DOM.enable", "Accessibility.enable", "Runtime.enable"):
            self.call(m, {})
        self.frame_tree = self.call("Page.getFrameTree", {})["frameTree"]
        return {"session_id": self.session_id, "target_id": self.target_id, "frame_tree": self.frame_tree}

    def call(self, method: str, params: dict[str, Any] | None = None, *, session_scoped: bool = True) -> dict[str, Any]:
        if self._ws is None:
            raise ClientCompatError("disconnected", "WebSocket not connected")
        sid = self.session_id if session_scoped else None
        self.method_log.append(method)
        resp = self._ws.send_command(method, params or {}, session_id=sid)
        while self._ws.events:
            self.observed_events.append(self._ws.events.pop(0))
        if "error" in resp:
            err = resp["error"]
            code = int(err.get("code", -32000))
            cat = "unsupported_capability" if code == -32601 else ("stale_target" if code == -32002 else "cdp_error")
            raise ClientCompatError(cat, str(err.get("message", "")), err)
        return resp["result"]

    def locate(self, *, role: str | None = None, name_contains: str | None = None, template_id: str | None = None) -> WidgetLocator:
        ax_nodes = self.call("Accessibility.getFullAXTree", {})["nodes"]
        matches: list[dict[str, Any]] = []
        for ax in ax_nodes:
            r_val = (ax.get("role") or {}).get("value", "")
            n_val = (ax.get("name") or {}).get("value", "")
            props = {p["name"]: p["value"].get("value") for p in ax.get("properties", [])}
            tpl = str(props.get("templateId", ""))
            if role is not None and r_val != role:
                continue
            if name_contains is not None and name_contains not in n_val:
                continue
            if template_id is not None and tpl != template_id:
                continue
            matches.append(ax)
        if not matches:
            raise ClientCompatError("locator_not_found", f"No widget matched role={role} name={name_contains} tpl={template_id}")
        if len(matches) > 1:
            raise ClientCompatError("locator_ambiguous", f"{len(matches)} widgets matched selector")
        bid = int(matches[0]["backendDOMNodeId"])
        desc = self.call("DOM.describeNode", {"backendNodeId": bid})["node"]
        attrs = desc.get("attributes", [])
        attr_map = {attrs[i]: attrs[i + 1] for i in range(0, len(attrs) - 1, 2)}
        quads = self.call("DOM.getContentQuads", {"backendNodeId": bid})["quads"]
        if not quads:
            raise ClientCompatError("locator_zero_bounds", f"Widget {bid} has empty content quads")
        return WidgetLocator(
            client=self,
            backend_node_id=bid,
            role=(matches[0].get("role") or {}).get("value", ""),
            name=(matches[0].get("name") or {}).get("value", ""),
            template_id=attr_map.get("data-template-id", ""),
            instance_id=attr_map.get("data-instance-id", ""),
            quad=quads[0],
        )

    def capture_screenshot(self, *, expect_visual_change: bool = False) -> dict[str, Any]:
        cap = self.call("Page.captureScreenshot", {"expectVisualChange": expect_visual_change})
        raw_png = base64.b64decode(cap["data"])
        receipt = self.call("KovaDev.getLastCaptureReceipt", {})
        return {
            "png_bytes": raw_png,
            "png_sha256": hashlib.sha256(raw_png).hexdigest(),
            "receipt": receipt,
        }

    def reconnect(self) -> dict[str, Any]:
        tid = self.target_id
        if self._ws is not None and self.session_id is not None:
            try:
                self.call("Target.detachFromTarget", {"sessionId": self.session_id}, session_scoped=False)
            except ClientCompatError:
                pass
            self._ws.close()
            self._ws = None
            self.session_id = None
        return self.connect(target_id=tid)

    def close(self) -> None:
        if self._ws is not None:
            self._ws.close()
            self._ws = None
        self.session_id = None
