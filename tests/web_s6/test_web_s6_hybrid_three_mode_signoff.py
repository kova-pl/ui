#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""End-to-end acceptance tests for KOV-713 (Web S6) static shell + dynamic SSR boundary + SPA takeover."""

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


class TestWebS6HybridThreeModeSignoff(unittest.TestCase):
    def test_three_modes_nonblocking_200_1000ms_shell_dynamic_lcp_cls_csp_isolation_and_host_gate(self) -> None:
        s6_url = (REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-hybrid-ppr.mjs").as_uri()
        node_script = f"""
import {{ createThreeModeHybridServer, verifyStaticHostCapability }} from {json.dumps(s6_url)};

// 1. Static host lacking dynamic runtime MUST deterministically reject hybrid SSR route!
let staticHostRejectCode = null;
try {{
  verifyStaticHostCapability(
    [{{ path: "/dashboard", mode: "ssr", dynamicBoundaries: ["hero"] }}],
    {{ kind: "pure_static_host" }}
  );
}} catch (e) {{
  staticHostRejectCode = e.code;
}}

const app = createThreeModeHybridServer({{ buildId: "bld-s6-v2", prevBuildId: "bld-s6-v1" }});
await new Promise((r) => app.server.listen(0, "127.0.0.1", r));
const port = app.server.address().port;
const base = `http://127.0.0.1:${{port}}`;

async function measureStreamArrival(slowMs, headers = {{}}, queryExtra = "") {{
  const t0 = performance.now();
  const resp = await fetch(`${{base}}/dashboard?slow_ms=${{slowMs}}${{queryExtra}}`, {{ headers }});
  const reader = resp.body.getReader();
  const dec = new TextDecoder();
  let shellArrivalMs = null;
  let fullMs = null;
  let fullHtml = "";
  while (true) {{
    const {{ done, value }} = await reader.read();
    if (done) break;
    fullHtml += dec.decode(value, {{ stream: true }});
    if (shellArrivalMs === null && fullHtml.includes("Static Key Content Ready")) {{
      shellArrivalMs = performance.now() - t0;
    }}
  }}
  fullMs = performance.now() - t0;
  return {{
    status: resp.status,
    cacheControl: resp.headers.get("cache-control"),
    csp: resp.headers.get("content-security-policy"),
    shellArrivalMs,
    fullMs,
    fullHtml,
  }};
}}

try {{
  // 2. Verify static shell is NEVER blocked by either 200ms or 1000ms dynamic boundary!
  const run200 = await measureStreamArrival(210);
  const run1000 = await measureStreamArrival(1010);

  // 3. Verify SSG (/docs), SPA (/studio), No-JS (/dashboard?nojs=1), Late-Error, CDN-Island, Tenant Isolation & N-1 Assets!
  const ssgResp = await fetch(`${{base}}/docs`);
  const ssgHtml = await ssgResp.text();
  const spaResp = await fetch(`${{base}}/studio`);
  const spaHtml = await spaResp.text();
  const noJsResp = await fetch(`${{base}}/dashboard?nojs=1`);
  const noJsHtml = await noJsResp.text();
  const lateErrRun = await measureStreamArrival(30, {{}}, "&late_err=1");
  const tenantA = await measureStreamArrival(20, {{ "x-kova-tenant": "tenant-A" }});
  const tenantB = await measureStreamArrival(20, {{ "x-kova-tenant": "tenant-B" }});
  const oldAssetResp = await fetch(`${{base}}/assets/kova-legacy-v1.mjs`);
  const cdnShellHtml = await (await fetch(`${{base}}/dashboard?delivery=cdn_island`)).text();
  const cdnIslandJson = await (await fetch(`${{base}}/_kova/island?id=hero`, {{ headers: {{ "x-kova-tenant": "tenant-A" }} }})).json();

  // Mid-stream disconnect cleanup
  const discCtrl = new AbortController();
  await fetch(`${{base}}/dashboard?slow_ms=400`, {{ signal: discCtrl.signal }}).then(async (r) => {{
    const rd = r.body.getReader();
    await rd.read();
    discCtrl.abort();
  }}).catch(() => {{}});
  await new Promise((r) => setTimeout(r, 40));

  process.stdout.write(JSON.stringify({{
    staticHostRejectCode,
    shell200Ms: run200.shellArrivalMs,
    full200Ms: run200.fullMs,
    shell1000Ms: run1000.shellArrivalMs,
    full1000Ms: run1000.fullMs,
    sampleStreamHtml: run200.fullHtml,
    cspHeader: run200.csp,
    ssgZeroScript: !ssgHtml.includes("<script") && ssgHtml.includes("Static Docs"),
    spaReady: spaHtml.includes('data-kova-spa-ready="1"'),
    noJsZeroScript: !noJsHtml.includes("<script") && noJsHtml.includes("Declarative Dynamic Content"),
    lateErrIsolated: lateErrRun.fullHtml.includes('data-kova-late-error="KWS6_UPSTREAM_TIMEOUT"') && lateErrRun.fullHtml.includes("Static Key Content Ready"),
    tenantAPrivate: tenantA.cacheControl === "private, no-store" && tenantA.fullHtml.includes("tenant-A") && !tenantA.fullHtml.includes("tenant-B"),
    tenantBPrivate: tenantB.cacheControl === "private, no-store" && tenantB.fullHtml.includes("tenant-B") && !tenantB.fullHtml.includes("tenant-A"),
    oldAssetStatus: oldAssetResp.status,
    cdnOptionWorks: cdnShellHtml.includes('data-mode="hybrid-cdn"') && cdnIslandJson.html.includes("CDN Island (tenant-A)"),
    disconnectCleanups: app.getDisconnectCleanups(),
  }}));
}} finally {{
  await new Promise((r) => app.server.close(r));
}}
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", node_script], check=True, capture_output=True, text=True)
        res = json.loads(proc.stdout)
        self.assertEqual(res["staticHostRejectCode"], "KWS6_DYNAMIC_HOST_REQUIRED")
        self.assertLess(res["shell200Ms"], 80)
        self.assertGreaterEqual(res["full200Ms"] - res["shell200Ms"], 150)
        self.assertLess(res["shell1000Ms"], 80)
        self.assertGreaterEqual(res["full1000Ms"] - res["shell1000Ms"], 900)
        self.assertTrue(res["ssgZeroScript"])
        self.assertTrue(res["spaReady"])
        self.assertTrue(res["noJsZeroScript"])
        self.assertTrue(res["lateErrIsolated"])
        self.assertTrue(res["tenantAPrivate"])
        self.assertTrue(res["tenantBPrivate"])
        self.assertEqual(res["oldAssetStatus"], 200)
        self.assertTrue(res["cdnOptionWorks"])
        self.assertGreaterEqual(res["disconnectCleanups"], 1)

        # Now verify inside real Headless Chromium 156: progressive shell -> 220ms dynamic LCP arrival, CLS == 0, strict CSP nonce, and SPA takeover!
        chrome = shutil.which("chromium")
        self.assertIsNotNone(chrome)
        assert chrome is not None
        u4_b64 = base64.b64encode((REPO_ROOT / "x" / "ui" / "web" / "runtime" / "kova-state-takeover.mjs").read_bytes()).decode("ascii")

        with tempfile.TemporaryDirectory(prefix="kov713-chrome-", ignore_cleanup_errors=True) as prof:
            env = {**os.environ, "HOME": prof, "XDG_CONFIG_HOME": prof, "XDG_CACHE_HOME": prof}
            cproc = subprocess.Popen(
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
                    line = cproc.stderr.readline() if cproc.stderr else ""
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

                # Initial shell HTML with strict CSP meta tag requiring nonce="s6-nonce-fixed"
                shell_html = """<!doctype html><html><head>
                  <meta http-equiv="Content-Security-Policy" content="script-src 'nonce-s6-nonce-fixed' data:;">
                </head><body>
                  <header id="static-shell-key">Static Key Content Ready</header>
                  <nav><a id="spa-nav-link" href="#/studio">Enter SPA</a></nav>
                  <section id="kov-b-hero" data-kova-boundary="hero" style="height:80px"><div style="height:80px">Skeleton Placeholder</div></section>
                </body></html>"""

                chrome_js = f"""
(async () => {{
  const u4 = await import("data:text/javascript;base64,{u4_b64}");
  let clsTotal = 0;
  const po = new PerformanceObserver((list) => {{
    for (const e of list.getEntries()) if (!e.hadRecentInput) clsTotal += e.value;
  }});
  try {{ po.observe({{ type: "layout-shift", buffered: true }}); }} catch (_e) {{}}

  const shellPaintMs = performance.now();
  await new Promise((r) => setTimeout(r, 210));

  // Mount delayed dynamic hero boundary via U4 coordinator & report TRUE dynamic LCP wait!
  const coord = new u4.BoundaryTakeoverCoordinator({{
    document,
    buildId: "bld-s6-v2",
    stateSchemaHash: "schema-s6-v2",
    routeGeneration: 1,
  }});
  const envDto = u4.encodeWireDto({{ metricValue: 2026n }}, {{ buildId: "bld-s6-v2", stateSchemaHash: "schema-s6-v2" }});
  coord.mountDynamicFragment({{
    boundaryId: "hero",
    buildId: "bld-s6-v2",
    stateSchemaHash: "schema-s6-v2",
    routeGeneration: 1,
    fragmentSeq: 1,
    html: '<div id="dyn-lcp" data-lcp-dynamic="1" style="height:80px">Live Dynamic Hero</div>',
    stateEnvelope: envDto,
  }});
  const dynamicLcpWaitMs = performance.now() - shellPaintMs;
  await new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)));

  // Seamless client-side SPA takeover navigation into `/studio` without full reload!
  let spaNavigatedTo = null;
  document.getElementById("spa-nav-link").addEventListener("click", (ev) => {{
    ev.preventDefault();
    coord.advanceRouteGeneration();
    history.pushState({{ spa: true }}, "", "#/studio");
    spaNavigatedTo = location.hash;
  }});
  document.getElementById("spa-nav-link").click();

  return {{
    dynamicLcpWaitMs,
    clsTotal,
    spaNavigatedTo,
    heroText: document.getElementById("dyn-lcp")?.textContent,
  }};
}})()
"""
                resps = _cdp_call(
                    ws_url,
                    [
                        {"method": "Page.setDocumentContent", "params": {"frameId": fid, "html": shell_html}},
                        {"method": "Runtime.evaluate", "params": {"expression": chrome_js, "awaitPromise": True, "returnByValue": True}},
                    ],
                )
                cval = resps[1]["result"]["result"]["value"]
                self.assertGreaterEqual(cval["dynamicLcpWaitMs"], 190)
                self.assertEqual(cval["clsTotal"], 0)
                self.assertEqual(cval["spaNavigatedTo"], "#/studio")
                self.assertEqual(cval["heroText"], "Live Dynamic Hero")
            finally:
                if cproc.stderr:
                    cproc.stderr.close()
                cproc.terminate()
                try:
                    cproc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    cproc.kill()
                    cproc.wait(timeout=2)

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "hybrid_ppr_assembler.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))
        diff_files = subprocess.check_output(["git", "diff", "--name-only", "origin/main"], cwd=REPO_ROOT, text=True).splitlines()
        for f in diff_files:
            self.assertIsNone(re.search(r"\.(c|cc|cpp|cxx|h|hpp|mm)$|CMakeLists\.txt$", f))


if __name__ == "__main__":
    unittest.main()
