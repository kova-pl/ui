// SPDX-License-Identifier: Apache-2.0 OR MIT
// Bounded Progressive Island Activation, Early-Event Replay, Gesture Fence & Visible Error Surface (KOV-705 / Web U3).

export class ProgressiveIslandController {
  constructor({
    islandId,
    rootElement,
    strategy = "interaction",
    maxQueueSize = 16,
    routeGeneration = 1,
    loadHandlers,
    onTelemetry = () => {},
  }) {
    this.islandId = islandId;
    this.rootElement = rootElement;
    this.strategy = strategy;
    this.maxQueueSize = maxQueueSize;
    this.routeGeneration = routeGeneration;
    this.loadHandlers = loadHandlers;
    this.onTelemetry = onTelemetry;

    this.state = "Dormant";
    this.queue = [];
    this.handlers = null;
    this.executedSubmitTokens = new Set();
    this.nextEventId = 1;
    this.lastError = null;
    this._loadPromise = null;
    this._syncStateAttr();
  }

  _syncStateAttr() {
    if (this.rootElement?.setAttribute) {
      this.rootElement.setAttribute("data-kova-island-state", this.state);
    }
  }

  _renderErrorSurface(code, message) {
    this.lastError = { code, message, islandId: this.islandId };
    this.onTelemetry({ type: "error", islandId: this.islandId, code, message });
    if (!this.rootElement?.ownerDocument) return;
    const doc = this.rootElement.ownerDocument;
    let banner = this.rootElement.querySelector("[data-kova-error-banner]");
    if (!banner) {
      banner = doc.createElement("div");
      banner.setAttribute("role", "alert");
      banner.setAttribute("data-kova-error-banner", this.islandId);
      this.rootElement.appendChild(banner);
    }
    banner.setAttribute("data-kova-error-code", code);
    banner.textContent = `[${code}] ${message}`;
  }

  setRouteGeneration(nextGen) {
    this.routeGeneration = nextGen;
    this.queue = this.queue.filter((item) => item.routeGeneration === nextGen);
  }

  async activate() {
    if (this.state === "Disposed") {
      this._renderErrorSurface("KWU3_ISLAND_DISPOSED", "cannot activate disposed island");
      return false;
    }
    if (this.state === "Active") return true;
    if (this._loadPromise) return this._loadPromise;

    this.state = "Loading";
    this._syncStateAttr();
    this._loadPromise = (async () => {
      try {
        const mod = await this.loadHandlers();
        if (this.state === "Disposed") return false;
        this.handlers = mod;
        this.state = "Active";
        this._syncStateAttr();
        await this._drainEarlyQueue();
        return true;
      } catch (err) {
        if (this.state !== "Disposed") {
          this.state = "Failed";
          this._syncStateAttr();
          this._renderErrorSurface(err.code || "KWU3_CHUNK_LOAD_FAILED", err.message || String(err));
        }
        return false;
      } finally {
        this._loadPromise = null;
      }
    })();
    return this._loadPromise;
  }

  async dispatchEvent(domEvent, actionName, options = {}) {
    const tStart = performance.now();
    const target = options.target || domEvent.target;

    if (this.state === "Disposed") {
      this._renderErrorSurface("KWU3_ISLAND_DISPOSED", `dropped '${actionName}' on disposed island`);
      return { status: "disposed", inpMs: performance.now() - tStart, firstActionCompleteMs: null };
    }

    if (!actionName || (this.state === "Failed" && options.allowNativeFallbackOnFail !== false)) {
      return { status: "native_fallback", inpMs: performance.now() - tStart, firstActionCompleteMs: null };
    }

    if (domEvent.cancelable && (domEvent.type === "submit" || options.preventDefault)) {
      domEvent.preventDefault();
    }

    const snapshot = {
      eventId: this.nextEventId++,
      routeGeneration: this.routeGeneration,
      actionName,
      eventType: domEvent.type,
      target,
      valueSnapshot: typeof target?.value === "string" ? target.value : "",
      selectionStart: typeof target?.selectionStart === "number" ? target.selectionStart : null,
      selectionEnd: typeof target?.selectionEnd === "number" ? target.selectionEnd : null,
      isComposing: Boolean(domEvent.isComposing || options.isComposing),
      requiresUserGesture: Boolean(options.requiresUserGesture),
      idempotencyToken: options.idempotencyToken || (domEvent.type === "submit" ? `sub-${this.islandId}-${target?.id || "form"}` : ""),
      tStart,
    };

    if (this.state === "Active") {
      const out = await this._executeSingle(snapshot, true);
      const doneMs = performance.now() - tStart;
      this.onTelemetry({ type: "action", phase: "active", actionName, inpMs: doneMs, firstActionCompleteMs: doneMs });
      return { ...out, inpMs: doneMs, firstActionCompleteMs: doneMs };
    }

    if (snapshot.eventType === "input" && this.queue.length > 0) {
      const prev = this.queue[this.queue.length - 1];
      if (prev.eventType === "input" && prev.target === snapshot.target && prev.actionName === snapshot.actionName) {
        this.queue[this.queue.length - 1] = { ...snapshot, tStart: prev.tStart, completionResolve: prev.completionResolve };
        const inpMs = performance.now() - tStart;
        if (this.state === "Dormant") this.activate();
        return { status: "coalesced", inpMs };
      }
    }

    if (snapshot.eventType === "submit" && snapshot.idempotencyToken) {
      if (this.queue.some((q) => q.idempotencyToken === snapshot.idempotencyToken)) {
        return { status: "deduplicated_submit", inpMs: performance.now() - tStart };
      }
    }

    if (this.queue.length >= this.maxQueueSize) {
      this._renderErrorSurface("KWU3_QUEUE_OVERFLOW", `early-event queue full (${this.maxQueueSize})`);
      return { status: "overflow", code: "KWU3_QUEUE_OVERFLOW", inpMs: performance.now() - tStart };
    }

    let completionResolve;
    const completionPromise = new Promise((r) => {
      completionResolve = r;
    });
    snapshot.completionResolve = completionResolve;
    this.queue.push(snapshot);
    const inpMs = performance.now() - tStart;

    if (this.state === "Dormant") {
      this.activate();
    }
    return { status: "queued", inpMs, waitActionComplete: () => completionPromise };
  }

  async _drainEarlyQueue() {
    const batch = this.queue.splice(0, this.queue.length);
    for (const item of batch) {
      if (item.routeGeneration !== this.routeGeneration || this.state !== "Active") {
        item.completionResolve?.({ status: "cancelled_stale_generation" });
        continue;
      }
      if (item.requiresUserGesture) {
        this._renderErrorSurface(
          "KWU3_USER_GESTURE_REQUIRED",
          `action '${item.actionName}' requires fresh user gesture; tap again to confirm`
        );
        item.completionResolve?.({ status: "gesture_expired", code: "KWU3_USER_GESTURE_REQUIRED" });
        continue;
      }
      const res = await this._executeSingle(item, false);
      const firstActionCompleteMs = performance.now() - item.tStart;
      this.onTelemetry({
        type: "action",
        phase: "replayed_early",
        actionName: item.actionName,
        inpMs: 0,
        firstActionCompleteMs,
      });
      item.completionResolve?.({ ...res, firstActionCompleteMs });
    }
  }

  async _executeSingle(item, liveGesture) {
    if (item.idempotencyToken && this.executedSubmitTokens.has(item.idempotencyToken)) {
      return { status: "deduplicated_idempotent" };
    }
    const fn = this.handlers?.[item.actionName];
    if (typeof fn !== "function") {
      this._renderErrorSurface("KWU3_MISSING_ACTION", `missing handler '${item.actionName}'`);
      return { status: "error", code: "KWU3_MISSING_ACTION" };
    }
    try {
      const liveValue = typeof item.target?.value === "string" ? item.target.value : item.valueSnapshot;
      if (item.idempotencyToken) {
        this.executedSubmitTokens.add(item.idempotencyToken);
      }
      const result = await fn({
        target: item.target,
        value: liveValue,
        selectionStart: item.selectionStart,
        selectionEnd: item.selectionEnd,
        isComposing: item.isComposing,
        liveGesture,
        idempotencyToken: item.idempotencyToken,
      });
      return { status: "completed", result };
    } catch (err) {
      this._renderErrorSurface(err.code || "KWU3_HANDLER_ERROR", err.message || String(err));
      return { status: "error", code: err.code || "KWU3_HANDLER_ERROR" };
    }
  }

  dispose() {
    this.state = "Disposed";
    this._syncStateAttr();
    const dropped = this.queue.splice(0, this.queue.length);
    for (const item of dropped) {
      item.completionResolve?.({ status: "disposed" });
    }
    this.handlers = null;
  }
}
