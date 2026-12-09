// Regenerate the browser module from the repository root with:
// npx --yes terser@5.51.4 std/wasm/loader/kova-ui-resume.src.mjs --module -c passes=3 -m -o std/wasm/loader/kova-ui-resume.mjs

export const DIRTY_COMPOSITE = 0, DIRTY_PAINT = 1, DIRTY_LAYOUT = 2, DIRTY_TREE = 3
export const OP_SET_COMPOSITE = 0, OP_SET_PAINT = 1, OP_SET_TEXT = 2, OP_SET_ATTR = 3
export const OP_REPLACE_SLOT = 4, OP_INSERT_NODE = 5, OP_MOVE_NODE = 6, OP_REMOVE_NODE = 7, OP_SET_TEXT_SPANS = 8

const string = {type: "string"}
const array = items => ({type: "array", items})
const object = (properties, required = []) => ({type: "object", properties, required})
export const WEB_MCP_SCHEMAS = {
  snapshot: object({}),
  query: object({
    text: string, kind: string, within: string, closed: {type: "boolean"},
    probe_closed: {type: "boolean"}, from: {type: "integer", minimum: 0},
  }),
  act: object({steps: array(object({ref: string, action: string, args: array({})}, ["ref", "action", "args"]))}, ["steps"]),
  commands: object({text: string}),
}
export const WEB_MCP_DESCRIPTIONS = {
  snapshot: "Read the current Kova view",
  query: "Search the Kova view by text, kind, or section",
  act: "Apply a sequence of semantic actions to the Kova view",
  commands: "Find enabled agent-accessible commands in the active focus scope",
}

export function validWebMcpSearch(op, input) {
  const props = WEB_MCP_SCHEMAS[op].properties
  return !!input && typeof input === "object" && !Array.isArray(input) && Object.entries(input).every(([k, v]) =>
    props[k]?.type === "integer" ? Number.isSafeInteger(v) && v >= 0 : typeof v === props[k]?.type)
}

const element = node => node?.nodeType === 1
const children = node => Array.from(node.childNodes)
const localId = node => element(node) ? node.getAttribute("data-kova-node") : null
const utf8 = new TextDecoder("utf-8", {fatal: true, ignoreBOM: true})
const count = (state, tier, k = ["compositeOps", "paintOps", "layoutOps", "treeOps"][tier]) => {
  state.mountOps = ++state.trace.mountOps
  state[k] = ++state.trace[k]
}

function captureValue(text, legacy = false) {
  try {
    return JSON.parse(text, (key, value) => {
      if (/^(?:__proto__|constructor|prototype)$/.test(key)) throw new Error()
      return value
    })
  } catch (error) {
    if (!(error instanceof SyntaxError) || (legacy && /^\s*[{[]/.test(text))) throw error
    return text
  }
}

async function dispatch(state, record, target, event, exact) {
  const [, chunk, callback, capture] =
    /^((?:kova:)?[^:\s\x00-\x1f]+):([\w$][\w$.\-]*)(?::([\s\S]*))?$/.exec(record.trim()) ?? []
  if (!chunk || /^(?:__proto__|constructor|prototype)$/.test(callback)) return
  const value = capture ? (exact ? captureValue(decodeURIComponent(capture)) : (/^\s*[{[]/.test(capture) ? captureValue(capture, true) : (() => {
    let d
    try { d = utf8.decode(Uint8Array.from(atob(capture.replaceAll("-", "+").replaceAll("_", "/")), c => c.charCodeAt(0))) }
    catch { return capture }
    return captureValue(d, true)
  })())) : undefined
  let pending = state._c.get(chunk)
  if (!pending) {
    pending = Promise.resolve().then(() => state.options.loadChunk(chunk))
    state._c.set(chunk, pending)
    pending.catch(() => state._c.delete(chunk))
  }
  const m = await pending
  if (!state.disposed)
    await (typeof m === "function" ? m : m?.[callback] ?? m?.callback ?? m?.handler)
      ?.call(m, value, event, {element: target, event, type: event.type, chunk, callback, capture: value})
}

function listen(state, type) {
  if (state.disposed || state._l.has(type)) return
  const listener = event => {
    for (let node = event.target; node; node = node.parentNode) {
      if (element(node)) {
        const exact = node.getAttribute("data-kova-on-" + type), record = exact ?? node.getAttribute("data-kova-msg")
        if (record !== null) return dispatch(state, record, node, event, exact !== null).catch(() => {})
      }
      if (node === state.root) break
    }
  }
  state.root.addEventListener(type, listener, true)
  state._l.set(type, listener)
}

const resumedRoots = new WeakMap()
const gpuOwners = new WeakMap()

export function dispose(state) {
  if (!state || state.disposed) return
  state.disposed = true
  for (const [t, l] of state._l) state.root.removeEventListener(t, l, true)
  state._l.clear()
  state._c.clear()
  state._g?.forEach(g => g.dispose())
  state._h?.clear()
  state._ao?.dispose()
  state._s()
}

function inRoot(state, node) {
  if (state && !state.disposed) for (; node; node = node.parentNode) if (node === state.root) return true
  return false
}

function containsForeignNode(state, node) {
  const root = resumedRoots.get(node), gpu = gpuOwners.get(node)
  return !!(root && !root.disposed && root !== state || gpu && gpu !== state) ||
    children(node).some(c => containsForeignNode(state, c))
}

function crossesRoot(state, node) {
  for (let parent = node.parentNode; parent; parent = parent.parentNode) {
    const owner = resumedRoots.get(parent)
    if (owner && !owner.disposed) {
      if (owner !== state) return true
      break
    }
  }
  return containsForeignNode(state, node)
}

export function attachWebGpuCanvas(state, canvas, configuration) {
  if (canvas?.tagName !== "CANVAS" || !inRoot(state, canvas)) return null
  const attached = state._g ??= new Map()
  if (gpuOwners.has(canvas)) throw new Error("kova: canvas already has adapter")
  const context = canvas.getContext?.("webgpu")
  if (!context) return null
  const limit = configuration.device.limits.maxTextureDimension2D
  context.configure(configuration)
  const adapter = {
    context,
    resize(width, height, scale = canvas.ownerDocument.defaultView?.devicePixelRatio ?? 1) {
      if (attached.get(canvas) !== adapter || ![width, height, scale].every(Number.isFinite) ||
          width < 0 || height < 0 || scale <= 0) return false
      const pixels = size => Math.min(limit, Math.max(1, Math.ceil(size * scale)))
      const w = pixels(width), h = pixels(height)
      if (canvas.width !== w) canvas.width = w
      if (canvas.height !== h) canvas.height = h
      return true
    },
    dispose() {
      if (attached.get(canvas) !== adapter) return
      attached.delete(canvas)
      gpuOwners.delete(canvas)
      context.unconfigure()
    },
  }
  attached.set(canvas, adapter)
  gpuOwners.set(canvas, state)
  return adapter
}

let hatchGeneration = 0n

export function createHtmlHatches(state) {
  if (state._h) return state._h
  const nodes = new Map(), keys = new Map(), leases = new Map()
  const view = lease => {
    const node = nodes.get(leases.get(lease))
    return inRoot(state, node) ? node : null
  }
  const acquire = (key, kind) => {
    if (kind !== 4 || !inRoot(state, nodes.get(key))) return 0n
    const lease = ++hatchGeneration
    leases.set(lease, key)
    return lease
  }
  const release = lease => { leases.delete(lease) }
  const revoke = key => {
    const node = nodes.get(key)
    if (!node) return false
    keys.delete(node)
    return nodes.delete(key)
  }
  return state._h = {
    publish(node) {
      const type = node?.ownerDocument?.defaultView?.HTMLElement
      if (!type || !(node instanceof type) || !inRoot(state, node)) return 0n
      let key = keys.get(node)
      if (!key) { keys.set(node, key = ++hatchGeneration); nodes.set(key, node) }
      return key
    },
    revoke,
    view,
    withView(key, visit) {
      const lease = acquire(key, 4)
      if (!lease) return false
      try { visit(() => view(lease)) } finally { release(lease) }
      return true
    },
    imports: {
      kova_ui_hatch_acquire: acquire,
      kova_ui_hatch_resolve: (lease, kind) => kind === 4 && view(lease) ? lease : 0n,
      kova_ui_hatch_release: release,
    },
    remove(node) { revoke(keys.get(node)) },
    clear() { nodes.clear(); keys.clear(); leases.clear() },
  }
}

export async function createAgent(state, options) {
  const bridge = await import("./kova-ui-agent.mjs")
  return bridge.createAgent(state, options)
}

export async function registerWebMcpTools(agent, options) {
  const bridge = await import("./kova-ui-agent.mjs")
  return bridge.registerWebMcpTools(agent, options)
}

const scopeCache = new WeakMap(), emptyScope = Object.freeze([])

const scopeKey = scope => Object.isFrozen(scope)
  ? (scopeCache.get(scope) ?? (scopeCache.set(scope, scope = JSON.stringify(scope)), scope))
  : JSON.stringify(scope)

const single = c => c?.size === 1 ? c.values().next().value : undefined
class Occurrences extends Map {
  m = new Map()
  f = null

  get(id, scope) {
    if (this.f?.(), id != null)
      return scope == null ? super.get(String(id)) : single(this.m.get(String(id))?.get(scopeKey(scope)))
  }

  has(id) { return this.get(id) !== undefined }

  u(id, paths) {
    const v = single(single(paths))
    return v ? super.set(id, v) : super.delete(id)
  }

  a(id, scope, value) {
    let paths = this.m.get(id)
    if (!paths) this.m.set(id, paths = new Map())
    const path = scopeKey(scope)
    let entries = paths.get(path)
    if (!entries) paths.set(path, entries = new Set())
    entries.add(value)
    this.u(id, paths)
    return () => {
      entries.delete(value)
      if (!entries.size) paths.delete(path)
      if (!paths.size) this.m.delete(id)
      this.u(id, paths)
    }
  }
}

function pairAnchors(nodes) {
  let opens, anchors
  for (const node of nodes) {
    if (node.nodeType !== 8) continue
    const match = /^(\/?)(?:k:([\w.-]+)|kova-row(?::((?:[0-9a-f]{2})*))?)$/.exec(node.data.trim())
    if (!match) continue
    const [, close, id, hex] = match
    if (close) {
      if (hex === undefined && opens?.at(-1)?.id === id) opens.pop().end = node
    } else if (id || hex !== undefined) {
      let key
      if (!id) try {
        key = utf8.decode(Uint8Array.from(hex.match(/../g) ?? [], byte => parseInt(byte, 16)))
      } catch { continue }
      const range = {id, key, start: node, end: null, parent: node.parentNode}
      ;(opens ??= []).push(range)
      ;(anchors ??= new Map()).set(node, range)
    }
  }
  return anchors
}

function indexSubtree(state, nodes, scope, mode) {
  const anchors = mode === 1 ? null : pairAnchors(nodes), scopes = anchors && []
  for (const node of nodes) {
    if (scopes && node === scopes.at(-1)?.end) scope = scopes.pop().scope
    const range = anchors?.get(node)
    if (range) {
      const inner = range.end ? Object.freeze([...scope, range.id ?? [range.key]]) : scope
      range.i = inner
      if (range.id) state._e.set(node, state.slots.a(range.id, scope, range))
      else if (range.end) state._r.set(node, range)
      if (range.end) {
        scopes.push({end: range.end, scope})
        scope = inner
      }
    }
    if (element(node)) {
      if (mode !== 1) {
        const id = localId(node)
        if (id) state._e.set(node, state.nodes.a(id, scope, node))
      }
      if (mode !== 0)
        for (const name of node.getAttributeNames()) {
          if (name === "data-kova-msg") {
            for (const type of "click input change submit keydown".split(" ")) listen(state, type)
          } else if (name.startsWith("data-kova-on-")) {
            const type = name.slice(13)
            if (/^[a-z][a-z0-9-]*$/.test(type)) listen(state, type)
          }
        }
      if (node.childNodes.length) indexSubtree(state, node.childNodes, scope, mode)
    }
  }
}

function unindexSubtree(state, node, removed) {
  if (removed) { state._g?.get(node)?.dispose(); state._h?.remove(node) }
  state._e.get(node)?.()
  state._e.delete(node)
  state._r.delete(node)
  for (const child of node.childNodes) unindexSubtree(state, child, removed)
}

export function createKovaRoot(root, options = {}) {
  if (!element(root)) throw new TypeError("kova: root required")
  const trace = {mountOps: 0, compositeOps: 0, paintOps: 0, layoutOps: 0, treeOps: 0, rootRemounts: 0}
  const nodes = new Occurrences(), slots = new Occurrences()
  const state = {
    ...trace, trace, root, options, nodes, slots,
    _e: new WeakMap(), _r: new WeakMap(), _l: new Map(), _c: new Map(),
  }
  nodes.f = slots.f = () => {
    nodes.f = slots.f = null
    indexSubtree(state, [root], emptyScope, 0)
  }
  state.dispose = () => dispose(state)
  const doc = root.ownerDocument, composing = new Set(), tgt = e => e.composedPath?.()[0] ?? e.target
  const start = e => composing.add(tgt(e)), end = e => composing.delete(tgt(e))
  const active = () => { let n = doc.activeElement; while (n?.shadowRoot?.activeElement) n = n.shadowRoot.activeElement; return n }
  doc.addEventListener?.("compositionstart", start, true)
  doc.addEventListener?.("compositionend", end, true)
  state.isHumanEditing = () => { const n = active(); return composing.size > 0 || /^(?:INPUT|TEXTAREA)$/.test(n?.tagName) || !!n?.isContentEditable }
  state.guardHumanFocus = action => {
    const n = active(); let sel
    try { sel = [n?.selectionStart, n?.selectionEnd] } catch {}
    const restore = () => {
      if (n && active() !== n) n.focus?.({preventScroll: true})
      if (sel?.every(Number.isInteger)) try { [n.selectionStart, n.selectionEnd] = sel } catch {}
    }
    let res
    try { res = action() } catch (e) { restore(); throw e }
    return typeof res?.then === "function" ? res.finally(restore) : (restore(), res)
  }
  state._s = () => {
    doc.removeEventListener?.("compositionstart", start, true)
    doc.removeEventListener?.("compositionend", end, true)
    composing.clear()
  }
  indexSubtree(state, [root], emptyScope, 1)
  resumedRoots.set(root, state)
  if (options.accessibility?.active) loadVirtualAccessibility(state).catch(error => { state.lastError = error })
  return state
}

export {createKovaRoot as resumeKovaRoot}

export async function loadVirtualAccessibility(state) {
  if (!state || state.disposed) return null
  return state._al ??= import("./kova-ui-a11y.mjs").then(({createAccessibilityOverlay}) => {
    if (state.disposed) return null
    return state._ao = createAccessibilityOverlay(state, state.options.accessibility)
  })
}

const styles = new Map()
;[
  "transform opacity",
  "background-color color border-color box-shadow border-radius",
  "width height min-width min-height max-width max-height padding margin gap flex flex-direction align-items justify-content font-family font-size border-width",
].forEach((s, t) => s.split(" ").forEach(n => styles.set(n.replaceAll("-", ""), [n, t])))
const direct = {scrolltop: "scrollTop", scrollleft: "scrollLeft", classname: "className"}

function patchNode(state, op) {
  const node = element(op.node) ? op.node : state.nodes.get(op.nodeId ?? op.key, op.scope)
  if (!node) return
  const rawKey = String(op.attr ?? op.prop ?? op.property ?? "").toLowerCase(), name = rawKey.replace(/[^a-z0-9]/g, "")
  const value = op.value ?? op.text ?? op[name]
  let tier = op.op === 8 ? 1 : Math.min(op.op, 2)
  switch (op.op) {
    case 0:
    case 1: {
      const css = styles.get(name)
      tier = css?.[1] ?? (name === "classname" ? 1 : 0)
      if (!tier !== !op.op) return
      if (css) {
        const text = String(value ?? "")
        if (/[;{}\\]|(?:url|expression)\s*\(/i.test(text)) return
        node.style.setProperty(css[0], text)
      } else if (Object.hasOwn(direct, name)) {
        node[direct[name]] = name === "classname" ? String(value ?? "") : value
      } else return
      break
    }
    case 2:
    case 8: {
      const text = String(value ?? "")
      if (op.op < 8 && node.tagName === "IMG") { node.setAttribute("alt", text); break }
      if (op.op < 8 && node.tagName === "INPUT") { node.value = text; break }
      const id = localId(node), [range, dup] = [...(pairAnchors(node.childNodes)?.values() ?? [])].filter(r => r.id === id && r.end)
      if (!range || dup) return
      const old = contents(range), doc = node.ownerDocument, spans = op.op === 8 ? op.spans ?? [] : op.spans, out = []
      if (spans != null) {
        if (!Array.isArray(spans)) return
        const raw = new TextEncoder().encode(op.op === 8 && value == null ? old.map(n => n.textContent).join("") : text)
        const hex = c => "#" + (c >>> 0).toString(16).padStart(8, 0)
        let at = 0
        try {
          for (const s of spans) {
            const x = s?.byte_begin, y = s?.byte_end, fg = s?.color ?? 0, bg = s?.bg ?? 0
            if (![x, y, fg, bg].every(Number.isInteger) || x < at || y <= x || y > raw.length) return
            if (x > at) out.push(doc.createTextNode(utf8.decode(raw.slice(at, x))))
            const el = doc.createElement("span")
            el.textContent = utf8.decode(raw.slice(x, y))
            if (fg) el.style.setProperty("color", hex(fg))
            if (bg) el.style.setProperty("background-color", hex(bg))
            if (s.flags & 1) el.style.setProperty("text-decoration", "underline")
            out.push(el)
            at = y
          }
          if (at < raw.length) out.push(doc.createTextNode(utf8.decode(raw.slice(at))))
        } catch { return }
      } else if (text) out.push(doc.createTextNode(text))
      removeNodes(state, node, old)
      for (const n of out) node.insertBefore(n, range.end)
      break
    }
    case 3: {
      const v = op.value ?? op.text ?? op[rawKey]
      if (!/^(?:href|src|rel|aria-label|data-testid)$/.test(rawKey) || v == null) return
      const text = String(v)
      if ((rawKey === "href" || rawKey === "src") && text &&
          (/[\\\x00-\x20\x7f]/.test(text) || !/^(?:https?:\/\/|\/(?!\/)|\.\/|#)/i.test(text))) return
      node.setAttribute(rawKey, text)
    }
  }
  count(state, tier)
}

function contents(range) {
  const siblings = children(range.parent)
  const start = siblings.indexOf(range.start), end = range.end ? siblings.indexOf(range.end) : start + 1
  if (start >= 0 && end > start) return siblings.slice(start + 1, end)
}

function removeNodes(state, parent, nodes) {
  for (const node of nodes) {
    unindexSubtree(state, node, true)
    parent.removeChild(node)
  }
}

function changeTree(state, op) {
  let range = state.slots.get(op.slot ?? op.slotId, op.scope), nodes = range && contents(range)
  if (!nodes) return
  const {parent} = range, end = range.end ?? range.start.nextSibling ?? null, units = []
  for (let i = 0; i < nodes.length; i++) {
    const node = nodes[i], row = state._r.get(node)
    if (row) {
      const e = nodes.indexOf(row.end, i + 1)
      if (e < 0) return
      units.push({r: row, s: node, k: row.key, n: nodes.slice(i, e + 1)})
      i = e
    } else if (element(node)) units.push({s: node, n: [node], k: localId(node)})
  }
  const find = (key, node) => {
    const [u, dup] = units.filter(u => node ? u.s === node : key != null && u.k === String(key))
    if (!dup) return u
  }
  const point = (list, i) => {
    i = i == null ? list.length : Number(i)
    if (Number.isInteger(i) && i >= 0 && i <= list.length) return list[i]?.s ?? end
  }
  const order = op.order ?? op.keys
  if (op.op === 6 && order) {
    const ordered = Array.from(order, k => find(k))
    if (ordered.includes(undefined) || new Set(ordered).size !== ordered.length) return
    for (const unit of ordered)
      for (const node of unit.n) parent.insertBefore(node, end)
  } else if (op.op >= 6) {
    const unit = find(op.key ?? op.nodeId ?? op.id, element(op.node) ? op.node : null)
    if (!unit) return
    if (op.op === 7) removeNodes(state, parent, unit.n)
    else {
      const before = point(units.filter(u => u !== unit), op.index)
      if (before === undefined) return
      for (const node of unit.n) parent.insertBefore(node, before)
    }
  } else {
    const replacing = op.op === 4
    if (replacing && op.key != null) {
      range = find(op.key)?.r
      if (!range) return
      nodes = contents(range)
    }
    const before = replacing ? range.end ?? end : point(units, op.index)
    if (before === undefined) return
    const input = op.nodes ?? op.children ?? op.node ?? op.value
    const added = (Array.isArray(input) ? input : [input])
      .flatMap(node => node?.nodeType === 11 ? children(node) : node?.nodeType ? [node] : [])
    if (added.some(node => crossesRoot(state, node)))
      throw new Error("kova: another Kova root")
    if (replacing) removeNodes(state, parent, nodes)
    else if (!added.length) return
    for (const node of added) {
      parent.insertBefore(node, before)
      unindexSubtree(state, node)
    }
    indexSubtree(state, added, range.i)
  }
  count(state, 3)
}

export function applyMountBatch(state, batch) {
  const operations = Array.isArray(batch) ? batch : batch?.ops
  if (state?.root && operations?.[Symbol.iterator])
    for (const op of operations) {
      try {
        if (Number.isInteger(op?.op) && op.op >= 0 && op.op <= 8)
          (op.op & 4 ? changeTree : patchNode)(state, op)
      } catch (error) {
        state.lastError = error
      }
    }
  state?._ao?.schedule()
  return state?.trace ?? null
}
