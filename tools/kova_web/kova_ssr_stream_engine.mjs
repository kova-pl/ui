// SPDX-License-Identifier: Apache-2.0 OR MIT
// Async SSR Boundary Stream Engine, Resumable Backpressure Sink & HTTP Commit Protocol (KOV-711 / Web S4).

import zlib from "node:zlib";

export class ResumableBackpressureSink {
  constructor({ highWaterMarkBytes = 1024 } = {}) {
    this.highWaterMarkBytes = highWaterMarkBytes;
    this.queue = [];
    this.pendingBytes = 0;
    this.peakPendingBytes = 0;
    this.closed = false;
    this.sequenceNo = 0;
    this.blockedLateWrites = 0;
    this._drainWaiters = [];
    this._pullWaiter = null;
  }

  writeChunk(bytesOrStr) {
    if (this.closed) {
      this.blockedLateWrites += 1;
      return { state: "Closed", cursor: this.sequenceNo, pendingBytes: this.pendingBytes };
    }
    const buf = typeof bytesOrStr === "string" ? Buffer.from(bytesOrStr, "utf8") : Buffer.from(bytesOrStr);
    const seq = ++this.sequenceNo;
    this.queue.push({ seq, buf, offset: 0 });
    this.pendingBytes += buf.length;
    if (this.pendingBytes > this.peakPendingBytes) {
      this.peakPendingBytes = this.pendingBytes;
    }
    if (this._pullWaiter) {
      const w = this._pullWaiter;
      this._pullWaiter = null;
      w();
    }
    if (this.pendingBytes >= this.highWaterMarkBytes) {
      let resumeResolve;
      const resumePromise = new Promise((r) => {
        resumeResolve = r;
      });
      this._drainWaiters.push(resumeResolve);
      return { state: "Pending", cursor: seq, pendingBytes: this.pendingBytes, waitDrain: () => resumePromise };
    }
    return { state: "Accepted", cursor: seq, pendingBytes: this.pendingBytes, waitDrain: null };
  }

  async readSlice(maxBytes = 256) {
    while (this.queue.length === 0 && !this.closed) {
      await new Promise((r) => {
        this._pullWaiter = r;
      });
    }
    if (this.queue.length === 0) return null;
    const head = this.queue[0];
    const remaining = head.buf.length - head.offset;
    const take = Math.min(maxBytes, remaining);
    const slice = head.buf.subarray(head.offset, head.offset + take);
    head.offset += take;
    this.pendingBytes -= take;
    if (head.offset >= head.buf.length) {
      this.queue.shift();
    }
    if (this.pendingBytes < Math.floor(this.highWaterMarkBytes / 2)) {
      while (this._drainWaiters.length > 0) {
        const w = this._drainWaiters.shift();
        w({ resumedAtPendingBytes: this.pendingBytes });
      }
    }
    return slice;
  }

  close() {
    if (this.closed) return;
    this.closed = true;
    while (this._drainWaiters.length > 0) {
      const w = this._drainWaiters.shift();
      w({ closed: true });
    }
    if (this._pullWaiter) {
      const w = this._pullWaiter;
      this._pullWaiter = null;
      w();
    }
  }
}

function esc(s) {
  return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");
}

export async function renderAsyncSsrStream({
  shellTitle = "Kova Stream",
  cspNonce = "nonce-s4",
  mode = "out_of_order_streaming", // or "in_order_no_js"
  preFlushGuard = null,
  shellStaticHtml = "<h1> Hero Shell </h1>",
  boundaries = [],
  sink = new ResumableBackpressureSink({ highWaterMarkBytes: 512 }),
  abortSignal = null,
}) {
  let commitPhase = "PreFlush";
  let status = 200;
  const headers = {
    "content-type": "text/html; charset=utf-8",
    "content-security-policy": `script-src 'self' 'nonce-${cspNonce}'`,
    "x-accel-buffering": "no",
  };
  const boundaryAborts = new AbortController();

  const onAbort = () => {
    commitPhase = "Aborted";
    boundaryAborts.abort("client_disconnected");
    sink.close();
  };
  if (abortSignal) {
    if (abortSignal.aborted) onAbort();
    else abortSignal.addEventListener("abort", onAbort, { once: true });
  }

  // Phase 1: Pre-flush guard (can cleanly set 401/404/302 redirect/Set-Cookie BEFORE flushing head)
  if (preFlushGuard) {
    const decision = await preFlushGuard({
      setStatus: (code) => {
        if (commitPhase !== "PreFlush") {
          const err = new Error("HTTP status immutable after head flush");
          err.code = "KWS4_STATUS_IMMUTABLE_POST_FLUSH";
          throw err;
        }
        status = code;
      },
      setHeader: (k, v) => {
        if (commitPhase !== "PreFlush") {
          const err = new Error("HTTP headers immutable after head flush");
          err.code = "KWS4_HEADERS_IMMUTABLE_POST_FLUSH";
          throw err;
        }
        headers[k.toLowerCase()] = v;
      },
    });
    if (decision?.redirectTo) {
      status = decision.status || 302;
      headers["location"] = decision.redirectTo;
      sink.close();
      return { status, headers, commitPhase: "CompletedPreFlushRedirect", sink };
    }
    if (status === 404 || status === 401 || status === 403) {
      const w = sink.writeChunk(`<!doctype html><main data-error="${status}">Pre-flush ${status}</main>`);
      if (w.waitDrain) await w.waitDrain();
      sink.close();
      return { status, headers, commitPhase: "CompletedPreFlushError", sink };
    }
  }

  const writeWithBackpressure = async (chunk) => {
    const res = sink.writeChunk(chunk);
    if (res.state === "Pending" && res.waitDrain) {
      await res.waitDrain();
    }
    return res;
  };

  if (mode === "in_order_no_js") {
    // Wait for boundaries in deterministic order so zero <script> is needed
    const resolvedFragments = [];
    for (const b of boundaries) {
      try {
        const html = await b.resolve(boundaryAborts.signal);
        resolvedFragments.push(`<section id="kov-b-${esc(b.id)}">${html}</section>`);
      } catch (err) {
        resolvedFragments.push(`<section id="kov-b-${esc(b.id)}" data-kova-late-error="${esc(err.code || "ERR")}">${esc(b.fallbackErrorText || "Boundary unavailable")}</section>`);
      }
    }
    commitPhase = "HeadCommitted";
    await writeWithBackpressure(
      `<!doctype html><html><head><meta charset="utf-8"><title>${esc(shellTitle)}</title></head><body>${shellStaticHtml}${resolvedFragments.join("")}</body></html>`
    );
    sink.close();
    return { status, headers, commitPhase: "Completed", sink };
  }

  // Out-of-order streaming SSR: flush head + static shell + placeholders immediately!
  commitPhase = "HeadCommitted";
  const placeholders = boundaries
    .map(
      (b) =>
        `<div id="kov-b-${esc(b.id)}" data-kova-boundary="${esc(b.id)}" style="min-height:${Number(b.minHeightPx || 48)}px">${b.placeholderHtml || "Loading..."}</div>`
    )
    .join("");
  const bootstrapHelper = `<script nonce="${esc(cspNonce)}">function __kovaSwap(id,tplId){var host=document.getElementById("kov-b-"+id),t=document.getElementById(tplId);if(host&&t){host.replaceChildren(t.content.cloneNode(true));host.setAttribute("data-kova-resolved","1");}}</script>`;
  await writeWithBackpressure(
    `<!doctype html><html><head><meta charset="utf-8"><title>${esc(shellTitle)}</title></head><body>${shellStaticHtml}${placeholders}${bootstrapHelper}`
  );

  // Kick off all async boundaries concurrently and stream out-of-order patches as each finishes!
  await Promise.all(
    boundaries.map(async (b, idx) => {
      try {
        const result = await b.resolve(boundaryAborts.signal, {
          attemptIllegalStatusChange: () => {
            if (commitPhase !== "PreFlush") {
              const err = new Error("cannot mutate HTTP status after head flush");
              err.code = "KWS4_STATUS_IMMUTABLE_POST_FLUSH";
              throw err;
            }
          },
        });
        if (sink.closed || boundaryAborts.signal.aborted) {
          sink.writeChunk("late-ignored"); // records blockedLateWrites
          return;
        }
        const tplId = `kov-tpl-${esc(b.id)}-${idx}`;
        if (result && typeof result === "object" && result.lateRedirect) {
          await writeWithBackpressure(
            `<template id="${tplId}"><div data-kova-late-redirect="${esc(result.lateRedirect)}"><a href="${esc(result.lateRedirect)}">Continue</a></div></template><script nonce="${esc(cspNonce)}">__kovaSwap("${esc(b.id)}","${tplId}");window.location.replace(${JSON.stringify(result.lateRedirect)});</script>`
          );
        } else if (result && typeof result === "object" && result.lateNotFound) {
          await writeWithBackpressure(
            `<template id="${tplId}"><section role="alert" data-kova-late-404="1">Resource not found</section></template><script nonce="${esc(cspNonce)}">__kovaSwap("${esc(b.id)}","${tplId}");</script>`
          );
        } else {
          await writeWithBackpressure(
            `<template id="${tplId}">${String(result)}</template><script nonce="${esc(cspNonce)}">__kovaSwap("${esc(b.id)}","${tplId}");</script>`
          );
        }
      } catch (err) {
        if (sink.closed || boundaryAborts.signal.aborted) return;
        const tplId = `kov-err-${esc(b.id)}-${idx}`;
        await writeWithBackpressure(
          `<template id="${tplId}"><div role="alert" data-kova-late-error="${esc(err.code || "BOUNDARY_ERR")}">${esc(err.message)}</div></template><script nonce="${esc(cspNonce)}">__kovaSwap("${esc(b.id)}","${tplId}");</script>`
        );
      }
    })
  );

  if (!sink.closed) {
    await writeWithBackpressure("</body></html>");
    sink.close();
  }
  return { status, headers, commitPhase: commitPhase === "Aborted" ? "Aborted" : "Completed", sink };
}

export function createGzipFlushTransform() {
  return zlib.createGzip({ flush: zlib.constants.Z_SYNC_FLUSH });
}
