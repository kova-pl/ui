#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-705 (Web U3) progressive activation, early events & error recovery in Chromium."""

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


class TestWebU3EarlyEvents(unittest.TestCase):
    def test_pre_bootstrap_loading_active_gesture_fence_overflow_and_error_recovery_in_chromium(self) -> None:
        chrome = shutil.which("chromium")
        self.assertIsNotNone(chrome)
        assert chrome is not None
        u3_b64 = base64.b64encode((REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-early-events.mjs").read_bytes()).decode("ascii")

        with tempfile.TemporaryDirectory(prefix="kov705-chrome-", ignore_cleanup_errors=True) as prof:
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
                  <section id="checkout-island">
                    <form id="order-form">
                      <input id="note-inp" value="" />
                      <button id="submit-btn" type="submit">Pay</button>
                    </form>
                    <output id="saved-note"></output>
                  </section>
                  <section id="broken-island"></section>
                </body></html>"""

                js_test = f"""
(async () => {{
  const {{ ProgressiveIslandController }} = await import("data:text/javascript;base64,{u3_b64}");
  const telemetry = [];
  let submitExecCount = 0;

  const island = new ProgressiveIslandController({{
    islandId: "checkout",
    rootElement: document.getElementById("checkout-island"),
    strategy: "interaction",
    maxQueueSize: 4,
    loadHandlers: async () => {{
      await new Promise((r) => setTimeout(r, 45));
      return {{
        onInput: ({{ value }}) => {{ document.getElementById("saved-note").textContent = value; }},
        onSubmit: ({{ idempotencyToken }}) => {{ submitExecCount += 1; return idempotencyToken; }},
        onOpenPopup: () => "opened",
      }};
    }},
    onTelemetry: (t) => telemetry.push(t),
  }});

  const inp = document.getElementById("note-inp");
  inp.focus();
  inp.value = "K";
  const q1 = await island.dispatchEvent(new Event("input"), "onInput", {{ target: inp }});
  inp.value = "Kova订单";
  inp.setSelectionRange(2, 4);
  const q2 = await island.dispatchEvent(new Event("input"), "onInput", {{ target: inp }});

  const sub1 = await island.dispatchEvent(new Event("submit", {{ cancelable: true }}), "onSubmit", {{ idempotencyToken: "idem-pay-1" }});
  const sub2 = await island.dispatchEvent(new Event("submit", {{ cancelable: true }}), "onSubmit", {{ idempotencyToken: "idem-pay-1" }});
  const popQueued = await island.dispatchEvent(new Event("click"), "onOpenPopup", {{ requiresUserGesture: true }});

  await q1.waitActionComplete();
  const noteAfterEarlyReplay = document.getElementById("saved-note").textContent;
  const subDone = await sub1.waitActionComplete();
  const popDone = await popQueued.waitActionComplete();

  inp.value = "Kova订单-已确认";
  const activeRes = await island.dispatchEvent(new Event("input"), "onInput", {{ target: inp }});

  const broken = new ProgressiveIslandController({{
    islandId: "broken",
    rootElement: document.getElementById("broken-island"),
    maxQueueSize: 1,
    loadHandlers: async () => {{ const err = new Error("503 chunk unavailable"); err.code = "KWU3_CHUNK_503"; throw err; }},
  }});
  await broken.activate();
  const brokenBannerCode = document.querySelector('#broken-island [role="alert"]')?.getAttribute("data-kova-error-code");

  island.dispose();
  const afterDispose = await island.dispatchEvent(new Event("click"), "onInput", {{ target: inp }});

  return {{
    q1Status: q1.status,
    q2Status: q2.status,
    noteAfterEarlyReplay,
    sub2Status: sub2.status,
    submitExecCount,
    subFirstActionCompleteMs: subDone.firstActionCompleteMs,
    popBlockedCode: popDone.code,
    savedNoteText: document.getElementById("saved-note").textContent,
    focusPreserved: document.activeElement === inp,
    activeStatus: activeRes.status,
    activeMetricsRecorded: typeof activeRes.inpMs === "number" && typeof activeRes.firstActionCompleteMs === "number",
    brokenState: broken.state,
    brokenBannerCode,
    afterDisposeStatus: afterDispose.status,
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
                self.assertEqual(val["q1Status"], "queued")
                self.assertEqual(val["q2Status"], "coalesced")
                self.assertEqual(val["noteAfterEarlyReplay"], "Kova订单")
                self.assertEqual(val["sub2Status"], "deduplicated_submit")
                self.assertEqual(val["submitExecCount"], 1)
                self.assertGreaterEqual(val["subFirstActionCompleteMs"], 30)
                self.assertEqual(val["popBlockedCode"], "KWU3_USER_GESTURE_REQUIRED")
                self.assertEqual(val["savedNoteText"], "Kova订单-已确认")
                self.assertTrue(val["focusPreserved"])
                self.assertEqual(val["activeStatus"], "completed")
                self.assertTrue(val["activeMetricsRecorded"])
                self.assertEqual(val["brokenState"], "Failed")
                self.assertEqual(val["brokenBannerCode"], "KWU3_CHUNK_503")
                self.assertEqual(val["afterDisposeStatus"], "disposed")
            finally:
                if proc.stderr:
                    proc.stderr.close()
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2)

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "progressive_activation.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
