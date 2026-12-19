import assert from "node:assert/strict"
import {readFileSync} from "node:fs"
import test from "node:test"
import {gzipSync} from "node:zlib"
import {createAgent, registerWebMcpTools} from "../../web/runtime/kova-ui-agent.mjs"
import {createCanvasRoot, attachWebGpuCanvas, loadVirtualAccessibility, dispose} from "../../web/runtime/kova-ui-canvas.mjs"

class KovaEvent {
  constructor(type, {bubbles = true} = {}) {
    this.type = type
    this.bubbles = bubbles
    this.target = null
    this.currentTarget = null
    this.defaultPrevented = false
    this.stopped = false
  }

  preventDefault() {
    this.defaultPrevented = true
  }

  stopPropagation() {
    this.stopped = true
  }
}

class DOMNode {
  constructor(document, nodeType) {
    this.ownerDocument = document
    this.nodeType = nodeType
    this.parentNode = null
    this.childNodes = []
    this.listeners = Object.create(null)
  }

  get textContent() {
    return ""
  }

  set textContent(value) {
    for (const child of [...this.childNodes]) this.removeChild(child)
    if (String(value) !== "") this.appendChild(this.ownerDocument.createTextNode(String(value)))
  }

  get firstChild() { return this.childNodes[0] ?? null }

  get parentElement() { return this.parentNode?.nodeType === 1 ? this.parentNode : null }

  contains(node) {
    for (; node; node = node.parentNode) if (node === this) return true
    return false
  }

  compareDocumentPosition(other) {
    const ordered = []
    const visit = node => {
      ordered.push(node)
      for (const child of node.childNodes) visit(child)
    }
    visit(this.ownerDocument)
    return ordered.indexOf(other) > ordered.indexOf(this) ? 4 : 2
  }

  get nextSibling() {
    const siblings = this.parentNode?.childNodes
    return siblings?.[siblings.indexOf(this) + 1] ?? null
  }

  appendChild(child) {
    return this.insertBefore(child, null)
  }

  insertBefore(child, reference) {
    if (child.parentNode) child.parentNode.removeChild(child)
    const at = reference == null ? this.childNodes.length : this.childNodes.indexOf(reference)
    if (at < 0) throw new Error("insertBefore reference is not a child")
    this.childNodes.splice(at, 0, child)
    child.parentNode = this
    return child
  }

  removeChild(child) {
    const at = this.childNodes.indexOf(child)
    if (at < 0) throw new Error("removeChild target is not a child")
    this.childNodes.splice(at, 1)
    child.parentNode = null
    return child
  }

  addEventListener(type, listener, capture = false) {
    ;(this.listeners[type] ??= []).push({listener, capture})
  }

  removeEventListener(type, listener, capture = false) {
    const list = this.listeners[type]
    if (!list) return
    const at = list.findIndex(entry => entry.listener === listener && entry.capture === capture)
    if (at >= 0) list.splice(at, 1)
  }

  dispatchEvent(event) {
    event.target ??= this
    const path = []
    for (let node = this; node; node = node.parentNode) path.push(node)
    const notify = (nodes, capture) => {
      for (const node of nodes) {
        event.currentTarget = node
        for (const entry of [...(node.listeners[event.type] ?? [])]) {
          if (entry.capture === capture) entry.listener.call(node, event)
        }
        if (event.stopped) break
      }
    }
    notify([...path].reverse(), true)
    if (!event.stopped) notify(event.bubbles ? path : [this], false)
    return !event.defaultPrevented
  }
}

class DOMText extends DOMNode {
  constructor(document, data) {
    super(document, 3)
    this.data = String(data)
  }

  get nodeValue() {
    return this.data
  }

  get textContent() {
    return this.data
  }

  set textContent(value) {
    this.data = String(value)
  }
}

class DOMComment extends DOMNode {
  constructor(document, data) {
    super(document, 8)
    this.data = String(data)
  }

  get nodeValue() {
    return this.data
  }

  get textContent() {
    return this.data
  }
}

class DOMElement extends DOMNode {
  constructor(document, tagName) {
    super(document, 1)
    this.tagName = String(tagName).toUpperCase()
    this.attributes = new Map()
    this.style = {
      transform: "", opacity: "",
      setProperty(name, value) {
        this[name.replace(/-([a-z])/g, (_, letter) => letter.toUpperCase())] = value
      },
    }
    this.scrollTop = 0
    this.scrollLeft = 0
    this._class = ""
    this._value = ""
  }

  get className() {
    return this._class
  }

  set className(value) {
    this._class = String(value)
    this.attributes.set("class", this._class)
  }

  get textContent() {
    return this.childNodes.filter(child => child.nodeType !== 8).map(child => child.textContent).join("")
  }

  set textContent(value) {
    for (const child of [...this.childNodes]) this.removeChild(child)
    if (String(value) !== "") this.appendChild(this.ownerDocument.createTextNode(String(value)))
  }

  setAttribute(name, value) {
    name = String(name)
    value = String(value)
    this.attributes.set(name, value)
    if (name === "class") this._class = value
  }

  getAttribute(name) {
    name = String(name)
    return this.attributes.has(name) ? this.attributes.get(name) : null
  }

  removeAttribute(name) { this.attributes.delete(name) }

  querySelectorAll(selector) {
    const attribute = selector.slice(1, -1)
    return this.childNodes.flatMap(child => child.nodeType !== 1 ? [] : [
      ...(child.hasAttribute(attribute) ? [child] : []), ...child.querySelectorAll(selector),
    ])
  }

  getAttributeNames() {
    return [...this.attributes.keys()]
  }

  hasAttribute(name) {
    return this.attributes.has(String(name))
  }

  focus() {
    this.ownerDocument.activeElement = this
  }

  get value() {
    return this._value
  }

  set value(value) {
    this._value = String(value)
    this.selectionStart = this.selectionEnd = this._value.length
  }

  click() {
    return this.dispatchEvent(new KovaEvent("click"))
  }
}

class DOMDocument extends DOMNode {
  constructor() {
    super(null, 9)
    this.ownerDocument = this
    this.activeElement = null
  }

  createElement(tagName) {
    return new DOMElement(this, tagName)
  }

  createTextNode(data) {
    return new DOMText(this, data)
  }

  createComment(data) {
    return new DOMComment(this, data)
  }
}

const entities = {amp: "&", lt: "<", gt: ">", quot: '"', "#39": "'"}
const decodeEntities = value => value.replace(/&(amp|lt|gt|quot|#39);/g, (_, name) => entities[name])

function parseHTML(markup) {
  const document = new DOMDocument()
  const holder = document.createElement("div")
  document.appendChild(holder)
  const stack = [holder]
  const token = /<!--([\s\S]*?)-->|<\/([A-Za-z][\w:-]*)\s*>|<([A-Za-z][\w:-]*)((?:\s+[^\s=/>]+(?:\s*=\s*(?:"[^"]*"|'[^']*'|[^\s>]+))?)*)\s*(\/?)>|([^<]+)/g
  let match
  while ((match = token.exec(markup))) {
    const [, rawComment, closeTag, openTag, rawAttrs, selfClosing, rawText] = match
    const parent = stack.at(-1)
    if (rawComment !== undefined) {
      parent.appendChild(document.createComment(rawComment))
    } else if (closeTag) {
      if (stack.length > 1) stack.pop()
    } else if (openTag) {
      const element = document.createElement(openTag)
      const attributes = /([^\s=]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))?/g
      let attribute
      while ((attribute = attributes.exec(rawAttrs ?? ""))) {
        element.setAttribute(attribute[1], decodeEntities(attribute[2] ?? attribute[3] ?? attribute[4] ?? ""))
      }
      parent.appendChild(element)
      if (!selfClosing && !/^(?:img|input)$/i.test(openTag)) stack.push(element)
    } else if (rawText !== undefined) {
      parent.appendChild(document.createTextNode(decodeEntities(rawText)))
    }
  }
  return holder.childNodes.find(node => node.nodeType === 1) ?? holder
}

const allNodes = root => {
  const nodes = []
  const stack = [root]
  while (stack.length) {
    const node = stack.pop()
    nodes.push(node)
    for (let at = node.childNodes.length; at--;) stack.push(node.childNodes[at])
  }
  return nodes
}

function testRoot(root) {
  const state = createCanvasRoot(root)
  state.nodes = new Map(allNodes(root).filter(n => n.hasAttribute?.("data-kova-node"))
    .map(n => [n.getAttribute("data-kova-node"), n]))
  return state
}

test("agent reads and guarded writes preserve human focus, selection, and composition", async () => {
  const root = parseHTML(`<main data-kova-agent>
    <section data-kova-node="panel"><textarea data-kova-node="draft"></textarea></section>
    <input data-kova-node="input"><button data-kova-node="other">Other</button>
  </main>`)
  const state = testRoot(root)
  const document = root.ownerDocument
  const draft = state.nodes.get("draft")
  const input = state.nodes.get("input")
  const other = state.nodes.get("other")
  const entries = [{ref: "row1", label: "Virtual result"}]
  let compositionEnds = 0, commits = 0, queries = 0
  draft.addEventListener("compositionend", () => compositionEnds++)
  draft.value = "draft かな"
  draft.selectionStart = 2
  draft.selectionEnd = 6
  draft.focus()
  // Start before the optional agent bundle is loaded.
  draft.dispatchEvent(new KovaEvent("compositionstart"))
  const agent = await createAgent(state, {
    snapshot: () => entries,
    query(request) {
      queries++
      return request.closed ? entries : []
    },
    prepareAct: () => ({
      steps: [{
        ref: "row1",
        policy_kind: "Allow",
        commit() {
          commits++
          other.focus()
          input.value = "new value"
          const panel = state.nodes.get("panel")
          panel?.parentNode.removeChild(panel)
          state.nodes.delete("panel")
          return {value: true}
        },
      }],
    }),
    allow: ({reason}) => reason === "closed",
  })
  const request = {steps: [{ref: "row1", action: "press", args: []}]}
  const verifyDraft = active => {
    assert.equal(document.activeElement, active)
    assert.deepEqual([draft.selectionStart, draft.selectionEnd], [2, 6])
    assert.equal(draft.value, "draft かな")
    assert.equal(draft.parentNode, state.nodes.get("panel"))
    assert.equal(compositionEnds, 0)
    assert.equal(commits, 0)
  }
  assert.equal((await agent.act(request)).failed_step.code, "human_editing")
  assert.deepEqual(await agent.query({closed: true}), entries)
  assert.deepEqual(await agent.query(), [])
  assert.equal(queries, 2)
  verifyDraft(draft)

  // A focus change alone does not release an active composition.
  other.focus()
  assert.equal((await agent.act(request)).failed_step.code, "human_editing")
  verifyDraft(other)
  draft.dispatchEvent(new KovaEvent("compositionend"))

  // A native input's selection is also protected outside composition.
  input.value = "another draft"
  input.selectionStart = 1
  input.selectionEnd = 4
  input.focus()
  assert.equal((await agent.act(request)).failed_step.code, "human_editing")
  assert.deepEqual(await agent.snapshot(), entries)
  assert.equal(document.activeElement, input)
  assert.deepEqual([input.value, input.selectionStart, input.selectionEnd], ["another draft", 1, 4])
  assert.equal(compositionEnds, 1)

  other.focus()
  assert.equal((await agent.act(request)).ok, true)
  assert.equal(commits, 1)
  assert.equal(state.nodes.get("panel"), undefined)
  state.dispose()
  assert.ok(Object.values(document.listeners).every(list => list.length === 0))
})

test("agent operations restore focus and selection for every human-focused control", async () => {
  const root = parseHTML(`<main>
    <button data-kova-node="human">Human</button>
    <a data-kova-node="link" href="/docs">Link</a>
    <input data-kova-node="edit">
    <button data-kova-node="steal">Steal</button>
    <section data-kova-node="panel"></section>
  </main>`)
  const state = testRoot(root)
  const document = root.ownerDocument
  const human = state.nodes.get("human")
  const link = state.nodes.get("link")
  const edit = state.nodes.get("edit")
  const steal = state.nodes.get("steal")
  let commits = 0, reads = 0
  const stealFocus = () => steal.focus()
  const agent = await createAgent(state, {
    snapshot() {
      reads++
      stealFocus()
    },
    query() {
      reads++
      stealFocus()
    },
    prepareAct: () => ({
      steps: [{
        ref: "row",
        policy_kind: "Allow",
        commit() {
          commits++
          stealFocus()
          edit.value = "agent text"
          const panel = state.nodes.get("panel")
          panel?.parentNode.removeChild(panel)
          state.nodes.delete("panel")
          return {value: "done"}
        },
      }],
    }),
  })
  const request = {steps: [{ref: "row", action: "press", args: []}]}
  human.focus()
  let receipt = await agent.act(request)
  assert.equal(receipt.ok, true)
  assert.equal(receipt.values.row, "done")
  assert.equal(document.activeElement, human)
  assert.equal(commits, 1)
  assert.equal(state.nodes.get("panel"), undefined)

  link.selectionStart = 1
  link.selectionEnd = 3
  link.focus()
  receipt = await agent.act(request)
  assert.equal(receipt.ok, true)
  assert.equal(document.activeElement, link)
  assert.deepEqual([link.selectionStart, link.selectionEnd], [1, 3])

  edit.value = "human draft"
  edit.selectionStart = 2
  edit.selectionEnd = 5
  edit.focus()
  await agent.snapshot()
  assert.equal(reads, 1)
  assert.equal(document.activeElement, edit)
  assert.deepEqual([edit.selectionStart, edit.selectionEnd], [2, 5])

  link.dispatchEvent(new KovaEvent("compositionstart"))
  link.focus()
  await agent.query()
  assert.equal(reads, 2)
  assert.equal(document.activeElement, link)
  assert.equal((await agent.act(request)).failed_step.code, "human_editing")
  assert.equal(document.activeElement, link)
  link.dispatchEvent(new KovaEvent("compositionend"))
  assert.equal(commits, 2)
  state.dispose()
})

test("WebMCP requires explicit authorization and rechecks editing after approval", async () => {
  const root = parseHTML(`<main data-kova-agent><input data-kova-node="edit"></main>`)
  const document = root.ownerDocument
  const tools = new Map()
  document.modelContext = {
    async registerTool(tool, {signal}) {
      tools.set(tool.name, tool)
      signal.addEventListener("abort", () => tools.delete(tool.name))
    },
  }
  const state = testRoot(root)
  const edit = state.nodes.get("edit")
  const request = {steps: [{ref: "save", action: "press", args: []}]}
  let commits = 0, reads = 0
  let saveEnabled = true
  const agent = await createAgent(state, {
    snapshot: () => ++reads,
    query: () => ++reads,
    commands: ({text}) => ({commands: saveEnabled && text === "save" ? [{id: "save"}] : []}),
    prepareAct: () => ({
      steps: [{
        ref: "save", policy_kind: "Confirm", confirmation_prompt: "Save changes?",
        commit: () => ({value: ++commits}),
      }],
    }),
  })
  assert.equal(tools.size, 0)
  assert.equal((await agent.act(request)).failed_step.code, "approval_denied")
  assert.deepEqual(await agent.query({closed: true}), {ok: false, code: "approval_denied"})
  await assert.rejects(registerWebMcpTools(agent), /requires an explicit allow/)
  assert.equal(tools.size, 0)

  let approve, awaitingConfirmation, confirmImmediately = false
  const confirmation = new Promise(resolve => { awaitingConfirmation = resolve })
  const gates = []
  const unregister = await registerWebMcpTools(agent, {
    allow(details) {
      gates.push([details.operation, details.reason])
      if (details.reason === "external") return details.operation !== "snapshot"
      if (details.reason === "closed") return false
      assert.equal(details.prompt, "Save changes?")
      assert.equal(details.ref, "save")
      if (confirmImmediately) return true
      return new Promise(resolve => {
        approve = resolve
        awaitingConfirmation()
      })
    },
  })
  assert.deepEqual([...tools.keys()], ["kova_snapshot", "kova_query", "kova_act", "kova_commands"])
  assert.equal(tools.get("kova_act").annotations.consequentialHint, true)
  assert.equal(tools.get("kova_snapshot").annotations.readOnlyHint, true)
  assert.equal(tools.get("kova_query").annotations.untrustedContentHint, true)
  assert.equal(tools.get("kova_query").annotations.readOnlyHint, false)
  assert.deepEqual(await tools.get("kova_snapshot").execute({}), {ok: false, code: "policy_denied"})
  assert.deepEqual(await tools.get("kova_query").execute({closed: true}), {ok: false, code: "approval_denied"})
  assert.equal(reads, 0)
  const pending = tools.get("kova_act").execute(request)
  await confirmation
  const query = tools.get("kova_query").execute({})
  await Promise.resolve()
  assert.equal(reads, 0)
  edit.value = "draft"
  edit.selectionStart = 0
  edit.selectionEnd = 2
  edit.focus()
  edit.dispatchEvent(new KovaEvent("compositionstart"))
  approve(true)
  assert.equal((await pending).failed_step.code, "human_editing")
  assert.equal(await query, 1)
  assert.equal(document.activeElement, edit)
  assert.deepEqual([edit.selectionStart, edit.selectionEnd], [0, 2])
  assert.equal(commits, 0)
  edit.dispatchEvent(new KovaEvent("compositionend"))
  assert.deepEqual(gates, [
    ["snapshot", "external"], ["query", "external"], ["query", "closed"],
    ["act", "external"], ["act", "confirm"], ["query", "external"],
  ])
  const act = tools.get("kova_act")
  confirmImmediately = true
  root.focus()
  const receipt = await act.execute(request)
  assert.equal(receipt.ok, true)
  assert.deepEqual(receipt.steps, [{index: 0, ref: "save", action: "press", committed: true}])
  assert.equal(commits, 1)
  const commands = tools.get("kova_commands")
  assert.equal(commands.annotations.readOnlyHint, true)
  assert.deepEqual(await commands.execute({text: "save"}), {commands: [{id: "save"}]})
  saveEnabled = false
  assert.deepEqual(await commands.execute({text: "save"}), {commands: []})
  assert.deepEqual(await commands.execute({text: 7}), {ok: false, code: "invalid_structure"})
  assert.deepEqual(await tools.get("kova_query").execute({probe_closed: true}), {ok: false, code: "approval_denied"})
  unregister()
  assert.equal(tools.size, 0)
  assert.deepEqual(await act.execute(request), {ok: false, code: "cancelled"})
  state.dispose()
})

test("WebMCP accepts frozen closed queries after both approvals", async () => {
  const state = testRoot(parseHTML(`<main data-kova-agent></main>`))
  const agent = await createAgent(state, {
    snapshot: () => [],
    query: request => request,
    prepareAct: () => ({steps: []}),
  })
  const tools = new Map(), approvals = []
  const unregister = await registerWebMcpTools(agent, {
    modelContext: {registerTool: tool => tools.set(tool.name, tool)},
    allow({reason, request}) {
      approvals.push([reason, Object.freeze(request)])
      return true
    },
  })
  const query = tools.get("kova_query")
  for (const flags of [{closed: true}, {probe_closed: true}, {closed: false, probe_closed: true}]) {
    const original = {within: "Directory", from: 7, ...flags}
    const request = Object.freeze({...original})
    const result = await query.execute(request)
    assert.deepEqual(result, {...original, closed: true})
    assert.notEqual(result, request)
    assert.deepEqual(request, original)
    assert.deepEqual(approvals.splice(0), [["external", original], ["closed", original]])
  }
  unregister()
  state.dispose()
})

test("Confirm leases time out or cancel, restore preparation, and release the queue", async () => {
  const root = parseHTML(`<main><button data-kova-node="save">Save</button></main>`)
  const state = testRoot(root)
  const request = {steps: [{ref: "save", action: "press", args: []}]}
  let commits = 0, opened = false, restored = false, approvalSignal
  const prepare = (_, {signal}) => {
    signal.addEventListener("abort", () => { restored = true }, {once: true})
    return {
      steps: [{
        ref: "save",
        policy_kind: "Confirm",
        confirmation_prompt: "Save changes?",
        commit: () => ({value: ++commits}),
      }],
    }
  }
  const agent = await createAgent(state, {
    snapshot: () => [],
    query: () => [],
    prepareAct: prepare,
    approvalTimeoutMs: 0,
    allow({reason, signal}) {
      if (reason !== "confirm") return true
      opened = true
      approvalSignal = signal
      signal.addEventListener("abort", () => { opened = false }, {once: true})
      return new Promise(() => {})
    },
  })
  const expired = await agent.act(request)
  assert.deepEqual(expired.failed_step, {index: 0, code: "approval_expired"})
  assert.equal(opened, false)
  assert.equal(restored, true)
  assert.equal(approvalSignal.aborted, true)
  assert.equal(commits, 0)
  assert.deepEqual(await agent.query({text: "next"}), [])

  const tools = new Map()
  root.ownerDocument.modelContext = {
    async registerTool(tool, {signal}) {
      tools.set(tool.name, tool)
      signal.addEventListener("abort", () => tools.delete(tool.name))
    },
  }
  let abortRestored = false
  let startAbort
  const abortStarted = new Promise(resolve => { startAbort = resolve })
  const abortAllow = ({reason, signal}) => {
    if (reason !== "confirm") return true
    startAbort()
    signal.addEventListener("abort", () => { abortRestored = true }, {once: true})
    return new Promise(() => {})
  }
  const abortAgent = await createAgent(state, {
    snapshot: () => [],
    query: () => [],
    prepareAct: prepare,
    allow: abortAllow,
  })
  const unregister = await registerWebMcpTools(abortAgent, {allow: abortAllow})
  const abort = new AbortController()
  const pending = tools.get("kova_act").execute(request, {signal: abort.signal})
  await abortStarted
  abort.abort()
  assert.deepEqual((await pending).failed_step, {index: 0, code: "cancelled"})
  assert.equal(abortRestored, true)
  assert.deepEqual(await abortAgent.query({text: "next"}), [])
  unregister()
  state.dispose()
})

test("agent receipts reject stale refs and omit values for refs that expire", async () => {
  const root = parseHTML(`<main><button data-kova-node="save">Save</button></main>`)
  const state = testRoot(root)
  const live = new Set(["first", "second"])
  let commits = 0
  const agent = await createAgent(state, {
    snapshot: () => [],
    query: () => [],
    isLive: ref => live.has(ref),
    prepareAct: request => ({
      steps: request.steps.map(step => ({
        ref: step.ref,
        policy_kind: "Allow",
        commit() {
          commits++
          if (step.ref === "second") live.delete("first")
          return {value: step.ref}
        },
      })),
    }),
  })
  const receipt = await agent.act({
    steps: [
      {ref: "first", action: "press", args: []},
      {ref: "second", action: "press", args: []},
    ],
  })
  assert.equal(receipt.ok, true)
  assert.deepEqual(receipt.steps.map(step => step.ref), ["first", "second"])
  assert.deepEqual(Object.entries(receipt.values), [["second", "second"]])

  const beforeStale = commits
  const stale = await agent.act({steps: [{ref: "missing", action: "press", args: []}]})
  assert.deepEqual(stale.failed_step, {index: 0, code: "stale_ref"})
  assert.equal(commits, beforeStale)

  live.add("first")
  const partial = await agent.act({
    steps: [
      {ref: "first", action: "press", args: []},
      {ref: "missing", action: "press", args: []},
    ],
  })
  assert.deepEqual(partial.failed_step, {index: 1, code: "stale_ref"})
  assert.deepEqual(Object.entries(partial.values), [["first", "first"]])
  assert.equal(commits, beforeStale + 1)

  live.add("approval")
  let approvedCommits = 0
  const approvalAgent = await createAgent(state, {
    snapshot: () => [],
    query: () => [],
    isLive: ref => live.has(ref),
    prepareAct: () => ({
      steps: [{
        ref: "approval",
        policy_kind: "Confirm",
        confirmation_prompt: "Approve?",
        commit: () => ({value: ++approvedCommits}),
      }],
    }),
    allow({reason}) {
      if (reason === "confirm") live.delete("approval")
      return true
    },
  })
  const expiredDuringApproval = await approvalAgent.act({
    steps: [{ref: "approval", action: "press", args: []}],
  })
  assert.deepEqual(expiredDuringApproval.failed_step, {index: 0, code: "stale_ref"})
  assert.equal(approvedCommits, 0)
  state.dispose()
})

test("WebGPU canvas follows backing size and the mount lifecycle", () => {
  const root = parseHTML('<div><canvas data-kova-node="canvas"></canvas></div>')
  const canvas = root.firstChild
  const configuration = {device: {limits: {maxTextureDimension2D: 4096}}, format: "bgra8unorm"}
  let configured = null, releases = 0
  const context = {
    configure(config) { configured = config },
    unconfigure() { releases++; configured = null },
  }
  canvas.getContext = kind => {
    assert.equal(kind, "webgpu")
    return context
  }
  const state = createCanvasRoot(root)
  const gpu = attachWebGpuCanvas(state, canvas, configuration)
  assert.equal(gpu.context, context)
  assert.equal(configured, configuration)
  assert.equal(gpu.resize(12.1, 4000, 2), true)
  assert.deepEqual([canvas.width, canvas.height], [25, 4096])
  assert.equal(gpu.resize(12, 12, Number.NaN), false)
  assert.throws(() => attachWebGpuCanvas(state, canvas, configuration), /already has/)
  gpu.dispose()
  root.removeChild(canvas)
  assert.equal(canvas.parentNode, null)
  assert.equal(configured, null)
  assert.equal(gpu.resize(5, 5), false)
  gpu.dispose()
  assert.equal(releases, 1)
  assert.equal(attachWebGpuCanvas(state, canvas, configuration), null)

  root.appendChild(canvas)
  const remounted = attachWebGpuCanvas(state, canvas, configuration)
  assert.ok(remounted)
  gpu.dispose()
  assert.equal(configured, configuration)
  state.dispose()
  assert.equal(releases, 2)
})

test("WebGPU canvas ownership survives reparenting until release", () => {
  const [source, target] = parseHTML("<main><div><section><canvas></canvas></section></div><div></div></main>").childNodes
  const wrapper = source.firstChild
  const canvas = wrapper.firstChild
  const configuration = {device: {limits: {maxTextureDimension2D: 4096}}}
  let releases = 0
  canvas.getContext = () => ({configure() {}, unconfigure() { releases++ }})
  const sourceState = createCanvasRoot(source)
  const targetState = createCanvasRoot(target)
  const gpu = attachWebGpuCanvas(sourceState, canvas, configuration)

  source.appendChild(wrapper)
  assert.equal(gpu.resize(8, 8), true)
  target.appendChild(wrapper)
  assert.throws(() => attachWebGpuCanvas(targetState, canvas, configuration), /already has/)
  assert.equal(releases, 0)
  gpu.dispose()
  assert.equal(gpu.resize(32, 32), false)
  assert.equal(releases, 1)
  assert.equal(wrapper.parentNode, target)
  const replacement = attachWebGpuCanvas(targetState, canvas, configuration)
  sourceState.dispose()
  assert.equal(replacement.resize(32, 32), true)
  assert.equal(releases, 1)
  targetState.dispose()
  assert.equal(releases, 2)
})

test("virtual canvas accessibility builds a clipped ARIA overlay only on demand", async () => {
  const document = new DOMDocument()
  const body = document.body = document.createElement("body")
  document.appendChild(body)
  const root = document.createElement("div"), scroller = document.createElement("div")
  const canvas = document.createElement("canvas"), view = document.createElement("div")
  body.appendChild(root)
  root.appendChild(scroller)
  scroller.appendChild(canvas)
  scroller.appendChild(view)
  canvas.setAttribute("data-kova-virtual-accessibility", "")
  canvas.setAttribute("data-kova-node", "4")
  const rect = (left, top, width, height) => ({left, top, right: left + width, bottom: top + height})
  const styles = new Map([[canvas, {transform: "matrix(2, 0, 0, 1, 0, 0)"}], [scroller, {overflowY: "auto"}]])
  let canvasY = 0
  scroller.getBoundingClientRect = () => rect(8, 10, 140, 60)
  canvas.getBoundingClientRect = () => rect(8, canvasY, 160, 800)
  canvas.offsetWidth = 80
  canvas.offsetHeight = 800
  view.getBoundingClientRect = () => rect(20, 40, 20, 20)
  view.offsetWidth = view.offsetHeight = 20
  const listeners = new Map(), frames = new Map()
  let nextFrame = 0
  document.defaultView = {
    innerWidth: 200, innerHeight: 90,
    Node: {DOCUMENT_POSITION_FOLLOWING: 4},
    getComputedStyle: element => ({opacity: "1", overflowX: "visible", overflowY: "visible", ...styles.get(element)}),
    DOMMatrixReadOnly: class { a = 2; b = 0; c = 0; d = 1; is2D = true },
    addEventListener: (type, listener) => listeners.set(type, listener),
    removeEventListener: type => listeners.delete(type),
    requestAnimationFrame: callback => { frames.set(++nextFrame, callback); return nextFrame },
    cancelAnimationFrame: id => frames.delete(id),
  }
  const animate = () => {
    for (const [id, callback] of [...frames]) {
      frames.delete(id)
      callback()
    }
  }
  const activity = []
  let calls = 0, value = "Draft"
  const state = createCanvasRoot(root, {accessibility: {
    onActivity: active => activity.push(active),
    readSurface(surface, slot) {
      assert.equal(surface, canvas)
      assert.equal(slot, "4")
      calls++
      return Array.from({length: 5000}, (_, i) => ({
        stable_key: String(i), role: i === 0 ? "Heading" : "Paragraph",
        heading_level: i === 0 ? 4 : null, role_description: i === 0 ? "Chapter" : "",
        label: "Notes", value, bounds_in_surface: {x: 2, y: i === 0 ? 6 : 25 + i * 12, w: 30, h: 12},
      }))
    },
  }})
  const manager = await loadVirtualAccessibility(state)
  const detach = manager.attach(view, () => [{
    stable_key: "cover", role: "Image", label: "Book cover",
    bounds_in_surface: {x: 0, y: 0, w: 20, h: 20},
  }])
  for (let i = 0; i < 8; i++) {
    canvasY -= 0.5
    manager.schedule()
    animate()
  }
  assert.equal(calls, 0)
  assert.equal(body.childNodes.length, 1)
  assert.equal(manager.active, false)
  const snapshot = manager.snapshot()
  const layer = body.childNodes.at(-1), heading = layer.firstChild
  assert.deepEqual(activity, [true])
  assert.deepEqual(snapshot[0].bounds, {x: 12, y: 10, w: 60, h: 4})
  assert.equal(snapshot[0].value, "Draft")
  assert.equal(snapshot.at(-1).role, "Image")
  assert.equal(layer.style.pointerEvents, "none")
  assert.equal(heading.getAttribute("role"), "heading")
  assert.equal(heading.getAttribute("aria-level"), "4")
  assert.equal(heading.getAttribute("aria-roledescription"), "Chapter")
  assert.equal(heading.getAttribute("aria-description"), "Draft")
  assert.equal(heading.getAttribute("tabindex"), null)
  value = "Edited"
  manager.schedule()
  animate()
  assert.equal(layer.firstChild, heading)
  assert.equal(heading.getAttribute("aria-description"), "Edited")
  detach()
  assert.ok(manager.snapshot().every(node => node.role !== "Image"))
  manager.setActive(false)
  manager.schedule()
  animate()
  assert.equal(calls, 3)
  assert.equal(body.childNodes.length, 1)
  assert.deepEqual(activity, [true, false])
  dispose(state)
  assert.equal(listeners.size + frames.size, 0)
})

test("on-demand agent stays within its gzip budget", () => {
  const source = readFileSync(new URL("../../web/runtime/kova-ui-agent.mjs", import.meta.url))
  assert.ok(gzipSync(source).length <= 1800)
})
