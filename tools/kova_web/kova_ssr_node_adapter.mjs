// SPDX-License-Identifier: Apache-2.0 OR MIT
// Node/Fetch ESM SSR Adapter, Per-Request Scope, Multi-Tenant Isolation & Secret Guard (KOV-710 / Web S3).

import http from "node:http";
import crypto from "node:crypto";

export class KovaSsrError extends Error {
  constructor(code, status, message) {
    super(`[${code}] ${message}`);
    this.name = "KovaSsrError";
    this.code = code;
    this.status = status;
  }
}

const MUTATING_METHODS = new Set(["POST", "PUT", "PATCH", "DELETE"]);

export function assertClientBundleFreeOfSecrets(bundleText, registeredSecretNames = []) {
  const patterns = [
    /SERVER_ONLY_[A-Z0-9_]+/,
    /__kova_server_secret\b/,
    /process\.env\.[A-Z0-9_]*SECRET[A-Z0-9_]*/,
    ...registeredSecretNames.map((n) => new RegExp(n.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"))),
  ];
  for (const pat of patterns) {
    const m = bundleText.match(pat);
    if (m) {
      throw new KovaSsrError(
        "KWS3_SERVER_SECRET_IN_CLIENT_BUNDLE",
        500,
        `forbidden server-only token '${m[0]}' detected in client bundle`
      );
    }
  }
  return true;
}

export class SsrRequestScope {
  constructor({
    requestId,
    tenantId,
    principalId = null,
    locale = "zh-CN",
    cspNonce,
    deadlineMs = 3000,
    memoryBudgetBytes = 8 * 1024 * 1024,
    parentSignal = null,
  }) {
    this.requestId = requestId || crypto.randomUUID();
    this.tenantId = String(tenantId || "public");
    this.principalId = principalId;
    this.locale = locale;
    this.cspNonce = cspNonce || crypto.randomBytes(12).toString("base64");
    this.deadlineMs = deadlineMs;
    this.memoryBudgetBytes = memoryBudgetBytes;
    this.allocatedBytes = 0;
    this.stateBag = Object.create(null);
    this.cleanups = [];
    this.closed = false;
    this.abortReason = null;
    this.controller = new AbortController();

    this._timer = setTimeout(() => {
      this.abort("KWS3_DEADLINE_EXCEEDED");
    }, deadlineMs);

    if (parentSignal) {
      if (parentSignal.aborted) {
        this.abort("KWS3_CLIENT_ABORTED");
      } else {
        const onAbort = () => this.abort("KWS3_CLIENT_ABORTED");
        parentSignal.addEventListener("abort", onAbort, { once: true });
        this.defer(() => parentSignal.removeEventListener("abort", onAbort));
      }
    }
  }

  get signal() {
    return this.controller.signal;
  }

  ensureActive() {
    if (this.closed || this.controller.signal.aborted) {
      throw new KovaSsrError(this.abortReason || "KWS3_REQUEST_ABORTED", 504, "SSR request scope is no longer active");
    }
  }

  chargeBytes(bytes) {
    this.ensureActive();
    this.allocatedBytes += bytes;
    if (this.allocatedBytes > this.memoryBudgetBytes) {
      this.abort("KWS3_MEMORY_BUDGET_EXCEEDED");
      throw new KovaSsrError("KWS3_MEMORY_BUDGET_EXCEEDED", 503, `exceeded per-request budget ${this.memoryBudgetBytes}`);
    }
  }

  defer(fn) {
    if (this.closed) {
      fn();
      return;
    }
    this.cleanups.push(fn);
  }

  abort(reason = "KWS3_REQUEST_ABORTED") {
    if (!this.abortReason) this.abortReason = reason;
    if (!this.controller.signal.aborted) {
      this.controller.abort(reason);
    }
  }

  async dispose() {
    if (this.closed) return;
    this.closed = true;
    clearTimeout(this._timer);
    while (this.cleanups.length > 0) {
      const fn = this.cleanups.pop();
      await fn();
    }
  }
}

function escapeHtml(s) {
  return String(s)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

function safeJsonStateScript(stateObj, nonce) {
  const raw = JSON.stringify(stateObj)
    .replace(/</g, "\\u003c")
    .replace(/>/g, "\\u003e")
    .replace(/&/g, "\\u0026")
    .replace(/\u2028/g, "\\u2028")
    .replace(/\u2029/g, "\\u2029");
  return `<script type="application/json" data-kova-ssr-state nonce="${escapeHtml(nonce)}">${raw}</script>`;
}

export function createKovaFetchSsrHandler(appSpec) {
  // Shared immutable public route shells are frozen so tenants can never mutate shared templates
  const frozenPublicTemplates = Object.freeze({ ...(appSpec.publicTemplates || {}) });
  const idempotencyStore = new Map();
  const metrics = { totalRequests: 0, cleanedScopes: 0, activeScopes: 0, rejectedMutations: 0 };

  async function handleFetch(request) {
    metrics.totalRequests += 1;
    const url = new URL(request.url);
    const tenantId = request.headers.get("x-kova-tenant") || "public";
    const principalId = request.headers.get("x-kova-user") || null;
    const locale = request.headers.get("accept-language")?.split(",")[0]?.trim() || "zh-CN";

    const scope = new SsrRequestScope({
      tenantId,
      principalId,
      locale,
      deadlineMs: appSpec.deadlineMs ?? 1500,
      memoryBudgetBytes: appSpec.memoryBudgetBytes ?? 4 * 1024 * 1024,
      parentSignal: request.signal,
    });
    metrics.activeScopes += 1;
    scope.defer(() => {
      metrics.activeScopes -= 1;
      metrics.cleanedScopes += 1;
    });

    const route = appSpec.routes?.[url.pathname];
    if (!route) {
      await scope.dispose();
      return new Response("Not Found", { status: 404, headers: { "content-type": "text/plain; charset=utf-8" } });
    }

    try {
      if (route.requiresAuth && !scope.principalId) {
        throw new KovaSsrError("KWS3_UNAUTHENTICATED", 401, "authentication required");
      }

      if (MUTATING_METHODS.has(request.method)) {
        const origin = request.headers.get("origin");
        const secSite = request.headers.get("sec-fetch-site");
        const expectedOrigin = `${url.protocol}//${url.host}`;
        if ((origin && origin !== expectedOrigin) || (secSite && secSite === "cross-site")) {
          metrics.rejectedMutations += 1;
          throw new KovaSsrError("KWS3_CROSS_ORIGIN_BLOCKED", 403, "Origin/Sec-Fetch-Site mismatch");
        }
        const csrfHeader = request.headers.get("x-kova-csrf");
        const expectedCsrf = `csrf-${tenantId}-${principalId || "anon"}`;
        if (!csrfHeader || csrfHeader !== expectedCsrf) {
          metrics.rejectedMutations += 1;
          throw new KovaSsrError("KWS3_CSRF_INVALID", 403, "invalid or missing CSRF token");
        }
        const idemKey = request.headers.get("idempotency-key");
        if (idemKey) {
          const scopedKey = `${tenantId}:${principalId || "anon"}:${url.pathname}:${idemKey}`;
          if (idempotencyStore.has(scopedKey)) {
            const cachedPayload = idempotencyStore.get(scopedKey);
            await scope.dispose();
            return new Response(JSON.stringify({ ...cachedPayload, replayedIdempotent: true }), {
              status: 200,
              headers: {
                "content-type": "application/json; charset=utf-8",
                "cache-control": "private, no-store",
                "x-kova-idempotent-replay": "1",
              },
            });
          }
          const bodyJson = await request.json().catch(() => ({}));
          const actionRes = await route.action(scope, bodyJson);
          idempotencyStore.set(scopedKey, actionRes);
          await scope.dispose();
          return new Response(JSON.stringify({ ...actionRes, replayedIdempotent: false }), {
            status: 200,
            headers: {
              "content-type": "application/json; charset=utf-8",
              "cache-control": "private, no-store",
            },
          });
        }
      }

      const publicShell = frozenPublicTemplates[route.templateId] || "<main>{{BODY}}</main>";
      const loaderData = route.loader ? await route.loader(scope, url) : {};
      scope.ensureActive();

      // Strip server-only fields from serialized client state snapshot
      const clientState = {};
      for (const [k, v] of Object.entries(loaderData.publicState || {})) {
        if (k.startsWith("__server") || k.toLowerCase().includes("secret")) {
          throw new KovaSsrError("KWS3_SECRET_IN_STATE", 500, `refusing to serialize secret key '${k}'`);
        }
        clientState[k] = v;
      }

      const renderedBody = route.renderHtml(scope, loaderData, escapeHtml);
      const htmlChunk1 = `<!doctype html><html lang="${escapeHtml(scope.locale)}"><head><meta charset="utf-8"><title>${escapeHtml(route.title || "Kova SSR")}</title></head><body>`;
      const htmlChunk2 = publicShell.replace("{{BODY}}", renderedBody);
      const htmlChunk3 = `${safeJsonStateScript({ tenantId: scope.tenantId, state: clientState }, scope.cspNonce)}</body></html>`;
      scope.chargeBytes(Buffer.byteLength(htmlChunk1 + htmlChunk2 + htmlChunk3));

      const enc = new TextEncoder();
      const chunks = [htmlChunk1, htmlChunk2, htmlChunk3];
      let idx = 0;
      const stream = new ReadableStream({
        pull(controller) {
          if (scope.signal.aborted) {
            controller.error(new KovaSsrError(scope.abortReason || "KWS3_ABORTED", 504, "stream aborted"));
            return;
          }
          if (idx < chunks.length) {
            controller.enqueue(enc.encode(chunks[idx++]));
          } else {
            controller.close();
            scope.dispose();
          }
        },
        cancel() {
          scope.abort("KWS3_STREAM_CANCELLED");
          return scope.dispose();
        },
      });

      const isPrivate = Boolean(scope.principalId || tenantId !== "public" || route.privateData);
      return new Response(stream, {
        status: 200,
        headers: {
          "content-type": "text/html; charset=utf-8",
          "cache-control": isPrivate ? "private, no-store" : "public, max-age=60",
          "content-security-policy": `script-src 'self' 'nonce-${scope.cspNonce}'`,
          "x-kova-tenant-echo": scope.tenantId,
        },
      });
    } catch (err) {
      await scope.dispose();
      const status = err instanceof KovaSsrError ? err.status : 500;
      const code = err instanceof KovaSsrError ? err.code : "KWS3_INTERNAL_ERROR";
      return new Response(JSON.stringify({ error: code, message: err.message }), {
        status,
        headers: { "content-type": "application/json; charset=utf-8", "cache-control": "no-store" },
      });
    }
  }

  function createNodeHttpServer() {
    return http.createServer(async (req, res) => {
      const abortCtrl = new AbortController();
      req.on("aborted", () => abortCtrl.abort());
      res.on("close", () => {
        if (!res.writableEnded) abortCtrl.abort();
      });

      const chunks = [];
      for await (const c of req) chunks.push(c);
      const rawBody = Buffer.concat(chunks);

      const fullUrl = `http://${req.headers.host || "127.0.0.1"}${req.url || "/"}`;
      const headers = new Headers();
      for (const [k, v] of Object.entries(req.headers)) {
        if (Array.isArray(v)) v.forEach((item) => headers.append(k, item));
        else if (v !== undefined) headers.set(k, v);
      }

      const webReq = new Request(fullUrl, {
        method: req.method || "GET",
        headers,
        body: MUTATING_METHODS.has(req.method || "GET") && rawBody.length > 0 ? rawBody : undefined,
        signal: abortCtrl.signal,
      });

      const webResp = await handleFetch(webReq);
      res.statusCode = webResp.status;
      webResp.headers.forEach((v, k) => res.setHeader(k, v));
      if (!webResp.body) {
        res.end();
        return;
      }
      const reader = webResp.body.getReader();
      try {
        while (true) {
          const { done, value } = await reader.read();
          if (done) break;
          res.write(Buffer.from(value));
        }
        res.end();
      } catch (_e) {
        await reader.cancel().catch(() => {});
        res.destroy();
      }
    });
  }

  return { handleFetch, createNodeHttpServer, metrics };
}
