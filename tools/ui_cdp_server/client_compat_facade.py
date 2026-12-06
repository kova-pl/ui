#!/usr/bin/env python3
"""KOV-615 (UI N8): Honest CDP Compatibility Facade for Pinned High-Level Agent Clients.

Implements the UIR-03 adopted subset with real native widget semantics:
  - Domain lifecycle: Page.{enable,disable}, DOM.{enable,disable}, Accessibility.{enable,disable},
    Runtime.{enable,disable}
  - Real geometry & hierarchy: Page.getFrameTree, DOM.describeNode, DOM.getContentQuads (with live scroll),
    DOM.focus
  - Bounded read-only native handle lifecycle: DOM.resolveNode -> Runtime.getProperties -> Runtime.releaseObject
    (strictly invalidated on release, DOM.disable, or tree generation bump)
  - Explicit structured errors (-32601) for unsupported JS execution (Runtime.evaluate / callFunctionOn),
    browser URL navigation (Page.navigate), CSS.*, and Network.* — NEVER turning evaluate into Kovar execution
    or returning dummy empty-{} success.
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import threading
from typing import Any

from tools.ui_cdp_server.cdp_server import NativeCdpServer
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter

SUPPORTED_STOCK_METHODS = (
    "Target.setDiscoverTargets",
    "Target.getTargets",
    "Target.attachToTarget",
    "Target.detachFromTarget",
    "Page.captureScreenshot",
    "Page.getLayoutMetrics",
    "DOM.getDocument",
    "DOM.getBoxModel",
    "Accessibility.getFullAXTree",
    "Input.dispatchMouseEvent",
    "Input.dispatchKeyEvent",
    "Input.insertText",
)

SUPPORTED_FACADE_METHODS = (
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
    "KovaDev.getClientCompatManifest",
)

SUPPORTED_EVENTS = (
    "Target.targetCreated",
    "Target.targetDestroyed",
    "Target.attachedToTarget",
    "Target.detachedFromTarget",
    "DOM.documentUpdated",
    "Runtime.executionContextCreated",
)

EXPLICITLY_UNSUPPORTED_METHODS: dict[str, str] = {
    "Runtime.evaluate": "UNSUPPORTED_JS_EXECUTION: KovaUI is a native non-JS runtime; evaluate never executes JS or Kovar",
    "Runtime.callFunctionOn": "UNSUPPORTED_JS_EXECUTION: KovaUI is a native non-JS runtime; callFunctionOn unsupported",
    "Runtime.compileScript": "UNSUPPORTED_JS_EXECUTION: KovaUI has no JavaScript compiler",
    "Page.navigate": "UNSUPPORTED_BROWSER_NAVIGATION: native windows do not navigate HTTP URLs; use fixture entry or Page.reload",
    "CSS.enable": "UNSUPPORTED_BROWSER_DOMAIN: native KovaUI widgets do not expose browser CSSOM",
    "CSS.getComputedStyleForNode": "UNSUPPORTED_BROWSER_DOMAIN: use DOM.getBoxModel / DOM.getContentQuads for native layout",
    "Network.enable": "UNSUPPORTED_BROWSER_DOMAIN: browser Network domain unsupported in native UI host",
    "Target.setAutoAttach": "UNSUPPORTED_PLAYWRIGHT_AUTO_ATTACH: attach explicitly via Target.attachToTarget",
}


def compute_protocol_subset_sha256(
    stock_methods: tuple[str, ...] = SUPPORTED_STOCK_METHODS,
    facade_methods: tuple[str, ...] = SUPPORTED_FACADE_METHODS,
    events: tuple[str, ...] = SUPPORTED_EVENTS,
) -> str:
    canonical = json.dumps(
        {
            "stock_methods": sorted(stock_methods),
            "facade_methods": sorted(facade_methods),
            "events": sorted(events),
            "js_execution_supported": False,
        },
        sort_keys=True,
    )
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


PROTOCOL_SUBSET_SHA256 = compute_protocol_subset_sha256()


@dataclasses.dataclass
class _TargetDomainState:
    page_enabled: bool = False
    dom_enabled: bool = False
    ax_enabled: bool = False
    runtime_enabled: bool = False
    dom_generation: int = 1


@dataclasses.dataclass
class _NativeRemoteHandle:
    object_id: str
    target_id: str
    backend_node_id: int
    dom_generation: int


class ClientCompatFacade:
    """Attaches UI N8 client compatibility handlers onto NativeCdpServer."""

    def __init__(
        self,
        server: NativeCdpServer,
        dom_ax: DomAxAdapter,
        input_adapter: TargetedInputAdapter,
        platform_backend: str = "linux_gtk3_x11",
    ) -> None:
        self._server = server
        self._dom_ax = dom_ax
        self._input = input_adapter
        self.platform_backend = platform_backend
        self._lock = threading.RLock()
        self._domain_by_target: dict[str, _TargetDomainState] = {}
        self._handles: dict[str, _NativeRemoteHandle] = {}
        self._handle_seq = 0
        self.call_trace: list[dict[str, Any]] = []

    def _state_for(self, target_id: str) -> _TargetDomainState:
        return self._domain_by_target.setdefault(target_id, _TargetDomainState())

    def notify_document_updated(self, target_id: str) -> None:
        """Bumps DOM generation, invalidates old RemoteObject handles, and notifies enabled DOM clients."""
        with self._lock:
            st = self._state_for(target_id)
            st.dom_generation += 1
            dead = [oid for oid, h in self._handles.items() if h.target_id == target_id]
            for oid in dead:
                self._handles.pop(oid, None)
            should_emit = st.dom_enabled
        if should_emit:
            self._server.emit_target_event(target_id, "DOM.documentUpdated", {})

    def get_support_manifest(self) -> dict[str, Any]:
        return {
            "schema": "kova.ui.n8_client_compat_manifest.v1",
            "pinned_client_profile": {
                "client_id": "kova-agent-cdp-client",
                "locked_version": "1.0.0",
                "protocol_version": "1.3",
                "protocol_subset_sha256": PROTOCOL_SUBSET_SHA256,
            },
            "platform_matrix": [
                {
                    "platform": "linux_gtk3_x11",
                    "status": "supported_verified",
                    "widgets": ["group", "button", "textbox", "checkbox", "dialog", "listitem"],
                    "tools": ["discover", "snapshot", "locate", "click", "fill", "scroll", "screenshot", "reconnect"],
                },
                {
                    "platform": "macos_appkit",
                    "status": "pending_macos_hardware_run",
                    "widgets": ["group", "button", "textbox", "checkbox", "dialog", "listitem"],
                    "tools": ["discover", "snapshot", "locate", "click", "fill", "scroll", "screenshot", "reconnect"],
                },
            ],
            "supported_stock_methods": list(SUPPORTED_STOCK_METHODS),
            "supported_facade_methods": list(SUPPORTED_FACADE_METHODS),
            "supported_events": list(SUPPORTED_EVENTS),
            "explicitly_unsupported_methods": dict(EXPLICITLY_UNSUPPORTED_METHODS),
            "full_browser_compatible": False,
            "js_execution_supported": False,
        }

    def _record(self, method: str, target_id: str | None, outcome: str) -> None:
        with self._lock:
            self.call_trace.append({"method": method, "target_id": target_id, "outcome": outcome})

    def attach(self) -> None:
        srv = self._server

        def require_target(tid: str | None) -> dict[str, Any] | None:
            if tid is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            return None

        def page_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").page_enabled = True
            self._record("Page.enable", tid, "ok")
            return {}

        def page_disable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").page_enabled = False
            self._record("Page.disable", tid, "ok")
            return {}

        def page_get_frame_tree(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            self._record("Page.getFrameTree", tid, "ok")
            return {
                "frameTree": {
                    "frame": {
                        "id": tid,
                        "loaderId": f"ldr_{srv.application_run_id}",
                        "url": f"kova-ui://{srv.application_run_id}/{tid}",
                        "domainAndRegistry": "local",
                        "securityOrigin": "kova-ui://local",
                        "mimeType": "application/x-kova-native-ui",
                    },
                    "childFrames": [],
                }
            }

        def dom_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").dom_enabled = True
            srv.emit_target_event(tid or "", "DOM.documentUpdated", {})
            self._record("DOM.enable", tid, "ok")
            return {}

        def dom_disable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                st = self._state_for(tid or "")
                st.dom_enabled = False
                for oid in [k for k, v in self._handles.items() if v.target_id == tid]:
                    self._handles.pop(oid, None)
            self._record("DOM.disable", tid, "ok")
            return {}

        def ax_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").ax_enabled = True
            self._record("Accessibility.enable", tid, "ok")
            return {}

        def ax_disable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").ax_enabled = False
            self._record("Accessibility.disable", tid, "ok")
            return {}

        def runtime_enable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").runtime_enabled = True
            srv.emit_target_event(
                tid or "",
                "Runtime.executionContextCreated",
                {
                    "context": {
                        "id": 1,
                        "origin": f"kova-ui://{srv.application_run_id}",
                        "name": "kova_native_readonly_env",
                        "auxData": {
                            "isDefault": False,
                            "type": "kova_native",
                            "jsExecutionSupported": False,
                            "frameId": tid,
                        },
                    }
                },
            )
            self._record("Runtime.enable", tid, "ok")
            return {}

        def runtime_disable(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            with self._lock:
                self._state_for(tid or "").runtime_enabled = False
                for oid in [k for k, v in self._handles.items() if v.target_id == tid]:
                    self._handles.pop(oid, None)
            self._record("Runtime.disable", tid, "ok")
            return {}

        def dom_describe_node(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
            node = self._dom_ax.get_node(bid)
            if node is None or node.target_id != tid:
                self._record("DOM.describeNode", tid, "stale_node")
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired"}}
            self._record("DOM.describeNode", tid, "ok")
            return {
                "node": {
                    "nodeId": node.backend_node_id,
                    "backendNodeId": node.backend_node_id,
                    "nodeType": 1,
                    "nodeName": node.role.upper(),
                    "localName": node.role.lower(),
                    "nodeValue": node.value,
                    "childNodeCount": len(node.children),
                    "attributes": [
                        "data-template-id",
                        node.template_id,
                        "data-instance-id",
                        node.instance_id,
                        "data-native-peer",
                        node.native_peer_id,
                        "aria-label",
                        node.name,
                    ],
                }
            }

        def dom_get_content_quads(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
            node = self._dom_ax.get_node(bid)
            if node is None or node.target_id != tid:
                self._record("DOM.getContentQuads", tid, "stale_node")
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired"}}
            sx, sy = self._input._scroll_by_target.get(tid or "", (0.0, 0.0))
            x = node.bounds["x"] - sx
            y = node.bounds["y"] - sy
            w = node.bounds["width"]
            h = node.bounds["height"]
            if w <= 0 or h <= 0:
                return {"quads": []}
            self._record("DOM.getContentQuads", tid, "ok")
            return {"quads": [[x, y, x + w, y, x + w, y + h, x, y + h]]}

        def dom_focus(params: dict[str, Any], tid: str | None, role: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            if role != "controller":
                return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer cannot focus"}}
            bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
            node = self._dom_ax.get_node(bid)
            if node is None or node.target_id != tid:
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired"}}
            if not node.enabled:
                return {"__cdp_error__": {"code": -32006, "message": f"ACTION_OCCLUDED_OR_DISABLED: node {bid} disabled"}}
            for n in self._dom_ax.list_target_nodes(tid or ""):
                n.focused = n.backend_node_id == bid
            self._record("DOM.focus", tid, "ok")
            return {}

        def dom_resolve_node(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            bid = int(params.get("backendNodeId", params.get("nodeId", -1)))
            node = self._dom_ax.get_node(bid)
            if node is None or node.target_id != tid:
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: node {bid} retired"}}
            with self._lock:
                st = self._state_for(tid or "")
                self._handle_seq += 1
                oid = f"kova_handle_{st.dom_generation}_{self._handle_seq}_{bid}"
                self._handles[oid] = _NativeRemoteHandle(
                    object_id=oid,
                    target_id=tid or "",
                    backend_node_id=bid,
                    dom_generation=st.dom_generation,
                )
            self._record("DOM.resolveNode", tid, "ok")
            return {
                "object": {
                    "type": "object",
                    "subtype": "kova_native_widget",
                    "className": "KovaNativeWidget",
                    "description": f"{node.role}#{node.instance_id}",
                    "objectId": oid,
                }
            }

        def runtime_get_properties(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            oid = str(params.get("objectId", ""))
            with self._lock:
                handle = self._handles.get(oid)
                st = self._state_for(tid or "")
                if handle is None or handle.target_id != tid or handle.dom_generation != st.dom_generation:
                    self._record("Runtime.getProperties", tid, "stale_handle")
                    return {
                        "__cdp_error__": {
                            "code": -32002,
                            "message": f"STALE_TARGET_OR_SESSION: released or stale objectId {oid}",
                        }
                    }
            node = self._dom_ax.get_node(handle.backend_node_id)
            if node is None or node.target_id != tid:
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: retired node for {oid}"}}
            self._record("Runtime.getProperties", tid, "ok")
            return {
                "result": [
                    {"name": "role", "value": {"type": "string", "value": node.role}, "writable": False},
                    {"name": "name", "value": {"type": "string", "value": node.name}, "writable": False},
                    {"name": "value", "value": {"type": "string", "value": node.value}, "writable": False},
                    {"name": "enabled", "value": {"type": "boolean", "value": node.enabled}, "writable": False},
                    {"name": "focused", "value": {"type": "boolean", "value": node.focused}, "writable": False},
                    {"name": "templateId", "value": {"type": "string", "value": node.template_id}, "writable": False},
                    {"name": "instanceId", "value": {"type": "string", "value": node.instance_id}, "writable": False},
                ]
            }

        def runtime_release_object(params: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            err = require_target(tid)
            if err:
                return err
            oid = str(params.get("objectId", ""))
            with self._lock:
                popped = self._handles.pop(oid, None)
            if popped is None:
                return {"__cdp_error__": {"code": -32002, "message": f"STALE_TARGET_OR_SESSION: unknown objectId {oid}"}}
            self._record("Runtime.releaseObject", tid, "ok")
            return {}

        def get_manifest(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
            self._record("KovaDev.getClientCompatManifest", tid, "ok")
            return self.get_support_manifest()

        handlers = {
            "Page.enable": page_enable,
            "Page.disable": page_disable,
            "Page.getFrameTree": page_get_frame_tree,
            "DOM.enable": dom_enable,
            "DOM.disable": dom_disable,
            "DOM.describeNode": dom_describe_node,
            "DOM.getContentQuads": dom_get_content_quads,
            "DOM.focus": dom_focus,
            "DOM.resolveNode": dom_resolve_node,
            "Accessibility.enable": ax_enable,
            "Accessibility.disable": ax_disable,
            "Runtime.enable": runtime_enable,
            "Runtime.disable": runtime_disable,
            "Runtime.getProperties": runtime_get_properties,
            "Runtime.releaseObject": runtime_release_object,
            "KovaDev.getClientCompatManifest": get_manifest,
        }
        for name, fn in handlers.items():
            srv.register_handler(name, fn)

        for unsupported_method, reason in EXPLICITLY_UNSUPPORTED_METHODS.items():
            def _make_reject(m_name: str, msg: str) -> Any:
                def _reject(_p: dict[str, Any], tid: str | None, _r: str) -> dict[str, Any]:
                    self._record(m_name, tid, "explicit_unsupported")
                    return {"__cdp_error__": {"code": -32601, "message": msg}}
                return _reject

            srv.register_handler(unsupported_method, _make_reject(unsupported_method, reason))
