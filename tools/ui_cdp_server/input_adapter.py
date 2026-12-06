#!/usr/bin/env python3
"""KOV-609 (UI N5): Targeted in-instance CDP Input adapter with z-order hit-testing.

Enforces:
  - Real z-ordered hit-testing (occlusion, disabled state, scroll offset)
  - Zero global OS mouse/keyboard warping (strictly in-instance)
  - Serialized controller-only action queue (observers rejected)
  - Clean pointer/key gesture release on cancel/disconnect
  - Explicit separation of action_delivered ACK from business_outcome
"""

from __future__ import annotations

import threading
from typing import Any, Callable

from tools.ui_cdp_server.cdp_server import NativeCdpServer
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter, ProjectedNode


class TargetedInputAdapter:
    def __init__(self, dom_ax: DomAxAdapter) -> None:
        self._dom_ax = dom_ax
        self._action_lock = threading.Lock()
        self._scroll_by_target: dict[str, tuple[float, float]] = {}
        self._pressed_buttons: dict[str, set[str]] = {}
        self._pressed_keys: dict[str, set[str]] = {}
        self._click_callbacks: dict[int, Callable[[ProjectedNode], None]] = {}
        self._text_callbacks: dict[int, Callable[[ProjectedNode, str], None]] = {}

    def set_scroll(self, target_id: str, scroll_x: float, scroll_y: float) -> None:
        with self._action_lock:
            self._scroll_by_target[target_id] = (scroll_x, scroll_y)

    def on_click(self, backend_node_id: int, cb: Callable[[ProjectedNode], None]) -> None:
        self._click_callbacks[backend_node_id] = cb

    def on_text(self, backend_node_id: int, cb: Callable[[ProjectedNode, str], None]) -> None:
        self._text_callbacks[backend_node_id] = cb

    def cancel_all_gestures(self, target_id: str) -> dict[str, int]:
        with self._action_lock:
            released_buttons = len(self._pressed_buttons.pop(target_id, set()))
            released_keys = len(self._pressed_keys.pop(target_id, set()))
            return {"released_buttons": released_buttons, "released_keys": released_keys}

    def get_active_gestures(self, target_id: str) -> dict[str, list[str]]:
        with self._action_lock:
            return {
                "buttons": sorted(self._pressed_buttons.get(target_id, set())),
                "keys": sorted(self._pressed_keys.get(target_id, set())),
            }

    def _hit_test(self, target_id: str, vx: float, vy: float) -> ProjectedNode | None:
        sx, sy = self._scroll_by_target.get(target_id, (0.0, 0.0))
        lx = vx + sx
        ly = vy + sy
        candidates: list[ProjectedNode] = []
        for n in self._dom_ax.list_target_nodes(target_id):
            b = n.bounds
            if b["x"] <= lx < b["x"] + b["width"] and b["y"] <= ly < b["y"] + b["height"]:
                candidates.append(n)
        if not candidates:
            return None
        # Highest z_index wins (occlusion); break ties by higher backend_node_id (later paint order)
        candidates.sort(key=lambda n: (n.z_index, n.backend_node_id), reverse=True)
        return candidates[0]

    def attach_to_server(self, server: NativeCdpServer) -> None:
        def dispatch_mouse(params: dict[str, Any], target_id: str | None, role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            if role != "controller":
                return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer session cannot dispatch input"}}
            ev_type = str(params.get("type", ""))
            x = float(params.get("x", 0.0))
            y = float(params.get("y", 0.0))
            button = str(params.get("button", "left"))
            with self._action_lock:
                if ev_type == "mouseWheel":
                    dx = float(params.get("deltaX", 0.0))
                    dy = float(params.get("deltaY", 0.0))
                    sx, sy = self._scroll_by_target.get(target_id, (0.0, 0.0))
                    self._scroll_by_target[target_id] = (max(0.0, sx + dx), max(0.0, sy + dy))
                    return {
                        "action_delivered": "dispatched",
                        "business_outcome": "not_checked",
                        "scroll": {"x": self._scroll_by_target[target_id][0], "y": self._scroll_by_target[target_id][1]},
                    }
                hit = self._hit_test(target_id, x, y)
                if hit is None:
                    return {"__cdp_error__": {"code": -32003, "message": "COORDINATE_OUT_OF_CLIP: no hit target"}}
                if not hit.enabled:
                    return {"__cdp_error__": {"code": -32006, "message": f"ACTION_OCCLUDED_OR_DISABLED: node {hit.backend_node_id} is disabled"}}
                if ev_type == "mousePressed":
                    self._pressed_buttons.setdefault(target_id, set()).add(button)
                elif ev_type == "mouseReleased":
                    was_down = button in self._pressed_buttons.get(target_id, set())
                    self._pressed_buttons.setdefault(target_id, set()).discard(button)
                    if was_down:
                        # Update focus on clicked node
                        for n in self._dom_ax.list_target_nodes(target_id):
                            n.focused = n.backend_node_id == hit.backend_node_id
                        cb = self._click_callbacks.get(hit.backend_node_id)
                        if cb is not None:
                            cb(hit)
                return {
                    "action_delivered": "dispatched",
                    "business_outcome": "not_checked",
                    "hitBackendNodeId": hit.backend_node_id,
                    "hitRole": hit.role,
                    "hitName": hit.name,
                }

        def dispatch_key(params: dict[str, Any], target_id: str | None, role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            if role != "controller":
                return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer session cannot dispatch key"}}
            ev_type = str(params.get("type", ""))
            key = str(params.get("key", ""))
            with self._action_lock:
                if ev_type == "keyDown":
                    self._pressed_keys.setdefault(target_id, set()).add(key)
                elif ev_type == "keyUp":
                    self._pressed_keys.setdefault(target_id, set()).discard(key)
            return {"action_delivered": "dispatched", "business_outcome": "not_checked", "key": key}

        def insert_text(params: dict[str, Any], target_id: str | None, role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            if role != "controller":
                return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer session cannot insert text"}}
            text = str(params.get("text", ""))
            with self._action_lock:
                focused = [n for n in self._dom_ax.list_target_nodes(target_id) if n.focused]
                if not focused:
                    return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: no focused input node"}}
                node = focused[0]
                if not node.enabled:
                    return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: focused node disabled"}}
                node.value += text
                cb = self._text_callbacks.get(node.backend_node_id)
                if cb is not None:
                    cb(node, text)
            return {
                "action_delivered": "dispatched",
                "business_outcome": "not_checked",
                "backendNodeId": node.backend_node_id,
                "value": node.value,
            }

        server.register_handler("Input.dispatchMouseEvent", dispatch_mouse)
        server.register_handler("Input.dispatchKeyEvent", dispatch_key)
        server.register_handler("Input.insertText", insert_text)
