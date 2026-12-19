"""Integration test verifying RFC-compliant HEAD responses on the dev preview server.

Uses raw TCP sockets (not urllib/http.client) so any stray body bytes sent on
HEAD responses are observed directly on the wire rather than silently ignored.
"""

import json
import os
import shutil
import socket
import subprocess
import sys
from pathlib import Path
from queue import Queue
from tempfile import TemporaryDirectory
from threading import Thread


REPO_ROOT = Path(__file__).resolve().parent.parent


def resolve_ui_tool() -> Path:
    if len(sys.argv) >= 2:
        return Path(sys.argv[1]).resolve()
    env_tool = os.environ.get("KOVA_UI_BIN")
    if env_tool:
        return Path(env_tool).resolve()
    exe_suffix = ".exe" if os.name == "nt" else ""
    candidates = [
        REPO_ROOT / "kova-out" / "bin" / f"kova-ui{exe_suffix}",
        REPO_ROOT / "build" / f"kova-ui{exe_suffix}",
    ]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    found = shutil.which("kova-ui")
    if found:
        return Path(found).resolve()
    raise FileNotFoundError(
        "Could not locate kova-ui binary; build with `kova build --release` "
        "or pass its path as argv[1] / KOVA_UI_BIN."
    )


def resolve_kova_bin(ui_tool: Path) -> str | None:
    if len(sys.argv) >= 3:
        return str(Path(sys.argv[2]).resolve())
    env_bin = os.environ.get("KOVA_BIN")
    if env_bin:
        return env_bin
    exe_suffix = ".exe" if os.name == "nt" else ""
    sibling = ui_tool.with_name(f"kova{exe_suffix}")
    if sibling.is_file():
        return str(sibling)
    return shutil.which("kova")


def ui_env(ui_tool: Path, scratch: Path) -> dict[str, str]:
    env = {**os.environ, "TMPDIR": str(scratch)}
    kova_bin = resolve_kova_bin(ui_tool)
    if kova_bin:
        env["KOVA_BIN"] = kova_bin
    return env


def send_raw_request(port: int, raw_request: bytes) -> tuple[str, dict[str, str], bytes, bytes]:
    with socket.create_connection(("localhost", port), timeout=10) as sock:
        sock.settimeout(10)
        sock.sendall(raw_request)
        chunks = []
        while True:
            data = sock.recv(65536)
            if not data:
                break
            chunks.append(data)
    raw = b"".join(chunks)
    assert b"\r\n\r\n" in raw, f"malformed HTTP response (missing CRLFCRLF): {raw!r}"
    header_bytes, body = raw.split(b"\r\n\r\n", 1)
    lines = header_bytes.decode("iso-8859-1").split("\r\n")
    status_line = lines[0]
    headers: dict[str, str] = {}
    for line in lines[1:]:
        name, sep, value = line.partition(":")
        assert sep == ":", f"malformed header line: {line!r}"
        headers[name.strip().lower()] = value.strip()
    return status_line, headers, body, header_bytes


def http_request(port: int, method: str, target: str) -> tuple[str, dict[str, str], bytes, bytes]:
    payload = f"{method} {target} HTTP/1.1\r\nHost: localhost:{port}\r\nConnection: close\r\n\r\n".encode("ascii")
    return send_raw_request(port, payload)


def check_route_head_matches_get(
    port: int,
    target: str,
    expected_status: str,
    expected_content_type: str,
    expected_generation: int | None,
) -> tuple[dict[str, str], bytes]:
    get_status, get_headers, get_body, get_header_bytes = http_request(port, "GET", target)
    head_status, head_headers, head_body, head_header_bytes = http_request(port, "HEAD", target)

    assert get_status == expected_status, (target, get_status, expected_status)
    assert head_status == get_status, (target, head_status, get_status)
    assert head_body == b"", (
        f"HEAD {target} must return zero body bytes on the wire, got {len(head_body)} bytes: {head_body[:120]!r}"
    )

    assert get_headers.get("content-type") == expected_content_type, (target, get_headers)
    assert head_headers.get("content-type") == expected_content_type, (target, head_headers)
    assert get_headers.get("cache-control") == "no-store", (target, get_headers)
    assert head_headers.get("cache-control") == "no-store", (target, head_headers)
    assert head_header_bytes == get_header_bytes, (target, head_header_bytes, get_header_bytes)

    assert "content-length" in get_headers, (target, get_headers)
    assert "content-length" in head_headers, (target, head_headers)
    assert int(get_headers["content-length"]) == len(get_body), (target, get_headers, len(get_body))
    assert int(head_headers["content-length"]) == len(get_body), (target, head_headers, len(get_body))

    if expected_generation is not None:
        assert int(get_headers["x-kova-generation"]) == expected_generation, (target, get_headers)
        assert int(head_headers["x-kova-generation"]) == expected_generation, (target, head_headers)
    else:
        assert "x-kova-generation" not in get_headers, (target, get_headers)
        assert "x-kova-generation" not in head_headers, (target, head_headers)

    return get_headers, get_body


def check_events_route(port: int) -> None:
    get_status, get_headers, get_body, get_header_bytes = http_request(port, "GET", "/events")
    head_status, head_headers, head_body, head_header_bytes = http_request(port, "HEAD", "/events")

    assert get_status == "HTTP/1.1 200 OK", get_status
    assert head_status == get_status, (head_status, get_status)
    assert get_headers.get("content-type") == "text/event-stream", get_headers
    assert head_headers.get("content-type") == "text/event-stream", head_headers
    assert get_headers.get("cache-control") == "no-store", get_headers
    assert head_headers.get("cache-control") == "no-store", head_headers
    assert head_header_bytes == get_header_bytes, (head_header_bytes, get_header_bytes)

    assert get_body == b": connected\n\n", get_body
    assert head_body == b"", (
        f"HEAD /events must return zero body bytes on the wire, got {len(head_body)} bytes: {head_body!r}"
    )


def check_bad_requests(port: int) -> None:
    head_status, head_headers, head_body, _ = send_raw_request(port, b"HEAD \r\n\r\n")
    assert head_status == "HTTP/1.1 400 Bad Request", head_status
    assert head_body == b"", f"malformed HEAD must return zero body bytes, got {head_body!r}"
    assert int(head_headers["content-length"]) == len(b"Invalid preview request\n"), head_headers

    post_status, post_headers, post_body, _ = http_request(port, "POST", "/")
    assert post_status == "HTTP/1.1 400 Bad Request", post_status
    assert post_body == b"Invalid preview request\n", post_body
    assert int(post_headers["content-length"]) == len(post_body), post_headers


def run_test() -> None:
    ui_tool = resolve_ui_tool()
    with TemporaryDirectory(prefix="kova-dev-head-") as tmp:
        temp = Path(tmp)
        project = temp / "preview-head"
        project.mkdir()
        source = project / "main.kova"
        source.write_text(
            """import x.ui.{Text, TextProps, UiNode, Rx}

@x.ui.view
fn page() -> UiNode {
    return Text(TextProps { text: Rx.const("head preview smoke") })
}
"""
        )
        scratch = temp / "preview-scratch"
        scratch.mkdir()

        # Reuse the preview process startup pattern from tests/test_stage1_ui_views.py:524-549.
        with subprocess.Popen(
            [str(ui_tool), "dev", str(project), "--agent-stream"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            cwd=str(REPO_ROOT),
            env=ui_env(ui_tool, scratch),
        ) as process:
            line: Queue[str] = Queue()
            reader = Thread(target=lambda: line.put(process.stdout.readline()), daemon=True)
            reader.start()
            try:
                first = line.get(timeout=30)
                assert first, process.stderr.read()
                ready = json.loads(first)
                assert ready["event"] == "dev_ready", ready
                port = int(ready["port"])
                generation = int(ready["generation"])
                assert port > 0 and generation >= 1, ready

                # HTML routes
                _, root_body = check_route_head_matches_get(
                    port, "/", "HTTP/1.1 200 OK", "text/html; charset=utf-8", generation
                )
                assert len(root_body) > 0 and b"<!doctype html>" in root_body.lower(), root_body[:200]
                _, index_body = check_route_head_matches_get(
                    port, "/index.html", "HTTP/1.1 200 OK", "text/html; charset=utf-8", generation
                )
                assert index_body == root_body

                # CSS route
                check_route_head_matches_get(
                    port, "/app.css", "HTTP/1.1 200 OK", "text/css; charset=utf-8", generation
                )

                # Runtime JS routes
                for js_route in ("/kova-ui-resume.mjs", "/kova-ui-a11y.mjs", "/kova-ui-shader.mjs"):
                    check_route_head_matches_get(
                        port, js_route, "HTTP/1.1 200 OK", "text/javascript; charset=utf-8", generation
                    )

                # 404 route
                _, not_found_body = check_route_head_matches_get(
                    port, "/does-not-exist", "HTTP/1.1 404 Not Found", "text/plain; charset=utf-8", None
                )
                assert not_found_body == b"Preview route not found\n", not_found_body

                # Dedicated SSE /events route
                check_events_route(port)

                # Malformed HEAD and unsupported method checks
                check_bad_requests(port)
            finally:
                if process.poll() is None:
                    process.terminate()
                try:
                    process.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.communicate()
                reader.join(timeout=5)


if __name__ == "__main__":
    run_test()
    print("PASS: test_dev_preview_head")
