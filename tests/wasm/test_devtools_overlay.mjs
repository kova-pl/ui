import assert from 'node:assert/strict'
import { KovaUiDevtoolsOverlay } from '../../web/runtime/kova-ui-devtools.mjs'

const box = {
  content: { x: 10, y: 9, width: 30, height: 8 },
  padding: { x: 8, y: 5, width: 32, height: 12 },
  border: { x: 8, y: 5, width: 33, height: 12 },
  margin: { x: 8, y: 5, width: 33, height: 18 },
}
const graph = {
  nodes: [{ id: 1, kind: 'Signal' }, { id: 2, kind: 'Computed', dirty: true }, { id: 3, kind: 'View' }],
  edges: [{ from_id: 1, to_id: 2, kind: 'read' }, { from_id: 2, to_id: 3, kind: 'binding' }],
}
const frames = [
  { frame_seq: 21, elapsed_ns: 1500, jank: true, reactive_flushes: 1, fast_refreshes: 1, cache_pressure: 1 },
  { frame_seq: 22, elapsed_ns: 250, jank: false, reactive_flushes: 2, fast_refreshes: 0, cache_pressure: 1 },
]
const traceEvents = frames.map(args => ({ name: 'UI Frame', ph: 'X', cat: 'kova_obs', args }))
const summary = {
  frames: 2, elapsed_ns: 1750, max_ns: 1500, jank: 1, reactive_flushes: 3, fast_refreshes: 1, cache_pressure: 2,
}
const components = [{ key: 'x', schema_hash: '18446744073709551615' }]
const commands = [
  ['getBoxModel', { node_id: 7 }, box],
  ['getReactiveGraph', {}, graph],
  ['exportFrameTimeline', { format: 'trace' }, { traceEvents }],
  ['applyFastRefresh', { components }, { outcome: 'CleanRemount' }],
]
const overlay = new KovaUiDevtoolsOverlay({
  send(request) {
    const { id } = request
    const [name, params, result] = commands[id - 1]
    assert.deepEqual(request, { jsonrpc: '2.0', id, method: 'KovaDevtools.' + name, params })
    return JSON.stringify({ id, result, jsonrpc: '2.0' })
  },
})
const layers = await overlay.highlightNode(7)
assert.deepEqual(layers.map(l => l.name), ['margin', 'border', 'padding', 'content'])
assert.equal(layers[0].height, 18)
assert.deepEqual(await overlay.dependencies(2), {
  node: graph.nodes[1], incoming: [graph.edges[0]], outgoing: [graph.edges[1]],
})
assert.equal(overlay.inspectEdges(graph, 4), null)
assert.deepEqual(overlay.summarizeTimeline({ frames }), summary)
assert.deepEqual(await overlay.timeline('trace'), summary)
assert.equal((await overlay.applyFastRefresh(components)).outcome, 'CleanRemount')

function element() {
  return {
    style: {}, dataset: {}, children: [],
    setAttribute(key, value) { this[key] = value },
    appendChild(child) { this.children.push(child); child.parent = this },
    remove() { this.parent.children.splice(this.parent.children.indexOf(this), 1) },
  }
}
const document = { body: element(), createElement: element }
const dom = new KovaUiDevtoolsOverlay({ document })
dom.highlight(box)
dom.highlight(box)
assert.equal(document.body.children.length, 1)
const [root] = document.body.children
assert.equal(root.style.pointerEvents, 'none')
assert.equal(root.children[3].style.left, '10px')
assert.equal(root.children[0].style.height, '18px')
dom.clear()
assert.equal(document.body.children.length, 0)
await assert.rejects(dom.timeline(), /transport/)
const failed = new KovaUiDevtoolsOverlay({
  send: ({ id }) => ({ id, error: { code: -32000, message: 'Unknown node' } }),
})
await assert.rejects(failed.highlightNode(0), { code: -32000 })

const pending = new Map()
const delayed = new KovaUiDevtoolsOverlay({
  document,
  send({ id, method, params }) {
    if (method === 'KovaDevtools.applyFastRefresh') return { id, result: { outcome: 'CleanRemount' } }
    return new Promise(resolve => pending.set(params.node_id, () => resolve({ id, result: box })))
  },
})
const older = delayed.highlightNode(1)
const newer = delayed.highlightNode(2)
pending.get(2)()
await newer
const [selected] = document.body.children
assert.ok(selected)
pending.get(1)()
await older
assert.equal(document.body.children[0], selected, 'late response replaced the selected overlay')

const cleared = delayed.highlightNode(3)
delayed.clear()
pending.get(3)()
await cleared
assert.equal(document.body.children.length, 0)

const obsolete = delayed.highlightNode(4)
await delayed.applyFastRefresh(components)
pending.get(4)()
await obsolete
assert.equal(document.body.children.length, 0)
