// memory.grow-safe WebAssembly linear memory bridge for kova:web_pal v1 (KOV-1613).
// Never caches ArrayBuffer, Uint8Array, Float32Array, or DataView across calls.

export const WEB_PAL_ABI_VERSION = 1
export const WEB_PAL_OK = 0
export const WEB_PAL_PENDING = -1
export const WEB_PAL_ERR_INVALID_ARG = -2
export const WEB_PAL_ERR_OUT_OF_BOUNDS = -3
export const WEB_PAL_ERR_STALE_HANDLE = -4
export const WEB_PAL_ERR_UNSUPPORTED = -5
export const WEB_PAL_ERR_DEVICE_LOST = -6
export const WEB_PAL_ERR_PERMISSION_DENIED = -7
export const WEB_PAL_ERR_EXCEEDS_LIMIT = -8
export const WEB_PAL_ERR_BUSY_HUMAN_IME = -9

export const CAP_WEBGPU_SDF_PRIMARY = 1
export const CAP_OFFSCREEN_ZERO_COPY_ATLAS = 2
export const CAP_CANVAS2D_FALLBACK = 4
export const CAP_PARTIAL_DAMAGE_PRESENT = 8
export const CAP_RING_SCROLL_MONO_GRID = 16
export const CAP_FRACTIONAL_DPR = 32
export const CAP_HOST_FONT_METRICS = 64
export const CAP_PROGRESSIVE_FONT_STREAMING = 128
export const CAP_HIDDEN_TEXTAREA_IME = 256
export const CAP_ASYNC_CLIPBOARD_KVT1 = 512
export const CAP_DRAG_DROP_KVT1 = 1024
export const CAP_IMAGE_BITMAP_CODEC = 2048
export const CAP_VIRTUAL_AX_OVERLAY = 4096
export const CAP_SHARED_WGSL_SURFACE = 8192

export const FONT_GRID_METRICS_BYTES = 24
export const SHAPED_CELL_BYTES = 28
export const MAX_RENDER_TAPE_OPS = 65536

const MAX_U32 = 0xffffffff
const MIN_I32 = -0x80000000
const DEC = new TextDecoder("utf-8", {fatal: true})
const ENC = new TextEncoder()

function memBuf(src) {
  const m = typeof src === "function" ? src() : src
  if (!m || !(m.buffer instanceof ArrayBuffer)) throw new TypeError("expected WebAssembly.Memory")
  return m.buffer
}

function checkedByteLen(count, stride) {
  if (!Number.isInteger(count) || count < 0) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, bytes: 0}
  if (count > Math.floor(MAX_U32 / stride)) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, bytes: 0}
  return {ok: true, code: 0, bytes: count * stride}
}

export function validateLinearSlice(src, ptr, len) {
  const buf = memBuf(src)
  if (!Number.isInteger(ptr) || ptr < MIN_I32 || ptr > MAX_U32 || !Number.isInteger(len) || len < 0) {
    return {ok: false, code: WEB_PAL_ERR_INVALID_ARG}
  }
  if (len > MAX_U32) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS}
  const off = ptr >>> 0
  if (len === 0) return off > buf.byteLength ? {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS} : {ok: true, offset: off, length: 0, buffer: buf}
  if (off === 0) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG}
  if (off > buf.byteLength || len > buf.byteLength - off) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS}
  return {ok: true, offset: off, length: len, buffer: buf}
}

export function createWasmMemoryBridge(src) {
  const getBuffer = () => memBuf(src)
  const freshBytes = () => new Uint8Array(getBuffer())
  const freshView = () => new DataView(getBuffer())
  const validateSlice = (ptr, len) => validateLinearSlice(src, ptr, len)

  function readBytesCopy(ptr, len) {
    const c = validateSlice(ptr, len)
    if (!c.ok) return {ok: false, code: c.code, bytes: null}
    const bytes = new Uint8Array(c.length)
    if (c.length) bytes.set(new Uint8Array(c.buffer, c.offset, c.length))
    return {ok: true, code: 0, bytes}
  }

  function writeBytes(ptr, data, cap) {
    if (!Number.isInteger(cap) || cap < 0) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, written: 0}
    if (cap > MAX_U32) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, written: 0}
    const u8 = data instanceof Uint8Array ? data : new Uint8Array(data)
    if (u8.byteLength > cap) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, written: 0}
    const c = validateSlice(ptr, cap)
    if (!c.ok) return {ok: false, code: c.code, written: 0}
    if (u8.byteLength) new Uint8Array(c.buffer, c.offset, u8.byteLength).set(u8)
    return {ok: true, code: 0, written: u8.byteLength}
  }

  function readUtf8(ptr, len) {
    const r = readBytesCopy(ptr, len)
    if (!r.ok) return {ok: false, code: r.code, text: null}
    if (!r.bytes.byteLength) return {ok: true, code: 0, text: ""}
    try { return {ok: true, code: 0, text: DEC.decode(r.bytes)} }
    catch { return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, text: null} }
  }

  function writeUtf8(ptr, cap, text) {
    if (typeof text !== "string") return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, written: 0}
    return writeBytes(ptr, ENC.encode(text), cap)
  }

  function readF32ArrayCopy(ptr, n) {
    const b = checkedByteLen(n, 4)
    if (!b.ok) return {ok: false, code: b.code, values: null}
    const c = validateSlice(ptr, b.bytes)
    if (!c.ok) return {ok: false, code: c.code, values: null}
    const v = new DataView(c.buffer, c.offset, c.length)
    const values = new Float32Array(n)
    for (let i = 0; i < n; i++) values[i] = v.getFloat32(i * 4, true)
    return {ok: true, code: 0, values}
  }

  function writeF32Array(ptr, cap, vals) {
    if (!vals || !Number.isInteger(vals.length) || vals.length < 0) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, written: 0}
    const b = checkedByteLen(cap, 4)
    if (!b.ok) return {ok: false, code: b.code, written: 0}
    if (vals.length > cap) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, written: 0}
    const c = validateSlice(ptr, b.bytes)
    if (!c.ok) return {ok: false, code: c.code, written: 0}
    const v = new DataView(c.buffer, c.offset, c.length)
    for (let i = 0; i < vals.length; i++) v.setFloat32(i * 4, vals[i], true)
    return {ok: true, code: 0, written: vals.length}
  }

  function readU32ArrayCopy(ptr, n) {
    const b = checkedByteLen(n, 4)
    if (!b.ok) return {ok: false, code: b.code, values: null}
    const c = validateSlice(ptr, b.bytes)
    if (!c.ok) return {ok: false, code: c.code, values: null}
    const v = new DataView(c.buffer, c.offset, c.length)
    const values = new Uint32Array(n)
    for (let i = 0; i < n; i++) values[i] = v.getUint32(i * 4, true)
    return {ok: true, code: 0, values}
  }

  function readRenderTape(ptr, len, maxOps = MAX_RENDER_TAPE_OPS) {
    const c = validateSlice(ptr, len)
    if (!c.ok) return {ok: false, code: c.code, ops: null}
    if (c.length & 3) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null}
    const v = new DataView(c.buffer, c.offset, c.length)
    const ops = []
    for (let pos = 0; pos < c.length;) {
      if (ops.length >= maxOps) return {ok: false, code: WEB_PAL_ERR_EXCEEDS_LIMIT, ops: null}
      const h = v.getUint32(pos, true)
      pos += 4
      const opcode = h & 255, argc = (h >>> 8) & 255, animMask = (h >>> 16) & 255, flags = (h >>> 24) & 255
      if (argc > 7 || pos + argc * 4 > c.length) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null}
      const words = new Uint32Array(argc), floats = new Float32Array(argc)
      for (let i = 0; i < argc; i++, pos += 4) {
        words[i] = v.getUint32(pos, true)
        floats[i] = v.getFloat32(pos, true)
      }
      ops.push({opcode, argc, animMask, flags, words, floats})
    }
    return {ok: true, code: 0, ops}
  }

  function writeFontGridMetrics(ptr, cap, m) {
    if (!Number.isInteger(cap) || cap < FONT_GRID_METRICS_BYTES || cap > MAX_U32) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, written: 0}
    const c = validateSlice(ptr, cap)
    if (!c.ok) return {ok: false, code: c.code, written: 0}
    const v = new DataView(c.buffer, c.offset, FONT_GRID_METRICS_BYTES)
    v.setFloat32(0, m.cellWidth ?? 0, true)
    v.setFloat32(4, m.cellHeight ?? 0, true)
    v.setFloat32(8, m.ascent ?? 0, true)
    v.setFloat32(12, m.descent ?? 0, true)
    v.setFloat32(16, m.lineGap ?? 0, true)
    v.setFloat32(20, m.underlineOffset ?? 0, true)
    return {ok: true, code: 0, written: FONT_GRID_METRICS_BYTES}
  }

  function writeShapedCells(ptr, cap, cells) {
    if (!Array.isArray(cells) || !Number.isInteger(cap) || cap < 0) return {ok: false, code: WEB_PAL_ERR_INVALID_ARG, written: 0}
    if (cap > MAX_U32) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, written: 0}
    const b = checkedByteLen(cells.length, SHAPED_CELL_BYTES)
    if (!b.ok || b.bytes > cap) return {ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, written: 0}
    const c = validateSlice(ptr, cap)
    if (!c.ok) return {ok: false, code: c.code, written: 0}
    const v = new DataView(c.buffer, c.offset, b.bytes)
    for (let i = 0; i < cells.length; i++) {
      const o = i * SHAPED_CELL_BYTES, x = cells[i]
      v.setUint32(o, x.glyphId >>> 0, true)
      v.setUint32(o + 4, x.clusterStart >>> 0, true)
      v.setUint32(o + 8, x.clusterEnd >>> 0, true)
      v.setFloat32(o + 12, x.advanceX ?? 0, true)
      v.setFloat32(o + 16, x.offsetX ?? 0, true)
      v.setFloat32(o + 20, x.offsetY ?? 0, true)
      v.setUint32(o + 24, (x.flags ?? 0) >>> 0, true)
    }
    return {ok: true, code: 0, written: cells.length}
  }

  function readShapedCells(ptr, n) {
    const b = checkedByteLen(n, SHAPED_CELL_BYTES)
    if (!b.ok) return {ok: false, code: b.code, cells: null}
    const c = validateSlice(ptr, b.bytes)
    if (!c.ok) return {ok: false, code: c.code, cells: null}
    const v = new DataView(c.buffer, c.offset, c.length)
    const cells = new Array(n)
    for (let i = 0; i < n; i++) {
      const o = i * SHAPED_CELL_BYTES
      cells[i] = {
        glyphId: v.getUint32(o, true),
        clusterStart: v.getUint32(o + 4, true),
        clusterEnd: v.getUint32(o + 8, true),
        advanceX: v.getFloat32(o + 12, true),
        offsetX: v.getFloat32(o + 16, true),
        offsetY: v.getFloat32(o + 20, true),
        flags: v.getUint32(o + 24, true),
      }
    }
    return {ok: true, code: 0, cells}
  }

  return {
    getBuffer, freshBytes, freshView, validateSlice,
    readBytesCopy, writeBytes, readUtf8, writeUtf8,
    readF32ArrayCopy, writeF32Array, readU32ArrayCopy,
    readRenderTape, writeFontGridMetrics, writeShapedCells, readShapedCells,
  }
}

export function detectBrowserCapabilities(env = globalThis) {
  let mask = CAP_CANVAS2D_FALLBACK | CAP_PARTIAL_DAMAGE_PRESENT | CAP_FRACTIONAL_DPR |
    CAP_HOST_FONT_METRICS | CAP_HIDDEN_TEXTAREA_IME | CAP_DRAG_DROP_KVT1 | CAP_VIRTUAL_AX_OVERLAY
  if (env?.navigator?.gpu) {
    mask |= CAP_WEBGPU_SDF_PRIMARY | CAP_RING_SCROLL_MONO_GRID | CAP_SHARED_WGSL_SURFACE
    if (typeof env.OffscreenCanvas === "function") mask |= CAP_OFFSCREEN_ZERO_COPY_ATLAS
  }
  if (typeof env?.FontFace === "function") mask |= CAP_PROGRESSIVE_FONT_STREAMING
  if (env?.navigator?.clipboard && typeof env?.ClipboardItem === "function") mask |= CAP_ASYNC_CLIPBOARD_KVT1
  if (typeof env?.createImageBitmap === "function") mask |= CAP_IMAGE_BITMAP_CODEC
  return mask
}
