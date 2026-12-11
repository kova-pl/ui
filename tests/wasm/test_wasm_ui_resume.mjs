import assert from "node:assert/strict"
import {execFileSync} from "node:child_process"
import {mkdtempSync, readFileSync, rmSync} from "node:fs"
import {tmpdir} from "node:os"
import {join} from "node:path"
import test from "node:test"
import {fileURLToPath} from "node:url"
import {gzipSync} from "node:zlib"
import {
  DIRTY_COMPOSITE, DIRTY_LAYOUT, DIRTY_PAINT, DIRTY_TREE,
  OP_INSERT_NODE, OP_MOVE_NODE, OP_REMOVE_NODE, OP_REPLACE_SLOT,
  OP_SET_ATTR, OP_SET_COMPOSITE, OP_SET_PAINT, OP_SET_TEXT, OP_SET_TEXT_SPANS,
  applyMountBatch, attachWebGpuCanvas, createAgent, createHtmlHatches, dispose, registerWebMcpTools, createKovaRoot,
  loadVirtualAccessibility,
} from "../../web/runtime/kova-ui-resume.mjs"

const tick = () => new Promise(resolve => setTimeout(resolve, 0))
const settle = async () => {
  for (let at = 0; at < 4; at++) await Promise.resolve()
  await tick()
}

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

const slotElements = (state, id) => {
  const slot = state.slots.get(String(id))
  const list = slot.parent.childNodes
  const start = list.indexOf(slot.start)
  const end = slot.end ? list.indexOf(slot.end) : start + 1
  return list.slice(start + 1, end).filter(node => node.nodeType === 1)
}

test("resume indexes SSR anchors and nodes without recreating the DOM", () => {
  const root = parseHTML(`<main data-kova-node="root">
    <ul>
      <!--k:10-->
      <li data-kova-node="a">A</li>
      <li data-kova-node="b">B</li>
      <li data-kova-node="c">C</li>
      <!--/k:10-->
    </ul>
    <!--k:11-->
    <section data-kova-node="detail"><button data-kova-node="go">Go</button></section>
  </main>`)
  const before = allNodes(root)
  const state = createKovaRoot(root, {loadChunk: async () => ({})})

  assert.equal(state.root, root)
  assert.equal(state.slots.get("10").start.nodeType, 8)
  assert.equal(state.slots.get("10").end.nodeType, 8)
  assert.equal(state.slots.get("11").end, null)
  assert.equal(state.nodes.get("a"), before.find(node => node.getAttribute?.("data-kova-node") === "a"))
  assert.equal(state.nodes.get("detail").getAttribute("data-kova-node"), "detail")
  assert.deepEqual(allNodes(root), before)
  assert.equal(state.rootRemounts, 0)
  assert.equal(state.mountOps, 0)
  assert.deepEqual(Object.keys(root.listeners), [])
})

const rowStart = key => `<!--kova-row:${Buffer.from(key).toString("hex")}-->`
const rowHTML = (key, text) => `${rowStart(key)}<div data-kova-node="84321">${text}
  <!--k:31--><i data-kova-node="leaf">${text}</i><!--/k:31-->
</div><b data-kova-node="tail">${text}</b><!--/kova-row-->`

test("keyed rows and repeated templates resolve through their enclosing slots", () => {
  const firstKey = "é:雪"
  const root = parseHTML(`<main>
    <!--k:10--><section><!--k:20-->${rowHTML(firstKey, "A")}${rowHTML("99", "B")}<!--/k:20--></section><!--/k:10-->
    <!--k:11--><section><!--k:20-->${rowHTML(firstKey, "C")}<!--/k:20--></section><!--/k:11-->
  </main>`)
  const state = createKovaRoot(root)
  const first = ["10", "20", [firstKey]]
  const second = ["10", "20", ["99"]]
  const other = ["11", "20", [firstKey]]
  const a = state.nodes.get("84321", first)
  const b = state.nodes.get("84321", second)
  const c = state.nodes.get("84321", other)
  const oldLeaf = state.nodes.get("leaf", [...first, "31"])
  const tailA = state.nodes.get("tail", first)
  const tailB = state.nodes.get("tail", second)
  const slot = state.slots.get("20", ["10"])
  assert.equal(state.nodes.has("84321"), false)
  assert.equal(state.slots.has("20"), false)

  applyMountBatch(state, [
    {op: OP_SET_PAINT, nodeId: 84321, prop: "className", value: "ambiguous"},
    {op: OP_SET_PAINT, nodeId: 84321, scope: first, prop: "className", value: "first"},
    {op: OP_MOVE_NODE, slot: 20, scope: ["10"], key: firstKey, index: 1},
  ])
  assert.deepEqual([a.className, b.className, c.className], ["first", "", ""])
  assert.deepEqual(slot.parent.childNodes.filter(node => node.nodeType === 1), [b, tailB, a, tailA])
  assert.deepEqual(slot.parent.childNodes.filter(node => node.nodeType === 8).map(node => node.data),
    ["k:20", "kova-row:3939", "/kova-row", rowStart(firstKey).slice(4, -3), "/kova-row", "/k:20"])

  const replacement = parseHTML("<div data-kova-node='84321'><!--k:31--><em data-kova-node='leaf'></em><!--/k:31--></div>")
  applyMountBatch(state, [
    {op: OP_REPLACE_SLOT, slot: 20, scope: ["10"], key: firstKey, nodes: [replacement]},
    {op: OP_SET_PAINT, nodeId: "leaf", scope: [...first, "31"], prop: "className", value: "updated"},
    {op: OP_REMOVE_NODE, slot: 20, scope: ["10"], key: "99"},
  ])
  assert.equal(oldLeaf.className, "")
  assert.equal(state.nodes.get("84321", first), replacement)
  assert.equal(state.nodes.get("leaf", [...first, "31"]).className, "updated")
  assert.equal(state.nodes.get("tail", first), undefined)
  assert.equal(state.nodes.get("84321", second), undefined)
  assert.equal(state.slots.get("31", second), undefined)
  assert.equal(state.nodes.get("84321", other), c)
  assert.deepEqual(slot.parent.childNodes.filter(node => node.nodeType === 1), [replacement])

  const inserted = parseHTML(`<main>${rowHTML("99", "new")}</main>`)
  applyMountBatch(state, [
    {op: OP_INSERT_NODE, slot: 20, scope: ["10"], nodes: [...inserted.childNodes]},
    {op: OP_MOVE_NODE, slot: 20, scope: ["10"], order: ["99", firstKey]},
  ])
  assert.equal(slot.parent.childNodes.filter(node => node.nodeType === 1)[2], replacement)
  assert.equal(state.nodes.get("leaf", [...second, "31"]).tagName, "I")
})

test("template occurrences without row markers use the enclosing slot path", () => {
  const root = parseHTML(`<main>
    <!--k:1--><span data-kova-node="same"></span><!--/k:1-->
    <!--k:2--><span data-kova-node="same"></span><!--/k:2-->
  </main>`)
  const state = createKovaRoot(root)
  assert.equal(state.nodes.get("same"), undefined)
  applyMountBatch(state, [{op: OP_SET_PAINT, nodeId: "same", scope: ["2"], prop: "className", value: "selected"}])
  assert.equal(state.nodes.get("same", ["1"]).className, "")
  assert.equal(state.nodes.get("same", ["2"]).className, "selected")
  applyMountBatch(state, [{op: OP_REPLACE_SLOT, slot: 1, nodes: []}])
  assert.equal(state.nodes.get("same"), state.nodes.get("same", ["2"]))
})

test("move indices apply to the siblings remaining after removal", () => {
  const root = parseHTML(`<main><!--k:10--><i data-kova-node="a"></i><i data-kova-node="b"></i>
    <i data-kova-node="c"></i><!--/k:10--><i data-kova-node="outside"></i></main>`)
  const state = createKovaRoot(root)
  const [a, b, c] = ["a", "b", "c"].map(id => state.nodes.get(id))
  const move = (key, index) => applyMountBatch(state, [{op: OP_MOVE_NODE, slot: 10, key, index}])
  move("a", 2)
  assert.deepEqual(slotElements(state, 10), [b, c, a])
  move("c", 0)
  assert.deepEqual(slotElements(state, 10), [c, b, a])
  move("c", 1)
  assert.deepEqual(slotElements(state, 10), [b, c, a])
  for (const index of [-1, 1.5, 3]) move("b", index)
  assert.deepEqual(slotElements(state, 10), [b, c, a])
  assert.equal(state.treeOps, 3)
})

test("first event lazily loads one chunk and invokes the resolved callback once per event", async () => {
  const root = parseHTML(`<main>
    <button data-kova-node="go" data-kova-msg="kova:ui_kit@03:42:eyJ4IjoxfQ">Go</button>
  </main>`)
  const button = root.childNodes.find(node => node.nodeType === 1)
  let release
  const gate = new Promise(resolve => { release = resolve })
  let loads = 0
  const calls = []
  const state = createKovaRoot(root, {
    async loadChunk(spec) {
      loads++
      assert.equal(spec, "kova:ui_kit@03")
      await gate
      return {
        42(capture, event, context) {
          calls.push({capture, type: context.type, element: context.element})
          return event.type
        },
      }
    },
  })

  button.click()
  button.click()
  await tick()
  assert.equal(loads, 1, "concurrent events share one pending chunk load")
  release()
  await settle()

  assert.equal(calls.length, 2, "each user event dispatches once after the shared load")
  assert.deepEqual(calls[0].capture, {x: 1})
  assert.equal(calls[0].type, "click")
  assert.equal(calls[0].element, button)

  button.click()
  await settle()
  assert.equal(calls.length, 3)
  assert.equal(loads, 1, "a warm chunk is not loaded again")

  const structured = parseHTML(`<main><button data-kova-on-click="other:cb:payload">Other</button></main>`)
  const other = structured.childNodes.find(node => node.nodeType === 1)
  let otherLoads = 0
  const structuredState = createKovaRoot(structured, {
    async loadChunk(spec) {
      otherLoads++
      assert.equal(spec, "other")
      return {cb: capture => calls.push({structured: capture})}
    },
  })
  other.click()
  await settle()
  assert.equal(otherLoads, 1)
  assert.deepEqual(calls.at(-1), {structured: "payload"})
  assert.equal(state.rootRemounts, 0)
  assert.equal(structuredState.rootRemounts, 0)
})

test("exact events decode percent captures and register event types introduced by patches", async () => {
  const root = parseHTML(`<main><!--k:1--><button data-kova-node="events"
    data-kova-msg="legacy:go" data-kova-on-click="named:click:%7B%22name%22%3A%22caf%C3%A9%22%7D"
    data-kova-on-input="named:input:42" data-kova-on-blur="named:blur:YWJj"
    data-kova-on-change="named:change:%5Bplain%20text"
    data-kova-on-focus="named:focus:%E0%A4%A">Go</button><!--/k:1--></main>`)
  const calls = []
  const loads = []
  const state = createKovaRoot(root, {
    loadChunk(chunk) {
      loads.push(chunk)
      return Object.fromEntries(["click", "input", "blur", "change", "focus", "paint-ready"].map(type =>
        [type, capture => calls.push([type, capture])]))
    },
  })
  const button = state.nodes.get("events")
  for (const type of ["click", "input", "blur", "change", "focus"])
    button.dispatchEvent(new KovaEvent(type, {bubbles: false}))
  await settle()
  assert.deepEqual(loads, ["named"])
  assert.deepEqual(calls, [["click", {name: "café"}], ["input", 42], ["blur", "YWJj"], ["change", "[plain text"]])

  const inserted = parseHTML('<i data-kova-on-paint-ready="named:paint-ready:true"></i>')
  applyMountBatch(state, [{op: OP_INSERT_NODE, slot: 1, node: inserted}])
  inserted.dispatchEvent(new KovaEvent("paint-ready", {bubbles: false}))
  await settle()
  assert.deepEqual(calls.at(-1), ["paint-ready", true])
})

function emittedResumeFixture() {
  const binary = process.env.KOVA_SSR_TEST_BINARY
  if (binary) return execFileSync(binary, ["--emit-resume-fixture"], {encoding: "utf8"})
  const work = mkdtempSync(join(tmpdir(), "kova-resume-"))
  try {
    const fixture = join(work, "kova-ui-ssr")
    const palObj = join(work, "sys_pal.o")
    const palLib = join(work, "libsys_pal.a")
    const cwd = fileURLToPath(new URL("../..", import.meta.url))
    execFileSync(process.env.CC ?? "cc", [
      "-O2", "-Iinclude", "-c", "src/pal/sys_pal.c", "-o", palObj,
    ], {cwd})
    execFileSync(process.env.AR ?? "ar", ["rcs", palLib, palObj], {cwd})
    const kovaBin = process.env.KOVA_BIN ??
      (process.env.KOVA_SDK_DIR ? join(process.env.KOVA_SDK_DIR, "bin", "kova") : "kova")
    execFileSync(kovaBin, [
      "build", "cmd/kova_ui/main.kova", `--link-lib=${palLib}`, "-o", fixture,
    ], {cwd, env: {...process.env, KOVA_CACHE_DIR: join(work, "cache")}})
    return execFileSync(fixture, ["--emit-resume-fixture"], {encoding: "utf8"})
  } finally {
    rmSync(work, {recursive: true, force: true})
  }
}

test("C++ SSR output resumes scoped rows, text, and exact event callbacks", async () => {
  const html = emittedResumeFixture()
  assert.doesNotMatch(html, /<(?:script|link)\b|\.wasm\b/i, "SSR emits 0 B of blocking JS and WASM")
  const root = parseHTML(html)
  assert.ok(root.hasAttribute("data-kova-agent"))
  const calls = []
  const state = createKovaRoot(root, {
    loadChunk(chunk) {
      return {
        4294967296: (capture, event) => calls.push([chunk, event.type, capture]),
        4294967297: (capture, event) => calls.push([chunk, event.type, capture]),
      }
    },
  })
  assert.deepEqual(calls, [])
  const listScope = ["74001"]
  const firstKey = "id:42--!>"
  const rowScope = key => [...listScope, "74002", [key], "84321"]
  const first = state.nodes.get(84321, rowScope(firstKey))
  const second = state.nodes.get(84321, rowScope("id:99"))
  assert.deepEqual(Object.keys(root.listeners), ["click", "input"])
  first.click()
  first.dispatchEvent(new KovaEvent("input"))
  await settle()
  assert.deepEqual(calls, [["31", "click", "\"<>&':--!>"], ["32", "input", "static: café"]])

  applyMountBatch(state, [
    {op: OP_SET_TEXT, nodeId: 84321, scope: rowScope(firstKey), value: "patched"},
    {op: OP_MOVE_NODE, slot: 74002, scope: listScope, key: firstKey, index: 1},
  ])
  assert.equal(first.textContent, "patched")
  assert.equal(second.textContent, "other")
  assert.deepEqual(first.parentNode.childNodes.filter(node => node.nodeType === 1), [second, first])
  assert.equal(state.rootRemounts, 0)
})

test("all dirty tiers patch in place with exact counters and zero root remounts", () => {
  const root = parseHTML(`<main data-kova-node="root">
    <div data-kova-node="box"></div>
    <span data-kova-node="label"><!--k:label-->old<!--/k:label--></span>
    <a data-kova-node="link" href="/old">link</a>
    <ul>
      <!--k:10-->
      <li data-kova-node="a">A</li>
      <li data-kova-node="b">B</li>
      <li data-kova-node="c">C</li>
      <!--/k:10-->
      <li data-kova-node="outside">outside</li>
    </ul>
  </main>`)
  const state = createKovaRoot(root, {loadChunk: async () => ({})})
  const box = state.nodes.get("box")
  const label = state.nodes.get("label")
  const link = state.nodes.get("link")
  const a = state.nodes.get("a")
  const b = state.nodes.get("b")
  const c = state.nodes.get("c")
  const outside = state.nodes.get("outside")
  const d = root.ownerDocument.createElement("li")
  d.setAttribute("data-kova-node", "d")
  d.textContent = "D"

  const trace = applyMountBatch(state, [
    {op: OP_SET_COMPOSITE, nodeId: "box", prop: "transform", value: "translateX(10px)"},
    {op: OP_SET_COMPOSITE, nodeId: "box", prop: "opacity", value: "0.5"},
    {op: OP_SET_COMPOSITE, nodeId: "box", prop: "scrollTop", value: 12},
    {op: OP_SET_COMPOSITE, nodeId: "box", prop: "scrollLeft", value: 7},
    {op: OP_SET_PAINT, nodeId: "box", prop: "backgroundColor", value: "red"},
    {op: OP_SET_PAINT, nodeId: "box", prop: "color", value: "white"},
    {op: OP_SET_PAINT, nodeId: "box", prop: "borderColor", value: "black"},
    {op: OP_SET_PAINT, nodeId: "box", prop: "className", value: "active"},
    {op: OP_SET_TEXT, nodeId: "label", value: "fresh"},
    {op: OP_SET_ATTR, nodeId: "link", attr: "href", value: "https://kova.dev/docs"},
    {op: OP_MOVE_NODE, slot: "10", key: "c", index: 0},
    {op: OP_INSERT_NODE, slot: "10", node: d, index: 2},
    {op: OP_REMOVE_NODE, slot: "10", key: "b"},
  ])
  assert.equal(trace, state.trace)
  assert.deepEqual(trace, {
    mountOps: 13, compositeOps: 4, paintOps: 4, layoutOps: 2, treeOps: 3, rootRemounts: 0,
  })
  assert.equal(box.style.transform, "translateX(10px)")
  assert.equal(box.style.opacity, "0.5")
  assert.equal(box.scrollTop, 12)
  assert.equal(box.scrollLeft, 7)
  assert.equal(box.style.backgroundColor, "red")
  assert.equal(box.style.color, "white")
  assert.equal(box.style.borderColor, "black")
  assert.equal(box.className, "active")
  assert.equal(label.textContent, "fresh")
  assert.equal(link.getAttribute("href"), "https://kova.dev/docs")
  assert.deepEqual(slotElements(state, "10"), [c, a, d])
  assert.equal(b.parentNode, null)
  assert.equal(c, state.nodes.get("c"))
  assert.equal(a, state.nodes.get("a"))
  assert.equal(d, state.nodes.get("d"))
  assert.equal(d.parentNode, state.slots.get("10").parent)
  assert.equal(outside.parentNode, state.slots.get("10").parent)
  assert.equal(state.rootRemounts, 0)

  const replacement = root.ownerDocument.createElement("li")
  replacement.setAttribute("data-kova-node", "d2")
  replacement.textContent = "D2"
  applyMountBatch(state, {ops: [{op: OP_REPLACE_SLOT, slot: "10", nodes: [replacement]}]})
  assert.deepEqual(slotElements(state, "10"), [replacement])
  assert.equal(state.nodes.get("d2"), replacement)
  assert.equal(state.nodes.has("a"), false)
  assert.equal(state.nodes.has("c"), false)
  assert.equal(state.nodes.has("d"), false)
  assert.equal(outside.parentNode, state.slots.get("10").parent)
  assert.deepEqual(trace, {
    mountOps: 14, compositeOps: 4, paintOps: 4, layoutOps: 2, treeOps: 4, rootRemounts: 0,
  })
  assert.equal(DIRTY_COMPOSITE, 0)
  assert.equal(DIRTY_PAINT, 1)
  assert.equal(DIRTY_LAYOUT, 2)
  assert.equal(DIRTY_TREE, 3)
})

test("text, URL, and message decoding fail closed", async () => {
  const root = parseHTML(`<main>
    <span data-kova-node="label"><!--k:label--><!--/k:label--></span>
    <a data-kova-node="href" href="/safe">safe</a>
    <img data-kova-node="src">
    <button data-kova-node="bad1" data-kova-msg="garbage">1</button>
    <button data-kova-node="bad2" data-kova-msg="kova:ui@1:42:{bad json}">2</button>
    <button data-kova-node="bad3" data-kova-msg="kova:ui@1:__proto__:e30">3</button>
    <button data-kova-node="bad4" data-kova-msg="kova:ui@1:42:eyJfX3Byb3RvX18iOnsiYSI6MX19">4</button>
    <button data-kova-node="bad5" data-kova-on-click="kova:ui@1:constructor:e30">5</button>
  </main>`)
  let loads = 0
  const state = createKovaRoot(root, {
    loadChunk() {
      loads++
      return Promise.resolve({})
    },
  })
  const label = state.nodes.get("label")
  const href = state.nodes.get("href")
  const src = state.nodes.get("src")

  applyMountBatch(state, [
    {op: OP_SET_TEXT, nodeId: "label", value: "<img src=x onerror=alert(1)>"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "href", value: "javascript:alert(1)"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "href", value: "data:text/html,<script>x</script>"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "href", value: "java\nscript:alert(1)"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "href", value: "//evil.example/x"},
    {op: OP_SET_ATTR, nodeId: "src", attr: "src", value: "javascript:alert(1)"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "__proto__", value: "/polluted"},
    {op: OP_SET_ATTR, nodeId: "href", attr: "href", value: "https://kova.dev/ok"},
  ])
  assert.equal(label.textContent, "<img src=x onerror=alert(1)>")
  assert.equal(label.childNodes.some(child => child.nodeType === 1), false)
  assert.equal(href.getAttribute("href"), "https://kova.dev/ok")
  assert.equal(src.getAttribute("src"), null)
  assert.equal(Object.prototype.polluted, undefined)

  for (const id of ["bad1", "bad2", "bad3", "bad4", "bad5"]) state.nodes.get(id).click()
  await settle()
  await settle()
  assert.equal(loads, 0)
  assert.equal(Object.prototype.polluted, undefined)
  assert.doesNotThrow(() => applyMountBatch(state, [{op: OP_SET_ATTR, nodeId: "href", attr: "src", value: null}]))
  assert.doesNotThrow(() => applyMountBatch(state, [{op: 99, nodeId: "href"}]))
})

test("text patches preserve inner anchors, siblings, and void-element text fields", () => {
  const root = parseHTML(`<main>
    <!--k:9--><div data-kova-node="9"><!--k:9-->old<!--/k:9-->
      <b data-kova-node="sibling">untouched</b>
    </div><!--/k:9-->
    <span data-kova-node="missing">keep me</span>
    <img data-kova-node="image" src="/safe" alt="old">
    <input data-kova-node="input" value="old">
  </main>`)
  const state = createKovaRoot(root)
  const label = state.nodes.get(9, ["9"])
  const range = state.slots.get(9, ["9"])
  const sibling = state.nodes.get("sibling")
  applyMountBatch(state, [
    {op: OP_SET_TEXT, nodeId: 9, scope: ["9"], value: "<b>fresh</b>"},
    {op: OP_SET_TEXT, nodeId: "missing", value: "ignored"},
    {op: OP_SET_TEXT, nodeId: "image", value: "new alt"},
    {op: OP_SET_TEXT, nodeId: "input", value: "new input"},
  ])
  assert.deepEqual(label.childNodes.slice(0, 3), [range.start, range.start.nextSibling, range.end])
  assert.equal(range.start.nextSibling.nodeType, 3)
  assert.equal(range.start.nextSibling.data, "<b>fresh</b>")
  assert.equal(state.nodes.get("missing").textContent, "keep me")
  assert.equal(state.nodes.get("image").getAttribute("alt"), "new alt")
  assert.equal(state.nodes.get("image").getAttribute("src"), "/safe")
  assert.equal(state.nodes.get("input").value, "new input")
  assert.equal(state.layoutOps, 3)
  applyMountBatch(state, [{op: OP_REPLACE_SLOT, slot: 9, scope: ["9"], nodes: [root.ownerDocument.createTextNode("again")]}])
  assert.equal(range.start.nextSibling.data, "again")
  assert.equal(range.start.nextSibling.nextSibling, range.end)
  assert.equal(sibling.parentNode, label)
  assert.equal(sibling.textContent, "untouched")
})

test("reactive patches cover SSR web attributes and CSS properties", () => {
  const root = parseHTML(`<main><a data-kova-node="link"></a><img data-kova-node="image"></main>`)
  const state = createKovaRoot(root)
  const link = state.nodes.get("link")
  const image = state.nodes.get("image")
  const attributes = {href: "/docs", rel: "nofollow noopener", "aria-label": 'Read "docs"', "data-testid": "guide"}
  const paint = {backgroundColor: "red", color: "blue", borderColor: "black", boxShadow: "none", borderRadius: "3px"}
  const layout = {
    width: "20px", height: "30px", minWidth: "5px", minHeight: "5px", maxWidth: "40px", maxHeight: "50px",
    padding: "4px", margin: "6px", gap: "2px", flex: "1", flexDirection: "row", alignItems: "center",
    justifyContent: "flex-end", fontFamily: "serif", fontSize: "16px", borderWidth: "1px",
  }
  const styles = (values, op) => Object.entries(values).map(([name, value]) => ({
    op, nodeId: "link", prop: name.replace(/[A-Z]/g, letter => "-" + letter.toLowerCase()), value,
  }))
  applyMountBatch(state, [
    ...Object.entries(attributes).map(([attr, value]) => ({op: OP_SET_ATTR, nodeId: "link", attr, value})),
    {op: OP_SET_ATTR, nodeId: "image", attr: "src", value: "https://example.test/img.png"},
    ...styles({transform: "translateX(2px)", opacity: "0.4"}, OP_SET_COMPOSITE),
    ...styles({...layout, ...paint}, OP_SET_PAINT),
  ])
  for (const [name, value] of Object.entries(attributes)) assert.equal(link.getAttribute(name), value)
  for (const [name, value] of Object.entries({...layout, ...paint})) assert.equal(link.style[name], value)
  assert.equal(link.style.transform, "translateX(2px)")
  assert.equal(link.style.opacity, "0.4")
  assert.equal(state.layoutOps, Object.keys(layout).length + 5)
  assert.equal(state.paintOps, Object.keys(paint).length)
  const operations = state.mountOps
  for (const value of ["javascript:x", "data:image/png;base64,x", "/\\example.test/x", "/\t/example.test/x",
    "//example.test/x", "https://example.test/ x", "https://example.test/\0x", "&#106;avascript:x"]) {
    applyMountBatch(state, [
      {op: OP_SET_ATTR, nodeId: "image", attr: "src", value},
      {op: OP_SET_ATTR, nodeId: "link", attr: "href", value},
    ])
  }
  applyMountBatch(state, [
    {op: OP_SET_PAINT, nodeId: "link", prop: "backgroundImage", value: "url(https://example.test/x)"},
    {op: OP_SET_PAINT, nodeId: "link", prop: "width", value: "1px; color:red"},
    {op: OP_SET_COMPOSITE, nodeId: "link", prop: "transform", value: "expression(alert(1))"},
    {op: OP_SET_ATTR, nodeId: "link", attr: "onclick", value: "alert(1)"},
  ])
  assert.equal(state.mountOps, operations)
  assert.equal(link.getAttribute("href"), "/docs")
  assert.equal(image.getAttribute("src"), "https://example.test/img.png")
})

test("dispose removes delegated listeners and resume remains zero-remount", async () => {
  const root = parseHTML(`<main><!--k:1--><button data-kova-node="go" data-kova-msg="chunk:cb:now">Go</button><!--/k:1--></main>`)
  let loads = 0
  const state = createKovaRoot(root, {
    loadChunk() {
      loads++
      return Promise.resolve({cb: () => {}})
    },
  })
  assert.equal(root.listeners.click.length, 1)
  state.dispose()
  assert.equal(Object.values(root.listeners).every(list => list.length === 0), true)
  const inserted = parseHTML('<button data-kova-on-focus="chunk:cb:late"></button>')
  applyMountBatch(state, [{op: OP_INSERT_NODE, slot: 1, node: inserted}])
  assert.equal(inserted.parentNode, root)
  assert.equal(root.listeners.focus, undefined)
  root.childNodes.find(node => node.nodeType === 1).click()
  await settle()
  assert.equal(loads, 0)
  assert.doesNotThrow(() => dispose(state))
  assert.equal(state.rootRemounts, 0)
})

test("agent reads and guarded writes preserve human focus, selection, and composition", async () => {
  const root = parseHTML(`<main data-kova-agent>
    <!--k:panel--><section data-kova-node="panel"><textarea data-kova-node="draft"></textarea></section><!--/k:panel-->
    <input data-kova-node="input"><button data-kova-node="other">Other</button>
  </main>`)
  const state = createKovaRoot(root)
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
          applyMountBatch(state, [
            {op: OP_SET_TEXT, nodeId: "input", value: "new value"},
            {op: OP_REMOVE_NODE, slot: "panel", key: "panel"},
          ])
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
    <!--k:panel--><section data-kova-node="panel"></section><!--/k:panel-->
  </main>`)
  const state = createKovaRoot(root)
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
          applyMountBatch(state, [
            {op: OP_SET_TEXT, nodeId: "edit", value: "agent text"},
            {op: OP_REMOVE_NODE, slot: "panel", key: "panel"},
          ])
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
  const state = createKovaRoot(root)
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
  const state = createKovaRoot(parseHTML(`<main data-kova-agent></main>`))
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
  const state = createKovaRoot(root)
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
  const state = createKovaRoot(root)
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
  const root = parseHTML('<div><!--k:gpu--><canvas data-kova-node="canvas"></canvas><!--/k:gpu--></div>')
  const canvas = root.childNodes[1]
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
  const state = createKovaRoot(root)
  const gpu = attachWebGpuCanvas(state, canvas, configuration)
  assert.equal(gpu.context, context)
  assert.equal(configured, configuration)
  assert.equal(gpu.resize(12.1, 4000, 2), true)
  assert.deepEqual([canvas.width, canvas.height], [25, 4096])
  assert.equal(gpu.resize(12, 12, Number.NaN), false)
  assert.throws(() => attachWebGpuCanvas(state, canvas, configuration), /already has/)
  applyMountBatch(state, [{op: OP_REMOVE_NODE, slot: "gpu", key: "canvas"}])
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

test("mount batches preserve WebGPU canvas ownership across resumed roots", () => {
  const [source, target] = parseHTML('<main>' +
    '<div><!--k:gpu--><section data-kova-node="wrapper"><canvas></canvas></section><!--/k:gpu--><!--k:same--><!--/k:same--></div>' +
    '<div><!--k:gpu--><p data-kova-node="existing"></p><!--/k:gpu--></div></main>').childNodes
  const wrapper = source.childNodes[1]
  const canvas = wrapper.childNodes[0]
  const existing = target.childNodes[1]
  const fresh = target.ownerDocument.createElement("span")
  const configuration = {device: {limits: {maxTextureDimension2D: 4096}}}
  let releases = 0
  canvas.getContext = () => ({configure() {}, unconfigure() { releases++ }})
  const sourceState = createKovaRoot(source)
  const targetState = createKovaRoot(target)
  const gpu = attachWebGpuCanvas(sourceState, canvas, configuration)

  applyMountBatch(sourceState, [{op: OP_INSERT_NODE, slot: "same", node: wrapper}])
  assert.equal(wrapper.nextSibling.data, "/k:same")
  assert.equal(gpu.resize(8, 8), true)

  applyMountBatch(targetState, [{op: OP_INSERT_NODE, slot: "gpu", nodes: [fresh, wrapper]}])
  assert.equal(fresh.parentNode, null)
  assert.equal(wrapper.parentNode, source)
  assert.equal(targetState.treeOps, 0)
  assert.match(targetState.lastError.message, /another Kova root/)

  applyMountBatch(targetState, [{op: OP_REPLACE_SLOT, slot: "gpu", node: wrapper}])
  assert.equal(existing.parentNode, target)
  assert.equal(gpu.resize(16, 16), true)
  assert.equal(releases, 0)

  source.removeChild(wrapper)
  applyMountBatch(targetState, [{op: OP_INSERT_NODE, slot: "gpu", node: wrapper}])
  assert.equal(wrapper.parentNode, null)
  assert.equal(targetState.treeOps, 0)

  target.appendChild(wrapper)
  assert.throws(() => attachWebGpuCanvas(targetState, canvas, configuration), /already has/)
  source.insertBefore(wrapper, source.childNodes.at(-1))
  applyMountBatch(sourceState, [{op: OP_REMOVE_NODE, slot: "same", key: "wrapper"}])
  assert.equal(gpu.resize(32, 32), false)
  assert.equal(releases, 1)
  applyMountBatch(targetState, [{op: OP_INSERT_NODE, slot: "gpu", node: wrapper}])
  assert.equal(wrapper.parentNode, target)
  const replacement = attachWebGpuCanvas(targetState, canvas, configuration)
  sourceState.dispose()
  assert.equal(replacement.resize(32, 32), true)
  assert.equal(releases, 1)
  targetState.dispose()
  assert.equal(releases, 2)
})

test("HTML Hatch validates kind, generation, and callback scope", () => {
  const root = parseHTML('<div><!--k:child--><div data-kova-node="node"></div><!--/k:child--></div>')
  root.ownerDocument.defaultView = {HTMLElement: DOMElement}
  const node = root.childNodes[1]
  const state = createKovaRoot(root)
  const hatches = createHtmlHatches(state)
  const key = hatches.publish(node)
  assert.notEqual(key, 0n)
  assert.equal(hatches.publish(node), key)
  assert.equal(hatches.publish(root.childNodes[0]), 0n)
  assert.equal(hatches.imports.kova_ui_hatch_acquire(key, 1), 0n)
  let escaped
  assert.equal(hatches.withView(key, get => {
    escaped = get
    assert.equal(get(), node)
  }), true)
  assert.equal(escaped(), null)
  const {kova_ui_hatch_acquire: acquire, kova_ui_hatch_resolve: resolve, kova_ui_hatch_release: release} = hatches.imports
  const lease = acquire(key, 4)
  assert.equal(resolve(lease, 4), lease)
  assert.equal(hatches.view(lease), node)
  applyMountBatch(state, [{op: OP_REMOVE_NODE, slot: "child", key: "node"}])
  assert.equal(node.parentNode, null)
  assert.equal(resolve(lease, 4), 0n)
  release(lease)
  root.appendChild(node)
  const replacement = hatches.publish(node)
  assert.notEqual(replacement, key)
  assert.equal(acquire(key, 4), 0n)
  state.dispose()
  assert.equal(acquire(replacement, 4), 0n)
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
  const state = createKovaRoot(root, {accessibility: {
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
    applyMountBatch(state, [])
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
  applyMountBatch(state, [])
  animate()
  assert.equal(layer.firstChild, heading)
  assert.equal(heading.getAttribute("aria-description"), "Edited")
  detach()
  assert.ok(manager.snapshot().every(node => node.role !== "Image"))
  manager.setActive(false)
  applyMountBatch(state, [])
  animate()
  assert.equal(calls, 3)
  assert.equal(body.childNodes.length, 1)
  assert.deepEqual(activity, [true, false])
  dispose(state)
  assert.equal(listeners.size + frames.size, 0)
})

test("resume defers comment anchor indexing until first node/slot lookup while keeping events active", async () => {
  const root = parseHTML(`<main>
    <!--k:list--><!--kova-row:61--><button data-kova-node="btn" data-kova-on-click="app:tap">Tap</button><!--/kova-row--><!--/k:list-->
  </main>`)
  let commentReads = 0, clicks = 0
  const visit = node => {
    if (node.nodeType === 8) {
      const raw = node.data
      Object.defineProperty(node, "data", {
        get() { commentReads++; return raw },
      })
    }
    for (const child of node.childNodes) visit(child)
  }
  visit(root)

  const state = createKovaRoot(root, {loadChunk: () => ({tap: () => { clicks++ }})})
  assert.equal(commentReads, 0)
  const btnEl = root.childNodes.find(n => n.nodeType === 1)
  btnEl.click()
  await settle()
  assert.equal(clicks, 1)
  assert.equal(commentReads, 0)

  const frozenScope = Object.freeze(["list", ["a"]])
  assert.equal(state.nodes.get("btn", frozenScope), btnEl)
  assert.ok(commentReads > 0)
  const afterIndex = commentReads
  assert.equal(state.nodes.get("btn", frozenScope), btnEl)
  assert.equal(commentReads, afterIndex)
  dispose(state)
})

test("rich-text span patches slice UTF-8 byte ranges, preserve anchors, and fail closed", () => {
  const root = parseHTML(`<main>
    <div data-kova-node="line"><!--k:line-->fn 你好()<!--/k:line--><i data-kova-node="tail">!</i></div>
    <input data-kova-node="inp" value="plain">
  </main>`)
  const state = createKovaRoot(root)
  const line = state.nodes.get("line")
  const tail = state.nodes.get("tail")

  applyMountBatch(state, [{
    op: OP_SET_TEXT_SPANS,
    nodeId: "line",
    spans: [
      {byte_begin: 0, byte_end: 2, color: 0x3b82f6ff, bg: 0, flags: 0},
      {byte_begin: 3, byte_end: 9, color: 0, bg: 0xe9ddffff, flags: 1},
    ],
  }])
  assert.equal(state.paintOps, 1)
  assert.equal(state.layoutOps, 0)
  assert.equal(line.textContent, "fn 你好()!")
  const inner = line.childNodes.filter(n => n.nodeType !== 8 && n !== tail)
  assert.equal(inner.length, 4)
  assert.equal(inner[0].tagName, "SPAN")
  assert.equal(inner[0].textContent, "fn")
  assert.equal(inner[0].style.color, "#3b82f6ff")
  assert.equal(inner[1].nodeType, 3)
  assert.equal(inner[1].textContent, " ")
  assert.equal(inner[2].tagName, "SPAN")
  assert.equal(inner[2].textContent, "你好")
  assert.equal(inner[2].style.backgroundColor, "#e9ddffff")
  assert.equal(inner[2].style.textDecoration, "underline")
  assert.equal(inner[3].textContent, "()")

  // Invalid UTF-8 split, non-integer color, out-of-order range, and void input fail closed.
  const opsBefore = state.mountOps
  applyMountBatch(state, [
    {op: OP_SET_TEXT_SPANS, nodeId: "line", spans: [{byte_begin: 3, byte_end: 4, color: 0xff0000ff}]},
    {op: OP_SET_TEXT_SPANS, nodeId: "line", spans: [{byte_begin: 0, byte_end: 2, color: "red;url(evil)"}]},
    {op: OP_SET_TEXT_SPANS, nodeId: "line", spans: [{byte_begin: 5, byte_end: 3, color: 0xff0000ff}]},
    {op: OP_SET_TEXT_SPANS, nodeId: "inp", spans: [{byte_begin: 0, byte_end: 2, color: 0xff0000ff}]},
  ])
  assert.equal(state.mountOps, opsBefore)
  assert.equal(line.textContent, "fn 你好()!")

  // OP_SET_TEXT with inline spans updates both text and spans in one layout op, then resets cleanly.
  applyMountBatch(state, [
    {op: OP_SET_TEXT, nodeId: "line", value: "let x", spans: [{byte_begin: 0, byte_end: 3, color: 0x22c55eff}]},
  ])
  assert.equal(state.layoutOps, 1)
  assert.equal(line.textContent, "let x!")
  applyMountBatch(state, [{op: OP_SET_TEXT_SPANS, nodeId: "line", spans: []}])
  assert.equal(line.childNodes.filter(n => n.nodeType === 1 && n !== tail).length, 0)
  assert.equal(line.textContent, "let x!")
  dispose(state)
})

test("gzip byte budgets for the resume module and on-demand agent", () => {
  for (const [name, budget] of [["kova-ui-resume", 5500], ["kova-ui-agent", 1800]]) {
    const source = readFileSync(new URL(`../../web/runtime/${name}.mjs`, import.meta.url))
    const compressed = gzipSync(source)
    console.log(`${name}: ${source.length} bytes raw, ${compressed.length} bytes gzip`)
    assert.ok(compressed.length <= budget, `${name} gzip is ${compressed.length} bytes (limit ${budget})`)
    if (name === "kova-ui-resume") {
      const code = source.toString()
      assert.doesNotMatch(code, /(?:from|import)\s*["'][^"']*kova-ui-agent/)
      assert.match(code, /import\(["']\.\/kova-ui-agent\.mjs["']\)/)
    }
  }
})
