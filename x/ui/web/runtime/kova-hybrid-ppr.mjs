// SPDX-License-Identifier: Apache-2.0 OR MIT
// Hybrid Static Shell + Async SSR Boundary Assembler, CDN Island Option, SPA Takeover
// & Static-Host Deployment Capability Gate (KOV-713 / Web S6).

import http from "node:http";
import { ResumableBackpressureSink } from "../../../../tools/kova_web/kova_ssr_stream_engine.mjs";
import { LayeredCacheCoordinator } from "../../../../tools/kova_web/kova_ssr_cache_coordinator.mjs";
import { encodeWireDto, embedWireDtoHtmlScript } from "./kova-state-takeover.mjs";

export class KovaHybridDeployError extends Error {
  constructor(code, message) {
    super(`[${code}] ${message}`);
    this.name = "KovaHybridDeployError";
    this.code = code;
  }
}

export function verifyStaticHostCapability(routes, hostProfile) {
  for (const r of routes) {
    if ((r.mode === "ssr" || (r.dynamicBoundaries && r.dynamicBoundaries.length > 0)) && hostProfile.kind === "pure_static_host") {
      if (!hostProfile.externalDynamicIslandOrigin) {
        throw new KovaHybridDeployError(
          "KWS6_DYNAMIC_HOST_REQUIRED",
          `route '${r.path}' contains dynamic SSR boundaries and cannot be deployed as shell-only onto pure_static_host`
        );
      }
    }
  }
  return { ok: true };
}

function esc(s) {
  return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");
}

export function createThreeModeHybridServer({
  buildId = "bld-s6-v2",
  prevBuildId = "bld-s6-v1",
  stateSchemaHash = "schema-s6-v2",
  basePath = "",
}) {
  const cache = new LayeredCacheCoordinator({ retentionGenerations: 2 });
  cache.registerDeployment({
    buildId: prevBuildId,
    stateSchemaHash: "schema-s6-v1",
    assets: { "/assets/kova-legacy-v1.mjs": "export const legacy = 1;" },
  });
  cache.registerDeployment({
    buildId,
    stateSchemaHash,
    assets: { "/assets/kova-app-v2.mjs": "export const current = 2;" },
  });

  let activeDisconnectCleanups = 0;

  const server = http.createServer(async (req, res) => {
    const url = new URL(req.url || "/", `http://${req.headers.host || "127.0.0.1"}`);
    const pathname = basePath && url.pathname.startsWith(basePath) ? url.pathname.slice(basePath.length) || "/" : url.pathname;
    const noJs = url.searchParams.get("nojs") === "1";
    const delivery = url.searchParams.get("delivery") || "stream"; // "stream" | "cdn_island"
    const tenant = req.headers["x-kova-tenant"] || "public";
    const cspNonce = "s6-nonce-fixed";

    // Retained N / N-1 hashed assets endpoint
    if (pathname.startsWith("/assets/")) {
      const hit = cache.serveRetainedAsset(pathname);
      res.writeHead(hit.status, hit.headers);
      res.end(hit.body || "");
      return;
    }

    // Optional CDN static-shell follow-up dynamic island JSON/HTML endpoint
    if (pathname === "/_kova/island") {
      const bid = url.searchParams.get("id") || "metrics";
      const dto = encodeWireDto({ boundaryId: bid, tenant, liveMetric: 98n }, { buildId, stateSchemaHash });
      res.writeHead(200, {
        "content-type": "application/json; charset=utf-8",
        "cache-control": tenant !== "public" ? "private, no-store" : "public, max-age=10",
      });
      res.end(JSON.stringify({ html: `<div data-lcp-dynamic="1" style="height:80px">CDN Island (${esc(tenant)})</div>`, stateEnvelope: dto }));
      return;
    }

    // Mode 1: Pure deterministic SSG route (`/docs`) — zero <script> tags, public immutable/SWR cache
    if (pathname === "/docs") {
      res.writeHead(200, {
        "content-type": "text/html; charset=utf-8",
        "cache-control": "public, max-age=300, stale-while-revalidate=60",
      });
      res.end('<!doctype html><html lang="zh-CN" data-mode="ssg"><head><meta charset="utf-8"><title>Docs SSG</title></head><body><main><h1>Static Docs</h1><a id="to-spa" href="/studio">Open Studio</a></main></body></html>');
      return;
    }

    // Mode 3: Pure SPA shell route (`/studio`)
    if (pathname === "/studio") {
      res.writeHead(200, {
        "content-type": "text/html; charset=utf-8",
        "cache-control": "public, max-age=60",
        "content-security-policy": `script-src 'self' 'nonce-${cspNonce}'`,
      });
      res.end(`<!doctype html><html lang="zh-CN" data-mode="spa"><head><meta charset="utf-8"><title>Studio SPA</title></head><body><div id="spa-root" data-kova-spa-ready="1">Studio Workspace</div></body></html>`);
      return;
    }

    // Mode 2: Hybrid Static Shell + Independent Async SSR Boundaries (`/dashboard`)
    if (pathname === "/dashboard") {
      const slowMs = Number(url.searchParams.get("slow_ms") || "220");
      const triggerLateErr = url.searchParams.get("late_err") === "1";
      const isPrivate = tenant !== "public";
      const abortCtrl = new AbortController();
      req.on("close", () => {
        if (!res.writableEnded) abortCtrl.abort();
      });

      const sink = new ResumableBackpressureSink({ highWaterMarkBytes: 4096 });
      res.writeHead(200, {
        "content-type": "text/html; charset=utf-8",
        "cache-control": isPrivate ? "private, no-store" : "public, max-age=30, stale-while-revalidate=30",
        "content-security-policy": `script-src 'self' 'nonce-${cspNonce}'`,
        "x-accel-buffering": "no",
      });

      const shellStateDto = encodeWireDto({ route: "/dashboard", tenant, navReady: true }, { buildId, stateSchemaHash });
      const shellStateScript = noJs ? "" : embedWireDtoHtmlScript(shellStateDto, { scriptId: "kova-shell-state", cspNonce });

      if (delivery === "cdn_island") {
        // Emit static shell only with fixed-dimension placeholder for client CDN island fetch
        res.end(
          `<!doctype html><html lang="zh-CN" data-mode="hybrid-cdn"><head><meta charset="utf-8"><title>Hybrid CDN</title></head><body>` +
          `<header id="static-shell-key">Static Key Content Ready</header>` +
          `<section id="kov-b-hero" data-kova-boundary="hero" style="height:80px">Loading Island...</section>` +
          `${shellStateScript}</body></html>`
        );
        return;
      }

      if (noJs) {
        // Declarative no-JS fallback waits in-order and emits zero <script>
        await new Promise((r) => setTimeout(r, Math.min(slowMs, 60)));
        res.end(
          `<!doctype html><html lang="zh-CN" data-mode="hybrid-nojs"><head><meta charset="utf-8"><title>Hybrid NoJS</title></head><body>` +
          `<header id="static-shell-key">Static Key Content Ready</header>` +
          `<section id="kov-b-hero" style="height:80px">Declarative Dynamic Content (${esc(tenant)})</section>` +
          `</body></html>`
        );
        return;
      }

      // Default Same-Response Streaming: Flush Static Shell IMMEDIATELY before 200ms/1000ms slow boundary!
      const swapRuntime = `<script nonce="${cspNonce}">window.__kovaLcpMarks={shellAt:performance.now()};function __kovaMountS6(id,tplId,stateId){var h=document.getElementById("kov-b-"+id),t=document.getElementById(tplId);if(h&&t){h.replaceChildren(t.content.cloneNode(true));h.setAttribute("data-kova-resolved","1");if(h.querySelector("[data-lcp-dynamic]")){window.__kovaLcpMarks.dynamicLcpAt=performance.now();}}}</script>`;
      res.write(
        `<!doctype html><html lang="zh-CN" data-mode="hybrid-stream"><head><meta charset="utf-8"><title>Hybrid Stream</title></head><body>` +
        `<header id="static-shell-key">Static Key Content Ready</header>` +
        `<nav><a id="spa-nav-link" href="/studio">Enter SPA</a></nav>` +
        `<section id="kov-b-hero" data-kova-boundary="hero" style="height:80px"><div style="height:80px">Skeleton Placeholder</div></section>` +
        `${shellStateScript}${swapRuntime}`
      );

      await new Promise((resolve) => {
        const timer = setTimeout(async () => {
          if (abortCtrl.signal.aborted || res.destroyed) {
            resolve();
            return;
          }
          if (triggerLateErr) {
            res.write(
              `<template id="tpl-hero"><div role="alert" data-kova-late-error="KWS6_UPSTREAM_TIMEOUT" style="height:80px">Fallback boundary notice</div></template>` +
              `<script nonce="${cspNonce}">__kovaMountS6("hero","tpl-hero");</script></body></html>`
            );
          } else {
            const dynDto = encodeWireDto({ tenant, metricValue: 2026n }, { buildId, stateSchemaHash });
            const dynScript = embedWireDtoHtmlScript(dynDto, { scriptId: "kova-state-hero", cspNonce });
            res.write(
              `${dynScript}<template id="tpl-hero"><div data-lcp-dynamic="1" style="height:80px">Live Dynamic Hero (${esc(tenant)})</div></template>` +
              `<script nonce="${cspNonce}">__kovaMountS6("hero","tpl-hero","kova-state-hero");</script></body></html>`
            );
          }
          res.end();
          resolve();
        }, slowMs);

        abortCtrl.signal.addEventListener(
          "abort",
          () => {
            clearTimeout(timer);
            activeDisconnectCleanups += 1;
            sink.close();
            resolve();
          },
          { once: true }
        );
      });
      return;
    }

    res.writeHead(404);
    res.end("Not Found");
  });

  return { server, cache, getDisconnectCleanups: () => activeDisconnectCleanups };
}
