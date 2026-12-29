// npx --yes terser@5.51.4 web/runtime/kova-ui-canvas.src.mjs --module -c passes=3 -m -o web/runtime/kova-ui-canvas.mjs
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

const RTP2_MAGIC = 0x52545032
const FNV_BASIS_LO = 0x84222325
const FNV_BASIS_HI = 0xcbf29ce4
const INV_2POW32 = 2.3283064365386963e-10
const utf8Dec = new TextDecoder()
const opacityPool = new WeakMap()
const MAX_OPACITY_POOL = 4
const rgbaCss = c => `rgba(${(c >>> 24) & 255},${(c >>> 16) & 255},${(c >>> 8) & 255},${+(((c & 255) / 255).toFixed(4))})`

function toU8(bytes) {
  if (bytes instanceof Uint8Array) return bytes
  if (ArrayBuffer.isView(bytes)) return new Uint8Array(bytes.buffer, bytes.byteOffset, bytes.byteLength)
  if (bytes instanceof ArrayBuffer) return new Uint8Array(bytes)
  throw new TypeError("kova: rtp2 bytes required")
}

export function decodeRtp2Tape(bytes) {
  const u8 = toU8(bytes), len = u8.byteLength
  if (len < 8) throw new RangeError("kova: rtp2 truncated header")
  const dv = new DataView(u8.buffer, u8.byteOffset, len)
  const magic = dv.getUint32(0, true)
  if (magic !== RTP2_MAGIC) throw new Error("kova: rtp2 invalid magic")
  const opCount = dv.getUint32(4, true)
  if (opCount * 4 > len - 8) throw new RangeError("kova: rtp2 truncated op stream")

  let lo = FNV_BASIS_LO, hi = FNV_BASIS_HI, pos = 8
  const fnv8 = b => {
    lo = (lo ^ (b & 255)) >>> 0
    const p = lo * 0x1b3
    const newLo = p >>> 0
    hi = (Math.imul(hi, 0x1b3) + ((lo << 8) >>> 0) + ((p - newLo) * INV_2POW32)) >>> 0
    lo = newLo
  }
  const fnv32 = v => { fnv8(v); fnv8(v >>> 8); fnv8(v >>> 16); fnv8(v >>> 24) }
  fnv32(opCount)
  let clip = 0, opacity = 0, transform = 0
  let maxClipDepth = 0, maxOpacityDepth = 0, maxTransformDepth = 0
  const ops = []

  const f32 = off => {
    const v = dv.getFloat32(off, true)
    if (!Number.isFinite(v)) throw new RangeError("kova: rtp2 non-finite geometry")
    fnv32(v === 0 ? 0 : dv.getUint32(off, true))
    return v
  }
  const need = n => { if (n > len - pos) throw new RangeError("kova: rtp2 truncated op") }

  for (let i = 0; i < opCount; i++) {
    need(4)
    const opcode = dv.getUint32(pos, true)
    if (opcode === 1) {
      need(24); fnv8(1)
      const x = f32(pos + 4), y = f32(pos + 8), width = f32(pos + 12), height = f32(pos + 16), cornerRadius = f32(pos + 20)
      if (width < 0 || height < 0 || cornerRadius < 0) throw new RangeError("kova: rtp2 negative dimension")
      if (++clip > maxClipDepth) maxClipDepth = clip
      ops.push({opcode, type: "PushClip", x, y, width, height, cornerRadius}); pos += 24
    } else if (opcode === 2) {
      if (clip === 0) throw new Error("kova: rtp2 clip stack underflow")
      fnv8(2); clip--; ops.push({opcode, type: "PopClip"}); pos += 4
    } else if (opcode === 3) {
      need(28); fnv8(3)
      const x = f32(pos + 4), y = f32(pos + 8), width = f32(pos + 12), height = f32(pos + 16)
      const colorRgba = dv.getUint32(pos + 20, true); fnv32(colorRgba)
      const cornerRadius = f32(pos + 24)
      if (width < 0 || height < 0 || cornerRadius < 0) throw new RangeError("kova: rtp2 negative dimension")
      ops.push({opcode, type: "FillRect", x, y, width, height, colorRgba, cornerRadius}); pos += 28
    } else if (opcode === 4) {
      need(32); fnv8(4)
      const x = f32(pos + 4), y = f32(pos + 8), width = f32(pos + 12), height = f32(pos + 16)
      const colorRgba = dv.getUint32(pos + 20, true); fnv32(colorRgba)
      const strokeWidth = f32(pos + 24), cornerRadius = f32(pos + 28)
      if (width < 0 || height < 0 || strokeWidth < 0 || cornerRadius < 0) throw new RangeError("kova: rtp2 negative dimension")
      ops.push({opcode, type: "StrokeRect", x, y, width, height, colorRgba, strokeWidth, cornerRadius}); pos += 32
    } else if (opcode === 5) {
      need(24); fnv8(5)
      const x = f32(pos + 4), y = f32(pos + 8)
      const colorRgba = dv.getUint32(pos + 12, true); fnv32(colorRgba)
      const fontSize = f32(pos + 16), tlen = dv.getUint32(pos + 20, true)
      if (fontSize < 0) throw new RangeError("kova: rtp2 negative dimension")
      if (tlen > len - (pos + 24)) throw new RangeError("kova: rtp2 truncated text")
      fnv32(tlen)
      for (let j = 0; j < tlen; j++) fnv8(u8[pos + 24 + j])
      const text = utf8Dec.decode(u8.subarray(pos + 24, pos + 24 + tlen))
      ops.push({opcode, type: "DrawTextRun", x, y, colorRgba, fontSize, text}); pos += 24 + tlen
    } else if (opcode === 6) {
      need(8); fnv8(6)
      const value = f32(pos + 4)
      if (value < 0 || value > 1) throw new RangeError("kova: rtp2 invalid opacity")
      if (++opacity > maxOpacityDepth) maxOpacityDepth = opacity
      ops.push({opcode, type: "PushOpacity", opacity: value}); pos += 8
    } else if (opcode === 7) {
      if (opacity === 0) throw new Error("kova: rtp2 opacity stack underflow")
      fnv8(7); opacity--; ops.push({opcode, type: "PopOpacity"}); pos += 4
    } else if (opcode === 8) {
      need(20); fnv8(8)
      const translateX = f32(pos + 4), translateY = f32(pos + 8), scaleX = f32(pos + 12), scaleY = f32(pos + 16)
      if (++transform > maxTransformDepth) maxTransformDepth = transform
      ops.push({opcode, type: "PushTransform", translateX, translateY, scaleX, scaleY}); pos += 20
    } else if (opcode === 9) {
      if (transform === 0) throw new Error("kova: rtp2 transform stack underflow")
      fnv8(9); transform--; ops.push({opcode, type: "PopTransform"}); pos += 4
    } else {
      throw new Error(`kova: rtp2 unknown opcode ${opcode}`)
    }
  }

  if (pos !== len) throw new RangeError("kova: rtp2 trailing bytes")
  if (clip !== 0) throw new Error("kova: rtp2 unclosed clip stack")
  if (opacity !== 0) throw new Error("kova: rtp2 unclosed opacity stack")
  if (transform !== 0) throw new Error("kova: rtp2 unclosed transform stack")
  return {magic, opCount, bytesConsumed: pos, maxClipDepth, maxOpacityDepth, maxTransformDepth, digest: (BigInt(hi) << 32n) | BigInt(lo), ops}
}

function acquireOpacityLayer(rootCtx, curCtx, env) {
  const w = curCtx.canvas?.width | 0, h = curCtx.canvas?.height | 0
  if (w <= 0 || h <= 0 || typeof curCtx.drawImage !== "function" ||
      typeof curCtx.setTransform !== "function" || typeof curCtx.save !== "function" || typeof curCtx.restore !== "function") return null
  const ctor = env?.OffscreenCanvas ?? globalThis.OffscreenCanvas ?? curCtx.canvas?.ownerDocument ?? env?.document ?? globalThis.document ?? null
  const pool = opacityPool.get(rootCtx)
  if (pool && pool.length) {
    for (let i = pool.length - 1; i >= 0; i--) {
      const item = pool[i]
      if (item.w === w && item.h === h && item.ctor === ctor) {
        pool.splice(i, 1)
        return item
      }
    }
    while (pool.length) {
      const stale = pool.pop()
      try { stale.canvas.width = stale.canvas.height = 0 } catch {}
    }
  }
  let c = null
  try { c = new (env?.OffscreenCanvas ?? globalThis.OffscreenCanvas)(w, h) } catch {}
  if (!c) try {
    c = (curCtx.canvas?.ownerDocument ?? env?.document ?? globalThis.document).createElement("canvas")
    c.width = w; c.height = h
  } catch {}
  const g = c?.getContext?.("2d")
  return g && typeof g.setTransform === "function" && typeof g.save === "function" && typeof g.restore === "function"
    ? {canvas: c, ctx: g, w, h, ctor}
    : null
}

function releaseOpacityLayer(rootCtx, off) {
  try { off.ctx.restore() } catch {}
  let pool = opacityPool.get(rootCtx)
  if (!pool) opacityPool.set(rootCtx, pool = [])
  if (pool.length < MAX_OPACITY_POOL) {
    pool.push(off)
  } else {
    try { off.canvas.width = off.canvas.height = 0 } catch {}
  }
}

export function executeRtp2Tape(ctx, bytes, env = globalThis) {
  if (!ctx || typeof ctx !== "object") throw new TypeError("kova: canvas 2d context required")
  const frame = decodeRtp2Tape(bytes)
  const canSync = typeof ctx.setTransform === "function" && typeof ctx.save === "function" && typeof ctx.restore === "function"
  const t0 = ctx.getTransform?.()
  let m = t0 ? [t0.a, t0.b, t0.c, t0.d, t0.e, t0.f] : [1, 0, 0, 1, 0, 0]
  const baseAlpha = Number.isFinite(ctx.globalAlpha) ? ctx.globalAlpha : 1
  let fallbackAlpha = 1
  let cur = ctx
  const clipStack = [], tStack = [], ls = [], unwind = []
  const dropUnwind = (v) => { const i = unwind.lastIndexOf(v); if (i >= 0) unwind.splice(i, 1) }

  const pathRect = (c, x, y, w, h, r) => {
    c.beginPath()
    if (r > 0 && c.roundRect) c.roundRect(x, y, w, h, r)
    else c.rect(x, y, w, h)
  }
  const rr = (c, x, y, w, h, r) => (r > 0 && c.roundRect ? (c.beginPath(), c.roundRect(x, y, w, h, r), true) : false)
  const syncCtx = (c) => {
    c.restore()
    c.save()
    for (const cl of clipStack) {
      c.setTransform(cl.m[0], cl.m[1], cl.m[2], cl.m[3], cl.m[4], cl.m[5])
      pathRect(c, cl.x, cl.y, cl.width, cl.height, cl.cornerRadius)
      c.clip()
    }
    c.setTransform(m[0], m[1], m[2], m[3], m[4], m[5])
    c.globalAlpha = c === ctx ? baseAlpha * fallbackAlpha : 1
  }

  if (canSync) ctx.save()
  try {
    for (const op of frame.ops) {
      switch (op.opcode) {
        case 1:
          clipStack.push({m: m.slice(), x: op.x, y: op.y, width: op.width, height: op.height, cornerRadius: op.cornerRadius})
          if (!canSync) { cur.save(); unwind.push(0) }
          pathRect(cur, op.x, op.y, op.width, op.height, op.cornerRadius)
          cur.clip()
          break
        case 2:
          clipStack.pop()
          if (canSync) syncCtx(cur)
          else { dropUnwind(0); cur.restore() }
          break
        case 3:
          cur.fillStyle = rgbaCss(op.colorRgba)
          if (rr(cur, op.x, op.y, op.width, op.height, op.cornerRadius)) cur.fill()
          else cur.fillRect(op.x, op.y, op.width, op.height)
          break
        case 4:
          cur.strokeStyle = rgbaCss(op.colorRgba)
          cur.lineWidth = op.strokeWidth
          if (rr(cur, op.x, op.y, op.width, op.height, op.cornerRadius)) cur.stroke()
          else cur.strokeRect(op.x, op.y, op.width, op.height)
          break
        case 5:
          cur.fillStyle = rgbaCss(op.colorRgba)
          cur.font = `${op.fontSize}px sans-serif`
          cur.fillText(op.text, op.x, op.y)
          break
        case 6: {
          if (op.opacity >= 1) {
            ls.push({p: null, noop: true})
            break
          }
          const off = canSync ? acquireOpacityLayer(ctx, cur, env) : null
          if (off) {
            off.ctx.setTransform(1, 0, 0, 1, 0, 0)
            off.ctx.clearRect?.(0, 0, off.w, off.h)
            off.ctx.save()
            ls.push({p: cur, off, o: op.opacity})
            cur = off.ctx
            syncCtx(cur)
          } else {
            const state = {
              globalAlpha: Number.isFinite(cur.globalAlpha) ? cur.globalAlpha : 1,
              fallbackAlpha,
              fillStyle: cur.fillStyle,
              strokeStyle: cur.strokeStyle,
              lineWidth: cur.lineWidth,
              font: cur.font,
            }
            fallbackAlpha *= op.opacity
            cur.globalAlpha = state.globalAlpha * op.opacity
            ls.push({p: null, state})
            if (!canSync) unwind.push(state)
          }
          break
        }
        case 7: {
          const l = ls.pop()
          if (l.noop) break
          if (l.p) {
            cur = l.p
            try {
              syncCtx(cur)
              cur.save()
              try {
                cur.setTransform(1, 0, 0, 1, 0, 0)
                cur.globalAlpha = (cur === ctx ? baseAlpha * fallbackAlpha : 1) * l.o
                cur.drawImage(l.off.canvas, 0, 0)
              } finally {
                cur.restore()
              }
            } finally {
              releaseOpacityLayer(ctx, l.off)
            }
          } else {
            if (!canSync) dropUnwind(l.state)
            fallbackAlpha = l.state.fallbackAlpha
            cur.globalAlpha = l.state.globalAlpha
            cur.fillStyle = l.state.fillStyle
            cur.strokeStyle = l.state.strokeStyle
            cur.lineWidth = l.state.lineWidth
            cur.font = l.state.font
          }
          break
        }
        case 8: {
          const next = [m[0] * op.scaleX, m[1] * op.scaleX, m[2] * op.scaleY, m[3] * op.scaleY,
               m[4] + m[0] * op.translateX + m[2] * op.translateY, m[5] + m[1] * op.translateX + m[3] * op.translateY]
          if (!next.every(Number.isFinite)) throw new RangeError("kova: rtp2 non-finite transform")
          tStack.push(m)
          m = next
          if (canSync) {
            cur.setTransform(m[0], m[1], m[2], m[3], m[4], m[5])
          } else {
            cur.save()
            unwind.push(0)
            cur.translate(op.translateX, op.translateY)
            if ((op.scaleX !== 1 || op.scaleY !== 1) && cur.scale) cur.scale(op.scaleX, op.scaleY)
          }
          break
        }
        case 9:
          m = tStack.pop()
          if (canSync) cur.setTransform(m[0], m[1], m[2], m[3], m[4], m[5])
          else { dropUnwind(0); cur.restore() }
          break
      }
    }
  } finally {
    if (canSync) {
      while (ls.length) {
        const l = ls.pop()
        if (l.off) releaseOpacityLayer(ctx, l.off)
      }
      ctx.restore()
    } else {
      const canRestore = typeof ctx.restore === "function"
      while (unwind.length) {
        const u = unwind.pop()
        if (u === 0) {
          if (canRestore) ctx.restore()
        } else {
          fallbackAlpha = u.fallbackAlpha
          ctx.globalAlpha = u.globalAlpha
          ctx.fillStyle = u.fillStyle
          ctx.strokeStyle = u.strokeStyle
          ctx.lineWidth = u.lineWidth
          ctx.font = u.font
        }
      }
    }
  }
  return frame
}
