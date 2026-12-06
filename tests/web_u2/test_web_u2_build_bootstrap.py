#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-704 (Web U2) one-command build, handlers, bootstrap & lazy Wasm in Chromium."""

from __future__ import annotations

import base64
import functools
import http.server
import json
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.request

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools" / "kova_web"))

from kova_web_build import WebU2BuildError, build_web_release, diagnose_spa_deeplink_hosting  # noqa: E402

# Minimal valid WebAssembly binary: (func (export "triple") (param i32) (result i32) local.get 0 i32.const 3 i32.mul)
TRIPLE_WASM = bytes(
    [
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
        0x01, 0x06, 0x01, 0x60, 0x01, 0x7F, 0x01, 0x7F,
        0x03, 0x02, 0x01, 0x00,
        0x07, 0x0A, 0x01, 0x06, 0x74, 0x72, 0x69, 0x70, 0x6C, 0x65, 0x00, 0x00,
        0x0A, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x41, 0x03, 0x6C, 0x0B,
    ]
)


def _cdp_call(ws_url: str, calls: list[dict]) -> list[dict]:
    m = re.match(r"^ws://([^:/]+):(\d+)(/.*)$", ws_url)
    assert m is not None
    host, port, path = m.group(1), int(m.group(2)), m.group(3)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    responses = []
    with socket.create_connection((host, port), timeout=10.0) as sock:
        sock.sendall(
            (
                f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\n"
                f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
            ).encode("ascii")
        )
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += sock.recv(4096)

        def recv_exact(k: int) -> bytes:
            out = bytearray()
            while len(out) < k:
                c = sock.recv(k - len(out))
                if not c:
                    raise RuntimeError("CDP socket EOF")
                out.extend(c)
            return bytes(out)

        for idx, call in enumerate(calls, start=1):
            payload = json.dumps({"id": idx, **call}).encode("utf-8")
            mask = os.urandom(4)
            masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            hdr = bytearray([0x81])
            if len(payload) < 126:
                hdr.append(0x80 | len(payload))
            elif len(payload) < 65536:
                hdr.append(0x80 | 126)
                hdr.extend(struct.pack("!H", len(payload)))
            else:
                hdr.append(0x80 | 127)
                hdr.extend(struct.pack("!Q", len(payload)))
            sock.sendall(bytes(hdr) + mask + masked)

            while True:
                b0, b1 = recv_exact(2)
                ln = b1 & 0x7F
                if ln == 126:
                    (ln,) = struct.unpack("!H", recv_exact(2))
                elif ln == 127:
                    (ln,) = struct.unpack("!Q", recv_exact(8))
                frame = recv_exact(ln) if not (b1 & 0x80) else bytes(
                    x ^ mbit for x, mbit in zip(recv_exact(ln), (recv_exact(0) or b""))
                )
                if (b0 & 0x0F) == 0x01:
                    msg = json.loads(frame.decode("utf-8"))
                    if msg.get("id") == idx:
                        responses.append(msg)
                        break
    return responses


class TestWebU2BuildBootstrap(unittest.TestCase):
    def test_one_command_build_http_serve_and_real_chromium_click_input_lazy_wasm(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kov704-") as tmp:
            dist = pathlib.Path(tmp) / "dist"
            spec = {
                "build_id": "bld-kov704",
                "state_schema_hash": "schema-kov704",
                "abi_bridge_version": 1,
                "partitions": [
                    {
                        "partition_id": "core.boot",
                        "filename": "core.boot.mjs",
                        "kind": "js_core",
                        "preload_tier": "boot",
                        "content": "export const ready = true;\n",
                        "exports": ["ready"],
                    },
                    {
                        "partition_id": "ui.handlers",
                        "filename": "ui.handlers.mjs",
                        "kind": "js_island",
                        "preload_tier": "interaction",
                        "depends_on": ["core.boot"],
                        "content": (
                            "export function onInc(_ev, btn, doc) {\n"
                            "  const out = doc.getElementById('count-out');\n"
                            "  out.textContent = String(Number(out.textContent) + 1);\n"
                            "}\n"
                            "export function onMirrorInput(_ev, inp, doc) {\n"
                            "  doc.getElementById('mirror-out').textContent = inp.value;\n"
                            "}\n"
                        ),
                        "exports": ["onInc", "onMirrorInput"],
                    },
                    {
                        "partition_id": "wasm.math",
                        "filename": "math.wasm",
                        "kind": "wasm_compute",
                        "preload_tier": "lazy_compute",
                        "content": TRIPLE_WASM,
                        "exports": ["triple"],
                    },
                ],
                "handlers": {
                    "counter.inc": {"partition_id": "ui.handlers", "export_name": "onInc"},
                    "form.mirror": {"partition_id": "ui.handlers", "export_name": "onMirrorInput"},
                    "compute.triple": {"partition_id": "wasm.math", "export_name": "triple"},
                },
                "routes": [
                    {
                        "route_id": "about",
                        "path": "/about",
                        "mode": "ssg",
                        "title": "About Static",
                        "handler_ids": [],
                        "body_html": "<main><h1>Pure Static SSG</h1></main>",
                    },
                    {
                        "route_id": "counter",
                        "path": "/counter",
                        "mode": "ssr",
                        "title": "Counter Interactive",
                        "handler_ids": ["counter.inc", "form.mirror"],
                        "body_html": (
                            "<main>"
                            '<button id="inc-btn" data-kova-handler="click:counter.inc">+1</button>'
                            '<span id="count-out">10</span>'
                            '<input id="name-inp" data-kova-handler="input:form.mirror" value="" />'
                            '<span id="mirror-out"></span>'
                            "</main>"
                        ),
                    },
                    {
                        "route_id": "spa",
                        "path": "/app",
                        "mode": "spa",
                        "title": "SPA Studio",
                        "handler_ids": ["counter.inc"],
                        "hosting": {"spa_fallback_to_index_html": True},
                        "body_html": "<header>SPA Shell</header>",
                    },
                ],
            }
            out = build_web_release(spec, dist)
            # 1. Pure static SSG emits ZERO <script> tags
            about_html = (dist / "about" / "index.html").read_text(encoding="utf-8")
            self.assertNotIn("<script", about_html)
            self.assertIn("Pure Static SSG", about_html)

            # 2. Missing handler & SPA missing fallback rewrite fail deterministically (never fake-success!)
            self.assertEqual(
                diagnose_spa_deeplink_hosting({"spa_fallback_to_index_html": False})["code"],
                "KWU2_SPA_REWRITE_MISSING",
            )
            with self.assertRaises(WebU2BuildError) as ctx_missing:
                build_web_release(
                    {
                        **spec,
                        "routes": [{**spec["routes"][1], "handler_ids": ["nonexistent.handler"]}],
                    },
                    pathlib.Path(tmp) / "bad_dist",
                )
            self.assertEqual(ctx_missing.exception.code, "KWU2_MISSING_HANDLER")

            # 3. Serve generated directory over real HTTP server & verify fresh session + Chromium 156 execution!
            handler_cls = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(dist))
            httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
            t = threading.Thread(target=httpd.serve_forever, daemon=True)
            t.start()
            try:
                port = httpd.server_address[1]
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                served_counter_html = opener.open(f"http://127.0.0.1:{port}/counter/index.html").read().decode("utf-8")
                served_manifest = json.loads(
                    opener.open(f"http://127.0.0.1:{port}/assets/kova-web-manifest.json").read().decode("utf-8")
                )
                self.assertEqual(served_manifest["build_id"], "bld-kov704")
                self.assertIn("kova-web-resume.mjs", served_counter_html)

                # Execute inside real headless Chromium 156 via CDP!
                chrome = shutil.which("chromium")
                self.assertIsNotNone(chrome)
                assert chrome is not None
                with tempfile.TemporaryDirectory(prefix="kov704-chrome-", ignore_cleanup_errors=True) as prof:
                    env = {**os.environ, "HOME": prof, "XDG_CONFIG_HOME": prof, "XDG_CACHE_HOME": prof}
                    proc = subprocess.Popen(
                        [
                            chrome, "--headless=new", "--no-sandbox", "--disable-gpu",
                            "--disable-dev-shm-usage", "--remote-debugging-port=0",
                            f"--user-data-dir={prof}/p", "--no-first-run",
                            "--disable-background-networking", "--disable-extensions", "about:blank",
                        ],
                        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, env=env, start_new_session=True,
                    )
                    try:
                        cdp_port = None
                        deadline = time.monotonic() + 10.0
                        while time.monotonic() < deadline:
                            line = proc.stderr.readline() if proc.stderr else ""
                            m = re.search(r"DevTools listening on ws://127\.0\.0\.1:(\d+)/", line)
                            if m:
                                cdp_port = int(m.group(1))
                                break
                        self.assertIsNotNone(cdp_port)
                        ws_url = None
                        for _ in range(50):
                            targets = json.loads(opener.open(f"http://127.0.0.1:{cdp_port}/json/list").read().decode("utf-8"))
                            pages = [x for x in targets if x.get("type") == "page"]
                            if pages:
                                ws_url = pages[0]["webSocketDebuggerUrl"]
                                break
                            time.sleep(0.05)
                        assert ws_url is not None
                        frame_tree = _cdp_call(ws_url, [{"method": "Page.getFrameTree", "params": {}}])[0]["result"]["frameTree"]
                        fid = frame_tree["frame"]["id"]

                        resume_b64 = base64.b64encode((dist / "assets" / "kova-web-resume.mjs").read_bytes()).decode("ascii")
                        chunks_b64 = {
                            rel: base64.b64encode((dist / rel).read_bytes()).decode("ascii")
                            for rel in [p["asset_rel_path"] for p in served_manifest["partitions"].values()]
                        }
                        dom_body = spec["routes"][1]["body_html"]
                        eval_js = f"""
(async () => {{
  const {{ bootKovaWebApp }} = await import("data:text/javascript;base64,{resume_b64}");
  const manifest = {json.dumps(served_manifest)};
  const chunksB64 = {json.dumps(chunks_b64)};
  const rt = await bootKovaWebApp({{
    rootDocument: document,
    manifest,
    expectedBuildId: "bld-kov704",
    expectedAbiVersion: 1,
    expectedStateSchemaHash: "schema-kov704",
    loadJsChunk: (rel) => import("data:text/javascript;base64," + chunksB64[rel]),
    loadWasmBytes: async (rel) => Uint8Array.from(atob(chunksB64[rel]), (c) => c.charCodeAt(0)),
  }});

  // Real click + input in Chromium DOM before any Wasm compute is loaded!
  document.getElementById("inc-btn").click();
  await new Promise((r) => setTimeout(r, 20));
  const inp = document.getElementById("name-inp");
  inp.value = "KovaWeb";
  inp.dispatchEvent(new Event("input", {{ bubbles: true }}));
  await new Promise((r) => setTimeout(r, 20));

  const traceBeforeWasm = [...rt.networkTrace];
  const wasmExports = await rt.resolvePartition("wasm.math");
  const tripled = wasmExports.triple(14);

  // Also verify ABI mismatch error at boot
  let abiErr = null;
  try {{
    await bootKovaWebApp({{
      rootDocument: document,
      manifest,
      expectedAbiVersion: 2,
      loadJsChunk: async () => ({{}}),
      loadWasmBytes: async () => new Uint8Array(),
    }});
  }} catch (e) {{
    abiErr = e.code;
  }}

  return {{
    bootedAttr: document.documentElement.getAttribute("data-kova-booted"),
    countText: document.getElementById("count-out").textContent,
    mirrorText: document.getElementById("mirror-out").textContent,
    wasmLoadedDuringLightUi: traceBeforeWasm.some((x) => x.kind === "wasm_compute"),
    tripled,
    abiErr,
  }};
}})()
"""
                        resps = _cdp_call(
                            ws_url,
                            [
                                {"method": "Page.setDocumentContent", "params": {"frameId": fid, "html": f"<!doctype html><html><body>{dom_body}</body></html>"}},
                                {"method": "Runtime.evaluate", "params": {"expression": eval_js, "awaitPromise": True, "returnByValue": True}},
                            ],
                        )
                        val = resps[1]["result"]["result"]["value"]
                        self.assertEqual(val["bootedAttr"], "1")
                        self.assertEqual(val["countText"], "11")
                        self.assertEqual(val["mirrorText"], "KovaWeb")
                        self.assertFalse(val["wasmLoadedDuringLightUi"])
                        self.assertEqual(val["tripled"], 42)
                        self.assertEqual(val["abiErr"], "KWU2_ABI_MISMATCH")
                    finally:
                        if proc.stderr:
                            proc.stderr.close()
                        try:
                            os.killpg(proc.pid, 15)
                            proc.wait(timeout=3)
                        except Exception:
                            pass
            finally:
                httpd.shutdown()
                httpd.server_close()

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "web_app_bootstrap.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
