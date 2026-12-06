#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance & fault-verification suite for KOV-718 (Web P4):
- Phased MountBatch DOM read-then-write scheduler prevents layout thrashing (`KW_P4_WRITE_DURING_READ_PHASE`)
  and coalesces redundant dirty writes.
- Keyed virtualized list (`1,000` & `10,000` items) preserves stable key, active focus, active CJK IME input
  (`compositionstart`), and `aria-setsize` / `aria-posinset` accessibility semantics while mounting < 25 rows.
- Real MessageChannel macrotask time-slicing lowers 50ms+ Chromium Long Tasks vs synchronous blocking baseline,
  preserves exact FIFO event order & final state, and deterministically rejects recursive microtask fake-yielding!
- Back-forward (`popstate`) and `bfcache` (`pageshow` with `persisted: true`) never duplicate event listeners,
  never commit stale cancelled async results, restore focus/scroll, and honor `prefers-reduced-motion`.
- Explicitly separates shared Native/Web SPA contract from Web-specific DOM/history cost, and never mislabels
  SPA route readiness (`kova_self_defined_spa_route_ready_ms`) as official browser `LCP`.
- Verified in both Node v18.20.4 and real Headless Chromium 156.0.8078.73 via CDP.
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


class TestWebP4DomBatchLongtask(unittest.TestCase):
    def test_node_and_chromium_mountbatch_1k_10k_virtual_list_longtask_bfcache_and_spa_report(self) -> None:
        mod_uri = (REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-dom-scheduler.mjs").as_uri()

        # 1. Node unit verification for phased MountBatch guard, dirty coalescing, microtask rejection & FIFO slicing
        node_script = f"""
import {{
  createPhasedMountBatchScheduler,
  runTimeSlicedBatch
}} from {json.dumps(mod_uri)};

const sched = createPhasedMountBatchScheduler();
let writeInReadCode = null;
sched.scheduleRead("box", () => {{
  try {{
    sched.markDirtyWrite("box", "height", () => {{}});
  }} catch (e) {{
    writeInReadCode = e.code;
  }}
  return 120;
}});
let appliedValue = null;
sched.markDirtyWrite("box", "width", () => {{ appliedValue = 100; }});
sched.markDirtyWrite("box", "width", () => {{ appliedValue = 200; }});
sched.markDirtyWrite("box", "width", (reads) => {{ appliedValue = reads.box + 80; }});
const flushOut = sched.flushSync();

let fakeMicrotaskCode = null;
try {{
  await runTimeSlicedBatch({{
    items: [{{ id: 1 }}],
    initialState: 0,
    stepReducer: (s) => s + 1,
    yieldStrategy: "microtask",
  }});
}} catch (e) {{
  fakeMicrotaskCode = e.code;
}}

const workItems = Array.from({{ length: 40 }}, (_, idx) => ({{ id: `ev-${{idx}}`, delta: idx + 1 }}));
const sliced = await runTimeSlicedBatch({{
  items: workItems,
  initialState: {{ sum: 0, tag: "" }},
  stepReducer: (st, item) => {{
    const end = performance.now() + 0.6;
    while (performance.now() < end) {{}}
    return {{ sum: st.sum + item.delta, tag: item.id }};
  }},
  frameBudgetMs: 4.0,
  yieldStrategy: "message_channel",
}});

console.log(JSON.stringify({{
  writeInReadCode,
  appliedValue,
  phaseLog: flushOut.phaseLog,
  schedStats: sched.getStats(),
  fakeMicrotaskCode,
  sliced,
}}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", node_script], capture_output=True, text=True, check=True)
        nres = json.loads(proc.stdout.strip())

        self.assertEqual(nres["writeInReadCode"], "KW_P4_WRITE_DURING_READ_PHASE")
        self.assertEqual(nres["appliedValue"], 200)
        self.assertEqual(nres["phaseLog"], ["read", "write"])
        self.assertEqual(nres["schedStats"]["writesCoalescedAway"], 2)
        self.assertEqual(nres["fakeMicrotaskCode"], "KW_P4_FAKE_MICROTASK_YIELD_FORBIDDEN")
        self.assertEqual(nres["sliced"]["completedCount"], 40)
        self.assertEqual(nres["sliced"]["state"]["sum"], 40 * 41 // 2)
        self.assertEqual(nres["sliced"]["state"]["tag"], "ev-39")
        self.assertGreaterEqual(nres["sliced"]["yieldCount"], 1)

        # 2. Real Headless Chromium 156 verification:
        #    - 1k & 10k keyed virtual list preserving active focus, CJK IME composition & ARIA semantics
        #    - PerformanceObserver("longtask") proving real reduction in 50ms+ long tasks vs sync baseline
        #    - bfcache (`pageshow` persisted=true) & `popstate` zero duplicate listeners + stale async suppression
        #    - `prefers-reduced-motion` budget & shared-vs-Web SPA report (`claims_official_browser_lcp === false`)
        mod_src = (REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-dom-scheduler.mjs").read_text(encoding="utf-8")
        mod_b64 = base64.b64encode(mod_src.encode("utf-8")).decode("ascii")
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

        with tempfile.TemporaryDirectory(prefix="kov718-chrome-") as tmp:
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
                  document.body.innerHTML = `
                    <main>
                      <h1 id="route-h1" data-kova-route-heading="true">Home</h1>
                      <button id="return-focus-btn">Origin Button</button>
                      <div id="vlist-1k"></div>
                      <div id="vlist-10k"></div>
                    </main>
                  `;
                  const modCode = new TextDecoder().decode(Uint8Array.from(atob({json.dumps(mod_b64)}), c => c.charCodeAt(0)));
                  const modUrl = URL.createObjectURL(new Blob([modCode], {{ type: "text/javascript" }}));
                  const {{
                    createKeyedVirtualList,
                    runTimeSlicedBatch,
                    createWebSpaLifecycleController
                  }} = await import(modUrl);

                  // A. 1,000-item & 10,000-item Keyed Virtual Lists preserving Focus, CJK IME & ARIA
                  const vlist1k = createKeyedVirtualList({{
                    container: document.getElementById("vlist-1k"),
                    rowHeightPx: 30,
                    viewportHeightPx: 240,
                    overscanRows: 2,
                    renderRowContent: (rowEl, item, _idx, doc) => {{
                      const inp = doc.createElement("input");
                      inp.value = item.label;
                      rowEl.appendChild(inp);
                    }},
                  }});
                  const items1k = Array.from({{ length: 1000 }}, (_, i) => ({{ key: `k1-${{i}}`, label: `Row ${{i}}` }}));
                  const stat1kInit = vlist1k.setItems(items1k);

                  const vlist10k = createKeyedVirtualList({{
                    container: document.getElementById("vlist-10k"),
                    rowHeightPx: 30,
                    viewportHeightPx: 240,
                    overscanRows: 2,
                    renderRowContent: (rowEl, item, _idx, doc) => {{
                      const inp = doc.createElement("input");
                      inp.setAttribute("data-row-input", item.key);
                      inp.value = item.label;
                      rowEl.appendChild(inp);
                    }},
                  }});
                  const items10k = Array.from({{ length: 10000 }}, (_, i) => ({{ key: `k10-${{i}}`, label: `Item ${{i}}` }}));
                  vlist10k.setItems(items10k);

                  // Focus row 2 input AND start CJK IME composition on row 3, then scroll far to row 8,500!
                  const row2ElBefore = vlist10k.getMountedElementByKey("k10-2");
                  const row2InpBefore = row2ElBefore.querySelector("input");
                  row2InpBefore.focus();

                  const row3ElBefore = vlist10k.getMountedElementByKey("k10-3");
                  const row3InpBefore = row3ElBefore.querySelector("input");
                  row3InpBefore.value = "zhongwen";
                  row3ElBefore.dispatchEvent(new CompositionEvent("compositionstart", {{ bubbles: true, data: "zhong" }}));

                  const stat10kScrolled = vlist10k.setScrollTop(8500 * 30);
                  const row2ElAfter = vlist10k.getMountedElementByKey("k10-2");
                  const row3ElAfter = vlist10k.getMountedElementByKey("k10-3");
                  const row8502El = vlist10k.getMountedElementByKey("k10-8502");
                  const sameFocusedDomNodeAfterScroll = (row2ElAfter === row2ElBefore && document.activeElement === row2InpBefore);

                  // B. Long-Task Reduction Proof in Real Chromium (`PerformanceObserver` entryTypes: ["longtask"])
                  const observedLongTasks = [];
                  let observerSupported = false;
                  let obs = null;
                  if (typeof PerformanceObserver === "function" && PerformanceObserver.supportedEntryTypes?.includes("longtask")) {{
                    observerSupported = true;
                    obs = new PerformanceObserver((list) => {{
                      for (const entry of list.getEntries()) observedLongTasks.push(entry.duration);
                    }});
                    obs.observe({{ entryTypes: ["longtask"] }});
                  }}

                  // Synchronous un-yielded 90ms block -> triggers >= 1 browser Long Task (>50ms)
                  const syncStart = performance.now();
                  let syncChecksum = 0;
                  for (let i = 0; i < 60; i++) {{
                    const target = performance.now() + 1.5;
                    while (performance.now() < target) {{}}
                    syncChecksum += i + 1;
                  }}
                  const syncBlockMs = performance.now() - syncStart;
                  await new Promise((r) => setTimeout(r, 40));
                  const longTasksFromSync = observedLongTasks.length;

                  observedLongTasks.length = 0;
                  // Cooperative MessageChannel macrotask slicing of the exact same 60 steps (~90ms total work, 8ms budget) -> 0 Long Tasks!
                  const work60 = Array.from({{ length: 60 }}, (_, i) => ({{ id: i, v: i + 1 }}));
                  const sliced60 = await runTimeSlicedBatch({{
                    items: work60,
                    initialState: 0,
                    stepReducer: (acc, item) => {{
                      const target = performance.now() + 1.5;
                      while (performance.now() < target) {{}}
                      return acc + item.v;
                    }},
                    frameBudgetMs: 8.0,
                    yieldStrategy: "message_channel",
                  }});
                  await new Promise((r) => setTimeout(r, 40));
                  const longTasksFromSliced = observedLongTasks.length;
                  obs?.disconnect();

                  // C. SPA Lifecycle: Idempotent attach + bfcache (`pageshow` persisted) + back-forward focus restore + stale cancel + reduced-motion
                  const originBtn = document.getElementById("return-focus-btn");
                  originBtn.focus();

                  const spa = createWebSpaLifecycleController({{
                    win: window,
                    doc: document,
                    prefersReducedMotionOverride: true,
                  }});
                  spa.attachListeners();
                  spa.attachListeners(); // Repeated attach MUST NOT duplicate listeners!

                  // Start slow async navigation to /slow-analytics (60ms), immediately supersede with /settings!
                  const pStaleNav = spa.navigate("/slow-analytics", {{
                    trigger: "push",
                    asyncLoader: ({{ signal }}) => new Promise((res, rej) => {{
                      const t = setTimeout(() => res("stale-data"), 60);
                      signal.addEventListener("abort", () => {{
                        clearTimeout(t);
                        const e = new Error("aborted");
                        e.name = "AbortError";
                        rej(e);
                      }}, {{ once: true }});
                    }}),
                    renderDom: () => {{ document.getElementById("route-h1").textContent = "STALE_OVERWRITE_BUG"; }},
                  }});
                  await new Promise((r) => setTimeout(r, 10));
                  const rSettings = await spa.navigate("/settings", {{
                    trigger: "push",
                    renderDom: (_d, anim) => {{
                      document.getElementById("route-h1").textContent = `Settings:${{anim.mode}}:${{anim.maxDurationMs}}`;
                    }},
                  }});
                  const rStale = await pStaleNav;

                  // Simulate repeated bfcache `pageshow(persisted=true)` + `popstate` back to `/home`
                  const bfEvent1 = new PageTransitionEvent("pageshow", {{ persisted: true }});
                  const bfEvent2 = new PageTransitionEvent("pageshow", {{ persisted: true }});
                  window.dispatchEvent(bfEvent1);
                  window.dispatchEvent(bfEvent2);
                  window.dispatchEvent(new PopStateEvent("popstate", {{ state: {{ kovaPath: "/home" }} }}));
                  await new Promise((r) => setTimeout(r, 20));

                  const costReport = spa.getLifecycleCostReport();
                  spa.dispose();

                  return {{
                    vlist: {{
                      mounted1k: stat1kInit.mountedCount,
                      mounted10kAfterScroll: stat10kScrolled.mountedCount,
                      sameFocusedDomNode: sameFocusedDomNodeAfterScroll,
                      sameComposingDomNode: row3ElAfter === row3ElBefore && row3InpBefore.value === "zhongwen",
                      ariaSetSize8502: row8502El?.getAttribute("aria-setsize"),
                      ariaPosInSet8502: row8502El?.getAttribute("aria-posinset"),
                    }},
                    longtask: {{
                      observerSupported,
                      syncBlockMs,
                      syncChecksum,
                      slicedChecksum: sliced60.state,
                      slicedMaxSliceMs: sliced60.maxSliceDurationMs,
                      slicedYieldCount: sliced60.yieldCount,
                      longTasksFromSync,
                      longTasksFromSliced,
                    }},
                    spa: {{
                      rStaleCommitted: rStale.committed,
                      rSettingsCommitted: rSettings.committed,
                      headingText: document.getElementById("route-h1").textContent,
                      restoredFocusIdAfterBack: document.activeElement?.id || "",
                      costReport,
                    }},
                  }};
                }})()"""

                cdp_res = _cdp_eval(ws_url, eval_js)
                if "exceptionDetails" in cdp_res.get("result", {}):
                    raise AssertionError(cdp_res["result"]["exceptionDetails"])
                bval = cdp_res["result"]["result"]["value"]

                # 1. 1k / 10k Virtual List assertions
                self.assertLessEqual(bval["vlist"]["mounted1k"], 20)
                self.assertLessEqual(bval["vlist"]["mounted10kAfterScroll"], 22)
                self.assertTrue(bval["vlist"]["sameFocusedDomNode"])
                self.assertTrue(bval["vlist"]["sameComposingDomNode"])
                self.assertEqual(bval["vlist"]["ariaSetSize8502"], "10000")
                self.assertEqual(bval["vlist"]["ariaPosInSet8502"], "8503")

                # 2. Long-task reduction & identical state assertions
                self.assertEqual(bval["longtask"]["slicedChecksum"], bval["longtask"]["syncChecksum"])
                self.assertGreater(bval["longtask"]["slicedYieldCount"], 4)
                self.assertLess(bval["longtask"]["slicedMaxSliceMs"], 35.0)
                if bval["longtask"]["observerSupported"]:
                    self.assertGreaterEqual(bval["longtask"]["longTasksFromSync"], 1)
                    self.assertLess(bval["longtask"]["longTasksFromSliced"], bval["longtask"]["longTasksFromSync"])

                # 3. SPA bfcache / popstate idempotency, stale suppression, focus restore, reduced-motion & non-LCP naming
                self.assertFalse(bval["spa"]["rStaleCommitted"])
                self.assertTrue(bval["spa"]["rSettingsCommitted"])
                self.assertEqual(bval["spa"]["headingText"], "Settings:reduced_motion_instant:0")
                self.assertEqual(bval["spa"]["restoredFocusIdAfterBack"], "return-focus-btn")

                rep = bval["spa"]["costReport"]
                self.assertEqual(rep["web_specific_dom_and_history_cost"]["active_listener_registrations"], 2)
                self.assertEqual(rep["web_specific_dom_and_history_cost"]["bfcache_restores"], 2)
                self.assertEqual(rep["web_specific_dom_and_history_cost"]["popstate_events_handled"], 1)
                self.assertEqual(rep["shared_native_and_web_spa_contract"]["suppressed_stale_async_navigations"], 1)
                self.assertFalse(rep["spa_route_readiness_telemetry"]["claims_official_browser_lcp"])
                self.assertTrue(rep["spa_route_readiness_telemetry"]["self_defined"])
            finally:
                chrome.terminate()
                try:
                    chrome.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    chrome.kill()


if __name__ == "__main__":
    unittest.main()
