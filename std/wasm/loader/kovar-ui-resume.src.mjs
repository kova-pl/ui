// Regenerate the browser module from the repository root with:
// npx --yes terser@5.51.4 std/wasm/loader/kovar-ui-resume.src.mjs --module -c passes=3 -m -o std/wasm/loader/kovar-ui-resume.mjs

export const DIRTY_COMPOSITE = 0, DIRTY_PAINT = 1, DIRTY_LAYOUT = 2, DIRTY_TREE = 3
export const OP_SET_COMPOSITE = 0, OP_SET_PAINT = 1, OP_SET_TEXT = 2, OP_SET_ATTR = 3
export const OP_REPLACE_SLOT = 4, OP_INSERT_NODE = 5, OP_MOVE_NODE = 6, OP_REMOVE_NODE = 7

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
  snapshot: "Read the current Kovar view",
  query: "Search the Kovar view by text, kind, or section",
  act: "Apply a sequence of semantic actions to the Kovar view",
  commands: "Find enabled agent-accessible commands in the active focus scope",
}

export function validWebMcpSearch(operation, input) {
  if (!input || typeof input !== "object" || Array.isArray(input)) return false
  const properties = WEB_MCP_SCHEMAS[operation].properties
  return Object.entries(input).every(([key, value]) => {
    const type = properties[key]?.type
    return type === "integer" ? Number.isSafeInteger(value) && value >= 0 : typeof value === type
  })
}

const unsafe = /^(?:__proto__|constructor|prototype)$/
const eventPrefix = "data-kovar-on-"
const legacyEvent = "data-kovar-msg"
const structured = /^\s*[{[]/
const element = node => node?.nodeType === 1
const children = node => Array.from(node.childNodes)
const attr = (node, name) => node.getAttribute(name)
const localId = node => element(node) ? attr(node, "data-kovar-node") : null
const utf8 = new TextDecoder("utf-8", {fatal: true, ignoreBOM: true})
const tiers = ["compositeOps", "paintOps", "layoutOps", "treeOps"]
const count = (state, tier) => {
  state.mountOps = ++state.trace.mountOps
  state[tiers[tier]] = ++state.trace[tiers[tier]]
}

function captureValue(text, legacy = false) {
  try {
    return JSON.parse(text, (key, value) => {
      if (unsafe.test(key)) throw new Error()
      return value
    })
  } catch (error) {
    if (!(error instanceof SyntaxError) || (legacy && structured.test(text))) throw error
    return text
  }
}

function legacyCapture(text) {
  if (structured.test(text)) return captureValue(text, true)
  let decoded
  try {
    const bytes = atob(text.replace(/-/g, "+").replace(/_/g, "/"))
    decoded = utf8.decode(Uint8Array.from(bytes, char => char.charCodeAt(0)))
  } catch {
    return text
  }
  return captureValue(decoded, true)
}

async function dispatch(state, record, target, event, exact) {
  const [, chunk, callback, capture] =
    /^((?:kovar:)?[^:\s\x00-\x1f]+):([\w$][\w$.\-]*)(?::([\s\S]*))?$/.exec(record.trim()) ?? []
  if (!chunk || unsafe.test(callback)) return
  const value = capture ? (exact ? captureValue(decodeURIComponent(capture)) : legacyCapture(capture)) : undefined
  let pending = state.loading.get(chunk)
  if (!pending) {
    pending = Promise.resolve().then(() => state.options.loadChunk(chunk))
    state.loading.set(chunk, pending)
    pending.catch(() => state.loading.delete(chunk))
  }
  const loaded = await pending
  if (state.disposed) return
  const handler = typeof loaded === "function" ? loaded : loaded?.[callback] ?? loaded?.callback ?? loaded?.handler
  await handler?.call(loaded, value, event, {element: target, event, type: event.type, chunk, callback, capture: value})
}

function listen(state, type) {
  if (state.disposed || state.listeners.has(type)) return
  const listener = event => {
    for (let node = event.target; node; node = node.parentNode) {
      if (element(node)) {
        const exact = attr(node, eventPrefix + type)
        const record = exact ?? attr(node, legacyEvent)
        if (record !== null) return dispatch(state, record, node, event, exact !== null).catch(() => {})
      }
      if (node === state.root) break
    }
  }
  state.root.addEventListener(type, listener, true)
  state.listeners.set(type, listener)
}

const resumedRoots = new WeakMap()
const gpuOwners = new WeakMap()

export function dispose(state) {
  if (!state || state.disposed) return
  state.disposed = true
  for (const [type, listener] of state.listeners) state.root.removeEventListener(type, listener, true)
  state.listeners.clear()
  state.loading.clear()
  for (const gpu of state.gpuCanvases?.values() ?? []) gpu.dispose()
  state.htmlHatches?.clear()
  state.accessibilityOverlay?.dispose()
  state.stopTrackingComposition()
}

function inRoot(state, node) {
  if (!state || state.disposed) return false
  for (; node; node = node.parentNode) if (node === state.root) return true
  return false
}

function containsForeignNode(state, node) {
  const root = resumedRoots.get(node), gpu = gpuOwners.get(node)
  if ((root && !root.disposed && root !== state) || (gpu && gpu !== state)) return true
  for (const child of node.childNodes) if (containsForeignNode(state, child)) return true
  return false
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

// The app owns the device and CSS layout. Resize the backing buffer with CSS
// dimensions before drawing. The current texture is valid for one frame.
export function attachWebGpuCanvas(state, canvas, configuration) {
  if (canvas?.tagName !== "CANVAS" || !inRoot(state, canvas)) return null
  const attached = state.gpuCanvases ??= new Map()
  if (gpuOwners.has(canvas)) throw new Error("kovar: canvas already has a WebGPU adapter")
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

const htmlViewKind = 4
let hatchGeneration = 0n

// Supply imports to the app's Wasm FFI. A raw HtmlView word is a lease, which
// native JS bindings resolve with view() during the synchronous callback.
export function createHtmlHatches(state) {
  if (state.htmlHatches) return state.htmlHatches
  const nodes = new Map(), keys = new Map(), leases = new Map()
  const view = lease => {
    const node = nodes.get(leases.get(lease))
    return inRoot(state, node) ? node : null
  }
  const acquire = (key, kind) => {
    if (kind !== htmlViewKind || !inRoot(state, nodes.get(key))) return 0n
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
  return state.htmlHatches = {
    publish(node) {
      const type = node?.ownerDocument?.defaultView?.HTMLElement
      if (!type || !(node instanceof type) || !inRoot(state, node)) return 0n
      const current = keys.get(node)
      if (current) return current
      const key = ++hatchGeneration
      keys.set(node, key)
      nodes.set(key, node)
      return key
    },
    revoke,
    view,
    withView(key, visit) {
      const lease = acquire(key, htmlViewKind)
      if (!lease) return false
      try { visit(() => view(lease)) } finally { release(lease) }
      return true
    },
    imports: {
      kovar_ui_hatch_acquire: acquire,
      kovar_ui_hatch_resolve: (lease, kind) => kind === htmlViewKind && view(lease) ? lease : 0n,
      kovar_ui_hatch_release: release,
    },
    remove(node) { revoke(keys.get(node)) },
    clear() { nodes.clear(); keys.clear(); leases.clear() },
  }
}

const isEditor = node => node?.tagName === "INPUT" || node?.tagName === "TEXTAREA" || node?.isContentEditable

function trackComposition(state) {
  const document = state.root.ownerDocument
  const composing = new Set()
  const target = event => event.composedPath?.()[0] ?? event.target
  const start = event => composing.add(target(event))
  const end = event => composing.delete(target(event))
  const active = () => {
    let node = document.activeElement
    while (node?.shadowRoot?.activeElement) node = node.shadowRoot.activeElement
    return node
  }
  document.addEventListener?.("compositionstart", start, true)
  document.addEventListener?.("compositionend", end, true)
  state.isHumanEditing = () => composing.size > 0 || isEditor(active())
  state.guardHumanFocus = action => {
    const node = active()
    let selection
    try {
      selection = [node?.selectionStart, node?.selectionEnd]
    } catch {}
    const restore = () => {
      if (node && active() !== node) node.focus?.({preventScroll: true})
      if (selection?.every(Number.isInteger)) {
        try {
          node.selectionStart = selection[0]
          node.selectionEnd = selection[1]
        } catch {}
      }
    }
    let result
    try {
      result = action()
    } catch (error) {
      restore()
      throw error
    }
    if (typeof result?.then === "function") return result.finally(restore)
    restore()
    return result
  }
  state.stopTrackingComposition = () => {
    document.removeEventListener?.("compositionstart", start, true)
    document.removeEventListener?.("compositionend", end, true)
    composing.clear()
  }
}

// An SSR marker advertises availability. The host explicitly loads the bridge
// when it needs an agent and has a trusted semantic adapter and policy.
export async function createAgent(state, options) {
  const bridge = await import("./kovar-ui-agent.mjs")
  return bridge.createAgent(state, options)
}

export async function registerWebMcpTools(agent, options) {
  const bridge = await import("./kovar-ui-agent.mjs")
  return bridge.registerWebMcpTools(agent, options)
}

// Scope paths are outermost first. Slot IDs are strings and [key] selects a row.
// Bare IDs continue to resolve when there is a single occurrence.
class Occurrences extends Map {
  byId = new Map()

  get(id, scope) {
    if (id == null) return
    id = String(id)
    if (scope == null) return super.get(id)
    const entries = this.byId.get(id)?.get(JSON.stringify(scope))
    if (entries?.size === 1) return entries.values().next().value
  }

  refresh(id, paths) {
    if (paths.size === 1) {
      const entries = paths.values().next().value
      if (entries.size === 1) return this.set(id, entries.values().next().value)
    }
    this.delete(id)
  }

  add(id, scope, value) {
    let paths = this.byId.get(id)
    if (!paths) this.byId.set(id, paths = new Map())
    const path = JSON.stringify(scope)
    let entries = paths.get(path)
    if (!entries) paths.set(path, entries = new Set())
    entries.add(value)
    this.refresh(id, paths)
    return () => {
      entries.delete(value)
      if (!entries.size) paths.delete(path)
      if (!paths.size) this.byId.delete(id)
      this.refresh(id, paths)
    }
  }
}

function pairAnchors(nodes) {
  const opens = [], anchors = new Map()
  for (const node of nodes) {
    if (node.nodeType !== 8) continue
    const match = /^(\/?)(?:k:([\w.-]+)|kovar-row(?::((?:[0-9a-f]{2})*))?)$/.exec(node.data.trim())
    if (!match) continue
    const [, close, id, hex] = match
    if (close) {
      const last = opens.at(-1)
      if (hex === undefined && last && last.id === id) opens.pop().end = node
    } else if (id || hex !== undefined) {
      let key
      if (!id) {
        try {
          key = utf8.decode(Uint8Array.from(hex.match(/../g) ?? [], byte => parseInt(byte, 16)))
        } catch {
          continue
        }
      }
      const range = {id, key, start: node, end: null, parent: node.parentNode}
      opens.push(range)
      anchors.set(node, range)
    }
  }
  return anchors
}

function indexSubtree(state, nodes, scope) {
  const anchors = pairAnchors(nodes)
  const scopes = []
  for (const node of nodes) {
    if (node === scopes.at(-1)?.end) scope = scopes.pop().scope
    const range = anchors.get(node)
    if (range) {
      const inner = range.end ? scope.concat([range.id ?? [range.key]]) : scope
      range.inner = inner
      if (range.id) state.entries.set(node, state.slots.add(range.id, scope, range))
      else if (range.end) state.rows.set(node, range)
      if (range.end) {
        scopes.push({end: range.end, scope})
        scope = inner
      }
    }
    if (element(node)) {
      const id = localId(node)
      if (id) state.entries.set(node, state.nodes.add(id, scope, node))
      for (const name of node.getAttributeNames()) {
        if (name === legacyEvent) {
          for (const type of ["click", "input", "change", "submit", "keydown"]) listen(state, type)
        } else if (name.startsWith(eventPrefix)) {
          const type = name.slice(eventPrefix.length)
          if (/^[a-z][a-z0-9-]*$/.test(type)) listen(state, type)
        }
      }
      indexSubtree(state, node.childNodes, scope)
    }
  }
}

function unindexSubtree(state, node, removed = false) {
  if (removed) {
    state.gpuCanvases?.get(node)?.dispose()
    state.htmlHatches?.remove(node)
  }
  state.entries.get(node)?.()
  state.entries.delete(node)
  state.rows.delete(node)
  for (const child of node.childNodes) unindexSubtree(state, child, removed)
}

export function createKovarRoot(root, options = {}) {
  if (!element(root)) throw new TypeError("kovar: root element required")
  const trace = {mountOps: 0, compositeOps: 0, paintOps: 0, layoutOps: 0, treeOps: 0, rootRemounts: 0}
  const state = {
    ...trace, trace, root, options, nodes: new Occurrences(), slots: new Occurrences(),
    entries: new WeakMap(), rows: new WeakMap(), listeners: new Map(), loading: new Map(),
  }
  state.dispose = () => dispose(state)
  trackComposition(state)
  indexSubtree(state, [root], [])
  resumedRoots.set(root, state)
  if (options.accessibility?.active) loadVirtualAccessibility(state).catch(error => { state.lastError = error })
  return state
}

export {createKovarRoot as resumeKovarRoot}

// Import the overlay only for apps which bind virtual semantics or request inspection.
export async function loadVirtualAccessibility(state) {
  if (!state || state.disposed) return null
  return state.accessibilityLoading ??= import("./kovar-ui-a11y.mjs").then(({createAccessibilityOverlay}) => {
    if (state.disposed) return null
    return state.accessibilityOverlay = createAccessibilityOverlay(state, state.options.accessibility)
  })
}

const styles = new Map()
for (const [tier, names] of [
  "transform opacity",
  "background-color color border-color box-shadow border-radius",
  "width height min-width min-height max-width max-height padding margin gap flex flex-direction align-items justify-content font-family font-size border-width",
].entries()) {
  for (const name of names.split(" ")) styles.set(name.replaceAll("-", ""), [name, tier])
}
const direct = {scrolltop: "scrollTop", scrollleft: "scrollLeft", classname: "className"}
const valueOf = (op, key) => op.value ?? op.text ?? op[key]
const prop = op => String(op.prop ?? op.property ?? op.attr ?? "").replace(/[^a-z0-9]/gi, "").toLowerCase()

function patchNode(state, op) {
  const node = element(op.node) ? op.node : state.nodes.get(op.nodeId ?? op.key, op.scope)
  if (!node) return
  const name = prop(op)
  const value = valueOf(op, name)
  let tier = Math.min(op.op, DIRTY_LAYOUT)
  switch (op.op) {
    case OP_SET_COMPOSITE:
    case OP_SET_PAINT: {
      const css = styles.get(name)
      tier = css?.[1] ?? (name === "classname" ? DIRTY_PAINT : DIRTY_COMPOSITE)
      if ((tier === DIRTY_COMPOSITE) !== (op.op === OP_SET_COMPOSITE)) return
      if (css) {
        const text = String(value ?? "")
        if (/[;{}\\]|(?:url|expression)\s*\(/i.test(text)) return
        node.style.setProperty(css[0], text)
      } else if (Object.hasOwn(direct, name)) {
        node[direct[name]] = name === "classname" ? String(value ?? "") : value
      } else return
      break
    }
    case OP_SET_TEXT: {
      const text = String(value ?? "")
      if (node.tagName === "IMG") node.setAttribute("alt", text)
      else if (node.tagName === "INPUT") node.value = text
      else {
        const id = localId(node)
        const ranges = Array.from(pairAnchors(node.childNodes).values())
        const matches = ranges.filter(range => range.id === id && range.end)
        if (matches.length !== 1) return
        const range = matches[0]
        removeNodes(state, node, contents(range))
        if (text) node.insertBefore(node.ownerDocument.createTextNode(text), range.end)
      }
      break
    }
    case OP_SET_ATTR: {
      const name = String(op.attr ?? op.prop ?? op.property ?? "").toLowerCase()
      const value = valueOf(op, name)
      if (!/^(?:href|src|rel|aria-label|data-testid)$/.test(name) || value == null) return
      const text = String(value)
      if ((name === "href" || name === "src") && text &&
          (/[\\\x00-\x20\x7f]/.test(text) || !/^(?:https?:\/\/|\/(?!\/)|\.\/|#)/i.test(text))) return
      node.setAttribute(name, text)
    }
  }
  count(state, tier)
}

function contents(range) {
  const siblings = children(range.parent)
  const start = siblings.indexOf(range.start), end = range.end ? siblings.indexOf(range.end) : start + 1
  if (start >= 0 && end > start) return siblings.slice(start + 1, end)
}

function siblingUnits(state, nodes) {
  const units = []
  for (let index = 0; index < nodes.length; index++) {
    const node = nodes[index]
    const row = state.rows.get(node)
    if (row) {
      const end = nodes.indexOf(row.end, index + 1)
      if (end < 0) return
      units.push({range: row, start: node, key: row.key, nodes: nodes.slice(index, end + 1)})
      index = end
    } else if (element(node)) {
      units.push({start: node, nodes: [node], key: localId(node)})
    }
  }
  return units
}


function getUnit(units, key, node) {
  const matches = units.filter(unit => node ? unit.start === node : key != null && unit.key === String(key))
  if (matches.length === 1) return matches[0]
}

function insertionPoint(units, index, end) {
  index = index == null ? units.length : Number(index)
  if (Number.isInteger(index) && index >= 0 && index <= units.length) return units[index]?.start ?? end
}

function removeNodes(state, parent, nodes) {
  for (const node of nodes) {
    unindexSubtree(state, node, true)
    parent.removeChild(node)
  }
}

function changeTree(state, op) {
  let range = state.slots.get(op.slot ?? op.slotId, op.scope)
  if (!range) return
  let nodes = contents(range)
  if (!nodes) return
  const {parent} = range
  const end = range.end ?? range.start.nextSibling ?? null
  const units = siblingUnits(state, nodes)
  if (!units) return
  const find = key => getUnit(units, key)
  const order = op.order ?? op.keys
  if (op.op === OP_MOVE_NODE && order) {
    const ordered = Array.from(order, find)
    if (ordered.includes(undefined) || new Set(ordered).size !== ordered.length) return
    for (const unit of ordered)
      for (const node of unit.nodes) parent.insertBefore(node, end)
  } else if (op.op === OP_MOVE_NODE || op.op === OP_REMOVE_NODE) {
    const unit = getUnit(units, op.key ?? op.nodeId ?? op.id, element(op.node) ? op.node : null)
    if (!unit) return
    if (op.op === OP_REMOVE_NODE) removeNodes(state, parent, unit.nodes)
    else {
      const before = insertionPoint(units.filter(other => other !== unit), op.index, end)
      if (before === undefined) return
      for (const node of unit.nodes) parent.insertBefore(node, before)
    }
  } else {
    const replacing = op.op === OP_REPLACE_SLOT
    if (replacing && op.key != null) {
      range = find(op.key)?.range
      if (!range) return
      nodes = contents(range)
    }
    const before = replacing ? range.end ?? end : insertionPoint(units, op.index, end)
    if (before === undefined) return
    const input = op.nodes ?? op.children ?? op.node ?? op.value
    const added = (Array.isArray(input) ? input : [input])
      .flatMap(node => node?.nodeType === 11 ? children(node) : node?.nodeType ? [node] : [])
    // Validate every input before mutating the destination slot or its indexes.
    if (added.some(node => crossesRoot(state, node)))
      throw new Error("kovar: node belongs to another Kovar root")
    if (replacing) removeNodes(state, parent, nodes)
    else if (!added.length) return
    for (const node of added) {
      parent.insertBefore(node, before)
      unindexSubtree(state, node)
    }
    indexSubtree(state, added, range.inner)
  }
  count(state, DIRTY_TREE)
}

export function applyMountBatch(state, batch) {
  const operations = Array.isArray(batch) ? batch : batch?.ops
  if (state?.root && operations?.[Symbol.iterator])
    for (const op of operations) {
      try {
        if (Number.isInteger(op?.op) && op.op >= 0 && op.op <= 7)
          (op.op < 4 ? patchNode : changeTree)(state, op)
      } catch (error) {
        state.lastError = error
      }
    }
  state?.accessibilityOverlay?.schedule()
  return state?.trace ?? null
}
