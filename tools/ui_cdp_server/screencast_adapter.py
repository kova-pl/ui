#!/usr/bin/env python3
"""KOV-614 (UI N7): Change-driven CDP Screencast with damage-rect sampling & bounded backpressure.

Implements:
  - Page.startScreencast (format, quality, maxWidth, maxHeight, everyNthFrame, maxInFlightFrames, maxQueueBytes)
  - Page.stopScreencast
  - Page.screencastFrameAck
  - Event-driven frame emission on visual hash change only (0 frames on static UI)
  - everyNthFrame stride decoupled from animation clock
  - Bounded in-flight frame & byte queue with intermediate frame drop/coalesce for slow clients
  - Explicit Page.captureScreenshot is never blocked or swallowed by screencast backpressure
"""

from __future__ import annotations

import base64
import dataclasses
import hashlib
import io
import threading
import time
from typing import Any, Callable

from PIL import Image

from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer
from tools.ui_cdp_server.cdp_server import NativeCdpServer


@dataclasses.dataclass
class ScreencastConfig:
    target_id: str
    fmt: str = "png"  # "png" | "jpeg"
    quality: int = 80
    max_width: int | None = None
    max_height: int | None = None
    every_nth_frame: int = 1
    max_in_flight_frames: int = 2
    max_queue_bytes: int = 512 * 1024


@dataclasses.dataclass
class ScreencastStats:
    emitted_frames: int = 0
    acked_frames: int = 0
    skipped_static_frames: int = 0
    skipped_stride_frames: int = 0
    dropped_backpressure_frames: int = 0
    coalesced_frames: int = 0
    in_flight_frames: int = 0
    in_flight_bytes: int = 0
    peak_in_flight_bytes: int = 0
    damage_rect_captures: int = 0


class NativeScreencastAdapter:
    """Change-driven, bounded-backpressure CDP screencast engine."""

    def __init__(self, server: NativeCdpServer) -> None:
        self._server = server
        self._lock = threading.Lock()
        self._configs: dict[str, ScreencastConfig] = {}
        self._stats: dict[str, ScreencastStats] = {}
        self._last_hash: dict[str, str] = {}
        self._change_counter: dict[str, int] = {}
        self._in_flight: dict[str, dict[int, int]] = {}  # target_id -> {seq_id: byte_size}
        self._pending_coalesced: dict[str, tuple[CaptureFrameBuffer, dict[str, int] | None]] = {}
        self._seq_id = 0

    def attach_to_server(self) -> None:
        def start_screencast(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            fmt = str(params.get("format", "png")).lower()
            if fmt not in ("png", "jpeg"):
                return {"__cdp_error__": {"code": -32602, "message": f"INVALID_PARAMS: unsupported format {fmt}"}}
            every_n = max(1, int(params.get("everyNthFrame", 1)))
            max_inflight = max(1, int(params.get("maxInFlightFrames", 2)))
            max_q_bytes = max(1024, int(params.get("maxQueueBytes", 512 * 1024)))
            cfg = ScreencastConfig(
                target_id=target_id,
                fmt=fmt,
                quality=max(1, min(100, int(params.get("quality", 80)))),
                max_width=int(params["maxWidth"]) if params.get("maxWidth") else None,
                max_height=int(params["maxHeight"]) if params.get("maxHeight") else None,
                every_nth_frame=every_n,
                max_in_flight_frames=max_inflight,
                max_queue_bytes=max_q_bytes,
            )
            with self._lock:
                self._configs[target_id] = cfg
                self._stats.setdefault(target_id, ScreencastStats())
                self._in_flight.setdefault(target_id, {})
                self._change_counter.setdefault(target_id, 0)
            return {}

        def stop_screencast(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            with self._lock:
                self._configs.pop(target_id, None)
                self._pending_coalesced.pop(target_id, None)
                self._in_flight.pop(target_id, None)
            return {}

        def ack_frame(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            ack_id = int(params.get("sessionId", 0))
            pending: tuple[CaptureFrameBuffer, dict[str, int] | None] | None = None
            with self._lock:
                inflight = self._in_flight.get(target_id, {})
                st = self._stats.get(target_id)
                if ack_id in inflight:
                    sz = inflight.pop(ack_id)
                    if st is not None:
                        st.acked_frames += 1
                        st.in_flight_frames = len(inflight)
                        st.in_flight_bytes = max(0, st.in_flight_bytes - sz)
                cfg = self._configs.get(target_id)
                if (
                    cfg is not None
                    and target_id in self._pending_coalesced
                    and len(inflight) < cfg.max_in_flight_frames
                    and (st is None or st.in_flight_bytes < cfg.max_queue_bytes)
                ):
                    pending = self._pending_coalesced.pop(target_id)
            if pending is not None:
                self.on_frame_presented(target_id, pending[0], damage_rect=pending[1], force_emit=True)
            return {}

        def get_stats(params: dict[str, Any], target_id: str | None, _role: str) -> dict[str, Any]:
            if target_id is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            with self._lock:
                st = self._stats.get(target_id, ScreencastStats())
                return dataclasses.asdict(st)

        self._server.register_handler("Page.startScreencast", start_screencast)
        self._server.register_handler("Page.stopScreencast", stop_screencast)
        self._server.register_handler("Page.screencastFrameAck", ack_frame)
        self._server.register_handler("KovaDev.getScreencastStats", get_stats)

    def on_frame_presented(
        self,
        target_id: str,
        fb: CaptureFrameBuffer,
        damage_rect: dict[str, int] | None = None,
        force_emit: bool = False,
    ) -> bool:
        """Called by the native renderer/frame-clock when a frame is presented.

        Returns True if a Page.screencastFrame event was emitted, False if skipped/coalesced.
        """
        content_hash = hashlib.sha256(fb.rgb_bytes).hexdigest()
        with self._lock:
            cfg = self._configs.get(target_id)
            if cfg is None:
                return False
            st = self._stats.setdefault(target_id, ScreencastStats())
            if not force_emit and self._last_hash.get(target_id) == content_hash:
                st.skipped_static_frames += 1
                return False

            if not force_emit:
                self._change_counter[target_id] = self._change_counter.get(target_id, 0) + 1
                if (self._change_counter[target_id] - 1) % cfg.every_nth_frame != 0:
                    self._last_hash[target_id] = content_hash
                    st.skipped_stride_frames += 1
                    return False

            inflight = self._in_flight.setdefault(target_id, {})
            if len(inflight) >= cfg.max_in_flight_frames or st.in_flight_bytes >= cfg.max_queue_bytes:
                # Bounded backpressure: coalesce to latest frame only, never grow unbounded
                if target_id in self._pending_coalesced:
                    st.dropped_backpressure_frames += 1
                else:
                    st.coalesced_frames += 1
                self._pending_coalesced[target_id] = (fb, damage_rect)
                self._last_hash[target_id] = content_hash
                return False

            self._last_hash[target_id] = content_hash
            self._seq_id += 1
            seq = self._seq_id

        # Encode outside lock
        img = Image.frombytes("RGB", (fb.width, fb.height), fb.rgb_bytes)
        if cfg.max_width and img.width > cfg.max_width:
            ratio = cfg.max_width / float(img.width)
            img = img.resize((cfg.max_width, max(1, int(round(img.height * ratio)))))
        if cfg.max_height and img.height > cfg.max_height:
            ratio = cfg.max_height / float(img.height)
            img = img.resize((max(1, int(round(img.width * ratio))), cfg.max_height))

        buf = io.BytesIO()
        if cfg.fmt == "jpeg":
            img.save(buf, format="JPEG", quality=cfg.quality)
        else:
            img.save(buf, format="PNG", compress_level=1)
        encoded = buf.getvalue()
        b64 = base64.b64encode(encoded).decode("ascii")

        with self._lock:
            if target_id not in self._configs:
                return False
            inflight = self._in_flight.setdefault(target_id, {})
            st = self._stats[target_id]
            inflight[seq] = len(encoded)
            st.emitted_frames += 1
            st.in_flight_frames = len(inflight)
            st.in_flight_bytes += len(encoded)
            if st.in_flight_bytes > st.peak_in_flight_bytes:
                st.peak_in_flight_bytes = st.in_flight_bytes
            if damage_rect is not None:
                st.damage_rect_captures += 1

        self._server.emit_target_event(
            target_id,
            "Page.screencastFrame",
            {
                "data": b64,
                "sessionId": seq,
                "metadata": {
                    "offsetTop": 0.0,
                    "pageScaleFactor": 1.0,
                    "deviceWidth": fb.width / fb.device_scale_factor,
                    "deviceHeight": fb.height / fb.device_scale_factor,
                    "scrollOffsetX": fb.scroll_x,
                    "scrollOffsetY": fb.scroll_y,
                    "timestamp": time.time(),
                    "damageRect": damage_rect,
                    "contentSha256": content_hash,
                },
            },
        )
        return True
