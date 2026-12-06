#!/usr/bin/env python3
"""Stdlib-only RFC 6455 WebSocket framing + Raw CDP Wire Client (KOV-607 / UI N3)."""

from __future__ import annotations

import base64
import hashlib
import json
import os
import socket
import struct
from typing import Any

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def compute_ws_accept(key: str) -> str:
    raw = hashlib.sha1((key.strip() + WS_GUID).encode("ascii")).digest()
    return base64.b64encode(raw).decode("ascii")


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("socket closed")
        buf.extend(chunk)
    return bytes(buf)


def send_ws_frame(sock: socket.socket, opcode: int, payload: bytes, mask: bool = False) -> None:
    header = bytearray([0x80 | (opcode & 0x0F)])
    length = len(payload)
    mask_bit = 0x80 if mask else 0x00
    if length < 126:
        header.append(mask_bit | length)
    elif length < 65536:
        header.append(mask_bit | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(mask_bit | 127)
        header.extend(struct.pack("!Q", length))
    if mask:
        key = os.urandom(4)
        header.extend(key)
        masked = bytes(b ^ key[i % 4] for i, b in enumerate(payload))
        sock.sendall(bytes(header) + masked)
    else:
        sock.sendall(bytes(header) + payload)


def recv_ws_frame(sock: socket.socket) -> tuple[int, bytes]:
    b1, b2 = recv_exact(sock, 2)
    opcode = b1 & 0x0F
    masked = (b2 & 0x80) != 0
    length = b2 & 0x7F
    if length == 126:
        length = struct.unpack("!H", recv_exact(sock, 2))[0]
    elif length == 127:
        length = struct.unpack("!Q", recv_exact(sock, 8))[0]
    mask_key = recv_exact(sock, 4) if masked else b""
    payload = recv_exact(sock, length)
    if masked:
        payload = bytes(b ^ mask_key[i % 4] for i, b in enumerate(payload))
    return opcode, payload


class RawCdpClient:
    """Minimal raw RFC 6455 WebSocket CDP client for wire-level regression testing."""

    def __init__(self, host: str, port: int, path: str, timeout: float = 2.0) -> None:
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(timeout)
        self._next_id = 1
        self.events: list[dict[str, Any]] = []
        ws_key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {ws_key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self._sock.sendall(req.encode("ascii"))
        resp = bytearray()
        while b"\r\n\r\n" not in resp:
            chunk = self._sock.recv(1024)
            if not chunk:
                raise EOFError("handshake closed")
            resp.extend(chunk)
        header_text = resp.decode("latin1")
        assert "101 Switching Protocols" in header_text, f"WS upgrade failed: {header_text}"
        expected_accept = compute_ws_accept(ws_key)
        assert expected_accept in header_text, "Sec-WebSocket-Accept mismatch"

    def send_command(
        self, method: str, params: dict[str, Any] | None = None, session_id: str | None = None
    ) -> dict[str, Any]:
        cid = self._next_id
        self._next_id += 1
        msg: dict[str, Any] = {"id": cid, "method": method, "params": params or {}}
        if session_id is not None:
            msg["sessionId"] = session_id
        send_ws_frame(self._sock, 0x1, json.dumps(msg).encode("utf-8"), mask=True)
        while True:
            opcode, data = recv_ws_frame(self._sock)
            if opcode == 0x8:
                raise EOFError("server closed websocket")
            if opcode == 0x9:
                send_ws_frame(self._sock, 0xA, data, mask=True)
                continue
            obj = json.loads(data.decode("utf-8"))
            if obj.get("id") == cid:
                return obj
            self.events.append(obj)

    def drain_event(self, timeout: float = 0.5) -> dict[str, Any] | None:
        if self.events:
            return self.events.pop(0)
        old = self._sock.gettimeout()
        self._sock.settimeout(timeout)
        try:
            opcode, data = recv_ws_frame(self._sock)
            if opcode == 0x1:
                return json.loads(data.decode("utf-8"))
            return None
        except (TimeoutError, socket.timeout, EOFError):
            return None
        finally:
            self._sock.settimeout(old)

    def close(self) -> None:
        try:
            send_ws_frame(self._sock, 0x8, b"", mask=True)
        except Exception:
            pass
        try:
            self._sock.close()
        except Exception:
            pass
