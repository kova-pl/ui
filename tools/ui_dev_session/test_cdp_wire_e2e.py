#!/usr/bin/env python3
"""KOV-607 Wire-Level Raw CDP WebSocket E2E Regression.

Connects real raw TCP RFC 6455 WebSocket clients to two concurrent isolated
`kova_ui_dev_host` processes and verifies:
  1. Honest `/json/version`, `/json/list`, `/json/protocol` discovery (no Chrome spoofing).
  2. Zero cross-instance leakage of `Target.targetCreated` / `targetDestroyed` / `attachedToTarget` events.
  3. Multi-observer + single-controller ownership, plus automatic controller lock release on socket disconnect.
  4. Deterministic error codes on repeated close/detach (-32002) and unimplemented browser methods (-32601).
  5. Live process restart invalidating old `sessionId`, `targetId`, and browser WebSocket URLs (-32002 / HTTP 409).
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import pathlib
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
sys.path.insert(0, str(ROOT / "contracts" / "cdp-dev-session"))
import launcher  # noqa: E402
import verify as cdp_contract_verify  # noqa: E402
from pinned_agent_client import PinnedAgentCdpClient, verify_upgrade_compatibility  # noqa: E402

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
_WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def http_json(url: str, method: str = "GET") -> tuple[int, Any]:
    req = urllib.request.Request(url, method=method)
    try:
        with _OPENER.open(req, timeout=3.0) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


class RawCdpWebSocketClient:
    """Minimal zero-dependency RFC 6455 raw CDP WebSocket client for wire-level testing."""

    def __init__(self, ws_url: str, timeout: float = 3.0) -> None:
        parsed = urllib.parse.urlparse(ws_url)
        assert parsed.scheme == "ws"
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 80
        path = parsed.path + (f"?{parsed.query}" if parsed.query else "")

        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(secrets.token_bytes(16)).decode("ascii")
        expected_accept = base64.b64encode(
            hashlib.sha1((key + _WS_GUID).encode("ascii")).digest()
        ).decode("ascii")

        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))

        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("EOF during WebSocket handshake")
            buf += chunk
        hdr_bytes, self._rx_buf = buf.split(b"\r\n\r\n", 1)
        hdr_text = hdr_bytes.decode("latin1")
        status_line = hdr_text.splitlines()[0]
        if " 101 " not in status_line:
            self.sock.close()
            raise ConnectionError(f"WS upgrade rejected: {status_line}")
        assert f"Sec-WebSocket-Accept: {expected_accept}" in hdr_text
        self.events: list[dict[str, Any]] = []
        self._next_id = 1

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        mask = secrets.token_bytes(4)
        header = bytearray([0x80 | (opcode & 0x0F)])
        n = len(payload)
        if n <= 125:
            header.append(0x80 | n)
        elif n <= 65535:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", n))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", n))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def _recv_frame(self) -> tuple[int, bytes]:
        while True:
            if len(self._rx_buf) >= 2:
                b0, b1 = self._rx_buf[0], self._rx_buf[1]
                opcode = b0 & 0x0F
                masked = (b1 & 0x80) != 0
                assert not masked, "RFC 6455 server frames MUST NOT be masked"
                length = b1 & 0x7F
                pos = 2
                if length == 126:
                    if len(self._rx_buf) >= 4:
                        length = struct.unpack("!H", self._rx_buf[2:4])[0]
                        pos = 4
                    else:
                        pos = -1
                elif length == 127:
                    if len(self._rx_buf) >= 10:
                        length = struct.unpack("!Q", self._rx_buf[2:10])[0]
                        pos = 10
                    else:
                        pos = -1
                if pos != -1 and len(self._rx_buf) >= pos + length:
                    payload = self._rx_buf[pos : pos + length]
                    self._rx_buf = self._rx_buf[pos + length :]
                    return opcode, payload
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("WebSocket closed by peer")
            self._rx_buf += chunk

    def call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        session_id: str | None = None,
    ) -> dict[str, Any]:
        msg_id = self._next_id
        self._next_id += 1
        req: dict[str, Any] = {"id": msg_id, "method": method}
        if params is not None:
            req["params"] = params
        if session_id is not None:
            req["sessionId"] = session_id
        self._send_frame(0x1, json.dumps(req).encode("utf-8"))

        while True:
            opcode, raw = self._recv_frame()
            if opcode == 0x9:
                self._send_frame(0xA, raw)
                continue
            if opcode == 0x8:
                raise EOFError("WebSocket closed while awaiting RPC reply")
            assert opcode == 0x1
            msg = json.loads(raw.decode("utf-8"))
            if msg.get("id") == msg_id:
                return msg
            if "method" in msg:
                self.events.append(msg)

    def drain_events(self, wait_s: float = 0.08) -> list[dict[str, Any]]:
        self.sock.settimeout(wait_s)
        try:
            while True:
                opcode, raw = self._recv_frame()
                if opcode == 0x1:
                    msg = json.loads(raw.decode("utf-8"))
                    if "method" in msg:
                        self.events.append(msg)
                elif opcode == 0x8:
                    break
        except (socket.timeout, TimeoutError, EOFError):
            pass
        finally:
            self.sock.settimeout(3.0)
        return list(self.events)

    def close(self) -> None:
        try:
            self._send_frame(0x8, b"")
        except Exception:
            pass
        self.sock.close()


def wait_for_manifest(path: pathlib.Path, timeout_s: float = 5.0) -> dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                pass
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for manifest {path}")


def spawn_host(
    host_bin: str,
    state_root: pathlib.Path,
    wt_root: pathlib.Path,
    run_id: str,
    res_text: str,
) -> tuple[subprocess.Popen, launcher.RunNamespace, dict[str, Any]]:
    wt_root.mkdir(parents=True, exist_ok=True)
    res_file = wt_root / "asset.txt"
    res_file.write_text(res_text + "\n", encoding="utf-8")
    ns = launcher.allocate_run_namespace(state_root, wt_root, "CdpWireApp", run_id=run_id)
    bld = launcher.compute_build_identity(res_file.read_bytes())
    proc = subprocess.Popen(
        [
            host_bin,
            "--worktree-id",
            ns.worktree_id,
            "--worktree-root",
            ns.worktree_root,
            "--app-name",
            "CdpWireApp",
            "--run-id",
            ns.application_run_id,
            "--source-revision",
            "b64dde1",
            "--build-identity",
            bld,
            "--resource-file",
            str(res_file),
            "--profile-dir",
            str(ns.profile_dir),
            "--manifest-path",
            str(ns.manifest_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return proc, ns, wait_for_manifest(ns.manifest_path)


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_cdp_wire_e2e.py <path-to-kova_ui_dev_host>", file=sys.stderr)
        return 2
    host_bin = sys.argv[1]
    procs: list[subprocess.Popen] = []
    clients: list[RawCdpWebSocketClient] = []

    try:
        with tempfile.TemporaryDirectory(prefix="kova-kov607-wire-") as td:
            root = pathlib.Path(td)
            state_root = root / "state"
            proc_a, ns_a, man_a = spawn_host(
                host_bin, state_root, root / "wt_a", "run_wire_alpha_01", "WIRE_ALPHA"
            )
            procs.append(proc_a)
            proc_b, ns_b, man_b = spawn_host(
                host_bin, state_root, root / "wt_b", "run_wire_beta_01", "WIRE_BETA"
            )
            procs.append(proc_b)

            url_a = man_a["endpoint"]["http_discovery_url"]
            url_b = man_b["endpoint"]["http_discovery_url"]

            # 1. HTTP Discovery: /json/version, /json/list, /json/protocol
            code, ver_a = http_json(f"{url_a}/json/version")
            assert code == 200 and ver_a["Browser"].startswith("KovaUI/")
            assert "Chrome" not in ver_a["Browser"]
            code, list_a = http_json(f"{url_a}/json/list")
            assert code == 200 and len(list_a) == 1
            main_a_tid = list_a[0]["id"]

            code, list_b = http_json(f"{url_b}/json/list")
            assert code == 200 and len(list_b) == 1
            main_b_tid = list_b[0]["id"]

            # Cross-instance WebSocket connection with wrong run_id MUST be rejected (HTTP 409).
            port_a = man_a["endpoint"]["port"]
            try:
                RawCdpWebSocketClient(f"ws://127.0.0.1:{port_a}/devtools/browser/run_wire_beta_01")
                raise AssertionError("expected wrong run_id WS upgrade to fail")
            except ConnectionError:
                pass

            # 2. Connect controller + observer to Alpha, and observer to Beta.
            ws_a_ctrl = RawCdpWebSocketClient(ver_a["webSocketDebuggerUrl"])
            clients.append(ws_a_ctrl)
            ws_a_obs = RawCdpWebSocketClient(ver_a["webSocketDebuggerUrl"])
            clients.append(ws_a_obs)

            _, ver_b = http_json(f"{url_b}/json/version")
            ws_b_obs = RawCdpWebSocketClient(ver_b["webSocketDebuggerUrl"])
            clients.append(ws_b_obs)

            for c in (ws_a_ctrl, ws_a_obs, ws_b_obs):
                r = c.call("Target.setDiscoverTargets", {"discover": True})
                assert "result" in r

            assert any(
                ev["method"] == "Target.targetCreated"
                and ev["params"]["targetInfo"]["targetId"] == main_a_tid
                for ev in ws_a_ctrl.events
            )
            assert all(
                ev["params"]["targetInfo"]["targetId"] != main_a_tid
                for ev in ws_b_obs.events
                if ev["method"] == "Target.targetCreated"
            )

            # 3. Attach controller & observer on Alpha; verify multi-window events do NOT leak to Beta.
            att1 = ws_a_ctrl.call("Target.attachToTarget", {"targetId": main_a_tid})
            sid_ctrl = att1["result"]["sessionId"]
            assert sid_ctrl != "run_wire_alpha_01"

            dup = ws_a_obs.call(
                "Target.attachToTarget", {"targetId": main_a_tid, "role": "controller"}
            )
            assert dup["error"]["code"] == -32001

            att2 = ws_a_obs.call(
                "Target.attachToTarget", {"targetId": main_a_tid, "role": "observer"}
            )
            sid_obs = att2["result"]["sessionId"]

            # Create popup on Alpha -> ws_a_obs sees Target.targetCreated, ws_b_obs sees NOTHING!
            before_b = len(ws_b_obs.events)
            created = ws_a_ctrl.call(
                "Target.createTarget", {"title": "Alpha Popup", "type": "native_popup"}
            )
            popup_tid = created["result"]["targetId"]
            ws_a_obs.drain_events()
            ws_b_obs.drain_events()
            assert any(
                ev["method"] == "Target.targetCreated"
                and ev["params"]["targetInfo"]["targetId"] == popup_tid
                for ev in ws_a_obs.events
            )
            assert len(ws_b_obs.events) == before_b, "cross-instance event leak detected!"

            # 4. Observer read-only enforcement, unknown method (-32601), repeated close (-32002), disconnect takeover.
            ro_err = ws_a_obs.call(
                "KovaDev.dispatch", {"action": "button.click"}, session_id=sid_obs
            )
            assert ro_err["error"]["code"] == -32001

            ok_click = ws_a_ctrl.call(
                "KovaDev.dispatch", {"action": "button.click"}, session_id=sid_ctrl
            )
            assert ok_click["result"]["actionSequence"] == 1

            unk = ws_a_ctrl.call("Runtime.evaluate", {"expression": "window"}, session_id=sid_ctrl)
            assert unk["error"]["code"] == -32601

            assert ws_a_ctrl.call("Target.closeTarget", {"targetId": popup_tid})["result"]["success"]
            dup_close = ws_a_ctrl.call("Target.closeTarget", {"targetId": popup_tid})
            assert dup_close["error"]["code"] == -32002

            # Disconnect ws_a_ctrl abruptly -> ws_a_obs can now claim controller!
            ws_a_ctrl.sock.close()
            time.sleep(0.1)
            takeover = ws_a_obs.call(
                "Target.attachToTarget", {"targetId": main_a_tid, "role": "controller"}
            )
            sid_new_ctrl = takeover["result"]["sessionId"]

            # 5. Restart Alpha -> old session & target rejected (-32002), ws_a_obs receives destroyed + new created!
            code, rres = http_json(f"{url_a}/restart?run_id=run_wire_alpha_02", method="POST")
            assert code == 200 and rres["ok"] is True
            ws_a_obs.drain_events(0.15)
            assert any(
                ev["method"] == "Target.targetDestroyed"
                and ev["params"]["targetId"] == main_a_tid
                for ev in ws_a_obs.events
            )

            stale_dispatch = ws_a_obs.call(
                "KovaDev.dispatch", {"action": "button.click"}, session_id=sid_new_ctrl
            )
            assert stale_dispatch["error"]["code"] == -32002
            stale_attach = ws_a_obs.call("Target.attachToTarget", {"targetId": main_a_tid})
            assert stale_attach["error"]["code"] == -32002

            # Reconnect fresh client to new run_id and verify clean operation.
            ws_a_gen2 = RawCdpWebSocketClient(
                f"ws://127.0.0.1:{port_a}/devtools/browser/run_wire_alpha_02"
            )
            clients.append(ws_a_gen2)
            tlist2 = ws_a_gen2.call("Target.getTargets")["result"]["targetInfos"]
            assert len(tlist2) == 1 and tlist2[0]["targetId"] != main_a_tid
            gen2_tid = tlist2[0]["targetId"]
            sid_gen2 = ws_a_gen2.call(
                "Target.attachToTarget", {"targetId": gen2_tid, "role": "controller"}
            )["result"]["sessionId"]
            dom_doc = ws_a_gen2.call("DOM.getDocument", {}, session_id=sid_gen2)
            assert dom_doc["result"]["root"]["nodeName"] == "#document"
            ws_a_gen2.call(
                "Input.dispatchMouseEvent",
                {"type": "mousePressed", "x": 50, "y": 44, "button": "left"},
                session_id=sid_gen2,
            )
            ws_a_gen2.call(
                "Input.dispatchMouseEvent",
                {"type": "mouseReleased", "x": 50, "y": 44, "button": "left"},
                session_id=sid_gen2,
            )
            in_rec = ws_a_gen2.call("KovaDev.getLastInputReceipt", {}, session_id=sid_gen2)["result"]
            assert in_rec["outcomes"]["action_delivered"] == "dispatched"
            assert in_rec["outcomes"]["business_outcome"] == "not_checked"
            _, snap2 = http_json(f"{url_a}/snapshot?target_id={gen2_tid}")
            assert snap2["button_clicks"] == 1
            shot_res = ws_a_gen2.call("Page.captureScreenshot", {}, session_id=sid_gen2)["result"]
            assert list(shot_res.keys()) == ["data"]
            png_raw = base64.b64decode(shot_res["data"])
            assert png_raw[:8] == b"\x89PNG\r\n\x1a\n"
            cap_rec = ws_a_gen2.call("KovaDev.getLastCaptureReceipt", {}, session_id=sid_gen2)["result"]
            assert cap_rec["application_run_id"] == "run_wire_alpha_02"
            assert len(cap_rec["content_sha256"]) == 64
            ws_a_gen2.events.clear()
            ws_a_gen2.call("Page.startScreencast", {"format": "png", "maxUnackedFrames": 1}, session_id=sid_gen2)
            ws_a_gen2.drain_events(0.1)
            sc_frames = [e for e in ws_a_gen2.events if e.get("method") == "Page.screencastFrame"]
            assert len(sc_frames) == 1
            fseq_init = sc_frames[0]["params"]["sessionId"]
            ws_a_gen2.call("Page.screencastFrameAck", {"sessionId": fseq_init}, session_id=sid_gen2)
            ws_a_gen2.call("Page.stopScreencast", {}, session_id=sid_gen2)
            pinned = PinnedAgentCdpClient(url_a, ws_a_gen2, sid_gen2)
            ok_compat, compat_issues = verify_upgrade_compatibility(pinned.fetch_protocol_manifest())
            assert ok_compat, f"upgrade compatibility check failed: {compat_issues}"
            pinned.enable_standard_domains()
            btns = pinned.locate_widgets(role="button")
            assert len(btns) == 1
            bprops = pinned.inspect_widget_properties(btns[0])
            assert bprops["instanceId"] == "inst_btn_increment"
            pinned.click_widget(btns[0])
            _, snap_after_pinned = http_json(f"{url_a}/snapshot?target_id={gen2_tid}")
            assert snap_after_pinned["button_clicks"] == 2
            ws_a_gen2.call(
                "KovaDev.publishBuildBatch",
                {
                    "sourceRevision": "a0b1c2d3",
                    "buildIdentity": "bld_a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d3",
                    "isCheckpoint": True,
                },
                session_id=sid_gen2,
            )
            barrier_res = ws_a_gen2.call(
                "KovaDev.waitForFrameBarrier",
                {
                    "mode": "exact_build",
                    "buildIdentity": "bld_a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d3",
                },
                session_id=sid_gen2,
            )["result"]
            assert barrier_res["status"] == "ready"
            obs_schema = json.loads(
                (ROOT / "contracts" / "cdp-dev-session" / "schemas" / "observation-envelope.v1.schema.json").read_text()
            )
            env = barrier_res["envelope"]
            assert cdp_contract_verify.validate_observation(env) == []
            assert set(env.keys()) == set(obs_schema["required"])
            assert env["schema"] == "kova.ui.observation_envelope.v1"

            for c in clients:
                try:
                    c.close()
                except Exception:
                    pass
            clients.clear()

            for url, p in ((url_a, proc_a), (url_b, proc_b)):
                code, _ = http_json(f"{url}/shutdown", method="POST")
                assert code == 200
                assert p.wait(timeout=3.0) == 0

        print("kova_cdp_wire_e2e_tests: all wire-level WebSocket & Target routing checks passed")
        return 0
    finally:
        for c in clients:
            try:
                c.close()
            except Exception:
                pass
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=2.0)


if __name__ == "__main__":
    raise SystemExit(main())
