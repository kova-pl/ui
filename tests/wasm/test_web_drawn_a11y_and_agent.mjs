import assert from "node:assert/strict"
import { readFileSync } from "node:fs"
import test from "node:test"
import {
  createAccessibilityOverlay,
  createCanvasAgentAdapter,
  decodeVirtualAxBackendId,
  decodeVirtualAxPolicy,
  DIRTY_COMPOSITE,
  DIRTY_PAINT,
  encodeVirtualAxBackendId,
  MAX_VIRTUAL_AX_NODES,
  VAX_FLAG_CLICKABLE,
  VAX_FLAG_DISABLED,
  VAX_FLAG_FOCUSED,
  VAX_FLAG_SELECTED,
} from "../../web/runtime/kova-ui-a11y.mjs"
import { createAgent } from "../../web/runtime/kova-ui-agent.mjs"

class MockElement {
  constructor(tagName, ownerDocument) {
    this.nodeType = 1
    this.tagName = tagName.toUpperCase()
    this.ownerDocument = ownerDocument
    this.parentNode = null
    this.childNodes = []
    this.attributes = new Map()
    this.style = {}
    this.listeners = new Map()
    this.textContent = ""
    this.offsetWidth = 0
    this.offsetHeight = 0
    this._rect = { left: 0, top: 0, right: 0, bottom: 0 }
  }

  get parentElement() {
    return this.parentNode && this.parentNode.nodeType === 1 ? this.parentNode : null
  }

  get firstChild() {
    return this.childNodes[0] ?? null
  }

  get nextSibling() {
    if (!this.parentNode) return null
    const idx = this.parentNode.childNodes.indexOf(this)
    return idx >= 0 ? (this.parentNode.childNodes[idx + 1] ?? null) : null
  }

  appendChild(child) {
    if (child.parentNode) child.parentNode.removeChild(child)
    child.parentNode = this
    this.childNodes.push(child)
    return child
  }

  insertBefore(child, reference) {
    if (child.parentNode) child.parentNode.removeChild(child)
    child.parentNode = this
    if (!reference) {
      this.childNodes.push(child)
      return child
    }
    const idx = this.childNodes.indexOf(reference)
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

  contains(other) {
    let cur = other
    while (cur) {
      if (cur === this) return true
      cur = cur.parentNode
    }
    return false
  }

  setAttribute(name, value) {
    this.attributes.set(name, String(value))
  }

  getAttribute(name) {
    return this.attributes.has(name) ? this.attributes.get(name) : null
  }

  hasAttribute(name) {
    return this.attributes.has(name)
  }

  removeAttribute(name) {
    this.attributes.delete(name)
  }

  querySelectorAll(selector) {
    const attrMatch = selector.match(/^\[([^\]]+)\]$/)
    const out = []
    const visit = node => {
      for (const child of node.childNodes) {
        if (child.nodeType === 1) {
          if (attrMatch && child.hasAttribute(attrMatch[1])) out.push(child)
          visit(child)
        }
      }
    }
    visit(this)
    return out
  }

  getBoundingClientRect() {
    return { ...this._rect }
  }

  addEventListener(type, fn) {
    let list = this.listeners.get(type)
    if (!list) {
      list = []
      this.listeners.set(type, list)
    }
    list.push(fn)
  }

  removeEventListener(type, fn) {
    const list = this.listeners.get(type)
    if (!list) return
    const idx = list.indexOf(fn)
    if (idx >= 0) list.splice(idx, 1)
  }

  dispatchEvent(event) {
    const list = this.listeners.get(event.type) ?? []
    for (const fn of [...list]) fn(event)
  }

  click() {
    this.dispatchEvent({ type: "click", target: this })
  }

  focus() {
    this.ownerDocument.activeElement = this
    this.dispatchEvent({ type: "focus", target: this })
  }

  blur() {
    if (this.ownerDocument.activeElement === this) {
      this.ownerDocument.activeElement = this.ownerDocument.body ?? null
      this.dispatchEvent({ type: "blur", target: this })
    }
  }

  compareDocumentPosition(other) {
    if (this === other) return 0
    const ordered = []
    const walk = node => {
      ordered.push(node)
      for (const c of node.childNodes) walk(c)
    }
    walk(this.ownerDocument.body)
    const a = ordered.indexOf(this)
    const b = ordered.indexOf(other)
    return a < b ? 4 : 2
  }
}

function createMockEnv({ width = 1280, height = 720 } = {}) {
  const frames = new Map()
  const winListeners = new Map()
  let nextFrameId = 0

  const document = {
    body: null,
    activeElement: null,
    defaultView: null,
    createElement(tag) {
      return new MockElement(tag, document)
    },
  }

  const win = {
    innerWidth: width,
    innerHeight: height,
    Node: { DOCUMENT_POSITION_FOLLOWING: 4 },
    getComputedStyle: el => ({
      display: "block",
      visibility: "visible",
      opacity: "1",
      overflowX: "visible",
      overflowY: "visible",
      transform: "none",
      ...el._computedStyle,
    }),
    DOMMatrixReadOnly: class {
      constructor() {
        this.a = 1; this.b = 0; this.c = 0; this.d = 1; this.is2D = true
      }
    },
    addEventListener(type, fn) {
      let set = winListeners.get(type)
      if (!set) {
        set = new Set()
        winListeners.set(type, set)
      }
      set.add(fn)
    },
    removeEventListener(type, fn) {
      winListeners.get(type)?.delete(fn)
    },
    dispatchKeyDown(key, { shiftKey = false } = {}) {
      let defaultPrevented = false
      const ev = {
        type: "keydown",
        key,
        shiftKey,
        preventDefault() { defaultPrevented = true },
      }
      for (const fn of [...(winListeners.get("keydown") ?? [])]) fn(ev)
      return { defaultPrevented, event: ev }
    },
    requestAnimationFrame(cb) {
      const id = ++nextFrameId
      frames.set(id, cb)
      return id
    },
    cancelAnimationFrame(id) {
      frames.delete(id)
    },
  }

  document.defaultView = win
  document.body = document.createElement("body")

  const flushRaf = () => {
    const pending = [...frames.entries()]
    frames.clear()
    for (const [, cb] of pending) cb()
    return pending.length
  }

  return { document, win, frames, winListeners, flushRaf }
}

test("10,000-row VariableVirtualList scroll keeps ARIA overlay <= 256 nodes, skips pure DIRTY_COMPOSITE, batches rAF on DIRTY_PAINT, and reads live badge text", () => {
  const { document, flushRaf } = createMockEnv({ width: 1000, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas.setAttribute("data-kova-node", "101")
  canvas._rect = { left: 40, top: 20, right: 840, bottom: 520 }
  canvas.offsetWidth = 800
  canvas.offsetHeight = 500
  document.body.appendChild(root)
  root.appendChild(canvas)

  const TOTAL_ROWS = 10000
  // Variable row heights: 24px / 32px / 40px
  const rowOffsets = new Float64Array(TOTAL_ROWS + 1)
  for (let i = 0; i < TOTAL_ROWS; i++) {
    rowOffsets[i + 1] = rowOffsets[i] + (i % 3 === 0 ? 24 : i % 3 === 1 ? 32 : 40)
  }
  const badges = new Map([[7420, "Pending"]])
  let scrollY = 0
  let denseBurstMode = false

  const state = {
    root,
    isHumanEditing: () => false,
    disposed: false,
  }

  const manager = createAccessibilityOverlay(state, { active: false })
  manager.attach(canvas, () => {
    if (denseBurstMode) {
      // Simulate 400 simultaneously visible dense virtual items to verify hard <= 256 cap.
      return Array.from({ length: 400 }, (_, i) => ({
        stable_key: `dense-${i}`,
        node_id: 101,
        virtual_id: i + 1,
        role: "ListItem",
        label: `Dense Item ${i}`,
        badge: `B${i}`,
        bounds_in_surface: { x: 0, y: i, w: 780, h: 10 },
      }))
    }
    // Binary search first visible row in 10,000-row VariableVirtualList.
    let lo = 0, hi = TOTAL_ROWS - 1
    while (lo < hi) {
      const mid = (lo + hi) >> 1
      if (rowOffsets[mid + 1] <= scrollY) lo = mid + 1
      else hi = mid
    }
    const items = []
    for (let i = lo; i < TOTAL_ROWS; i++) {
      const y = rowOffsets[i] - scrollY
      if (y >= 500) break
      const h = rowOffsets[i + 1] - rowOffsets[i]
      items.push({
        stable_key: `row-${i}`,
        node_id: 101,
        virtual_id: i + 1,
        role: "ListItem",
        label: `Task Row #${i}`,
        value: `Height ${h}px`,
        badge: badges.get(i) ?? `v${i % 10}`,
        flags: VAX_FLAG_CLICKABLE | (i === 7420 ? VAX_FLAG_SELECTED : 0),
        bounds_in_surface: { x: 8, y, w: 784, h },
      })
    }
    return items
  })

  manager.setActive(true)
  assert.equal(manager.overlayElement.style.contain, "layout style")
  assert.equal(manager.overlayElement.style.pointerEvents, "none")

  // High-speed scroll across all 10,000 rows in 40 steps.
  const maxScroll = rowOffsets[TOTAL_ROWS] - 500
  for (let step = 0; step < 40; step++) {
    scrollY = Math.floor((maxScroll * step) / 39)
    const sig = `vp:${Math.floor(scrollY / 24)}`
    // Coalesce multiple notifyDirty calls into a single rAF batch.
    assert.equal(manager.notifyDirty(DIRTY_PAINT, sig), true)
    assert.equal(manager.notifyDirty(DIRTY_PAINT, sig), true)
    assert.equal(flushRaf(), 1)
    assert.ok(manager.overlayElement.childNodes.length <= MAX_VIRTUAL_AX_NODES)
    assert.ok(manager.overlayElement.childNodes.length > 0)
  }

  // Scroll directly to row 7420 and check zero-rebuild reuse + live badge update.
  scrollY = rowOffsets[7420] - 60
  const sig7420 = "vp:row-7420"
  assert.equal(manager.notifyDirty(DIRTY_PAINT, sig7420), true)
  flushRaf()

  const row7420El = manager.overlayElement.childNodes.find(
    el => el.getAttribute("role") === "listitem" && el.getAttribute("aria-label") === "Task Row #7420",
  )
  assert.ok(row7420El, "must locate row-7420 by role + aria-label")
  assert.match(row7420El.getAttribute("aria-description"), /Pending/)
  assert.equal(row7420El.getAttribute("data-kova-badge"), "Pending")
  assert.equal(row7420El.getAttribute("aria-selected"), "true")

  // Pure DIRTY_COMPOSITE with unchanged viewport signature must skip rAF and DOM work.
  const refreshesBefore = manager.getMetrics().refreshCount
  assert.equal(manager.notifyDirty(DIRTY_COMPOSITE, sig7420), false)
  assert.equal(flushRaf(), 0)
  assert.equal(manager.getMetrics().refreshCount, refreshesBefore)
  assert.equal(manager.getMetrics().skippedCompositeCount, 1)

  // Updating badge triggers DIRTY_PAINT and patches existing DOM node in-place (zero tree rebuild).
  badges.set(7420, "Synced #99")
  assert.equal(manager.notifyDirty(DIRTY_PAINT, sig7420), true)
  flushRaf()
  const row7420After = manager.getElementByKey("row-7420")
  assert.equal(row7420After, row7420El, "DOM node must be reused in place without tree rebuild")
  assert.match(row7420After.getAttribute("aria-description"), /Synced #99/)
  assert.equal(row7420After.getAttribute("data-kova-badge"), "Synced #99")

  // Hard cap <= 256 even when 400 visible items are projected at once.
  denseBurstMode = true
  manager.notifyDirty(DIRTY_PAINT, "vp:dense-400")
  flushRaf()
  assert.equal(manager.overlayElement.childNodes.length, 256)
  assert.equal(manager.getMetrics().nodeCount, 256)

  manager.dispose()
})

test("screen reader click, focus, and scrollIntoView reverse-route to 64-bit (node_id << 32) | virtual_id with BigInt precision", () => {
  const { document } = createMockEnv({ width: 800, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 10, top: 20, right: 610, bottom: 420 }
  canvas.offsetWidth = 600
  canvas.offsetHeight = 400
  document.body.appendChild(root)
  root.appendChild(canvas)

  // Choose host_node_id > 2^21 so (node_id << 32) | virtual_id exceeds JS Number.MAX_SAFE_INTEGER (2^53 - 1).
  const HOST_NODE_ID = 0x0024_0005 // 2,359,301
  const VIRTUAL_ID = 0x0000_270f   // 9,999
  const EXPECTED_BACKEND_ID = (BigInt(HOST_NODE_ID) << 32n) | BigInt(VIRTUAL_ID)
  assert.equal(encodeVirtualAxBackendId(HOST_NODE_ID, VIRTUAL_ID), EXPECTED_BACKEND_ID)
  assert.deepEqual(decodeVirtualAxBackendId(EXPECTED_BACKEND_ID), {
    node_id: HOST_NODE_ID,
    virtual_id: VIRTUAL_ID,
  })
  assert.ok(EXPECTED_BACKEND_ID > BigInt(Number.MAX_SAFE_INTEGER), "must exceed 53-bit float precision")

  const routed = []
  const manager = createAccessibilityOverlay(
    { root, isHumanEditing: () => false, disposed: false },
    {
      active: true,
      dispatchVirtualAction(backendNodeId, action, payload) {
        routed.push({
          backendNodeId,
          action,
          node_id: payload.node_id,
          virtual_id: payload.virtual_id,
          stable_key: payload.stable_key,
          detail: payload.detail,
        })
        return true
      },
    },
  )

  manager.attach(canvas, () => [{
    stable_key: "row-9999",
    node_id: HOST_NODE_ID,
    virtual_id: VIRTUAL_ID,
    role: "ListItem",
    label: "Log Entry #9999",
    clickable: true,
    bounds_in_surface: { x: 12, y: 30, w: 400, h: 28 },
  }])
  manager.refresh()

  const el = manager.getElementByKey("row-9999")
  assert.ok(el)
  assert.equal(el.getAttribute("data-kova-backend-node-id"), EXPECTED_BACKEND_ID.toString())

  el.focus()
  el.click()
  el.scrollIntoView({ block: "center" })

  assert.equal(routed.length, 3)
  assert.deepEqual(routed.map(r => r.action), ["focus", "click", "scrollIntoView"])
  for (const r of routed) {
    assert.equal(r.backendNodeId, EXPECTED_BACKEND_ID)
    assert.equal(r.node_id, HOST_NODE_ID)
    assert.equal(r.virtual_id, VIRTUAL_ID)
    assert.equal(r.stable_key, "row-9999")
  }
  assert.deepEqual(routed[2].detail, { block: "center" })

  manager.dispose()
})

test("Tab and Shift+Tab traverse native DOM controls and self-drawn canvas virtual nodes without Focus Trap and with exact focus geometry", () => {
  const { document, win } = createMockEnv({ width: 1000, height: 700 })
  const root = document.createElement("div")
  const beforeBtn = document.createElement("button")
  beforeBtn.setAttribute("id", "before-btn")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 100, top: 80, right: 700, bottom: 480 }
  canvas.offsetWidth = 600
  canvas.offsetHeight = 400
  const afterBtn = document.createElement("button")
  afterBtn.setAttribute("id", "after-btn")

  document.body.appendChild(root)
  root.appendChild(beforeBtn)
  root.appendChild(canvas)
  root.appendChild(afterBtn)

  const hostTabSteps = []
  const manager = createAccessibilityOverlay(
    { root, isHumanEditing: () => false, disposed: false },
    {
      active: true,
      focusScopeRoot: root,
      tabStep(backward, fragment) {
        hostTabSteps.push({ backward, key: fragment?.stable_key ?? null })
      },
    },
  )

  const virtualControls = [
    { stable_key: "hdr-title", node_id: 1, virtual_id: 1, role: "Heading", heading_level: 2, label: "Workbench", bounds_in_surface: { x: 10, y: 10, w: 200, h: 24 } },
    { stable_key: "btn-save", node_id: 1, virtual_id: 2, role: "Button", label: "Save", bounds_in_surface: { x: 10, y: 40, w: 90, h: 32 } },
    { stable_key: "list-item-0", node_id: 2, virtual_id: 10, role: "ListItem", label: "main.kova", bounds_in_surface: { x: 10, y: 90, w: 220, h: 28 } },
    { stable_key: "btn-disabled", node_id: 1, virtual_id: 3, role: "Button", label: "Locked", flags: VAX_FLAG_DISABLED, bounds_in_surface: { x: 110, y: 40, w: 90, h: 32 } },
    { stable_key: "input-filter", node_id: 3, virtual_id: 20, role: "TextBox", label: "Filter", bounds_in_surface: { x: 250, y: 40, w: 240, h: 32 } },
    { stable_key: "dock-tab-term", node_id: 4, virtual_id: 30, role: "Tab", label: "Terminal", bounds_in_surface: { x: 10, y: 340, w: 120, h: 28 } },
  ]
  manager.attach(canvas, () => virtualControls)
  manager.refresh()

  // Non-focusable Heading and disabled Button must not have tabindex.
  assert.equal(manager.getElementByKey("hdr-title").getAttribute("tabindex"), null)
  assert.equal(manager.getElementByKey("btn-disabled").getAttribute("tabindex"), null)

  // Start on native beforeBtn and Tab forward all the way through canvas to afterBtn.
  beforeBtn.focus()
  assert.equal(document.activeElement, beforeBtn)

  const expectedForward = [
    { key: "btn-save", rect: { x: 110, y: 120, w: 90, h: 32 } },
    { key: "list-item-0", rect: { x: 110, y: 170, w: 220, h: 28 } },
    { key: "input-filter", rect: { x: 350, y: 120, w: 240, h: 32 } },
    { key: "dock-tab-term", rect: { x: 110, y: 420, w: 120, h: 28 } },
  ]

  for (const exp of expectedForward) {
    const { defaultPrevented } = win.dispatchKeyDown("Tab")
    assert.equal(defaultPrevented, true)
    assert.equal(manager.getFocusedNode()?.stable_key, exp.key)
    assert.deepEqual(manager.getFocusRect(), exp.rect)
    const el = manager.getElementByKey(exp.key)
    assert.equal(document.activeElement, el)
    assert.equal(el.style.left, `${exp.rect.x}px`)
    assert.equal(el.style.top, `${exp.rect.y}px`)
    assert.equal(el.style.width, `${exp.rect.w}px`)
    assert.equal(el.style.height, `${exp.rect.h}px`)
  }

  // Next Tab must EXIT canvas cleanly to native afterBtn (zero Focus Trap!).
  const exitFwd = win.dispatchKeyDown("Tab")
  assert.equal(exitFwd.defaultPrevented, true)
  assert.equal(document.activeElement, afterBtn)
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)

  // Shift+Tab from afterBtn re-enters canvas in reverse order and exits cleanly back to beforeBtn.
  for (const exp of [...expectedForward].reverse()) {
    const { defaultPrevented } = win.dispatchKeyDown("Tab", { shiftKey: true })
    assert.equal(defaultPrevented, true)
    assert.equal(manager.getFocusedNode()?.stable_key, exp.key)
    assert.deepEqual(manager.getFocusRect(), exp.rect)
  }

  const exitBack = win.dispatchKeyDown("Tab", { shiftKey: true })
  assert.equal(exitBack.defaultPrevented, true)
  assert.equal(document.activeElement, beforeBtn)
  assert.equal(manager.getFocusedNode(), null)

  // Verify host tabStep received exit notifications (null).
  assert.ok(hostTabSteps.some(s => s.backward === false && s.key === null))
  assert.ok(hostTabSteps.some(s => s.backward === true && s.key === null))

  manager.dispose()
})

test("Web Agent MCP enforces Allow/Confirm/Deny/Hidden policies and rejects act with human_editing during Chinese IME composition or keyboard editing", async () => {
  const { document } = createMockEnv({ width: 900, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 0, top: 0, right: 900, bottom: 600 }
  canvas.offsetWidth = 900
  canvas.offsetHeight = 600
  document.body.appendChild(root)
  root.appendChild(canvas)

  let canvasImeComposing = false
  let canvasKeyboardEditing = false
  let editorText = "你好"
  const committedActions = []

  const state = {
    root,
    disposed: false,
    isHumanEditing: () => false,
  }

  const manager = createAccessibilityOverlay(state, { active: true })
  manager.attach(canvas, () => [
    {
      stable_key: "btn-build",
      node_id: 10,
      virtual_id: 1,
      role: "Button",
      label: "Run Build",
      policy_kind: "Allow",
      bounds_in_surface: { x: 20, y: 20, w: 120, h: 36 },
    },
    {
      stable_key: "btn-deploy",
      node_id: 10,
      virtual_id: 2,
      role: "Button",
      label: "Deploy Prod",
      policy_kind: "Confirm",
      confirmation_prompt: "Deploy build to production?",
      bounds_in_surface: { x: 160, y: 20, w: 140, h: 36 },
    },
    {
      stable_key: "btn-delete",
      node_id: 10,
      virtual_id: 3,
      role: "Button",
      label: "Delete Workspace",
      policy_kind: "Deny",
      bounds_in_surface: { x: 320, y: 20, w: 160, h: 36 },
    },
    {
      stable_key: "secret-token",
      node_id: 10,
      virtual_id: 4,
      role: "TextBox",
      label: "API Secret",
      value: "sk-hidden-999",
      policy_kind: "Hidden",
      bounds_in_surface: { x: 20, y: 80, w: 300, h: 36 },
    },
    {
      stable_key: "input-chat",
      node_id: 11,
      virtual_id: 1,
      role: "TextBox",
      label: "Composer",
      value: editorText,
      policy_kind: "Allow",
      bounds_in_surface: { x: 20, y: 140, w: 400, h: 40 },
    },
  ])

  let allowConfirm = false
  const adapter = createCanvasAgentAdapter(manager, {
    allow: ({ reason }) => (reason === "confirm" ? allowConfirm : true),
    isHumanEditing: () => canvasImeComposing || canvasKeyboardEditing,
    readValue: target => (target.stable_key === "input-chat" ? editorText : target.value),
    onCommit(target, step) {
      committedActions.push({
        ref: target.stable_key,
        backend_node_id: target.backend_node_id,
        action: step.action,
        args: step.args,
      })
      return { committed: true, value: target.label }
    },
  })

  const agent = createAgent(state, adapter)

  // 1. snapshot() and query() must omit Hidden nodes while exposing Allow/Confirm/Deny with 64-bit IDs and surface-scoped refs.
  const snap = await agent.invoke("snapshot")
  assert.equal(snap.ok, true)
  assert.equal(snap.entries.some(e => e.stable_key === "secret-token" || e.ref.endsWith("::secret-token")), false, "Hidden node must never appear in snapshot")
  const buildEntry = snap.entries.find(e => e.stable_key === "btn-build")
  assert.ok(buildEntry, "btn-build must appear in snapshot")
  assert.equal(buildEntry.backend_node_id, encodeVirtualAxBackendId(10, 1).toString())
  assert.ok(buildEntry.surface_id && buildEntry.ref.startsWith(`${buildEntry.surface_id}::`), "Agent ref must be surface-scoped")

  const q = await agent.invoke("query", { kind: "Button" })
  assert.equal(q.ok, true)
  assert.deepEqual(q.entries.map(e => e.stable_key), ["btn-build", "btn-deploy", "btn-delete"])

  // 2. Allow executes cleanly.
  const rAllow = await agent.invoke("act", { steps: [{ ref: "btn-build", action: "click", args: [] }] })
  assert.equal(rAllow.ok, true)
  assert.equal(committedActions.length, 1)
  assert.equal(committedActions[0].backend_node_id, encodeVirtualAxBackendId(10, 1))

  // 3. Confirm rejects when denied, commits when approved.
  allowConfirm = false
  const rConfirmDenied = await agent.invoke("act", { steps: [{ ref: "btn-deploy", action: "click", args: [] }] })
  assert.equal(rConfirmDenied.ok, false)
  assert.equal(rConfirmDenied.failed_step.code, "approval_denied")
  assert.equal(committedActions.length, 1)

  allowConfirm = true
  const rConfirmOk = await agent.invoke("act", { steps: [{ ref: "btn-deploy", action: "click", args: [] }] })
  assert.equal(rConfirmOk.ok, true)
  assert.equal(committedActions.length, 2)

  // 4. Deny returns policy_denied.
  const rDeny = await agent.invoke("act", { steps: [{ ref: "btn-delete", action: "click", args: [] }] })
  assert.equal(rDeny.ok, false)
  assert.equal(rDeny.failed_step.code, "policy_denied")

  // 5. Hidden returns target_not_found without disclosing existence.
  const rHidden = await agent.invoke("act", { steps: [{ ref: "secret-token", action: "click", args: [] }] })
  assert.equal(rHidden.ok, false)
  assert.equal(rHidden.failed_step.code, "target_not_found")

  // 6. Chinese IME composition in self-drawn TextBox immediately rejects act with human_editing without interrupting input.
  canvasImeComposing = true
  editorText = "你好 zhongwen"
  const rIme = await agent.invoke("act", { steps: [{ ref: "btn-build", action: "click", args: [] }] })
  assert.equal(rIme.ok, false)
  assert.equal(rIme.failed_step.code, "human_editing")
  assert.equal(editorText, "你好 zhongwen")
  assert.equal(committedActions.length, 2)

  // Read-only expect still succeeds during human editing without stealing focus.
  const rExpect = await agent.invoke("act", { steps: [{ ref: "input-chat", action: "expect", args: [] }] })
  assert.equal(rExpect.ok, true)
  assert.equal(rExpect.values["input-chat"], "你好 zhongwen")

  // 7. Plain keyboard editing also blocks write actions with human_editing.
  canvasImeComposing = false
  canvasKeyboardEditing = true
  const rKey = await agent.invoke("act", { steps: [{ ref: "btn-build", action: "click", args: [] }] })
  assert.equal(rKey.ok, false)
  assert.equal(rKey.failed_step.code, "human_editing")

  // 8. Once human finishes IME/keyboard editing, agent write succeeds again.
  canvasKeyboardEditing = false
  editorText = "你好 中文"
  const rAfter = await agent.invoke("act", { steps: [{ ref: "btn-build", action: "click", args: [] }] })
  assert.equal(rAfter.ok, true)
  assert.equal(committedActions.length, 3)

  manager.dispose()
})

test("Kova SceneCore and x/ui/a11y wire <=256 Web VirtualAxSubtree export, 64-bit ID encoding, AgentPolicy flags, and bounded Tab step", () => {
  assert.equal(decodeVirtualAxPolicy(0), "Allow")
  assert.equal(decodeVirtualAxPolicy(16), "Confirm")
  assert.equal(decodeVirtualAxPolicy(32), "Deny")
  assert.equal(decodeVirtualAxPolicy(48), "Hidden")

  const a11yKova = readFileSync(new URL("../../x/ui/a11y.kova", import.meta.url), "utf8")
  const sceneCoreKova = readFileSync(new URL("../../x/infra/compositor/scene_core.kova", import.meta.url), "utf8")
  const sceneJsonKova = readFileSync(new URL("../../x/infra/compositor/scene_json_agent.kova", import.meta.url), "utf8")

  assert.match(a11yKova, /pub const WEB_VIRTUAL_AX_MAX_NODES: u32 = 256/)
  assert.match(a11yKova, /pub fn encode_virtual_ax_backend_id\(/)
  assert.match(a11yKova, /pub fn decode_virtual_ax_policy\(/)
  assert.match(sceneCoreKova, /pub fn kova_scene_web_virtual_ax_json\(/)
  assert.match(sceneCoreKova, /pub fn kova_scene_tab_step_web\(/)
  assert.match(sceneCoreKova, /scrollIntoView/)
  assert.match(sceneJsonKova, /fn emit_web_virtual_ax_entry\(/)
  assert.match(sceneJsonKova, /fn vax_policy_name_str\(/)
})


test("PR-06: single Tab dispatches focus strictly once, deduplicates programmatic and DOM focus, and reuses one focus ring", () => {
  const { document, win } = createMockEnv({ width: 1000, height: 600 })
  const root = document.createElement("div")
  const beforeBtn = document.createElement("button")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 20, top: 20, right: 620, bottom: 420 }
  canvas.offsetWidth = 600
  canvas.offsetHeight = 400
  const afterBtn = document.createElement("button")
  document.body.appendChild(root)
  root.appendChild(beforeBtn)
  root.appendChild(canvas)
  root.appendChild(afterBtn)

  let focusActions = 0
  let focusChanges = 0
  let focusRingBuilds = 0
  const origHasAttr = beforeBtn.hasAttribute.bind(beforeBtn)
  beforeBtn.hasAttribute = name => {
    if (name === "disabled") focusRingBuilds++
    return origHasAttr(name)
  }

  const manager = createAccessibilityOverlay(
    { root, isHumanEditing: () => false, disposed: false },
    {
      active: true,
      focusScopeRoot: root,
      onAction(payload) {
        if (payload.action === "focus") focusActions++
      },
      onFocusChange() {
        focusChanges++
      },
    },
  )
  manager.attach(canvas, () => [
    { stable_key: "btn-a", node_id: 1, virtual_id: 1, role: "Button", label: "A", bounds_in_surface: { x: 10, y: 10, w: 80, h: 30 } },
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", bounds_in_surface: { x: 100, y: 10, w: 80, h: 30 } },
  ])
  manager.refresh()

  beforeBtn.focus()
  focusActions = 0
  focusChanges = 0
  focusRingBuilds = 0

  // Single Tab from beforeBtn into btn-a: strictly 1 focus action, 1 focus change, 1 focus ring build.
  const tab1 = win.dispatchKeyDown("Tab")
  assert.equal(tab1.defaultPrevented, true)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-a")
  assert.equal(focusActions, 1)
  assert.equal(focusChanges, 1)
  assert.equal(focusRingBuilds, 1, "handleKeyDown must build the focus ring only once per Tab")

  // Re-focusing the already-focused element via DOM focus() or dispatchSemanticAction must not emit duplicate focus actions.
  manager.getElementByKey("btn-a").focus()
  assert.equal(manager.dispatchSemanticAction("btn-a", "focus"), true)
  assert.equal(focusActions, 1)
  assert.equal(focusChanges, 1)

  // Programmatic dispatchSemanticAction to btn-b emits strictly 1 focus action.
  assert.equal(manager.dispatchSemanticAction("btn-b", "focus"), true)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")
  assert.equal(focusActions, 2)
  assert.equal(focusChanges, 2)

    manager.dispose()
})

test("PR-06: external native focus clears stale virtual focus and native-to-native Tab does not call preventDefault", () => {
  const { document, win, winListeners } = createMockEnv({ width: 1000, height: 600 })
  const docListeners = new Map()
  document.addEventListener = (type, fn) => {
    let set = docListeners.get(type)
    if (!set) { set = new Set(); docListeners.set(type, set) }
    set.add(fn)
  }
  document.removeEventListener = (type, fn) => {
    docListeners.get(type)?.delete(fn)
  }

  const root = document.createElement("div")
  const navBtn1 = document.createElement("button")
  const navBtn2 = document.createElement("button")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 20, top: 60, right: 620, bottom: 360 }
  canvas.offsetWidth = 600
  canvas.offsetHeight = 300
  const footerBtn1 = document.createElement("button")
  const footerBtn2 = document.createElement("button")

  document.body.appendChild(root)
  root.appendChild(navBtn1)
  root.appendChild(navBtn2)
  root.appendChild(canvas)
  root.appendChild(footerBtn1)
  root.appendChild(footerBtn2)

  const focusHistory = []
  const manager = createAccessibilityOverlay(
    { root, isHumanEditing: () => false, disposed: false },
    {
      active: true,
      focusScopeRoot: root,
      onFocusChange(meta) {
        focusHistory.push(meta ? meta.stable_key : null)
      },
    },
  )
  manager.attach(canvas, () => [
    { stable_key: "v-btn", node_id: 2, virtual_id: 1, role: "Button", label: "Virtual", bounds_in_surface: { x: 10, y: 10, w: 100, h: 30 } },
  ])
  manager.refresh()

  // Focus virtual node first.
  navBtn2.focus()
  const enter = win.dispatchKeyDown("Tab")
  assert.equal(enter.defaultPrevented, true)
  assert.equal(manager.getFocusedNode()?.stable_key, "v-btn")

  // External native control gains focus (both via MockDOM activeElement change and focusin event).
  navBtn1.focus()
  for (const fn of [...(docListeners.get("focusin") ?? [])]) fn({ type: "focusin", target: navBtn1 })
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)
  assert.equal(focusHistory.at(-1), null)

  // Native-to-native Tab (navBtn1 -> navBtn2) must NOT be intercepted.
  const nativeTab1 = win.dispatchKeyDown("Tab")
  assert.equal(nativeTab1.defaultPrevented, false)

  // Focus virtual again, then move focus externally without dispatching focusin (MockDOM-only activeElement shift).
  navBtn2.focus()
  assert.equal(win.dispatchKeyDown("Tab").defaultPrevented, true)
  assert.equal(manager.getFocusedNode()?.stable_key, "v-btn")
  footerBtn1.focus()
  // Native-to-native Tab (footerBtn1 -> footerBtn2) must clear stale virtual focus and NOT call preventDefault.
  const nativeTab2 = win.dispatchKeyDown("Tab")
  assert.equal(nativeTab2.defaultPrevented, false)
  assert.equal(manager.getFocusedNode(), null)

  // Dispose removes all window and document listeners cleanly.
  manager.dispose()
  assert.equal(winListeners.get("keydown")?.size ?? 0, 0)
  assert.equal(winListeners.get("scroll")?.size ?? 0, 0)
  assert.equal(winListeners.get("resize")?.size ?? 0, 0)
  assert.equal(winListeners.get("focus")?.size ?? 0, 0)
  assert.equal(docListeners.get("focusin")?.size ?? 0, 0)
})

test("PR-06: two surfaces with identical stable_key isolate focus, actions, metrics, lookup, and Agent refs", async () => {
  const { document, win } = createMockEnv({ width: 1200, height: 700 })
  const root = document.createElement("div")
  const canvasA = document.createElement("canvas")
  canvasA.setAttribute("data-kova-node", "surface-a")
  canvasA._rect = { left: 10, top: 10, right: 410, bottom: 210 }
  canvasA.offsetWidth = 400
  canvasA.offsetHeight = 200

  const canvasB = document.createElement("canvas")
  canvasB.setAttribute("data-kova-node", "surface-b")
  canvasB._rect = { left: 500, top: 10, right: 900, bottom: 210 }
  canvasB.offsetWidth = 400
  canvasB.offsetHeight = 200

  document.body.appendChild(root)
  root.appendChild(canvasA)
  root.appendChild(canvasB)

  const actions = []
  const state = { root, isHumanEditing: () => false, disposed: false }
  const manager = createAccessibilityOverlay(state, {
    active: true,
    focusScopeRoot: root,
    onAction(payload) {
      actions.push(payload)
    },
  })

  let includeA = true
  manager.attach(canvasA, () => (includeA ? [
    { stable_key: "btn-save", node_id: 10, virtual_id: 1, role: "Button", label: "Save A", bounds_in_surface: { x: 10, y: 20, w: 80, h: 30 } },
    { stable_key: "only-a", node_id: 10, virtual_id: 2, role: "Button", label: "Only A", bounds_in_surface: { x: 100, y: 20, w: 80, h: 30 } },
  ] : []))
  manager.attach(canvasB, () => [
    { stable_key: "btn-save", node_id: 20, virtual_id: 1, role: "Button", label: "Save B", bounds_in_surface: { x: 15, y: 25, w: 90, h: 34 } },
  ])
  const snap = manager.refresh()

  // Metrics count all 3 nodes without overwriting colliding stable_key.
  assert.equal(snap.length, 3)
  assert.equal(manager.getMetrics().nodeCount, 3)

  const entryA = snap.find(n => n.surface === canvasA && n.stable_key === "btn-save")
  const entryB = snap.find(n => n.surface === canvasB && n.stable_key === "btn-save")
  assert.ok(entryA && entryB)
  assert.notEqual(entryA.surface_id, entryB.surface_id)
  assert.notEqual(entryA.scoped_key, entryB.scoped_key)

  // Bare ambiguous key is deterministically rejected; unique bare key and scoped/surface lookups succeed.
  assert.equal(manager.getElementByKey("btn-save"), null)
  assert.ok(manager.getElementByKey("only-a"))
  const elA = manager.getElementByKey("btn-save", canvasA)
  const elB = manager.getElementByKey("btn-save", canvasB)
  assert.ok(elA && elB && elA !== elB)
  assert.equal(manager.getElementByKey(entryA.scoped_key), elA)
  assert.equal(manager.getElementByKey(entryB.scoped_key), elB)

  assert.equal(manager.dispatchSemanticAction("btn-save", "click"), false)
  assert.equal(actions.length, 0)
  assert.equal(manager.dispatchSemanticAction(entryA.scoped_key, "click"), true)
  assert.equal(manager.dispatchSemanticAction(entryB.scoped_key, "click"), true)
  assert.equal(actions.length, 2)
  assert.equal(actions[0].surface, canvasA)
  assert.equal(actions[0].backend_node_id, encodeVirtualAxBackendId(10, 1))
  assert.equal(actions[1].surface, canvasB)
  assert.equal(actions[1].backend_node_id, encodeVirtualAxBackendId(20, 1))

  // Tab traverses A's btn-save -> A's only-a -> B's btn-save with exact per-surface bounds.
  const step1 = manager.stepFocus(false)
  assert.equal(step1.fragment.surface, canvasA)
  assert.equal(step1.fragment.stable_key, "btn-save")
  assert.deepEqual(manager.getFocusRect(), { x: 20, y: 30, w: 80, h: 30 })

  const step2 = manager.stepFocus(false)
  assert.equal(step2.fragment.stable_key, "only-a")

  const step3 = manager.stepFocus(false)
  assert.equal(step3.fragment.surface, canvasB)
  assert.equal(step3.fragment.stable_key, "btn-save")
  assert.deepEqual(manager.getFocusRect(), { x: 515, y: 35, w: 90, h: 34 })

  // Agent refs distinguish surfaces and remain stable; bare ambiguous key is rejected.
  const adapter = createCanvasAgentAdapter(manager, { allow: () => true })
  const agent = createAgent(state, adapter)
  const agentSnap = await agent.invoke("snapshot")
  const saveEntries = agentSnap.entries.filter(e => e.stable_key === "btn-save")
  assert.equal(saveEntries.length, 2)
  assert.notEqual(saveEntries[0].ref, saveEntries[1].ref)
  assert.equal(saveEntries[0].ref, entryA.scoped_key)
  assert.equal(saveEntries[1].ref, entryB.scoped_key)

  const ambigAct = await agent.invoke("act", { steps: [{ ref: "btn-save", action: "click", args: [] }] })
  assert.equal(ambigAct.ok, false)
  assert.equal(ambigAct.failed_step.code, "ambiguous_ref")

  const scopedActB = await agent.invoke("act", { steps: [{ ref: entryB.scoped_key, action: "click", args: [] }] })
  assert.equal(scopedActB.ok, true)
  assert.equal(actions.at(-1).surface, canvasB)
  assert.equal(actions.at(-1).backend_node_id, encodeVirtualAxBackendId(20, 1))

  // Removing focused node on canvasA clears focus (does not fall back to canvasB's same stable_key).
  assert.equal(manager.dispatchSemanticAction(entryA.scoped_key, "focus"), true)
  assert.equal(manager.getFocusedNode()?.surface, canvasA)
  includeA = false
  manager.refresh()
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)

  // Surface B's ref stays stable even after Surface A's nodes disappear.
  const agentSnapAfter = await agent.invoke("snapshot")
  assert.equal(agentSnapAfter.entries.length, 1)
  assert.equal(agentSnapAfter.entries[0].ref, entryB.scoped_key)

  manager.dispose()
})

test("PR-06: action capability checks enforce disabled and focusable/clickable while preserving scrollIntoView across DOM, dispatch, and Agent paths", async () => {
  const { document } = createMockEnv({ width: 800, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 0, top: 0, right: 800, bottom: 600 }
  canvas.offsetWidth = 800
  canvas.offsetHeight = 600
  document.body.appendChild(root)
  root.appendChild(canvas)

  const dispatched = []
  const state = { root, isHumanEditing: () => false, disposed: false }
  const manager = createAccessibilityOverlay(state, {
    active: true,
    onAction(payload) {
      dispatched.push({ key: payload.stable_key, action: payload.action })
    },
  })
  manager.attach(canvas, () => [
    { stable_key: "btn-locked", node_id: 1, virtual_id: 1, role: "Button", label: "Locked", flags: VAX_FLAG_DISABLED, bounds_in_surface: { x: 10, y: 10, w: 100, h: 30 } },
    { stable_key: "hdr-static", node_id: 1, virtual_id: 2, role: "Heading", heading_level: 2, label: "Overview", bounds_in_surface: { x: 10, y: 50, w: 200, h: 24 } },
  ])
  manager.refresh()

  // Direct dispatchSemanticAction capability checks.
  assert.equal(manager.dispatchSemanticAction("btn-locked", "focus"), false)
  assert.equal(manager.dispatchSemanticAction("btn-locked", "click"), false)
  assert.equal(manager.dispatchSemanticAction("btn-locked", "scrollIntoView"), true)
  assert.equal(manager.dispatchSemanticAction("hdr-static", "focus"), false)
  assert.equal(manager.dispatchSemanticAction("hdr-static", "click"), false)
  assert.equal(manager.dispatchSemanticAction("hdr-static", "scrollIntoView"), true)

  // DOM overlay node listeners enforce the same capability checks.
  const lockedEl = manager.getElementByKey("btn-locked")
  const hdrEl = manager.getElementByKey("hdr-static")
  lockedEl.focus()
  lockedEl.click()
  hdrEl.focus()
  hdrEl.click()
  assert.deepEqual(dispatched, [
    { key: "btn-locked", action: "scrollIntoView" },
    { key: "hdr-static", action: "scrollIntoView" },
  ])
  assert.equal(manager.getFocusedNode(), null)

  // Both default dispatch path and custom onCommit path in Agent enforce capability checks identically.
  let customCommitCalls = 0
  const defaultAgent = createAgent(state, createCanvasAgentAdapter(manager, { allow: () => true }))
  const customAgent = createAgent(state, createCanvasAgentAdapter(manager, {
    allow: () => true,
    onCommit() {
      customCommitCalls++
      return { committed: true }
    },
  }))

  for (const ag of [defaultAgent, customAgent]) {
    const rDisabledClick = await ag.invoke("act", { steps: [{ ref: "btn-locked", action: "click", args: [] }] })
    assert.equal(rDisabledClick.ok, false)
    assert.equal(rDisabledClick.failed_step.code, "action_failed")

    const rDisabledFocus = await ag.invoke("act", { steps: [{ ref: "btn-locked", action: "focus", args: [] }] })
    assert.equal(rDisabledFocus.ok, false)
    assert.equal(rDisabledFocus.failed_step.code, "action_failed")

    const rHeadingClick = await ag.invoke("act", { steps: [{ ref: "hdr-static", action: "click", args: [] }] })
    assert.equal(rHeadingClick.ok, false)
    assert.equal(rHeadingClick.failed_step.code, "action_failed")

    const rHeadingFocus = await ag.invoke("act", { steps: [{ ref: "hdr-static", action: "focus", args: [] }] })
    assert.equal(rHeadingFocus.ok, false)
    assert.equal(rHeadingFocus.failed_step.code, "action_failed")

    const rHeadingScroll = await ag.invoke("act", { steps: [{ ref: "hdr-static", action: "scrollIntoView", args: [] }] })
    assert.equal(rHeadingScroll.ok, true)
  }
  assert.equal(customCommitCalls, 1, "custom onCommit must only run for the valid scrollIntoView action")

  manager.dispose()
})

test("PR-06: Agent revalidates policy changes, target deletion/same-key recreation, and reads latest values on multi-step expect", async () => {
  const { document } = createMockEnv({ width: 900, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 0, top: 0, right: 900, bottom: 600 }
  canvas.offsetWidth = 900
  canvas.offsetHeight = 600
  document.body.appendChild(root)
  root.appendChild(canvas)

  let counter = 0
  let step2Policy = "Allow"
  let confirmNode = {
    stable_key: "btn-action",
    node_id: 5,
    virtual_id: 1,
    role: "Button",
    label: "Deploy Staging",
    policy_kind: "Confirm",
    confirmation_prompt: "Deploy to staging?",
    disabled: false,
    bounds_in_surface: { x: 10, y: 10, w: 140, h: 36 },
  }
  let includeConfirmNode = true

  const state = { root, isHumanEditing: () => false, disposed: false }
  const manager = createAccessibilityOverlay(state, { active: true })
  manager.attach(canvas, () => {
    const list = [
      {
        stable_key: "btn-inc",
        node_id: 5,
        virtual_id: 10,
        role: "Button",
        label: "Increment",
        policy_kind: "Allow",
        bounds_in_surface: { x: 10, y: 60, w: 100, h: 32 },
      },
      {
        stable_key: "status-count",
        node_id: 5,
        virtual_id: 11,
        role: "Status",
        label: "Count",
        value: `count=${counter}`,
        policy_kind: "Allow",
        bounds_in_surface: { x: 120, y: 60, w: 120, h: 32 },
      },
      {
        stable_key: "btn-step2",
        node_id: 5,
        virtual_id: 12,
        role: "Button",
        label: "Follow-up",
        policy_kind: step2Policy,
        bounds_in_surface: { x: 250, y: 60, w: 120, h: 32 },
      },
    ]
    if (includeConfirmNode) list.push({ ...confirmNode })
    return list
  })
  manager.refresh()

  let onAllowHook = null
  const committed = []
  const adapter = createCanvasAgentAdapter(manager, {
    async allow(req) {
      if (req.reason === "confirm" && typeof onAllowHook === "function") {
        await onAllowHook(req)
      }
      return true
    },
    onCommit(target, step) {
      committed.push({ key: target.stable_key, action: step.action, backend_node_id: target.backend_node_id })
      if (target.stable_key === "btn-inc") {
        counter++
        step2Policy = "Confirm"
      }
      return { committed: true }
    },
  })
  const agent = createAgent(state, adapter)

  // 1. Policy degrades Confirm -> Deny while waiting for approval.
  onAllowHook = () => { confirmNode.policy_kind = "Deny" }
  const rToDeny = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rToDeny.ok, false)
  assert.equal(rToDeny.failed_step.code, "policy_denied")
  assert.equal(committed.length, 0)

  // 2. Policy degrades Confirm -> Hidden while waiting for approval.
  confirmNode.policy_kind = "Confirm"
  onAllowHook = () => { confirmNode.policy_kind = "Hidden" }
  const rToHidden = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rToHidden.ok, false)
  assert.ok(rToHidden.failed_step.code === "stale_ref" || rToHidden.failed_step.code === "target_not_found")
  assert.equal(committed.length, 0)

  // 3. Target becomes disabled while waiting for approval.
  confirmNode.policy_kind = "Confirm"
  onAllowHook = () => { confirmNode.disabled = true }
  const rToDisabled = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rToDisabled.ok, false)
  assert.equal(rToDisabled.failed_step.code, "action_failed")
  assert.equal(committed.length, 0)

  // 4. Confirmation prompt materially changes while waiting for approval.
  confirmNode.disabled = false
  confirmNode.confirmation_prompt = "Deploy to staging?"
  onAllowHook = () => { confirmNode.confirmation_prompt = "Deploy to PRODUCTION?" }
  const rPromptChanged = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rPromptChanged.ok, false)
  assert.equal(rPromptChanged.failed_step.code, "approval_denied")
  assert.equal(committed.length, 0)

  // 5. Target deleted while waiting for approval.
  confirmNode.confirmation_prompt = "Deploy to staging?"
  onAllowHook = () => { includeConfirmNode = false }
  const rDeleted = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rDeleted.ok, false)
  assert.equal(rDeleted.failed_step.code, "stale_ref")
  assert.equal(committed.length, 0)

  // 6. Target deleted and recreated with the SAME stable_key & backend_node_id while waiting for approval.
  includeConfirmNode = true
  manager.refresh()
  onAllowHook = () => {
    includeConfirmNode = false
    manager.refresh()
    includeConfirmNode = true
    manager.refresh()
  }
  const rRecreated = await agent.invoke("act", { steps: [{ ref: "btn-action", action: "click", args: [] }] })
  assert.equal(rRecreated.ok, false)
  assert.equal(rRecreated.failed_step.code, "stale_ref")
  assert.equal(committed.length, 0)

  // 7. Multi-step act: step 0 mutates state -> step 1 expect reads LATEST value; step 2 escalated Allow->Confirm is rejected.
  onAllowHook = null
  const rMulti = await agent.invoke("act", {
    steps: [
      { ref: "btn-inc", action: "click", args: [] },
      { ref: "status-count", action: "expect", args: [] },
    ],
  })
  assert.equal(rMulti.ok, true)
  assert.equal(rMulti.values["status-count"], "count=1")

  // Reset step2Policy to Allow, then step 0 flips it to Confirm before step 1 commits -> must reject with approval_denied.
  step2Policy = "Allow"
  const rEscalated = await agent.invoke("act", {
    steps: [
      { ref: "btn-inc", action: "click", args: [] },
      { ref: "btn-step2", action: "click", args: [] },
    ],
  })
  assert.equal(rEscalated.ok, false)
  assert.equal(rEscalated.failed_step.index, 1)
  assert.equal(rEscalated.failed_step.code, "approval_denied")

  manager.dispose()
})

test("PR-01: ARIA overlay and Canvas Agent enforce nested-scroll world bounds, Hidden exclusion, and Deny/Confirm/disabled guards at runtime", async () => {
  const { document } = createMockEnv({ width: 800, height: 600 })
  const root = document.createElement("div")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 0, top: 0, right: 800, bottom: 600 }
  canvas.offsetWidth = 800
  canvas.offsetHeight = 600
  document.body.appendChild(root)
  root.appendChild(canvas)

  // Simulate SceneCore nested scroll world-coordinate projection:
  // OuterScroll(10,20)+tx(5,10)-scroll(15,25)=(0,5)
  // InnerScroll(40,50)+tx(2,3)-scroll(10,innerScrollY) => clip y=[58, 258]
  // Host(20,30)+tx(4,6) => world origin (56, 94 - innerScrollY)
  let innerScrollY = 8
  const rawItems = [
    {
      stable_key: "btn-allow-v0",
      node_id: 4,
      virtual_id: 0,
      role: "Button",
      label: "Allow Zero",
      flags: VAX_FLAG_CLICKABLE,
      policy_kind: "Allow",
      local_bounds: { x: 8, y: 12, w: 60, h: 24 },
    },
    {
      stable_key: "btn-confirm",
      node_id: 4,
      virtual_id: 2,
      role: "Button",
      label: "Confirm Action",
      flags: VAX_FLAG_CLICKABLE | (1 << 4),
      policy_kind: "Confirm",
      confirmation_prompt: "Confirm action?",
      local_bounds: { x: 8, y: 40, w: 60, h: 24 },
    },
    {
      stable_key: "btn-deny",
      node_id: 4,
      virtual_id: 3,
      role: "Button",
      label: "Deny Action",
      flags: VAX_FLAG_CLICKABLE | (2 << 4),
      policy_kind: "Deny",
      local_bounds: { x: 8, y: 68, w: 60, h: 24 },
    },
    {
      stable_key: "secret-hidden",
      node_id: 4,
      virtual_id: 4,
      role: "Text",
      label: "Hidden Secret",
      flags: VAX_FLAG_CLICKABLE | (3 << 4),
      policy_kind: "Hidden",
      local_bounds: { x: 8, y: 96, w: 60, h: 24 },
    },
    {
      stable_key: "btn-disabled",
      node_id: 4,
      virtual_id: 5,
      role: "Button",
      label: "Disabled Action",
      flags: VAX_FLAG_CLICKABLE | VAX_FLAG_DISABLED,
      policy_kind: "Allow",
      disabled: true,
      local_bounds: { x: 80, y: 12, w: 60, h: 24 },
    },
  ]

  const exportWebVirtualAx = () => {
    const clipTop = 58
    const clipBottom = 258
    const hostX = 56
    const hostY = 94 - innerScrollY
    return rawItems
      .filter(it => decodeVirtualAxPolicy(it.flags) !== "Hidden" && it.policy_kind !== "Hidden")
      .map(it => {
        const bounds = {
          x: hostX + it.local_bounds.x,
          y: hostY + it.local_bounds.y,
          w: it.local_bounds.w,
          h: it.local_bounds.h,
        }
        return {
          ...it,
          backend_node_id: encodeVirtualAxBackendId(it.node_id, it.virtual_id).toString(),
          bounds_in_surface: bounds,
        }
      })
      .filter(it => it.bounds_in_surface.w > 0 && it.bounds_in_surface.h > 0 &&
        it.bounds_in_surface.y < clipBottom && (it.bounds_in_surface.y + it.bounds_in_surface.h) > clipTop)
  }

  const dispatched = []
  const state = { root, isHumanEditing: () => false, disposed: false }
  const manager = createAccessibilityOverlay(state, {
    active: true,
    onAction(ev) {
      dispatched.push({ key: ev.stable_key, action: ev.action, bid: ev.backend_node_id })
    },
  })
  manager.attach(canvas, exportWebVirtualAx)
  manager.refresh()

  // 1. Nested scroll world coordinates projected onto ARIA overlay DOM elements; Hidden omitted.
  const allowEl = manager.getElementByKey("btn-allow-v0")
  assert.ok(allowEl, "Allow vid==0 item projected into ARIA overlay")
  assert.equal(allowEl.style.left, "64px")
  assert.equal(allowEl.style.top, "98px")
  assert.equal(allowEl.style.width, "60px")
  assert.equal(allowEl.style.height, "24px")
  assert.equal(manager.getElementByKey("secret-hidden"), null, "Hidden item must not be projected into ARIA overlay")

  // 2. Agent observe/act enforces Hidden, Deny, unapproved Confirm, and disabled guards; Allow vid==0 succeeds.
  const agent = createAgent(state, createCanvasAgentAdapter(manager, { allow: () => false }))
  const snap = await agent.invoke("snapshot")
  assert.equal(snap.ok, true)
  const snapKeys = snap.entries.map(e => e.stable_key)
  assert.ok(snapKeys.includes("btn-allow-v0"))
  assert.ok(!snapKeys.includes("secret-hidden"), "Hidden item must be absent from Agent snapshot")

  const rAllow = await agent.invoke("act", { steps: [{ ref: "btn-allow-v0", action: "click", args: [] }] })
  assert.equal(rAllow.ok, true)
  assert.equal(dispatched.length, 1)
  assert.deepEqual(decodeVirtualAxBackendId(dispatched[0].bid), { node_id: 4, virtual_id: 0 })

  const rDeny = await agent.invoke("act", { steps: [{ ref: "btn-deny", action: "click", args: [] }] })
  assert.equal(rDeny.ok, false)
  assert.equal(rDeny.failed_step.code, "policy_denied")

  const rConfirm = await agent.invoke("act", { steps: [{ ref: "btn-confirm", action: "click", args: [] }] })
  assert.equal(rConfirm.ok, false)
  assert.equal(rConfirm.failed_step.code, "approval_denied")

  const rDisabled = await agent.invoke("act", { steps: [{ ref: "btn-disabled", action: "click", args: [] }] })
  assert.equal(rDisabled.ok, false)
  assert.equal(rDisabled.failed_step.code, "action_failed")

  const rHidden = await agent.invoke("act", { steps: [{ ref: "secret-hidden", action: "click", args: [] }] })
  assert.equal(rHidden.ok, false)
  assert.ok(rHidden.failed_step.code === "stale_ref" || rHidden.failed_step.code === "target_not_found")
  assert.equal(dispatched.length, 1, "blocked Deny/Confirm/disabled/Hidden actions must not dispatch")

  // 3. InnerScroll clipping removes btn-allow-v0 from overlay even while world y (26..50) is inside top-level viewport.
  innerScrollY = 80
  manager.refresh()
  assert.equal(manager.getElementByKey("btn-allow-v0"), null, "item clipped by InnerScroll must be removed from ARIA overlay")

  manager.dispose()
})

test("PR-05: refresh synchronizes semantic focus transitions (A -> B) to virtual focus and mirror DOM while preserving dedup, clearing, and external focus rules", () => {
  const { document } = createMockEnv({ width: 1000, height: 600 })
  const docListeners = new Map()
  document.addEventListener = (type, fn) => {
    let set = docListeners.get(type)
    if (!set) { set = new Set(); docListeners.set(type, set) }
    set.add(fn)
  }
  document.removeEventListener = (type, fn) => {
    docListeners.get(type)?.delete(fn)
  }

  const root = document.createElement("div")
  const nativeBtn = document.createElement("button")
  const canvas = document.createElement("canvas")
  canvas._rect = { left: 20, top: 30, right: 620, bottom: 430 }
  canvas.offsetWidth = 600
  canvas.offsetHeight = 400
  document.body.appendChild(root)
  root.appendChild(nativeBtn)
  root.appendChild(canvas)

  const focusActions = []
  const focusChanges = []
  const manager = createAccessibilityOverlay(
    { root, isHumanEditing: () => false, disposed: false },
    {
      active: true,
      focusScopeRoot: root,
      onAction(payload) {
        if (payload.action === "focus") focusActions.push(payload.stable_key)
      },
      onFocusChange(meta) {
        focusChanges.push(meta ? meta.stable_key : null)
      },
    },
  )

  let descriptors = [
    { stable_key: "btn-a", node_id: 1, virtual_id: 1, role: "Button", label: "A", flags: VAX_FLAG_FOCUSED, bounds_in_surface: { x: 10, y: 15, w: 80, h: 30 } },
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.attach(canvas, () => descriptors)
  manager.refresh()

  // Initial semantic focus on A syncs virtual focus, focus rect, and mirror DOM activeElement.
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-a")
  assert.deepEqual(manager.getFocusRect(), { x: 30, y: 45, w: 80, h: 30 })
  assert.equal(document.activeElement, manager.getElementByKey("btn-a"))
  assert.deepEqual(focusChanges, ["btn-a"])
  assert.deepEqual(focusActions, [], "semantic refresh sync must not bounce focus action back to host")

  // dispatchSemanticAction("focus") deduplication holds for already-focused node A.
  assert.equal(manager.dispatchSemanticAction("btn-a", "focus"), true)
  assert.deepEqual(focusActions, [])
  assert.deepEqual(focusChanges, ["btn-a"])

  // Semantic tree switches reported focus from A to B.
  descriptors = [
    { stable_key: "btn-a", node_id: 1, virtual_id: 1, role: "Button", label: "A", bounds_in_surface: { x: 10, y: 15, w: 80, h: 30 } },
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: true, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()

  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")
  assert.deepEqual(manager.getFocusRect(), { x: 140, y: 75, w: 90, h: 34 })
  assert.equal(document.activeElement, manager.getElementByKey("btn-b"))
  assert.deepEqual(focusChanges, ["btn-a", "btn-b"])
  assert.deepEqual(focusActions, [])

  // Programmatic focus to C emits strictly one focus action; repeated call is deduplicated.
  assert.equal(manager.dispatchSemanticAction("btn-c", "focus"), true)
  assert.equal(manager.dispatchSemanticAction("btn-c", "focus"), true)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")
  assert.equal(document.activeElement, manager.getElementByKey("btn-c"))
  assert.deepEqual(focusActions, ["btn-c"])
  assert.deepEqual(focusChanges, ["btn-a", "btn-b", "btn-c"])

  // If semantic tree reports multiple focused nodes in one frame, at most one virtual focus is active (first valid wins),
  // and both overlay snapshot and Agent adapter snapshot normalize fragment.focused to the single active focus.
  descriptors = [
    { stable_key: "btn-a", node_id: 1, virtual_id: 1, role: "Button", label: "A", focused: true, disabled: true, bounds_in_surface: { x: 10, y: 15, w: 80, h: 30 } },
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: true, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: true, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  const multiSnap = manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")
  assert.equal(document.activeElement, manager.getElementByKey("btn-b"))
  assert.equal(manager.getMetrics().focusedKey, "btn-b")
  assert.deepEqual(
    multiSnap.map(item => [item.stable_key, item.focused]),
    [["btn-a", false], ["btn-b", true], ["btn-c", false]],
  )
  const agentAdapter = createCanvasAgentAdapter(manager)
  assert.deepEqual(
    agentAdapter.snapshot().entries.map(item => [item.stable_key, item.focused]),
    [["btn-a", false], ["btn-b", true], ["btn-c", false]],
  )

  // Disabling the currently focused node (even if still flagged focused) clears virtual focus AND blurs its mirror DOM node,
  // allowing clean DOM .focus() re-focus once re-enabled.
  const btnBEl = manager.getElementByKey("btn-b")
  descriptors = [
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: true, disabled: true, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  const disabledSnap = manager.refresh()
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)
  assert.notEqual(document.activeElement, btnBEl)
  assert.deepEqual(disabledSnap.map(item => [item.stable_key, item.focused]), [["btn-b", false], ["btn-c", false]])

  descriptors = [
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: false, disabled: false, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  assert.notEqual(document.activeElement, btnBEl)
  btnBEl.focus()
  assert.equal(document.activeElement, btnBEl)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")

  // Making the focused node non-focusable clears virtual focus AND blurs its mirror DOM node,
  // and restoring focusable: true allows DOM .focus() re-focus.
  descriptors = [
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: true, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  const btnCEl = manager.getElementByKey("btn-c")
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")
  assert.equal(document.activeElement, btnCEl)
  descriptors = [
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: true, focusable: false, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)
  assert.notEqual(document.activeElement, btnCEl)

  descriptors = [
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: false, focusable: true, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  btnCEl.focus()
  assert.equal(document.activeElement, btnCEl)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")

  // Explicit semantic focus clear (focused: true -> false with no focused node in the frame) clears virtual focus and blurs mirror DOM.
  descriptors = [
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: true, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")
  assert.equal(document.activeElement, manager.getElementByKey("btn-c"))
  const beforeSemanticClearLen = focusChanges.length
  descriptors = [
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: false, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  const clearedSnap = manager.refresh()
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)
  assert.notEqual(document.activeElement, manager.getElementByKey("btn-c"))
  assert.deepEqual(focusChanges.slice(beforeSemanticClearLen), [null])
  assert.deepEqual(clearedSnap.map(item => [item.stable_key, item.focused]), [["btn-c", false]])

  // Deleting focused node A while B becomes focused in the same frame must transition A -> B with no spurious intermediate null.
  descriptors = [
    { stable_key: "btn-a", node_id: 1, virtual_id: 1, role: "Button", label: "A", focused: true, bounds_in_surface: { x: 10, y: 15, w: 80, h: 30 } },
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-a")
  assert.equal(document.activeElement, manager.getElementByKey("btn-a"))
  const beforeDeleteReplaceLen = focusChanges.length
  descriptors = [
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: true, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")
  assert.equal(document.activeElement, manager.getElementByKey("btn-b"))
  assert.deepEqual(focusChanges.slice(beforeDeleteReplaceLen), ["btn-b"])

  // Deleting the focused node (with no replacement) clears virtual focus.
  descriptors = []
  manager.refresh()
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)

  // External native DOM focus clears semantic-synced virtual focus AND subsequent refresh() with unchanged semantic focus
  // must not steal DOM focus back; later semantic focus change to a different node (btn-c) syncs normally.
  descriptors = [
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", focused: true, bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-b")
  assert.equal(document.activeElement, manager.getElementByKey("btn-b"))

  nativeBtn.focus()
  for (const fn of [...(docListeners.get("focusin") ?? [])]) fn({ type: "focusin", target: nativeBtn })
  assert.equal(document.activeElement, nativeBtn)
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)

  // Regular next-frame refresh with unchanged semantic focus on btn-b must preserve external native focus.
  const unchangedSnap = manager.refresh()
  assert.equal(document.activeElement, nativeBtn)
  assert.equal(manager.getFocusedNode(), null)
  assert.equal(manager.getFocusRect(), null)
  assert.deepEqual(unchangedSnap.map(item => [item.stable_key, item.focused]), [["btn-b", false], ["btn-c", false]])

  // When semantic tree actively transitions reported focus to btn-c, refresh() syncs to btn-c.
  descriptors = [
    { stable_key: "btn-b", node_id: 1, virtual_id: 2, role: "Button", label: "B", bounds_in_surface: { x: 120, y: 45, w: 90, h: 34 } },
    { stable_key: "btn-c", node_id: 1, virtual_id: 3, role: "Button", label: "C", focused: true, bounds_in_surface: { x: 240, y: 80, w: 100, h: 36 } },
  ]
  manager.refresh()
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")
  assert.equal(document.activeElement, manager.getElementByKey("btn-c"))

  // Self-drawn IME proxy textarea focus must not be stolen back by refresh() during composition.
  const imeProxy = document.createElement("textarea")
  imeProxy.setAttribute("data-kova-ime-proxy", "true")
  root.appendChild(imeProxy)
  imeProxy.focus()
  for (const fn of [...(docListeners.get("focusin") ?? [])]) fn({ type: "focusin", target: imeProxy })
  manager.refresh()
  assert.equal(document.activeElement, imeProxy)
  assert.equal(manager.getFocusedNode()?.stable_key, "btn-c")

  manager.dispose()
})
