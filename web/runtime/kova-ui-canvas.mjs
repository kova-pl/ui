const gpuOwners = new WeakMap()

export function dispose(state) {
  if (!state || state.disposed) return
  state.disposed = true
  state._g?.forEach(g => g.dispose())
  state._ao?.dispose()
  state._s()
}

function inRoot(state, node) {
  if (state && !state.disposed) for (; node; node = node.parentNode) if (node === state.root) return true
  return false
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


export function createCanvasRoot(root, options = {}) {
  if (root?.nodeType !== 1) throw new TypeError("kova: root required")
  const state = {root, options}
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
  if (options.accessibility?.active) loadVirtualAccessibility(state).catch(error => { state.lastError = error })
  return state
}

export async function loadVirtualAccessibility(state) {
  if (!state || state.disposed) return null
  return state._al ??= import("./kova-ui-a11y.mjs").then(({createAccessibilityOverlay}) => {
    if (state.disposed) return null
    return state._ao = createAccessibilityOverlay(state, state.options.accessibility)
  })
}
