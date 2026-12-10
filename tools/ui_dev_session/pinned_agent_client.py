"""KOV-615 (UI N8): Pinned-version stateful Agent CDP client (PinnedAgentCdpClient@1.0.0)
for KovaUI native dev hosts (connect -> observe -> act -> verify -> upgrade-check).
"""

from __future__ import annotations

import base64
import json
import urllib.request
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Tuple


PINNED_CLIENT_VERSION = "1.0.0"
REQUIRED_SUPPORTED_METHODS: Dict[str, Tuple[str, ...]] = {
    "Target": ("getTargets", "attachToTarget", "detachFromTarget"),
    "Page": ("captureScreenshot", "getLayoutMetrics"),
    "Input": ("dispatchMouseEvent", "dispatchKeyEvent", "insertText"),
    "DOM": ("getDocument", "getBoxModel"),
    "Accessibility": ("getFullAXTree",),
}
FORBIDDEN_SPOOF_METHODS: Tuple[Tuple[str, str], ...] = (
    ("Runtime", "evaluate"),
    ("Runtime", "callFunctionOn"),
)


@dataclass(frozen=True)
class WidgetMatch:
    backend_node_id: int
    role: str
    name: str
    instance_id: str
    template_id: str
    value: str


def verify_upgrade_compatibility(protocol_manifest: Dict[str, Any]) -> Tuple[bool, List[str]]:
    """Checks a KovaUI /json/protocol manifest against PinnedAgentCdpClient@1.0.0 contract."""
    issues: List[str] = []
    if protocol_manifest.get("schema") != "kova.ui.cdp_capabilities.v1":
        issues.append("invalid_schema")
    if protocol_manifest.get("full_browser_compatible") is not False:
        issues.append("dishonest_full_browser_compatible_flag")
    domains = protocol_manifest.get("domains") or {}
    for dom, methods in REQUIRED_SUPPORTED_METHODS.items():
        dspec = domains.get(dom) or {}
        mmap = dspec.get("methods") or {}
        for m in methods:
            if (mmap.get(f"{dom}.{m}") or mmap.get(m)) not in ("supported", "partial"):
                issues.append(f"missing_required_method:{dom}.{m}")
    for dom, m in FORBIDDEN_SPOOF_METHODS:
        mmap = ((domains.get(dom) or {}).get("methods") or {})
        if (mmap.get(f"{dom}.{m}") or mmap.get(m)) in ("supported", "partial"):
            issues.append(f"forbidden_js_spoof_enabled:{dom}.{m}")
    return (len(issues) == 0, issues)


def _extract_attrs(node: Dict[str, Any]) -> Dict[str, str]:
    raw = node.get("attributes") or []
    return {str(raw[i]): str(raw[i + 1]) for i in range(0, len(raw) - 1, 2)}


class PinnedAgentCdpClient:
    """High-level pinned CDP client wrapping a RawCdpWebSocketClient connection."""

    VERSION = PINNED_CLIENT_VERSION

    def __init__(self, http_base_url: str, ws_client: Any, session_id: str) -> None:
        self.http_base_url = http_base_url.rstrip("/")
        self.ws = ws_client
        self.session_id = session_id

    def enable_standard_domains(self) -> None:
        for method in ("Page.enable", "DOM.enable", "Accessibility.enable", "Runtime.enable"):
            resp = self.ws.call(method, {}, session_id=self.session_id)
            if "error" in resp:
                raise RuntimeError(f"{method} failed: {resp['error']}")

    def fetch_protocol_manifest(self) -> Dict[str, Any]:
        with urllib.request.urlopen(f"{self.http_base_url}/json/protocol", timeout=3.0) as r:
            return json.loads(r.read().decode("utf-8"))

    def locate_widgets(
        self, *, role: Optional[str] = None, name: Optional[str] = None
    ) -> List[WidgetMatch]:
        doc = self.ws.call("DOM.getDocument", {}, session_id=self.session_id)["result"]["root"]
        matches: List[WidgetMatch] = []

        def walk(n: Dict[str, Any]) -> None:
            attrs = _extract_attrs(n)
            n_role = attrs.get("data-kova-role", "")
            n_name = attrs.get("data-kova-name", "")
            if (role is None or n_role == role) and (name is None or n_name == name):
                if n.get("backendNodeId", 0) > 0:
                    matches.append(
                        WidgetMatch(
                            backend_node_id=int(n["backendNodeId"]),
                            role=n_role,
                            name=n_name,
                            instance_id=attrs.get("data-kova-instance-id", ""),
                            template_id=attrs.get("data-kova-template-id", ""),
                            value=str(n.get("nodeValue", "")),
                        )
                    )
            for ch in n.get("children") or []:
                walk(ch)

        walk(doc)
        return matches

    def click_widget(self, widget: WidgetMatch) -> Dict[str, Any]:
        quads = self.ws.call(
            "DOM.getContentQuads",
            {"backendNodeId": widget.backend_node_id},
            session_id=self.session_id,
        )["result"]["quads"][0]
        cx = 0.5 * (float(quads[0]) + float(quads[2]))
        cy = 0.5 * (float(quads[1]) + float(quads[5]))
        self.ws.call(
            "Input.dispatchMouseEvent",
            {"type": "mousePressed", "x": cx, "y": cy, "button": "left"},
            session_id=self.session_id,
        )
        self.ws.call(
            "Input.dispatchMouseEvent",
            {"type": "mouseReleased", "x": cx, "y": cy, "button": "left"},
            session_id=self.session_id,
        )
        return self.ws.call("KovaDev.getLastInputReceipt", {}, session_id=self.session_id)["result"]

    def inspect_widget_properties(self, widget: WidgetMatch) -> Dict[str, Any]:
        resolved = self.ws.call(
            "DOM.resolveNode",
            {"backendNodeId": widget.backend_node_id},
            session_id=self.session_id,
        )["result"]["object"]
        oid = resolved["objectId"]
        try:
            props = self.ws.call(
                "Runtime.getProperties", {"objectId": oid}, session_id=self.session_id
            )["result"]["result"]
            return {p["name"]: p["value"].get("value") for p in props}
        finally:
            self.ws.call("Runtime.releaseObject", {"objectId": oid}, session_id=self.session_id)

    def capture_png(self) -> bytes:
        b64 = self.ws.call("Page.captureScreenshot", {}, session_id=self.session_id)["result"][
            "data"
        ]
        return base64.b64decode(b64)
