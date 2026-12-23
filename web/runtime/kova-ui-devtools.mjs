// Coordinates are viewport CSS pixels. The optional transport receives a
// JSON-RPC object and may return a response object or its serialized form.
const colors = {
  margin: '#ffc36b55', border: '#ffe96c66', padding: '#80d58a66', content: '#509efb88',
}

export class KovaUiDevtoolsOverlay {
  #root
  #document
  #send
  #id = 0
  #highlightGeneration = 0

  constructor({ document = globalThis.document, send } = {}) {
    this.#document = document
    this.#send = send
  }

  async command(method, params = {}) {
    if (!this.#send) throw new Error('Missing DevTools transport')
    const id = ++this.#id
    const raw = await this.#send({ jsonrpc: '2.0', id, method, params })
    const reply = typeof raw === 'string' ? JSON.parse(raw) : raw
    if (reply?.id !== id) throw new Error('Unexpected DevTools response id')
    if (reply.error) throw Object.assign(new Error(reply.error.message), { code: reply.error.code })
    if (!Object.hasOwn(reply, 'result')) throw new Error('Missing DevTools result')
    return reply.result
  }

  highlight(box) {
    const layers = Object.entries(colors).map(([name, color]) => {
      const { x, y, width, height } = box[name]
      if (![x, y, width, height].every(Number.isFinite)) throw new TypeError('Invalid ' + name)
      return { name, color, x, y, width, height }
    })
    this.clear()
    const doc = this.#document
    if (doc?.body) {
      const root = doc.createElement('div')
      root.setAttribute('aria-hidden', 'true')
      Object.assign(root.style, {
        position: 'fixed', inset: '0', zIndex: '2147483647', pointerEvents: 'none',
      })
      for (const { name, color, x, y, width, height } of layers) {
        const layer = doc.createElement('div')
        layer.dataset.layer = name
        Object.assign(layer.style, {
          position: 'absolute', left: x + 'px', top: y + 'px', background: color,
          width: Math.max(0, width) + 'px', height: Math.max(0, height) + 'px',
        })
        root.appendChild(layer)
      }
      doc.body.appendChild(root)
      this.#root = root
    }
    return layers
  }

  clear() {
    ++this.#highlightGeneration
    this.#root?.remove()
    this.#root = undefined
  }

  inspectEdges({ nodes, edges }, id) {
    const node = nodes.find(n => n.id === id)
    if (!node) return null
    return {
      node,
      incoming: edges.filter(e => e.to_id === id),
      outgoing: edges.filter(e => e.from_id === id),
    }
  }

  summarizeTimeline(timeline) {
    const frames = timeline.frames ?? timeline.traceEvents
      .filter(e => e.cat === 'kova_obs' && e.ph === 'X' && e.name === 'UI Frame')
      .map(e => e.args)
    const totals = {
      frames: frames.length, jank: 0, elapsed_ns: 0, max_ns: 0,
      reactive_flushes: 0, fast_refreshes: 0, cache_pressure: 0,
    }
    for (const f of frames) {
      totals.jank += Number(f.jank)
      totals.max_ns = Math.max(totals.max_ns, f.elapsed_ns)
      for (const key of ['elapsed_ns', 'reactive_flushes', 'fast_refreshes', 'cache_pressure']) {
        totals[key] += f[key]
      }
    }
    return totals
  }

  async highlightNode(node_id) {
    const generation = ++this.#highlightGeneration
    const box = await this.command('KovaDevtools.getBoxModel', { node_id })
    if (generation !== this.#highlightGeneration) return []
    return this.highlight(box)
  }

  async dependencies(id) {
    return this.inspectEdges(await this.command('KovaDevtools.getReactiveGraph'), id)
  }

  async timeline(format = 'json') {
    return this.summarizeTimeline(await this.command('KovaDevtools.exportFrameTimeline', { format }))
  }

  async applyFastRefresh(components) {
    const result = await this.command('KovaDevtools.applyFastRefresh', { components })
    this.clear()
    return result
  }
}
