// SPDX-License-Identifier: Apache-2.0 OR MIT
// Phased MountBatch DOM Scheduler, Keyed 1k/10k Virtual List (Focus/IME/ARIA Safe),
// Real Macrotask Cooperative Task Slicer & Idempotent bfcache/History SPA Lifecycle (KOV-718 / Web P4).

export class KovaDomSchedulerError extends Error {
  constructor(code, detail) {
    super(`[${code}] ${detail}`);
    this.name = "KovaDomSchedulerError";
    this.code = code;
  }
}

function nowMs() {
  return typeof performance !== "undefined" && typeof performance.now === "function"
    ? performance.now()
    : Date.now();
}

// 1. Phased MountBatch Scheduler: Strictly separates ALL DOM geometry reads before ALL coalesced DOM writes
export function createPhasedMountBatchScheduler() {
  let phase = "idle"; // "idle" | "measure_read" | "mutate_write"
  const readQueue = [];
  const dirtyWrites = new Map(); // `${nodeKey}::${propKey}` -> { nodeKey, propKey, writeFn }
  const postCommitHooks = [];

  const stats = {
    flushes: 0,
    readsExecuted: 0,
    writesScheduled: 0,
    writesCoalescedAway: 0,
    writesCommitted: 0,
    phaseSequenceCheckPassed: true,
    measureMsTotal: 0,
    mutateMsTotal: 0,
  };

  function scheduleRead(nodeKey, readFn) {
    readQueue.push({ nodeKey, readFn });
  }

  function markDirtyWrite(nodeKey, propKey, writeFn) {
    if (phase === "measure_read") {
      stats.phaseSequenceCheckPassed = false;
      throw new KovaDomSchedulerError(
        "KW_P4_WRITE_DURING_READ_PHASE",
        `forbidden DOM write '${nodeKey}.${propKey}' during MeasureRead phase (causes forced synchronous layout)`
      );
    }
    stats.writesScheduled += 1;
    const compositeKey = `${nodeKey}::${propKey}`;
    if (dirtyWrites.has(compositeKey)) {
      stats.writesCoalescedAway += 1;
    }
    dirtyWrites.set(compositeKey, { nodeKey, propKey, writeFn });
  }

  function schedulePostCommit(hookFn) {
    postCommitHooks.push(hookFn);
  }

  function flushSync() {
    const phaseLog = [];
    const readResults = {};

    phase = "measure_read";
    const tRead0 = nowMs();
    while (readQueue.length > 0) {
      const item = readQueue.shift();
      phaseLog.push("read");
      readResults[item.nodeKey] = item.readFn();
      stats.readsExecuted += 1;
    }
    stats.measureMsTotal += nowMs() - tRead0;

    phase = "mutate_write";
    const tWrite0 = nowMs();
    const pendingWrites = [...dirtyWrites.values()];
    dirtyWrites.clear();
    for (const w of pendingWrites) {
      phaseLog.push("write");
      w.writeFn(readResults);
      stats.writesCommitted += 1;
    }
    stats.mutateMsTotal += nowMs() - tWrite0;

    phase = "idle";
    while (postCommitHooks.length > 0) {
      const fn = postCommitHooks.shift();
      fn(readResults);
    }
    stats.flushes += 1;
    return { readResults, phaseLog, writesCommitted: pendingWrites.length };
  }

  return {
    scheduleRead,
    markDirtyWrite,
    schedulePostCommit,
    flushSync,
    getPhase: () => phase,
    getStats: () => ({ ...stats }),
  };
}

// 2. Real Macrotask Yield Primitive (MessageChannel / scheduler.yield / setTimeout)
// Explicitly forbids recursive microtask (`Promise.resolve().then`) fake yielding!
export function createMacrotaskYielder(strategy = "message_channel") {
  if (strategy === "microtask" || strategy === "promise_then") {
    throw new KovaDomSchedulerError(
      "KW_P4_FAKE_MICROTASK_YIELD_FORBIDDEN",
      "recursive microtask yielding starves rendering and input; use scheduler.yield, MessageChannel, or setTimeout"
    );
  }

  return function yieldToBrowserMain() {
    if (strategy === "scheduler_yield" && typeof globalThis.scheduler?.yield === "function") {
      return globalThis.scheduler.yield();
    }
    if (strategy === "message_channel" && typeof MessageChannel === "function") {
      return new Promise((resolve) => {
        const ch = new MessageChannel();
        ch.port1.onmessage = () => {
          ch.port1.close?.();
          ch.port2.close?.();
          resolve();
        };
        ch.port2.postMessage(null);
      });
    }
    return new Promise((resolve) => setTimeout(resolve, 0));
  };
}

export async function runTimeSlicedBatch({
  items,
  initialState,
  stepReducer,
  frameBudgetMs = 8.0,
  yieldStrategy = "message_channel",
  signal = null,
}) {
  const yieldMacrotask = createMacrotaskYielder(yieldStrategy);
  let state = initialState;
  const executionOrder = [];
  let sliceStart = nowMs();
  let maxSliceDurationMs = 0;
  let yieldCount = 0;

  for (let i = 0; i < items.length; i++) {
    if (signal?.aborted) {
      return { aborted: true, completedCount: i, state, executionOrder, yieldCount, maxSliceDurationMs };
    }
    state = stepReducer(state, items[i], i);
    executionOrder.push(items[i].id ?? i);

    const elapsed = nowMs() - sliceStart;
    if (elapsed >= frameBudgetMs && i + 1 < items.length) {
      maxSliceDurationMs = Math.max(maxSliceDurationMs, elapsed);
      yieldCount += 1;
      await yieldMacrotask();
      sliceStart = nowMs();
    }
  }
  maxSliceDurationMs = Math.max(maxSliceDurationMs, nowMs() - sliceStart);
  return {
    aborted: false,
    completedCount: items.length,
    state,
    executionOrder,
    yieldCount,
    maxSliceDurationMs: Number(maxSliceDurationMs.toFixed(3)),
  };
}

// 3. Keyed 1k / 10k Virtualized List preserving stable DOM node identity, active focus, CJK IME composition & ARIA!
export function createKeyedVirtualList({
  container,
  rowHeightPx = 32,
  viewportHeightPx = 256,
  overscanRows = 3,
  renderRowContent,
}) {
  const doc = container.ownerDocument;
  container.setAttribute("role", "listbox");
  container.style.position = "relative";
  container.style.overflowY = "auto";
  container.style.height = `${viewportHeightPx}px`;

  const runway = doc.createElement("div");
  runway.setAttribute("data-kova-virtual-runway", "true");
  runway.style.position = "relative";
  runway.style.width = "100%";
  container.appendChild(runway);

  const mountedNodesByKey = new Map(); // key -> HTMLElement
  const composingKeys = new Set();
  let currentItems = [];
  let scrollTopPx = 0;
  let domCreations = 0;
  let preservedPinnedHits = 0;

  function computeTargetIndices() {
    const total = currentItems.length;
    if (total === 0) return [];
    const rawStart = Math.floor(scrollTopPx / rowHeightPx);
    const visCount = Math.ceil(viewportHeightPx / rowHeightPx);
    const start = Math.max(0, rawStart - overscanRows);
    const end = Math.min(total, rawStart + visCount + overscanRows);

    const wantedIndices = new Set();
    for (let idx = start; idx < end; idx++) {
      wantedIndices.add(idx);
    }

    // Pin any mounted item that currently owns document.activeElement OR active CJK IME composition!
    const activeEl = doc.activeElement;
    for (let idx = 0; idx < total; idx++) {
      const key = String(currentItems[idx].key);
      const existingNode = mountedNodesByKey.get(key);
      if (!existingNode) continue;
      const hasFocus = activeEl && (existingNode === activeEl || existingNode.contains(activeEl));
      const hasIme = composingKeys.has(key);
      if ((hasFocus || hasIme) && !wantedIndices.has(idx)) {
        wantedIndices.add(idx);
        preservedPinnedHits += 1;
      }
    }
    return [...wantedIndices].sort((a, b) => a - b);
  }

  function commitWindow() {
    const total = currentItems.length;
    runway.style.height = `${total * rowHeightPx}px`;
    const indices = computeTargetIndices();
    const wantedKeys = new Set(indices.map((i) => String(currentItems[i].key)));

    // Unmount off-window rows that have NEITHER focus NOR active IME composition
    for (const [key, el] of [...mountedNodesByKey.entries()]) {
      if (!wantedKeys.has(key)) {
        el.remove();
        mountedNodesByKey.delete(key);
      }
    }

    // Mount or update in-place without disturbing focused / IME-composing DOM subtree!
    for (const idx of indices) {
      const item = currentItems[idx];
      const key = String(item.key);
      let rowEl = mountedNodesByKey.get(key);
      if (!rowEl) {
        rowEl = doc.createElement("div");
        rowEl.setAttribute("role", "option");
        rowEl.setAttribute("data-kova-key", key);
        rowEl.style.position = "absolute";
        rowEl.style.left = "0";
        rowEl.style.right = "0";
        rowEl.style.height = `${rowHeightPx}px`;

        rowEl.addEventListener("compositionstart", () => composingKeys.add(key));
        rowEl.addEventListener("compositionend", () => composingKeys.delete(key));

        renderRowContent(rowEl, item, idx, doc);
        runway.appendChild(rowEl);
        mountedNodesByKey.set(key, rowEl);
        domCreations += 1;
      }

      // Always keep ARIA & position metadata synchronized without recreating input elements!
      rowEl.style.transform = `translateY(${idx * rowHeightPx}px)`;
      rowEl.setAttribute("aria-setsize", String(total));
      rowEl.setAttribute("aria-posinset", String(idx + 1));
    }
    return {
      totalItems: total,
      mountedCount: mountedNodesByKey.size,
      domCreations,
      preservedPinnedHits,
    };
  }

  return {
    setItems(items) {
      currentItems = items;
      return commitWindow();
    },
    setScrollTop(nextScrollTopPx) {
      scrollTopPx = Math.max(0, Number(nextScrollTopPx) || 0);
      container.scrollTop = scrollTopPx;
      return commitWindow();
    },
    getMountedElementByKey: (key) => mountedNodesByKey.get(String(key)) || null,
    getStats: () => ({
      totalItems: currentItems.length,
      mountedCount: mountedNodesByKey.size,
      domCreations,
      preservedPinnedHits,
      composingKeys: [...composingKeys],
    }),
  };
}

// 4. Idempotent Web SPA Lifecycle (history / bfcache / pageshow / focus-scroll / reduced-motion / cost split)
export function createWebSpaLifecycleController({
  win = globalThis.window,
  doc = globalThis.document,
  batchScheduler = createPhasedMountBatchScheduler(),
  prefersReducedMotionOverride = null,
} = {}) {
  let attached = false;
  let listenerAbort = null;
  let activeListenerRegistrations = 0;
  let navEpoch = 0;
  let currentPath = "/home";
  let currentAbortController = null;
  const viewportHistory = new Map(); // path -> { scrollX, scrollY, focusId }

  const metrics = {
    sharedRouteMatchMs: 0,
    sharedStateTransitionMs: 0,
    webHistoryBfcacheSyncMs: 0,
    kovaCustomSpaRouteReadyMs: [],
    bfcacheRestores: 0,
    popstateCount: 0,
    suppressedStaleNavCount: 0,
    committedNavigations: [],
  };

  function isReducedMotionPreferred() {
    if (typeof prefersReducedMotionOverride === "boolean") {
      return prefersReducedMotionOverride;
    }
    return Boolean(win?.matchMedia?.("(prefers-reduced-motion: reduce)")?.matches);
  }

  function getAnimationBudget() {
    if (isReducedMotionPreferred()) {
      return { mode: "reduced_motion_instant", maxDurationMs: 0, maxConcurrentAnimations: 0 };
    }
    return { mode: "full_motion_budgeted", maxDurationMs: 180, maxConcurrentAnimations: 4 };
  }

  function saveCurrentViewport() {
    if (!doc) return;
    const activeId = doc.activeElement?.id || "";
    viewportHistory.set(currentPath, {
      scrollX: Number(win?.scrollX ?? 0),
      scrollY: Number(win?.scrollY ?? 0),
      focusId: activeId,
    });
  }

  function restoreViewportFor(path, isBackForwardOrBfcache) {
    if (!doc) return { restoredFocusId: "", restoredScrollY: 0 };
    if (isBackForwardOrBfcache && viewportHistory.has(path)) {
      const snap = viewportHistory.get(path);
      if (snap.focusId) {
        doc.getElementById(snap.focusId)?.focus?.();
      }
      if (typeof win?.scrollTo === "function") {
        win.scrollTo(snap.scrollX, snap.scrollY);
      }
      return { restoredFocusId: snap.focusId, restoredScrollY: snap.scrollY };
    }
    const heading = doc.querySelector("[data-kova-route-heading]");
    if (heading?.focus) {
      heading.setAttribute("tabindex", "-1");
      heading.focus();
    }
    return { restoredFocusId: heading?.id || "", restoredScrollY: 0 };
  }

  async function navigate(targetPath, { trigger = "push", asyncLoader = null, renderDom = null } = {}) {
    const tNav0 = nowMs();
    saveCurrentViewport();

    // Cancel any previous in-flight SPA route loader deterministically!
    if (currentAbortController) {
      currentAbortController.abort();
    }
    const myCtrl = new AbortController();
    currentAbortController = myCtrl;
    const myEpoch = ++navEpoch;

    // Shared Native/Web SPA route match timing
    const tMatch0 = nowMs();
    const normalizedPath = targetPath.startsWith("/") ? targetPath : `/${targetPath}`;
    metrics.sharedRouteMatchMs += nowMs() - tMatch0;

    let loadedData = null;
    if (typeof asyncLoader === "function") {
      try {
        loadedData = await asyncLoader({ signal: myCtrl.signal, epoch: myEpoch, path: normalizedPath });
      } catch (err) {
        if (myCtrl.signal.aborted || err?.name === "AbortError") {
          metrics.suppressedStaleNavCount += 1;
          return { committed: false, reason: "aborted_by_newer_navigation", epoch: myEpoch };
        }
        throw err;
      }
    }

    // Monotonic epoch check: stale async completion NEVER commits after navigation cancel or newer push/pop!
    if (myEpoch !== navEpoch || myCtrl.signal.aborted) {
      metrics.suppressedStaleNavCount += 1;
      return { committed: false, reason: "stale_navigation_epoch_suppressed", epoch: myEpoch };
    }

    const tState0 = nowMs();
    currentPath = normalizedPath;
    metrics.sharedStateTransitionMs += nowMs() - tState0;

    const tHist0 = nowMs();
    if (trigger === "push" && win?.history?.pushState) {
      try {
        win.history.pushState({ kovaPath: normalizedPath, epoch: myEpoch }, "", normalizedPath);
      } catch {
        // opaque about:blank origins disallow cross-url pushState; keep state in controller
      }
    }
    metrics.webHistoryBfcacheSyncMs += nowMs() - tHist0;

    if (typeof renderDom === "function") {
      batchScheduler.markDirtyWrite(`route:${normalizedPath}`, "content", () => {
        renderDom(loadedData, getAnimationBudget());
      });
    }
    const restored = { value: null };
    batchScheduler.schedulePostCommit(() => {
      restored.value = restoreViewportFor(normalizedPath, trigger === "popstate" || trigger === "bfcache");
    });
    batchScheduler.flushSync();

    const customReadyMs = Number((nowMs() - tNav0).toFixed(3));
    metrics.kovaCustomSpaRouteReadyMs.push(customReadyMs);
    metrics.committedNavigations.push({ path: normalizedPath, epoch: myEpoch, trigger, animBudget: getAnimationBudget() });

    return {
      committed: true,
      path: normalizedPath,
      epoch: myEpoch,
      restored: restored.value,
      animationBudget: getAnimationBudget(),
      kovaCustomSpaRouteReadyMs: customReadyMs,
    };
  }

  function attachListeners() {
    // Strictly idempotent: repeated attachListeners() or bfcache pageshow NEVER adds duplicate listeners!
    if (attached || !win?.addEventListener) {
      return { attached, activeListenerRegistrations };
    }
    listenerAbort = new AbortController();
    const { signal } = listenerAbort;

    win.addEventListener(
      "popstate",
      (ev) => {
        metrics.popstateCount += 1;
        const nextPath = ev?.state?.kovaPath || currentPath;
        navigate(nextPath, { trigger: "popstate" }).catch(() => {});
      },
      { signal }
    );
    win.addEventListener(
      "pageshow",
      (ev) => {
        if (ev?.persisted) {
          metrics.bfcacheRestores += 1;
          // Cancel stale pre-freeze async tasks & restore viewport idempotently without re-binding listeners!
          if (currentAbortController) currentAbortController.abort();
          navEpoch += 1;
          const t0 = nowMs();
          restoreViewportFor(currentPath, true);
          metrics.webHistoryBfcacheSyncMs += nowMs() - t0;
        }
      },
      { signal }
    );
    attached = true;
    activeListenerRegistrations += 2;
    return { attached, activeListenerRegistrations };
  }

  function dispose() {
    if (currentAbortController) currentAbortController.abort();
    if (listenerAbort) {
      listenerAbort.abort();
      listenerAbort = null;
    }
    if (attached) {
      activeListenerRegistrations = 0;
      attached = false;
    }
  }

  function getLifecycleCostReport() {
    const bStats = batchScheduler.getStats();
    return {
      schema_version: "kova-web-p4-spa-report.v1",
      shared_native_and_web_spa_contract: {
        current_path: currentPath,
        active_nav_epoch: navEpoch,
        shared_route_match_ms: Number(metrics.sharedRouteMatchMs.toFixed(4)),
        shared_state_transition_ms: Number(metrics.sharedStateTransitionMs.toFixed(4)),
        suppressed_stale_async_navigations: metrics.suppressedStaleNavCount,
      },
      web_specific_dom_and_history_cost: {
        dom_measure_ms: Number(bStats.measureMsTotal.toFixed(4)),
        dom_mutate_ms: Number(bStats.mutateMsTotal.toFixed(4)),
        writes_coalesced_away: bStats.writesCoalescedAway,
        web_history_bfcache_sync_ms: Number(metrics.webHistoryBfcacheSyncMs.toFixed(4)),
        active_listener_registrations: activeListenerRegistrations,
        bfcache_restores: metrics.bfcacheRestores,
        popstate_events_handled: metrics.popstateCount,
      },
      spa_route_readiness_telemetry: {
        metric_name: "kova_self_defined_spa_route_ready_ms",
        self_defined: true,
        claims_official_browser_lcp: false,
        samples_ms: [...metrics.kovaCustomSpaRouteReadyMs],
      },
      animation_budget: getAnimationBudget(),
    };
  }

  return {
    attachListeners,
    navigate,
    saveCurrentViewport,
    getAnimationBudget,
    getLifecycleCostReport,
    dispose,
  };
}
