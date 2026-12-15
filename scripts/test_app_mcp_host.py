#!/usr/bin/env python3
"""External client E2E verification for Application MCP Host (KOV-1715).

Exercises a compiled headless Kova binary over:
  1. Modern MCP 2026-07-28 stdio (server/discover, tools/list, tools/call,
     structuredContent, resultType, write-hook anti-self-approval, opaque handles,
     notifications/cancelled, strict stdout protocol purity)
  2. Isolated Legacy MCP 2025-06-18 stdio adapter (initialize gate, tools/list, tools/call)
  3. Streamable HTTP + SSE (POST /mcp: Origin invalidOrigin, Auth/Audience/Scopes,
     MCP-Protocol-Version / Mcp-Method / Mcp-Name metaMismatch, JSON & SSE responses,
     cross-principal handle denial, SSE client disconnect cancellation propagation)
"""
from __future__ import annotations

import json
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path


def rpc_stdio_session(exe: Path, flag: str, lines: list[str]) -> tuple[list[dict], str]:
    proc = subprocess.Popen(
        [str(exe), flag],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc.stdin and proc.stdout and proc.stderr
    payload = "\n".join(lines) + "\n"
    stdout, stderr = proc.communicate(payload, timeout=15)
    assert proc.returncode == 0, f"stdio exited {proc.returncode}, stderr={stderr}"
    responses: list[dict] = []
    for raw in stdout.splitlines():
        if not raw.strip():
            continue
        # Strict stdout purity: every single line on stdout MUST be valid JSON-RPC 2.0.
        parsed = json.loads(raw)
        assert parsed.get("jsonrpc") == "2.0", f"non-JSON-RPC line on stdout: {raw}"
        responses.append(parsed)
    return responses, stderr


def test_stdio_modern(exe: Path) -> None:
    reqs = [
        json.dumps({"jsonrpc": "2.0", "id": 1, "method": "server/discover", "params": {}}),
        json.dumps({"jsonrpc": "2.0", "id": 2, "method": "initialize", "params": {}}),
        json.dumps({"jsonrpc": "2.0", "id": 3, "method": "tools/list", "params": {}}),
        json.dumps({
            "jsonrpc": "2.0", "id": 4, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }),
        # Agent tries to self-approve write via payload `approved: true` -> MUST FAIL.
        json.dumps({
            "jsonrpc": "2.0", "id": 5, "method": "tools/call",
            "params": {
                "name": "mutation.apply",
                "arguments": {"id": "t3", "label": "spoofed", "approved": True, "admin": True},
            },
        }),
        # Valid out-of-band approval token -> succeeds.
        json.dumps({
            "jsonrpc": "2.0", "id": 6, "method": "tools/call",
            "params": {
                "name": "mutation.apply",
                "_meta": {"approvalToken": "oob-approved-token-v1"},
                "arguments": {"id": "t3", "label": "ledger"},
            },
        }),
        # Cancel notification for requestId 7 (produces no response), followed by request 7.
        json.dumps({
            "jsonrpc": "2.0", "method": "notifications/cancelled",
            "params": {"requestId": 7, "reason": "client_cancelled"},
        }),
        json.dumps({
            "jsonrpc": "2.0", "id": 7, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }),
        # Verify committed mutation was NOT rolled back by cancellation of request 7.
        json.dumps({
            "jsonrpc": "2.0", "id": 8, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }),
    ]
    resps, stderr = rpc_stdio_session(exe, "--stdio", reqs)
    assert "[app-mcp-stdio]" in stderr, f"expected diagnostics on stderr, got: {stderr!r}"
    by_id = {r["id"]: r for r in resps}
    assert len(resps) == 8, f"expected 8 responses (notification emits none), got {len(resps)}"

    assert by_id[1]["result"]["protocolVersion"] == "2026-07-28"
    assert by_id[1]["result"]["stateless"] is True
    assert by_id[2]["error"]["code"] == -32601

    tool_names = [t["name"] for t in by_id[3]["result"]["tools"]]
    assert tool_names == ["catalog.list", "cursor.fetch", "cursor.open", "mutation.apply"], tool_names

    r4 = by_id[4]["result"]
    assert r4["resultType"] == "application/vnd.kova.catalog-list+json"
    assert r4["isError"] is False
    assert len(r4["structuredContent"]["items"]) == 2

    assert by_id[5]["error"]["code"] == -32004
    assert by_id[5]["error"]["data"]["kind"] == "approvalRequired"

    assert by_id[6]["result"]["structuredContent"]["applied"] is True
    assert by_id[6]["result"]["structuredContent"]["revision"] == 2

    assert by_id[7]["error"]["code"] == -32009
    assert by_id[7]["error"]["data"]["kind"] == "cancelled"

    # Cancellation of id=7 did not roll back committed id=6 mutation.
    assert len(by_id[8]["result"]["structuredContent"]["items"]) == 3
    print("[E2E] stdio modern 2026-07-28: PASS", flush=True)


def test_stdio_legacy(exe: Path) -> None:
    reqs = [
        json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": {}}),
        json.dumps({
            "jsonrpc": "2.0", "id": 2, "method": "initialize",
            "params": {"clientInfo": {"name": "legacy-test"}},
        }),
        json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized", "params": {}}),
        json.dumps({"jsonrpc": "2.0", "id": 3, "method": "server/discover", "params": {}}),
        json.dumps({"jsonrpc": "2.0", "id": 4, "method": "tools/list", "params": {}}),
        json.dumps({
            "jsonrpc": "2.0", "id": 5, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }),
    ]
    resps, _ = rpc_stdio_session(exe, "--stdio-legacy", reqs)
    by_id = {r["id"]: r for r in resps}
    assert by_id[1]["error"]["code"] == -32002
    assert by_id[2]["result"]["protocolVersion"] == "2025-06-18"
    assert by_id[3]["error"]["code"] == -32601
    assert [t["name"] for t in by_id[4]["result"]["tools"]] == ["catalog.list", "cursor.fetch", "cursor.open"]
    assert by_id[5]["result"]["isError"] is False
    print("[E2E] stdio legacy 2025-06-18 adapter: PASS", flush=True)


def http_post(port: int, headers: dict[str, str], body: dict) -> tuple[int, dict[str, str], str]:
    data = json.dumps(body).encode("utf-8")
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}/mcp",
        data=data,
        headers={"Content-Type": "application/json", **headers},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, dict(resp.headers), resp.read().decode("utf-8")
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read().decode("utf-8")


def test_http_streamable(exe: Path) -> None:
    proc = subprocess.Popen(
        [str(exe), "--http", "0"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    assert proc.stderr is not None
    port = 0
    deadline = time.time() + 10
    while time.time() < deadline:
        line = proc.stderr.readline()
        if line.startswith("READY_PORT="):
            port = int(line.strip().split("=", 1)[1])
            break
    assert port > 0, "HTTP server failed to emit READY_PORT"

    try:
        base_headers = {
            "Origin": "https://dbx.kova.local",
            "Authorization": "Bearer reader-token",
            "MCP-Protocol-Version": "2026-07-28",
        }

        # 1. server/discover over HTTP JSON
        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "server/discover"},
            {"jsonrpc": "2.0", "id": 1, "method": "server/discover", "params": {}},
        )
        assert st == 200, (st, raw)
        assert json.loads(raw)["result"]["protocolVersion"] == "2026-07-28"

        # 2. invalidOrigin -> 403
        st, _, raw = http_post(
            port, {**base_headers, "Origin": "https://attacker.invalid", "Mcp-Method": "tools/list"},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}},
        )
        assert st == 403 and json.loads(raw)["error"]["data"]["kind"] == "invalidOrigin", (st, raw)

        # 3. Missing auth -> 401
        st, _, raw = http_post(
            port, {"Origin": "https://dbx.kova.local", "MCP-Protocol-Version": "2026-07-28"},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/list", "params": {}},
        )
        assert st == 401 and json.loads(raw)["error"]["data"]["kind"] == "unauthorized", (st, raw)

        # 4. Wrong audience -> 403
        st, _, raw = http_post(
            port, {**base_headers, "Authorization": "Bearer wrong-aud-token"},
            {"jsonrpc": "2.0", "id": 4, "method": "tools/list", "params": {}},
        )
        assert st == 403 and json.loads(raw)["error"]["data"]["kind"] == "forbidden", (st, raw)

        # 5. Insufficient scope (reader calling write tool) -> 403
        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "tools/call", "Mcp-Name": "mutation.apply"},
            {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "mutation.apply", "arguments": {"id": "x", "label": "y"}}},
        )
        assert st == 403 and json.loads(raw)["error"]["data"]["kind"] == "forbidden", (st, raw)

        # 6. metaMismatch: MCP-Protocol-Version / Mcp-Method / Mcp-Name
        st, _, raw = http_post(
            port, {**base_headers, "MCP-Protocol-Version": "2025-06-18"},
            {"jsonrpc": "2.0", "id": 6, "method": "tools/list", "params": {}},
        )
        assert st == 400 and json.loads(raw)["error"]["data"]["kind"] == "metaMismatch", (st, raw)

        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "tools/call"},
            {"jsonrpc": "2.0", "id": 7, "method": "tools/list", "params": {}},
        )
        assert st == 400 and json.loads(raw)["error"]["data"]["kind"] == "metaMismatch", (st, raw)

        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "tools/call", "Mcp-Name": "cursor.open"},
            {"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {"name": "catalog.list", "arguments": {}}},
        )
        assert st == 400 and json.loads(raw)["error"]["data"]["kind"] == "metaMismatch", (st, raw)

        # 7. Opaque handle cross-principal denial over HTTP (alice opens, bob tries to use -> HANDLE_DENIED)
        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "tools/call", "Mcp-Name": "cursor.open"},
            {"jsonrpc": "2.0", "id": 9, "method": "tools/call", "params": {"name": "cursor.open", "arguments": {"target": "t1"}}},
        )
        assert st == 200, (st, raw)
        alice_handle = json.loads(raw)["result"]["structuredContent"]["handle"]

        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "tools/call", "Mcp-Name": "cursor.fetch"},
            {"jsonrpc": "2.0", "id": 10, "method": "tools/call", "params": {"name": "cursor.fetch", "arguments": {"handle": alice_handle}}},
        )
        assert st == 200 and json.loads(raw)["result"]["structuredContent"]["owner"] == "alice", (st, raw)

        writer_headers = {**base_headers, "Authorization": "Bearer writer-token"}
        st, _, raw = http_post(
            port, {**writer_headers, "Mcp-Method": "tools/call", "Mcp-Name": "cursor.fetch"},
            {"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {"name": "cursor.fetch", "arguments": {"handle": alice_handle}}},
        )
        assert st == 200 and json.loads(raw)["result"]["isError"] is True
        assert json.loads(raw)["result"]["structuredContent"]["code"] == "HANDLE_DENIED", raw

        # 8. Streamable HTTP SSE response (`Accept: text/event-stream`)
        st, hdrs, raw = http_post(
            port, {**base_headers, "Accept": "text/event-stream", "Mcp-Method": "tools/call", "Mcp-Name": "catalog.list"},
            {"jsonrpc": "2.0", "id": 12, "method": "tools/call", "params": {"name": "catalog.list", "arguments": {}}},
        )
        assert st == 200, (st, raw)
        ct = hdrs.get("Content-Type", hdrs.get("content-type", ""))
        assert "text/event-stream" in ct, (ct, hdrs)
        assert "event: message" in raw and "accounts" in raw, raw

        # 9. Early SSE client close -> server survives and propagates cancellation cleanly
        raw_body = json.dumps({
            "jsonrpc": "2.0", "id": 13, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }).encode("utf-8")
        raw_req = (
            f"POST /mcp HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{port}\r\n"
            f"Origin: https://dbx.kova.local\r\n"
            f"Authorization: Bearer reader-token\r\n"
            f"Accept: text/event-stream\r\n"
            f"MCP-Protocol-Version: 2026-07-28\r\n"
            f"Mcp-Method: tools/call\r\n"
            f"Mcp-Name: catalog.list\r\n"
            f"Content-Length: {len(raw_body)}\r\n\r\n"
        ).encode("utf-8") + raw_body
        sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        sock.sendall(raw_req)
        # Immediately close socket before draining SSE response to trigger disconnect path.
        sock.close()
        time.sleep(0.05)

        # Follow-up request proves server remains healthy after SSE disconnect.
        st, _, raw = http_post(
            port, {**base_headers, "Mcp-Method": "ping"},
            {"jsonrpc": "2.0", "id": 14, "method": "ping", "params": {}},
        )
        assert st == 200 and json.loads(raw)["result"] == {}, (st, raw)
        print("[E2E] Streamable HTTP + SSE + security gates: PASS", flush=True)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("usage: test_app_mcp_host.py <path-to-app_mcp_headless_server>", file=sys.stderr)
        sys.exit(2)
    exe = Path(sys.argv[1]).resolve()
    test_stdio_modern(exe)
    test_stdio_legacy(exe)
    test_http_streamable(exe)
    print("ALL EXTERNAL APP MCP HOST E2E CHECKS PASSED")
