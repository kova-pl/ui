// SPDX-License-Identifier: Apache-2.0 OR MIT
// Cancellable Single-Worker JS/Wasm Batch Compute Adapter, Transferable Ownership Guard,
// Stale-Revision Suppression & End-to-End Telemetry (KOV-717 / Web P3).
// Works in standard Web deployments WITHOUT COOP/COEP (`crossOriginIsolated === false`)
// as well as Node.js (`node:worker_threads`) for deterministic CI verification.

export class KovaWorkerComputeError extends Error {
  constructor(code, detail, meta = {}) {
    super(`[${code}] ${detail}`);
    this.name = "KovaWorkerComputeError";
    this.code = code;
    this.requestId = meta.requestId ?? null;
    this.sessionId = meta.sessionId ?? null;
  }
}

function nowMs() {
  return typeof performance !== "undefined" && typeof performance.now === "function"
    ? performance.now()
    : Date.now();
}

const WORKER_SCRIPT_BODY = `
const cancelledReqs = new Set();
let wasmExports = null;
let wasmMemory = null;
let peakMemoryBytes = 65536;

function postReply(isNodeParent, target, payload, transferList = []) {
  target.postMessage(payload, transferList);
}

async function handleMessage(msg, target, isNodeParent) {
  if (msg.type === "cancel") {
    cancelledReqs.add(msg.requestId);
    return;
  }
  if (msg.type !== "compute") return;

  const tWorkerRecv = performance.now();
  const { sessionId, requestId, slotId, revision, routeEpoch, op, delayMs, wasmBytes, maxWasmPages, inputBuffer } = msg;

  if (cancelledReqs.has(requestId)) {
    cancelledReqs.delete(requestId);
    postReply(isNodeParent, target, { type: "cancelled", sessionId, requestId, slotId, revision, routeEpoch });
    return;
  }

  try {
    if (op === "simulate_crash") {
      if (isNodeParent) {
        process.exit(1);
      } else {
        postReply(isNodeParent, target, {
          type: "fault",
          code: "KW_P3_WORKER_CRASH",
          detail: "unhandled worker kernel fatal trap",
          sessionId, requestId, slotId, revision, routeEpoch,
        });
        self.close();
        return;
      }
    }

    if (op === "simulate_oom") {
      const limPages = maxWasmPages || 4;
      const mem = new WebAssembly.Memory({ initial: 1, maximum: limPages });
      try {
        mem.grow(limPages + 64);
      } catch (oomErr) {
        postReply(isNodeParent, target, {
          type: "fault",
          code: "KW_P3_WORKER_OOM",
          detail: "WebAssembly linear memory budget exceeded: " + oomErr.message,
          sessionId, requestId, slotId, revision, routeEpoch,
        });
        return;
      }
    }

    if (delayMs && delayMs > 0) {
      const step = 5;
      let waited = 0;
      while (waited < delayMs) {
        await new Promise((r) => setTimeout(r, Math.min(step, delayMs - waited)));
        waited += step;
        if (cancelledReqs.has(requestId)) {
          cancelledReqs.delete(requestId);
          postReply(isNodeParent, target, { type: "cancelled", sessionId, requestId, slotId, revision, routeEpoch });
          return;
        }
      }
    }

    const tKernel0 = performance.now();
    if (wasmBytes && !wasmExports) {
      wasmMemory = new WebAssembly.Memory({ initial: 1, maximum: maxWasmPages || 32 });
      const u8 = wasmBytes instanceof Uint8Array ? wasmBytes : new Uint8Array(wasmBytes);
      const inst = await WebAssembly.instantiate(u8, { env: { memory: wasmMemory } });
      wasmExports = inst.instance.exports;
      peakMemoryBytes = Math.max(peakMemoryBytes, wasmMemory.buffer.byteLength);
    }

    const inView = new Int32Array(inputBuffer);
    const outView = new Int32Array(inView.length);
    let checksum = 0;
    for (let i = 0; i < inView.length; i++) {
      const v = wasmExports?.scale_add ? wasmExports.scale_add(inView[i], revision) : (inView[i] * 3 + revision) | 0;
      outView[i] = v;
      checksum = (checksum + v) | 0;
    }
    const kernelExecMs = performance.now() - tKernel0;
    if (wasmMemory) {
      peakMemoryBytes = Math.max(peakMemoryBytes, wasmMemory.buffer.byteLength);
    }
    peakMemoryBytes = Math.max(peakMemoryBytes, inputBuffer.byteLength + outView.buffer.byteLength + 65536);

    if (cancelledReqs.has(requestId)) {
      cancelledReqs.delete(requestId);
      postReply(isNodeParent, target, { type: "cancelled", sessionId, requestId, slotId, revision, routeEpoch });
      return;
    }

    const tWorkerSend = performance.now();
    postReply(
      isNodeParent,
      target,
      {
        type: "result",
        sessionId,
        requestId,
        slotId,
        revision,
        routeEpoch,
        checksum,
        itemCount: outView.length,
        outputBuffer: outView.buffer,
        workerRecvTs: tWorkerRecv,
        workerSendTs: tWorkerSend,
        kernelExecMs,
        peakMemoryBytes,
      },
      [outView.buffer]
    );
  } catch (err) {
    postReply(isNodeParent, target, {
      type: "fault",
      code: "KW_P3_WORKER_KERNEL_ERROR",
      detail: err?.message || String(err),
      sessionId, requestId, slotId, revision, routeEpoch,
    });
  }
}

if (typeof self !== "undefined" && typeof self.postMessage === "function" && !globalThis.process?.versions?.node) {
  self.onmessage = (ev) => { handleMessage(ev.data, self, false); };
} else {
  import("node:worker_threads").then(({ parentPort }) => {
    parentPort.on("message", (data) => { handleMessage(data, parentPort, true); });
  });
}
`;

export function createCancellableWorkerSession(options = {}) {
  const sessionId = options.sessionId || `kova-wk-${Math.random().toString(36).slice(2, 10)}`;
  const rootElement = options.rootElement || null;
  const minWorkerItems = options.minWorkerItems ?? 64;
  const minWorkerBytes = options.minWorkerBytes ?? 2048;
  const defaultTimeoutMs = options.defaultTimeoutMs ?? 4000;
  const maxWasmPages = options.maxWasmPages ?? 16;
  const wasmModuleBytes = options.wasmModuleBytes || null;

  let disposed = false;
  let routeEpoch = Number(options.initialRouteEpoch ?? 1);
  let pageHidden = false;
  let nextRequestId = 1;

  const slotRevisions = new Map(); // slotId -> latest issued revision
  const slotCommittedState = new Map(); // slotId -> { revision, checksum, itemCount, lane }
  const slotActiveRequest = new Map(); // slotId -> requestId
  const pendingRequests = new Map(); // requestId -> { resolve, reject, timer, slotId, revision, routeEpoch, tDispatch }
  const transferredBuffers = new WeakSet();

  let workerHandle = null;
  let workerBlobUrl = null;
  let coldStartMs = 0;

  const telemetry = {
    sessionId,
    crossOriginIsolated: Boolean(globalThis.crossOriginIsolated),
    cold_start_ms: 0,
    mainThreadSmallTasks: 0,
    workerBatchTasks: 0,
    suppressedStaleCount: 0,
    suppressedReasons: [],
    cancelledCount: 0,
    faults: [],
    inpSamplesMs: [],
    roundtripSamplesMs: [],
    transferPrepareSamplesMs: [],
    structuredCloneCopySamplesMs: [],
    kernelExecSamplesMs: [],
    businessCompleteSamplesMs: [],
    peak_memory_bytes: 65536,
  };

  function renderErrorBanner(code, message) {
    telemetry.faults.push({ code, message });
    if (!rootElement?.ownerDocument) return;
    const doc = rootElement.ownerDocument;
    let banner = rootElement.querySelector("[data-kova-worker-error]");
    if (!banner) {
      banner = doc.createElement("div");
      banner.setAttribute("role", "alert");
      banner.setAttribute("data-kova-worker-error", sessionId);
      rootElement.appendChild(banner);
    }
    banner.setAttribute("data-kova-error-code", code);
    banner.textContent = `[${code}] ${message}`;
  }

  function terminateWorkerInternal() {
    if (workerHandle) {
      try {
        workerHandle.terminate();
      } catch {
        // ignore termination race
      }
      workerHandle = null;
    }
    if (workerBlobUrl && typeof URL?.revokeObjectURL === "function") {
      URL.revokeObjectURL(workerBlobUrl);
      workerBlobUrl = null;
    }
  }

  function failAllPending(code, detail) {
    const entries = [...pendingRequests.entries()];
    pendingRequests.clear();
    slotActiveRequest.clear();
    for (const [reqId, entry] of entries) {
      clearTimeout(entry.timer);
      entry.reject(new KovaWorkerComputeError(code, detail, { requestId: reqId, sessionId }));
    }
  }

  function onWorkerMessage(msg) {
    const entry = pendingRequests.get(msg.requestId);
    if (!entry) return;
    clearTimeout(entry.timer);
    pendingRequests.delete(msg.requestId);
    if (slotActiveRequest.get(msg.slotId) === msg.requestId) {
      slotActiveRequest.delete(msg.slotId);
    }

    if (msg.type === "fault") {
      renderErrorBanner(msg.code, msg.detail);
      if (msg.code === "KW_P3_WORKER_CRASH") {
        terminateWorkerInternal();
      }
      entry.reject(new KovaWorkerComputeError(msg.code, msg.detail, { requestId: msg.requestId, sessionId }));
      return;
    }

    if (msg.type === "cancelled") {
      telemetry.cancelledCount += 1;
      entry.resolve({ committed: false, suppressedReason: "worker_cancelled", revision: msg.revision });
      return;
    }

    const tMainRecv = nowMs();
    const latestRev = slotRevisions.get(msg.slotId) ?? 0;

    if (disposed || msg.sessionId !== sessionId) {
      telemetry.suppressedStaleCount += 1;
      telemetry.suppressedReasons.push("session_disposed");
      entry.resolve({ committed: false, suppressedReason: "session_disposed", revision: msg.revision });
      return;
    }
    if (msg.routeEpoch !== routeEpoch) {
      telemetry.suppressedStaleCount += 1;
      telemetry.suppressedReasons.push("route_exited");
      entry.resolve({ committed: false, suppressedReason: "route_exited", revision: msg.revision });
      return;
    }
    if (pageHidden) {
      telemetry.suppressedStaleCount += 1;
      telemetry.suppressedReasons.push("page_hidden");
      entry.resolve({ committed: false, suppressedReason: "page_hidden", revision: msg.revision });
      return;
    }
    if (msg.revision < latestRev) {
      telemetry.suppressedStaleCount += 1;
      telemetry.suppressedReasons.push("stale_revision");
      entry.resolve({ committed: false, suppressedReason: "stale_revision", revision: msg.revision });
      return;
    }

    const roundtripMs = Math.max(0, tMainRecv - entry.tDispatch - (msg.kernelExecMs || 0));
    telemetry.roundtripSamplesMs.push(Number(roundtripMs.toFixed(3)));
    telemetry.kernelExecSamplesMs.push(Number((msg.kernelExecMs || 0).toFixed(3)));
    telemetry.peak_memory_bytes = Math.max(telemetry.peak_memory_bytes, msg.peakMemoryBytes || 0);

    const outView = new Int32Array(msg.outputBuffer);
    const stateRecord = {
      revision: msg.revision,
      checksum: msg.checksum,
      itemCount: msg.itemCount,
      firstValue: outView[0] ?? 0,
      lane: "single_worker_transfer",
    };
    slotCommittedState.set(msg.slotId, stateRecord);
    if (rootElement?.setAttribute) {
      rootElement.setAttribute(`data-kova-slot-${msg.slotId}-rev`, String(msg.revision));
      rootElement.setAttribute(`data-kova-slot-${msg.slotId}-checksum`, String(msg.checksum));
    }

    const bizCompleteMs = Number((nowMs() - entry.tDispatch).toFixed(3));
    telemetry.businessCompleteSamplesMs.push(bizCompleteMs);
    entry.resolve({
      committed: true,
      lane: "single_worker_transfer",
      revision: msg.revision,
      checksum: msg.checksum,
      outputView: outView,
      businessCompleteMs: bizCompleteMs,
    });
  }

  async function ensureWorkerStarted() {
    if (workerHandle) return workerHandle;
    const tCold0 = nowMs();
    if (typeof Worker === "function" && !globalThis.process?.versions?.node) {
      const hasTupleOrigin =
        typeof globalThis.location?.origin === "string" &&
        globalThis.location.origin !== "null" &&
        typeof URL?.createObjectURL === "function";
      const scriptUrl = hasTupleOrigin
        ? (workerBlobUrl = URL.createObjectURL(new Blob([WORKER_SCRIPT_BODY], { type: "text/javascript" })))
        : "data:text/javascript;charset=utf-8," + encodeURIComponent(WORKER_SCRIPT_BODY);
      const wk = new Worker(scriptUrl);
      wk.onmessage = (ev) => onWorkerMessage(ev.data);
      wk.onerror = (ev) => {
        const detail = ev?.message || "unexpected web worker crash";
        renderErrorBanner("KW_P3_WORKER_CRASH", detail);
        terminateWorkerInternal();
        failAllPending("KW_P3_WORKER_CRASH", detail);
      };
      workerHandle = {
        postMessage: (payload, transfers) => wk.postMessage(payload, transfers),
        terminate: () => wk.terminate(),
      };
    } else {
      const { Worker: NodeWorker } = await import("node:worker_threads");
      const wk = new NodeWorker(WORKER_SCRIPT_BODY, { eval: true });
      wk.on("message", (data) => onWorkerMessage(data));
      wk.on("error", (err) => {
        renderErrorBanner("KW_P3_WORKER_CRASH", err.message);
        terminateWorkerInternal();
        failAllPending("KW_P3_WORKER_CRASH", err.message);
      });
      wk.on("exit", (code) => {
        if (code !== 0 && pendingRequests.size > 0) {
          renderErrorBanner("KW_P3_WORKER_CRASH", `worker exited with code ${code}`);
          workerHandle = null;
          failAllPending("KW_P3_WORKER_CRASH", `worker exited with code ${code}`);
        }
      });
      workerHandle = {
        postMessage: (payload, transfers) => wk.postMessage(payload, transfers),
        terminate: () => wk.terminate(),
      };
    }
    coldStartMs = Number((nowMs() - tCold0).toFixed(3));
    if (telemetry.cold_start_ms === 0) {
      telemetry.cold_start_ms = coldStartMs;
    }
    return workerHandle;
  }

  function assertBufferNotDetached(int32OrBuffer) {
    const buf = ArrayBuffer.isView(int32OrBuffer) ? int32OrBuffer.buffer : int32OrBuffer;
    if (!(buf instanceof ArrayBuffer)) {
      throw new KovaWorkerComputeError("KW_P3_INVALID_BUFFER", "expected ArrayBuffer or TypedArray", { sessionId });
    }
    if (transferredBuffers.has(buf) || (buf.byteLength === 0 && int32OrBuffer?.byteOffset === 0 && transferredBuffers.has(buf))) {
      renderErrorBanner("KW_P3_DETACHED_BUFFER", "attempted to reuse detached Transferable ArrayBuffer");
      throw new KovaWorkerComputeError(
        "KW_P3_DETACHED_BUFFER",
        "ArrayBuffer ownership was already transferred to Worker and is detached",
        { sessionId }
      );
    }
    if (buf.byteLength === 0) {
      renderErrorBanner("KW_P3_DETACHED_BUFFER", "ArrayBuffer has byteLength 0 (detached)");
      throw new KovaWorkerComputeError("KW_P3_DETACHED_BUFFER", "ArrayBuffer is detached (byteLength === 0)", { sessionId });
    }
    return buf;
  }

  async function submitBatchCompute({
    slotId = "default",
    inputView,
    transferOwnership = true,
    op = "batch_scale_add",
    delayMs = 0,
    timeoutMs = defaultTimeoutMs,
    forceWorker = false,
  }) {
    if (disposed) {
      renderErrorBanner("KW_P3_SESSION_DISPOSED", "compute submitted after session dispose");
      throw new KovaWorkerComputeError("KW_P3_SESSION_DISPOSED", "worker session is already disposed", { sessionId });
    }

    const rawBuf = assertBufferNotDetached(inputView);
    const view = inputView instanceof Int32Array ? inputView : new Int32Array(rawBuf);
    const itemCount = view.length;
    const payloadBytes = rawBuf.byteLength;

    const revision = (slotRevisions.get(slotId) ?? 0) + 1;
    slotRevisions.set(slotId, revision);

    // Supersede & cancel any in-flight request on the same logical state slot!
    const prevReqId = slotActiveRequest.get(slotId);
    if (prevReqId !== undefined && workerHandle) {
      workerHandle.postMessage({ type: "cancel", requestId: prevReqId }, []);
    }

    const tDispatch = nowMs();

    // Conservative main-thread execution for tiny tasks below batching threshold!
    if (!forceWorker && op === "batch_scale_add" && itemCount < minWorkerItems && payloadBytes < minWorkerBytes) {
      telemetry.mainThreadSmallTasks += 1;
      const out = new Int32Array(itemCount);
      let checksum = 0;
      for (let i = 0; i < itemCount; i++) {
        const v = (view[i] * 3 + revision) | 0;
        out[i] = v;
        checksum = (checksum + v) | 0;
      }
      if (!pageHidden) {
        slotCommittedState.set(slotId, {
          revision,
          checksum,
          itemCount,
          firstValue: out[0] ?? 0,
          lane: "main_thread_conservative",
        });
      }
      const completeMs = Number((nowMs() - tDispatch).toFixed(3));
      telemetry.businessCompleteSamplesMs.push(completeMs);
      return {
        committed: !pageHidden,
        lane: "main_thread_conservative",
        revision,
        checksum,
        outputView: out,
        businessCompleteMs: completeMs,
      };
    }

    telemetry.workerBatchTasks += 1;
    const wk = await ensureWorkerStarted();
    const requestId = nextRequestId++;
    slotActiveRequest.set(slotId, requestId);

    let sendBuf;
    let transferList = [];
    if (transferOwnership) {
      const tPrep0 = nowMs();
      sendBuf = rawBuf;
      transferList = [sendBuf];
      transferredBuffers.add(rawBuf);
      telemetry.transferPrepareSamplesMs.push(Number((nowMs() - tPrep0).toFixed(4)));
    } else {
      const tCopy0 = nowMs();
      sendBuf = rawBuf.slice(0);
      telemetry.structuredCloneCopySamplesMs.push(Number((nowMs() - tCopy0).toFixed(4)));
    }

    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        pendingRequests.delete(requestId);
        renderErrorBanner("KW_P3_WORKER_TIMEOUT", `request ${requestId} timed out after ${timeoutMs}ms`);
        terminateWorkerInternal();
        reject(new KovaWorkerComputeError("KW_P3_WORKER_TIMEOUT", `exceeded ${timeoutMs}ms`, { requestId, sessionId }));
      }, timeoutMs);

      pendingRequests.set(requestId, {
        resolve,
        reject,
        timer,
        slotId,
        revision,
        routeEpoch,
        tDispatch,
      });

      wk.postMessage(
        {
          type: "compute",
          sessionId,
          requestId,
          slotId,
          revision,
          routeEpoch,
          op,
          delayMs,
          maxWasmPages,
          wasmBytes: wasmModuleBytes ? new Uint8Array(wasmModuleBytes) : null,
          inputBuffer: sendBuf,
        },
        transferList
      );
    });
  }

  function recordForegroundInputProbe(workFn) {
    const t0 = nowMs();
    const res = workFn ? workFn() : null;
    const inpMs = Number((nowMs() - t0).toFixed(3));
    telemetry.inpSamplesMs.push(inpMs);
    return { inpMs, res };
  }

  function onRouteExit() {
    routeEpoch += 1;
    for (const reqId of pendingRequests.keys()) {
      workerHandle?.postMessage({ type: "cancel", requestId: reqId }, []);
    }
    return routeEpoch;
  }

  function setPageVisibility(visibilityState) {
    pageHidden = visibilityState === "hidden";
    if (pageHidden) {
      for (const reqId of pendingRequests.keys()) {
        workerHandle?.postMessage({ type: "cancel", requestId: reqId }, []);
      }
    }
    return { pageHidden };
  }

  function disposeSession() {
    if (disposed) return;
    disposed = true;
    terminateWorkerInternal();
    for (const [, entry] of pendingRequests.entries()) {
      clearTimeout(entry.timer);
      telemetry.suppressedStaleCount += 1;
      telemetry.suppressedReasons.push("session_disposed");
      entry.resolve({ committed: false, suppressedReason: "session_disposed", revision: entry.revision });
    }
    pendingRequests.clear();
    slotActiveRequest.clear();
  }

  function getCommittedSlot(slotId = "default") {
    return slotCommittedState.get(slotId) || null;
  }

  function getTelemetryReport() {
    const maxOf = (arr) => (arr.length ? Math.max(...arr) : 0);
    const avgOf = (arr) => (arr.length ? Number((arr.reduce((a, b) => a + b, 0) / arr.length).toFixed(3)) : 0);
    return {
      sessionId,
      crossOriginIsolated: telemetry.crossOriginIsolated,
      cold_start_ms: telemetry.cold_start_ms,
      inp_p95_or_max_ms: maxOf(telemetry.inpSamplesMs),
      avg_message_roundtrip_ms: avgOf(telemetry.roundtripSamplesMs),
      avg_transfer_prepare_ms: avgOf(telemetry.transferPrepareSamplesMs),
      avg_structured_copy_ms: avgOf(telemetry.structuredCloneCopySamplesMs),
      avg_kernel_exec_ms: avgOf(telemetry.kernelExecSamplesMs),
      avg_business_complete_ms: avgOf(telemetry.businessCompleteSamplesMs),
      peak_memory_bytes: telemetry.peak_memory_bytes,
      mainThreadSmallTasks: telemetry.mainThreadSmallTasks,
      workerBatchTasks: telemetry.workerBatchTasks,
      suppressedStaleCount: telemetry.suppressedStaleCount,
      suppressedReasons: [...telemetry.suppressedReasons],
      cancelledCount: telemetry.cancelledCount,
      faultCodes: telemetry.faults.map((f) => f.code),
    };
  }

  return {
    sessionId,
    submitBatchCompute,
    assertBufferNotDetached,
    recordForegroundInputProbe,
    onRouteExit,
    setPageVisibility,
    disposeSession,
    getCommittedSlot,
    getTelemetryReport,
  };
}
