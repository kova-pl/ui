#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-707 (Web U4) versioned DTO, XSS-safe script, DOM takeover & lifecycle."""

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


class TestWebU4StateTakeover(unittest.TestCase):
    def test_dto_roundtrip_xss_escape_dom_takeover_fragment_fences_and_disposal_in_chromium(self) -> None:
        chrome = shutil.which("chromium")
        self.assertIsNotNone(chrome)
        assert chrome is not None
        u4_b64 = base64.b64encode((REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-state-takeover.mjs").read_bytes()).decode("ascii")

        with tempfile.TemporaryDirectory(prefix="kov707-chrome-", ignore_cleanup_errors=True) as prof:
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

                html_doc = """<!doctype html><html><body>
                  <div data-kova-boundary="search-box">
                    <input id="q-inp" value="server-init" />
                  </div>
                  <div data-kova-boundary="rec-panel">Skeleton...</div>
                  <div id="embed-target"></div>
                </body></html>"""

                js_test = f"""
(async () => {{
  const u4 = await import("data:text/javascript;base64,{u4_b64}");

  const complexDto = {{
    orderId: 9007199254740999n,
    digest: new Uint8Array([0, 255, 16, 42]),
    status: u4.makeEnum("OrderStatus", "Settled", {{ feeCents: 120n }}),
    nestedSomeNone: u4.makeOptionSome(u4.OPTION_NONE),
    maliciousText: "</script><script>window.__xss=1</script><!--\\u2028",
  }};
  const encoded = u4.encodeWireDto(complexDto, {{ buildId: "bld-u4", stateSchemaHash: "sch-u4" }});
  const scriptHtml = u4.embedWireDtoHtmlScript(encoded, {{ scriptId: "state-json", cspNonce: "n-1" }});
  document.getElementById("embed-target").innerHTML = scriptHtml;
  const parsedFromDom = JSON.parse(document.getElementById("state-json").textContent);
  const decoded = u4.decodeWireDto(parsedFromDom, {{ buildId: "bld-u4", stateSchemaHash: "sch-u4" }});

  const cyc = {{ a: 1 }}; cyc.self = cyc;
  const rejectedCodes = [];
  for (const bad of [cyc, {{ fn: () => 1 }}, {{ task: Promise.resolve(1) }}, {{ sec: u4.markServerSecret("tok") }}]) {{
    try {{ u4.encodeWireDto(bad, {{ buildId: "bld-u4", stateSchemaHash: "sch-u4" }}); }}
    catch (e) {{ rejectedCodes.push(e.code); }}
  }}

  const qInp = document.getElementById("q-inp");
  qInp.focus();
  qInp.value = "用户提前输入zhongwen";
  qInp.setSelectionRange(2, 6);

  const coord = new u4.BoundaryTakeoverCoordinator({{
    document,
    buildId: "bld-u4",
    stateSchemaHash: "sch-u4",
    routeGeneration: 1,
  }});
  const taken = coord.takeoverExistingDom("search-box", encoded, {{ imeComposingIds: new Set(["q-inp"]) }});

  const fragEnv1 = u4.encodeWireDto({{ items: ["A", "B"] }}, {{ buildId: "bld-u4", stateSchemaHash: "sch-u4" }});
  const m2 = coord.mountDynamicFragment({{
    boundaryId: "rec-panel", buildId: "bld-u4", stateSchemaHash: "sch-u4",
    routeGeneration: 1, fragmentSeq: 2, html: "<ul><li>Fresh-2</li></ul>", stateEnvelope: fragEnv1,
  }});
  const mDup = coord.mountDynamicFragment({{
    boundaryId: "rec-panel", buildId: "bld-u4", stateSchemaHash: "sch-u4",
    routeGeneration: 1, fragmentSeq: 1, html: "<ul><li>Stale-1</li></ul>", stateEnvelope: fragEnv1,
  }});
  const mSkew = coord.mountDynamicFragment({{
    boundaryId: "rec-panel", buildId: "bld-OLD", stateSchemaHash: "sch-u4",
    routeGeneration: 1, fragmentSeq: 3, html: "<ul><li>Skew</li></ul>", stateEnvelope: fragEnv1,
  }});

  let workerTerminated = false;
  let wasmSessionDisposed = false;
  taken.scope.addInterval(() => {{}}, 5000);
  taken.scope.listen(qInp, "input", () => {{}});
  taken.scope.trackWorker({{ terminate: () => {{ workerTerminated = true; }} }});
  taken.scope.trackWasmSession({{ dispose: () => {{ wasmSessionDisposed = true; }} }});

  const scopeRef = taken.scope;
  coord.advanceRouteGeneration();

  const mLateAfterCancel = coord.mountDynamicFragment({{
    boundaryId: "rec-panel", buildId: "bld-u4", stateSchemaHash: "sch-u4",
    routeGeneration: 1, fragmentSeq: 4, html: "<ul><li>LateCanceled</li></ul>", stateEnvelope: fragEnv1,
  }});

  return {{
    xssTriggered: Boolean(window.__xss),
    scriptContainsRawClosingTag: scriptHtml.includes("</script><script>"),
    bigIntOk: decoded.orderId === 9007199254740999n,
    bytesOk: Array.from(decoded.digest).join(",") === "0,255,16,42",
    enumOk: decoded.status.variant === "Settled" && decoded.status.payload.feeCents === 120n,
    nestedOptOk: decoded.nestedSomeNone.variant === "Some" && decoded.nestedSomeNone.value.variant === "None",
    rejectedCodes,
    preservedInput: taken.state.__preservedUserInputs["q-inp"],
    liveInputStillIntact: qInp.value === "用户提前输入zhongwen" && document.activeElement === qInp,
    m2Mounted: m2.mounted,
    mDupCode: mDup.code,
    mSkewCode: mSkew.code,
    mLateCode: mLateAfterCancel.code,
    recPanelHtml: document.querySelector('[data-kova-boundary="rec-panel"]').innerHTML,
    disposeStats: scopeRef.stats,
    workerTerminated,
    wasmSessionDisposed,
  }};
}})()
"""
                resps = _cdp_call(
                    ws_url,
                    [
                        {"method": "Page.setDocumentContent", "params": {"frameId": fid, "html": html_doc}},
                        {"method": "Runtime.evaluate", "params": {"expression": js_test, "awaitPromise": True, "returnByValue": True}},
                    ],
                )
                val = resps[1]["result"]["result"]["value"]
                self.assertFalse(val["xssTriggered"])
                self.assertFalse(val["scriptContainsRawClosingTag"])
                self.assertTrue(val["bigIntOk"])
                self.assertTrue(val["bytesOk"])
                self.assertTrue(val["enumOk"])
                self.assertTrue(val["nestedOptOk"])
                self.assertEqual(
                    val["rejectedCodes"],
                    [
                        "KWU4_CYCLE_DETECTED",
                        "KWU4_UNSERIALIZABLE_TYPE",
                        "KWU4_UNSERIALIZABLE_TYPE",
                        "KWU4_SERVER_SECRET_FORBIDDEN",
                    ],
                )
                self.assertEqual(val["preservedInput"]["value"], "用户提前输入zhongwen")
                self.assertEqual(val["preservedInput"]["selectionStart"], 2)
                self.assertEqual(val["preservedInput"]["selectionEnd"], 6)
                self.assertTrue(val["preservedInput"]["imeComposing"])
                self.assertTrue(val["liveInputStillIntact"])
                self.assertTrue(val["m2Mounted"])
                self.assertEqual(val["mDupCode"], "KWU4_DUPLICATE_OR_OUT_OF_ORDER")
                self.assertEqual(val["mSkewCode"], "KWU4_ASSET_STATE_SKEW")
                self.assertEqual(val["mLateCode"], "KWU4_STALE_GENERATION")
                self.assertEqual(val["recPanelHtml"], "<ul><li>Fresh-2</li></ul>")
                self.assertEqual(val["disposeStats"], {"timersCleared": 1, "listenersRemoved": 1, "workersTerminated": 1, "wasmSessionsDisposed": 1})
                self.assertTrue(val["workerTerminated"])
                self.assertTrue(val["wasmSessionDisposed"])
            finally:
                if proc.stderr:
                    proc.stderr.close()
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2)

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "state_transfer.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
