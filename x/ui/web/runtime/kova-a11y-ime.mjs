// SPDX-License-Identifier: Apache-2.0 OR MIT
// Browser Native Interaction, IME Composition Guard, bfcache Adapter, Canvas AX Projection
// & Honest Degraded Capability Matrix (KOV-708 / Web U5).

export function evaluateRuntimeCapabilities({ jsEnabled = true, wasmSupported = true, requiresNativeWindowHud = false, hasJsFallback = false } = {}) {
  if (requiresNativeWindowHud) {
    return {
      supported: false,
      code: "KWU5_NATIVE_ONLY_UNSUPPORTED",
      mode: "rejected",
      userNotice: "This feature requires a native desktop/mobile window host and is explicitly unavailable in Web browsers.",
    };
  }
  if (!jsEnabled) {
    return {
      supported: true,
      code: "OK_NO_JS_DECLARATIVE",
      mode: "declarative_html_form_links",
      interactiveIslandsActive: false,
    };
  }
  if (!wasmSupported) {
    if (hasJsFallback) {
      return {
        supported: true,
        code: "OK_JS_FALLBACK_WITHOUT_WASM",
        mode: "js_only_degraded",
        interactiveIslandsActive: true,
      };
    }
    return {
      supported: false,
      code: "KWU5_WASM_REQUIRED",
      mode: "degraded_notice",
      userNotice: "WebAssembly is disabled in this browser; heavy compute tools are unavailable while reading and forms remain active.",
    };
  }
  return {
    supported: true,
    code: "OK_FULL_WEB",
    mode: "js_and_wasm",
    interactiveIslandsActive: true,
  };
}

export class ImeSafeControlledInput {
  constructor(inputEl, { onCommitValue }) {
    this.inputEl = inputEl;
    this.onCommitValue = onCommitValue;
    this.isComposing = false;
    this.deferredServerValue = null;

    inputEl.addEventListener("compositionstart", () => {
      this.isComposing = true;
    });
    inputEl.addEventListener("compositionend", () => {
      this.isComposing = false;
      onCommitValue(inputEl.value);
      if (this.deferredServerValue !== null) {
        this.deferredServerValue = null;
      }
    });
    inputEl.addEventListener("input", (ev) => {
      if (this.isComposing || ev.isComposing) return;
      onCommitValue(inputEl.value);
    });
  }

  applyExternalState(nextVal) {
    // NEVER overwrite input DOM value while CJK IME composition is active!
    if (this.isComposing) {
      this.deferredServerValue = nextVal;
      return false;
    }
    const selStart = this.inputEl.selectionStart;
    const selEnd = this.inputEl.selectionEnd;
    this.inputEl.value = nextVal;
    if (typeof selStart === "number" && typeof selEnd === "number") {
      const clampS = Math.min(selStart, nextVal.length);
      const clampE = Math.min(selEnd, nextVal.length);
      this.inputEl.setSelectionRange(clampS, clampE);
    }
    return true;
  }
}

export function mountCanvasAccessibleSubtree(containerEl, { islandId, widthPx, heightPx, summaryLabel, nodes = [], onActivateNode = () => {} }) {
  const doc = containerEl.ownerDocument;
  containerEl.style.width = `${widthPx}px`;
  containerEl.style.height = `${heightPx}px`;
  containerEl.style.position = "relative";
  containerEl.style.contain = "layout size";
  containerEl.setAttribute("data-kova-canvas-island", islandId);

  const canvas = doc.createElement("canvas");
  canvas.width = widthPx;
  canvas.height = heightPx;
  // Prevent dual-focus & duplicate interactive tree: canvas itself is purely visual (`aria-hidden="true"`, `tabIndex = -1`)!
  canvas.tabIndex = -1;
  canvas.setAttribute("aria-hidden", "true");
  canvas.style.display = "block";
  canvas.style.width = `${widthPx}px`;
  canvas.style.height = `${heightPx}px`;

  const axRoot = doc.createElement("div");
  axRoot.setAttribute("role", "region");
  axRoot.setAttribute("aria-label", summaryLabel);
  axRoot.setAttribute("data-kova-ax-projection", islandId);
  axRoot.style.position = "absolute";
  axRoot.style.inset = "0";
  axRoot.style.pointerEvents = "none";

  for (const item of nodes) {
    const btn = doc.createElement("button");
    btn.type = "button";
    btn.id = item.id;
    btn.textContent = item.label;
    btn.setAttribute("data-kova-ax-node", item.id);
    btn.style.pointerEvents = "auto";
    btn.addEventListener("click", () => onActivateNode(item.id, "click"));
    btn.addEventListener("keydown", (ev) => {
      if (ev.key === "Enter" || ev.key === " ") {
        ev.preventDefault();
        onActivateNode(item.id, `key:${ev.key}`);
      }
    });
    axRoot.appendChild(btn);
  }

  containerEl.replaceChildren(canvas, axRoot);
  return { canvas, axRoot };
}

export function bindBfcacheAndHistoryLifecycle(win, { onRestorePersisted, onPopState }) {
  const handlePageShow = (ev) => {
    if (ev.persisted) {
      onRestorePersisted();
    }
  };
  const handlePop = (ev) => {
    onPopState(win.location.pathname + win.location.search + win.location.hash, ev.state);
  };
  win.addEventListener("pageshow", handlePageShow);
  win.addEventListener("popstate", handlePop);
  return () => {
    win.removeEventListener("pageshow", handlePageShow);
    win.removeEventListener("popstate", handlePop);
  };
}

export const BROWSER_COMPATIBILITY_SIGN_OFF_MATRIX = Object.freeze({
  verifiedLiveInSandbox: [
    { engine: "Blink / V8", browser: "Headless Chromium 156.0.8078.73 (Linux x86_64)", status: "VERIFIED_PASS" },
  ],
  registeredExternalRunnerGaps: [
    { engine: "Gecko / SpiderMonkey", browser: "Firefox Desktop", status: "PENDING_SWARM_MULTI_BROWSER_CI" },
    { engine: "WebKit / JavaScriptCore", browser: "Desktop WebKit / macOS Safari", status: "PENDING_SWARM_MULTI_BROWSER_CI" },
    { engine: "WebKit Mobile", browser: "Real iOS Safari (IME virtual keyboard & visualViewport)", status: "PENDING_REAL_DEVICE_FARM" },
    { engine: "Blink Mobile", browser: "Real Android Chrome (Gboard composition & touch slop)", status: "PENDING_REAL_DEVICE_FARM" },
  ],
});
