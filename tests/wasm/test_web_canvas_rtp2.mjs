import assert from "node:assert/strict"
import {readFileSync} from "node:fs"
import test from "node:test"
import {gzipSync} from "node:zlib"
import {
  decodeRtp2Tape,
  executeRtp2Tape,
  createCanvasRoot,
  attachWebGpuCanvas,
  loadVirtualAccessibility,
  dispose,
} from "../../web/runtime/kova-ui-canvas.mjs"
import { decodeOffscreenRtp2 } from "../../web/runtime/kova-ui-offscreen.mjs"

const RTP2_MAGIC = 0x52545032
const encoder = new TextEncoder()

class TapeBuilder {
  constructor() {
    this.parts = []
    this.opCount = 0
  }
  _pushU32(v) {
    const b = new Uint8Array(4)
    new DataView(b.buffer).setUint32(0, v >>> 0, true)
    this.parts.push(b)
  }
  _pushF32(v) {
    const b = new Uint8Array(4)
    new DataView(b.buffer).setFloat32(0, v === 0 ? 0 : v, true)
    this.parts.push(b)
  }
  _pushF32Raw(bits) {
    this._pushU32(bits)
  }
  pushClip(x, y, w, h, r = 0) {
    this._pushU32(1); this._pushF32(x); this._pushF32(y); this._pushF32(w); this._pushF32(h); this._pushF32(r)
    this.opCount++
  }
  popClip() { this._pushU32(2); this.opCount++ }
  fillRect(x, y, w, h, rgba, r = 0) {
    this._pushU32(3); this._pushF32(x); this._pushF32(y); this._pushF32(w); this._pushF32(h); this._pushU32(rgba); this._pushF32(r)
    this.opCount++
  }
  strokeRect(x, y, w, h, rgba, sw, r = 0) {
    this._pushU32(4); this._pushF32(x); this._pushF32(y); this._pushF32(w); this._pushF32(h); this._pushU32(rgba); this._pushF32(sw); this._pushF32(r)
    this.opCount++
  }
  drawText(x, y, rgba, fontSize, text) {
    const utf8 = encoder.encode(text)
    this._pushU32(5); this._pushF32(x); this._pushF32(y); this._pushU32(rgba); this._pushF32(fontSize); this._pushU32(utf8.byteLength)
    this.parts.push(utf8)
    this.opCount++
  }
  pushOpacity(opacity) { this._pushU32(6); this._pushF32(opacity); this.opCount++ }
  popOpacity() { this._pushU32(7); this.opCount++ }
  pushTransform(tx, ty, sx, sy) {
    this._pushU32(8); this._pushF32(tx); this._pushF32(ty); this._pushF32(sx); this._pushF32(sy)
    this.opCount++
  }
  popTransform() { this._pushU32(9); this.opCount++ }
  build(overrideMagic = RTP2_MAGIC, overrideCount = null) {
    const bodyLen = this.parts.reduce((acc, p) => acc + p.byteLength, 0)
    const out = new Uint8Array(8 + bodyLen)
    const dv = new DataView(out.buffer)
    dv.setUint32(0, overrideMagic >>> 0, true)
    dv.setUint32(4, (overrideCount ?? this.opCount) >>> 0, true)
    let off = 8
    for (const p of this.parts) {
      out.set(p, off)
      off += p.byteLength
    }
    return out
  }
}

function createMockCanvas2d({withRoundRect = true} = {}) {
  const calls = []
  const stack = []
  const ctx = {
    globalAlpha: 1,
    fillStyle: "",
    strokeStyle: "",
    lineWidth: 1,
    font: "",
    save() {
      stack.push({
        globalAlpha: this.globalAlpha,
        fillStyle: this.fillStyle,
        strokeStyle: this.strokeStyle,
        lineWidth: this.lineWidth,
        font: this.font,
      })
      calls.push(["save", this.globalAlpha])
    },
    restore() {
      const prev = stack.pop()
      assert.ok(prev, "restore called with empty save stack")
      Object.assign(this, prev)
      calls.push(["restore", this.globalAlpha])
    },
    beginPath() { calls.push(["beginPath"]) },
    rect(x, y, w, h) { calls.push(["rect", x, y, w, h]) },
    clip() { calls.push(["clip"]) },
    fill() { calls.push(["fill", this.fillStyle, this.globalAlpha]) },
    stroke() { calls.push(["stroke", this.strokeStyle, this.lineWidth, this.globalAlpha]) },
    fillRect(x, y, w, h) { calls.push(["fillRect", x, y, w, h, this.fillStyle, this.globalAlpha]) },
    strokeRect(x, y, w, h) { calls.push(["strokeRect", x, y, w, h, this.strokeStyle, this.lineWidth, this.globalAlpha]) },
    fillText(text, x, y) { calls.push(["fillText", text, x, y, this.fillStyle, this.font, this.globalAlpha]) },
    translate(x, y) { calls.push(["translate", x, y]) },
    scale(x, y) { calls.push(["scale", x, y]) },
  }
  if (withRoundRect) {
    ctx.roundRect = (x, y, w, h, r) => { calls.push(["roundRect", x, y, w, h, r]) }
  }
  return {ctx, calls, stack}
}

test("kova-ui-canvas preserves all existing exports and stays within gzip budget", () => {
  assert.equal(typeof createCanvasRoot, "function")
  assert.equal(typeof attachWebGpuCanvas, "function")
  assert.equal(typeof loadVirtualAccessibility, "function")
  assert.equal(typeof dispose, "function")
  assert.equal(typeof decodeRtp2Tape, "function")
  assert.equal(typeof executeRtp2Tape, "function")

  const src = readFileSync(new URL("../../web/runtime/kova-ui-canvas.mjs", import.meta.url))
  const gzBytes = gzipSync(src).length
  // Original file was ~1.35 KiB gz; total must stay comfortably < 3.85 KiB (< 2.5 KiB added)
  assert.ok(gzBytes < 3850, `kova-ui-canvas.mjs gzip (${gzBytes} B) exceeded budget`)
})

test("empty RTP2 tape decodes cleanly with matching Kova/C++ digest", () => {
  const bytes = new TapeBuilder().build()
  assert.equal(bytes.byteLength, 8)
  assert.deepEqual([...bytes.slice(0, 4)], [0x32, 0x50, 0x54, 0x52])

  const decoded = decodeRtp2Tape(bytes)
  assert.equal(decoded.opCount, 0)
  assert.equal(decoded.bytesConsumed, 8)
  assert.equal(decoded.ops.length, 0)
  assert.equal(decoded.digest, 0x4d25767f9dce13f5n)
})

test("Golden Fixture A matches Kova DisplayList and C++ rtp2_decoder byte-for-byte", () => {
  const tb = new TapeBuilder()
  tb.fillRect(1, 2, 30, 40, 0xAABBCCFF, 0)
  tb.drawText(4, 8, 0xFFFFFFFF, 12, "ok")
  const bytes = tb.build()
  assert.equal(bytes.byteLength, 62)

  const decoded = decodeRtp2Tape(bytes)
  assert.equal(decoded.opCount, 2)
  assert.equal(decoded.bytesConsumed, 62)
  assert.equal(decoded.digest, 0x2af5386036c6c2b1n)
  assert.deepEqual(decoded.ops[0], {
    opcode: 3, type: "FillRect", x: 1, y: 2, width: 30, height: 40, colorRgba: 0xAABBCCFF, cornerRadius: 0,
  })
  assert.deepEqual(decoded.ops[1], {
    opcode: 5, type: "DrawTextRun", x: 4, y: 8, colorRgba: 0xFFFFFFFF, fontSize: 12, text: "ok",
  })

  // Also test ArrayBuffer and sub-view DataView slice inputs
  const padded = new Uint8Array(70)
  padded.set(bytes, 4)
  const sub = padded.subarray(4, 66)
  assert.equal(decodeRtp2Tape(sub).digest, 0x2af5386036c6c2b1n)
  assert.equal(decodeRtp2Tape(bytes.buffer).digest, 0x2af5386036c6c2b1n)
})

test("Golden Fixture B executes all 9 opcodes on mock Canvas2D with exact Kova/C++ digest parity", () => {
  const tb = new TapeBuilder()
  tb.pushClip(10, 20, 320, 240, 8)
  tb.pushOpacity(0.75)
  tb.pushTransform(12.5, -4.25, 2, 1.5)
  tb.fillRect(0, 0, 120, 48, 0x38BDF8FF, 6)
  tb.strokeRect(2, 3, 116, 42, 0xF59E0BCC, 2.5, 4)
  tb.drawText(16, 28, 0xFAFAFAFF, 14, "Kova UI ✓")
  tb.popTransform()
  tb.popOpacity()
  tb.popClip()
  const bytes = tb.build()
  assert.equal(bytes.byteLength, 167)

  const {ctx, calls, stack} = createMockCanvas2d({withRoundRect: true})
  const frame = executeRtp2Tape(ctx, bytes)

  assert.equal(frame.opCount, 9)
  assert.equal(frame.bytesConsumed, 167)
  assert.equal(frame.maxClipDepth, 1)
  assert.equal(frame.maxOpacityDepth, 1)
  assert.equal(frame.maxTransformDepth, 1)
  assert.equal(frame.digest, 0x277d374267e5adfan)
  assert.equal(stack.length, 0)
  assert.equal(ctx.globalAlpha, 1)

  assert.deepEqual(calls, [
    ["save", 1],
    ["beginPath"],
    ["roundRect", 10, 20, 320, 240, 8],
    ["clip"],
    // Opacity uses a separate state stack so it can span clip and transform scopes.
    ["save", 0.75],
    ["translate", 12.5, -4.25],
    ["scale", 2, 1.5],
    ["beginPath"],
    ["roundRect", 0, 0, 120, 48, 6],
    ["fill", "rgba(56,189,248,1)", 0.75],
    ["beginPath"],
    ["roundRect", 2, 3, 116, 42, 4],
    ["stroke", "rgba(245,158,11,0.8)", 2.5, 0.75],
    ["fillText", "Kova UI ✓", 16, 28, "rgba(250,250,250,1)", "14px sans-serif", 0.75],
    ["restore", 0.75],
    ["restore", 1],
  ])

  // Fallback path without ctx.roundRect uses rect/fillRect/strokeRect
  const noRr = createMockCanvas2d({withRoundRect: false})
  executeRtp2Tape(noRr.ctx, bytes)
  assert.ok(noRr.calls.some(c => c[0] === "rect" && c[1] === 10))
  assert.ok(noRr.calls.some(c => c[0] === "fillRect" && c[3] === 120))
  assert.ok(noRr.calls.some(c => c[0] === "strokeRect" && c[3] === 116))
  assert.equal(noRr.stack.length, 0)
})

test("negative zero canonicalizes identically to positive zero in FNV-1a digest", () => {
  const pos = new TapeBuilder()
  pos.fillRect(0, 0, 10, 10, 0x112233FF, 0)

  const neg = new TapeBuilder()
  neg._pushU32(3)
  neg._pushF32Raw(0x80000000)
  neg._pushF32Raw(0x80000000)
  neg._pushF32(10)
  neg._pushF32(10)
  neg._pushU32(0x112233FF)
  neg._pushF32Raw(0x80000000)
  neg.opCount = 1

  assert.equal(decodeRtp2Tape(pos.build()).digest, decodeRtp2Tape(neg.build()).digest)
})

test("malformed, truncated, non-finite, and unbalanced RTP2 tapes fail closed without mutating ctx", () => {
  assert.throws(() => decodeRtp2Tape(null), /bytes required/)
  assert.throws(() => decodeRtp2Tape(new Uint8Array(4)), /truncated header/)
  assert.throws(() => decodeRtp2Tape(new TapeBuilder().build(0xDEADBEEF)), /invalid magic/)
  assert.throws(() => decodeRtp2Tape(new TapeBuilder().build(RTP2_MAGIC, 0xffffffff)), /truncated op stream/)

  // Fail-closed execution guarantee: valid FillRect followed by unclosed PushClip -> 0 ctx calls!
  const unclosedClip = new TapeBuilder()
  unclosedClip.fillRect(0, 0, 20, 20, 0xFFFFFFFF, 0)
  unclosedClip.pushClip(0, 0, 10, 10, 0)
  const {ctx, calls} = createMockCanvas2d()
  assert.throws(() => executeRtp2Tape(ctx, unclosedClip.build()), /unclosed clip stack/)
  assert.equal(calls.length, 0)

  // Unclosed opacity & transform
  const unclosedOpacity = new TapeBuilder()
  unclosedOpacity.pushOpacity(0.5)
  assert.throws(() => decodeRtp2Tape(unclosedOpacity.build()), /unclosed opacity stack/)

  const unclosedTransform = new TapeBuilder()
  unclosedTransform.pushTransform(1, 2, 1, 1)
  assert.throws(() => decodeRtp2Tape(unclosedTransform.build()), /unclosed transform stack/)

  // Stack underflows
  const clipUnder = new TapeBuilder(); clipUnder.popClip()
  assert.throws(() => decodeRtp2Tape(clipUnder.build()), /clip stack underflow/)

  const opUnder = new TapeBuilder(); opUnder.popOpacity()
  assert.throws(() => decodeRtp2Tape(opUnder.build()), /opacity stack underflow/)

  const trUnder = new TapeBuilder(); trUnder.popTransform()
  assert.throws(() => decodeRtp2Tape(trUnder.build()), /transform stack underflow/)

  // Truncated op and truncated text
  const validRect = new TapeBuilder()
  validRect.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  const rectBytes = validRect.build()
  assert.throws(() => decodeRtp2Tape(rectBytes.subarray(0, rectBytes.byteLength - 1)), /truncated op/)

  const textTape = new TapeBuilder()
  textTape.drawText(0, 0, 0xFFFFFFFF, 12, "hello")
  const textBytes = textTape.build()
  assert.throws(() => decodeRtp2Tape(textBytes.subarray(0, textBytes.byteLength - 2)), /truncated text/)

  // Trailing bytes
  const withTrail = new Uint8Array(rectBytes.byteLength + 1)
  withTrail.set(rectBytes)
  assert.throws(() => decodeRtp2Tape(withTrail), /trailing bytes/)

  // Unknown opcode
  const badOp = new TapeBuilder()
  badOp._pushU32(99)
  badOp.opCount = 1
  assert.throws(() => decodeRtp2Tape(badOp.build()), /unknown opcode/)

  // NaN / +Inf / negative dimensions / out-of-range opacity
  const nanRect = new TapeBuilder()
  nanRect._pushU32(3); nanRect._pushF32Raw(0x7fc00000); nanRect._pushF32(0); nanRect._pushF32(10); nanRect._pushF32(10); nanRect._pushU32(0xFFFFFFFF); nanRect._pushF32(0)
  nanRect.opCount = 1
  assert.throws(() => decodeRtp2Tape(nanRect.build()), /non-finite/)

  const infTr = new TapeBuilder()
  infTr._pushU32(8); infTr._pushF32Raw(0x7f800000); infTr._pushF32(0); infTr._pushF32(1); infTr._pushF32(1)
  infTr.opCount = 1
  assert.throws(() => decodeRtp2Tape(infTr.build()), /non-finite/)

  const negW = new TapeBuilder()
  negW.fillRect(0, 0, -1, 10, 0xFFFFFFFF, 0)
  assert.throws(() => decodeRtp2Tape(negW.build()), /negative dimension/)

  const badAlpha = new TapeBuilder()
  badAlpha.pushOpacity(1.25); badAlpha.popOpacity()
  assert.throws(() => decodeRtp2Tape(badAlpha.build()), /invalid opacity/)
})

test("PushOpacity pooling reuses OffscreenCanvas, short-circuits opacity >= 1, evicts on resize, and stays clean on throw", () => {
  let constructions = 0
  const constructed = []
  let shouldThrow = false

  const makeMockCtx = (canvas) => {
    const ctx = {
      canvas,
      globalAlpha: 1,
      fillStyle: "",
      strokeStyle: "",
      lineWidth: 1,
      font: "",
      saveDepth: 0,
      clearCount: 0,
      save() { this.saveDepth++ },
      restore() { this.saveDepth-- },
      setTransform() {},
      clearRect() { this.clearCount++ },
      beginPath() {},
      rect() {},
      roundRect() {},
      clip() {},
      fillRect() {
        if (shouldThrow) throw new Error("boom mid-layer")
      },
      strokeRect() {},
      fill() {},
      stroke() {},
      fillText() {},
      drawImage() {},
      getTransform() { return { a: 1, b: 0, c: 0, d: 1, e: 0, f: 0 } },
    }
    return ctx
  }

  class MockOffscreenCanvas {
    constructor(w, h) {
      constructions++
      this.width = w
      this.height = h
      this._ctx = makeMockCtx(this)
      constructed.push(this)
    }
    getContext() { return this._ctx }
  }

  const env = { OffscreenCanvas: MockOffscreenCanvas }
  const rootCanvas = { width: 320, height: 240 }
  const rootCtx = makeMockCtx(rootCanvas)

  // (1) PushOpacity(1.0) short-circuits with 0 OffscreenCanvas allocations
  const noopTape = new TapeBuilder()
  noopTape.pushOpacity(1.0)
  noopTape.fillRect(0, 0, 10, 10, 0xffffffff, 0)
  noopTape.popOpacity()
  executeRtp2Tape(rootCtx, noopTape.build(), env)
  assert.equal(constructions, 0)

  // (2) 120 frames with 4 nested PushOpacity(0.5) layers constructs <= 4 canvases and clears before reuse
  const nestedTape = new TapeBuilder()
  for (let i = 0; i < 4; i++) nestedTape.pushOpacity(0.5)
  nestedTape.fillRect(10, 10, 20, 20, 0x336699ff, 0)
  for (let i = 0; i < 4; i++) nestedTape.popOpacity()
  const nestedBytes = nestedTape.build()
  for (let f = 0; f < 120; f++) {
    executeRtp2Tape(rootCtx, nestedBytes, env)
  }
  assert.equal(constructions, 4)
  for (const off of constructed) {
    assert.equal(off._ctx.saveDepth, 0, "pooled offscreen save stack must stay balanced")
    assert.equal(off._ctx.clearCount, 120, "pooled offscreen must clearRect on every reuse")
  }

  // (3) Mid-frame exception inside PushOpacity restores save stack and keeps pool clean
  shouldThrow = true
  assert.throws(() => executeRtp2Tape(rootCtx, nestedBytes, env), /boom mid-layer/)
  shouldThrow = false
  assert.equal(rootCtx.saveDepth, 0)
  for (const off of constructed) {
    assert.equal(off._ctx.saveDepth, 0, "finally must restore offscreen save stack on throw")
  }
  executeRtp2Tape(rootCtx, nestedBytes, env)
  assert.equal(constructions, 4, "pool remains reusable after exception")

  // (4) Resize evicts old pooled canvases by setting width = height = 0
  rootCanvas.width = 640
  rootCanvas.height = 480
  executeRtp2Tape(rootCtx, nestedBytes, env)
  assert.equal(constructions, 8)
  for (let i = 0; i < 4; i++) {
    assert.equal(constructed[i].width, 0)
    assert.equal(constructed[i].height, 0)
  }
})

test("decodeOffscreenRtp2 rejects overflowing nested PushTransform and f32-overflowing rect/stroke args", () => {
  // 2 nested PushTransform(0, 0, 1e30, 1e30) overflows f32 (1e60 -> Infinity)
  const overflowFill = new TapeBuilder()
  overflowFill.pushTransform(0, 0, 1e30, 1e30)
  overflowFill.pushTransform(0, 0, 1e30, 1e30)
  overflowFill.fillRect(1, 1, 10, 10, 0xFFFFFFFF, 0)
  overflowFill.popTransform()
  overflowFill.popTransform()
  assert.equal(decodeOffscreenRtp2(overflowFill.build()), null)

  const overflowStroke = new TapeBuilder()
  overflowStroke.pushTransform(0, 0, 1e30, 1e30)
  overflowStroke.pushTransform(0, 0, 1e30, 1e30)
  overflowStroke.strokeRect(1, 1, 10, 10, 0xFFFFFFFF, 2, 0)
  overflowStroke.popTransform()
  overflowStroke.popTransform()
  assert.equal(decodeOffscreenRtp2(overflowStroke.build()), null)

  // Single valid transform where strokeWidth * scale overflows f32 in emit(OP_STROKE_WIDTH, ...)
  const overflowStrokeWidth = new TapeBuilder()
  overflowStrokeWidth.pushTransform(0, 0, 1e20, 1e20)
  overflowStrokeWidth.strokeRect(0, 0, 1, 1, 0xFFFFFFFF, 1e20, 0)
  overflowStrokeWidth.popTransform()
  assert.equal(decodeOffscreenRtp2(overflowStrokeWidth.build()), null)
})

test("executeRtp2Tape throws RangeError on overflowing nested PushTransform and cleans up ctx + opacity layers", () => {
  let constructions = 0
  const constructed = []
  const makeMockCtx = (canvas) => ({
    canvas,
    globalAlpha: 1,
    fillStyle: "",
    strokeStyle: "",
    lineWidth: 1,
    font: "",
    saveDepth: 0,
    save() { this.saveDepth++ },
    restore() { this.saveDepth-- },
    setTransform() {},
    clearRect() {},
    beginPath() {},
    rect() {},
    roundRect() {},
    clip() {},
    fillRect() {},
    strokeRect() {},
    fill() {},
    stroke() {},
    fillText() {},
    drawImage() {},
    getTransform() { return { a: 1, b: 0, c: 0, d: 1, e: 0, f: 0 } },
  })
  class MockOffscreenCanvas {
    constructor(w, h) {
      constructions++
      this.width = w
      this.height = h
      this._ctx = makeMockCtx(this)
      constructed.push(this)
    }
    getContext() { return this._ctx }
  }

  const env = { OffscreenCanvas: MockOffscreenCanvas }
  const rootCtx = makeMockCtx({ width: 128, height: 128 })

  // 11 nested PushTransform(0, 0, 1e30, 1e30) inside PushOpacity(0.5) overflows f64 (> 1.8e308)
  const tb = new TapeBuilder()
  tb.pushOpacity(0.5)
  for (let i = 0; i < 11; i++) tb.pushTransform(0, 0, 1e30, 1e30)
  tb.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  for (let i = 0; i < 11; i++) tb.popTransform()
  tb.popOpacity()

  assert.throws(() => executeRtp2Tape(rootCtx, tb.build(), env), RangeError)
  assert.equal(rootCtx.saveDepth, 0, "finally must balance root ctx.restore() on non-finite transform")
  assert.equal(constructions, 1)
  assert.equal(constructed[0]._ctx.saveDepth, 0, "finally must release offscreen opacity layer cleanly")

  // Pool remains reusable with 0 leaked layers
  const okTape = new TapeBuilder()
  okTape.pushOpacity(0.5)
  okTape.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  okTape.popOpacity()
  executeRtp2Tape(rootCtx, okTape.build(), env)
  assert.equal(constructions, 1, "offscreen opacity layer returned to pool without leak")
  assert.equal(rootCtx.saveDepth, 0)
})

test("executeRtp2Tape unwinds save stack and fallback opacity state on RangeError in !canSync ctx", () => {
  // Case 1: PushClip -> PushOpacity(0.5) -> FillRect -> 11x PushTransform(0, 0, 1e30, 1e30)
  const tb1 = new TapeBuilder()
  tb1.pushClip(0, 0, 100, 100, 0)
  tb1.pushOpacity(0.5)
  tb1.fillRect(0, 0, 10, 10, 0xFF0000FF, 0)
  for (let i = 0; i < 11; i++) tb1.pushTransform(0, 0, 1e30, 1e30)
  tb1.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  for (let i = 0; i < 11; i++) tb1.popTransform()
  tb1.popOpacity()
  tb1.popClip()

  const mock1 = createMockCanvas2d({withRoundRect: true})
  mock1.ctx.fillStyle = "#111"
  mock1.ctx.strokeStyle = "#222"
  mock1.ctx.lineWidth = 3
  mock1.ctx.font = "12px monospace"
  assert.throws(() => executeRtp2Tape(mock1.ctx, tb1.build()), RangeError)
  assert.equal(mock1.stack.length, 0, "!canSync save stack must unwind to 0 on RangeError")
  assert.equal(mock1.ctx.globalAlpha, 1, "!canSync globalAlpha must be restored to 1")
  assert.equal(mock1.ctx.fillStyle, "#111")
  assert.equal(mock1.ctx.strokeStyle, "#222")
  assert.equal(mock1.ctx.lineWidth, 3)
  assert.equal(mock1.ctx.font, "12px monospace")

  // Case 2: PushOpacity(0.5) outside PushClip -> 11x PushTransform(0, 0, 1e30, 1e30)
  // Verifies ctx.restore() unwinding does not clobber globalAlpha back to 0.5.
  const tb2 = new TapeBuilder()
  tb2.pushOpacity(0.5)
  tb2.pushClip(0, 0, 100, 100, 0)
  for (let i = 0; i < 11; i++) tb2.pushTransform(0, 0, 1e30, 1e30)
  tb2.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  for (let i = 0; i < 11; i++) tb2.popTransform()
  tb2.popClip()
  tb2.popOpacity()

  const mock2 = createMockCanvas2d({withRoundRect: true})
  assert.throws(() => executeRtp2Tape(mock2.ctx, tb2.build()), RangeError)
  assert.equal(mock2.stack.length, 0, "!canSync save stack must unwind to 0 when PushOpacity wraps PushClip")
  assert.equal(mock2.ctx.globalAlpha, 1, "!canSync globalAlpha must stay restored to 1 after ctx.restore()")

  // Case 3: PushClip -> draw ops mutating fillStyle/strokeStyle/lineWidth/font -> PushOpacity(0.5) -> 11x PushTransform(1e30)
  // Verifies LIFO unwind restores PushOpacity before outer PushClip ctx.restore() so dirty paint props are not written back.
  const tb3 = new TapeBuilder()
  tb3.pushClip(0, 0, 100, 100, 0)
  tb3.fillRect(0, 0, 10, 10, 0xFF0000FF, 0)
  tb3.strokeRect(2, 2, 8, 8, 0x00FF00FF, 7, 0)
  tb3.drawText(4, 12, 0x0000FFFF, 18, "dirty")
  tb3.pushOpacity(0.5)
  for (let i = 0; i < 11; i++) tb3.pushTransform(0, 0, 1e30, 1e30)
  tb3.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  for (let i = 0; i < 11; i++) tb3.popTransform()
  tb3.popOpacity()
  tb3.popClip()

  const mock3 = createMockCanvas2d({withRoundRect: true})
  mock3.ctx.fillStyle = "#111"
  mock3.ctx.strokeStyle = "#222"
  mock3.ctx.lineWidth = 3
  mock3.ctx.font = "12px monospace"
  assert.throws(() => executeRtp2Tape(mock3.ctx, tb3.build()), RangeError)
  assert.equal(mock3.stack.length, 0, "!canSync save stack must unwind to 0 on interleaved PushClip -> draw -> PushOpacity")
  assert.equal(mock3.ctx.globalAlpha, 1, "!canSync globalAlpha must be restored to 1")
  assert.equal(mock3.ctx.fillStyle, "#111", "!canSync fillStyle must not be clobbered by inner PushOpacity state")
  assert.equal(mock3.ctx.strokeStyle, "#222", "!canSync strokeStyle must not be clobbered by inner PushOpacity state")
  assert.equal(mock3.ctx.lineWidth, 3, "!canSync lineWidth must not be clobbered by inner PushOpacity state")
  assert.equal(mock3.ctx.font, "12px monospace", "!canSync font must not be clobbered by inner PushOpacity state")

  // Case 4: Multi-layer alternating nesting (PushOpacity -> PushClip -> draw -> PushOpacity -> draw -> PushTransform -> 11x PushTransform)
  const tb4 = new TapeBuilder()
  tb4.pushOpacity(0.5)
  tb4.pushClip(0, 0, 80, 80, 0)
  tb4.fillRect(0, 0, 10, 10, 0xFF0000FF, 0)
  tb4.pushOpacity(0.5)
  tb4.strokeRect(1, 1, 5, 5, 0x00FF00FF, 9, 0)
  tb4.pushTransform(4, 4, 2, 2)
  tb4.drawText(0, 10, 0x0000FFFF, 24, "nested")
  for (let i = 0; i < 11; i++) tb4.pushTransform(0, 0, 1e30, 1e30)
  tb4.fillRect(0, 0, 10, 10, 0xFFFFFFFF, 0)
  for (let i = 0; i < 11; i++) tb4.popTransform()
  tb4.popTransform()
  tb4.popOpacity()
  tb4.popClip()
  tb4.popOpacity()

  const mock4 = createMockCanvas2d({withRoundRect: true})
  mock4.ctx.globalAlpha = 0.8
  mock4.ctx.fillStyle = "#aaa"
  mock4.ctx.strokeStyle = "#bbb"
  mock4.ctx.lineWidth = 2
  mock4.ctx.font = "10px serif"
  assert.throws(() => executeRtp2Tape(mock4.ctx, tb4.build()), RangeError)
  assert.equal(mock4.stack.length, 0, "!canSync save stack must unwind to 0 on multi-layer alternating nesting")
  assert.equal(mock4.ctx.globalAlpha, 0.8, "!canSync globalAlpha must be restored to caller initial value")
  assert.equal(mock4.ctx.fillStyle, "#aaa")
  assert.equal(mock4.ctx.strokeStyle, "#bbb")
  assert.equal(mock4.ctx.lineWidth, 2)
  assert.equal(mock4.ctx.font, "10px serif")
})
