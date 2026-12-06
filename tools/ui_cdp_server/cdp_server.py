#!/usr/bin/env python3
"""KOV-607 (UI N3): Native CDP HTTP Discovery + WebSocket Target & Session Router.

Supports:
  - HTTP GET /json/version, /json/list, /json/protocol (honest KovaUI product identity)
  - RFC 6455 WebSocket upgrade on /devtools/browser/<run_id> and /devtools/page/<target_id>
  - Target.setDiscoverTargets, Target.getTargets, Target.attachToTarget, Target.detachFromTarget
  - Target lifecycle events: targetCreated, targetDestroyed, attachedToTarget, detachedFromTarget
  - Multi-observer + single-controller ownership routing
  - Strict invalidation of stale sessions/targets on close or process restart
  - Explicit -32601 METHOD_NOT_SUPPORTED for unimplemented commands (never empty {} success)
"""

from __future__ import annotations

import dataclasses
import json
import secrets
import socket
import threading
from typing import Any, Callable

from tools.ui_cdp_server.ws_transport import compute_ws_accept, recv_ws_frame, send_ws_frame


@dataclasses.dataclass
class NativeTarget:
    target_id: str
    title: str
    target_type: str = "native_window"
    attached_sessions: set[str] = dataclasses.field(default_factory=set)


@dataclasses.dataclass
class AttachedSession:
    session_id: str
    target_id: str
    conn_id: str
    role: str  # "controller" | "observer"


@dataclasses.dataclass
class _WsClientConn:
    conn_id: str
    sock: socket.socket
    send_lock: threading.Lock
    discover_targets: bool = False
    default_target_id: str | None = None

    def send_json(self, obj: dict[str, Any]) -> None:
        raw = json.dumps(obj).encode("utf-8")
        with self.send_lock:
            send_ws_frame(self.sock, 0x1, raw, mask=False)


HandlerFn = Callable[[dict[str, Any], str | None, str], dict[str, Any]]


class NativeCdpServer:
    """Single-socket HTTP Discovery + RFC 6455 WebSocket CDP Server."""

    def __init__(
        self,
        application_run_id: str | None = None,
        product: str = "KovaUI/0.4.3-dev",
    ) -> None:
        assert product.startswith("KovaUI/") and "Chrome" not in product
        self.application_run_id = application_run_id or f"run_{secrets.token_hex(8)}"
        self.product = product
        self.protocol_version = "1.3"
        self._lock = threading.RLock()
        self._targets: dict[str, NativeTarget] = {}
        self._sessions: dict[str, AttachedSession] = {}
        self._conns: dict[str, _WsClientConn] = {}
        self._controller_by_target: dict[str, str] = {}  # target_id -> session_id
        self._handlers: dict[str, HandlerFn] = {}
        self._closed = False

        # Bind-first on ephemeral localhost port
        self._listen_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listen_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listen_sock.bind(("127.0.0.1", 0))
        self._listen_sock.listen(16)
        self._listen_sock.settimeout(0.1)
        self.port = int(self._listen_sock.getsockname()[1])
        self._accept_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._accept_thread.start()

    @property
    def http_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    @property
    def ws_browser_path(self) -> str:
        return f"/devtools/browser/{self.application_run_id}"

    def register_handler(self, method: str, fn: HandlerFn) -> None:
        with self._lock:
            self._handlers[method] = fn

    def emit_target_event(self, target_id: str, method: str, params: dict[str, Any]) -> int:
        """Push a target-scoped CDP event to all connections/sessions attached to target_id."""
        with self._lock:
            deliveries: list[tuple[_WsClientConn, str | None]] = []
            for sess in self._sessions.values():
                if sess.target_id == target_id:
                    conn = self._conns.get(sess.conn_id)
                    if conn is not None:
                        deliveries.append((conn, sess.session_id))
            for conn in self._conns.values():
                if conn.default_target_id == target_id:
                    deliveries.append((conn, None))
        sent = 0
        for conn, sid in deliveries:
            payload: dict[str, Any] = {"method": method, "params": params}
            if sid is not None:
                payload["sessionId"] = sid
            try:
                conn.send_json(payload)
                sent += 1
            except Exception:
                pass
        return sent

    def add_target(self, title: str, target_type: str = "native_window", target_id: str | None = None) -> str:
        tid = target_id or f"tgt_{secrets.token_hex(6)}"
        with self._lock:
            t = NativeTarget(target_id=tid, title=title, target_type=target_type)
            self._targets[tid] = t
            info = self._target_info(t)
            conns = [c for c in self._conns.values() if c.discover_targets]
        for c in conns:
            try:
                c.send_json({"method": "Target.targetCreated", "params": {"targetInfo": info}})
            except Exception:
                pass
        return tid

    def remove_target(self, target_id: str) -> bool:
        with self._lock:
            t = self._targets.pop(target_id, None)
            if t is None:
                return False
            dead_sessions = [sid for sid, s in self._sessions.items() if s.target_id == target_id]
            detached_notifs: list[tuple[_WsClientConn, str]] = []
            for sid in dead_sessions:
                sess = self._sessions.pop(sid)
                conn = self._conns.get(sess.conn_id)
                if conn is not None:
                    detached_notifs.append((conn, sid))
            if self._controller_by_target.get(target_id) in dead_sessions:
                self._controller_by_target.pop(target_id, None)
            conns = [c for c in self._conns.values() if c.discover_targets]
        for conn, sid in detached_notifs:
            try:
                conn.send_json(
                    {"method": "Target.detachedFromTarget", "params": {"sessionId": sid, "targetId": target_id}}
                )
            except Exception:
                pass
        for c in conns:
            try:
                c.send_json({"method": "Target.targetDestroyed", "params": {"targetId": target_id}})
            except Exception:
                pass
        return True

    def _target_info(self, t: NativeTarget) -> dict[str, Any]:
        return {
            "targetId": t.target_id,
            "type": t.target_type,
            "title": t.title,
            "url": f"kova-ui://{self.application_run_id}/{t.target_id}",
            "attached": len(t.attached_sessions) > 0,
        }

    def _accept_loop(self) -> None:
        while not self._closed:
            try:
                client_sock, _ = self._listen_sock.accept()
            except (TimeoutError, socket.timeout):
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_connection, args=(client_sock,), daemon=True).start()

    def _handle_connection(self, sock: socket.socket) -> None:
        sock.settimeout(2.0)
        try:
            raw = bytearray()
            while b"\r\n\r\n" not in raw:
                chunk = sock.recv(4096)
                if not chunk:
                    sock.close()
                    return
                raw.extend(chunk)
            header_blob = raw.decode("latin1")
            lines = header_blob.split("\r\n")
            req_line = lines[0].split(" ")
            if len(req_line) < 2:
                sock.close()
                return
            path = req_line[1]
            headers: dict[str, str] = {}
            for line in lines[1:]:
                if ":" in line:
                    k, v = line.split(":", 1)
                    headers[k.strip().lower()] = v.strip()

            if headers.get("upgrade", "").lower() == "websocket":
                self._handle_ws(sock, path, headers)
            else:
                self._handle_http(sock, path)
                sock.close()
        except Exception:
            try:
                sock.close()
            except Exception:
                pass

    def _send_http_json(self, sock: socket.socket, status: int, body: Any) -> None:
        payload = json.dumps(body).encode("utf-8")
        reason = "OK" if status == 200 else "Not Found"
        resp = (
            f"HTTP/1.1 {status} {reason}\r\n"
            f"Content-Type: application/json\r\n"
            f"Content-Length: {len(payload)}\r\n"
            f"Connection: close\r\n\r\n"
        ).encode("ascii") + payload
        sock.sendall(resp)

    def _handle_http(self, sock: socket.socket, path: str) -> None:
        if path == "/json/version":
            self._send_http_json(
                sock,
                200,
                {
                    "Browser": self.product,
                    "Protocol-Version": self.protocol_version,
                    "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}{self.ws_browser_path}",
                },
            )
        elif path == "/json/list":
            with self._lock:
                items = [
                    {
                        "id": t.target_id,
                        "title": t.title,
                        "type": t.target_type,
                        "webSocketDebuggerUrl": f"ws://127.0.0.1:{self.port}/devtools/page/{t.target_id}",
                    }
                    for t in self._targets.values()
                ]
            self._send_http_json(sock, 200, items)
        elif path == "/json/protocol":
            self._send_http_json(
                sock,
                200,
                {
                    "version": {"major": "1", "minor": "3"},
                    "product": self.product,
                    "full_browser_compatible": False,
                    "domains": ["Target", "Page", "Input", "DOM", "Accessibility"],
                },
            )
        else:
            self._send_http_json(sock, 404, {"error": "NOT_FOUND"})

    def _handle_ws(self, sock: socket.socket, path: str, headers: dict[str, str]) -> None:
        ws_key = headers.get("sec-websocket-key", "")
        if not ws_key:
            sock.close()
            return
        # Reject stale run_id on /devtools/browser/<run_id>
        default_target: str | None = None
        if path.startswith("/devtools/browser/"):
            req_run = path[len("/devtools/browser/") :]
            if req_run != self.application_run_id:
                self._send_http_json(sock, 404, {"error": "STALE_TARGET_OR_SESSION"})
                sock.close()
                return
        elif path.startswith("/devtools/page/"):
            req_tid = path[len("/devtools/page/") :]
            with self._lock:
                if req_tid not in self._targets:
                    self._send_http_json(sock, 404, {"error": "STALE_TARGET_OR_SESSION"})
                    sock.close()
                    return
            default_target = req_tid

        accept = compute_ws_accept(ws_key)
        handshake = (
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
        )
        sock.sendall(handshake.encode("ascii"))
        sock.settimeout(0.2)

        conn_id = f"conn_{secrets.token_hex(6)}"
        conn = _WsClientConn(conn_id=conn_id, sock=sock, send_lock=threading.Lock(), default_target_id=default_target)
        with self._lock:
            self._conns[conn_id] = conn

        try:
            while not self._closed:
                try:
                    opcode, data = recv_ws_frame(sock)
                except (TimeoutError, socket.timeout):
                    continue
                if opcode == 0x8:
                    break
                if opcode == 0x9:
                    with conn.send_lock:
                        send_ws_frame(sock, 0xA, data, mask=False)
                    continue
                if opcode != 0x1:
                    continue
                msg = json.loads(data.decode("utf-8"))
                self._dispatch_cdp(conn, msg)
        except Exception:
            pass
        finally:
            self._cleanup_conn(conn_id)
            try:
                sock.close()
            except Exception:
                pass

    def _cleanup_conn(self, conn_id: str) -> None:
        with self._lock:
            self._conns.pop(conn_id, None)
            dead = [sid for sid, s in self._sessions.items() if s.conn_id == conn_id]
            for sid in dead:
                sess = self._sessions.pop(sid)
                t = self._targets.get(sess.target_id)
                if t is not None:
                    t.attached_sessions.discard(sid)
                if self._controller_by_target.get(sess.target_id) == sid:
                    self._controller_by_target.pop(sess.target_id, None)

    def _dispatch_cdp(self, conn: _WsClientConn, msg: dict[str, Any]) -> None:
        cid = msg.get("id")
        method = msg.get("method", "")
        params = msg.get("params") or {}
        session_id = msg.get("sessionId")

        def reply_ok(result: dict[str, Any]) -> None:
            resp: dict[str, Any] = {"id": cid, "result": result}
            if session_id is not None:
                resp["sessionId"] = session_id
            conn.send_json(resp)

        def reply_err(code: int, message: str) -> None:
            resp: dict[str, Any] = {"id": cid, "error": {"code": code, "message": message}}
            if session_id is not None:
                resp["sessionId"] = session_id
            conn.send_json(resp)

        if method == "Target.setDiscoverTargets":
            discover = bool(params.get("discover", False))
            with self._lock:
                conn.discover_targets = discover
                infos = [self._target_info(t) for t in self._targets.values()] if discover else []
            for info in infos:
                conn.send_json({"method": "Target.targetCreated", "params": {"targetInfo": info}})
            reply_ok({})
            return

        if method == "Target.getTargets":
            with self._lock:
                infos = [self._target_info(t) for t in self._targets.values()]
            reply_ok({"targetInfos": infos})
            return

        if method == "Target.attachToTarget":
            tid = params.get("targetId", "")
            requested_role = params.get("role", "controller")
            with self._lock:
                t = self._targets.get(tid)
                if t is None:
                    reply_err(-32002, f"STALE_TARGET_OR_SESSION: unknown target {tid}")
                    return
                # First controller wins; additional clients attach as observer unless controller detached
                if requested_role == "controller" and tid not in self._controller_by_target:
                    role = "controller"
                else:
                    role = "observer"
                sid = f"cdps_{secrets.token_hex(8)}"
                assert sid != self.application_run_id
                self._sessions[sid] = AttachedSession(session_id=sid, target_id=tid, conn_id=conn.conn_id, role=role)
                t.attached_sessions.add(sid)
                if role == "controller":
                    self._controller_by_target[tid] = sid
                info = self._target_info(t)
            conn.send_json(
                {
                    "method": "Target.attachedToTarget",
                    "params": {"sessionId": sid, "targetInfo": info, "waitingForDebugger": False},
                }
            )
            reply_ok({"sessionId": sid, "role": role})
            return

        if method == "Target.detachFromTarget":
            sid = params.get("sessionId") or session_id
            with self._lock:
                sess = self._sessions.pop(sid, None) if sid else None
                if sess is None:
                    reply_err(-32002, f"STALE_TARGET_OR_SESSION: unknown session {sid}")
                    return
                t = self._targets.get(sess.target_id)
                if t is not None:
                    t.attached_sessions.discard(sid)
                if self._controller_by_target.get(sess.target_id) == sid:
                    self._controller_by_target.pop(sess.target_id, None)
            conn.send_json(
                {"method": "Target.detachedFromTarget", "params": {"sessionId": sid, "targetId": sess.target_id}}
            )
            reply_ok({})
            return

        # Resolve target & role for session-scoped or page-scoped commands
        target_id = conn.default_target_id
        role = "controller"
        if session_id is not None:
            with self._lock:
                sess = self._sessions.get(session_id)
                if sess is None or sess.target_id not in self._targets:
                    reply_err(-32002, f"STALE_TARGET_OR_SESSION: invalid sessionId {session_id}")
                    return
                target_id = sess.target_id
                role = sess.role

        with self._lock:
            handler = self._handlers.get(method)
        if handler is None:
            reply_err(-32601, f"METHOD_NOT_SUPPORTED: {method}")
            return

        try:
            res = handler(params, target_id, role)
            if isinstance(res, dict) and "__cdp_error__" in res:
                err = res["__cdp_error__"]
                reply_err(int(err["code"]), str(err["message"]))
            else:
                reply_ok(res)
        except Exception as exc:
            reply_err(-32000, f"INTERNAL_HANDLER_ERROR: {exc}")

    def close(self) -> None:
        self._closed = True
        with self._lock:
            for c in list(self._conns.values()):
                try:
                    c.sock.close()
                except Exception:
                    pass
            self._conns.clear()
            self._sessions.clear()
            self._controller_by_target.clear()
        try:
            self._listen_sock.close()
        except Exception:
            pass
        self._accept_thread.join(timeout=2.0)
