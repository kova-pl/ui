#!/usr/bin/env python3
"""KOV-603 (UI W1): Worktree instance, profile, endpoint & artifact isolation manager.

Implements:
  - Deterministic worktree_id derivation from canonical worktree root
  - Disjoint per-run mutable namespaces (profile/prefs/sqlite/tmp/logs/screenshots/locks/ipc)
  - Bind-first localhost CDP discovery server + atomic manifest publication (tmp + fsync + os.replace)
  - Process identity verification (pid + start_time_ns + run_token) preventing PID-reuse misconnect/kill
  - Explicit AMBIGUOUS_INSTANCE discovery when multiple runs match without run_id
  - Moved/deleted worktree detection and stale manifest recovery
"""

from __future__ import annotations

import dataclasses
import hashlib
import http.server
import json
import os
import pathlib
import secrets
import signal
import socket
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any


class AmbiguousInstanceError(RuntimeError):
    def __init__(self, candidates: list[dict[str, Any]]) -> None:
        self.error_code = "AMBIGUOUS_INSTANCE"
        self.candidates = candidates
        ids = [c["identity"]["application_run_id"] for c in candidates]
        super().__init__(f"AMBIGUOUS_INSTANCE: multiple live runs match query: {ids}")


def compute_worktree_id(worktree_root: str | pathlib.Path) -> str:
    canonical = os.path.realpath(str(worktree_root))
    digest = hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:32]
    return f"wt_{digest}"


def compute_build_identity(artifact_bytes: bytes) -> str:
    return f"bld_{hashlib.sha256(artifact_bytes).hexdigest()[:32]}"


def sanitize_app_name(app_name: str) -> str:
    sanitized = "".join(ch if ch.isalnum() or ch in ("-", "_") else "_" for ch in app_name)
    return sanitized or "_"


def _require_nonempty_str(value: Any) -> str:
    if isinstance(value, str) and len(value) > 0:
        return value
    return ""


def _require_positive_int(value: Any) -> int:
    if isinstance(value, (bool, float)):
        return -1
    try:
        parsed = int(value)
    except (TypeError, ValueError):
        return -1
    return parsed if parsed > 0 else -1


def _parse_loopback_http_health_url(base_url: Any) -> str | None:
    if not isinstance(base_url, str) or not base_url:
        return None
    try:
        parsed = urllib.parse.urlsplit(base_url)
    except ValueError:
        return None
    if parsed.scheme != "http":
        return None
    if parsed.username is not None or parsed.password is not None:
        return None
    if parsed.hostname not in ("127.0.0.1", "::1"):
        return None
    try:
        port = parsed.port
    except ValueError:
        return None
    if port is None or port < 1 or port > 65535:
        return None
    if parsed.path not in ("", "/") or parsed.query != "" or parsed.fragment != "":
        return None
    host_fmt = "[::1]" if parsed.hostname == "::1" else "127.0.0.1"
    return f"http://{host_fmt}:{port}/health"


class _NoRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req: Any, fp: Any, code: Any, msg: Any, headers: Any, newurl: Any) -> Any:
        return None


_LOCAL_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}), _NoRedirectHandler())


def get_process_start_time_ns(pid: int) -> int | None:
    if pid <= 0:
        return None
    if sys.platform == "win32":
        try:
            import ctypes
            from ctypes import wintypes

            PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
            if handle:
                try:
                    creation = wintypes.FILETIME()
                    exit_t = wintypes.FILETIME()
                    kernel_t = wintypes.FILETIME()
                    user_t = wintypes.FILETIME()
                    if kernel32.GetProcessTimes(
                        handle,
                        ctypes.byref(creation),
                        ctypes.byref(exit_t),
                        ctypes.byref(kernel_t),
                        ctypes.byref(user_t),
                    ):
                        ticks = (creation.dwHighDateTime << 32) | creation.dwLowDateTime
                        unix_ns = (ticks - 116444736000000000) * 100
                        return max(1, int(unix_ns))
                finally:
                    kernel32.CloseHandle(handle)
        except Exception:
            return None
        return None
    if os.path.isdir("/proc"):
        stat_path = pathlib.Path(f"/proc/{pid}/stat")
        try:
            raw = stat_path.read_text(encoding="utf-8")
            rparen = raw.rfind(")")
            if rparen == -1:
                return None
            fields = raw[rparen + 2 :].split()
            if len(fields) <= 19:
                return None
            # field index 19 after comm is starttime in clock ticks
            ticks = int(fields[19])
            clk_tck = os.sysconf("SC_CLK_TCK")
            if ticks < 0 or clk_tck <= 0:
                return None
            return max(1, int((ticks * 1_000_000_000) // clk_tck))
        except Exception:
            return None
    try:
        import datetime
        import subprocess

        env = dict(os.environ, LC_ALL="C")
        out = subprocess.check_output(
            ["ps", "-o", "lstart=", "-p", str(pid)], env=env, stderr=subprocess.DEVNULL, text=True
        ).strip()
        if out:
            dt = datetime.datetime.strptime(out, "%a %b %d %H:%M:%S %Y")
            return max(1, int(dt.timestamp()) * 1_000_000_000)
    except Exception:
        return None
    return None


def is_pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        ERROR_ACCESS_DENIED = 5
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
        if not handle:
            return ctypes.get_last_error() == ERROR_ACCESS_DENIED
        try:
            code = wintypes.DWORD(0)
            if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
                return False
            return code.value == STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def atomic_write_json(path: pathlib.Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{secrets.token_hex(4)}.tmp")
    payload = (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")
    fd = os.open(str(tmp), os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, "O_BINARY", 0), 0o600)
    try:
        os.write(fd, payload)
        os.fsync(fd)
    finally:
        os.close(fd)
    os.replace(str(tmp), str(path))


@dataclasses.dataclass
class RunNamespace:
    worktree_id: str
    worktree_root: str
    application_run_id: str
    run_dir: pathlib.Path
    profile_dir: pathlib.Path
    prefs_dir: pathlib.Path
    sqlite_dir: pathlib.Path
    tmp_dir: pathlib.Path
    logs_dir: pathlib.Path
    screenshots_dir: pathlib.Path
    locks_dir: pathlib.Path
    ipc_dir: pathlib.Path
    manifest_path: pathlib.Path
    cas_readonly_dir: pathlib.Path


def allocate_run_namespace(
    state_root: str | pathlib.Path,
    worktree_root: str | pathlib.Path,
    app_name: str,
    run_id: str | None = None,
    cas_readonly_dir: str | pathlib.Path | None = None,
) -> RunNamespace:
    canonical_wt = os.path.realpath(str(worktree_root))
    wt_id = compute_worktree_id(canonical_wt)
    rid = run_id or f"run_{secrets.token_hex(8)}"
    safe_app = sanitize_app_name(app_name)
    base = pathlib.Path(state_root) / wt_id / safe_app / rid
    dirs = {}
    for sub in ("profile", "prefs", "sqlite", "tmp", "logs", "screenshots", "locks", "ipc"):
        p = base / sub
        p.mkdir(parents=True, exist_ok=True)
        dirs[sub] = p
    cas_dir = pathlib.Path(cas_readonly_dir) if cas_readonly_dir else (pathlib.Path(state_root) / "_shared_cas_ro")
    cas_dir.mkdir(parents=True, exist_ok=True)
    return RunNamespace(
        worktree_id=wt_id,
        worktree_root=canonical_wt,
        application_run_id=rid,
        run_dir=base,
        profile_dir=dirs["profile"],
        prefs_dir=dirs["prefs"],
        sqlite_dir=dirs["sqlite"],
        tmp_dir=dirs["tmp"],
        logs_dir=dirs["logs"],
        screenshots_dir=dirs["screenshots"],
        locks_dir=dirs["locks"],
        ipc_dir=dirs["ipc"],
        manifest_path=base / "run-manifest.json",
        cas_readonly_dir=cas_dir,
    )


class _DiscoveryHandler(http.server.BaseHTTPRequestHandler):
    server: "_BoundDiscoveryServer"

    def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
        return

    def address_string(self) -> str:
        return str(self.client_address[0])

    def _send_json(self, code: int, body: Any) -> None:
        raw = json.dumps(body).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self) -> None:  # noqa: N802
        m = self.server.manifest
        if self.path == "/json/version":
            self._send_json(
                200,
                {
                    "Browser": m["host"]["product"],
                    "Protocol-Version": m["host"]["protocol_version"],
                    "webSocketDebuggerUrl": m["endpoint"]["ws_browser_url"],
                },
            )
        elif self.path == "/json/list":
            targets = []
            port = m["endpoint"]["port"]
            for t in m["identity"]["targets"]:
                targets.append(
                    {
                        "id": t["target_id"],
                        "title": t["window_title"],
                        "type": t["target_type"],
                        "webSocketDebuggerUrl": f"ws://127.0.0.1:{port}/devtools/page/{t['target_id']}",
                    }
                )
            self._send_json(200, targets)
        elif self.path == "/health":
            self._send_json(
                200,
                {
                    "application_run_id": m["identity"]["application_run_id"],
                    "worktree_id": m["identity"]["worktree_id"],
                    "worktree_root": m["identity"]["worktree_root"],
                    "pid": m["process"]["pid"],
                    "start_time_ns": m["process"]["start_time_ns"],
                    "run_token": m["process"]["run_token"],
                },
            )
        else:
            self._send_json(404, {"error": "NOT_FOUND"})


class _BoundDiscoveryServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = False

    def server_bind(self) -> None:
        # Bypass HTTPServer.server_bind's socket.getfqdn() reverse-DNS lookup,
        # which blocks ~8-10s per server on macOS CI runners without mDNS/PTR.
        import socketserver
        socketserver.TCPServer.server_bind(self)
        host, port = self.server_address[:2]
        self.server_name = str(host)
        self.server_port = int(port)

    def __init__(self, manifest: dict[str, Any]) -> None:
        self.manifest = manifest
        # Bind-first on port 0: OS assigns an unused ephemeral port atomically
        super().__init__(("127.0.0.1", 0), _DiscoveryHandler)


class ManagedDevInstance:
    """An active bound dev-session instance with verified endpoint and atomic manifest."""

    def __init__(
        self,
        namespace: RunNamespace,
        manifest: dict[str, Any],
        server: _BoundDiscoveryServer,
        thread: threading.Thread,
    ) -> None:
        self.namespace = namespace
        self.manifest = manifest
        self._server = server
        self._thread = thread
        self._stopped = False

    def resolve_source_path(self, relative_file: str) -> str:
        """Even on shared CAS cache hit, source provenance maps to this instance's worktree_root."""
        return os.path.join(self.namespace.worktree_root, relative_file)

    def stop(self) -> None:
        if self._stopped:
            return
        self._stopped = True
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=2.0)
        if self.namespace.manifest_path.exists():
            self.namespace.manifest_path.unlink()


def launch_isolated_instance(
    state_root: str | pathlib.Path,
    worktree_root: str | pathlib.Path,
    app_name: str,
    source_revision: str = "362c6ca1",
    build_identity: str | None = None,
    backend: str = "headless_cdp_harness",
    window_title: str | None = None,
) -> ManagedDevInstance:
    ns = allocate_run_namespace(state_root, worktree_root, app_name)
    pid = os.getpid()
    start_time_ns = get_process_start_time_ns(pid)
    if start_time_ns is None:
        raise RuntimeError(f"unable to determine process start time for pid {pid}")
    run_token = f"tok_{secrets.token_hex(12)}"
    bld_id = build_identity or compute_build_identity(f"{app_name}:{source_revision}".encode("utf-8"))
    target_id = f"tgt_{secrets.token_hex(6)}"
    cdp_session_id = f"cdps_{secrets.token_hex(8)}"
    assert cdp_session_id != ns.application_run_id

    manifest: dict[str, Any] = {
        "schema": "kova.ui.dev_session_manifest.v1",
        "identity": {
            "worktree_id": ns.worktree_id,
            "worktree_root": ns.worktree_root,
            "application_run_id": ns.application_run_id,
            "source_revision": source_revision,
            "build_identity": bld_id,
            "code_epoch": 1,
            "state_revision": 0,
            "frame_id": 0,
            "targets": [
                {
                    "target_id": target_id,
                    "window_title": window_title or f"{app_name} — Main",
                    "target_type": "native_window",
                    "cdp_sessions": [
                        {"cdp_session_id": cdp_session_id, "role": "controller"}
                    ],
                }
            ],
        },
        "host": {
            "product": "KovaUI/0.4.3-dev",
            "protocol_version": "1.3",
            "backend": backend,
            "capture_scope": "window",
            "graphics_session_dependency": "none" if backend == "headless_cdp_harness" else "window_server_required",
            "input_delivery_mode": "targeted_instance_hittest",
        },
        "endpoint": {
            "bind_verified": False,
            "host": "127.0.0.1",
            "port": 0,
            "http_discovery_url": "",
            "ws_browser_url": "",
        },
        "process": {
            "pid": pid,
            "start_time_ns": start_time_ns,
            "run_token": run_token,
            "profile_dir": str(ns.profile_dir),
        },
        "capabilities_ref": "kova.ui.cdp_capabilities.v1",
        "full_browser_compatible": False,
    }

    # Bind FIRST before publishing manifest
    server = _BoundDiscoveryServer(manifest)
    bound_port = int(server.server_address[1])
    manifest["endpoint"] = {
        "bind_verified": True,
        "host": "127.0.0.1",
        "port": bound_port,
        "http_discovery_url": f"http://127.0.0.1:{bound_port}",
        "ws_browser_url": f"ws://127.0.0.1:{bound_port}/devtools/browser/{ns.application_run_id}",
    }

    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
    thread.start()

    # Atomically publish manifest ONLY after listener is bound and serving
    atomic_write_json(ns.manifest_path, manifest)
    return ManagedDevInstance(namespace=ns, manifest=manifest, server=server, thread=thread)


def verify_instance_ownership(manifest: dict[str, Any], timeout_s: float = 0.5) -> str:
    """Returns 'live_owned', 'worktree_missing', 'stale_dead_pid', 'start_time_unverifiable', 'pid_reused_or_unowned', or 'endpoint_unreachable'."""
    if not isinstance(manifest, dict):
        return "worktree_missing"
    raw_ident = manifest.get("identity")
    ident = raw_ident if isinstance(raw_ident, dict) else {}
    wt_root = _require_nonempty_str(ident.get("worktree_root"))
    if not wt_root or not os.path.isdir(wt_root):
        return "worktree_missing"
    raw_proc = manifest.get("process")
    proc = raw_proc if isinstance(raw_proc, dict) else {}
    pid = _require_positive_int(proc.get("pid"))
    if pid <= 0 or not is_pid_alive(pid):
        return "stale_dead_pid"
    actual_start = get_process_start_time_ns(pid)
    if actual_start is None or actual_start <= 0:
        return "start_time_unverifiable"
    expected_start = _require_positive_int(proc.get("start_time_ns"))
    if expected_start <= 0:
        return "start_time_unverifiable"
    if abs(actual_start - expected_start) > 1_000_000_000:
        return "pid_reused_or_unowned"

    raw_ep = manifest.get("endpoint")
    ep = raw_ep if isinstance(raw_ep, dict) else {}
    health_url = _parse_loopback_http_health_url(ep.get("http_discovery_url"))
    if health_url is None:
        return "endpoint_unreachable"
    try:
        with _LOCAL_OPENER.open(health_url, timeout=timeout_s) as resp:
            if getattr(resp, "status", None) != 200:
                return "endpoint_unreachable"
            data = json.loads(resp.read().decode("utf-8"))
    except Exception:
        return "endpoint_unreachable"
    if not isinstance(data, dict):
        return "endpoint_unreachable"

    expected_token = _require_nonempty_str(proc.get("run_token"))
    expected_run_id = _require_nonempty_str(ident.get("application_run_id"))
    expected_wt_id = _require_nonempty_str(ident.get("worktree_id"))
    health_pid = _require_positive_int(data.get("pid"))
    health_start = _require_positive_int(data.get("start_time_ns"))
    health_token = _require_nonempty_str(data.get("run_token"))
    health_run_id = _require_nonempty_str(data.get("application_run_id"))
    health_wt_id = _require_nonempty_str(data.get("worktree_id"))

    if (
        not expected_token
        or not expected_run_id
        or not expected_wt_id
        or health_token != expected_token
        or health_run_id != expected_run_id
        or health_wt_id != expected_wt_id
        or health_pid != pid
        or health_start <= 0
        or abs(health_start - expected_start) > 1_000_000_000
    ):
        return "pid_reused_or_unowned"
    return "live_owned"


def safe_terminate_owned_manifest(manifest: dict[str, Any]) -> str:
    """Terminates only if ownership is strictly verified; never kills recycled PIDs."""
    status = verify_instance_ownership(manifest)
    if status != "live_owned":
        return f"refused:{status}"
    raw_proc = manifest.get("process")
    proc = raw_proc if isinstance(raw_proc, dict) else {}
    pid = _require_positive_int(proc.get("pid"))
    if pid <= 0:
        return "refused:stale_dead_pid"
    if pid == os.getpid():
        return "refused:self_process"
    os.kill(pid, signal.SIGTERM)
    return "terminated"


def discover_instances(
    state_root: str | pathlib.Path,
    worktree_root: str | pathlib.Path | None = None,
    app_name: str | None = None,
    run_id: str | None = None,
    require_unique: bool = True,
) -> list[dict[str, Any]]:
    root = pathlib.Path(state_root)
    if not root.exists():
        return []
    wt_filter = compute_worktree_id(worktree_root) if worktree_root is not None else None
    app_filter = sanitize_app_name(app_name) if app_name is not None else None
    live: list[dict[str, Any]] = []
    for manifest_file in sorted(root.glob("*/*/*/run-manifest.json")):
        try:
            m = json.loads(manifest_file.read_text(encoding="utf-8"))
        except Exception:
            continue
        if not isinstance(m, dict):
            continue
        ident = m.get("identity")
        if not isinstance(ident, dict):
            continue
        if wt_filter is not None and ident.get("worktree_id") != wt_filter:
            continue
        if app_filter is not None and manifest_file.parent.parent.name != app_filter:
            continue
        if run_id is not None and ident.get("application_run_id") != run_id:
            continue
        if verify_instance_ownership(m) == "live_owned":
            live.append(m)
    if require_unique and len(live) > 1:
        raise AmbiguousInstanceError(live)
    return live
