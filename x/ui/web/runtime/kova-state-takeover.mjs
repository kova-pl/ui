// SPDX-License-Identifier: Apache-2.0 OR MIT
// Versioned Wire DTO Codec, XSS-Safe HTML Script Embedding, Non-Destructive DOM Takeover,
// Generation-Fenced MountBatch & Deterministic Resource Disposal (KOV-707 / Web U4).

const I64_MIN = -(1n << 63n);
const U64_MAX = (1n << 64n) - 1n;

export class KovaWireDtoError extends Error {
  constructor(code, message) {
    super(`[${code}] ${message}`);
    this.name = "KovaWireDtoError";
    this.code = code;
  }
}

export function markServerSecret(val) {
  return Object.freeze({ __kovaServerSecret: true, val });
}

export function makeOptionSome(inner) {
  return { $kovaType: "Option", variant: "Some", value: inner };
}

export const OPTION_NONE = Object.freeze({ $kovaType: "Option", variant: "None" });

export function makeEnum(enumName, variant, payload = null) {
  return { $kovaType: "Enum", enumName, variant, payload };
}

export function encodeWireDto(rootValue, { buildId, stateSchemaHash, abiBridgeVersion = 1 } = {}) {
  const activeAncestors = new Set();

  function walk(val) {
    if (val === null || typeof val === "boolean" || typeof val === "number" || typeof val === "string") {
      if (typeof val === "number" && !Number.isFinite(val)) {
        return { $t: "f64_special", v: Number.isNaN(val) ? "NaN" : val > 0 ? "+Inf" : "-Inf" };
      }
      return val;
    }
    if (typeof val === "bigint") {
      if (val < I64_MIN || val > U64_MAX) {
        throw new KovaWireDtoError("KWU4_BIGINT_OUT_OF_RANGE", `BigInt ${val} outside 64-bit wire range`);
      }
      return { $t: "bigint", v: val.toString(10) };
    }
    if (typeof val === "function" || typeof val === "symbol") {
      throw new KovaWireDtoError("KWU4_UNSERIALIZABLE_TYPE", "closures/symbols forbidden in wire DTO");
    }
    if (typeof val === "object") {
      if (val.__kovaServerSecret) {
        throw new KovaWireDtoError("KWU4_SERVER_SECRET_FORBIDDEN", "server_secret object forbidden on wire");
      }
      if (typeof val.then === "function" || val.__kovaNativePtr || val.__kovaLock || val.__kovaTask) {
        throw new KovaWireDtoError("KWU4_UNSERIALIZABLE_TYPE", "tasks/locks/native pointers forbidden on wire");
      }
      if (val instanceof Uint8Array) {
        let bin = "";
        for (let i = 0; i < val.length; i++) bin += String.fromCharCode(val[i]);
        const b64 = (typeof btoa === "function" ? btoa(bin) : Buffer.from(val).toString("base64"))
          .replace(/\+/g, "-")
          .replace(/\//g, "_")
          .replace(/=+$/g, "");
        return { $t: "bytes", v: b64 };
      }
      if (activeAncestors.has(val)) {
        throw new KovaWireDtoError("KWU4_CYCLE_DETECTED", "cyclic object graph rejected in wire DTO");
      }
      activeAncestors.add(val);
      try {
        if (Array.isArray(val)) return val.map(walk);
        if (val.$kovaType === "Option") {
          return val.variant === "None" ? { $t: "opt", s: 0 } : { $t: "opt", s: 1, v: walk(val.value) };
        }
        if (val.$kovaType === "Enum") {
          return { $t: "enum", e: val.enumName, k: val.variant, p: walk(val.payload) };
        }
        const out = {};
        for (const k of Object.keys(val).sort()) out[k] = walk(val[k]);
        return out;
      } finally {
        activeAncestors.delete(val);
      }
    }
    throw new KovaWireDtoError("KWU4_UNSERIALIZABLE_TYPE", `unsupported type ${typeof val}`);
  }

  return {
    schema: "kova-wire-dto.v1",
    buildId,
    stateSchemaHash,
    abiBridgeVersion,
    payload: walk(rootValue),
  };
}

export function decodeWireDto(envelope, expected = {}) {
  if (!envelope || envelope.schema !== "kova-wire-dto.v1") {
    throw new KovaWireDtoError("KWU4_INVALID_SCHEMA", "expected kova-wire-dto.v1");
  }
  if (expected.buildId && envelope.buildId !== expected.buildId) {
    throw new KovaWireDtoError("KWU4_ASSET_STATE_SKEW", `HTML build ${envelope.buildId} != asset ${expected.buildId}`);
  }
  if (expected.stateSchemaHash && envelope.stateSchemaHash !== expected.stateSchemaHash) {
    throw new KovaWireDtoError("KWU4_ASSET_STATE_SKEW", "stateSchemaHash mismatch");
  }

  function unwalk(node) {
    if (node === null || typeof node !== "object") return node;
    if (Array.isArray(node)) return node.map(unwalk);
    if (node.$t === "bigint") return BigInt(node.v);
    if (node.$t === "f64_special") {
      return node.v === "NaN" ? NaN : node.v === "+Inf" ? Infinity : -Infinity;
    }
    if (node.$t === "bytes") {
      const b64 = node.v.replace(/-/g, "+").replace(/_/g, "/");
      const pad = b64 + "===".slice((b64.length + 3) % 4);
      if (typeof atob === "function") {
        const bin = atob(pad);
        const u8 = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
        return u8;
      }
      return new Uint8Array(Buffer.from(pad, "base64"));
    }
    if (node.$t === "opt") return node.s === 0 ? OPTION_NONE : makeOptionSome(unwalk(node.v));
    if (node.$t === "enum") return makeEnum(node.e, node.k, unwalk(node.p));
    const out = {};
    for (const k of Object.keys(node)) out[k] = unwalk(node[k]);
    return out;
  }

  return unwalk(envelope.payload);
}

export function embedWireDtoHtmlScript(envelope, { scriptId = "kova-state-root", cspNonce = "" } = {}) {
  const safeJson = JSON.stringify(envelope)
    .replace(/</g, "\\u003c")
    .replace(/>/g, "\\u003e")
    .replace(/&/g, "\\u0026")
    .replace(/\u2028/g, "\\u2028")
    .replace(/\u2029/g, "\\u2029");
  const nonceAttr = cspNonce ? ` nonce="${cspNonce.replace(/"/g, "&quot;")}"` : "";
  return `<script id="${scriptId}" type="application/json" data-kova-wire="v1"${nonceAttr}>${safeJson}</script>`;
}

export class DisposableScope {
  constructor() {
    this.disposed = false;
    this._cleanups = [];
    this.stats = { timersCleared: 0, listenersRemoved: 0, workersTerminated: 0, wasmSessionsDisposed: 0 };
  }

  addInterval(fn, ms) {
    const id = setInterval(fn, ms);
    this._cleanups.push(() => {
      clearInterval(id);
      this.stats.timersCleared += 1;
    });
    return id;
  }

  listen(target, type, handler, opts) {
    target.addEventListener(type, handler, opts);
    this._cleanups.push(() => {
      target.removeEventListener(type, handler, opts);
      this.stats.listenersRemoved += 1;
    });
  }

  trackWorker(workerLike) {
    this._cleanups.push(() => {
      workerLike.terminate();
      this.stats.workersTerminated += 1;
    });
  }

  trackWasmSession(wasmSession) {
    this._cleanups.push(() => {
      wasmSession.dispose();
      this.stats.wasmSessionsDisposed += 1;
    });
  }

  dispose() {
    if (this.disposed) return;
    this.disposed = true;
    while (this._cleanups.length > 0) {
      this._cleanups.pop()();
    }
  }
}

export class BoundaryTakeoverCoordinator {
  constructor({ document, buildId, stateSchemaHash, routeGeneration = 1 }) {
    this.document = document;
    this.buildId = buildId;
    this.stateSchemaHash = stateSchemaHash;
    this.routeGeneration = routeGeneration;
    this.stateStore = new Map();
    this.mountedSeq = new Map();
    this.scopes = new Map();
    this.rejectedFragments = [];
  }

  advanceRouteGeneration() {
    this.routeGeneration += 1;
    for (const scope of this.scopes.values()) scope.dispose();
    this.scopes.clear();
    return this.routeGeneration;
  }

  takeoverExistingDom(boundaryId, initialEnvelope, { imeComposingIds = new Set() } = {}) {
    const decoded = decodeWireDto(initialEnvelope, {
      buildId: this.buildId,
      stateSchemaHash: this.stateSchemaHash,
    });
    const host = this.document.querySelector(`[data-kova-boundary="${boundaryId}"]`);
    if (host) {
      const activeEl = this.document.activeElement;
      const inputs = Array.from(host.querySelectorAll("input, textarea"));
      const preservedControls = {};
      for (const inp of inputs) {
        const defaultVal = inp.getAttribute("value") ?? "";
        const isDirty = inp.value !== defaultVal || imeComposingIds.has(inp.id);
        if (isDirty) {
          preservedControls[inp.id] = {
            value: inp.value,
            selectionStart: inp.selectionStart,
            selectionEnd: inp.selectionEnd,
            focused: activeEl === inp,
            imeComposing: imeComposingIds.has(inp.id),
          };
        }
      }
      decoded.__preservedUserInputs = preservedControls;
      host.setAttribute("data-kova-taken-over", "1");
    }
    const scope = new DisposableScope();
    this.scopes.set(boundaryId, scope);
    this.stateStore.set(boundaryId, decoded);
    this.mountedSeq.set(boundaryId, 0);
    return { state: decoded, scope };
  }

  mountDynamicFragment({ boundaryId, buildId, stateSchemaHash, routeGeneration, fragmentSeq, html, stateEnvelope }) {
    if (buildId !== this.buildId || stateSchemaHash !== this.stateSchemaHash) {
      this.rejectedFragments.push({ boundaryId, reason: "KWU4_ASSET_STATE_SKEW" });
      return { mounted: false, code: "KWU4_ASSET_STATE_SKEW" };
    }
    if (routeGeneration !== this.routeGeneration) {
      this.rejectedFragments.push({ boundaryId, reason: "KWU4_STALE_GENERATION" });
      return { mounted: false, code: "KWU4_STALE_GENERATION" };
    }
    const prevSeq = this.mountedSeq.get(boundaryId) ?? 0;
    if (fragmentSeq <= prevSeq) {
      this.rejectedFragments.push({ boundaryId, reason: "KWU4_DUPLICATE_OR_OUT_OF_ORDER" });
      return { mounted: false, code: "KWU4_DUPLICATE_OR_OUT_OF_ORDER" };
    }

    const decodedState = decodeWireDto(stateEnvelope, {
      buildId: this.buildId,
      stateSchemaHash: this.stateSchemaHash,
    });
    const host = this.document.querySelector(`[data-kova-boundary="${boundaryId}"]`);
    if (host) {
      host.innerHTML = html;
      host.setAttribute("data-kova-fragment-seq", String(fragmentSeq));
    }
    this.mountedSeq.set(boundaryId, fragmentSeq);
    this.stateStore.set(boundaryId, decodedState);
    if (!this.scopes.has(boundaryId)) this.scopes.set(boundaryId, new DisposableScope());
    return { mounted: true, state: decodedState, scope: this.scopes.get(boundaryId) };
  }
}
