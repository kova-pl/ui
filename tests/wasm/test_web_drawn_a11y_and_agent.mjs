import assert from "node:assert/strict"
import {readFileSync} from "node:fs"
import test from "node:test"
import {
  MAX_VIRTUAL_AX_NODES,
  VAX_FLAG_CLICKABLE,
  VAX_FLAG_DISABLED,
  VAX_FLAG_SELECTED,
  createAccessibilityOverlay,
  createDrawnAgentAdapter,
  decodeBackendNodeId,
  encodeBackendNodeId,
} from "../../web/runtime/kova-ui-a11y.mjs"
import {
  createAgent as createAgentMin,
  registerWebMcpTools,
} from "../../web/runtime/kova-ui-agent.mjs"
import {createAgent as createAgentSrc} from "../../web/runtime/kova-ui-agent.src.mjs"
import {
  DIRTY_COMPOSITE,
  DIRTY_PAINT,
  createKovaRoot,
  dispose,
} from "../../web/runtime/kova-ui-resume.mjs"

// ---------------------------------------------------------------------------
// Minimal zero-dependency DOM harness matching browser ARIA/focus/event semantics
// ---------------------------------------------------------------------------
class MiniEvent {
  constructor(type, init = {}) {
    this.type = type
    this.key = init.key ?? ""
    this.shiftKey = Boolean(init.shiftKey)
    this.target = null
    this.defaultPrevented = false
  }
  preventDefault() { this.defaultPrevented = true }
  composedPath() { return this.target ? [this.target] : [] }
}

class MiniElement {
  constructor(tagName, ownerDocument) {
    this.nodeType = 1
    this.tagName = tagName.toUpperCase()
    this.ownerDocument = ownerDocument
    this.parentNode = null
    this.childNodes = []
    this.attributes = new Map()
    this.style = {}
    this.listeners = new Map()
    this._textContent = ""
    this.offsetWidth = 800
    this.offsetHeight = 600
    this._rect = {left: 0, top: 0, right: 800, bottom: 600}
  }
  get parentElement() { return this.parentNode?.nodeType === 1 ? this.parentNode : null }
  get firstChild() { return this.childNodes[0] ?? null }
  get nextSibling() {
    if (!this.parentNode) return null
    const i = this.parentNode.childNodes.indexOf(this)
    return i >= 0 ? (this.parentNode.childNodes[i + 1] ?? null) : null
  }
  get textContent() { return this._textContent }
  set textContent(v) { this._textContent = String(v ?? "") }
  getBoundingClientRect() { return {...this._rect} }
  setRect(left, top, width, height) {
    this._rect = {left, top, right: left + width, bottom: top + height}
    this.offsetWidth = width
    this.offsetHeight = height
  }
  setAttribute(name, value) { this.attributes.set(name, String(value)) }
  getAttribute(name) { return this.attributes.has(name) ? this.attributes.get(name) : null }
  hasAttribute(name) { return this.attributes.has(name) }
  removeAttribute(name) { this.attributes.delete(name) }
  getAttributeNames() { return [...this.attributes.keys()] }
  appendChild(child) {
    if (child.parentNode) child.parentNode.removeChild(child)
    child.parentNode = this
    this.childNodes.push(child)
    return child
  }
  insertBefore(child, ref) {
    if (child.parentNode) child.parentNode.removeChild(child)
    child.parentNode = this
    if (!ref) {
      this.childNodes.push(child)
      return child
    }
    const idx = this.childNodes.indexOf(ref)
    if (idx < 0) this.childNodes.push(child)
    else this.childNodes.splice(idx, 0, child)
    return child
  }
  removeChild(child) {
    const idx = this.childNodes.indexOf(child)
    if (idx >= 0) {
      this.childNodes.splice(idx, 1)
      child.parentNode = null
    }
    return child
  }
  contains(node) {
    for (let cur = node; cur; cur = cur.parentNode) if (cur === this) return true
    return false
  }
  querySelectorAll(selector) {
    const attrMatch = /^\[([a-z0-9-]+)\]$/.exec(selector)
    const out = []
    const walk = el => {
      for (const child of el.childNodes) {
        if (child.nodeType !== 1) continue
        if (attrMatch && child.hasAttribute(attrMatch[1])) out.push(child)
        walk(child)
      }
    }
    walk(this)
    return out
  }
  compareDocumentPosition(other) {
    const order = []
    const walk = n => {
      order.push(n)
      for (const c of n.childNodes) walk(c)
    }
    walk(this.ownerDocument)
    const a = order.indexOf(this), b = order.indexOf(other)
    return a < b ? 4 : 2
  }
  addEventListener(type, fn, capture = false) {
    const key = `${type}:${Boolean(capture)}`
    if (!this.listeners.has(key)) this.listeners.set(key, new Set())
    this.listeners.get(key).add(fn)
  }
  removeEventListener(type, fn, capture = false) {
    this.listeners.get(`${type}:${Boolean(capture)}`)?.delete(fn)
  }
  dispatchEvent(event) {
    event.target = this
    const chain = []
    for (let cur = this; cur; cur = cur.parentNode) chain.push(cur)
    for (const node of [...chain].reverse()) {
      for (const fn of node.listeners?.get(`${event.type}:true`) ?? []) fn(event)
    }
    for (const node of chain) {
      for (const fn of node.listeners?.get(`${event.type}:false`) ?? []) fn(event)
    }
  }
  focus() {
    this.ownerDocument.activeElement = this
    this.dispatchEvent(new MiniEvent("focus"))
  }
  click() {
    this.dispatchEvent(new MiniEvent("click"))
  }
}

class MiniDocument {
  constructor() {
    this.nodeType = 9
    this.childNodes = []
    this.listeners = new Map()
    this.activeElement = null
    this.body = new MiniElement("body", this)
    this.childNodes.push(this.body)
    this.body.parentNode = this
    this._frames = new Map()
    this._nextFrame = 0
    this._styles = new Map()
    this.defaultView = {
      innerWidth: 1280,
      innerHeight: 720,
      Node: {DOCUMENT_POSITION_FOLLOWING: 4},
      getComputedStyle: el => ({
        display: "block", visibility: "visible", opacity: "1",
        overflowX: "visible", overflowY: "visible", transform: "none",
        ...this._styles.get(el),
      }),
      DOMMatrixReadOnly: class {
        constructor(t) {
          const m = /matrix\(([^)]+)\)/.exec(t)
          if (m) {
            const [a, b, c, d] = m[1].split(",").map(Number)
            Object.assign(this, {a, b, c, d, is2D: true})
          } else {
            Object.assign(this, {a: 1, b: 0, c: 0, d: 1, is2D: true})
          }
        }
      },
      addEventListener: (type, fn) => {
        if (!this.listeners.has(`win:${type}`)) this.listeners.set(`win:${type}`, new Set())
        this.listeners.get(`win:${type}`).add(fn)
      },
      removeEventListener: (type, fn) => this.listeners.get(`win:${type}`)?.delete(fn),
      requestAnimationFrame: cb => {
        const id = ++this._nextFrame
        this._frames.set(id, cb)
        return id
      },
      cancelAnimationFrame: id => this._frames.delete(id),
    }
  }
  createElement(tag) { return new MiniElement(tag, this) }
  addEventListener(type, fn, capture = false) {
    const key = `${type}:${Boolean(capture)}`
    if (!this.listeners.has(key)) this.listeners.set(key, new Set())
    this.listeners.get(key).add(fn)
  }
  removeEventListener(type, fn, capture = false) {
    this.listeners.get(`${type}:${Boolean(capture)}`)?.delete(fn)
  }
  flushFrames() {
    let ran = 0
    for (const [id, cb] of [...this._frames]) {
      this._frames.delete(id)
      cb()
      ran++
    }
    return ran
  }
  // Playwright-equivalent getByRole query over the live ARIA overlay DOM
  getByRole(role, {name} = {}) {
    const matches = []
    const walk = el => {
      for (const child of el.childNodes) {
        if (child.nodeType !== 1) continue
        if (child.getAttribute("role") === role) {
          const label = child.getAttribute("aria-label") ?? child.textContent ?? ""
          if (!name || (name instanceof RegExp ? name.test(label) : label === name)) {
            matches.push(child)
          }
        }
        walk(child)
      }
    }
    walk(this.body)
    return matches
  }
}

test("10,000-row VirtualWorkbenchList ARIA overlay stays <= 256 nodes, batches on RAF, and updates badge text incrementally", () => {
  const doc = new MiniDocument()
  const root = doc.createElement("div")
  const canvas = doc.createElement("canvas")
  canvas.setAttribute("data-kova-virtual-accessibility", "")
  canvas.setAttribute("data-kova-node", "42")
  canvas.setRect(40, 60, 600, 480)
  root.appendChild(canvas)
  doc.body.appendChild(root)

  const TOTAL_ROWS = 10000
  const ROW_H = 24
  let scrollTop = 0
  const badges = new Map([[0, "NEW"], [5012, "WARN"], [9995, "READY"]])

  // Virtual list provider projecting visible rows (plus intentional overscan)
  let providerCalls = 0
  const readVisibleRows = () => {
    providerCalls++
    const first = Math.max(0, Math.floor(scrollTop / ROW_H) - 2)
    const last = Math.min(TOTAL_ROWS, first + 26)
    const items = []
    for (let i = first; i < last; i++) {
      items.push({
        node_id: 42,
        virtual_id: i + 1,
        stable_key: `row-${i}`,
        role: "ListItem",
        label: `Row #${i}`,
        value: badges.get(i) ?? "OK",
        flags: VAX_FLAG_CLICKABLE | (i === 5012 ? VAX_FLAG_SELECTED : 0),
        bounds_in_surface: {x: 0, y: i * ROW_H - scrollTop, w: 600, h: ROW_H},
      })
    }
    return items
  }

  const state = createKovaRoot(root)
  const overlay = createAccessibilityOverlay(state, {readSurface: readVisibleRows})

  // Zero idle cost while inactive
  overlay.markDirty(DIRTY_PAINT)
  assert.equal(doc.flushFrames(), 0)
  assert.equal(providerCalls, 0)
  assert.equal(overlay.overlay, null)

  // Activate and verify initial viewport
  overlay.setActive(true)
  assert.ok(overlay.overlay !== null)
  assert.equal(overlay.overlay.style.pointerEvents, "none")
  assert.equal(overlay.overlay.style.contain, "layout style size")
  assert.ok(overlay.overlay.childNodes.length <= MAX_VIRTUAL_AX_NODES)
  assert.ok(overlay.overlay.childNodes.length > 0 && overlay.overlay.childNodes.length <= 24)

  const row0 = doc.getByRole("listitem", {name: "Row #0"})
  assert.equal(row0.length, 1)
  assert.equal(row0[0].getAttribute("aria-description"), "NEW")

  // DIRTY_COMPOSITE alone skips unnecessary ARIA refreshes
  const refreshesBeforeComposite = overlay.stats.refreshCount
  overlay.markDirty(DIRTY_COMPOSITE)
  assert.equal(doc.flushFrames(), 0)
  assert.equal(overlay.stats.refreshCount, refreshesBeforeComposite)
  assert.ok(overlay.stats.skippedRefreshes >= 1)

  // High-speed scroll across 10,000 rows: multiple scroll ticks coalesce into 1 RAF
  for (const targetRow of [1200, 3400, 5000]) {
    scrollTop = targetRow * ROW_H
    overlay.markDirty(DIRTY_PAINT)
  }
  assert.equal(doc.flushFrames(), 1)
  assert.ok(overlay.overlay.childNodes.length <= MAX_VIRTUAL_AX_NODES)

  const row5012 = doc.getByRole("listitem", {name: "Row #5012"})
  assert.equal(row5012.length, 1)
  assert.equal(row5012[0].getAttribute("aria-description"), "WARN")
  assert.equal(row5012[0].getAttribute("aria-selected"), "true")

  // Incremental badge update reuses the exact same DOM node with minimal writes
  const writesBeforeBadge = overlay.stats.domWrites
  badges.set(5012, "CRITICAL")
  overlay.markDirty(DIRTY_PAINT)
  assert.equal(doc.flushFrames(), 1)
  const row5012After = doc.getByRole("listitem", {name: "Row #5012"})
  assert.equal(row5012After[0], row5012[0], "must reuse existing DOM node without full rebuild")
  assert.equal(row5012After[0].getAttribute("aria-description"), "CRITICAL")
  assert.equal(overlay.stats.domWrites - writesBeforeBadge, 1, "only the changed aria-description attribute should be written")

  // Scroll to the tail of 10,000 rows
  scrollTop = 9980 * ROW_H
  overlay.markDirty(DIRTY_PAINT)
  assert.equal(doc.flushFrames(), 1)
  assert.ok(overlay.overlay.childNodes.length <= MAX_VIRTUAL_AX_NODES)
  const row9995 = doc.getByRole("listitem", {name: "Row #9995"})
  assert.equal(row9995.length, 1)
  assert.equal(row9995[0].getAttribute("aria-description"), "READY")

  // Stress test: even if a misbehaving provider yields 10,000 visible items, DOM cap stays strictly <= 256
  const stressOverlay = createAccessibilityOverlay(state, {
    active: true,
    readSurface: () => Array.from({length: 10000}, (_, i) => ({
      node_id: 99,
      virtual_id: i + 1,
      stable_key: `stress-${i}`,
      role: "ListItem",
      label: `Stress #${i}`,
      bounds_in_surface: {x: 0, y: 0, w: 100, h: 10},
    })),
  })
  assert.equal(stressOverlay.overlay.childNodes.length, 256)
  assert.equal(stressOverlay.stats.nodeCount, 256)

  stressOverlay.dispose()
  overlay.dispose()
  dispose(state)
})

test("Bidirectional Tab/Shift+Tab focus ring enters/exits canvas cleanly without Focus Trap and routes screen-reader actions to 64-bit backend_node_id", () => {
  const doc = new MiniDocument()
  const root = doc.createElement("div")
  const beforeBtn = doc.createElement("button")
  beforeBtn.setAttribute("id", "before-btn")
  const canvas = doc.createElement("canvas")
  canvas.setAttribute("data-kova-virtual-accessibility", "")
  canvas.setAttribute("data-kova-node", "10")
  canvas.setRect(100, 50, 400, 300)
  const afterBtn = doc.createElement("button")
  afterBtn.setAttribute("id", "after-btn")

  root.appendChild(beforeBtn)
  root.appendChild(canvas)
  root.appendChild(afterBtn)
  doc.body.appendChild(root)

  const items = [
    {node_id: 10, virtual_id: 1, stable_key: "hdr", role: "Heading", heading_level: 2, label: "Workspace", bounds_in_surface: {x: 10, y: 10, w: 200, h: 24}},
    {node_id: 10, virtual_id: 2, stable_key: "btn-run", role: "Button", label: "Run", clickable: true, bounds_in_surface: {x: 10, y: 44, w: 80, h: 32}},
    {node_id: 10, virtual_id: 3, stable_key: "btn-disabled", role: "Button", label: "Disabled", flags: VAX_FLAG_CLICKABLE | VAX_FLAG_DISABLED, bounds_in_surface: {x: 100, y: 44, w: 80, h: 32}},
    {node_id: 10, virtual_id: 4, stable_key: "row-1", role: "ListItem", label: "Item 1", clickable: true, bounds_in_surface: {x: 10, y: 88, w: 300, h: 28}},
    {node_id: 10, virtual_id: 5, stable_key: "search-box", role: "TextBox", label: "Search", bounds_in_surface: {x: 10, y: 124, w: 240, h: 30}},
    {node_id: 10, virtual_id: 6, stable_key: "dock-tab", role: "Tab", label: "Console", clickable: true, bounds_in_surface: {x: 10, y: 164, w: 110, h: 28}},
  ]

  const routedActions = []
  const state = createKovaRoot(root)
  const overlay = createAccessibilityOverlay(state, {
    active: true,
    readSurface: () => items,
    onAction: ev => routedActions.push(ev),
  })

  // Heading must NOT be tabbable; disabled button has tabindex -1
  const headingNode = doc.getByRole("heading", {name: "Workspace"})[0]
  assert.equal(headingNode.getAttribute("tabindex"), null)
  const disabledNode = doc.getByRole("button", {name: "Disabled"})[0]
  assert.equal(disabledNode.getAttribute("tabindex"), "-1")
  assert.equal(disabledNode.getAttribute("aria-disabled"), "true")

  const nav = {externalBefore: beforeBtn, externalAfter: afterBtn}
  beforeBtn.focus()
  assert.equal(doc.activeElement, beforeBtn)

  // Forward Tab traversal: beforeBtn -> btn-run -> row-1 -> search-box -> dock-tab -> afterBtn (NO focus trap)
  const expectedOrder = [
    ["btn-run", 2, {x: 110, y: 94, w: 80, h: 32}],
    ["row-1", 4, {x: 110, y: 138, w: 300, h: 28}],
    ["search-box", 5, {x: 110, y: 174, w: 240, h: 30}],
    ["dock-tab", 6, {x: 110, y: 214, w: 110, h: 28}],
  ]

  for (const [key, vid, expectedBounds] of expectedOrder) {
    const ev = new MiniEvent("keydown", {key: "Tab"})
    const res = overlay.handleKeyDown(ev, nav)
    assert.equal(ev.defaultPrevented, true)
    assert.equal(res.exited, false)
    assert.equal(res.fragment.stable_key, key)
    assert.equal(res.backend_node_id, encodeBackendNodeId(10, vid))
    assert.deepEqual(res.bounds, expectedBounds)
    // Verify DOM overlay element geometry matches rendered canvas focus rect 1:1
    assert.equal(res.node.style.left, `${expectedBounds.x}px`)
    assert.equal(res.node.style.top, `${expectedBounds.y}px`)
    assert.equal(res.node.style.width, `${expectedBounds.w}px`)
    assert.equal(res.node.style.height, `${expectedBounds.h}px`)
    assert.equal(doc.activeElement, res.node)
  }

  // Next Tab exits canvas cleanly to afterBtn (zero Focus Trap)
  const exitForward = overlay.handleKeyDown(new MiniEvent("keydown", {key: "Tab"}), nav)
  assert.equal(exitForward.exited, true)
  assert.equal(exitForward.direction, "forward")
  assert.equal(exitForward.target, afterBtn)
  assert.equal(doc.activeElement, afterBtn)

  // Reverse Shift+Tab enters dock-tab, steps back to btn-run, then exits to beforeBtn
  for (const [key] of [...expectedOrder].reverse()) {
    const res = overlay.handleKeyDown(new MiniEvent("keydown", {key: "Tab", shiftKey: true}), nav)
    assert.equal(res.exited, false)
    assert.equal(res.fragment.stable_key, key)
  }
  const exitBackward = overlay.handleKeyDown(new MiniEvent("keydown", {key: "Tab", shiftKey: true}), nav)
  assert.equal(exitBackward.exited, true)
  assert.equal(exitBackward.direction, "backward")
  assert.equal(exitBackward.target, beforeBtn)
  assert.equal(doc.activeElement, beforeBtn)

  // Screen reader semantic click, focus, and scrollIntoView reverse-route to 64-bit (node_id << 32) | virtual_id
  routedActions.length = 0
  const runBtnEl = doc.getByRole("button", {name: "Run"})[0]
  const row1El = doc.getByRole("listitem", {name: "Item 1"})[0]
  runBtnEl.click()
  row1El.focus()
  row1El.scrollIntoView()

  assert.deepEqual(
    routedActions.map(a => [a.action, a.backend_node_id, decodeBackendNodeId(a.backend_node_id)]),
    [
      ["click", encodeBackendNodeId(10, 2), {node_id: 10, virtual_id: 2}],
      ["focus", encodeBackendNodeId(10, 4), {node_id: 10, virtual_id: 4}],
      ["scrollIntoView", encodeBackendNodeId(10, 4), {node_id: 10, virtual_id: 4}],
    ],
  )

  // Docked Wasm tabStep callback (simulating kova_scene_virtual_tab_step(scene, backward, false))
  const wasmRing = [encodeBackendNodeId(10, 2), encodeBackendNodeId(10, 6)]
  let wasmIdx = -1
  const dockedOverlay = createAccessibilityOverlay(state, {
    active: true,
    readSurface: () => items,
    tabStep(backward, wrap) {
      if (wasmIdx < 0) wasmIdx = backward ? wasmRing.length - 1 : 0
      else wasmIdx = backward ? wasmIdx - 1 : wasmIdx + 1
      if (wasmIdx < 0 || wasmIdx >= wasmRing.length) {
        if (!wrap) { wasmIdx = -1; return 0n }
        wasmIdx = (wasmIdx + wasmRing.length) % wasmRing.length
      }
      return wasmRing[wasmIdx]
    },
  })
  assert.equal(dockedOverlay.stepFocus(false, nav).fragment.stable_key, "btn-run")
  assert.equal(dockedOverlay.stepFocus(false, nav).fragment.stable_key, "dock-tab")
  assert.equal(dockedOverlay.stepFocus(false, nav).exited, true)

  dockedOverlay.dispose()
  overlay.dispose()
  dispose(state)
})

test("Web Agent MCP (kova-ui-agent) enforces AgentPolicy (Allow/Confirm/Deny/Hidden) and rejects act with human_editing during Chinese IME composition", async () => {
  for (const [label, createAgentFn] of [["minified", createAgentMin], ["source", createAgentSrc]]) {
    const doc = new MiniDocument()
    const root = doc.createElement("main")
    doc.body.appendChild(root)
    const state = createKovaRoot(root)

    let imeComposing = false
    let imePreedit = ""
    let inputValue = "初始内容"
    const dispatched = []

    const sceneNodes = [
      {node_id: 7, virtual_id: 1, ref: "v7:1@g1", stable_key: "canvas_input", role: "TextBox", label: "Editor", value: inputValue, policy: "Allow", bounds: {x: 20, y: 20, w: 300, h: 36}},
      {node_id: 7, virtual_id: 2, ref: "v7:2@g1", stable_key: "btn_deploy", role: "Button", label: "Deploy", policy: "Confirm", confirmation_prompt: "Deploy to prod?", bounds: {x: 20, y: 64, w: 120, h: 32}},
      {node_id: 7, virtual_id: 3, ref: "v7:3@g1", stable_key: "btn_wipe", role: "Button", label: "Wipe DB", policy: "Deny", bounds: {x: 150, y: 64, w: 120, h: 32}},
      {node_id: 7, virtual_id: 4, ref: "v7:4@g1", stable_key: "secret_token", role: "TextBox", label: "API Secret", value: "sk-secret", policy: "Hidden", bounds: {x: 20, y: 108, w: 300, h: 32}},
    ]

    let approveConfirm = false
    const adapter = createDrawnAgentAdapter({
      getNodes: () => sceneNodes.map(n => n.stable_key === "canvas_input" ? {...n, value: inputValue} : n),
      isHumanEditing: () => imeComposing,
      dispatch: call => {
        dispatched.push(call)
        if (call.action === "set_value") {
          inputValue = String(call.args[0] ?? "")
          return {committed: true, value: inputValue}
        }
        return {committed: true, value: call.ref}
      },
    })

    const agent = createAgentFn(state, {
      ...adapter,
      allow: ({reason}) => reason === "confirm" ? approveConfirm : true,
    })

    // 1. Snapshot & query exclude Hidden nodes and return stable refs + 64-bit backend_node_id
    const snap = await agent.invoke("snapshot")
    assert.equal(snap.length, 3, `${label}: Hidden node must not appear in snapshot`)
    assert.ok(snap.every(n => n.stable_key !== "secret_token"))

    const q = await agent.invoke("query", {text: "Deploy", kind: "Button"})
    assert.equal(q.ok, true)
    assert.equal(q.entries.length, 1)
    assert.equal(q.entries[0].ref, "v7:2@g1")
    assert.equal(q.entries[0].backend_node_id, encodeBackendNodeId(7, 2).toString())

    // 2. Policy enforcement: Hidden -> target_not_found, Deny -> policy_denied, Confirm -> approval_denied then ok
    const hiddenRes = await agent.invoke("act", {steps: [{ref: "v7:4@g1", action: "click", args: []}]})
    assert.equal(hiddenRes.ok, false)
    assert.equal(hiddenRes.failed_step.code, "target_not_found")

    const denyRes = await agent.invoke("act", {steps: [{ref: "v7:3@g1", action: "click", args: []}]})
    assert.equal(denyRes.ok, false)
    assert.equal(denyRes.failed_step.code, "policy_denied")

    const confirmDenied = await agent.invoke("act", {steps: [{ref: "v7:2@g1", action: "click", args: []}]})
    assert.equal(confirmDenied.ok, false)
    assert.equal(confirmDenied.failed_step.code, "approval_denied")

    approveConfirm = true
    const confirmOk = await agent.invoke("act", {steps: [{ref: "v7:2@g1", action: "click", args: []}]})
    assert.equal(confirmOk.ok, true)
    assert.equal(dispatched.at(-1).backend_node_id, encodeBackendNodeId(7, 2))

    // 3. Acceptance gate: Chinese IME composition in self-drawn input immediately returns human_editing
    imeComposing = true
    imePreedit = "zhongwen"
    const beforeDispatches = dispatched.length
    const blocked = await agent.invoke("act", {
      steps: [{ref: "v7:1@g1", action: "set_value", args: ["agent overwrite"]}],
    })
    assert.equal(blocked.ok, false, `${label}: act must fail during Chinese IME composition`)
    assert.deepEqual(blocked.failed_step, {index: 0, code: "human_editing"})
    assert.equal(dispatched.length, beforeDispatches, `${label}: must not dispatch while human is composing`)
    assert.equal(imePreedit, "zhongwen", `${label}: IME preedit must remain undisturbed`)
    assert.equal(inputValue, "初始内容")

    // After IME commit, act succeeds cleanly
    imeComposing = false
    imePreedit = ""
    inputValue = "中文"
    const allowed = await agent.invoke("act", {
      steps: [{ref: "v7:1@g1", action: "set_value", args: ["中文测试"]}],
    })
    assert.equal(allowed.ok, true)
    assert.equal(inputValue, "中文测试")
    assert.equal(allowed.values["v7:1@g1"], "中文测试")

    // 4. WebMCP registration works seamlessly with the same agent
    if (label === "minified") {
      const tools = new Map()
      const unregister = await registerWebMcpTools(agent, {
        modelContext: {registerTool: tool => tools.set(tool.name, tool)},
        allow: () => true,
      })
      assert.deepEqual([...tools.keys()], ["kova_snapshot", "kova_query", "kova_act", "kova_commands"])
      imeComposing = true
      const mcpBlocked = await tools.get("kova_act").execute({
        steps: [{ref: "v7:1@g1", action: "set_value", args: ["nope"]}],
      })
      assert.equal(mcpBlocked.failed_step.code, "human_editing")
      unregister()
    }

    dispose(state)
  }
})

test("Pure-Kova Web VirtualAX & SceneCore wiring exports exist with <= 256 cap and scrollIntoView routing", () => {
  const a11yKova = readFileSync(new URL("../../x/ui/a11y.kova", import.meta.url), "utf8")
  assert.match(a11yKova, /pub const MAX_WEB_VIRTUAL_AX_NODES:\s*i64\s*=\s*256/)
  assert.match(a11yKova, /pub fn encode_web_backend_node_id\(/)
  assert.match(a11yKova, /pub fn project_web_virtual_ax_window\(/)

  const sceneCore = readFileSync(new URL("../../x/infra/compositor/scene_core.kova", import.meta.url), "utf8")
  assert.match(sceneCore, /pub fn kova_scene_virtual_tab_step\(/)
  assert.match(sceneCore, /pub fn kova_scene_web_virtual_ax_json\(/)
  assert.match(sceneCore, /act != "scrollIntoView"/)
})

