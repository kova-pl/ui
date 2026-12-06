#!/usr/bin/env python3
"""KOV-610 (UI N6): Real native screenshot adapter (Linux GTK3/X11) with frame identity & stale-texture guard."""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import io
import threading
from typing import Any, Callable

from PIL import Image

from tools.ui_cdp_server.cdp_server import NativeCdpServer


@dataclasses.dataclass
class CaptureFrameBuffer:
    width: int
    height: int
    rgb_bytes: bytes
    device_scale_factor: float = 1.0
    scroll_x: float = 0.0
    scroll_y: float = 0.0


ReadbackFn = Callable[[str], CaptureFrameBuffer | None]


class NativeCaptureAdapter:
    """Implements Page.captureScreenshot, Page.getLayoutMetrics, and KovaDev.getLastCaptureReceipt."""

    def __init__(
        self,
        application_run_id: str,
        backend: str,
        capture_scope: str,
        readback_fn: ReadbackFn,
        missing_system_effects: list[str] | None = None,
    ) -> None:
        self.application_run_id = application_run_id
        self.backend = backend
        self.capture_scope = capture_scope
        self._readback_fn = readback_fn
        self._missing_effects = list(missing_system_effects or [])
        self._lock = threading.Lock()
        self._frame_id = 0
        self._code_epoch = 1
        self._state_revision = 0
        self._last_hash_by_target: dict[str, tuple[int, str]] = {}  # target_id -> (state_revision, sha256)
        self._last_receipt_by_target: dict[str, dict[str, Any]] = {}
        self._cancelled_requests: set[str] = set()

    def advance_state(self, code_epoch: int | None = None, state_revision: int | None = None) -> None:
        with self._lock:
            if code_epoch is not None:
                self._code_epoch = code_epoch
            if state_revision is not None:
                self._state_revision = state_revision
            else:
                self._state_revision += 1

    def cancel_request(self, request_id: str) -> None:
        with self._lock:
            self._cancelled_requests.add(request_id)

    def attach_to_server(self, server: NativeCdpServer) -> None:
        def get_layout_metrics(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            fb = self._readback_fn(target_id)
            if fb is None:
                return {"__cdp_error__": {"code": -32004, "message": "CAPTURE_BACKEND_FAILED: layout metrics unavailable"}}
            lw = fb.width / fb.device_scale_factor
            lh = fb.height / fb.device_scale_factor
            return {
                "cssLayoutViewport": {"pageX": fb.scroll_x, "pageY": fb.scroll_y, "clientWidth": lw, "clientHeight": lh},
                "cssVisualViewport": {
                    "offsetX": 0.0,
                    "offsetY": 0.0,
                    "pageX": fb.scroll_x,
                    "pageY": fb.scroll_y,
                    "clientWidth": lw,
                    "clientHeight": lh,
                    "scale": 1.0,
                    "zoom": fb.device_scale_factor,
                },
                "cssContentSize": {"x": 0.0, "y": 0.0, "width": lw, "height": lh},
            }

        def capture_screenshot(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            req_id = params.get("requestId")
            with self._lock:
                if req_id is not None and str(req_id) in self._cancelled_requests:
                    return {"__cdp_error__": {"code": -32007, "message": f"FRAME_BARRIER_TIMEOUT: request {req_id} cancelled"}}
                cur_epoch = self._code_epoch
                cur_state = self._state_revision
                prev = self._last_hash_by_target.get(target_id)

            fb = self._readback_fn(target_id)
            if fb is None:
                # Strict no-fallback: never synthesize a fake placeholder image
                return {"__cdp_error__": {"code": -32004, "message": "CAPTURE_BACKEND_FAILED: native readback returned None"}}

            raw_hash = hashlib.sha256(fb.rgb_bytes).hexdigest()
            expect_changed = bool(params.get("expectVisualChange", False))
            if expect_changed and prev is not None and cur_state > prev[0] and raw_hash == prev[1]:
                return {
                    "__cdp_error__": {
                        "code": -32004,
                        "message": "CAPTURE_BACKEND_FAILED: stale texture with bumped state_revision",
                    }
                }

            img = Image.frombytes("RGB", (fb.width, fb.height), fb.rgb_bytes)
            clip = params.get("clip")
            out_scale = 1.0
            if isinstance(clip, dict):
                dsf = fb.device_scale_factor
                cx = max(0, int(round(float(clip.get("x", 0.0)) * dsf)))
                cy = max(0, int(round(float(clip.get("y", 0.0)) * dsf)))
                cw = max(1, int(round(float(clip.get("width", fb.width / dsf)) * dsf)))
                ch = max(1, int(round(float(clip.get("height", fb.height / dsf)) * dsf)))
                if cx >= fb.width or cy >= fb.height:
                    return {"__cdp_error__": {"code": -32003, "message": "COORDINATE_OUT_OF_CLIP: clip origin outside surface"}}
                img = img.crop((cx, cy, min(fb.width, cx + cw), min(fb.height, cy + ch)))
                out_scale = float(clip.get("scale", 1.0))
                if out_scale <= 0:
                    return {"__cdp_error__": {"code": -32003, "message": "COORDINATE_OUT_OF_CLIP: invalid scale"}}
                if abs(out_scale - 1.0) > 1e-6:
                    nw = max(1, int(round(img.width * out_scale)))
                    nh = max(1, int(round(img.height * out_scale)))
                    img = img.resize((nw, nh))

            buf = io.BytesIO()
            img.save(buf, format="PNG", compress_level=1)
            png_bytes = buf.getvalue()
            b64 = base64.b64encode(png_bytes).decode("ascii")

            with self._lock:
                self._frame_id += 1
                fid = self._frame_id
                self._last_hash_by_target[target_id] = (cur_state, raw_hash)
                self._last_receipt_by_target[target_id] = {
                    "application_run_id": self.application_run_id,
                    "target_id": target_id,
                    "frame_id": fid,
                    "code_epoch": cur_epoch,
                    "state_revision": cur_state,
                    "backend": self.backend,
                    "capture_scope": self.capture_scope,
                    "image_width": img.width,
                    "image_height": img.height,
                    "output_scale": out_scale,
                    "content_sha256": raw_hash,
                    "missing_system_effects": list(self._missing_effects),
                }

            # Standard CDP Page.captureScreenshot returns strictly {"data": base64}
            return {"data": b64}

        def get_last_receipt(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            with self._lock:
                rec = self._last_receipt_by_target.get(target_id)
            if rec is None:
                return {"__cdp_error__": {"code": -32004, "message": "CAPTURE_BACKEND_FAILED: no frame captured yet"}}
            return dict(rec)

        server.register_handler("Page.getLayoutMetrics", get_layout_metrics)
        server.register_handler("Page.captureScreenshot", capture_screenshot)
        server.register_handler("KovaDev.getLastCaptureReceipt", get_last_receipt)
