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

  // 1. snapshot() and query() must omit Hidden nodes while exposing Allow/Confirm/Deny with 64-bit IDs.
  const snap = await agent.invoke("snapshot")
  assert.equal(snap.ok, true)
  assert.equal(snap.entries.some(e => e.ref === "secret-token"), false, "Hidden node must never appear in snapshot")
  assert.equal(snap.entries.find(e => e.ref === "btn-build")?.backend_node_id, encodeVirtualAxBackendId(10, 1).toString())

  const q = await agent.invoke("query", { kind: "Button" })
  assert.equal(q.ok, true)
  assert.deepEqual(q.entries.map(e => e.ref), ["btn-build", "btn-deploy", "btn-delete"])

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
