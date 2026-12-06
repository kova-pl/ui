// Shared SPA navigation state machine + Browser History/Link adapter &
// headless Native SPA host adapter for cross-surface parity (KOV-703 / Web U6).

export function compileRouteTable(routes) {
  return routes.map((r) => {
    const parts = r.pattern.split("/").filter(Boolean);
    return { ...r, parts };
  });
}

export function matchRoute(compiledRoutes, rawUrl) {
  const u = new URL(rawUrl, "https://kova.local");
  const segs = u.pathname.split("/").filter(Boolean);

  for (const r of compiledRoutes) {
    const params = {};
    let matched = true;
    let si = 0;
    for (let pi = 0; pi < r.parts.length; pi++) {
      const token = r.parts[pi];
      if (token.startsWith("*")) {
        params[token.slice(1)] = segs.slice(si).map(decodeURIComponent).join("/");
        si = segs.length;
        break;
      }
      if (si >= segs.length) {
        matched = false;
        break;
      }
      if (token.startsWith(":")) {
        params[token.slice(1)] = decodeURIComponent(segs[si]);
      } else if (token !== segs[si]) {
        matched = false;
        break;
      }
      si++;
    }
    if (matched && si === segs.length) {
      return {
        route_id: r.route_id,
        canonical_path: u.pathname,
        params,
        query: Object.fromEntries(u.searchParams.entries()),
        hash: u.hash ? u.hash.slice(1) : "",
        not_found: false,
      };
    }
  }
  return {
    route_id: "route.system.not_found",
    canonical_path: u.pathname,
    params: {},
    query: Object.fromEntries(u.searchParams.entries()),
    hash: u.hash ? u.hash.slice(1) : "",
    not_found: true,
  };
}

export function shouldInterceptAnchorClick(event, anchorInfo, currentOrigin = "https://kova.local") {
  if (!event || event.defaultPrevented) return false;
  if (event.button !== undefined && event.button !== 0) return false;
  if (event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return false;
  if (!anchorInfo || !anchorInfo.href) return false;
  if (anchorInfo.hasDownload) return false;
  if (anchorInfo.target && anchorInfo.target !== "_self") return false;
  if (anchorInfo.rel && /\bexternal\b/i.test(anchorInfo.rel)) return false;
  const resolved = new URL(anchorInfo.href, currentOrigin);
  if (resolved.origin !== currentOrigin) return false;
  return true;
}

export class PortableSpaCoordinator {
  constructor(routes, adapterKind = "web_browser") {
    this.compiled = compileRouteTable(routes);
    this.adapterKind = adapterKind;
    this.navEpoch = 0;
    this.historyStack = [];
    this.historyIndex = -1;
    this.scrollTable = new Map();
    this.disposedScenes = [];
    this.activeScene = null;
    this.stateLog = [];
  }

  boot(initialPath, mode = "spa") {
    if (this.adapterKind === "native_spa" && mode !== "spa") {
      throw new Error("KWEB0008/KS1_001: non-Web SPA host does not use client SSR/SSG mode");
    }
    this.navEpoch += 1;
    const match = matchRoute(this.compiled, initialPath);
    this.historyStack = [{ path: initialPath, scrollY: 0, focusId: "main.heading" }];
    this.historyIndex = 0;
    this.activeScene = {
      route_id: match.route_id,
      canonical_path: match.canonical_path,
      params: match.params,
      phase: "Active",
      epoch: this.navEpoch,
      ownerAlive: true,
    };
    this.stateLog.push(`boot:${match.route_id}:${JSON.stringify(match.params)}`);
    return { ...this.activeScene };
  }

  navigate(nextPath, { replace = false, currentScrollY = 0, currentFocusId = "" } = {}) {
    if (this.activeScene) {
      this.scrollTable.set(this.historyIndex, { scrollY: currentScrollY, focusId: currentFocusId });
      const nextMatch = matchRoute(this.compiled, nextPath);
      if (nextMatch.route_id !== this.activeScene.route_id) {
        this.activeScene.phase = "Disposed";
        this.activeScene.ownerAlive = false;
        this.disposedScenes.push(this.activeScene.route_id);
      }
    }
    this.navEpoch += 1;
    const match = matchRoute(this.compiled, nextPath);
    const entry = { path: nextPath, scrollY: 0, focusId: "main.heading" };
    if (replace) {
      this.historyStack[this.historyIndex] = entry;
    } else {
      this.historyStack = this.historyStack.slice(0, this.historyIndex + 1);
      this.historyStack.push(entry);
      this.historyIndex = this.historyStack.length - 1;
    }
    this.activeScene = {
      route_id: match.route_id,
      canonical_path: match.canonical_path,
      params: match.params,
      phase: "Active",
      epoch: this.navEpoch,
      ownerAlive: true,
    };
    this.stateLog.push(`${replace ? "replace" : "push"}:${match.route_id}:${JSON.stringify(match.params)}`);
    return { ...this.activeScene };
  }

  pop(delta) {
    const target = this.historyIndex + delta;
    if (target < 0 || target >= this.historyStack.length) return null;
    if (this.activeScene) {
      this.activeScene.phase = "Disposed";
      this.activeScene.ownerAlive = false;
      this.disposedScenes.push(this.activeScene.route_id);
    }
    this.historyIndex = target;
    this.navEpoch += 1;
    const entry = this.historyStack[target];
    const match = matchRoute(this.compiled, entry.path);
    const restored = this.scrollTable.get(target) || { scrollY: entry.scrollY, focusId: entry.focusId };
    this.activeScene = {
      route_id: match.route_id,
      canonical_path: match.canonical_path,
      params: match.params,
      phase: "Active",
      epoch: this.navEpoch,
      ownerAlive: true,
      restoredViewport: restored,
    };
    this.stateLog.push(`pop:${match.route_id}:${JSON.stringify(match.params)}`);
    return { ...this.activeScene };
  }

  commitAsyncLoaderResult(originEpoch, payloadKey, payloadValue) {
    if (!this.activeScene || !this.activeScene.ownerAlive || this.activeScene.phase !== "Active") {
      return { accepted: false, reason: "scene_disposed" };
    }
    if (originEpoch !== this.navEpoch) {
      return { accepted: false, reason: "stale_epoch" };
    }
    this.stateLog.push(`async:${payloadKey}=${payloadValue}`);
    return { accepted: true, reason: "ok" };
  }
}
