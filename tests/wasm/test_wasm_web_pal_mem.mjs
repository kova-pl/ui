import assert from "node:assert/strict"
import {readFileSync} from "node:fs"
import test from "node:test"
import {
  CAP_ASYNC_CLIPBOARD_KVT1,
  CAP_CANVAS2D_FALLBACK,
  CAP_FRACTIONAL_DPR,
  CAP_OFFSCREEN_ZERO_COPY_ATLAS,
  CAP_PARTIAL_DAMAGE_PRESENT,
  CAP_WEBGPU_SDF_PRIMARY,
  FONT_GRID_METRICS_BYTES,
  SHAPED_CELL_BYTES,
  WEB_PAL_ABI_VERSION,
  WEB_PAL_ERR_EXCEEDS_LIMIT,
  WEB_PAL_ERR_INVALID_ARG,
  WEB_PAL_ERR_OUT_OF_BOUNDS,
  WEB_PAL_OK,
  createWasmMemoryBridge,
  detectBrowserCapabilities,
  validateLinearSlice,
} from "../../web/runtime/kova-ui-wasm-mem.mjs"

const OP_RECT = 7
const OP_ROUNDED_RECT = 8
const OP_FILL_COLOR = 16
const OP_FILL = 24

const FORBIDDEN_MODULES = new Set([
  "env",
  "wasi_snapshot_preview1",
  "wasi_unstable",
  "emscripten",
])
const ALLOWED_MODULES = new Set(["kova:web_pal", "kova:ui"])

function encodeTapeOps(ops) {
  let words = 0
  for (const op of ops) words += 1 + op.args.length
  const out = new Uint8Array(words * 4)
  const view = new DataView(out.buffer)
  let pos = 0
  for (const op of ops) {
    const hdr =
      (op.opcode & 0xff) |
      ((op.args.length & 0xff) << 8) |
      (((op.animMask ?? 0) & 0xff) << 16) |
      (((op.flags ?? 0) & 0xff) << 24)
    view.setUint32(pos, hdr >>> 0, true)
    pos += 4
    for (let i = 0; i < op.args.length; i++) {
      if (op.animMask && (op.animMask & (1 << i))) {
        view.setUint32(pos, op.args[i] >>> 0, true)
      } else {
        view.setFloat32(pos, op.args[i], true)
      }
      pos += 4
    }
  }
  return out
}

test("bounds, null-pointer, UTF-8, and RenderTape validation fail closed", () => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 4})
  const mem = createWasmMemoryBridge(memory)

  assert.equal(validateLinearSlice(memory, 0, 16).code, WEB_PAL_ERR_INVALID_ARG)
  assert.equal(validateLinearSlice(memory, 65536, 4).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(validateLinearSlice(memory, 65532, 8).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(validateLinearSlice(memory, 0, 0).ok, true)

  // Invalid UTF-8 byte sequence fails closed with WEB_PAL_ERR_INVALID_ARG
  const badUtf8 = new Uint8Array([0xff, 0xfe, 0x80])
  assert.equal(mem.writeBytes(64, badUtf8, 16).ok, true)
  const badRead = mem.readUtf8(64, 3)
  assert.equal(badRead.ok, false)
  assert.equal(badRead.code, WEB_PAL_ERR_INVALID_ARG)

  // Truncated RenderTape fails closed
  assert.equal(mem.writeBytes(128, new Uint8Array([7, 4, 0, 0, 0, 0, 0, 0]), 8).ok, true)
  const trunc = mem.readRenderTape(128, 8)
  assert.equal(trunc.ok, false)
  assert.equal(trunc.code, WEB_PAL_ERR_INVALID_ARG)

  // Exceeding maxOps fails closed with WEB_PAL_ERR_EXCEEDS_LIMIT
  const smallTape = encodeTapeOps([
    {opcode: OP_FILL_COLOR, args: [0.5, 0, 0, 1]},
    {opcode: OP_FILL_COLOR, args: [1, 0, 0, 1]},
  ])
  assert.equal(mem.writeBytes(256, smallTape, smallTape.byteLength).ok, true)
  const over = mem.readRenderTape(256, smallTape.byteLength, 1)
  assert.equal(over.ok, false)
  assert.equal(over.code, WEB_PAL_ERR_EXCEEDS_LIMIT)
})

test("detectBrowserCapabilities distinguishes WebGPU vs Canvas2D fallback and fractional DPR", () => {
  const fallbackOnly = detectBrowserCapabilities({navigator: {}})
  assert.equal((fallbackOnly & CAP_WEBGPU_SDF_PRIMARY) !== 0, false)
  assert.equal((fallbackOnly & CAP_CANVAS2D_FALLBACK) !== 0, true)
  assert.equal((fallbackOnly & CAP_PARTIAL_DAMAGE_PRESENT) !== 0, true)
  assert.equal((fallbackOnly & CAP_FRACTIONAL_DPR) !== 0, true)

  const webgpuEnv = detectBrowserCapabilities({
    navigator: {gpu: {}, clipboard: {}},
    OffscreenCanvas: function OffscreenCanvas() {},
    ClipboardItem: function ClipboardItem() {},
    FontFace: function FontFace() {},
    createImageBitmap: function createImageBitmap() {},
  })
  assert.equal((webgpuEnv & CAP_WEBGPU_SDF_PRIMARY) !== 0, true)
  assert.equal((webgpuEnv & CAP_OFFSCREEN_ZERO_COPY_ATLAS) !== 0, true)
  assert.equal((webgpuEnv & CAP_ASYNC_CLIPBOARD_KVT1) !== 0, true)
})

test("16 consecutive memory.grow events preserve RenderTape, FontGridMetrics, ShapedCell, and UTF-8 integrity with zero detached ArrayBuffer errors", () => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 64})
  const mem = createWasmMemoryBridge(() => memory)
  const GROW_ROUNDS = 16

  for (let round = 1; round <= GROW_ROUNDS; round++) {
    const prevBuf = memory.buffer
    const staleView = new Uint8Array(prevBuf)
    const oldPages = memory.grow(1)
    assert.equal(oldPages, round)
    // Confirm the previous ArrayBuffer was genuinely detached by V8.
    assert.equal(prevBuf.byteLength, 0)
    assert.equal(staleView.byteLength, 0)

    const pageBase = oldPages * 65536
    const tapePtr = pageBase + 256
    const metricsPtr = pageBase + 2048
    const cellsPtr = pageBase + 4096
    const utf8Ptr = pageBase + 8192

    // 1. Write & decode RenderTape on the newly grown page
    const tapeBytes = encodeTapeOps([
      {opcode: OP_FILL_COLOR, flags: 1, args: [round / 16, 0, 0, 1]},
      {
        opcode: OP_ROUNDED_RECT,
        flags: 2,
        animMask: 1 << 4,
        args: [round * 10, round * 20, 320, 180, round],
      },
      {opcode: OP_RECT, flags: 0, args: [round, 40, 64, 48]},
    ])
    const wTape = mem.writeBytes(tapePtr, tapeBytes, tapeBytes.byteLength)
    assert.equal(wTape.ok, true)
    const rTape = mem.readRenderTape(tapePtr, tapeBytes.byteLength)
    assert.equal(rTape.ok, true)
    assert.equal(rTape.ops.length, 3)
    assert.equal(rTape.ops[0].opcode, OP_FILL_COLOR)
    assert.equal(rTape.ops[1].opcode, OP_ROUNDED_RECT)
    assert.equal(rTape.ops[1].animMask, 16)
    assert.equal(rTape.ops[1].words[4], round)
    assert.equal(rTape.ops[2].opcode, OP_RECT)
    assert.equal(rTape.ops[2].floats[0], round)

    // 2. Write & verify 24-byte FontGridMetrics
    const wMetrics = mem.writeFontGridMetrics(metricsPtr, FONT_GRID_METRICS_BYTES, {
      cellWidth: 8.5 + round * 0.25,
      cellHeight: 18.0,
      ascent: 14.0,
      descent: 4.0,
      lineGap: 2.0,
      underlineOffset: -2.5,
    })
    assert.equal(wMetrics.ok, true)
    const rMetrics = mem.readF32ArrayCopy(metricsPtr, 6)
    assert.equal(rMetrics.ok, true)
    assert.equal(rMetrics.values[0], 8.5 + round * 0.25)
    assert.equal(rMetrics.values[5], -2.5)

    // 3. Write & read back 28-byte ShapedCell structs (paragraph shaping write-back)
    const expectedCells = [
      {
        glyphId: 1000 + round,
        clusterStart: 0,
        clusterEnd: 3,
        advanceX: 12.5,
        offsetX: 0.25,
        offsetY: -0.5,
        flags: 1,
      },
      {
        glyphId: 2000 + round,
        clusterStart: 3,
        clusterEnd: 7,
        advanceX: 16.0,
        offsetX: 0.0,
        offsetY: 0.0,
        flags: 2,
      },
    ]
    const wCells = mem.writeShapedCells(cellsPtr, expectedCells.length * SHAPED_CELL_BYTES, expectedCells)
    assert.equal(wCells.ok, true)
    assert.equal(wCells.written, 2)
    const rCells = mem.readShapedCells(cellsPtr, 2)
    assert.equal(rCells.ok, true)
    assert.deepEqual(rCells.cells, expectedCells)

    // 4. UTF-8 multi-byte (ASCII + CJK + Emoji) round-trip
    const sample = `round-${round}:自绘引擎🚀`
    const wUtf8 = mem.writeUtf8(utf8Ptr, 128, sample)
    assert.equal(wUtf8.ok, true)
    const rUtf8 = mem.readUtf8(utf8Ptr, wUtf8.written)
    assert.equal(rUtf8.ok, true)
    assert.equal(rUtf8.text, sample)
  }

  assert.equal(memory.buffer.byteLength, (1 + GROW_ROUNDS) * 65536)
})

test("compiled freestanding SceneCore + RenderTape Wasm module has zero env/wasi imports and survives 16x memory.grow", async (t) => {
  const fixturePath = process.env.KOVA_WASM_FIXTURE
  if (!fixturePath) {
    t.skip("set KOVA_WASM_FIXTURE=/path/to/fixture_scene_tape_web_pal.wasm to run compiled Wasm gate")
    return
  }

  const wasmBytes = readFileSync(fixturePath)
  const mod = new WebAssembly.Module(wasmBytes)
  const imports = WebAssembly.Module.imports(mod)
  assert.ok(imports.length > 0, "expected explicit kova:web_pal imports")
  for (const imp of imports) {
    assert.equal(
      FORBIDDEN_MODULES.has(imp.module),
      false,
      `forbidden import namespace detected: ${imp.module}.${imp.name}`,
    )
    assert.equal(
      ALLOWED_MODULES.has(imp.module),
      true,
      `unexpected import namespace: ${imp.module}.${imp.name}`,
    )
  }

  let wasmMemory = null
  const mem = createWasmMemoryBridge(() => wasmMemory)
  const submittedFrames = []
  let monoBase = 1_000_000_000n

  const webPalImports = {
    web_pal_query_capabilities: () =>
      CAP_WEBGPU_SDF_PRIMARY | CAP_CANVAS2D_FALLBACK | CAP_PARTIAL_DAMAGE_PRESENT | CAP_FRACTIONAL_DPR,
    web_pal_surface_create: (slot, _w, _h, _dpr, _backend) => (1n << 32n) | BigInt(slot >>> 0),
    web_pal_surface_submit_tape: (handle, frameId, tapePtr, tapeLen, slotsPtr, slotCount) => {
      assert.equal(handle, (1n << 32n) | 7n)
      const decoded = mem.readRenderTape(tapePtr, tapeLen)
      if (!decoded.ok) return decoded.code
      assert.equal(slotCount, 1)
      const slots = mem.readF32ArrayCopy(slotsPtr, slotCount)
      if (!slots.ok) return slots.code
      const roundedRect = decoded.ops[1]
      assert.equal(roundedRect.animMask, 1 << 4)
      assert.equal(slots.values[roundedRect.words[4] - 1], 6)
      submittedFrames.push({frameId, ops: decoded.ops})
      return WEB_PAL_OK
    },
    web_pal_surface_present: () => WEB_PAL_OK,
    web_pal_monotonic_ns: () => {
      monoBase += 16_666_667n
      return monoBase
    },
    web_pal_font_query_grid_metrics: (_key, _fp, _fl, _sz, _dpr, _wf, outPtr, outCap) => {
      const res = mem.writeFontGridMetrics(outPtr, outCap, {
        cellWidth: 9.0,
        cellHeight: 18.0,
        ascent: 14.0,
        descent: 4.0,
        lineGap: 2.0,
        underlineOffset: -2.0,
      })
      return res.code
    },
    web_pal_font_shape_complex_span: (_key, utf8Ptr, utf8Len, _dir, outPtr, outCellCount) => {
      assert.equal(outCellCount, 2, "shaping capacity is a count of ShapedCells")
      const input = mem.readUtf8(utf8Ptr, utf8Len)
      if (!input.ok) return input.code
      assert.equal(input.text, "אב")
      const outBytes = outCellCount * SHAPED_CELL_BYTES
      const res = mem.writeShapedCells(outPtr, outBytes, [
        {glyphId: 42, clusterStart: 0, clusterEnd: 2, advanceX: 9.0, offsetX: 0, offsetY: 0, flags: 0},
        {glyphId: 43, clusterStart: 2, clusterEnd: 4, advanceX: 9.0, offsetX: 0, offsetY: 0, flags: 0},
      ])
      return res.ok ? res.written : res.code
    },
  }

  const instance = await WebAssembly.instantiate(mod, {"kova:web_pal": webPalImports})
  wasmMemory = instance.exports.memory
  assert.ok(wasmMemory instanceof WebAssembly.Memory)

  assert.equal(instance.exports.kova_web_abi_version(), WEB_PAL_ABI_VERSION)
  assert.equal(instance.exports.kova_web_test_pruned_os_stubs(), WEB_PAL_OK)

  const t1 = instance.exports.kova_web_test_monotonic_ns()
  const t2 = instance.exports.kova_web_test_monotonic_ns()
  assert.ok(t2 > t1, "monotonic clock must advance via kova:web_pal")

  const surfaceHandle = instance.exports.kova_web_app_init(7, 1280.0, 720.0, 1.5, 0)
  assert.equal(surfaceHandle, (1n << 32n) | 7n)

  // Trigger >= 16 consecutive linear memory.grow expansions inside Wasm (retaining ballast
  // across frames so each iteration genuinely grows linear memory and detaches ArrayBuffer)
  // while submitting RenderTape and round-tripping FontGridMetrics + ShapedCell.
  let growCount = 0
  const retainedBallast = []
  for (let i = 1; i <= 16; i++) {
    const beforeBytes = wasmMemory.buffer.byteLength
    const prevBuf = wasmMemory.buffer
    const ballastPtr = instance.exports.kova_web_test_alloc_ballast(131072)
    assert.ok(ballastPtr !== 0, `ballast allocation failed at frame ${i}`)
    retainedBallast.push(ballastPtr)
    const rc = instance.exports.kova_web_test_scene_tape_grow(surfaceHandle, BigInt(i), 0)
    assert.equal(rc, WEB_PAL_OK, `frame ${i} failed with rc=${rc}`)
    const afterBytes = wasmMemory.buffer.byteLength
    if (afterBytes > beforeBytes) {
      assert.equal(prevBuf.byteLength, 0, "old ArrayBuffer should be detached after memory.grow")
      growCount += 1
    }
  }
  for (const p of retainedBallast) {
    instance.exports.kova_web_test_free_ballast(p)
  }
  assert.ok(growCount >= 16, `expected >= 16 memory.grow events, observed ${growCount}`)
  assert.equal(submittedFrames.length, 16)
  for (let i = 0; i < 16; i++) {
    assert.equal(submittedFrames[i].frameId, BigInt(i + 1))
    assert.equal(submittedFrames[i].ops.length, 4)
    assert.equal(submittedFrames[i].ops[0].opcode, OP_FILL_COLOR)
    assert.deepEqual([...submittedFrames[i].ops[0].floats], [0.25, 0, 0, 1])
    assert.equal(submittedFrames[i].ops[1].opcode, OP_ROUNDED_RECT)
    assert.equal(submittedFrames[i].ops[2].opcode, OP_RECT)
    assert.equal(submittedFrames[i].ops[3].opcode, OP_FILL)
  }
})

test("overflowing u32 slice lengths and element-stride multiplications fail closed without RangeError or partial writes", () => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 4})
  const mem = createWasmMemoryBridge(() => memory)
  const U32_WRAP_ZERO = 0x1_0000_0000
  const U32_WRAP_FOUR = 0x1_0000_0004
  const F32_WRAP_ZERO = 0x4000_0000 // 0x4000_0000 * 4 === 0x1_0000_0000
  const F32_WRAP_ONE = 0x4000_0001 // 0x4000_0001 * 4 === 0x1_0000_0004
  const CELL_WRAP_OVER = 153_391_690 // 153_391_690 * 28 === 0x1_0000_0018

  // 1. Byte lengths exceeding u32 range are rejected before any narrowing
  for (const badLen of [U32_WRAP_ZERO, U32_WRAP_FOUR, 0x2_0000_0000, Number.MAX_SAFE_INTEGER]) {
    const s = validateLinearSlice(memory, 64, badLen)
    assert.equal(s.ok, false)
    assert.equal(s.code, WEB_PAL_ERR_OUT_OF_BOUNDS)

    const rBytes = mem.readBytesCopy(64, badLen)
    assert.equal(rBytes.ok, false)
    assert.equal(rBytes.code, WEB_PAL_ERR_OUT_OF_BOUNDS)

    const rUtf8 = mem.readUtf8(64, badLen)
    assert.equal(rUtf8.ok, false)
    assert.equal(rUtf8.code, WEB_PAL_ERR_OUT_OF_BOUNDS)

    const rTape = mem.readRenderTape(64, badLen)
    assert.equal(rTape.ok, false)
    assert.equal(rTape.code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  }

  // 2. 4-byte element array multiplication overflow (f32 & u32) fails closed with no RangeError
  for (const badCount of [F32_WRAP_ZERO, F32_WRAP_ONE, Number.MAX_SAFE_INTEGER]) {
    const rF32 = mem.readF32ArrayCopy(64, badCount)
    assert.equal(rF32.ok, false)
    assert.equal(rF32.code, WEB_PAL_ERR_OUT_OF_BOUNDS)

    const rU32 = mem.readU32ArrayCopy(64, badCount)
    assert.equal(rU32.ok, false)
    assert.equal(rU32.code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  }

  // 3. 28-byte ShapedCell multiplication overflow fails closed with no RangeError
  for (const badCells of [CELL_WRAP_OVER, 0x1000_0000, Number.MAX_SAFE_INTEGER]) {
    const rCells = mem.readShapedCells(64, badCells)
    assert.equal(rCells.ok, false)
    assert.equal(rCells.code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  }

  // 4. Null pointer + genuine zero length vs. null pointer + non-zero / overflowing length,
  //    and Wasm signed i32 pointer conversion semantics
  assert.equal(validateLinearSlice(memory, 0, 0).ok, true)
  assert.deepEqual(mem.readBytesCopy(0, 0), {ok: true, code: 0, bytes: new Uint8Array(0)})
  assert.deepEqual(mem.readF32ArrayCopy(0, 0), {ok: true, code: 0, values: new Float32Array(0)})
  assert.deepEqual(mem.readU32ArrayCopy(0, 0), {ok: true, code: 0, values: new Uint32Array(0)})
  assert.deepEqual(mem.readShapedCells(0, 0), {ok: true, code: 0, cells: []})
  assert.deepEqual(mem.writeBytes(0, new Uint8Array(0), 0), {ok: true, code: 0, written: 0})
  assert.deepEqual(mem.writeF32Array(0, 0, []), {ok: true, code: 0, written: 0})
  assert.deepEqual(mem.writeShapedCells(0, 0, []), {ok: true, code: 0, written: 0})

  assert.equal(validateLinearSlice(memory, 0, 4).code, WEB_PAL_ERR_INVALID_ARG)
  assert.equal(validateLinearSlice(memory, 0, U32_WRAP_ZERO).ok, false)
  assert.equal(validateLinearSlice(memory, 0, U32_WRAP_ZERO).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(validateLinearSlice(memory, -1, 0).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(validateLinearSlice(memory, -0x8000_0000, 4).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(validateLinearSlice(memory, 0x1_0000_0040, 4).code, WEB_PAL_ERR_INVALID_ARG)

  // 5. Failed writes leave target linear memory completely unchanged (no partial writes)
  const sentinelPtr = 1024
  const sentinelLen = 64
  const sentinel = new Uint8Array(sentinelLen).fill(0x5a)
  assert.equal(mem.writeBytes(sentinelPtr, sentinel, sentinelLen).ok, true)

  const sampleCells = [
    {glyphId: 7, clusterStart: 0, clusterEnd: 1, advanceX: 8, offsetX: 0, offsetY: 0, flags: 0},
    {glyphId: 8, clusterStart: 1, clusterEnd: 2, advanceX: 8, offsetX: 0, offsetY: 0, flags: 0},
  ]

  assert.equal(mem.writeBytes(sentinelPtr, new Uint8Array([1, 2, 3, 4]), U32_WRAP_FOUR).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeF32Array(sentinelPtr, F32_WRAP_ZERO, [1.5, 2.5]).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeF32Array(sentinelPtr, F32_WRAP_ONE, [1.5, 2.5]).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeShapedCells(sentinelPtr, CELL_WRAP_OVER * SHAPED_CELL_BYTES, sampleCells).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeFontGridMetrics(sentinelPtr, U32_WRAP_ZERO + FONT_GRID_METRICS_BYTES, {cellWidth: 9}).code, WEB_PAL_ERR_OUT_OF_BOUNDS)

  assert.deepEqual(new Uint8Array(memory.buffer, sentinelPtr, sentinelLen), sentinel)

  // Tail-of-memory partial-write guard
  const tailPtr = memory.buffer.byteLength - 4
  const tailSentinel = new Uint8Array([0xa1, 0xb2, 0xc3, 0xd4])
  assert.equal(mem.writeBytes(tailPtr, tailSentinel, 4).ok, true)
  assert.equal(mem.writeF32Array(tailPtr, 2, [1.0, 2.0]).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeShapedCells(tailPtr, SHAPED_CELL_BYTES, [sampleCells[0]]).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.deepEqual(new Uint8Array(memory.buffer, tailPtr, 4), tailSentinel)

  // 6. Re-acquire valid ArrayBuffer after memory.grow while still rejecting overflowing lengths
  const detachedBuf = memory.buffer
  memory.grow(1)
  assert.equal(detachedBuf.byteLength, 0)
  const grownPtr = 65536 + 128
  assert.equal(validateLinearSlice(memory, grownPtr, U32_WRAP_ZERO).code, WEB_PAL_ERR_OUT_OF_BOUNDS)
  assert.equal(mem.writeF32Array(grownPtr, 2, [3.25, -4.5]).ok, true)
  const grownRead = mem.readF32ArrayCopy(grownPtr, 2)
  assert.equal(grownRead.ok, true)
  assert.deepEqual([...grownRead.values], [3.25, -4.5])
})
