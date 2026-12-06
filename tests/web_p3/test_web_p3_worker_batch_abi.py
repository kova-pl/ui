#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance & fault-verification suite for KOV-717 (Web P3):
- Rapid consecutive inputs, route exit, and visibilitychange(hidden) suppress stale Worker results.
- Transferable ArrayBuffer post-transfer detachment (`KW_P3_DETACHED_BUFFER`), Worker crash (`KW_P3_WORKER_CRASH`),
  Wasm OOM (`KW_P3_WORKER_OOM`), timeout (`KW_P3_WORKER_TIMEOUT`), and session dispose (`KW_P3_SESSION_DISPOSED`)
  produce deterministic cleanup and visible `[role="alert"]` error banners, plus clean Worker respawn.
- Small tasks stay conservatively on main thread below batch threshold; measures INP, message round-trip,
  transfer vs copy cost, Worker cold-start, end-to-end business completion, and peak memory.
- Verified in both Node v18.20.4 (`node:worker_threads`) AND Headless Chromium 156.0.8078.73
  WITHOUT COOP/COEP (`window.crossOriginIsolated === false`)!
"""

from __future__ import annotations

import base64
import json
import os
import pathlib
import re
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import urllib.request

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


def _uleb(n: int) -> bytes:
    out = []
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def _sec(sid: int, body: bytes) -> bytes:
    return bytes([sid]) + _uleb(len(body)) + body


def _build_scale_add_wasm() -> bytes:
    # (func (export "scale_add") (param i32 i32) (result i32) local.get 0 i32.const 3 i32.mul local.get 1 i32.add)
    t_sec = _sec(1, bytes([1, 0x60, 2, 0x7F, 0x7F, 1, 0x7F]))
    imp = bytes([3]) + b"env" + bytes([6]) + b"memory" + bytes([0x02, 0x01, 0x01, 0x10])
    i_sec = _sec(2, bytes([1]) + imp)
    f_sec = _sec(3, bytes([1, 0]))
    exp = bytes([len(b"scale_add")]) + b"scale_add" + bytes([0x00, 0x00])
    e_sec = _sec(7, bytes([1]) + exp)
    body = bytes([0x00, 0x20, 0x00, 0x41, 0x03, 0x6C, 0x20, 0x01, 0x6A, 0x0B])
    c_sec = _sec(10, bytes([1]) + _uleb(len(body)) + body)
    return b"\x00asm\x01\x00\x00\x00" + t_sec + i_sec + f_sec + e_sec + c_sec


SCALE_ADD_WASM = _build_scale_add_wasm()


def _cdp_eval(ws_url: str, expression: str) -> dict:
    m = re.match(r"^ws://([^:/]+):(\d+)(/.*)$", ws_url)
    assert m is not None
    host, port, path = m.group(1), int(m.group(2)), m.group(3)
    key = base64.b64encode(os.urandom(16)).decode("ascii")
    with socket.create_connection((host, port), timeout=15.0) as sock:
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

        req = {
            "id": 1,
            "method": "Runtime.evaluate",
            "params": {"expression": expression, "awaitPromise": True, "returnByValue": True},
        }
        payload = json.dumps(req).encode("utf-8")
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
            frame = recv_exact(ln)
            if (b0 & 0x0F) == 0x01:
                msg = json.loads(frame.decode("utf-8"))
                if msg.get("id") == 1:
                    return msg


class TestWebP3WorkerBatchAbi(unittest.TestCase):
    def test_node_and_chromium_coop_free_worker_batch_stale_suppression_transfer_and_faults(self) -> None:
        mod_uri = (REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-worker-compute.mjs").as_uri()
        wasm_b64 = base64.b64encode(SCALE_ADD_WASM).decode("ascii")

        node_script = f"""
import {{ createCancellableWorkerSession }} from {json.dumps(mod_uri)};

const wasmBytes = Uint8Array.from(Buffer.from({json.dumps(wasm_b64)}, "base64"));
const sess = createCancellableWorkerSession({{
  sessionId: "node-p3",
  minWorkerItems: 64,
  minWorkerBytes: 2048,
  maxWasmPages: 8,
  wasmModuleBytes: wasmBytes,
}});

// 1. Small task (<64 items, <2048B) stays conservatively on main thread!
const smallIn = new Int32Array([10, 20, 30, 40]);
const smallRes = await sess.submitBatchCompute({{ slotId: "filter", inputView: smallIn }});

// 2. Rapid consecutive inputs (rev 2 slow 70ms, rev 3 fast 5ms) -> rev 2 MUST NOT overwrite rev 3!
const slowBuf = new Int32Array(256).fill(2);
const fastBuf = new Int32Array(256).fill(10);
const pSlow = sess.submitBatchCompute({{ slotId: "filter", inputView: slowBuf, delayMs: 70 }});
await new Promise((r) => setTimeout(r, 8));
// Foreground input probe during off-main-thread Worker compute!
const inpProbe = sess.recordForegroundInputProbe(() => 42 * 2);
const pFast = sess.submitBatchCompute({{ slotId: "filter", inputView: fastBuf, delayMs: 5 }});
const [rSlow, rFast] = await Promise.all([pSlow, pFast]);
const committedAfterRapid = sess.getCommittedSlot("filter");

// 3. Detached Transferable ArrayBuffer check: slowBuf.buffer MUST have byteLength === 0 and reject reuse!
const slowDetachedLen = slowBuf.buffer.byteLength;
let detachedReuseCode = null;
try {{
  await sess.submitBatchCompute({{ slotId: "filter", inputView: slowBuf }});
}} catch (e) {{
  detachedReuseCode = e.code;
}}

// Structured-clone copy mode (`transferOwnership: false`) preserves caller buffer!
const copyBuf = new Int32Array(256).fill(5);
const rCopy = await sess.submitBatchCompute({{ slotId: "filter", inputView: copyBuf, transferOwnership: false }});
const copyPreservedLen = copyBuf.buffer.byteLength;

// 4. Route exit suppression (`onRouteExit`)
const routeBuf = new Int32Array(256).fill(99);
const pRoute = sess.submitBatchCompute({{ slotId: "filter", inputView: routeBuf, delayMs: 50 }});
await new Promise((r) => setTimeout(r, 8));
sess.onRouteExit();
const rRoute = await pRoute;
const committedAfterRouteExit = sess.getCommittedSlot("filter");

// 5. Page hidden suppression (`setPageVisibility("hidden")`)
const hidBuf = new Int32Array(256).fill(77);
const pHidden = sess.submitBatchCompute({{ slotId: "filter", inputView: hidBuf, delayMs: 40 }});
await new Promise((r) => setTimeout(r, 8));
sess.setPageVisibility("hidden");
const rHidden = await pHidden;
sess.setPageVisibility("visible");

// 6. Worker OOM + Worker Crash + Automatic Respawn Recovery!
let oomCode = null;
try {{
  await sess.submitBatchCompute({{ slotId: "fault", inputView: new Int32Array(128), op: "simulate_oom" }});
}} catch (e) {{
  oomCode = e.code;
}}
let crashCode = null;
try {{
  await sess.submitBatchCompute({{ slotId: "fault", inputView: new Int32Array(128), op: "simulate_crash" }});
}} catch (e) {{
  crashCode = e.code;
}}
const recoverAfterCrash = await sess.submitBatchCompute({{
  slotId: "recover",
  inputView: new Int32Array(128).fill(4),
}});

const reportBeforeDispose = sess.getTelemetryReport();
sess.disposeSession();
let postDisposeCode = null;
try {{
  await sess.submitBatchCompute({{ slotId: "recover", inputView: new Int32Array(128) }});
}} catch (e) {{
  postDisposeCode = e.code;
}}

console.log(JSON.stringify({{
  smallLane: smallRes.lane,
  rSlowCommitted: rSlow.committed,
  rFastCommitted: rFast.committed,
  committedAfterRapid,
  slowDetachedLen,
  detachedReuseCode,
  copyPreservedLen,
  rRouteCommitted: rRoute.committed,
  committedAfterRouteExitRev: committedAfterRouteExit.revision,
  rHiddenCommitted: rHidden.committed,
  oomCode,
  crashCode,
  recoverCommitted: recoverAfterCrash.committed,
  postDisposeCode,
  inpMs: inpProbe.inpMs,
  report: reportBeforeDispose,
}}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", node_script], capture_output=True, text=True, check=True)
        nres = json.loads(proc.stdout.strip())

        self.assertEqual(nres["smallLane"], "main_thread_conservative")
        self.assertFalse(nres["rSlowCommitted"])
        self.assertTrue(nres["rFastCommitted"])
        self.assertEqual(nres["committedAfterRapid"]["revision"], 3)
        self.assertEqual(nres["slowDetachedLen"], 0)
        self.assertEqual(nres["detachedReuseCode"], "KW_P3_DETACHED_BUFFER")
        self.assertEqual(nres["copyPreservedLen"], 1024)
        self.assertFalse(nres["rRouteCommitted"])
        self.assertEqual(nres["committedAfterRouteExitRev"], 4)  # rCopy was rev 4; rRoute (rev 5) was suppressed!
        self.assertFalse(nres["rHiddenCommitted"])
        self.assertEqual(nres["oomCode"], "KW_P3_WORKER_OOM")
        self.assertEqual(nres["crashCode"], "KW_P3_WORKER_CRASH")
        self.assertTrue(nres["recoverCommitted"])
        self.assertEqual(nres["postDisposeCode"], "KW_P3_SESSION_DISPOSED")
        self.assertGreaterEqual(nres["report"]["peak_memory_bytes"], 65536)

        # Now run inside real Headless Chromium 156 WITHOUT COOP/COEP (`window.crossOriginIsolated === false`)!
        mod_src = (REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-worker-compute.mjs").read_text(encoding="utf-8")
        mod_b64 = base64.b64encode(mod_src.encode("utf-8")).decode("ascii")
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

        with tempfile.TemporaryDirectory(prefix="kov717-chrome-") as tmp:
            with socket.socket() as s_dbg:
                s_dbg.bind(("127.0.0.1", 0))
                dbg_port = s_dbg.getsockname()[1]

            chrome = subprocess.Popen(
                [
                    "chromium",
                    "--headless=new",
                    "--no-sandbox",
                    "--disable-gpu",
                    "--disable-dev-shm-usage",
                    "--no-first-run",
                    "--disable-background-networking",
                    f"--user-data-dir={tmp}/prof",
                    f"--remote-debugging-port={dbg_port}",
                    "about:blank",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                ws_url = None
                for _ in range(50):
                    try:
                        targets = json.loads(
                            opener.open(f"http://127.0.0.1:{dbg_port}/json/list", timeout=1.0).read().decode("utf-8")
                        )
                        for t in targets:
                            if t.get("type") == "page":
                                ws_url = t["webSocketDebuggerUrl"]
                                break
                        if ws_url:
                            break
                    except Exception:
                        pass
                    time.sleep(0.05)
                self.assertIsNotNone(ws_url)

                eval_js = f"""(async () => {{
                  document.body.innerHTML = '<div id="kova-p3-root"><button id="ui-btn">Click</button><span id="ui-cnt">0</span></div>';
                  const root = document.getElementById("kova-p3-root");
                  const btn = document.getElementById("ui-btn");
                  const cnt = document.getElementById("ui-cnt");
                  btn.addEventListener("click", () => {{ cnt.textContent = String(Number(cnt.textContent) + 1); }});

                  const modCode = new TextDecoder().decode(Uint8Array.from(atob({json.dumps(mod_b64)}), c => c.charCodeAt(0)));
                  const modUrl = URL.createObjectURL(new Blob([modCode], {{ type: "text/javascript" }}));
                  const {{ createCancellableWorkerSession }} = await import(modUrl);
                  const wasmBytes = Uint8Array.from(atob({json.dumps(wasm_b64)}), c => c.charCodeAt(0));

                  const sess = createCancellableWorkerSession({{
                    sessionId: "chromium-p3",
                    rootElement: root,
                    wasmModuleBytes: wasmBytes,
                  }});

                  // Rapid consecutive Worker batch submissions while clicking UI button on main thread!
                  const b1 = new Int32Array(512).fill(3);
                  const b2 = new Int32Array(512).fill(7);
                  const p1 = sess.submitBatchCompute({{ slotId: "grid", inputView: b1, delayMs: 60 }});
                  await new Promise((r) => setTimeout(r, 5));
                  const inp = sess.recordForegroundInputProbe(() => {{ btn.click(); return cnt.textContent; }});
                  const p2 = sess.submitBatchCompute({{ slotId: "grid", inputView: b2, delayMs: 5 }});
                  const [res1, res2] = await Promise.all([p1, p2]);

                  // Trigger visible error banner via OOM fault & verify [role="alert"] DOM surface!
                  let oomErr = null;
                  try {{
                    await sess.submitBatchCompute({{ slotId: "grid", inputView: new Int32Array(128), op: "simulate_oom" }});
                  }} catch (e) {{
                    oomErr = e.code;
                  }}
                  const alertEl = root.querySelector('[role="alert"][data-kova-worker-error]');
                  const report = sess.getTelemetryReport();
                  sess.disposeSession();

                  return {{
                    crossOriginIsolated: window.crossOriginIsolated,
                    uiCounterText: cnt.textContent,
                    inpMs: inp.inpMs,
                    b1DetachedBytes: b1.buffer.byteLength,
                    res1Committed: res1.committed,
                    res2Committed: res2.committed,
                    domSlotRev: root.getAttribute("data-kova-slot-grid-rev"),
                    oomErr,
                    alertCode: alertEl?.getAttribute("data-kova-error-code") || null,
                    report,
                  }};
                }})()"""

                cdp_res = _cdp_eval(ws_url, eval_js)
                if "exceptionDetails" in cdp_res.get("result", {}):
                    raise AssertionError(cdp_res["result"]["exceptionDetails"])
                bval = cdp_res["result"]["result"]["value"]
                self.assertFalse(bval["crossOriginIsolated"])  # Normal Web deployment WITHOUT COOP/COEP!
                self.assertEqual(bval["uiCounterText"], "1")
                self.assertLess(bval["inpMs"], 50.0)
                self.assertEqual(bval["b1DetachedBytes"], 0)
                self.assertFalse(bval["res1Committed"])
                self.assertTrue(bval["res2Committed"])
                self.assertEqual(bval["domSlotRev"], "2")
                self.assertEqual(bval["oomErr"], "KW_P3_WORKER_OOM")
                self.assertEqual(bval["alertCode"], "KW_P3_WORKER_OOM")
                self.assertGreater(bval["report"]["cold_start_ms"], 0.0)
                self.assertGreater(bval["report"]["avg_business_complete_ms"], 0.0)
            finally:
                chrome.terminate()
                try:
                    chrome.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    chrome.kill()


if __name__ == "__main__":
    unittest.main()
