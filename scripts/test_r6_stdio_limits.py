#!/usr/bin/env python3
"""External E2E verification for R6-03a & R6-03b stdio limits.

Exercises the compiled `app_mcp_headless_server` binary in both:
  - `--stdio` (Modern MCP 2026-07-28)
  - `--stdio-legacy` (Isolated Legacy MCP 2025-06-18 adapter)

Verifies:
  1. Exact-limit and over-limit input frames (LF and CRLF boundaries).
  2. Oversized LF/CRLF frames and CR floods exit non-zero without executing trailing frames.
  3. Invalid UTF-8 frames (LF, CRLF, and EOF-terminated) return JSON-RPC -32700 Parse error
     with `"id": null` while preserving stream framing for valid frames.
  4. Blank lines, CRLF, LF, multi-line streams, and EOF without trailing newline.
  5. Pending cancellation count cap (1024), deduplication, and FIFO eviction.
  6. Pending cancellation cumulative byte cap (256 KiB) and oversized rejection.
  7. Strict stdout JSON-RPC 2.0 purity and stderr-only diagnostics.
"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

MAX_STDIO_LINE_BYTES = 4 * 1024 * 1024
MAX_PENDING_CANCELS = 1024
MAX_PENDING_CANCEL_BYTES = 256 * 1024


def run_raw_stdio(
    exe: Path,
    flag: str,
    payload: bytes,
    timeout: int = 30,
    expect_nonzero: bool = False,
) -> tuple[int, list[dict], str]:
    proc = subprocess.Popen(
        [str(exe), flag],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout and proc.stderr
    stdout_bytes, stderr_bytes = proc.communicate(payload, timeout=timeout)
    stderr = stderr_bytes.decode("utf-8", errors="replace")
    if expect_nonzero:
        assert proc.returncode != 0, f"{flag} unexpectedly exited 0, stderr={stderr!r}"
    else:
        assert proc.returncode == 0, f"{flag} exited {proc.returncode}, stderr={stderr!r}"
    stdout = stdout_bytes.decode("utf-8")
    responses: list[dict] = []
    for raw in stdout.splitlines():
        if not raw.strip():
            continue
        parsed = json.loads(raw)
        assert parsed.get("jsonrpc") == "2.0", f"non-JSON-RPC line on stdout: {raw!r}"
        responses.append(parsed)
    return proc.returncode, responses, stderr


def pad_json_frame(obj: dict, total_frame_bytes: int, terminator: bytes) -> bytes:
    base = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    pad_len = total_frame_bytes - len(base) - len(terminator)
    assert pad_len >= 0, f"base frame ({len(base)}+{len(terminator)}) exceeds {total_frame_bytes}"
    return base + (b" " * pad_len) + terminator


def assert_parse_error_null_id(resp: dict) -> None:
    assert resp.get("jsonrpc") == "2.0", resp
    assert resp.get("id") is None, f"expected null id on parse error, got {resp!r}"
    err = resp.get("error")
    assert isinstance(err, dict), resp
    assert err.get("code") == -32700, f"expected -32700 Parse error, got {resp!r}"
    data = err.get("data")
    assert isinstance(data, dict) and data.get("kind") == "parseError", resp


def test_frame_boundaries_for_mode(exe: Path, flag: str) -> None:
    # 1. Exact limit with LF and CRLF both succeed.
    lf_exact = pad_json_frame({"jsonrpc": "2.0", "id": 1, "method": "ping", "params": {}}, MAX_STDIO_LINE_BYTES, b"\n")
    crlf_exact = pad_json_frame({"jsonrpc": "2.0", "id": 2, "method": "ping", "params": {}}, MAX_STDIO_LINE_BYTES, b"\r\n")
    assert len(lf_exact) == MAX_STDIO_LINE_BYTES
    assert len(crlf_exact) == MAX_STDIO_LINE_BYTES

    _, resps, stderr = run_raw_stdio(exe, flag, lf_exact + crlf_exact)
    by_id = {r["id"]: r for r in resps}
    assert len(resps) == 2 and by_id[1]["result"] == {} and by_id[2]["result"] == {}, (resps, stderr)
    assert "line exceeds maximum length" not in stderr, stderr

    # 2. 1 byte over limit with LF exits non-zero; trailing request is not executed; stdout stays pure.
    lf_over = pad_json_frame({"jsonrpc": "2.0", "id": 3, "method": "ping", "params": {}}, MAX_STDIO_LINE_BYTES + 1, b"\n")
    tail = json.dumps({"jsonrpc": "2.0", "id": 4, "method": "ping", "params": {}}).encode("utf-8") + b"\n"
    rc, resps, stderr = run_raw_stdio(exe, flag, lf_over + tail, expect_nonzero=True)
    assert rc != 0, f"expected non-zero exit for oversized LF frame, got {rc}"
    assert resps == [], f"expected no responses after oversized LF frame, got {resps}"
    assert "line exceeds maximum length" in stderr, stderr

    # 3. 1 byte over limit with CRLF exits non-zero; trailing request is not executed.
    crlf_over = pad_json_frame({"jsonrpc": "2.0", "id": 5, "method": "ping", "params": {}}, MAX_STDIO_LINE_BYTES + 1, b"\r\n")
    rc, resps, stderr = run_raw_stdio(exe, flag, crlf_over + tail, expect_nonzero=True)
    assert rc != 0, f"expected non-zero exit for oversized CRLF frame, got {rc}"
    assert resps == [], f"expected no responses after oversized CRLF frame, got {resps}"
    assert "line exceeds maximum length" in stderr, stderr

    # 4. Valid frame before oversized frame still responds, while oversized + trailing frame do not execute.
    head = json.dumps({"jsonrpc": "2.0", "id": 6, "method": "ping", "params": {}}).encode("utf-8") + b"\n"
    rc, resps, stderr = run_raw_stdio(exe, flag, head + lf_over + tail, expect_nonzero=True)
    assert rc != 0, f"expected non-zero exit when oversized frame follows valid frame, got {rc}"
    assert len(resps) == 1 and resps[0]["id"] == 6 and resps[0]["result"] == {}, (resps, stderr)
    assert "line exceeds maximum length" in stderr, stderr

    # 5. CR flood cannot bypass MAX_STDIO_LINE_BYTES and exits non-zero without executing tail.
    cr_flood = (b"\r" * (MAX_STDIO_LINE_BYTES + 64)) + tail
    rc, resps, stderr = run_raw_stdio(exe, flag, cr_flood, expect_nonzero=True)
    assert rc != 0, f"expected non-zero exit for CR flood, got {rc}"
    assert resps == [], f"expected no responses after CR flood, got {resps}"
    assert "line exceeds maximum length" in stderr, stderr

    # 6. Multi-line input with CRLF, blank LF, blank CRLF, LF, and EOF without trailing newline.
    multiline = (
        json.dumps({"jsonrpc": "2.0", "id": 10, "method": "ping", "params": {}}).encode("utf-8") + b"\r\n"
        + b"\n"
        + b"\r\n"
        + json.dumps({"jsonrpc": "2.0", "id": 11, "method": "ping", "params": {}}).encode("utf-8") + b"\n"
        + json.dumps({"jsonrpc": "2.0", "id": 12, "method": "ping", "params": {}}).encode("utf-8")
    )
    _, resps, stderr = run_raw_stdio(exe, flag, multiline)
    by_id = {r["id"]: r for r in resps}
    assert sorted(by_id.keys()) == [10, 11, 12], (resps, stderr)
    for req_id in (10, 11, 12):
        assert by_id[req_id]["result"] == {}, by_id[req_id]

    # 7. Invalid UTF-8 frames (LF, CRLF, and EOF-terminated) yield -32700 Parse error with id=null
    #    and do not corrupt surrounding valid JSON-RPC frames.
    invalid_utf8_stream = (
        json.dumps({"jsonrpc": "2.0", "id": 20, "method": "ping", "params": {}}).encode("utf-8") + b"\n"
        + b"\xff\xfeinvalid\n"
        + json.dumps({"jsonrpc": "2.0", "id": 21, "method": "ping", "params": {}}).encode("utf-8") + b"\r\n"
        + b'{"jsonrpc":"2.0","id":22,"method":"\xc3\x28"}\r\n'
        + b"\x80\x81"
    )
    _, resps, stderr = run_raw_stdio(exe, flag, invalid_utf8_stream)
    assert len(resps) == 5, (resps, stderr)
    assert resps[0]["id"] == 20 and resps[0]["result"] == {}, resps[0]
    assert_parse_error_null_id(resps[1])
    assert resps[2]["id"] == 21 and resps[2]["result"] == {}, resps[2]
    assert_parse_error_null_id(resps[3])
    assert_parse_error_null_id(resps[4])
    assert "invalid UTF-8" in stderr, stderr


def test_cancel_limits_for_mode(exe: Path, flag: str, is_legacy: bool) -> None:
    lines: list[bytes] = []
    if is_legacy:
        lines.append(json.dumps({
            "jsonrpc": "2.0", "id": 9000, "method": "initialize",
            "params": {"clientInfo": {"name": "r6-stdio-limits"}},
        }).encode("utf-8"))

    # 1. Duplicate requestId=1 deduplicates, then 2..1025 fills 1024 cap and evicts requestId=1.
    lines.append(json.dumps({
        "jsonrpc": "2.0", "method": "notifications/cancelled",
        "params": {"requestId": 1, "reason": "first"},
    }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "method": "notifications/cancelled",
        "params": {"requestId": 1, "reason": "dup"},
    }).encode("utf-8"))
    for req_id in range(2, MAX_PENDING_CANCELS + 2):
        lines.append(json.dumps({
            "jsonrpc": "2.0", "method": "notifications/cancelled",
            "params": {"requestId": req_id, "reason": "c"},
        }).encode("utf-8"))

    # id=1 was evicted -> succeeds; id=2 and id=1025 remain -> cancelled (-32009).
    for req_id in (1, 2, MAX_PENDING_CANCELS + 1):
        lines.append(json.dumps({
            "jsonrpc": "2.0", "id": req_id, "method": "tools/call",
            "params": {"name": "catalog.list", "arguments": {}},
        }).encode("utf-8"))

    # 2. Oversized single cancel notification (> 256 KiB) is rejected without evicting existing entries.
    lines.append(json.dumps({
        "jsonrpc": "2.0", "method": "notifications/cancelled",
        "params": {"requestId": 5000, "reason": "keep"},
    }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "method": "notifications/cancelled",
        "params": {"requestId": 5001, "reason": "x" * (MAX_PENDING_CANCEL_BYTES + 64)},
    }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "id": 5000, "method": "tools/call",
        "params": {"name": "catalog.list", "arguments": {}},
    }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "id": 5001, "method": "tools/call",
        "params": {"name": "catalog.list", "arguments": {}},
    }).encode("utf-8"))

    # 3. Cumulative byte budget (256 KiB) triggers FIFO eviction (5 * 60 KiB > 256 KiB).
    big_reason = "b" * 60000
    for req_id in range(6001, 6006):
        lines.append(json.dumps({
            "jsonrpc": "2.0", "method": "notifications/cancelled",
            "params": {"requestId": req_id, "reason": big_reason},
        }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "id": 6001, "method": "tools/call",
        "params": {"name": "catalog.list", "arguments": {}},
    }).encode("utf-8"))
    lines.append(json.dumps({
        "jsonrpc": "2.0", "id": 6005, "method": "tools/call",
        "params": {"name": "catalog.list", "arguments": {}},
    }).encode("utf-8"))

    payload = b"\n".join(lines) + b"\n"
    _, resps, stderr = run_raw_stdio(exe, flag, payload)
    assert "exceeds cancel storage budget" in stderr, stderr
    by_id = {r["id"]: r for r in resps}

    if is_legacy:
        assert by_id[9000]["result"]["protocolVersion"] == "2025-06-18"

    # Evicted id=1 succeeded; retained id=2 and id=1025 were cancelled.
    assert "result" in by_id[1] and by_id[1]["result"]["isError"] is False, by_id[1]
    assert by_id[2]["error"]["code"] == -32009, by_id[2]
    assert by_id[MAX_PENDING_CANCELS + 1]["error"]["code"] == -32009, by_id[MAX_PENDING_CANCELS + 1]

    # Retained id=5000 was cancelled; oversized rejected id=5001 succeeded.
    assert by_id[5000]["error"]["code"] == -32009, by_id[5000]
    assert "result" in by_id[5001] and by_id[5001]["result"]["isError"] is False, by_id[5001]

    # Byte-budget-evicted id=6001 succeeded; retained id=6005 was cancelled.
    assert "result" in by_id[6001] and by_id[6001]["result"]["isError"] is False, by_id[6001]
    assert by_id[6005]["error"]["code"] == -32009, by_id[6005]


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_r6_stdio_limits.py <path-to-app_mcp_headless_server>", file=sys.stderr)
        return 2
    exe = Path(sys.argv[1]).resolve()
    test_frame_boundaries_for_mode(exe, "--stdio")
    print("[E2E] R6-03a stdio modern frame boundaries: PASS", flush=True)
    test_frame_boundaries_for_mode(exe, "--stdio-legacy")
    print("[E2E] R6-03a stdio legacy frame boundaries: PASS", flush=True)
    test_cancel_limits_for_mode(exe, "--stdio", is_legacy=False)
    print("[E2E] R6-03b stdio modern cancel limits: PASS", flush=True)
    test_cancel_limits_for_mode(exe, "--stdio-legacy", is_legacy=True)
    print("[E2E] R6-03b stdio legacy cancel limits: PASS", flush=True)
    print("ALL R6 STDIO LIMITS E2E CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
