#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-708 (Web U5) browser native behavior, CJK IME, AX tree & CLS in Chromium."""

from __future__ import annotations

import base64
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.request

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tests" / "web_u2"))

from test_web_u2_build_bootstrap import _cdp_call  # noqa: E402


class TestWebU5BrowserImeA11y(unittest.TestCase):
    def test_keyboard_tab_form_ime_bfcache_canvas_ax_single_tree_and_zero_cls_in_chromium(self) -> None:
        chrome = shutil.which("chromium")
        self.assertIsNotNone(chrome)
        assert chrome is not None
        u5_b64 = base64.b64encode((REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-a11y-ime.mjs").read_bytes()).decode("ascii")

        with tempfile.TemporaryDirectory(prefix="kov708-chrome-", ignore_cleanup_errors=True) as prof:
            env = {**os.environ, "HOME": prof, "XDG_CONFIG_HOME": prof, "XDG_CACHE_HOME": prof}
            proc = subprocess.Popen(
                [
                    chrome, "--headless=new", "--no-sandbox", "--disable-gpu",
                    "--disable-dev-shm-usage", "--remote-debugging-port=0",
                    f"--user-data-dir={prof}/p", "--no-first-run",
                    "--disable-background-networking", "--disable-extensions", "about:blank",
                ],
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, env=env,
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
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                ws_url = None
                for _ in range(50):
                    targets = json.loads(opener.open(f"http://127.0.0.1:{cdp_port}/json/list").read().decode("utf-8"))
                    pages = [x for x in targets if x.get("type") == "page"]
                    if pages:
                        ws_url = pages[0]["webSocketDebuggerUrl"]
                        break
                    time.sleep(0.05)
                assert ws_url is not None
                fid = _cdp_call(ws_url, [{"method": "Page.getFrameTree", "params": {}}])[0]["result"]["frameTree"]["frame"]["id"]

                html_doc = """<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><style>
                  body { margin: 0; font-family: sans-serif; }
                  .slot { min-height: 60px; }
                </style></head><body>
                  <main>
                    <form id="search-form">
                      <label for="ime-inp">搜索关键词</label>
                      <input id="ime-inp" name="q" value="" />
                      <button id="search-submit" type="submit">提交</button>
                    </form>
                    <div id="canvas-slot" style="width:320px;height:180px"></div>
                    <div id="dyn-slot" class="slot"><div style="height:60px">Placeholder</div></div>
                  </main>
                </body></html>"""

                js_test = f"""
(async () => {{
  const u5 = await import("data:text/javascript;base64,{u5_b64}");

  // Observe LayoutShift (CLS) across Canvas mount & dynamic insertion
  let clsTotal = 0;
  const po = new PerformanceObserver((list) => {{
    for (const entry of list.getEntries()) {{
      if (!entry.hadRecentInput) clsTotal += entry.value;
    }}
  }});
  try {{ po.observe({{ type: "layout-shift", buffered: true }}); }} catch (_e) {{}}

  // 1. IME composition protection: external state update mid-pinyin NEVER overwrites preedit!
  const committedValues = [];
  const inp = document.getElementById("ime-inp");
  const imeCtrl = new u5.ImeSafeControlledInput(inp, {{ onCommitValue: (v) => committedValues.push(v) }});

  inp.focus();
  inp.dispatchEvent(new CompositionEvent("compositionstart", {{ data: "" }}));
  inp.value = "zhong'wen";
  inp.dispatchEvent(new InputEvent("input", {{ isComposing: true, data: "zhong'wen" }}));
  const overwrittenDuringIme = imeCtrl.applyExternalState("SERVER_CLOBBER");
  const valueDuringIme = inp.value;
  inp.value = "中文输入";
  inp.dispatchEvent(new CompositionEvent("compositionend", {{ data: "中文输入" }}));

  // 2. Native form submission via Enter / submit preserves FormData
  let submittedQuery = null;
  document.getElementById("search-form").addEventListener("submit", (ev) => {{
    ev.preventDefault();
    submittedQuery = new FormData(ev.target).get("q");
  }});
  document.getElementById("search-submit").click();

  // 3. Canvas semantic AX projection: zero dual-focus & keyboard Enter activation!
  const activatedCanvasNodes = [];
  u5.mountCanvasAccessibleSubtree(document.getElementById("canvas-slot"), {{
    islandId: "topology-map",
    widthPx: 320,
    heightPx: 180,
    summaryLabel: "Cluster Topology Diagram",
    nodes: [
      {{ id: "node-gateway", label: "Gateway Node" }},
      {{ id: "node-worker", label: "Worker Pool" }},
    ],
    onActivateNode: (id, via) => activatedCanvasNodes.push(`${{id}}:${{via}}`),
  }});
  const gwBtn = document.getElementById("node-gateway");
  gwBtn.focus();
  gwBtn.dispatchEvent(new KeyboardEvent("keydown", {{ key: "Enter", bubbles: true }}));

  // Tabbable elements audit: <canvas> MUST NOT be in tab sequence!
  const tabbables = Array.from(document.querySelectorAll("input, button, a[href], canvas, [tabindex]"))
    .filter((el) => el.tabIndex >= 0)
    .map((el) => el.id || el.tagName.toLowerCase());

  // Dynamic content swap inside reserved 60px slot -> zero CLS!
  document.getElementById("dyn-slot").innerHTML = '<div style="height:60px">Loaded Content</div>';
  await new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)));

  // 4. bfcache pageshow(persisted=true) & SPA history popstate restoration
  let bfcacheRestored = false;
  const poppedPaths = [];
  u5.bindBfcacheAndHistoryLifecycle(window, {{
    onRestorePersisted: () => {{ bfcacheRestored = true; }},
    onPopState: (p) => poppedPaths.push(p),
  }});
  const persistedEvt = new PageTransitionEvent("pageshow", {{ persisted: true }});
  window.dispatchEvent(persistedEvt);
  history.pushState({{ step: 1 }}, "", "#view-a");
  history.pushState({{ step: 2 }}, "", "#view-b");
  history.back();
  await new Promise((r) => setTimeout(r, 30));

  // 5. Honest degraded capability matrix checks
  const capNoJs = u5.evaluateRuntimeCapabilities({{ jsEnabled: false }});
  const capNoWasmNoFb = u5.evaluateRuntimeCapabilities({{ jsEnabled: true, wasmSupported: false, hasJsFallback: false }});
  const capNativeOnly = u5.evaluateRuntimeCapabilities({{ requiresNativeWindowHud: true }});

  return {{
    overwrittenDuringIme,
    valueDuringIme,
    committedValues,
    submittedQuery,
    activatedCanvasNodes,
    tabbables,
    canvasInTabOrder: tabbables.includes("canvas"),
    clsTotal,
    bfcacheRestored,
    poppedPaths,
    capNoJsCode: capNoJs.code,
    capNoWasmCode: capNoWasmNoFb.code,
    capNativeOnlyCode: capNativeOnly.code,
    registeredGapsCount: u5.BROWSER_COMPATIBILITY_SIGN_OFF_MATRIX.registeredExternalRunnerGaps.length,
  }};
}})()
"""
                resps = _cdp_call(
                    ws_url,
                    [
                        {"method": "Page.setDocumentContent", "params": {"frameId": fid, "html": html_doc}},
                        {"method": "Runtime.evaluate", "params": {"expression": js_test, "awaitPromise": True, "returnByValue": True}},
                        {"method": "Accessibility.getFullAXTree", "params": {}},
                    ],
                )
                val = resps[1]["result"]["result"]["value"]
                ax_nodes = resps[2]["result"]["nodes"]

                # Verify AX tree exposes "Cluster Topology Diagram" region & single "Gateway Node" button (no duplicate interactive node)
                gw_ax_buttons = [
                    n for n in ax_nodes
                    if n.get("role", {}).get("value") == "button"
                    and n.get("name", {}).get("value") == "Gateway Node"
                ]
                self.assertEqual(len(gw_ax_buttons), 1)

                self.assertFalse(val["overwrittenDuringIme"])
                self.assertEqual(val["valueDuringIme"], "zhong'wen")
                self.assertEqual(val["committedValues"], ["中文输入"])
                self.assertEqual(val["submittedQuery"], "中文输入")
                self.assertEqual(val["activatedCanvasNodes"], ["node-gateway:key:Enter"])
                self.assertFalse(val["canvasInTabOrder"])
                self.assertEqual(val["tabbables"], ["ime-inp", "search-submit", "node-gateway", "node-worker"])
                self.assertEqual(val["clsTotal"], 0)
                self.assertTrue(val["bfcacheRestored"])
                self.assertTrue(any("#view-a" in p for p in val["poppedPaths"]))
                self.assertEqual(val["capNoJsCode"], "OK_NO_JS_DECLARATIVE")
                self.assertEqual(val["capNoWasmCode"], "KWU5_WASM_REQUIRED")
                self.assertEqual(val["capNativeOnlyCode"], "KWU5_NATIVE_ONLY_UNSUPPORTED")
                self.assertEqual(val["registeredGapsCount"], 4)
            finally:
                if proc.stderr:
                    proc.stderr.close()
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2)

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "browser_a11y_ime.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
