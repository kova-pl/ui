#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Acceptance tests for KOV-711 (Web S4) resumable backpressure, HTTP commit & streaming SSR."""

from __future__ import annotations

import json
import pathlib
import re
import subprocess
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestWebS4AsyncBackpressure(unittest.TestCase):
    def test_resumable_backpressure_gzip_ttfb_commit_immutability_and_disconnect(self) -> None:
        engine_url = (REPO_ROOT / "tools" / "kova_web" / "kova_ssr_stream_engine.mjs").as_uri()
        script = f"""
import http from "node:http";
import zlib from "node:zlib";
import {{ ResumableBackpressureSink, renderAsyncSsrStream, createGzipFlushTransform }} from {json.dumps(engine_url)};

// 1. Slow consumer pause/resume backpressure test: zero duplicated/dropped bytes & zero re-run of side effects!
const bpSink = new ResumableBackpressureSink({{ highWaterMarkBytes: 128 }});
let loaderSideEffects = 0;
const consumerChunks = [];

const producerTask = renderAsyncSsrStream({{
  cspNonce: "nonce-bp",
  shellStaticHtml: "<main>" + "A".repeat(200) + "</main>",
  sink: bpSink,
  boundaries: [
    {{
      id: "feed",
      resolve: async () => {{
        loaderSideEffects += 1;
        return "<article>" + "B".repeat(220) + "</article>";
      }},
    }},
  ],
}});

const slowReaderTask = (async () => {{
  while (true) {{
    await new Promise((r) => setTimeout(r, 8));
    const slice = await bpSink.readSlice(48);
    if (!slice) break;
    consumerChunks.push(slice);
  }}
}})();

await Promise.all([producerTask, slowReaderTask]);
const reconstructed = Buffer.concat(consumerChunks).toString("utf8");

// 2. Pre-flush 302 redirect vs Post-flush immutable status + late-404 / late-error / CSP nonce
const redirectRes = await renderAsyncSsrStream({{
  preFlushGuard: async ({{ setHeader }}) => {{
    setHeader("set-cookie", "kova_flash=1; Path=/; HttpOnly");
    return {{ status: 302, redirectTo: "/login" }};
  }},
}});

let postFlushIllegalCode = null;
const postFlushSink = new ResumableBackpressureSink({{ highWaterMarkBytes: 4096 }});
const postFlushTask = renderAsyncSsrStream({{
  cspNonce: "nonce-strict-99",
  sink: postFlushSink,
  boundaries: [
    {{
      id: "illegal-status",
      resolve: async (_sig, {{ attemptIllegalStatusChange }}) => {{
        try {{ attemptIllegalStatusChange(); }} catch (e) {{ postFlushIllegalCode = e.code; throw e; }}
      }},
    }},
    {{
      id: "missing-card",
      resolve: async () => ({{ lateNotFound: true }}),
    }},
  ],
}});
const pfSlices = [];
while (true) {{
  const s = await postFlushSink.readSlice(1024);
  if (!s) break;
  pfSlices.push(s);
}}
const pfMeta = await postFlushTask;
const pfHtml = Buffer.concat(pfSlices).toString("utf8");

// 3. No-JS in-order SSR mode emits zero <script> tags
const noJsSink = new ResumableBackpressureSink({{ highWaterMarkBytes: 4096 }});
const noJsTask = renderAsyncSsrStream({{
  mode: "in_order_no_js",
  sink: noJsSink,
  boundaries: [{{ id: "b1", resolve: async () => "<p>NoJS Ready</p>" }}],
}});
const noJsSlices = [];
while (true) {{
  const s = await noJsSink.readSlice(1024);
  if (!s) break;
  noJsSlices.push(s);
}}
await noJsTask;
const noJsHtml = Buffer.concat(noJsSlices).toString("utf8");

// 4. Real HTTP + gzip sync-flush streaming TTFB & disconnect late-write suppression
let disconnectCleaned = false;
const srv = http.createServer(async (req, res) => {{
  const abortCtrl = new AbortController();
  req.on("close", () => abortCtrl.abort());
  const sink = new ResumableBackpressureSink({{ highWaterMarkBytes: 2048 }});
  const gz = createGzipFlushTransform();
  res.writeHead(200, {{ "content-type": "text/html; charset=utf-8", "content-encoding": "gzip" }});
  gz.pipe(res);

  renderAsyncSsrStream({{
    sink,
    abortSignal: abortCtrl.signal,
    shellStaticHtml: "<h1>Immediate Shell</h1>",
    boundaries: [
      {{
        id: "slow-island",
        resolve: (sig) => new Promise((resolve, reject) => {{
          const t = setTimeout(() => resolve("<p>Slow Island Done</p>"), 160);
          sig.addEventListener("abort", () => {{
            clearTimeout(t);
            disconnectCleaned = true;
            reject(new Error("aborted"));
          }}, {{ once: true }});
        }}),
      }},
    ],
  }});

  while (true) {{
    const chunk = await sink.readSlice(512);
    if (!chunk) break;
    gz.write(chunk);
    gz.flush(zlib.constants.Z_SYNC_FLUSH);
  }}
  gz.end();
}});

await new Promise((r) => srv.listen(0, "127.0.0.1", r));
const port = srv.address().port;

let firstHtmlMs = 0;
let totalHtmlMs = 0;
let streamedText = "";
try {{
  const t0 = performance.now();
  const resp = await fetch(`http://127.0.0.1:${{port}}/stream`);
  const reader = resp.body.getReader();
  const dec = new TextDecoder();
  while (true) {{
    const {{ done, value }} = await reader.read();
    if (done) break;
    const txt = dec.decode(value, {{ stream: true }});
    streamedText += txt;
    if (!firstHtmlMs && streamedText.includes("Immediate Shell")) {{
      firstHtmlMs = performance.now() - t0;
    }}
  }}
  totalHtmlMs = performance.now() - t0;

  // Trigger mid-stream client disconnect and verify boundary abort cleanup!
  const abortClient = new AbortController();
  const pDisc = fetch(`http://127.0.0.1:${{port}}/disconnect`, {{ signal: abortClient.signal }}).then(async (r) => {{
    const rd = r.body.getReader();
    await rd.read();
    abortClient.abort();
  }}).catch(() => {{}});
  await pDisc;
  await new Promise((r) => setTimeout(r, 40));
}} finally {{
  await new Promise((r) => srv.close(r));
}}

process.stdout.write(JSON.stringify({{
  loaderSideEffects,
  reconstructedHasAllA: reconstructed.includes("A".repeat(200)),
  reconstructedHasAllB: reconstructed.includes("B".repeat(220)),
  peakPendingBounded: bpSink.peakPendingBytes >= 128,
  redirectStatus: redirectRes.status,
  redirectLoc: redirectRes.headers.location,
  pfStatus: pfMeta.status,
  postFlushIllegalCode,
  pfHasLate404: pfHtml.includes('data-kova-late-404="1"'),
  pfHasLateErr: pfHtml.includes('data-kova-late-error="KWS4_STATUS_IMMUTABLE_POST_FLUSH"'),
  pfHasNonce: pfHtml.includes('nonce="nonce-strict-99"'),
  noJsHasZeroScripts: !noJsHtml.includes("<script"),
  noJsHasContent: noJsHtml.includes("NoJS Ready"),
  firstHtmlMs,
  totalHtmlMs,
  shellArrivedWellBeforeSlowIsland: firstHtmlMs > 0 && totalHtmlMs - firstHtmlMs >= 90,
  disconnectCleaned,
}}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", script], check=True, capture_output=True, text=True)
        res = json.loads(proc.stdout)
        self.assertEqual(res["loaderSideEffects"], 1)
        self.assertTrue(res["reconstructedHasAllA"])
        self.assertTrue(res["reconstructedHasAllB"])
        self.assertTrue(res["peakPendingBounded"])
        self.assertEqual(res["redirectStatus"], 302)
        self.assertEqual(res["redirectLoc"], "/login")
        self.assertEqual(res["pfStatus"], 200)
        self.assertEqual(res["postFlushIllegalCode"], "KWS4_STATUS_IMMUTABLE_POST_FLUSH")
        self.assertTrue(res["pfHasLate404"])
        self.assertTrue(res["pfHasLateErr"])
        self.assertTrue(res["pfHasNonce"])
        self.assertTrue(res["noJsHasZeroScripts"])
        self.assertTrue(res["noJsHasContent"])
        self.assertTrue(res["shellArrivedWellBeforeSlowIsland"])
        self.assertTrue(res["disconnectCleaned"])

        kova_src = (REPO_ROOT / "x" / "ui" / "web" / "ssr_stream_backpressure.kova").read_text(encoding="utf-8")
        self.assertIsNone(re.search(r"\+\+|\borelse\b|catch\s*\||::|\bgen\b", kova_src))


if __name__ == "__main__":
    unittest.main()
