import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { dirname, resolve } from 'node:path'
import test from 'node:test'
import { fileURLToPath } from 'node:url'

import {
  OP_BEGIN_PATH, OP_MOVE_TO, OP_LINE_TO, OP_QUAD_TO, OP_CUBIC_TO,
  OP_ARC_TO, OP_ELLIPSE_TO, OP_RECT, OP_ROUNDED_RECT, OP_CLOSE_PATH,
  OP_SAVE, OP_RESTORE, OP_TRANSLATE, OP_ROTATE, OP_SCALE,
  OP_TRANSFORM, OP_FILL_COLOR, OP_STROKE_COLOR, OP_STROKE_WIDTH,
  OP_LINEAR_GRADIENT, OP_RADIAL_GRADIENT, OP_COLOR_STOP, OP_SHADOW,
  OP_CLIP, OP_FILL, OP_STROKE, OP_DRAW_TEXT,
  OP_DRAW_PARAGRAPH_SPAN, OP_DRAW_BITMAP, OP_PUSH_LINEAR_MASK, OP_POP_MASK,
  TAPE_FLAG_COLOR_TOKEN,
  SurfaceSlotPhase, FramePresentStatus, RenderBackendKind,
  SDF_UBER_SHADER_WGSL,
  decodeRenderTape, prewarmWebGpuSdfPipeline, createZeroCopyVectorAtlas, buildSdfInstancesFromTape,
  replayTapeCanvas2d, createWebSurfaceManager,
} from '../../web/runtime/kova-ui-surface.mjs'
import { resetSharedGpuDevice, getSharedGpuDevice, createCustomShaderLayer } from '../../web/runtime/kova-ui-shader.mjs'
import { executeRtp2Tape } from '../../web/runtime/kova-ui-canvas.mjs'

const __dirname = dirname(fileURLToPath(import.meta.url))
const REPO_ROOT = resolve(__dirname, '../..')

// ---------------------------------------------------------------------------
// RenderTape Binary Encoder Helper (matches x/infra/render/tape.kova)
// ---------------------------------------------------------------------------

class TapeBuilder {
  constructor() {
    this.chunks = []
  }

  pushU32(v) {
    const b = new Uint8Array(4)
    new DataView(b.buffer).setUint32(0, v >>> 0, true)
    this.chunks.push(b)
  }

  pushF32(v) {
    const b = new Uint8Array(4)
    new DataView(b.buffer).setFloat32(0, v, true)
    this.chunks.push(b)
  }

  pushBytes(u8) {
    this.chunks.push(u8)
  }

  emit(opcode, args = [], flags = 0, animMask = 0) {
    const hdr = (opcode & 0xff) | ((args.length & 0xff) << 8) | ((animMask & 0xff) << 16) | ((flags & 0xff) << 24)
    this.pushU32(hdr)
    for (let i = 0; i < args.length; i++) {
      const a = args[i]
      if (typeof a === 'object' && a !== null && 'u32' in a) this.pushU32(a.u32)
      else this.pushF32(a)
    }
  }

  toUint8Array() {
    let total = 0
    for (const c of this.chunks) total += c.byteLength
    const out = new Uint8Array(total)
    let off = 0
    for (const c of this.chunks) {
      out.set(c, off)
      off += c.byteLength
    }
    return out
  }
}

// ---------------------------------------------------------------------------
// Mock WebGPU & OffscreenCanvas & Software Pixel Rasterizer for SSIM Oracle
// ---------------------------------------------------------------------------

function createMockWebGpuEnv({ adapterNull = false, supportCopyTexture = true, readbackBytes = null } = {}) {
  const stats = {
    devicesCreated: 0,
    shaderModules: 0,
    pipelinesAsync: 0,
    submits: 0,
    draws: 0,
    instancedDraws: [],
    scissorRects: [],
    renderPasses: [],
    copyTextureCalls: [],
    copyExternalImageCalls: 0,
    writeBufferCalls: 0,
    writeTextureCalls: [],
    getImageDataCalls: 0,
    shaderDraws: 0,
    activeDevice: null,
  }

  function makeDevice() {
    stats.devicesCreated++
    let resolveLost
    const lost = new Promise(r => { resolveLost = r })
    let destroyed = false
    const device = {
      id: stats.devicesCreated,
      limits: { maxTextureDimension2D: 8192 },
      lost,
      destroy() {
        if (destroyed) return
        destroyed = true
        resolveLost({ reason: 'destroyed', message: 'simulated device.destroy()' })
      },
      createShaderModule({ code }) {
        stats.shaderModules++
        return { code }
      },
      createBindGroupLayout({ entries }) { return { entries } },
      createPipelineLayout({ bindGroupLayouts }) { return { bindGroupLayouts } },
      createRenderPipeline(desc) {
        return { desc, entryPoint: desc.vertex?.entryPoint }
      },
      async createRenderPipelineAsync(desc) {
        stats.pipelinesAsync++
        await Promise.resolve()
        return { desc, entryPoint: desc.vertex?.entryPoint }
      },
      createSampler(desc) { return { desc } },
      createTexture(desc) {
        if (desc?.size?.width > device.limits.maxTextureDimension2D ||
            desc?.size?.height > device.limits.maxTextureDimension2D) {
          throw new Error('Texture dimension exceeds maxTextureDimension2D')
        }
        return { desc, createView: () => ({ textureDesc: desc }), destroy() {} }
      },
      createBuffer(desc) {
        const buffer = { size: desc.size, usage: desc.usage, destroy() {} }
        if (readbackBytes && (desc.usage & 1) !== 0) {
          buffer.mapAsync = async () => {}
          buffer.getMappedRange = () => readbackBytes
          buffer.unmap = () => {}
        }
        return buffer
      },
      createBindGroup(desc) { return { desc } },
      createCommandEncoder() {
        if (destroyed) throw new Error('GPUDevice is lost')
        const encoder = {
          beginRenderPass(desc) {
            let currentPipe = null
            let currentScissor = null
            const passRecord = {
              desc,
              view: desc.colorAttachments?.[0]?.view ?? null,
              loadOp: desc.colorAttachments?.[0]?.loadOp ?? null,
              draws: [],
            }
            stats.renderPasses.push(passRecord)
            return {
              desc,
              setPipeline(p) { currentPipe = p },
              setBindGroup() {},
              setScissorRect(x, y, w, h) {
                currentScissor = { x, y, w, h }
                stats.scissorRects.push(currentScissor)
              },
              draw(vertexCount, instanceCount = 1) {
                stats.draws++
                const isShader = currentPipe?.entryPoint === '_kova_vertex'
                const isClear = currentPipe?.entryPoint === 'vs_clear'
                passRecord.draws.push({ isShader, isClear, vertexCount, instanceCount, scissor: currentScissor })
                if (isShader) stats.shaderDraws++
                else if (!isClear) stats.instancedDraws.push({ vertexCount, instanceCount })
              },
              end() {},
            }
          },
          finish() { return { ok: true } },
        }
        if (supportCopyTexture) {
          encoder.copyTextureToTexture = (src, dst, size) => {
            stats.copyTextureCalls.push({ src, dst, size })
          }
        }
        encoder.copyTextureToBuffer = () => {}
        return encoder
      },
      queue: {
        writeBuffer() { stats.writeBufferCalls++ },
        writeTexture(dst, data, layout, size) {
          stats.writeTextureCalls.push({ dst, data: new Uint8Array(data), layout, size })
        },
        copyExternalImageToTexture(src, dst, size) {
          assert.ok(src?.source, 'copyExternalImageToTexture requires source OffscreenCanvas')
          stats.copyExternalImageCalls++
          return { src, dst, size }
        },
        submit() {
          if (destroyed) throw new Error('GPUDevice is lost')
          stats.submits++
        },
      },
    }
    stats.activeDevice = device
    return device
  }

  class MockOffscreenCanvas {
    constructor(width, height) {
      this.width = width
      this.height = height
      this.ops = []
    }
    getContext(kind) {
      if (kind === 'webgpu') {
        return {
          configure() {},
          unconfigure() {},
          getCurrentTexture: () => ({ createView: () => ({}) }),
        }
      }
      assert.equal(kind, '2d')
      const ops = this.ops
      return {
        save() { ops.push(['save']) },
        restore() { ops.push(['restore']) },
        clearRect(...a) { ops.push(['clearRect', ...a]) },
        translate(...a) { ops.push(['translate', ...a]) },
        scale(...a) { ops.push(['scale', ...a]) },
        transform(...a) { ops.push(['transform', ...a]) },
        beginPath() { ops.push(['beginPath']) },
        moveTo(...a) { ops.push(['moveTo', ...a]) },
        lineTo(...a) { ops.push(['lineTo', ...a]) },
        quadraticCurveTo(...a) { ops.push(['quadraticCurveTo', ...a]) },
        bezierCurveTo(...a) { ops.push(['bezierCurveTo', ...a]) },
        arcTo(...a) { ops.push(['arcTo', ...a]) },
        ellipse(...a) { ops.push(['ellipse', ...a]) },
        rect(...a) { ops.push(['rect', ...a]) },
        closePath() { ops.push(['closePath']) },
        clip(rule) { ops.push(['clip', rule]) },
        fill(rule) { ops.push(['fill', rule]) },
        stroke() { ops.push(['stroke']) },
        fillText(...a) { ops.push(['fillText', ...a]) },
        getImageData() {
          stats.getImageDataCalls++
          throw new Error('getImageData MUST NOT be called on zero-copy OffscreenCanvas atlas')
        },
      }
    }
  }

  const resizeObservers = []
  class MockResizeObserver {
    constructor(cb) {
      this.cb = cb
      resizeObservers.push(this)
    }
    observe(target) { this.target = target }
    disconnect() {}
  }

  const env = {
    navigator: adapterNull
      ? { gpu: { requestAdapter: async () => null, getPreferredCanvasFormat: () => 'bgra8unorm' } }
      : {
          gpu: {
            requestAdapter: async () => ({ requestDevice: async () => makeDevice() }),
            getPreferredCanvasFormat: () => 'bgra8unorm',
          },
        },
    OffscreenCanvas: MockOffscreenCanvas,
    ResizeObserver: MockResizeObserver,
    GPUShaderStage: { VERTEX: 1, FRAGMENT: 2 },
    GPUBufferUsage: { UNIFORM: 64, STORAGE: 128, COPY_DST: 8 },
    GPUTextureUsage: { COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16 },
    window: { devicePixelRatio: 1 },
  }

  return { env, stats, resizeObservers }
}

/**
 * Minimal software 2D canvas context backing an RGBA8 pixel buffer so we can
 * run replayTapeCanvas2d and compute true pixel-level SSIM against WebGPU SDF output.
 */
function createSoftwareCanvas2d(width, height) {
  const pixels = new Uint8ClampedArray(width * height * 4)
  const stack = []
  let st = {
    tx: 0, ty: 0, sx: 1, sy: 1,
    clip: { x0: 0, y0: 0, x1: width, y1: height },
    fillStyle: 'rgba(0,0,0,1)',
  }
  let pathRect = null

  function parseCssRgba(css) {
    const m = /rgba?\((\d+),\s*(\d+),\s*(\d+)(?:,\s*([0-9.]+))?\)/.exec(css)
    if (!m) return [0, 0, 0, 1]
    return [Number(m[1]) / 255, Number(m[2]) / 255, Number(m[3]) / 255, m[4] !== undefined ? Number(m[4]) : 1]
  }

  const ctx = {
    get fillStyle() { return st.fillStyle },
    set fillStyle(v) { st.fillStyle = v },
    save() { stack.push({ ...st, clip: { ...st.clip } }) },
    restore() { if (stack.length) st = stack.pop() },
    translate(x, y) { st.tx += x * st.sx; st.ty += y * st.sy },
    scale(x, y) { st.sx *= x; st.sy *= y },
    rotate() {},
    transform() {},
    beginPath() { pathRect = null },
    rect(x, y, w, h) {
      pathRect = {
        x0: st.tx + x * st.sx, y0: st.ty + y * st.sy,
        x1: st.tx + (x + w) * st.sx, y1: st.ty + (y + h) * st.sy,
      }
    },
    roundRect(x, y, w, h) { this.rect(x, y, w, h) },
    clip() {
      if (!pathRect) return
      st.clip = {
        x0: Math.max(st.clip.x0, pathRect.x0),
        y0: Math.max(st.clip.y0, pathRect.y0),
        x1: Math.min(st.clip.x1, pathRect.x1),
        y1: Math.min(st.clip.y1, pathRect.y1),
      }
    },
    clearRect(x, y, w, h) {
      const x0 = Math.max(0, Math.floor(Math.max(st.clip.x0, x)))
      const y0 = Math.max(0, Math.floor(Math.max(st.clip.y0, y)))
      const x1 = Math.min(width, Math.ceil(Math.min(st.clip.x1, x + w)))
      const y1 = Math.min(height, Math.ceil(Math.min(st.clip.y1, y + h)))
      for (let py = y0; py < y1; py++) {
        for (let px = x0; px < x1; px++) {
          const i = (py * width + px) * 4
          pixels[i] = pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = 0
        }
      }
    },
    fill() {
      if (!pathRect) return
      const [r, g, b, a] = parseCssRgba(st.fillStyle)
      const pr = r * a, pg = g * a, pb = b * a
      const x0 = Math.max(0, Math.floor(Math.max(st.clip.x0, pathRect.x0)))
      const y0 = Math.max(0, Math.floor(Math.max(st.clip.y0, pathRect.y0)))
      const x1 = Math.min(width, Math.ceil(Math.min(st.clip.x1, pathRect.x1)))
      const y1 = Math.min(height, Math.ceil(Math.min(st.clip.y1, pathRect.y1)))
      for (let py = y0; py < y1; py++) {
        for (let px = x0; px < x1; px++) {
          const i = (py * width + px) * 4
          const da = pixels[i + 3] / 255
          const inv = 1 - a
          pixels[i] = Math.round((pr + (pixels[i] / 255) * inv) * 255)
          pixels[i + 1] = Math.round((pg + (pixels[i + 1] / 255) * inv) * 255)
          pixels[i + 2] = Math.round((pb + (pixels[i + 2] / 255) * inv) * 255)
          pixels[i + 3] = Math.round((a + da * inv) * 255)
        }
      }
    },
    fillRect(x, y, w, h) {
      this.beginPath()
      this.rect(x, y, w, h)
      this.fill()
    },
    stroke() {},
    closePath() {},
  }
  return { width, height, pixels, getContext: (k) => (k === '2d' ? ctx : null) }
}

function rasterizeSdfInstances(instances, width, height) {
  const pixels = new Uint8ClampedArray(width * height * 4)
  for (const it of instances) {
    const [rx, ry, rw, rh] = it.rect
    const [cx, cy, cw, ch] = it.clip
    const [pr, pg, pb, pa] = it.color0
    const x0 = Math.max(0, Math.floor(Math.max(rx, cx)))
    const y0 = Math.max(0, Math.floor(Math.max(ry, cy)))
    const x1 = Math.min(width, Math.ceil(Math.min(rx + rw, cx + cw)))
    const y1 = Math.min(height, Math.ceil(Math.min(ry + rh, cy + ch)))
    for (let py = y0; py < y1; py++) {
      for (let px = x0; px < x1; px++) {
        const i = (py * width + px) * 4
        const inv = 1 - pa
        pixels[i] = Math.round((pr + (pixels[i] / 255) * inv) * 255)
        pixels[i + 1] = Math.round((pg + (pixels[i + 1] / 255) * inv) * 255)
        pixels[i + 2] = Math.round((pb + (pixels[i + 2] / 255) * inv) * 255)
        pixels[i + 3] = Math.round((pa + (pixels[i + 3] / 255) * inv) * 255)
      }
    }
  }
  return pixels
}

function computeSsim(bufA, bufB) {
  assert.equal(bufA.length, bufB.length)
  const n = bufA.length
  let meanA = 0, meanB = 0
  for (let i = 0; i < n; i++) { meanA += bufA[i]; meanB += bufB[i] }
  meanA /= n; meanB /= n
  let varA = 0, varB = 0, cov = 0
  for (let i = 0; i < n; i++) {
    const da = bufA[i] - meanA
    const db = bufB[i] - meanB
    varA += da * da
    varB += db * db
    cov += da * db
  }
  varA /= n; varB /= n; cov /= n
  const c1 = (0.01 * 255) ** 2
  const c2 = (0.03 * 255) ** 2
  return ((2 * meanA * meanB + c1) * (2 * cov + c2)) /
    ((meanA * meanA + meanB * meanB + c1) * (varA + varB + c2))
}

function makeMockWebGpuCanvas() {
  return {
    width: 0,
    height: 0,
    getContext(kind) {
      if (kind === 'webgpu') {
        return {
          configure() {},
          unconfigure() {},
          getCurrentTexture: () => ({ createView: () => ({}) }),
        }
      }
      return null
    },
  }
}

// ---------------------------------------------------------------------------
// Test 1: All 31 RenderTape opcodes decoded from Wasm linear memory + memory.grow safety
// ---------------------------------------------------------------------------

test('all 31 RenderTape opcodes decode cleanly from Wasm linear memory across memory.grow', () => {
  const tb = new TapeBuilder()
  tb.emit(OP_BEGIN_PATH, [])
  tb.emit(OP_MOVE_TO, [1, 2])
  tb.emit(OP_LINE_TO, [10, 20])
  tb.emit(OP_QUAD_TO, [5, 5, 15, 25])
  tb.emit(OP_CUBIC_TO, [1, 2, 3, 4, 5, 6])
  tb.emit(OP_ARC_TO, [10, 10, 20, 20, 4])
  tb.emit(OP_ELLIPSE_TO, [8, 4, 0.5, 0, 1, 30, 30])
  tb.emit(OP_RECT, [0, 0, 100, 50])
  // Animated slot 1 for radius on OP_ROUNDED_RECT
  tb.emit(OP_ROUNDED_RECT, [2, 4, 80, 40, { u32: 1 }], 0, 1 << 4)
  tb.emit(OP_CLOSE_PATH, [])
  tb.emit(OP_SAVE, [])
  tb.emit(OP_TRANSLATE, [12, 16])
  tb.emit(OP_ROTATE, [0.25])
  tb.emit(OP_SCALE, [2, 2])
  tb.emit(OP_TRANSFORM, [1, 0, 0, 1, 5, 6])
  // Color token slot for OP_FILL_COLOR
  tb.emit(OP_FILL_COLOR, [{ u32: 7 }], TAPE_FLAG_COLOR_TOKEN)
  tb.emit(OP_STROKE_COLOR, [0.2, 0.4, 0.6, 1.0])
  tb.emit(OP_STROKE_WIDTH, [2.5])
  tb.emit(OP_LINEAR_GRADIENT, [0, 0, 0, 100, 0])
  tb.emit(OP_COLOR_STOP, [0, 1, 0, 0, 1])
  tb.emit(OP_RADIAL_GRADIENT, [1, 50, 50, 0, 50, 50, 40])
  tb.emit(OP_SHADOW, [0, 0, 0, 0.4, 0, 4, 12])
  tb.emit(OP_CLIP, [1], 1)
  tb.emit(OP_FILL, [0], 0)
  tb.emit(OP_STROKE, [])
  // OP_DRAW_TEXT (26)
  const textBytes = new TextEncoder().encode('Kova UI')
  const famBytes = new TextEncoder().encode('Inter')
  tb.emit(OP_DRAW_TEXT, [10, 24, 14], 1)
  tb.pushU32(textBytes.byteLength)
  tb.pushU32(famBytes.byteLength)
  tb.pushBytes(textBytes)
  tb.pushBytes(famBytes)
  // OP_DRAW_PARAGRAPH_SPAN (27) with 1 moveTo (9 bytes) + 1 close (1 byte) = 10 bytes
  tb.emit(OP_DRAW_PARAGRAPH_SPAN, [4, 8, 1, 1, 1, 1])
  const outline = new Uint8Array(10)
  outline[0] = 0
  new DataView(outline.buffer).setFloat32(1, 2.0, true)
  new DataView(outline.buffer).setFloat32(5, 3.0, true)
  outline[9] = 3
  tb.pushU32(outline.byteLength)
  tb.pushBytes(outline)
  // OP_DRAW_BITMAP (28): 1x1 RGBA
  tb.emit(OP_DRAW_BITMAP, [0, 0, 1, 1])
  tb.pushU32(1)
  tb.pushU32(1)
  tb.pushBytes(new Uint8Array([255, 128, 64, 255]))
  // OP_PUSH_LINEAR_MASK (29), OP_POP_MASK (30), OP_RESTORE (11)
  tb.emit(OP_PUSH_LINEAR_MASK, [0, 0, 100, 0])
  tb.emit(OP_POP_MASK, [])
  tb.emit(OP_RESTORE, [])

  const tapeBytes = tb.toUint8Array()
  const mem = new WebAssembly.Memory({ initial: 1, maximum: 16 })
  const ptr = 1024
  new Uint8Array(mem.buffer, ptr, tapeBytes.byteLength).set(tapeBytes)

  const slots = new Float32Array([12.5])
  const palette = new Map([[7, [0.1, 0.5, 0.9, 1.0]]])

  // Decode across 4 consecutive memory.grow events (detaching prior ArrayBuffers)
  for (let g = 0; g < 4; g++) {
    if (g > 0) mem.grow(1)
    const res = decodeRenderTape(mem, ptr, tapeBytes.byteLength, slots, palette)
    assert.equal(res.ok, true)
    const seen = new Set(res.ops.map(o => o.opcode))
    assert.equal(seen.size, 31, 'all 31 opcodes 0..30 must be decoded')
    for (let op = 0; op <= 30; op++) assert.ok(seen.has(op), `missing opcode ${op}`)
    const rrect = res.ops.find(o => o.opcode === OP_ROUNDED_RECT)
    assert.equal(rrect.args[4], 12.5)
    const fillCol = res.ops.find(o => o.opcode === OP_FILL_COLOR)
    assert.deepEqual(fillCol.color, [0.1, 0.5, 0.9, 1.0])
    const txt = res.ops.find(o => o.opcode === OP_DRAW_TEXT)
    assert.equal(txt.text, 'Kova UI')
    assert.equal(txt.family, 'Inter')
    const para = res.ops.find(o => o.opcode === OP_DRAW_PARAGRAPH_SPAN)
    assert.equal(para.outline.length, 2)
    const bmp = res.ops.find(o => o.opcode === OP_DRAW_BITMAP)
    assert.deepEqual(Array.from(bmp.bitmap.rgba), [255, 128, 64, 255])
  }
})

// ---------------------------------------------------------------------------
// Test 2: nested_clip_transform_golden.v1.json on WebGPU SDF & Canvas 2D + SSIM
// ---------------------------------------------------------------------------

test('nested_clip_transform_golden.v1.json replays identically on WebGPU SDF (<200-LOC WGSL) and Canvas 2D fallback (SSIM >= 0.999)', async () => {
  const wgslLines = SDF_UBER_SHADER_WGSL.split('\n').length
  assert.ok(wgslLines < 200, `WGSL Uber-Shader must be < 200 lines, got ${wgslLines}`)
  assert.ok(SDF_UBER_SHADER_WGSL.includes('fn vs_main'))
  assert.ok(SDF_UBER_SHADER_WGSL.includes('fn fs_main'))
  assert.ok(SDF_UBER_SHADER_WGSL.includes('ring_origin_y'))

  const fixturePath = resolve(REPO_ROOT, 'contracts/app-infra/r1-display-list/fixtures/nested_clip_transform_golden.v1.json')
  const fixture = JSON.parse(readFileSync(fixturePath, 'utf8'))

  const tb = new TapeBuilder()
  for (const op of fixture.ops) {
    if (op.op === 'PushClip') {
      tb.emit(OP_SAVE)
      tb.emit(OP_BEGIN_PATH)
      tb.emit(OP_RECT, [op.rect.x, op.rect.y, op.rect.w, op.rect.h])
      tb.emit(OP_CLIP, [0], 0)
    } else if (op.op === 'PushTransform') {
      tb.emit(OP_SAVE)
      tb.emit(OP_TRANSLATE, [op.tx, op.ty])
    } else if (op.op === 'FillRect') {
      const [r, g, b, a] = op.color
      // Fixture uses premultiplied_alpha: true -> convert straight RGB for OP_FILL_COLOR
      const sr = a > 0 ? r / a : 0, sg = a > 0 ? g / a : 0, sb = a > 0 ? b / a : 0
      tb.emit(OP_FILL_COLOR, [sr, sg, sb, a])
      tb.emit(OP_BEGIN_PATH)
      tb.emit(OP_RECT, [op.rect.x, op.rect.y, op.rect.w, op.rect.h])
      tb.emit(OP_FILL, [0], 0)
    } else if (op.op === 'PopClip' || op.op === 'PopTransform') {
      tb.emit(OP_RESTORE)
    }
  }

  const decoded = decodeRenderTape(tb.toUint8Array())
  assert.equal(decoded.ok, true)

  // Arm A: WebGPU SDF main path + async pipeline prewarm
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const prewarmed = await prewarmWebGpuSdfPipeline(mockGpu.env)
  assert.ok(prewarmed, 'prewarmWebGpuSdfPipeline should succeed')
  assert.equal(mockGpu.stats.pipelinesAsync, 1, 'createRenderPipelineAsync must be called')

  const mgrGpu = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const gpuCanvas = makeMockWebGpuCanvas()
  const createdGpu = await mgrGpu.createSurfaceAsync({
    canvas: gpuCanvas,
    logicalW: fixture.local_bounds.w,
    logicalH: fixture.local_bounds.h,
    dpr: 1,
  })
  assert.equal(createdGpu.ok, true)
  assert.equal(createdGpu.surface.backend, RenderBackendKind.WebGpuSdfPrimary)
  mgrGpu.submitDecodedTape(createdGpu.handle, 1n, decoded.ops)
  const gpuReceipt = mgrGpu.presentFrame(createdGpu.handle, 1n)
  assert.equal(gpuReceipt.status, FramePresentStatus.Presented)
  assert.equal(gpuReceipt.submissions, 1)

  const inst = createdGpu.surface.lastInstances[0]
  assert.deepEqual(inst.rect, [
    fixture.expected_resolved_draw_rect.x,
    fixture.expected_resolved_draw_rect.y,
    fixture.expected_resolved_draw_rect.w,
    fixture.expected_resolved_draw_rect.h,
  ])
  assert.deepEqual(inst.clip, [
    fixture.expected_effective_clip.x,
    fixture.expected_effective_clip.y,
    fixture.expected_effective_clip.w,
    fixture.expected_effective_clip.h,
  ])
  const gpuPixels = rasterizeSdfInstances(createdGpu.surface.lastInstances, 400, 300)

  // Arm B: Forced Canvas 2D fallback (requestAdapter() returns null)
  resetSharedGpuDevice()
  const fallbackEnv = createMockWebGpuEnv({ adapterNull: true }).env
  const mgr2d = createWebSurfaceManager({ env: fallbackEnv, prewarm: false })
  const swCanvas = createSoftwareCanvas2d(400, 300)
  const created2d = await mgr2d.createSurfaceAsync({
    canvas: swCanvas,
    logicalW: 400,
    logicalH: 300,
    dpr: 1,
  })
  assert.equal(created2d.ok, true)
  assert.equal(created2d.surface.backend, RenderBackendKind.Canvas2dFallback)
  mgr2d.submitDecodedTape(created2d.handle, 1n, decoded.ops)
  const c2dReceipt = mgr2d.presentFrame(created2d.handle, 1n)
  assert.equal(c2dReceipt.status, FramePresentStatus.Presented)

  const ssim = computeSsim(gpuPixels, swCanvas.pixels)
  assert.ok(ssim >= 0.999, `WebGPU SDF vs Canvas 2D SSIM must be >= 0.999, got ${ssim}`)

  mgrGpu.dispose()
  mgr2d.dispose()
})

// ---------------------------------------------------------------------------
// Test 3: OffscreenCanvas -> copyExternalImageToTexture zero-copy complex path
// ---------------------------------------------------------------------------

test('OffscreenCanvas -> copyExternalImageToTexture rasterizes OP_CUBIC_TO/OP_QUAD_TO/OP_ARC_TO/EvenOdd with zero getImageData', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 320,
    logicalH: 240,
    dpr: 2,
  })
  assert.equal(created.ok, true)

  const tb = new TapeBuilder()
  // Complex EvenOdd clip + cubic/quad/arc path
  tb.emit(OP_FILL_COLOR, [0.9, 0.3, 0.2, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_MOVE_TO, [20, 20])
  tb.emit(OP_CUBIC_TO, [60, 10, 90, 90, 140, 40])
  tb.emit(OP_QUAD_TO, [180, 120, 100, 150])
  tb.emit(OP_ARC_TO, [40, 160, 20, 80, 18])
  tb.emit(OP_CLOSE_PATH)
  tb.emit(OP_CLIP, [1], 1) // EvenOdd clip
  tb.emit(OP_FILL, [1], 1) // EvenOdd fill

  const decoded = decodeRenderTape(tb.toUint8Array())
  mgr.submitDecodedTape(created.handle, 1n, decoded.ops)
  const receipt = mgr.presentFrame(created.handle, 1n)
  assert.equal(receipt.status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.getImageDataCalls, 0, 'zero getImageData CPU readbacks allowed')
  assert.ok(mockGpu.stats.copyExternalImageCalls >= 1, 'must upload via copyExternalImageToTexture')
  assert.equal(created.surface.lastInstances[0].params[2], 2, 'complex path must emit Kind 2 atlas quad')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 4: device.destroy() / device.lost -> SurfaceSlotPhase.DeviceLost -> Active (1-frame recovery)
// ---------------------------------------------------------------------------

test('device.destroy()/device.lost transitions SurfaceSlotPhase.DeviceLost -> Active and recovers full frame in 1 frame', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: false })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 400,
    logicalH: 300,
    dpr: 1,
  })
  const surface = created.surface
  assert.equal(surface.phase, SurfaceSlotPhase.Active)
  assert.equal(surface.generation, 1)

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.2, 0.6, 1.0, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_ROUNDED_RECT, [10, 10, 120, 60, 8])
  tb.emit(OP_FILL, [0], 0)
  const decoded = decodeRenderTape(tb.toUint8Array())

  mgr.submitDecodedTape(created.handle, 1n, decoded.ops)
  const r1 = mgr.presentFrame(created.handle, 1n)
  assert.equal(r1.status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.submits, 1)

  // Simulate GPU device loss
  const firstDevice = mockGpu.stats.activeDevice
  firstDevice.destroy()
  await new Promise(r => setImmediate(r))

  assert.equal(surface.phase, SurfaceSlotPhase.DeviceLost)
  const dropped = mgr.presentFrame(created.handle, 2n)
  assert.equal(dropped.status, FramePresentStatus.Dropped)

  // Recover within 1 frame without deadlock
  const rec = await mgr.recoverSurfaceAsync(created.handle)
  assert.equal(rec.ok, true)
  assert.equal(rec.phase, SurfaceSlotPhase.Active)
  assert.equal(surface.phase, SurfaceSlotPhase.Active)
  assert.equal(surface.generation, 2)
  assert.notEqual(surface.gpu.device, firstDevice, 'must rebuild a fresh GPUDevice')
  assert.equal(rec.receipt.status, FramePresentStatus.Presented, 'must restore full frame within 1 frame')
  assert.equal(mockGpu.stats.submits, 2)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 5: 4K@2x MonoGrid single-line O(1) ring scroll & static frame 0 submissions
// ---------------------------------------------------------------------------

test('4K@2x MonoGrid single-line scroll performs O(1) 1-row instanced update and static unchanged frame submits 0 draw calls', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 1920,
    logicalH: 1080,
    dpr: 2, // 3840x2160 4K@2x
  })
  assert.equal(created.surface.pixelWidth, 3840)
  assert.equal(created.surface.pixelHeight, 2160)

  // Initial full 120-row grid frame
  const init = mgr.submitMonoGrid(created.handle, 1n, {
    cols: 200, rows: 120, cellWPx: 9, cellHPx: 18, fullClear: true, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 120 * 18 })
  assert.equal(init.ok, true)
  assert.equal(init.receipt.updatedRows, 120)
  assert.equal(init.receipt.submissions, 1)

  // Single-line scroll: only 1 newly exposed row updated (O(1))
  const scroll1 = mgr.submitMonoGrid(created.handle, 2n, {
    cols: 200, rows: 120, cellWPx: 9, cellHPx: 18, fullClear: false, dirtyRows: [119],
  }, { scrollDeltaRows: 1, bandY0Px: 0, bandY1Px: 120 * 18 })
  assert.equal(scroll1.ok, true)
  assert.equal(scroll1.receipt.updatedRows, 1)
  assert.equal(scroll1.receipt.ringOriginYPx, 36) // 1 row * 18 logical px * 2 dpr
  assert.equal(scroll1.receipt.submissions, 1)

  // Static unchanged MonoGrid frame: 0 submissions, 0 draw calls
  const submitsBefore = mockGpu.stats.submits
  const staticGrid = mgr.submitMonoGrid(created.handle, 3n, {
    cols: 200, rows: 120, cellWPx: 9, cellHPx: 18, fullClear: false, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 120 * 18 })
  assert.equal(staticGrid.receipt.submissions, 0)
  assert.equal(staticGrid.receipt.drawCalls, 0)
  assert.equal(staticGrid.receipt.skippedStatic, true)
  assert.equal(mockGpu.stats.submits, submitsBefore)

  // Static unchanged RenderTape frame with empty damageRects: 0 submissions
  mgr.submitDecodedTape(created.handle, 4n, [], [])
  const staticTape = mgr.presentFrame(created.handle, 4n)
  assert.equal(staticTape.submissions, 0)
  assert.equal(staticTape.drawCalls, 0)
  assert.equal(staticTape.skippedStatic, true)
  assert.equal(mockGpu.stats.submits, submitsBefore)

  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 6: ShaderView shared GPUDevice zero-copy compositing hook
// ---------------------------------------------------------------------------

test('ShaderView custom WGSL layer shares single GPUDevice and composites zero-copy in same render pass', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 400,
    logicalH: 300,
    dpr: 1,
  })

  const customSource = `@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.5, 1.0); }`
  const attached = await mgr.attachCustomShaderLayer(created.handle, {
    source: customSource,
    clipRect: { x: 10, y: 10, w: 100, h: 100 },
  })
  assert.equal(attached.ok, true)
  assert.equal(attached.device, created.surface.gpu.device, 'ShaderView must share exact GPUDevice instance')
  assert.equal(mockGpu.stats.devicesCreated, 1, 'only 1 shared GPUDevice must be created')

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.1, 0.2, 0.3, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 400, 300])
  tb.emit(OP_FILL, [0], 0)
  mgr.submitDecodedTape(created.handle, 1n, decodeRenderTape(tb.toUint8Array()).ops)
  const receipt = mgr.presentFrame(created.handle, 1n)
  assert.equal(receipt.status, FramePresentStatus.Presented)
  assert.equal(receipt.submissions, 1, 'both SDF and ShaderView must composite in 1 submission')
  assert.equal(mockGpu.stats.shaderDraws, 1, 'ShaderView custom draw(3) must execute inside same render pass')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Helpers for Deferred WebGPU Recovery, Single-Context Canvas & Image Tickets
// ---------------------------------------------------------------------------

function createDeferred() {
  let resolve, reject
  const promise = new Promise((res, rej) => { resolve = res; reject = rej })
  return { promise, resolve, reject }
}

function createControllableWebGpuEnv() {
  const pendingDevices = []
  const pendingPipelines = []
  const stats = {
    devicesCreated: 0,
    buffersCreated: 0,
    buffersDestroyed: 0,
    shaderBuffersCreated: 0,
    shaderBuffersDestroyed: 0,
    submits: 0,
    activeDevice: null,
  }

  function makeDevice() {
    stats.devicesCreated++
    let resolveLost
    const lost = new Promise(r => { resolveLost = r })
    let destroyed = false
    const device = {
      id: stats.devicesCreated,
      limits: { maxTextureDimension2D: 8192 },
      lost,
      destroy() {
        if (destroyed) return
        destroyed = true
        resolveLost({ reason: 'destroyed', message: 'simulated device.destroy()' })
      },
      createShaderModule({ code }) { return { code } },
      createBindGroupLayout({ entries }) { return { entries } },
      createPipelineLayout({ bindGroupLayouts }) { return { bindGroupLayouts } },
      createRenderPipelineAsync(desc) {
        const d = createDeferred()
        const entryPoint = desc.vertex?.entryPoint
        pendingPipelines.push({
          entryPoint,
          resolve: () => d.resolve({ desc, entryPoint }),
          reject: (e) => d.reject(e),
        })
        return d.promise
      },
      createSampler(desc) { return { desc } },
      createTexture(desc) {
        return { desc, createView: () => ({ textureDesc: desc }), destroy() {} }
      },
      createBuffer(desc) {
        const isShaderUniform = desc.size === 16
        stats.buffersCreated++
        if (isShaderUniform) stats.shaderBuffersCreated++
        let bufDestroyed = false
        return {
          size: desc.size,
          usage: desc.usage,
          destroy() {
            if (bufDestroyed) return
            bufDestroyed = true
            stats.buffersDestroyed++
            if (isShaderUniform) stats.shaderBuffersDestroyed++
          },
        }
      },
      createBindGroup(desc) { return { desc } },
      createCommandEncoder() {
        if (destroyed) throw new Error('GPUDevice is lost')
        return {
          beginRenderPass(desc) {
            return {
              desc,
              setPipeline() {},
              setBindGroup() {},
              setScissorRect() {},
              draw() {},
              end() {},
            }
          },
          finish() { return { ok: true } },
        }
      },
      queue: {
        writeBuffer() {},
        writeTexture() {},
        copyExternalImageToTexture() {},
        submit() {
          if (destroyed) throw new Error('GPUDevice is lost')
          stats.submits++
        },
      },
    }
    stats.activeDevice = device
    return device
  }

  const env = {
    navigator: {
      gpu: {
        requestAdapter: async () => ({
          requestDevice() {
            const d = createDeferred()
            pendingDevices.push({ resolve: () => d.resolve(makeDevice()), reject: d.reject })
            return d.promise
          },
        }),
        getPreferredCanvasFormat: () => 'bgra8unorm',
      },
    },
    GPUShaderStage: { VERTEX: 1, FRAGMENT: 2 },
    GPUBufferUsage: { UNIFORM: 64, STORAGE: 128, COPY_DST: 8 },
    GPUTextureUsage: { COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16 },
    window: { devicePixelRatio: 1 },
  }

  return { env, stats, pendingDevices, pendingPipelines }
}

function makeSingleContextCanvas() {
  let lockedKind = null
  const contextRequests = []
  return {
    width: 0,
    height: 0,
    contextRequests,
    get lockedKind() { return lockedKind },
    getContext(kind) {
      contextRequests.push(kind)
      if (lockedKind && lockedKind !== kind) return null
      if (kind === 'webgpu') {
        lockedKind = 'webgpu'
        return {
          configure() {},
          unconfigure() {},
          getCurrentTexture: () => ({ createView: () => ({}) }),
        }
      }
      if (kind === '2d') {
        lockedKind = '2d'
        return createSoftwareCanvas2d(320, 240).getContext('2d')
      }
      return null
    },
  }
}

async function flushMicrotasks(turns = 6) {
  for (let i = 0; i < turns; i++) {
    await new Promise(r => setImmediate(r))
  }
}

// ---------------------------------------------------------------------------
// Test 7: Synchronous web_pal_surface_recover_device bumps generation & stats once
// ---------------------------------------------------------------------------

test('web_pal_surface_recover_device shares recovery generation/stats with async path and rejects stale handles', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: false })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 320,
    logicalH: 240,
    dpr: 1,
  })
  const oldHandle = created.handle
  const surface = created.surface
  assert.equal(surface.generation, 1)

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.3, 0.7, 0.9, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 100, 50])
  tb.emit(OP_FILL, [0], 0)
  mgr.submitDecodedTape(oldHandle, 1n, decodeRenderTape(tb.toUint8Array()).ops)
  assert.equal(mgr.presentFrame(oldHandle, 1n).status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.submits, 1)

  // Trigger device loss
  mockGpu.stats.activeDevice.destroy()
  await flushMicrotasks()
  assert.equal(surface.phase, SurfaceSlotPhase.DeviceLost)

  // Synchronous Web PAL v1 import call
  const nextHandle = mgr.webPalImports.web_pal_surface_recover_device(oldHandle)
  assert.ok(nextHandle > 0n)
  assert.notEqual(nextHandle, oldHandle)
  assert.equal(surface.generation, 2, 'generation must increment exactly once')
  assert.equal(surface.handle, nextHandle)
  assert.equal(surface.phase, SurfaceSlotPhase.DeviceLost, 'phase must stay DeviceLost until async recovery completes')
  assert.equal(surface.stats.recoveries, 0, 'recovery count must not increment before success')
  assert.equal(mgr.getSurface(oldHandle), null, 'old handle must immediately become stale')
  assert.equal(mgr.getSurface(nextHandle), surface)

  // Stale handle recovery call must fail with WEB_PAL_ERR_STALE_HANDLE (-4n) without side effects
  assert.equal(mgr.webPalImports.web_pal_surface_recover_device(oldHandle), -4n)
  assert.equal(surface.generation, 2)

  // Wait for async recovery to finish
  await flushMicrotasks()
  assert.equal(surface.generation, 2, 'async completion must not double-increment generation')
  assert.equal(surface.handle, nextHandle)
  assert.equal(surface.phase, SurfaceSlotPhase.Active)
  assert.equal(surface.stats.recoveries, 1, 'recovery count must increment exactly once on success')
  assert.equal(mockGpu.stats.submits, 2, 'retained tape must replay with full damage on recovery')
  assert.equal(mgr.webPalImports.web_pal_surface_present(oldHandle, 2n), -4)
  assert.equal(mgr.webPalImports.web_pal_surface_present(nextHandle, 2n), 0)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 8: Destroy during async recovery fences device, pipeline, and shader completions
// ---------------------------------------------------------------------------

test('destroySurface during async recovery fences device, pipeline, and shader completions and recycles GPU resources', async () => {
  for (const stage of ['device', 'pipeline', 'shader']) {
    resetSharedGpuDevice()
    const ctrl = createControllableWebGpuEnv()
    const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

    // Create initial surface
    const createPromise = mgr.createSurfaceAsync({
      canvas: makeMockWebGpuCanvas(),
      logicalW: 200,
      logicalH: 150,
      dpr: 1,
    })
    await flushMicrotasks(2)
    ctrl.pendingDevices.shift().resolve()
    await flushMicrotasks(2)
    ctrl.pendingPipelines.shift().resolve()
    const created = await createPromise
    assert.equal(created.ok, true)

    // Attach custom shader layer for the shader-stage test
    if (stage === 'shader') {
      const attachPromise = mgr.attachCustomShaderLayer(created.handle, {
        source: '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.2, 1.0); }',
      })
      await flushMicrotasks(2)
      ctrl.pendingPipelines.shift().resolve()
      const attached = await attachPromise
      assert.equal(attached.ok, true)
    }

    const s = created.surface
    const recPromise = mgr.recoverSurfaceAsync(created.handle)
    const activeHandle = s.handle
    assert.equal(s.generation, 2)
    await flushMicrotasks(2)

    if (stage === 'device') {
      assert.equal(mgr.destroySurface(activeHandle), 0)
      ctrl.pendingDevices.shift().resolve()
    } else if (stage === 'pipeline') {
      ctrl.pendingDevices.shift().resolve()
      await flushMicrotasks(2)
      assert.equal(mgr.destroySurface(activeHandle), 0)
      ctrl.pendingPipelines.shift().resolve()
    } else {
      ctrl.pendingDevices.shift().resolve()
      await flushMicrotasks(2)
      ctrl.pendingPipelines.shift().resolve()
      await flushMicrotasks(2)
      const shaderBufsDestroyedBefore = ctrl.stats.shaderBuffersDestroyed
      assert.equal(mgr.destroySurface(activeHandle), 0)
      ctrl.pendingPipelines.shift().resolve()
      const rec = await recPromise
      assert.equal(rec.ok, false)
      assert.equal(rec.code, -4)
      assert.ok(
        ctrl.stats.shaderBuffersDestroyed > shaderBufsDestroyedBefore,
        'stale custom shader layer temporary GPU buffers must be destroyed'
      )
      assert.equal(s.phase, SurfaceSlotPhase.Destroyed)
      assert.equal(s.gpu, null)
      assert.equal(s.stats.recoveries, 0)
      mgr.dispose()
      continue
    }

    const rec = await recPromise
    assert.equal(rec.ok, false, `stage=${stage} must reject stale recovery`)
    assert.equal(rec.code, -4, `stage=${stage} must return WEB_PAL_ERR_STALE_HANDLE`)
    assert.equal(s.phase, SurfaceSlotPhase.Destroyed, `stage=${stage} must not resurrect destroyed surface`)
    assert.equal(s.gpu, null)
    assert.equal(s.stats.recoveries, 0)
    mgr.dispose()
  }
})

// ---------------------------------------------------------------------------
// Test 9: Duplicate / overlapping recovery fences older task and recycles temp GPU resources
// ---------------------------------------------------------------------------

test('overlapping recovery fences stale recovery task, recycles its shader resources, and commits only the latest generation', async () => {
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

  const createPromise = mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 256,
    logicalH: 256,
    dpr: 1,
  })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const created = await createPromise
  assert.equal(created.ok, true)

  const attachPromise = mgr.attachCustomShaderLayer(created.handle, {
    source: '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.8, 1.0); }',
  })
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  assert.equal((await attachPromise).ok, true)

  const s = created.surface
  const h1 = created.handle

  // Start recovery #1 (gen 2) and pause it at custom shader compilation
  const rec1 = mgr.recoverSurfaceAsync(h1)
  const h2 = s.handle
  assert.equal(s.generation, 2)

  // Stale handle h1 cannot start another recovery
  const staleRes = await mgr.recoverSurfaceAsync(h1)
  assert.equal(staleRes.ok, false)
  assert.equal(staleRes.code, -4)
  assert.equal(s.generation, 2)

  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(2)
  assert.equal(ctrl.pendingPipelines.length, 1, 'recovery #1 should be awaiting custom shader pipeline')
  const rec1ShaderPipe = ctrl.pendingPipelines.shift()

  // Start overlapping recovery #2 (gen 3) before recovery #1 completes
  const rec2 = mgr.recoverSurfaceAsync(h2)
  const h3 = s.handle
  assert.equal(s.generation, 3)

  // Now complete recovery #1's shader pipeline first -> must be fenced and recycled!
  const shaderDestroyedBefore = ctrl.stats.shaderBuffersDestroyed
  rec1ShaderPipe.resolve()
  const r1 = await rec1
  assert.equal(r1.ok, false)
  assert.equal(r1.code, -4)
  assert.ok(ctrl.stats.shaderBuffersDestroyed > shaderDestroyedBefore, 'stale recovery #1 shader buffers must be destroyed')
  assert.equal(s.generation, 3)
  assert.equal(s.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(s.stats.recoveries, 0)

  // Now complete recovery #2 -> must succeed cleanly
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const r2 = await rec2
  assert.equal(r2.ok, true)
  assert.equal(r2.handle, h3)
  assert.equal(s.generation, 3)
  assert.equal(s.phase, SurfaceSlotPhase.Active)
  assert.equal(s.stats.recoveries, 1)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 10: Single-context Canvas sync creation (prewarmed vs unprewarmed vs explicit 2D)
// ---------------------------------------------------------------------------

test('web_pal_surface_create respects single-context Canvas semantics for unprewarmed, prewarmed, and explicit 2D fallback', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const cUnprewarmed = makeSingleContextCanvas()
  const cPrewarmed = makeSingleContextCanvas()
  const cExplicit2d = makeSingleContextCanvas()
  const canvases = new Map([
    [1, cUnprewarmed],
    [2, cPrewarmed],
    [3, cExplicit2d],
  ])
  const mgr = createWebSurfaceManager({ env: mockGpu.env, canvases, prewarm: false })

  // 1. Before WebGPU prewarm finishes: synchronously commits to Canvas 2D and NEVER upgrades same canvas to WebGPU
  const h1 = mgr.webPalImports.web_pal_surface_create(1, 320, 240, 1, 0)
  assert.ok(h1 > 0n)
  assert.equal(mgr.getSurface(h1).backend, RenderBackendKind.Canvas2dFallback)
  assert.deepEqual(cUnprewarmed.contextRequests, ['2d'])

  // Prewarm WebGPU now and flush microtasks -> cUnprewarmed must NOT attempt getContext('webgpu')
  await mgr.prewarm()
  await flushMicrotasks()
  assert.deepEqual(cUnprewarmed.contextRequests, ['2d'])
  assert.equal(mgr.getSurface(h1).backend, RenderBackendKind.Canvas2dFallback)
  assert.equal(mgr.getSurface(h1).gpu, null)

  // 2. After WebGPU prewarm completed: synchronously binds WebGPU directly without touching '2d'
  const h2 = mgr.webPalImports.web_pal_surface_create(2, 320, 240, 1, 0)
  assert.ok(h2 > 0n)
  assert.equal(mgr.getSurface(h2).backend, RenderBackendKind.WebGpuSdfPrimary)
  assert.deepEqual(cPrewarmed.contextRequests, ['webgpu'])
  assert.equal(cPrewarmed.lockedKind, 'webgpu')

  // 3. Explicit Canvas2D fallback after prewarm: binds '2d' directly without touching 'webgpu'
  const h3 = mgr.webPalImports.web_pal_surface_create(3, 320, 240, 1, RenderBackendKind.Canvas2dFallback)
  assert.ok(h3 > 0n)
  assert.equal(mgr.getSurface(h3).backend, RenderBackendKind.Canvas2dFallback)
  assert.deepEqual(cExplicit2d.contextRequests, ['2d'])
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 11: Image ticket deleted during async decode releases late ImageBitmap
// ---------------------------------------------------------------------------

test('web_pal_image_destroy during pending createImageBitmap closes late decoded ImageBitmap and keeps ticket retired', async () => {
  const mem = new WebAssembly.Memory({ initial: 1 })
  new Uint8Array(mem.buffer, 16, 8).set([137, 80, 78, 71, 13, 10, 26, 10])
  const decodeDeferred = createDeferred()
  const mockEnv = {
    Blob: class MockBlob { constructor(parts) { this.parts = parts } },
    createImageBitmap: () => decodeDeferred.promise,
  }
  const mgr = createWebSurfaceManager({ env: mockEnv, memory: mem, prewarm: false })

  const ticket = mgr.webPalImports.web_pal_image_decode_async(16, 8, 0)
  assert.ok(ticket > 0)
  assert.equal(mgr.webPalImports.web_pal_image_poll(ticket, 64, 12), -1, 'pending ticket must return WEB_PAL_PENDING')

  // Destroy ticket before decode resolves
  assert.equal(mgr.webPalImports.web_pal_image_destroy(ticket), 0)
  assert.equal(mgr.webPalImports.web_pal_image_poll(ticket, 64, 12), -4, 'destroyed ticket must return STALE_HANDLE')

  // Late decode completes -> bitmap must be closed immediately
  const lateBitmap = { width: 128, height: 64, closed: 0, close() { this.closed++ } }
  decodeDeferred.resolve(lateBitmap)
  await flushMicrotasks()

  assert.equal(lateBitmap.closed, 1, 'late decoded ImageBitmap for destroyed ticket must be closed')
  assert.equal(mgr.webPalImports.web_pal_image_poll(ticket, 64, 12), -4, 'deleted ticket must stay retired')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 12: Manager dispose() cleans up all live & in-flight image resources
// ---------------------------------------------------------------------------

test('manager dispose() closes all existing ImageBitmaps and retires in-flight decode results', async () => {
  const mem = new WebAssembly.Memory({ initial: 1 })
  new Uint8Array(mem.buffer, 16, 8).set([137, 80, 78, 71, 13, 10, 26, 10])
  const d1 = createDeferred()
  const d2 = createDeferred()
  const queue = [d1, d2]
  const mockEnv = {
    Blob: class MockBlob { constructor(parts) { this.parts = parts } },
    createImageBitmap: () => queue.shift().promise,
  }
  const mgr = createWebSurfaceManager({ env: mockEnv, memory: mem, prewarm: false })

  const t1 = mgr.webPalImports.web_pal_image_decode_async(16, 8, 0)
  const t2 = mgr.webPalImports.web_pal_image_decode_async(16, 8, 0)

  const bmp1 = { width: 40, height: 30, closed: 0, close() { this.closed++ } }
  const bmp2 = { width: 80, height: 60, closed: 0, close() { this.closed++ } }

  // t1 completes before dispose
  d1.resolve(bmp1)
  await flushMicrotasks()
  assert.equal(mgr.webPalImports.web_pal_image_poll(t1, 64, 12), 0)
  const meta = new DataView(mem.buffer, 64, 12)
  assert.equal(meta.getUint32(0, true), 40)
  assert.equal(meta.getUint32(4, true), 30)
  assert.equal(meta.getUint32(8, true), t1)
  assert.equal(bmp1.closed, 0)

  // Dispose manager while t2 is still in flight
  mgr.dispose()
  assert.equal(bmp1.closed, 1, 'dispose() must close all live decoded ImageBitmaps')
  assert.equal(mgr.webPalImports.web_pal_image_poll(t1, 64, 12), -4)
  assert.equal(mgr.webPalImports.web_pal_image_poll(t2, 64, 12), -4)

  // t2 resolves after dispose() -> must be closed immediately
  d2.resolve(bmp2)
  await flushMicrotasks()
  assert.equal(bmp2.closed, 1, 'late ImageBitmap resolving after dispose() must be closed')
  assert.equal(mgr.webPalImports.web_pal_image_poll(t2, 64, 12), -4)
})

test('GPU offscreen tickets retain readback bytes until poll copies them to Wasm memory', async () => {
  resetSharedGpuDevice()
  const mem = new WebAssembly.Memory({ initial: 1 })
  const tape = new TapeBuilder()
  tape.pushU32(0x52545032)
  tape.pushU32(1)
  tape.pushU32(3)
  tape.pushF32(0)
  tape.pushF32(0)
  tape.pushF32(1)
  tape.pushF32(1)
  tape.pushU32(0xff0000ff)
  tape.pushF32(0)
  new Uint8Array(mem.buffer, 16, tape.toUint8Array().byteLength).set(tape.toUint8Array())
  const mapped = new Uint8Array(256)
  mapped.set([11, 22, 33, 44], 0)
  const mockGpu = createMockWebGpuEnv({ readbackBytes: mapped })
  const mgr = createWebSurfaceManager({ env: mockGpu.env, memory: mem, prewarm: true })
  await mgr.prewarm()
  await flushMicrotasks()

  const ticket = mgr.webPalImports.web_pal_gpu_offscreen_replay_rgba_ticket(
    128, 1, 1, 8, 16, tape.toUint8Array().byteLength, 0, 0, 0, 0, true,
  )
  assert.ok(ticket > 0)
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), -1)
  assert.deepEqual([...new Uint8Array(mem.buffer, 128, 8)], [0, 0, 0, 0, 0, 0, 0, 0])

  await flushMicrotasks(12)
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), 0)
  assert.deepEqual([...new Uint8Array(mem.buffer, 128, 8)], [11, 22, 33, 44, 0, 0, 0, 0])
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), -4)
  mgr.dispose()
})

test('GPU offscreen async replay yields between ticket polls', async () => {
  resetSharedGpuDevice()
  const mem = new WebAssembly.Memory({ initial: 1 })
  const tape = new TapeBuilder()
  tape.pushU32(0x52545032)
  tape.pushU32(1)
  tape.pushU32(3)
  tape.pushF32(0)
  tape.pushF32(0)
  tape.pushF32(1)
  tape.pushF32(1)
  tape.pushU32(0xff0000ff)
  tape.pushF32(0)
  new Uint8Array(mem.buffer, 16, tape.toUint8Array().byteLength).set(tape.toUint8Array())
  const mapped = new Uint8Array(256)
  mapped.set([51, 52, 53, 54], 0)
  const mockGpu = createMockWebGpuEnv({ readbackBytes: mapped })
  const mgr = createWebSurfaceManager({ env: mockGpu.env, memory: mem, prewarm: true })
  await mgr.prewarm()
  await flushMicrotasks()

  const replayed = await mgr.replayGpuOffscreenRgba(
    128, 1, 1, 8, 16, tape.toUint8Array().byteLength, 0, 0, 0, 0, true,
  )
  assert.equal(replayed, true)
  assert.deepEqual([...new Uint8Array(mem.buffer, 128, 8)], [51, 52, 53, 54, 0, 0, 0, 0])
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 13: MonoGrid dirty row damage under non-zero ringOriginYPx & ring scroll
// ---------------------------------------------------------------------------

test('MonoGrid dirty row damage matches ring-origin transformed coordinates and ring scroll submits full affected grid', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(),
    logicalW: 200,
    logicalH: 200,
    dpr: 2, // 400x400 physical px
  })
  assert.equal(created.ok, true)

  // Frame 1: full 10-row grid (cellH = 20 logical * 2 dpr = 40 px, bandH = 400 px)
  const f1 = mgr.submitMonoGrid(created.handle, 1n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 20, fullClear: true, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 200 })
  assert.equal(f1.ok, true)
  assert.equal(f1.receipt.updatedRows, 10)
  assert.equal(f1.receipt.instanceCount, 10)

  // Frame 2: ring scroll by +1 row (ringOriginYPx = 40) with 1 dirty row -> submits full affected grid
  mockGpu.stats.scissorRects.length = 0
  const f2 = mgr.submitMonoGrid(created.handle, 2n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 20, fullClear: false, dirtyRows: [9],
  }, { scrollDeltaRows: 1, bandY0Px: 0, bandY1Px: 200 })
  assert.equal(f2.ok, true)
  assert.equal(f2.receipt.updatedRows, 1)
  assert.equal(f2.receipt.ringOriginYPx, 40)
  assert.equal(f2.receipt.instanceCount, 10, 'ring scroll must submit full affected grid')
  assert.deepEqual(mockGpu.stats.scissorRects, [{ x: 0, y: 0, w: 400, h: 400 }])

  // Frame 3: dirty row 9 with non-zero ringOriginYPx=40 and scrollDeltaRows=0
  // Raw y = 9 * 40 = 360 -> wrapped y = (360 + 40) % 400 = 0
  mockGpu.stats.scissorRects.length = 0
  const f3 = mgr.submitMonoGrid(created.handle, 3n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 20, fullClear: false, dirtyRows: [9],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 200 })
  assert.equal(f3.ok, true)
  assert.equal(f3.receipt.updatedRows, 1)
  assert.equal(f3.receipt.instanceCount, 1)
  assert.deepEqual(mockGpu.stats.scissorRects, [{ x: 0, y: 0, w: 400, h: 40 }])

  // Frame 4: dirty row 2 with ringOriginYPx=40 -> raw y = 80, wrapped y = 120
  mockGpu.stats.scissorRects.length = 0
  const f4 = mgr.submitMonoGrid(created.handle, 4n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 20, fullClear: false, dirtyRows: [2],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 200 })
  assert.equal(f4.ok, true)
  assert.deepEqual(mockGpu.stats.scissorRects, [{ x: 0, y: 120, w: 400, h: 40 }])

  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 14: Partial present across multi-frame swapchain textures
// ---------------------------------------------------------------------------

test('partial present never relies on unguaranteed swapchain texture contents across multiple frames', async () => {
  // Arm A: Backing texture + copyTextureToTexture path
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv({ supportCopyTexture: true })
  let swapTexId = 0
  const swapchainTextures = []
  const swapCanvas = {
    width: 0,
    height: 0,
    getContext(kind) {
      if (kind !== 'webgpu') return null
      return {
        configure() {},
        unconfigure() {},
        getCurrentTexture() {
          const id = ++swapTexId
          const tex = { id, isSwapchain: true, createView: () => ({ id, isSwapchain: true }) }
          swapchainTextures.push(tex)
          return tex
        },
      }
    },
  }
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: swapCanvas, logicalW: 200, logicalH: 100, dpr: 1,
  })
  assert.equal(created.ok, true)

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.2, 0.4, 0.8, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 200, 100])
  tb.emit(OP_FILL, [0], 0)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  // Frame 1: full repaint -> backing texture cleared and blitted to swapchain tex #1
  mgr.submitDecodedTape(created.handle, 1n, ops)
  const r1 = mgr.presentFrame(created.handle, 1n)
  assert.equal(r1.status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.renderPasses[0].loadOp, 'clear')
  assert.equal(mockGpu.stats.renderPasses[0].view.isSwapchain, undefined, 'must render into retained backing texture')
  assert.equal(mockGpu.stats.copyTextureCalls.length, 1)
  assert.equal(mockGpu.stats.copyTextureCalls[0].dst.texture, swapchainTextures[0])

  // Frame 2: partial damage -> loads retained backing texture (NOT swapchain tex #2) and blits full image to swapchain tex #2
  mgr.submitDecodedTape(created.handle, 2n, ops, [{ x: 20, y: 10, w: 40, h: 30 }])
  const r2 = mgr.presentFrame(created.handle, 2n)
  assert.equal(r2.status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.renderPasses[1].loadOp, 'load')
  assert.equal(mockGpu.stats.renderPasses[1].view.isSwapchain, undefined, 'incremental loadOp must target retained backing texture, never swapchain')
  assert.equal(mockGpu.stats.copyTextureCalls.length, 2)
  assert.notEqual(swapchainTextures[1], swapchainTextures[0])
  assert.equal(mockGpu.stats.copyTextureCalls[1].dst.texture, swapchainTextures[1])
  assert.deepEqual(mockGpu.stats.renderPasses[1].draws[0].scissor, { x: 20, y: 10, w: 40, h: 30 })
  mgr.dispose()

  // Arm B: Without copyTextureToTexture -> must fall back to loadOp:'clear' and full-viewport scissor
  resetSharedGpuDevice()
  const mockNoCopy = createMockWebGpuEnv({ supportCopyTexture: false })
  const mgr2 = createWebSurfaceManager({ env: mockNoCopy.env, prewarm: true })
  const created2 = await mgr2.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 200, logicalH: 100, dpr: 1,
  })
  mgr2.submitDecodedTape(created2.handle, 1n, ops)
  mgr2.presentFrame(created2.handle, 1n)
  mgr2.submitDecodedTape(created2.handle, 2n, ops, [{ x: 20, y: 10, w: 40, h: 30 }])
  mgr2.presentFrame(created2.handle, 2n)
  assert.equal(mockNoCopy.stats.renderPasses[1].loadOp, 'clear', 'swapchain render pass must never use loadOp:load')
  assert.deepEqual(mockNoCopy.stats.renderPasses[1].draws[0].scissor, { x: 0, y: 0, w: 200, h: 100 })
  mgr2.dispose()
})

// ---------------------------------------------------------------------------
// Test 15: Custom shader layer without clipRect restores full-screen scissor
// ---------------------------------------------------------------------------

test('custom shader layer without clipRect explicitly restores full-screen scissor instead of inheriting damage scissor', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 300, logicalH: 200, dpr: 2, // 600x400
  })

  const customSource = '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.5, 1.0); }'
  // Attach one clipped layer and one unclipped layer
  assert.equal((await mgr.attachCustomShaderLayer(created.handle, {
    source: customSource,
    clipRect: { x: 10, y: 15, w: 80, h: 60 },
  })).ok, true)
  assert.equal((await mgr.attachCustomShaderLayer(created.handle, {
    source: customSource,
    clipRect: null,
  })).ok, true)

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.1, 0.2, 0.3, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 300, 200])
  tb.emit(OP_FILL, [0], 0)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  // Frame 1: full repaint
  mgr.submitDecodedTape(created.handle, 1n, ops)
  mgr.presentFrame(created.handle, 1n)

  // Frame 2: small damage rect -> unclipped custom shader must still restore full 600x400 scissor
  mgr.submitDecodedTape(created.handle, 2n, ops, [{ x: 12, y: 24, w: 50, h: 40 }])
  const r2 = mgr.presentFrame(created.handle, 2n)
  assert.equal(r2.status, FramePresentStatus.Presented)

  assert.equal(r2.submissions, 1, 'UI pass and custom shader composite pass must share 1 submission')
  // Frame 1 produced passes [0 (backing), 1 (composite)]; Frame 2 produced passes [2 (backing), 3 (composite)]
  const uiPassDraws = mockGpu.stats.renderPasses[2].draws
  assert.equal(uiPassDraws.some(d => d.isShader), false, 'custom shader layers must not render into retained backingTexture')
  assert.equal(uiPassDraws[0].isClear, true, 'incremental pass must clear damage rect before redrawing')
  assert.deepEqual(uiPassDraws[0].scissor, { x: 12, y: 24, w: 50, h: 40 })
  assert.deepEqual(uiPassDraws[1].scissor, { x: 12, y: 24, w: 50, h: 40 })

  const compositePass = mockGpu.stats.renderPasses[3]
  assert.equal(compositePass.loadOp, 'load')
  assert.equal(compositePass.draws.length, 2)
  assert.equal(compositePass.draws[0].isShader, true)
  assert.deepEqual(compositePass.draws[0].scissor, { x: 10, y: 15, w: 80, h: 60 })
  assert.equal(compositePass.draws[1].isShader, true)
  assert.deepEqual(compositePass.draws[1].scissor, { x: 0, y: 0, w: 600, h: 400 })
  mgr.dispose()

  // Direct swapchain path (no copyTextureToTexture): single pass still restores full-screen scissor for unclipped shader
  resetSharedGpuDevice()
  const mockDirect = createMockWebGpuEnv({ supportCopyTexture: false })
  const mgrDirect = createWebSurfaceManager({ env: mockDirect.env, prewarm: true })
  const createdDirect = await mgrDirect.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 300, logicalH: 200, dpr: 2,
  })
  assert.equal((await mgrDirect.attachCustomShaderLayer(createdDirect.handle, {
    source: customSource, clipRect: { x: 10, y: 15, w: 80, h: 60 },
  })).ok, true)
  assert.equal((await mgrDirect.attachCustomShaderLayer(createdDirect.handle, {
    source: customSource, clipRect: null,
  })).ok, true)
  mgrDirect.submitDecodedTape(createdDirect.handle, 1n, ops)
  mgrDirect.presentFrame(createdDirect.handle, 1n)
  const directDraws = mockDirect.stats.renderPasses[0].draws
  assert.equal(directDraws.length, 3)
  assert.deepEqual(directDraws[1].scissor, { x: 10, y: 15, w: 80, h: 60 })
  assert.deepEqual(directDraws[2].scissor, { x: 0, y: 0, w: 600, h: 400 })
  mgrDirect.dispose()
})

// ---------------------------------------------------------------------------
// Test 16: Uint8Array subarray() out-of-bounds validation in decodeRenderTape
// ---------------------------------------------------------------------------

test('decodeRenderTape validates Uint8Array subarray() against byteOffset and byteLength', () => {
  const tb = new TapeBuilder()
  tb.emit(OP_BEGIN_PATH, [])
  tb.emit(OP_RECT, [0, 0, 10, 10])
  const tape = tb.toUint8Array()

  // Embed valid tape inside a larger backing buffer with prefix and suffix padding
  const backing = new Uint8Array(64 + tape.byteLength)
  backing.fill(0xff)
  const start = 16
  backing.set(tape, start)
  const sub = backing.subarray(start, start + tape.byteLength)

  // Valid decodes within subarray bounds
  const okFull = decodeRenderTape(sub)
  assert.equal(okFull.ok, true)
  assert.equal(okFull.ops.length, 2)
  assert.equal(decodeRenderTape(sub, 0, sub.byteLength).ok, true)

  // Length exceeding subarray.byteLength even though within backing.buffer.byteLength
  const oobLen = decodeRenderTape(sub, 0, sub.byteLength + 4)
  assert.equal(oobLen.ok, false)
  assert.equal(oobLen.code, -3) // WEB_PAL_ERR_OUT_OF_BOUNDS

  // Offset + length exceeding subarray.byteLength
  const oobOffLen = decodeRenderTape(sub, 4, sub.byteLength)
  assert.equal(oobOffLen.ok, false)
  assert.equal(oobOffLen.code, -3)

  // Offset exceeding subarray.byteLength
  const oobPtr = decodeRenderTape(sub, sub.byteLength + 1, 0)
  assert.equal(oobPtr.ok, false)
  assert.equal(oobPtr.code, -3)

  // Negative ptr or len rejected as INVALID_ARG
  assert.equal(decodeRenderTape(sub, -1, 4).code, -2)
  assert.equal(decodeRenderTape(sub, 0, -4).code, -2)
})

// ---------------------------------------------------------------------------
// Test 17: Canvas2D OP_DRAW_BITMAP draws real RGBA pixels with transform & DPR
// ---------------------------------------------------------------------------

test('Canvas2D OP_DRAW_BITMAP draws real RGBA pixels respecting current transform and DPR', () => {
  const tb = new TapeBuilder()
  // Set an unrelated fillColor to prove OP_DRAW_BITMAP does NOT fall back to fillRect(fillStyle)
  tb.emit(OP_FILL_COLOR, [0, 0, 0, 1])
  tb.emit(OP_SAVE)
  tb.emit(OP_TRANSLATE, [2, 3])
  tb.emit(OP_SCALE, [2, 2])
  // 2x2 RGBA bitmap drawn at logical (1, 1, 2, 2)
  // Under DPR=2 + translate(2,3) + scale(2,2):
  // physical origin = ((2 + 1*2)*2, (3 + 1*2)*2) = (8, 10), physical size = (2*2*2, 2*2*2) = (8, 8)
  // Each source pixel covers a 4x4 physical pixel block
  tb.emit(OP_DRAW_BITMAP, [1, 1, 2, 2])
  tb.pushU32(2)
  tb.pushU32(2)
  const rgba = new Uint8Array([
    255, 0, 0, 255,     // (0,0) red
    0, 255, 0, 255,     // (1,0) green
    0, 0, 255, 255,     // (0,1) blue
    255, 255, 0, 255,   // (1,1) yellow
  ])
  tb.pushBytes(rgba)
  tb.emit(OP_RESTORE)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  // Path A: Software 2D canvas pixel-level verification (fallback without OffscreenCanvas/drawImage)
  const swCanvas = createSoftwareCanvas2d(32, 32)
  const res = replayTapeCanvas2d(swCanvas.getContext('2d'), ops, 32, 32, 2, null, {})
  assert.equal(res.drawOps, 1)
  const pxAt = (x, y) => {
    const i = (y * 32 + x) * 4
    return [swCanvas.pixels[i], swCanvas.pixels[i + 1], swCanvas.pixels[i + 2], swCanvas.pixels[i + 3]]
  }
  assert.deepEqual(pxAt(8, 10), [255, 0, 0, 255], 'top-left block must be red')
  assert.deepEqual(pxAt(12, 10), [0, 255, 0, 255], 'top-right block must be green')
  assert.deepEqual(pxAt(8, 14), [0, 0, 255, 255], 'bottom-left block must be blue')
  assert.deepEqual(pxAt(12, 14), [255, 255, 0, 255], 'bottom-right block must be yellow')
  assert.deepEqual(pxAt(0, 0), [0, 0, 0, 0], 'outside bitmap bounds must remain untouched')

  // Path B: OffscreenCanvas + putImageData + ctx.drawImage path
  const putCalls = []
  const drawImageCalls = []
  class BitmapOffscreenCanvas {
    constructor(w, h) { this.width = w; this.height = h }
    getContext(kind) {
      if (kind !== '2d') return null
      return {
        createImageData: (w, h) => ({ width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }),
        putImageData: (img, x, y) => putCalls.push({ img, x, y }),
      }
    }
  }
  const recordingCtx = {
    save() {}, restore() {}, beginPath() {}, rect() {}, clip() {}, clearRect() {},
    scale() {}, translate() {},
    drawImage(src, dx, dy, dw, dh) { drawImageCalls.push({ src, dx, dy, dw, dh }) },
  }
  const res2 = replayTapeCanvas2d(recordingCtx, ops, 32, 32, 2, null, { OffscreenCanvas: BitmapOffscreenCanvas })
  assert.equal(res2.drawOps, 1)
  assert.equal(putCalls.length, 1)
  assert.deepEqual(Array.from(putCalls[0].img.data), Array.from(rgba))
  assert.equal(drawImageCalls.length, 1)
  assert.equal(drawImageCalls[0].dx, 1)
  assert.equal(drawImageCalls[0].dy, 1)
  assert.equal(drawImageCalls[0].dw, 2)
  assert.equal(drawImageCalls[0].dh, 2)
})

// ---------------------------------------------------------------------------
// Test 18: ShaderView prepare() clears layer.setup on failure and retries next frame
// ---------------------------------------------------------------------------

test('ShaderView pipeline creation failure clears layer.setup and retries on next frame', async () => {
  const saved = {
    navigator: Object.getOwnPropertyDescriptor(globalThis, 'navigator'),
    document: Object.getOwnPropertyDescriptor(globalThis, 'document'),
    window: Object.getOwnPropertyDescriptor(globalThis, 'window'),
    MutationObserver: Object.getOwnPropertyDescriptor(globalThis, 'MutationObserver'),
    IntersectionObserver: Object.getOwnPropertyDescriptor(globalThis, 'IntersectionObserver'),
    ResizeObserver: Object.getOwnPropertyDescriptor(globalThis, 'ResizeObserver'),
    requestAnimationFrame: Object.getOwnPropertyDescriptor(globalThis, 'requestAnimationFrame'),
    getComputedStyle: Object.getOwnPropertyDescriptor(globalThis, 'getComputedStyle'),
    GPUShaderStage: Object.getOwnPropertyDescriptor(globalThis, 'GPUShaderStage'),
    GPUBufferUsage: Object.getOwnPropertyDescriptor(globalThis, 'GPUBufferUsage'),
    consoleError: console.error,
  }

  let ioCb = null
  let roCb = null
  const rafQueue = []
  let pipelineAttempts = 0
  let shaderSubmits = 0
  const resizeListeners = []

  const canvas = {
    isConnected: true,
    width: 0,
    height: 0,
    style: {},
    parentElement: {},
    dataset: { kovaWgsl: '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 1.0, 1.0); }' },
    hasAttribute: () => false,
    matches: (sel) => sel === 'canvas[data-kova-wgsl]',
    querySelectorAll: () => [],
    getContext(kind) {
      if (kind !== 'webgpu') return null
      return {
        configure() {},
        unconfigure() {},
        getCurrentTexture: () => ({ createView: () => ({}) }),
      }
    },
  }

  const device = {
    limits: { maxTextureDimension2D: 4096 },
    lost: new Promise(() => {}),
    createShaderModule: ({ code }) => ({ code }),
    createBindGroupLayout: ({ entries }) => ({ entries }),
    createPipelineLayout: ({ bindGroupLayouts }) => ({ bindGroupLayouts }),
    async createRenderPipelineAsync(desc) {
      pipelineAttempts++
      await Promise.resolve()
      if (pipelineAttempts === 1) throw new Error('transient shader pipeline compile error')
      return { desc }
    },
    createBuffer: (desc) => ({ size: desc.size, destroy() {} }),
    createBindGroup: (desc) => ({ desc }),
    createCommandEncoder: () => ({
      beginRenderPass: () => ({
        setPipeline() {}, setBindGroup() {}, draw() {}, end() {},
      }),
      finish: () => ({ ok: true }),
    }),
    queue: {
      writeBuffer() {},
      submit() { shaderSubmits++ },
    },
  }

  try {
    console.error = () => {}
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        gpu: {
          requestAdapter: async () => ({ requestDevice: async () => device }),
          getPreferredCanvasFormat: () => 'bgra8unorm',
        },
      },
    })
    Object.defineProperty(globalThis, 'document', {
      configurable: true,
      value: {
        hidden: false,
        querySelectorAll: () => [canvas],
        addEventListener() {},
      },
    })
    Object.defineProperty(globalThis, 'window', {
      configurable: true,
      value: {
        devicePixelRatio: 1,
        addEventListener(type, fn) { if (type === 'resize') resizeListeners.push(fn) },
      },
    })
    Object.defineProperty(globalThis, 'MutationObserver', {
      configurable: true,
      value: class { observe() {} },
    })
    Object.defineProperty(globalThis, 'IntersectionObserver', {
      configurable: true,
      value: class {
        constructor(cb) { ioCb = cb }
        observe() {}
        unobserve() {}
      },
    })
    Object.defineProperty(globalThis, 'ResizeObserver', {
      configurable: true,
      value: class {
        constructor(cb) { roCb = cb }
        observe() {}
        unobserve() {}
      },
    })
    Object.defineProperty(globalThis, 'requestAnimationFrame', {
      configurable: true,
      value: (cb) => { rafQueue.push(cb); return rafQueue.length },
    })
    Object.defineProperty(globalThis, 'getComputedStyle', {
      configurable: true,
      value: () => ({ borderTopLeftRadius: '0px' }),
    })
    Object.defineProperty(globalThis, 'GPUShaderStage', {
      configurable: true,
      value: { VERTEX: 1, FRAGMENT: 2 },
    })
    Object.defineProperty(globalThis, 'GPUBufferUsage', {
      configurable: true,
      value: { UNIFORM: 64, COPY_DST: 8 },
    })

    // Fresh ESM instance initializes observers & mounts canvas
    await import('../../web/runtime/kova-ui-shader.mjs?test-shader-retry=1')

    assert.ok(ioCb && roCb, 'observers must be registered')
    roCb([{ target: canvas, contentRect: { width: 200, height: 100 } }])
    ioCb([{ target: canvas, isIntersecting: true, intersectionRect: { width: 200, height: 100 } }])

    // Frame 1: triggers prepare() which fails transiently
    assert.ok(rafQueue.length >= 1)
    rafQueue.shift()(16)
    await flushMicrotasks()
    assert.equal(pipelineAttempts, 1)
    assert.equal(shaderSubmits, 0)

    // Trigger next frame (e.g. resize/wake) -> prepare() must be retried because layer.setup was cleared
    for (const fn of resizeListeners) fn()
    assert.ok(rafQueue.length >= 1, 'next frame must be scheduled')
    rafQueue.shift()(32)
    await flushMicrotasks()
    assert.equal(pipelineAttempts, 2, 'prepare() must retry on next frame after transient failure')

    // Frame 3: prepared pipeline renders cleanly
    assert.ok(rafQueue.length >= 1)
    rafQueue.shift()(48)
    assert.equal(shaderSubmits, 1, 'recovered ShaderView must submit draw commands')
  } finally {
    console.error = saved.consoleError
    for (const key of [
      'navigator', 'document', 'window', 'MutationObserver', 'IntersectionObserver',
      'ResizeObserver', 'requestAnimationFrame', 'getComputedStyle', 'GPUShaderStage', 'GPUBufferUsage',
    ]) {
      if (saved[key]) Object.defineProperty(globalThis, key, saved[key])
      else delete globalThis[key]
    }
  }
})

// ---------------------------------------------------------------------------
// Test 19: prewarmWebGpuSdfPipeline evicts rejected promise so same device can retry
// ---------------------------------------------------------------------------

test('prewarmWebGpuSdfPipeline evicts rejected promise from cache and allows retry on same device', async () => {
  let compileAttempts = 0
  const flakyDevice = {
    createShaderModule: ({ code }) => ({ code }),
    createBindGroupLayout: ({ entries }) => ({ entries }),
    createPipelineLayout: ({ bindGroupLayouts }) => ({ bindGroupLayouts }),
    async createRenderPipelineAsync(desc) {
      compileAttempts++
      await Promise.resolve()
      if (compileAttempts === 1) throw new Error('transient SDF compile failure')
      return { desc }
    },
    createSampler: (desc) => ({ desc }),
  }
  const env = {
    navigator: { gpu: { getPreferredCanvasFormat: () => 'bgra8unorm' } },
    GPUShaderStage: { VERTEX: 1, FRAGMENT: 2 },
  }

  // First prewarm rejects -> rejected promise must be removed from pipelineCache
  await assert.rejects(
    () => prewarmWebGpuSdfPipeline(env, flakyDevice),
    /transient SDF compile failure/
  )
  assert.equal(compileAttempts, 1)

  // Second prewarm on the exact same device succeeds
  const pipe = await prewarmWebGpuSdfPipeline(env, flakyDevice)
  assert.ok(pipe && pipe.device === flakyDevice)
  assert.equal(compileAttempts, 2)

  // Third prewarm hits the resolved cache without recompiling
  const cached = await prewarmWebGpuSdfPipeline(env, flakyDevice)
  assert.equal(cached, pipe)
  assert.equal(compileAttempts, 2)
})

// ---------------------------------------------------------------------------
// Test 20: Generated kova-ui-surface.mjs matches source exports
// ---------------------------------------------------------------------------

test('generated kova-ui-surface.mjs export set matches kova-ui-surface.src.mjs', async () => {
  const distMod = await import('../../web/runtime/kova-ui-surface.mjs')
  const srcMod = await import('../../web/runtime/kova-ui-surface.src.mjs')
  assert.deepEqual(Object.keys(distMod).sort(), Object.keys(srcMod).sort())
})


// ---------------------------------------------------------------------------
// Test 21: Semi-transparent OP_DRAW_BITMAP premultiplied RGBA consistency & shadow isolation
// ---------------------------------------------------------------------------

test('semi-transparent OP_DRAW_BITMAP matches premultiplied pixels across WebGPU and Canvas2D and isolates OP_SHADOW', async () => {
  // Straight RGBA8 pixels: red @ ~50% alpha, green @ ~25% alpha, fully transparent, opaque blue
  const straightRgba = new Uint8Array([
    255, 0, 0, 128,
    0, 255, 128, 64,
    200, 100, 50, 0,
    0, 0, 255, 255,
  ])
  const expectedPremul = [
    Math.round((255 * 128) / 255), 0, 0, 128,
    0, Math.round((255 * 64) / 255), Math.round((128 * 64) / 255), 64,
    0, 0, 0, 0,
    0, 0, 255, 255,
  ]

  const tb = new TapeBuilder()
  // Set an active shadow before OP_DRAW_BITMAP to verify shadow isolation
  tb.emit(OP_SHADOW, [0, 0, 0, 0.75, 4, 6, 10])
  tb.emit(OP_DRAW_BITMAP, [0, 0, 2, 2])
  tb.pushU32(2)
  tb.pushU32(2)
  tb.pushBytes(straightRgba)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  // WebGPU path: uploadRgba must premultiply straight RGBA8 before writeTexture
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 16, logicalH: 16, dpr: 1,
  })
  mgr.submitDecodedTape(created.handle, 1n, ops)
  const receipt = mgr.presentFrame(created.handle, 1n)
  assert.equal(receipt.status, FramePresentStatus.Presented)
  assert.equal(mockGpu.stats.writeTextureCalls.length, 1)
  assert.deepEqual(Array.from(mockGpu.stats.writeTextureCalls[0].data), expectedPremul)
  // Original straight buffer must not be mutated in place
  assert.deepEqual(Array.from(straightRgba.slice(0, 4)), [255, 0, 0, 128])
  mgr.dispose()

  // Canvas2D software fallback path: produces matching premultiplied pixels
  const swCanvas = createSoftwareCanvas2d(2, 2)
  const resSw = replayTapeCanvas2d(swCanvas.getContext('2d'), ops, 2, 2, 1, null, {})
  assert.equal(resSw.drawOps, 1)
  assert.deepEqual(Array.from(swCanvas.pixels), expectedPremul)

  // Canvas2D drawImage main path: isolates residual OP_SHADOW during drawImage and restores it afterward
  const observedShadowDuringDraw = []
  class BitmapOffscreenCanvas {
    constructor(w, h) { this.width = w; this.height = h }
    getContext(kind) {
      if (kind !== '2d') return null
      return {
        createImageData: (w, h) => ({ width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }),
        putImageData() {},
      }
    }
  }
  const stateStack = []
  const ctxState = { shadowColor: 'rgba(0,0,0,0)', shadowBlur: 0, shadowOffsetX: 0, shadowOffsetY: 0 }
  const recordingCtx = {
    get shadowColor() { return ctxState.shadowColor },
    set shadowColor(v) { ctxState.shadowColor = v },
    get shadowBlur() { return ctxState.shadowBlur },
    set shadowBlur(v) { ctxState.shadowBlur = v },
    get shadowOffsetX() { return ctxState.shadowOffsetX },
    set shadowOffsetX(v) { ctxState.shadowOffsetX = v },
    get shadowOffsetY() { return ctxState.shadowOffsetY },
    set shadowOffsetY(v) { ctxState.shadowOffsetY = v },
    save() { stateStack.push({ ...ctxState }) },
    restore() { if (stateStack.length) Object.assign(ctxState, stateStack.pop()) },
    beginPath() {}, rect() {}, clip() {}, clearRect() {}, scale() {},
    drawImage() { observedShadowDuringDraw.push({ ...ctxState }) },
  }
  const resDrawImg = replayTapeCanvas2d(recordingCtx, ops, 16, 16, 1, null, { OffscreenCanvas: BitmapOffscreenCanvas })
  assert.equal(resDrawImg.drawOps, 1)
  assert.equal(observedShadowDuringDraw.length, 1)
  assert.deepEqual(observedShadowDuringDraw[0], {
    shadowColor: 'rgba(0,0,0,0)', shadowBlur: 0, shadowOffsetX: 0, shadowOffsetY: 0,
  })

  // Short buffer & non-positive dimensions are safely skipped without throwing on both WebGPU and Canvas2D
  const badOps = [{
    opcode: OP_DRAW_BITMAP, argc: 4, flags: 0, animMask: 0,
    args: [0, 0, 2, 2],
    bitmap: { width: 2, height: 2, rgba: new Uint8Array(4) }, // needs 16 bytes
  }]
  const swBad = createSoftwareCanvas2d(4, 4)
  assert.equal(replayTapeCanvas2d(swBad.getContext('2d'), badOps, 4, 4, 1, null, { OffscreenCanvas: BitmapOffscreenCanvas }).drawOps, 0)
  const builtBad = buildSdfInstancesFromTape(badOps, 4, 4, 1, { uploadRgba() { throw new Error('must not upload short buffer') } })
  assert.equal(builtBad.instances.length, 0)
})

// ---------------------------------------------------------------------------
// Test 22: WebGPU partial present clears damage (including ops=[]), isolates customLayers, clamps oversized backing
// ---------------------------------------------------------------------------

test('WebGPU partial present clears damage rects even when ops=[], isolates customLayers from backingTexture, and clamps oversized backing', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })

  // Oversized logical size: 5000 * 2 = 10000 > maxTextureDimension2D (8192) -> must clamp before createBackingTexture
  const oversized = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 5000, logicalH: 5000, dpr: 2,
  })
  assert.equal(oversized.ok, true)
  assert.equal(oversized.surface.backend, RenderBackendKind.WebGpuSdfPrimary, 'oversized surface must clamp and stay on WebGPU')
  assert.equal(oversized.surface.pixelWidth, 8192)
  assert.equal(oversized.surface.pixelHeight, 8192)
  assert.equal(oversized.surface.gpu.backingWidth, 8192)
  mgr.destroySurface(oversized.handle)

  // Normal surface with semi-transparent customShaderLayer
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 200, logicalH: 100, dpr: 1,
  })
  assert.equal((await mgr.attachCustomShaderLayer(created.handle, {
    source: '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(1.0, 0.0, 0.0, 0.25); }',
    clipRect: null,
  })).ok, true)

  const tb1 = new TapeBuilder()
  tb1.emit(OP_FILL_COLOR, [0.2, 0.5, 0.8, 0.5])
  tb1.emit(OP_BEGIN_PATH)
  tb1.emit(OP_RECT, [10, 10, 60, 40])
  tb1.emit(OP_FILL, [0], 0)
  const ops1 = decodeRenderTape(tb1.toUint8Array()).ops

  // Frame 1: full repaint -> backingView cleared & drawn, copied, customShaderLayer composited onto currentTexture
  mockGpu.stats.renderPasses.length = 0
  mgr.submitDecodedTape(created.handle, 1n, ops1)
  const f1 = mgr.presentFrame(created.handle, 1n)
  assert.equal(f1.status, FramePresentStatus.Presented)
  assert.equal(f1.submissions, 1)
  assert.equal(mockGpu.stats.renderPasses.length, 2)
  assert.equal(mockGpu.stats.renderPasses[0].loadOp, 'clear')
  assert.equal(mockGpu.stats.renderPasses[0].draws.some(d => d.isShader), false)
  assert.equal(mockGpu.stats.renderPasses[1].loadOp, 'load')
  assert.equal(mockGpu.stats.renderPasses[1].draws[0].isShader, true)

  // Frame 2: primitive deleted (ops = []) with partial damage -> MUST still clear damage rect on backingView
  mockGpu.stats.renderPasses.length = 0
  mgr.submitDecodedTape(created.handle, 2n, [], [{ x: 10, y: 10, w: 60, h: 40 }])
  const f2 = mgr.presentFrame(created.handle, 2n)
  assert.equal(f2.status, FramePresentStatus.Presented)
  assert.equal(f2.submissions, 1)
  assert.equal(mockGpu.stats.renderPasses.length, 2)
  assert.equal(mockGpu.stats.renderPasses[0].loadOp, 'load')
  assert.equal(mockGpu.stats.renderPasses[0].draws.length, 1, 'empty ops partial update must still issue damage clear draw')
  assert.equal(mockGpu.stats.renderPasses[0].draws[0].isClear, true)
  assert.deepEqual(mockGpu.stats.renderPasses[0].draws[0].scissor, { x: 10, y: 10, w: 60, h: 40 })
  assert.equal(mockGpu.stats.renderPasses[1].draws[0].isShader, true)

  // Frame 3: primitive moved/redrawn with partial damage -> clears damage rect BEFORE drawing SDF instance
  mockGpu.stats.renderPasses.length = 0
  mgr.submitDecodedTape(created.handle, 3n, ops1, [{ x: 10, y: 10, w: 60, h: 40 }])
  const f3 = mgr.presentFrame(created.handle, 3n)
  assert.equal(f3.status, FramePresentStatus.Presented)
  assert.equal(f3.submissions, 1)
  assert.equal(mockGpu.stats.renderPasses[0].draws.length, 2)
  assert.equal(mockGpu.stats.renderPasses[0].draws[0].isClear, true)
  assert.deepEqual(mockGpu.stats.renderPasses[0].draws[0].scissor, { x: 10, y: 10, w: 60, h: 40 })
  assert.equal(mockGpu.stats.renderPasses[0].draws[1].isClear, false)
  assert.equal(mockGpu.stats.renderPasses[0].draws[1].isShader, false)
  assert.deepEqual(mockGpu.stats.renderPasses[0].draws[1].scissor, { x: 10, y: 10, w: 60, h: 40 })
  assert.equal(mockGpu.stats.renderPasses[1].draws[0].isShader, true)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 23: MonoGrid ringOriginYPx reset on fullClear/resize/DeviceLost, fractional DPR alignment & scroll=null preservation
// ---------------------------------------------------------------------------

test('MonoGrid resets ringOriginYPx on fullClear/resize/DeviceLost, aligns fractional DPR bands, and preserves bandY0 when scroll is omitted', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: false })

  // Fractional DPR 1.5: rows=10, cellHPx=15 -> cellH=23, rows*cellH=230 > round(150*1.5)=225
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 200, logicalH: 200, dpr: 1.5,
  })
  const h = created.handle
  const s = created.surface

  const f1 = mgr.submitMonoGrid(h, 1n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: true, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 150 })
  assert.equal(f1.ok, true)
  assert.equal(s.ringBandY0Px, 0)
  assert.equal(s.ringBandY1Px, 230, 'fractional DPR bandY1 must align to rows * cellH = 230')
  assert.equal(s.ringOriginYPx, 0)

  // Scroll +1 row -> ringOriginYPx = 23, scissor height covers full 230px visible grid
  mockGpu.stats.scissorRects.length = 0
  const f2 = mgr.submitMonoGrid(h, 2n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: false, dirtyRows: [9],
  }, { scrollDeltaRows: 1, bandY0Px: 0, bandY1Px: 150 })
  assert.equal(f2.receipt.ringOriginYPx, 23)
  assert.deepEqual(mockGpu.stats.scissorRects, [{ x: 0, y: 0, w: 300, h: 230 }])

  // fullClear: true after ring scroll must reset ringOriginYPx to 0
  const f3 = mgr.submitMonoGrid(h, 3n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: true, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 150 })
  assert.equal(f3.receipt.ringOriginYPx, 0, 'fullClear must reset stale ringOriginYPx to 0')

  // Non-zero bandY0Px=20 followed by dirty-row update with scroll=null must preserve bandY0Px and filter OOB rows
  const customBg = [0.4, 0.5, 0.6, 1]
  const f4 = mgr.submitMonoGrid(h, 4n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: true, dirtyRows: [],
    rowBgColors: { 0: customBg },
  }, { scrollDeltaRows: 0, bandY0Px: 20, bandY1Px: 170 })
  assert.equal(f4.receipt.updatedRows, 10)
  assert.equal(s.ringBandY0Px, 30) // round(20 * 1.5)
  assert.equal(s.ringBandY1Px, 260) // 30 + 230

  const f5 = mgr.submitMonoGrid(h, 5n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: false, dirtyRows: [1, -1, 99],
  })
  assert.equal(f5.receipt.updatedRows, 1, 'scroll=null must not trigger spurious fullRebuild and must filter OOB rows')
  assert.equal(s.ringBandY0Px, 30, 'scroll=null must preserve prior non-zero bandY0Px')
  assert.deepEqual(s.monoGridRowCache.get(0).color1, customBg, 'cached row 0 color must be preserved')

  // Scroll +1 then resize DPR 1.5 -> 2.0: must reset ringOriginYPx to 0 (no fractional-row drift)
  mgr.submitMonoGrid(h, 6n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: false, dirtyRows: [9],
  }, { scrollDeltaRows: 1, bandY0Px: 20, bandY1Px: 170 })
  assert.equal(s.ringOriginYPx, 23)
  assert.equal(mgr.webPalImports.web_pal_surface_resize(h, 200, 200, 2), 0)
  const f7 = mgr.submitMonoGrid(h, 7n, {
    cols: 20, rows: 10, cellWPx: 10, cellHPx: 15, fullClear: false, dirtyRows: [0],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 150 })
  assert.equal(f7.receipt.ringOriginYPx, 0, 'resize DPR change must reset ringOriginYPx to 0')

  // Fractional DPR 1.25: rows=100, cellHPx=19 -> cellH=24, row 99 yPx=2376 < ringBandY1Px=2400
  assert.equal(mgr.webPalImports.web_pal_surface_resize(h, 400, 2000, 1.25), 0)
  const f8 = mgr.submitMonoGrid(h, 8n, {
    cols: 40, rows: 100, cellWPx: 10, cellHPx: 19, fullClear: true, dirtyRows: [],
  }, { scrollDeltaRows: 0, bandY0Px: 0, bandY1Px: 1900 })
  assert.equal(f8.ok, true)
  assert.equal(s.ringBandY1Px, 2400, 'DPR=1.25 100x19 grid must cover row 99 at yPx=2376 without clipping')

  // DeviceLost resets ring state cleanly
  mgr.submitMonoGrid(h, 9n, {
    cols: 40, rows: 100, cellWPx: 10, cellHPx: 19, fullClear: false, dirtyRows: [99],
  }, { scrollDeltaRows: 2, bandY0Px: 0, bandY1Px: 1900 })
  assert.equal(s.ringOriginYPx, 48)
  mockGpu.stats.activeDevice.destroy()
  await flushMicrotasks()
  const rec = await mgr.recoverSurfaceAsync(h)
  assert.equal(rec.ok, true)
  assert.equal(s.ringOriginYPx, 0, 'DeviceLost release must reset ringOriginYPx')
  assert.equal(s.ringBandY0Px, 0)
  assert.equal(s.ringBandY1Px, 0)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 24: ShaderView prepare() device-lost fence & renderIntoPass clipRect clamping
// ---------------------------------------------------------------------------

test('ShaderView fences stale GPUDevice when device.lost occurs during createRenderPipelineAsync and clamps out-of-bounds clipRect', async () => {
  // Part A: renderIntoPass clipRect boundary clamping & empty-rect skip
  const mockGpu = createMockWebGpuEnv()
  const dev = await mockGpu.env.navigator.gpu.requestAdapter().then(a => a.requestDevice())
  const layer = await createCustomShaderLayer(
    dev, 'bgra8unorm',
    '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 0.5, 1.0); }',
    '', mockGpu.env
  )
  const recordedScissors = []
  let drawCount = 0
  const mockPass = {
    setScissorRect(x, y, w, h) { recordedScissors.push({ x, y, w, h }) },
    setPipeline() {},
    setBindGroup() {},
    draw() { drawCount++ },
  }
  // Partially out-of-bounds + negative/float coordinates -> clamped to [0, 100] x [0, 80]
  assert.equal(layer.renderIntoPass(mockPass, 100, 80, 0.1, 1, { x: -10.4, y: 50.2, w: 40.6, h: 50.5 }, 100, 80), true)
  assert.equal(drawCount, 1)
  assert.deepEqual(recordedScissors[0], { x: 0, y: 50, w: 31, h: 30 })

  // Completely out-of-bounds clipRect -> skipped without draw
  assert.equal(layer.renderIntoPass(mockPass, 100, 80, 0.2, 1, { x: 120, y: 10, w: 30, h: 30 }, 100, 80), false)
  assert.equal(layer.renderIntoPass(mockPass, 100, 80, 0.3, 1, { x: -50, y: 0, w: 20, h: 20 }, 100, 80), false)
  assert.equal(drawCount, 1, 'empty/out-of-bounds clipRect must skip pass.draw(3)')
  layer.destroy()

  // Part B: ShaderView prepare() must NOT commit lost device if device.lost fires while createRenderPipelineAsync is pending
  const saved = {
    navigator: Object.getOwnPropertyDescriptor(globalThis, 'navigator'),
    document: Object.getOwnPropertyDescriptor(globalThis, 'document'),
    window: Object.getOwnPropertyDescriptor(globalThis, 'window'),
    MutationObserver: Object.getOwnPropertyDescriptor(globalThis, 'MutationObserver'),
    IntersectionObserver: Object.getOwnPropertyDescriptor(globalThis, 'IntersectionObserver'),
    ResizeObserver: Object.getOwnPropertyDescriptor(globalThis, 'ResizeObserver'),
    requestAnimationFrame: Object.getOwnPropertyDescriptor(globalThis, 'requestAnimationFrame'),
    getComputedStyle: Object.getOwnPropertyDescriptor(globalThis, 'getComputedStyle'),
    GPUShaderStage: Object.getOwnPropertyDescriptor(globalThis, 'GPUShaderStage'),
    GPUBufferUsage: Object.getOwnPropertyDescriptor(globalThis, 'GPUBufferUsage'),
    consoleError: console.error,
  }

  let ioCb = null
  let roCb = null
  const rafQueue = []
  const configuredDevices = []
  let devId = 0
  let resolveLost1 = null
  const pipe1Deferred = createDeferred()
  let submitsOnDev2 = 0

  function makeShaderDevice() {
    const id = ++devId
    const lost = id === 1 ? new Promise(r => { resolveLost1 = r }) : new Promise(() => {})
    return {
      id,
      limits: { maxTextureDimension2D: 4096 },
      lost,
      createShaderModule: ({ code }) => ({ code }),
      createBindGroupLayout: ({ entries }) => ({ entries }),
      createPipelineLayout: ({ bindGroupLayouts }) => ({ bindGroupLayouts }),
      createRenderPipelineAsync(desc) {
        if (id === 1) return pipe1Deferred.promise
        return Promise.resolve({ desc, id })
      },
      createBuffer: (desc) => ({ size: desc.size, destroy() {} }),
      createBindGroup: (desc) => ({ desc }),
      createCommandEncoder: () => ({
        beginRenderPass: () => ({ setPipeline() {}, setBindGroup() {}, draw() {}, end() {} }),
        finish: () => ({ ok: true }),
      }),
      queue: {
        writeBuffer() {},
        submit() { if (id === 2) submitsOnDev2++ },
      },
    }
  }

  const canvas = {
    isConnected: true, width: 0, height: 0, style: {}, parentElement: {},
    dataset: { kovaWgsl: '@fragment fn shade(uv: vec2f) -> vec4f { return vec4f(uv, 1.0, 1.0); }' },
    hasAttribute: () => false,
    matches: (sel) => sel === 'canvas[data-kova-wgsl]',
    querySelectorAll: () => [],
    getContext(kind) {
      if (kind !== 'webgpu') return null
      return {
        configure({ device }) { configuredDevices.push(device.id) },
        unconfigure() {},
        getCurrentTexture: () => ({ createView: () => ({}) }),
      }
    },
  }

  try {
    console.error = () => {}
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        gpu: {
          requestAdapter: async () => ({ requestDevice: async () => makeShaderDevice() }),
          getPreferredCanvasFormat: () => 'bgra8unorm',
        },
      },
    })
    Object.defineProperty(globalThis, 'document', {
      configurable: true,
      value: { hidden: false, querySelectorAll: () => [canvas], addEventListener() {} },
    })
    Object.defineProperty(globalThis, 'window', {
      configurable: true,
      value: { devicePixelRatio: 1, addEventListener() {} },
    })
    Object.defineProperty(globalThis, 'MutationObserver', { configurable: true, value: class { observe() {} } })
    Object.defineProperty(globalThis, 'IntersectionObserver', {
      configurable: true,
      value: class { constructor(cb) { ioCb = cb } observe() {} unobserve() {} },
    })
    Object.defineProperty(globalThis, 'ResizeObserver', {
      configurable: true,
      value: class { constructor(cb) { roCb = cb } observe() {} unobserve() {} },
    })
    Object.defineProperty(globalThis, 'requestAnimationFrame', {
      configurable: true,
      value: (cb) => { rafQueue.push(cb); return rafQueue.length },
    })
    Object.defineProperty(globalThis, 'getComputedStyle', {
      configurable: true,
      value: () => ({ borderTopLeftRadius: '0px' }),
    })
    Object.defineProperty(globalThis, 'GPUShaderStage', { configurable: true, value: { VERTEX: 1, FRAGMENT: 2 } })
    Object.defineProperty(globalThis, 'GPUBufferUsage', { configurable: true, value: { UNIFORM: 64, COPY_DST: 8 } })

    await import('../../web/runtime/kova-ui-shader.mjs?test-shader-lost-fence=1')
    roCb([{ target: canvas, contentRect: { width: 120, height: 80 } }])
    ioCb([{ target: canvas, isIntersecting: true, intersectionRect: { width: 120, height: 80 } }])

    // Frame 1: starts prepare() on device #1, hangs on createRenderPipelineAsync
    rafQueue.shift()(16)
    await flushMicrotasks()
    assert.equal(devId, 1)

    // Device #1 is lost while createRenderPipelineAsync is still pending
    resolveLost1({ reason: 'destroyed', message: 'lost mid-prepare' })
    await flushMicrotasks()

    // Stale pipeline from device #1 resolves -> MUST be fenced and NOT configure canvas with device #1
    pipe1Deferred.resolve({ id: 1 })
    await flushMicrotasks()
    assert.deepEqual(configuredDevices, [], 'lost device #1 must never be committed to canvas')

    // Next scheduled frame prepares and renders cleanly on fresh device #2
    assert.ok(rafQueue.length >= 1, 'rebuild must wake next animation frame')
    rafQueue.shift()(32)
    await flushMicrotasks()
    assert.deepEqual(configuredDevices, [2], 'recovered layer must configure with fresh device #2')
    assert.ok(rafQueue.length >= 1)
    rafQueue.shift()(48)
    assert.equal(submitsOnDev2, 1)
  } finally {
    console.error = saved.consoleError
    for (const key of [
      'navigator', 'document', 'window', 'MutationObserver', 'IntersectionObserver',
      'ResizeObserver', 'requestAnimationFrame', 'getComputedStyle', 'GPUShaderStage', 'GPUBufferUsage',
    ]) {
      if (saved[key]) Object.defineProperty(globalThis, key, saved[key])
      else delete globalThis[key]
    }
  }
})

// ---------------------------------------------------------------------------
// Test 25: Transient null from requestAdapter/requestDevice does not poison GPU init cache
// ---------------------------------------------------------------------------

test('getSharedGpuDevice and initGpuBackend clear cached promise on transient null and retry successfully', async () => {
  resetSharedGpuDevice()
  let adapterCalls = 0
  const baseGpu = createMockWebGpuEnv()
  const flakyEnv = {
    ...baseGpu.env,
    navigator: {
      gpu: {
        async requestAdapter() {
          adapterCalls++
          if (adapterCalls === 1) return null
          return baseGpu.env.navigator.gpu.requestAdapter()
        },
        getPreferredCanvasFormat: () => 'bgra8unorm',
      },
    },
  }

  // First direct getSharedGpuDevice returns null transiently
  const dev1 = await getSharedGpuDevice(flakyEnv)
  assert.equal(dev1, null)
  assert.equal(adapterCalls, 1)

  // Retry succeeds on second attempt without manual reset
  const dev2 = await getSharedGpuDevice(flakyEnv)
  assert.ok(dev2 !== null)
  assert.equal(adapterCalls, 2)

  // Now verify createWebSurfaceManager.initGpuBackend retries after transient null
  resetSharedGpuDevice()
  let mgrAdapterCalls = 0
  const baseGpu2 = createMockWebGpuEnv()
  const flakyMgrEnv = {
    ...baseGpu2.env,
    navigator: {
      gpu: {
        async requestAdapter() {
          mgrAdapterCalls++
          if (mgrAdapterCalls === 1) return null
          return baseGpu2.env.navigator.gpu.requestAdapter()
        },
        getPreferredCanvasFormat: () => 'bgra8unorm',
      },
    },
  }
  const mgr = createWebSurfaceManager({ env: flakyMgrEnv, prewarm: false })
  const firstPrewarm = await mgr.prewarm()
  assert.equal(firstPrewarm, null)
  assert.equal(mgrAdapterCalls, 1)

  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 160, logicalH: 120, dpr: 1,
  })
  assert.equal(created.ok, true)
  assert.equal(created.surface.backend, RenderBackendKind.WebGpuSdfPrimary, 'surface creation must retry GPU init after transient null')
  assert.equal(mgrAdapterCalls, 2)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 26: Vector atlas frame generation, same-frame overflow fail-closed, and scratch OffscreenCanvas reuse
// ---------------------------------------------------------------------------

test('vector atlas fences same-frame reset/overflow with frameGeneration and reuses scratch OffscreenCanvas across growth', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const createdOffscreens = []
  const transformResets = []
  class TrackingOffscreenCanvas {
    constructor(width, height) {
      this.width = width
      this.height = height
      createdOffscreens.push(this)
    }
    getContext(kind) {
      if (kind !== '2d') return null
      const self = this
      return {
        setTransform(...a) { transformResets.push({ w: self.width, h: self.height, args: a }) },
        save() {},
        restore() {},
        clearRect() {},
        fillText() {},
      }
    }
  }
  const env = { ...mockGpu.env, OffscreenCanvas: TrackingOffscreenCanvas }
  const dev = await env.navigator.gpu.requestAdapter().then(a => a.requestDevice())
  const atlas = createZeroCopyVectorAtlas(dev, env, 64)

  assert.equal(atlas.frameGeneration, 1)
  // First 30x30 allocation fits at (1, 1)
  const r1 = atlas.rasterizeAndUpload(30, 30, () => {})
  assert.equal(r1.ok, true)
  assert.equal(r1.slot.frameGeneration, 1)
  assert.equal(r1.slot.x, 1)
  assert.equal(r1.slot.y, 1)
  assert.equal(createdOffscreens.length, 1)

  // Second 30x30 allocation fits on same shelf at (32, 1) -> reuses same scratch OffscreenCanvas!
  const r2 = atlas.rasterizeAndUpload(30, 30, () => {})
  assert.equal(r2.ok, true)
  assert.equal(r2.slot.x, 32)
  assert.equal(r2.slot.y, 1)
  assert.equal(createdOffscreens.length, 1, 'scratch OffscreenCanvas must be reused')

  // Same-frame reset() MUST be refused while instances reference active slots
  assert.equal(atlas.reset(), false, 'reset() must be rejected during active frame with live slots')

  // Next 30x30 fits on shelf 2 (1, 32), then a 4th 30x30 fits at (32, 32)
  assert.equal(atlas.rasterizeAndUpload(30, 30, () => {}).ok, true)
  assert.equal(atlas.rasterizeAndUpload(30, 30, () => {}).ok, true)

  // 5th 30x30 overflows 64x64 atlas in same frame -> MUST fail closed, NEVER wrap/overwrite!
  const uploadsBeforeOverflow = atlas.uploadCount
  const r5 = atlas.rasterizeAndUpload(30, 30, () => {})
  assert.equal(r5.ok, false)
  assert.equal(r5.overflow, true)
  assert.equal(r5.slot, null)
  assert.equal(atlas.uploadCount, uploadsBeforeOverflow, 'overflow must not silently upload/overwrite')

  // beginFrame() advances frameGeneration and unlocks shelf reuse for the new frame
  const nextGen = atlas.beginFrame()
  assert.equal(nextGen, 2)
  assert.equal(atlas.frameGeneration, 2)
  assert.equal(atlas.reset(), true, 'reset() is allowed when no slots are live in current frame')

  // Larger allocation grows the reused scratch OffscreenCanvas without allocating a new one
  const rGrow = atlas.rasterizeAndUpload(48, 40, () => {})
  assert.equal(rGrow.ok, true)
  assert.equal(rGrow.slot.frameGeneration, 2)
  assert.equal(createdOffscreens.length, 1, 'growth must reuse existing scratch OffscreenCanvas')
  assert.equal(createdOffscreens[0].width, 48)
  assert.equal(createdOffscreens[0].height, 40)
  assert.ok(transformResets.length >= 5, 'context transform must be reset before each draw')

  // End-to-end presentFrame fail-closed on same-frame atlas overflow
  resetSharedGpuDevice()
  const mockGpu2 = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu2.env, prewarm: true, atlasSize: 64 })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 128, logicalH: 128, dpr: 1,
  })
  const tb = new TapeBuilder()
  const bmpRgba = new Uint8Array(30 * 30 * 4).fill(255)
  for (let i = 0; i < 5; i++) {
    tb.emit(OP_DRAW_BITMAP, [i * 10, 0, 30, 30])
    tb.pushU32(30)
    tb.pushU32(30)
    tb.pushBytes(bmpRgba)
  }
  mgr.submitDecodedTape(created.handle, 1n, decodeRenderTape(tb.toUint8Array()).ops)
  const receipt = mgr.presentFrame(created.handle, 1n)
  assert.equal(receipt.status, FramePresentStatus.Dropped)
  assert.equal(receipt.code, -8, 'same-frame atlas overflow must fail closed with WEB_PAL_ERR_EXCEEDS_LIMIT')
  assert.equal(receipt.atlasOverflow, true)
  assert.equal(mockGpu2.stats.submits, 0, 'overflowed frame must not submit corrupted GPU draw')
  atlas.destroy()
  mgr.dispose()
})

test('recovery replay propagates atlas overflow without counting a recovery', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, atlasSize: 64 })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 128, logicalH: 128, dpr: 1,
  })
  const tb = new TapeBuilder()
  const bmpRgba = new Uint8Array(30 * 30 * 4).fill(255)
  for (let i = 0; i < 5; i++) {
    tb.emit(OP_DRAW_BITMAP, [i * 10, 0, 30, 30])
    tb.pushU32(30)
    tb.pushU32(30)
    tb.pushBytes(bmpRgba)
  }
  created.surface.lastOps = decodeRenderTape(tb.toUint8Array()).ops

  const recovery = await mgr.recoverSurfaceAsync(created.handle)
  assert.equal(recovery.ok, false)
  assert.equal(recovery.code, -8, 'recovery must return WEB_PAL_ERR_EXCEEDS_LIMIT')
  assert.equal(created.surface.phase, SurfaceSlotPhase.Active, 'atlas overflow is recoverable without losing the device')
  assert.equal(created.surface.needsFullRepaint, true, 'dropped replay must retain full repaint state')
  assert.equal(created.surface.stats.recoveries, 0, 'dropped replay must not increment recoveries')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 27: Oversized OP_DRAW_TEXT and OP_DRAW_BITMAP sync instance rect to truncated atlas slot
// ---------------------------------------------------------------------------

test('oversized OP_DRAW_TEXT and OP_DRAW_BITMAP synchronize instance rect with truncated atlas slot dimensions', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, atlasSize: 64 })
  const created = await mgr.createSurfaceAsync({
    canvas: makeMockWebGpuCanvas(), logicalW: 400, logicalH: 200, dpr: 1,
  })
  const s = created.surface

  // Frame 1: Oversized text (long string @ 24px -> estW >> 62px max slot width)
  const tbText = new TapeBuilder()
  const longText = new TextEncoder().encode('Supercalifragilisticexpialidocious')
  tbText.emit(OP_FILL_COLOR, [1, 1, 1, 1])
  tbText.emit(OP_DRAW_TEXT, [10, 40, 24])
  tbText.pushU32(longText.byteLength)
  tbText.pushU32(0)
  tbText.pushBytes(longText)
  mgr.submitDecodedTape(created.handle, 1n, decodeRenderTape(tbText.toUint8Array()).ops)
  const rText = mgr.presentFrame(created.handle, 1n)
  assert.equal(rText.status, FramePresentStatus.Presented)
  assert.equal(s.lastInstances.length, 1)
  assert.equal(s.lastInstances[0].rect[2], 62, 'truncated text instance width must match clamped slot.w (62)')
  assert.ok(s.lastInstances[0].rect[3] <= 62, 'truncated text instance height must not exceed slot.h')

  // Frame 2: Oversized bitmap (124x62 drawn into 248x124 rect -> truncated to 62x62 in 64x64 atlas)
  const tbBmp = new TapeBuilder()
  const bigW = 124, bigH = 62
  tbBmp.emit(OP_DRAW_BITMAP, [0, 0, 248, 124])
  tbBmp.pushU32(bigW)
  tbBmp.pushU32(bigH)
  tbBmp.pushBytes(new Uint8Array(bigW * bigH * 4).fill(255))
  mgr.submitDecodedTape(created.handle, 2n, decodeRenderTape(tbBmp.toUint8Array()).ops)
  const rBmp = mgr.presentFrame(created.handle, 2n)
  assert.equal(rBmp.status, FramePresentStatus.Presented)
  assert.equal(s.lastInstances.length, 1)
  // Uploaded width is 62/124 = 0.5 of bitmap width -> instance width scales to 248 * 0.5 = 124 (not stretched to 248)
  assert.equal(s.lastInstances[0].rect[2], 124, 'truncated bitmap instance width must scale proportionally to uploaded slot.w')
  assert.equal(s.lastInstances[0].rect[3], 124, 'untruncated bitmap height remains 124')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 28: Dual-surface simultaneous DeviceLost shares single manager recovery transaction
// ---------------------------------------------------------------------------

test('dual surfaces share one manager recovery transaction on DeviceLost (single epoch bump, single device rebuild)', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: true })

  const s1 = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 200, logicalH: 150, dpr: 1 })
  const s2 = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 300, logicalH: 200, dpr: 1 })
  assert.equal(s1.ok, true)
  assert.equal(s2.ok, true)
  assert.equal(mockGpu.stats.devicesCreated, 1)
  const dev1 = s1.surface.gpu.device
  assert.equal(s2.surface.gpu.device, dev1)
  const epochBefore = mgr.gpuEpoch

  // Trigger single DeviceLost affecting both surfaces simultaneously
  dev1.destroy()
  await flushMicrotasks(10)

  assert.equal(mgr.gpuEpoch, epochBefore + 1, 'single DeviceLost event must increment gpuEpoch exactly once')
  assert.equal(mockGpu.stats.devicesCreated, 2, 'single DeviceLost must rebuild shared GPUDevice exactly once')
  assert.equal(s1.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(s2.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(s1.surface.gpu.device, s2.surface.gpu.device, 'both surfaces must bind the exact same recovered GPUDevice')
  assert.notEqual(s1.surface.gpu.device, dev1)
  assert.equal(s1.surface.stats.recoveries, 1)
  assert.equal(s2.surface.stats.recoveries, 1)
  mgr.dispose()

  // Also verify manual concurrent recovery (autoRecover: false) shares one device rebuild
  resetSharedGpuDevice()
  const mockGpuManual = createMockWebGpuEnv()
  const mgr2 = createWebSurfaceManager({ env: mockGpuManual.env, prewarm: true, autoRecover: false })
  const a1 = await mgr2.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 160, logicalH: 120, dpr: 1 })
  const a2 = await mgr2.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 160, logicalH: 120, dpr: 1 })
  const epochBeforeLoss = mgr2.gpuEpoch
  mockGpuManual.stats.activeDevice.destroy()
  await flushMicrotasks()
  const epochAfterLoss = mgr2.gpuEpoch
  assert.equal(epochAfterLoss, epochBeforeLoss + 1, 'device loss under autoRecover:false bumps epoch once')
  const [r1, r2] = await Promise.all([
    mgr2.recoverSurfaceAsync(a1.handle),
    mgr2.recoverSurfaceAsync(a2.handle),
  ])
  assert.equal(r1.ok, true)
  assert.equal(r2.ok, true)
  assert.equal(mgr2.gpuEpoch, epochBeforeLoss + 1, 'loss + concurrent manual recovery of two surfaces bumps epoch only once total')
  assert.equal(mockGpuManual.stats.devicesCreated, 2, 'concurrent manual recovery creates only one replacement GPUDevice')
  assert.equal(a1.surface.gpu.device, a2.surface.gpu.device)
  mgr2.dispose()
})

// ---------------------------------------------------------------------------
// Test 29: Secondary loss of retired/old GPUDevice is fenced and does not disturb active manager
// ---------------------------------------------------------------------------

test('secondary DeviceLost from retired GPUDevice does not deactivate current manager or bind stale device', async () => {
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

  // Create surface on device #1
  const pCreate = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 200, logicalH: 150, dpr: 1 })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const created = await pCreate
  assert.equal(created.ok, true)
  const dev1 = created.surface.gpu.device

  // Manually recover to device #2 BEFORE dev1.destroy() fires
  const pRec = mgr.recoverSurfaceAsync(created.handle)
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const rec = await pRec
  assert.equal(rec.ok, true)
  const dev2 = created.surface.gpu.device
  assert.notEqual(dev2, dev1)
  const epochOnDev2 = mgr.gpuEpoch

  // Now old/retired dev1 triggers lost event -> MUST be ignored completely!
  dev1.destroy()
  await flushMicrotasks(6)
  assert.equal(mgr.gpuEpoch, epochOnDev2, 'old device lost must not bump current manager gpuEpoch')
  assert.equal(created.surface.phase, SurfaceSlotPhase.Active, 'old device lost must not mark active surface DeviceLost')
  assert.equal(created.surface.gpu.device, dev2, 'surface must remain bound to current device #2')

  // Triggering old device destroy a second time is also a complete no-op
  dev1.destroy()
  await flushMicrotasks(4)
  assert.equal(mgr.gpuEpoch, epochOnDev2)
  assert.equal(created.surface.phase, SurfaceSlotPhase.Active)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 30: RenderTape count validation, per-opcode argument schema, NaN guard, and fatal UTF-8
// ---------------------------------------------------------------------------

test('web_pal_surface_submit_tape rejects negative/invalid counts and scrollBlitCount > 1; decodeRenderTape enforces opcode schema and fatal UTF-8', async () => {
  const mem = new WebAssembly.Memory({ initial: 1 })
  const validTb = new TapeBuilder()
  validTb.emit(OP_BEGIN_PATH, [])
  const validBytes = validTb.toUint8Array()
  new Uint8Array(mem.buffer, 64, validBytes.byteLength).set(validBytes)

  const canvases = new Map([[1, createSoftwareCanvas2d(100, 100)]])
  const mgr = createWebSurfaceManager({ env: {}, memory: mem, canvases, prewarm: false })
  const handle = mgr.webPalImports.web_pal_surface_create(1, 100, 100, 1, RenderBackendKind.Canvas2dFallback)
  assert.ok(handle > 0n)

  // Negative counts & non-integers & scrollBlitCount > 1 must return WEB_PAL_ERR_INVALID_ARG (-2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, -1, 0, 0, 0, 0), -2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 0, 0, -1, 0, 0), -2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 0, 0, 0, 0, -1), -2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 0, 0, 0, 0, 2), -2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 1.5, 0, 0, 0, 0), -2)
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 0, 0, NaN, 0, 0), -2)

  // Valid counts (0, 0, 0) succeed
  assert.equal(mgr.webPalImports.web_pal_surface_submit_tape(handle, 1n, 64, validBytes.byteLength, 0, 0, 0, 0, 0, 0), 0)

  // Per-opcode schema validation: missing required arguments must fail with WEB_PAL_ERR_INVALID_ARG (-2)
  const badArgCases = [
    [OP_RECT, [0, 0, 10]],                         // needs 4
    [OP_ROUNDED_RECT, [0, 0, 10, 10]],             // needs 5
    [OP_TRANSLATE, [10]],                          // needs 2
    [OP_TRANSFORM, [1, 0, 0, 1, 0]],               // needs 6
    [OP_FILL_COLOR, [1, 0, 0]],                    // needs 4 without color token flag
    [OP_COLOR_STOP, [0], TAPE_FLAG_COLOR_TOKEN],   // needs 2 with color token flag
    [OP_SHADOW, [0, 0, 0], TAPE_FLAG_COLOR_TOKEN], // needs 4 with color token flag
    [OP_DRAW_TEXT, [10, 20]],                      // needs 3
    [OP_DRAW_BITMAP, [0, 0, 10]],                  // needs 4
    [OP_BEGIN_PATH, [1]],                          // needs 0
  ]
  for (const [op, args, flags = 0] of badArgCases) {
    const tb = new TapeBuilder()
    tb.emit(op, args, flags)
    const dec = decodeRenderTape(tb.toUint8Array())
    assert.equal(dec.ok, false, `opcode ${op} with argc=${args.length} must be rejected`)
    assert.equal(dec.code, -2)
  }

  // NaN / Infinity argument must be rejected before entering transform/GPU buffer
  for (const badVal of [NaN, Infinity, -Infinity]) {
    const tb = new TapeBuilder()
    tb.emit(OP_TRANSLATE, [badVal, 10])
    const dec = decodeRenderTape(tb.toUint8Array())
    assert.equal(dec.ok, false, `non-finite arg ${badVal} must be rejected`)
    assert.equal(dec.code, -2)
  }

  // Invalid UTF-8 in OP_DRAW_TEXT text or family must fail cleanly with WEB_PAL_ERR_INVALID_ARG (-2)
  const badUtf8Text = new TapeBuilder()
  badUtf8Text.emit(OP_DRAW_TEXT, [10, 20, 14])
  badUtf8Text.pushU32(2)
  badUtf8Text.pushU32(0)
  badUtf8Text.pushBytes(new Uint8Array([0xff, 0xfe]))
  const decBadText = decodeRenderTape(badUtf8Text.toUint8Array())
  assert.equal(decBadText.ok, false)
  assert.equal(decBadText.code, -2)

  const badUtf8Fam = new TapeBuilder()
  badUtf8Fam.emit(OP_DRAW_TEXT, [10, 20, 14])
  badUtf8Fam.pushU32(2)
  badUtf8Fam.pushU32(2)
  badUtf8Fam.pushBytes(new Uint8Array([0x4f, 0x4b]))
  badUtf8Fam.pushBytes(new Uint8Array([0xc3, 0x28]))
  const decBadFam = decodeRenderTape(badUtf8Fam.toUint8Array())
  assert.equal(decBadFam.ok, false)
  assert.equal(decBadFam.code, -2)

  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 31: Duplicate resize early-returns without bumping resizeEpoch or triggering full repaint; ResizeObserver boundary
// ---------------------------------------------------------------------------

test('applyBackingSize early-returns on identical resize and ResizeObserver keeps CSS vs backing size boundary', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const canvas = makeMockWebGpuCanvas()
  canvas.style = { width: '320px', height: '240px' }
  mockGpu.env.window.devicePixelRatio = 2

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({
    canvas, logicalW: 320, logicalH: 240, dpr: 2,
  })
  assert.equal(created.ok, true)
  const s = created.surface
  assert.equal(s.pixelWidth, 640)
  assert.equal(s.pixelHeight, 480)
  assert.equal(canvas.width, 640)
  assert.equal(canvas.height, 480)
  assert.deepEqual(canvas.style, { width: '320px', height: '240px' }, 'applyBackingSize must not mutate CSS style dimensions')

  // Present once to clear needsFullRepaint
  mgr.submitDecodedTape(created.handle, 1n, [])
  assert.equal(mgr.presentFrame(created.handle, 1n).status, FramePresentStatus.Presented)
  assert.equal(s.needsFullRepaint, false)
  const epochAfterInit = s.resizeEpoch

  // Duplicate resize with identical logicalW, logicalH, dpr -> NO resizeEpoch bump, NO full repaint!
  assert.equal(mgr.resizeSurface(created.handle, 320, 240, 2), 0)
  assert.equal(s.resizeEpoch, epochAfterInit, 'duplicate resize must not increment resizeEpoch')
  assert.equal(s.needsFullRepaint, false, 'duplicate resize must not trigger needsFullRepaint')

  // Duplicate ResizeObserver notification with same CSS contentRect & DPR -> NO resizeEpoch bump, NO full repaint!
  assert.equal(mockGpu.resizeObservers.length, 1)
  const ro = mockGpu.resizeObservers[0]
  ro.cb([{ target: canvas, contentRect: { width: 320, height: 240 } }])
  assert.equal(s.resizeEpoch, epochAfterInit, 'identical ResizeObserver callback must not increment resizeEpoch')
  assert.equal(s.needsFullRepaint, false, 'identical ResizeObserver callback must not trigger full repaint')

  // Re-entrant ResizeObserver callback triggered during canvas.width mutation is fenced
  let widthSetCount = 0
  let backingWidth = canvas.width
  Object.defineProperty(canvas, 'width', {
    configurable: true,
    get() { return backingWidth },
    set(v) {
      backingWidth = v
      widthSetCount++
      // Simulate synchronous feedback echoing backing pixels back into ResizeObserver
      ro.cb([{ target: canvas, contentRect: { width: v, height: canvas.height } }])
    },
  })
  ro.cb([{ target: canvas, contentRect: { width: 400, height: 300 } }])
  assert.equal(widthSetCount, 1, 're-entrant ResizeObserver feedback must be ignored while applying backing size')
  assert.equal(s.logicalW, 400)
  assert.equal(s.logicalH, 300)
  assert.equal(s.pixelWidth, 800)
  assert.equal(s.pixelHeight, 600)
  assert.equal(s.resizeEpoch, epochAfterInit + 1, 'genuine resize increments resizeEpoch exactly once')
  assert.equal(s.needsFullRepaint, true)
  assert.deepEqual(canvas.style, { width: '320px', height: '240px' }, 'ResizeObserver path must preserve CSS style boundary')

  // Non-finite resize arguments rejected with WEB_PAL_ERR_INVALID_ARG (-2)
  assert.equal(mgr.resizeSurface(created.handle, NaN, 300, 2), -2)
  assert.equal(mgr.resizeSurface(created.handle, 400, Infinity, 2), -2)
  assert.equal(mgr.resizeSurface(created.handle, 400, 300, NaN), -2)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 32: Non-device.lost getCurrentTexture() exception releases all GPU resources and recovers to Active
// ---------------------------------------------------------------------------

test('non-device.lost getCurrentTexture exception releases all GPU resources, recovers to Active with full repaint, and fences duplicate epoch bumps', async () => {
  resetSharedGpuDevice()
  const trackedByDevice = new Map()
  const mockGpu = createMockWebGpuEnv()

  // Wrap requestAdapter so every created device tracks live buffers & textures
  const origRequestAdapter = mockGpu.env.navigator.gpu.requestAdapter
  mockGpu.env.navigator.gpu.requestAdapter = async () => {
    const adapter = await origRequestAdapter()
    const origRequestDevice = adapter.requestDevice
    return {
      ...adapter,
      async requestDevice() {
        const dev = await origRequestDevice()
        const live = { buffers: new Set(), textures: new Set() }
        trackedByDevice.set(dev, live)
        const origCreateBuffer = dev.createBuffer.bind(dev)
        dev.createBuffer = (desc) => {
          const buf = origCreateBuffer(desc)
          live.buffers.add(buf)
          const origDestroy = buf.destroy.bind(buf)
          buf.destroy = () => { live.buffers.delete(buf); origDestroy() }
          return buf
        }
        const origCreateTexture = dev.createTexture.bind(dev)
        dev.createTexture = (desc) => {
          const tex = origCreateTexture(desc)
          live.textures.add(tex)
          const origDestroy = tex.destroy.bind(tex)
          tex.destroy = () => { live.textures.delete(tex); origDestroy() }
          return tex
        }
        return dev
      },
    }
  }

  let failGetCurrentTexture = false
  let unconfigureCount = 0
  const canvas = {
    width: 0,
    height: 0,
    getContext(kind) {
      if (kind !== 'webgpu') return null
      if (!this._ctx) {
        this._ctx = {
          configure(cfg) { this._cfg = cfg },
          unconfigure() { unconfigureCount++; this._cfg = null },
          getCurrentTexture() {
            if (failGetCurrentTexture) {
              failGetCurrentTexture = false
              throw new Error('simulated non-device.lost swapchain getCurrentTexture failure')
            }
            return { createView: () => ({ swapchain: true }) }
          },
        }
      }
      return this._ctx
    },
  }

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: true })
  const created = await mgr.createSurfaceAsync({ canvas, logicalW: 200, logicalH: 120, dpr: 1 })
  assert.equal(created.ok, true)
  const s = created.surface
  const dev1 = s.gpu.device
  const live1 = trackedByDevice.get(dev1)

  // Attach a custom shader layer so we verify custom layer GPU resources are also freed
  const shaderRes = await mgr.attachCustomShaderLayer(created.handle, {
    source: '@fragment fn fs_main() -> @location(0) vec4f { return vec4f(1.0); }',
  })
  assert.equal(shaderRes.ok, true)
  assert.ok(live1.buffers.size >= 3, 'dev1 must hold globalsBuffer, instanceBuffer, and custom shader uniform buffer')
  assert.ok(live1.textures.size >= 2, 'dev1 must hold atlas texture and backing texture')

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [0.2, 0.7, 0.4, 1.0])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [10, 10, 80, 40])
  tb.emit(OP_FILL, [0], 0)
  const ops = decodeRenderTape(tb.toUint8Array()).ops
  mgr.submitDecodedTape(created.handle, 1n, ops)
  assert.equal(mgr.presentFrame(created.handle, 1n).status, FramePresentStatus.Presented)
  assert.equal(s.needsFullRepaint, false)
  const submitsBefore = mockGpu.stats.submits
  const epochBefore = mgr.gpuEpoch

  // Trigger non-device.lost getCurrentTexture() exception (dev1.lost never fires!)
  failGetCurrentTexture = true
  mgr.submitDecodedTape(created.handle, 2n, ops, [{ x: 0, y: 0, w: 20, h: 20 }])
  const dropped = mgr.presentFrame(created.handle, 2n)
  assert.equal(dropped.status, FramePresentStatus.Dropped)
  assert.equal(dropped.code, -6, 'presentFrame catch must return WEB_PAL_ERR_DEVICE_LOST')
  assert.equal(s.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(s.needsFullRepaint, true, 'present failure must force full repaint on recovery')
  assert.equal(unconfigureCount, 1, 'old WebGPU context must be unconfigured on present failure')
  assert.equal(live1.buffers.size, 0, 'all old-device buffers (globals, instances, custom layer) must be destroyed')
  assert.equal(live1.textures.size, 0, 'all old-device textures (atlas, backing) must be destroyed')

  // Allow automatic recovery to complete
  await flushMicrotasks(12)
  assert.equal(s.phase, SurfaceSlotPhase.Active, 'surface must automatically recover back to Active')
  assert.equal(s.stats.recoveries, 1)
  assert.equal(mgr.gpuEpoch, epochBefore + 1, 'recovery must advance gpuEpoch exactly once')
  assert.notEqual(s.gpu.device, dev1, 'surface must be bound to a fresh GPUDevice')
  assert.equal(s.needsFullRepaint, false, 'recovery must complete full repaint of lastOps')
  assert.equal(mockGpu.stats.submits, submitsBefore + 1, 'recovery must replay retained frame')
  assert.equal(s.customLayers.length, 1)
  assert.ok(s.customLayers[0].gpuLayer, 'custom shader layer must be rebuilt on recovered device')

  // Even if old dev1 later fires device.lost, epoch must NOT bump a second time
  dev1.destroy()
  await flushMicrotasks(6)
  assert.equal(mgr.gpuEpoch, epochBefore + 1, 'late device.lost from already-recovered device must not bump epoch again')
  assert.equal(s.phase, SurfaceSlotPhase.Active)

  const dev2 = s.gpu.device
  mgr.dispose()
  assert.equal(trackedByDevice.get(dev2).buffers.size, 0, 'dispose must release all recovered-device buffers')
  assert.equal(trackedByDevice.get(dev2).textures.size, 0, 'dispose must release all recovered-device textures')
})

// ---------------------------------------------------------------------------
// Test 33: OP_PUSH_LINEAR_MASK + OP_COLOR_STOP + OP_POP_MASK on WebGPU SDF & Canvas2D
// ---------------------------------------------------------------------------

function createRichSoftwareCanvas2d(width, height) {
  const pixels = new Uint8ClampedArray(width * height * 4)
  const stack = []
  let st = {
    m: [1, 0, 0, 1, 0, 0],
    clip: { x0: 0, y0: 0, x1: width, y1: height },
    fillStyle: 'rgba(0,0,0,1)',
    strokeStyle: 'rgba(0,0,0,1)',
    globalAlpha: 1,
    globalCompositeOperation: 'source-over',
    lineWidth: 1,
    shadowColor: 'rgba(0,0,0,0)',
    shadowBlur: 0,
    shadowOffsetX: 0,
    shadowOffsetY: 0,
  }
  let pathRect = null

  function parseCss(css) {
    const m = /rgba?\((\d+),\s*(\d+),\s*(\d+)(?:,\s*([0-9.]+))?\)/.exec(String(css))
    if (!m) return [0, 0, 0, 0]
    return [Number(m[1]) / 255, Number(m[2]) / 255, Number(m[3]) / 255, m[4] !== undefined ? Number(m[4]) : 1]
  }

  function sampleFill(fillStyle, px, py) {
    if (fillStyle && fillStyle._isLinearGrad) {
      const { x0, y0, x1, y1, stops } = fillStyle
      if (!stops.length) return [0, 0, 0, 0]
      const sorted = stops.slice().sort((a, b) => a.offset - b.offset)
      const dx = x1 - x0, dy = y1 - y0, dn = dx * dx + dy * dy
      const t = dn <= 1e-8 ? 0 : Math.max(0, Math.min(1, ((px - x0) * dx + (py - y0) * dy) / dn))
      if (sorted.length === 1 || t <= sorted[0].offset) return sorted[0].rgba
      const last = sorted[sorted.length - 1]
      if (t >= last.offset) return last.rgba
      for (let i = 0; i < sorted.length - 1; i++) {
        const a = sorted[i], b = sorted[i + 1]
        if (t >= a.offset && t <= b.offset) {
          const f = b.offset > a.offset ? (t - a.offset) / (b.offset - a.offset) : 1
          return [
            a.rgba[0] + (b.rgba[0] - a.rgba[0]) * f,
            a.rgba[1] + (b.rgba[1] - a.rgba[1]) * f,
            a.rgba[2] + (b.rgba[2] - a.rgba[2]) * f,
            a.rgba[3] + (b.rgba[3] - a.rgba[3]) * f,
          ]
        }
      }
      return last.rgba
    }
    return parseCss(fillStyle)
  }

  function mulM(p, q) {
    return [
      p[0] * q[0] + p[2] * q[1], p[1] * q[0] + p[3] * q[1],
      p[0] * q[2] + p[2] * q[3], p[1] * q[2] + p[3] * q[3],
      p[0] * q[4] + p[2] * q[5] + p[4], p[1] * q[4] + p[3] * q[5] + p[5],
    ]
  }

  const canvas = { width, height, pixels }
  const ctx = {
    canvas,
    get fillStyle() { return st.fillStyle },
    set fillStyle(v) { st.fillStyle = v },
    get strokeStyle() { return st.strokeStyle },
    set strokeStyle(v) { st.strokeStyle = v },
    get globalAlpha() { return st.globalAlpha },
    set globalAlpha(v) { st.globalAlpha = v },
    get globalCompositeOperation() { return st.globalCompositeOperation },
    set globalCompositeOperation(v) { st.globalCompositeOperation = v },
    get lineWidth() { return st.lineWidth },
    set lineWidth(v) { st.lineWidth = v },
    get shadowColor() { return st.shadowColor },
    set shadowColor(v) { st.shadowColor = v },
    get shadowBlur() { return st.shadowBlur },
    set shadowBlur(v) { st.shadowBlur = v },
    get shadowOffsetX() { return st.shadowOffsetX },
    set shadowOffsetX(v) { st.shadowOffsetX = v },
    get shadowOffsetY() { return st.shadowOffsetY },
    set shadowOffsetY(v) { st.shadowOffsetY = v },
    save() { stack.push({ ...st, m: st.m.slice(), clip: { ...st.clip } }) },
    restore() { if (stack.length) st = stack.pop() },
    setTransform(a, b, c, d, e, f) { st.m = [a, b, c, d, e, f] },
    getTransform() { return { a: st.m[0], b: st.m[1], c: st.m[2], d: st.m[3], e: st.m[4], f: st.m[5] } },
    translate(x, y) { st.m = mulM(st.m, [1, 0, 0, 1, x, y]) },
    scale(x, y) { st.m = mulM(st.m, [x, 0, 0, y, 0, 0]) },
    transform(a, b, c, d, e, f) { st.m = mulM(st.m, [a, b, c, d, e, f]) },
    rotate() {},
    createLinearGradient(x0, y0, x1, y1) {
      const gx0 = st.m[0] * x0 + st.m[2] * y0 + st.m[4]
      const gy0 = st.m[1] * x0 + st.m[3] * y0 + st.m[5]
      const gx1 = st.m[0] * x1 + st.m[2] * y1 + st.m[4]
      const gy1 = st.m[1] * x1 + st.m[3] * y1 + st.m[5]
      const g = { _isLinearGrad: true, x0: gx0, y0: gy0, x1: gx1, y1: gy1, stops: [] }
      g.addColorStop = (offset, css) => { g.stops.push({ offset, rgba: parseCss(css) }) }
      return g
    },
    beginPath() { pathRect = null },
    rect(x, y, w, h) {
      const x0 = st.m[0] * x + st.m[2] * y + st.m[4]
      const y0 = st.m[1] * x + st.m[3] * y + st.m[5]
      const x1 = st.m[0] * (x + w) + st.m[2] * (y + h) + st.m[4]
      const y1 = st.m[1] * (x + w) + st.m[3] * (y + h) + st.m[5]
      pathRect = { x0: Math.min(x0, x1), y0: Math.min(y0, y1), x1: Math.max(x0, x1), y1: Math.max(y0, y1) }
    },
    roundRect(x, y, w, h) { this.rect(x, y, w, h) },
    clip() {
      if (!pathRect) return
      st.clip = {
        x0: Math.max(st.clip.x0, pathRect.x0), y0: Math.max(st.clip.y0, pathRect.y0),
        x1: Math.min(st.clip.x1, pathRect.x1), y1: Math.min(st.clip.y1, pathRect.y1),
      }
    },
    clearRect(x, y, w, h) {
      this.rect(x, y, w, h)
      const x0 = Math.max(0, Math.floor(Math.max(st.clip.x0, pathRect.x0)))
      const y0 = Math.max(0, Math.floor(Math.max(st.clip.y0, pathRect.y0)))
      const x1 = Math.min(width, Math.ceil(Math.min(st.clip.x1, pathRect.x1)))
      const y1 = Math.min(height, Math.ceil(Math.min(st.clip.y1, pathRect.y1)))
      for (let py = y0; py < y1; py++) {
        for (let px = x0; px < x1; px++) {
          const i = (py * width + px) * 4
          pixels[i] = pixels[i + 1] = pixels[i + 2] = pixels[i + 3] = 0
        }
      }
    },
    fill() {
      if (!pathRect) return
      const x0 = Math.max(0, Math.floor(Math.max(st.clip.x0, pathRect.x0)))
      const y0 = Math.max(0, Math.floor(Math.max(st.clip.y0, pathRect.y0)))
      const x1 = Math.min(width, Math.ceil(Math.min(st.clip.x1, pathRect.x1)))
      const y1 = Math.min(height, Math.ceil(Math.min(st.clip.y1, pathRect.y1)))
      const op = st.globalCompositeOperation
      for (let py = y0; py < y1; py++) {
        for (let px = x0; px < x1; px++) {
          const [r, g, b, rawA] = sampleFill(st.fillStyle, px + 0.5, py + 0.5)
          const a = rawA * st.globalAlpha
          const i = (py * width + px) * 4
          if (op === 'destination-in') {
            pixels[i] = Math.round(pixels[i] * a)
            pixels[i + 1] = Math.round(pixels[i + 1] * a)
            pixels[i + 2] = Math.round(pixels[i + 2] * a)
            pixels[i + 3] = Math.round(pixels[i + 3] * a)
          } else {
            const inv = 1 - a
            pixels[i] = Math.round((r * a + (pixels[i] / 255) * inv) * 255)
            pixels[i + 1] = Math.round((g * a + (pixels[i + 1] / 255) * inv) * 255)
            pixels[i + 2] = Math.round((b * a + (pixels[i + 2] / 255) * inv) * 255)
            pixels[i + 3] = Math.round((a + (pixels[i + 3] / 255) * inv) * 255)
          }
        }
      }
    },
    fillRect(x, y, w, h) { this.beginPath(); this.rect(x, y, w, h); this.fill() },
    drawImage(srcCanvas, dx = 0, dy = 0, dw = srcCanvas.width, dh = srcCanvas.height) {
      const sp = srcCanvas.pixels
      const sw = srcCanvas.width, sh = srcCanvas.height
      const x0 = Math.max(0, Math.floor(Math.max(st.clip.x0, dx)))
      const y0 = Math.max(0, Math.floor(Math.max(st.clip.y0, dy)))
      const x1 = Math.min(width, Math.ceil(Math.min(st.clip.x1, dx + dw)))
      const y1 = Math.min(height, Math.ceil(Math.min(st.clip.y1, dy + dh)))
      const ga = st.globalAlpha
      for (let py = y0; py < y1; py++) {
        const sy = Math.min(sh - 1, Math.max(0, Math.floor(((py - dy) / dh) * sh)))
        for (let px = x0; px < x1; px++) {
          const sx = Math.min(sw - 1, Math.max(0, Math.floor(((px - dx) / dw) * sw)))
          const si = (sy * sw + sx) * 4
          const sa = (sp[si + 3] / 255) * ga
          const sr = (sp[si] / 255) * ga
          const sg = (sp[si + 1] / 255) * ga
          const sb = (sp[si + 2] / 255) * ga
          const di = (py * width + px) * 4
          const inv = 1 - sa
          pixels[di] = Math.round((sr + (pixels[di] / 255) * inv) * 255)
          pixels[di + 1] = Math.round((sg + (pixels[di + 1] / 255) * inv) * 255)
          pixels[di + 2] = Math.round((sb + (pixels[di + 2] / 255) * inv) * 255)
          pixels[di + 3] = Math.round((sa + (pixels[di + 3] / 255) * inv) * 255)
        }
      }
    },
    stroke() {},
    closePath() {},
  }
  canvas.getContext = (k) => (k === '2d' ? ctx : null)
  return canvas
}

test('OP_PUSH_LINEAR_MASK + OP_COLOR_STOP + OP_POP_MASK composites via temporary target in WebGPU and destination-in in Canvas2D', async () => {
  const tb = new TapeBuilder()
  // Mask from x=0 (alpha=1) -> x=50 (alpha=0.5) -> x=100 (alpha=0)
  tb.emit(OP_PUSH_LINEAR_MASK, [0, 0, 100, 0])
  tb.emit(OP_COLOR_STOP, [0.0, 1, 1, 1, 1.0])
  tb.emit(OP_COLOR_STOP, [0.5, 1, 1, 1, 0.5])
  tb.emit(OP_COLOR_STOP, [1.0, 1, 1, 1, 0.0])
  // Overlapping red [0..100) and blue [25..75) inside mask group
  tb.emit(OP_FILL_COLOR, [1, 0, 0, 1])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 100, 40])
  tb.emit(OP_FILL, [0], 0)
  tb.emit(OP_FILL_COLOR, [0, 0, 1, 1])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [25, 0, 50, 40])
  tb.emit(OP_FILL, [0], 0)
  tb.emit(OP_POP_MASK)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  // 1. Canvas2D fallback executes real destination-in linear gradient mask
  const softEnv = {
    OffscreenCanvas: class { constructor(w, h) { return createRichSoftwareCanvas2d(w, h) } },
  }
  const c2dCanvas = createRichSoftwareCanvas2d(100, 40)
  replayTapeCanvas2d(c2dCanvas.getContext('2d'), ops, 100, 40, 1, null, softEnv)

  const pxAt = (x, y) => {
    const i = (y * 100 + x) * 4
    return [c2dCanvas.pixels[i], c2dCanvas.pixels[i + 1], c2dCanvas.pixels[i + 2], c2dCanvas.pixels[i + 3]]
  }
  // At x=0 (red, mask alpha ~1.0): full red
  const leftPx = pxAt(0, 20)
  assert.ok(leftPx[0] >= 250 && leftPx[3] >= 250, `expected opaque red at x=0, got ${leftPx}`)
  // At x=50 (overlap blue over red, mask alpha ~0.5): blue only, NO red bleed, alpha ~128!
  const midPx = pxAt(50, 20)
  assert.equal(midPx[0], 0, 'overlapping red beneath blue must not bleed through linear mask group')
  assert.ok(Math.abs(midPx[2] - 128) <= 3, `expected blue ~128 at x=50, got ${midPx}`)
  assert.ok(Math.abs(midPx[3] - 128) <= 3, `expected alpha ~128 at x=50, got ${midPx}`)
  // At x=99 (red, mask alpha ~0.0): nearly transparent
  const rightPx = pxAt(99, 20)
  assert.ok(rightPx[3] <= 5, `expected near-zero alpha at x=99, got ${rightPx}`)

  // 2. WebGPU SDF compiles mask group commands and renders via temporary render target with 0 leaked temp resources
  const built = buildSdfInstancesFromTape(ops, 100, 40, 1)
  assert.equal(built.hasMaskGroups, true)
  assert.equal(built.instances.length, 2)
  assert.deepEqual(built.commands.map(c => c.type), ['pushMask', 'draw', 'popMask'])
  assert.equal(built.commands[0].mask.stops.length, 3)

  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const tempLive = { buffers: new Set(), textures: new Set() }
  const origReqAdapter = mockGpu.env.navigator.gpu.requestAdapter
  mockGpu.env.navigator.gpu.requestAdapter = async () => {
    const adapter = await origReqAdapter()
    const origReqDev = adapter.requestDevice
    return {
      ...adapter,
      async requestDevice() {
        const dev = await origReqDev()
        const origCB = dev.createBuffer.bind(dev)
        dev.createBuffer = (desc) => {
          const b = origCB(desc); tempLive.buffers.add(b)
          const od = b.destroy.bind(b); b.destroy = () => { tempLive.buffers.delete(b); od() }
          return b
        }
        const origCT = dev.createTexture.bind(dev)
        dev.createTexture = (desc) => {
          const t = origCT(desc); tempLive.textures.add(t)
          const od = t.destroy.bind(t); t.destroy = () => { tempLive.textures.delete(t); od() }
          return t
        }
        return dev
      },
    }
  }

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 40, dpr: 1 })
  const baseBufCount = tempLive.buffers.size
  const baseTexCount = tempLive.textures.size

  mgr.submitDecodedTape(created.handle, 1n, ops)
  const receipt = mgr.presentFrame(created.handle, 1n)
  assert.equal(receipt.status, FramePresentStatus.Presented)
  // Must have created a temporary render pass for the mask target AND a composite pass back to root
  assert.ok(mockGpu.stats.renderPasses.length >= 3, `expected root + mask target + composite passes, got ${mockGpu.stats.renderPasses.length}`)
  // Temporary mask texture & uniform buffer must be destroyed immediately after submit
  assert.equal(tempLive.buffers.size, baseBufCount, 'temporary mask uniform buffer must not leak after presentFrame')
  assert.equal(tempLive.textures.size, baseTexCount, 'temporary mask render target texture must not leak after presentFrame')
  mgr.dispose()
  assert.equal(tempLive.buffers.size, 0)
  assert.equal(tempLive.textures.size, 0)
})

// ---------------------------------------------------------------------------
// Test 34: executeRtp2Tape PushOpacity(0.5) composites two overlapping rectangles as a single group
// ---------------------------------------------------------------------------

test('executeRtp2Tape PushOpacity(0.5) renders overlapping rectangles to offscreen group without double-blending', () => {
  // Build RTP2 binary tape: PushOpacity(0.5), FillRect(red 0..50), FillRect(blue 20..70), PopOpacity
  const parts = []
  let opCount = 0
  const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); parts.push(b) }
  const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); parts.push(b) }
  const fillRect = (x, y, w, h, rgba) => { u32(3); f32(x); f32(y); f32(w); f32(h); u32(rgba); f32(0); opCount++ }
  const pushOpacity = (a) => { u32(6); f32(a); opCount++ }
  const popOpacity = () => { u32(7); opCount++ }

  pushOpacity(0.5)
  fillRect(0, 0, 50, 40, 0xFF0000FF)
  fillRect(20, 0, 50, 40, 0x0000FFFF)
  popOpacity()

  const bodyLen = parts.reduce((acc, p) => acc + p.byteLength, 0)
  const tape = new Uint8Array(8 + bodyLen)
  const dv = new DataView(tape.buffer)
  dv.setUint32(0, 0x52545032, true)
  dv.setUint32(4, opCount, true)
  let off = 8
  for (const p of parts) { tape.set(p, off); off += p.byteLength }

  const env = {
    OffscreenCanvas: class { constructor(w, h) { return createRichSoftwareCanvas2d(w, h) } },
  }
  const mainCanvas = createRichSoftwareCanvas2d(80, 40)
  executeRtp2Tape(mainCanvas.getContext('2d'), tape, env)

  const pxAt = (x, y) => {
    const i = (y * 80 + x) * 4
    return [mainCanvas.pixels[i], mainCanvas.pixels[i + 1], mainCanvas.pixels[i + 2], mainCanvas.pixels[i + 3]]
  }
  // Red-only region [0..20): premultiplied (128, 0, 0, 128)
  const redOnly = pxAt(10, 20)
  assert.ok(Math.abs(redOnly[0] - 128) <= 1 && redOnly[2] === 0 && Math.abs(redOnly[3] - 128) <= 1, `unexpected red-only pixel: ${redOnly}`)

  // Overlap region [20..50): blue completely replaces red inside offscreen group -> composited ONCE at 0.5 -> (0, 0, 128, 128)
  // (Double-blending bug would produce red=64, blue=128, alpha=191!)
  const overlap = pxAt(35, 20)
  assert.equal(overlap[0], 0, `overlap region must not double-blend red beneath blue, got ${overlap}`)
  assert.ok(Math.abs(overlap[2] - 128) <= 1, `overlap blue must be ~128, got ${overlap}`)
  assert.ok(Math.abs(overlap[3] - 128) <= 1, `overlap alpha must be ~128 (0.5), not 191 (0.75), got ${overlap}`)

  // Blue-only region [50..70): premultiplied (0, 0, 128, 128)
  const blueOnly = pxAt(60, 20)
  assert.ok(blueOnly[0] === 0 && Math.abs(blueOnly[2] - 128) <= 1 && Math.abs(blueOnly[3] - 128) <= 1, `unexpected blue-only pixel: ${blueOnly}`)
})

// ---------------------------------------------------------------------------
// Test 35: executeRtp2Tape interleaved PushClip/PushOpacity/PushTransform preserves clip and transform state
// ---------------------------------------------------------------------------

test('executeRtp2Tape keeps clip active across interleaved PushClip, PushOpacity, PushTransform, PopOpacity, PopTransform', () => {
  // Build RTP2 binary tape:
  // PushClip(0,0,10,10) -> PushOpacity(0.5) -> PushTransform(2,0,1,1) -> FillRect(red)
  // -> PopOpacity -> PopTransform -> FillRect(green) -> PopClip
  const parts = []
  let opCount = 0
  const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); parts.push(b) }
  const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); parts.push(b) }
  const pushClip = (x, y, w, h, r = 0) => { u32(1); f32(x); f32(y); f32(w); f32(h); f32(r); opCount++ }
  const popClip = () => { u32(2); opCount++ }
  const fillRect = (x, y, w, h, rgba) => { u32(3); f32(x); f32(y); f32(w); f32(h); u32(rgba); f32(0); opCount++ }
  const pushOpacity = (a) => { u32(6); f32(a); opCount++ }
  const popOpacity = () => { u32(7); opCount++ }
  const pushTransform = (tx, ty, sx, sy) => { u32(8); f32(tx); f32(ty); f32(sx); f32(sy); opCount++ }
  const popTransform = () => { u32(9); opCount++ }

  pushClip(0, 0, 10, 10)
  pushOpacity(0.5)
  pushTransform(2, 0, 1, 1)
  fillRect(0, 0, 20, 20, 0xFF0000FF)
  popOpacity()
  popTransform()
  fillRect(0, 0, 80, 40, 0x00FF00FF)
  popClip()

  const bodyLen = parts.reduce((acc, p) => acc + p.byteLength, 0)
  const tape = new Uint8Array(8 + bodyLen)
  const dv = new DataView(tape.buffer)
  dv.setUint32(0, 0x52545032, true)
  dv.setUint32(4, opCount, true)
  let off = 8
  for (const p of parts) { tape.set(p, off); off += p.byteLength }

  const env = {
    OffscreenCanvas: class { constructor(w, h) { return createRichSoftwareCanvas2d(w, h) } },
  }
  const mainCanvas = createRichSoftwareCanvas2d(80, 40)
  executeRtp2Tape(mainCanvas.getContext('2d'), tape, env)

  const pxAt = (x, y) => {
    const i = (y * 80 + x) * 4
    return [mainCanvas.pixels[i], mainCanvas.pixels[i + 1], mainCanvas.pixels[i + 2], mainCanvas.pixels[i + 3]]
  }

  // The offscreen transform is undone by PopTransform, so the green fill starts at x=0 inside the clip.
  const inside = pxAt(1, 5)
  assert.deepEqual(inside, [0, 255, 0, 255], `expected opaque green inside clip, got ${inside}`)

  // PopTransform must not pop the parent clip save: drawing outside the clip stays transparent.
  const outside = pxAt(50, 5)
  assert.deepEqual(outside, [0, 0, 0, 0], `clip must remain active after PopTransform, got ${outside}`)
})

test('executeRtp2Tape fallback keeps transform and clip state across PopOpacity', () => {
  const parts = []
  let opCount = 0
  const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); parts.push(b) }
  const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); parts.push(b) }
  const pushClip = (x, y, w, h) => { u32(1); f32(x); f32(y); f32(w); f32(h); f32(0); opCount++ }
  const popClip = () => { u32(2); opCount++ }
  const fillRect = (x, y, w, h, rgba) => { u32(3); f32(x); f32(y); f32(w); f32(h); u32(rgba); f32(0); opCount++ }
  const pushOpacity = (a) => { u32(6); f32(a); opCount++ }
  const popOpacity = () => { u32(7); opCount++ }
  const pushTransform = (tx, ty, sx, sy) => { u32(8); f32(tx); f32(ty); f32(sx); f32(sy); opCount++ }
  const popTransform = () => { u32(9); opCount++ }

  pushClip(0, 0, 10, 10)
  pushOpacity(0.5)
  pushTransform(2, 0, 1, 1)
  popOpacity()
  fillRect(0, 0, 1, 40, 0x0000FFFF)
  popTransform()
  fillRect(0, 0, 1, 40, 0x00FF00FF)
  popClip()

  const bodyLen = parts.reduce((acc, p) => acc + p.byteLength, 0)
  const tape = new Uint8Array(8 + bodyLen)
  const dv = new DataView(tape.buffer)
  dv.setUint32(0, 0x52545032, true)
  dv.setUint32(4, opCount, true)
  let off = 8
  for (const p of parts) { tape.set(p, off); off += p.byteLength }

  const mainCanvas = createRichSoftwareCanvas2d(80, 40)
  const realContext = mainCanvas.getContext('2d')
  const fallbackContext = new Proxy(realContext, {
    get(target, property, receiver) {
      if (property === 'canvas' || property === 'drawImage') return undefined
      return Reflect.get(target, property, receiver)
    },
  })
  executeRtp2Tape(fallbackContext, tape, {})

  const pxAt = (x, y) => {
    const i = (y * 80 + x) * 4
    return [mainCanvas.pixels[i], mainCanvas.pixels[i + 1], mainCanvas.pixels[i + 2], mainCanvas.pixels[i + 3]]
  }
  assert.deepEqual(pxAt(0, 5), [0, 255, 0, 255])
  assert.deepEqual(pxAt(2, 5), [0, 0, 255, 255])
  assert.deepEqual(pxAt(50, 5), [0, 0, 0, 0])
})

test('executeRtp2Tape fallback restores all drawing state across PopOpacity', () => {
  const parts = []
  let opCount = 0
  const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); parts.push(b) }
  const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); parts.push(b) }
  const pushOpacity = (a) => { u32(6); f32(a); opCount++ }
  const popOpacity = () => { u32(7); opCount++ }
  const fillRect = () => { u32(3); f32(0); f32(0); f32(1); f32(1); u32(0xFF0000FF); f32(0); opCount++ }
  const strokeRect = () => { u32(4); f32(0); f32(0); f32(1); f32(1); u32(0x00FF00FF); f32(3); f32(0); opCount++ }
  const drawTextRun = () => {
    const text = new TextEncoder().encode('inside')
    u32(5); f32(0); f32(0); u32(0x0000FFFF); f32(24); u32(text.byteLength); parts.push(text); opCount++
  }

  pushOpacity(0.5)
  fillRect()
  strokeRect()
  drawTextRun()
  popOpacity()

  const bodyLen = parts.reduce((acc, p) => acc + p.byteLength, 0)
  const tape = new Uint8Array(8 + bodyLen)
  const dv = new DataView(tape.buffer)
  dv.setUint32(0, 0x52545032, true)
  dv.setUint32(4, opCount, true)
  let off = 8
  for (const p of parts) { tape.set(p, off); off += p.byteLength }

  const ctx = {
    globalAlpha: 0.7,
    fillStyle: 'before-fill',
    strokeStyle: 'before-stroke',
    lineWidth: 2,
    font: 'before-font',
    fillRect() {},
    strokeRect() {},
    fillText() {},
  }
  executeRtp2Tape(ctx, tape, {})

  assert.deepEqual({
    globalAlpha: ctx.globalAlpha,
    fillStyle: ctx.fillStyle,
    strokeStyle: ctx.strokeStyle,
    lineWidth: ctx.lineWidth,
    font: ctx.font,
  }, {
    globalAlpha: 0.7,
    fillStyle: 'before-fill',
    strokeStyle: 'before-stroke',
    lineWidth: 2,
    font: 'before-font',
  })
})

// ---------------------------------------------------------------------------
// Test 36: Synchronous device.destroy() + presentFrame() race bumps epoch once and zeroes old GPU resources
// ---------------------------------------------------------------------------

test('synchronous device.destroy() followed by presentFrame() shares single recovery transaction and zeroes old resources', async () => {
  resetSharedGpuDevice()
  const trackedByDevice = new Map()
  const mockGpu = createMockWebGpuEnv()
  const origReqAdapter = mockGpu.env.navigator.gpu.requestAdapter
  mockGpu.env.navigator.gpu.requestAdapter = async () => {
    const adapter = await origReqAdapter()
    const origReqDev = adapter.requestDevice
    return {
      ...adapter,
      async requestDevice() {
        const dev = await origReqDev()
        const live = { buffers: new Set(), textures: new Set() }
        trackedByDevice.set(dev, live)
        const origCB = dev.createBuffer.bind(dev)
        dev.createBuffer = (desc) => {
          const b = origCB(desc); live.buffers.add(b)
          const od = b.destroy.bind(b); b.destroy = () => { live.buffers.delete(b); od() }
          return b
        }
        const origCT = dev.createTexture.bind(dev)
        dev.createTexture = (desc) => {
          const t = origCT(desc); live.textures.add(t)
          const od = t.destroy.bind(t); t.destroy = () => { live.textures.delete(t); od() }
          return t
        }
        return dev
      },
    }
  }

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: true })
  const s1 = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 160, logicalH: 120, dpr: 1 })
  const s2 = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 160, logicalH: 120, dpr: 1 })
  const dev1 = s1.surface.gpu.device
  const live1 = trackedByDevice.get(dev1)
  const epochBefore = mgr.gpuEpoch

  // Destroy device synchronously, then immediately call presentFrame BEFORE device.lost microtask fires
  dev1.destroy()
  const dropped = mgr.presentFrame(s1.handle, 1n)
  assert.equal(dropped.status, FramePresentStatus.Dropped)
  assert.equal(live1.buffers.size, 0, 'all buffers across both surfaces on lost dev1 must be freed immediately')
  assert.equal(live1.textures.size, 0, 'all textures across both surfaces on lost dev1 must be freed immediately')

  // Flush microtasks so both device.lost listener and recovery finish
  await flushMicrotasks(12)
  assert.equal(mgr.gpuEpoch, epochBefore + 1, 'presentFrame catch + device.lost listener must advance gpuEpoch only once')
  assert.equal(mockGpu.stats.devicesCreated, 2, 'must rebuild shared GPUDevice only once')
  assert.equal(s1.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(s2.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(s1.surface.gpu.device, s2.surface.gpu.device)
  assert.notEqual(s1.surface.gpu.device, dev1)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 39 (P0-1): Persistent getCurrentTexture() failure terminates recovery cleanly without infinite microtask storm
// ---------------------------------------------------------------------------

test('persistent non-device.lost getCurrentTexture failure stops after single recovery attempt without microtask storm or GPU leaks', async () => {
  resetSharedGpuDevice()
  const trackedByDevice = new Map()
  const mockGpu = createMockWebGpuEnv()
  const origReqAdapter = mockGpu.env.navigator.gpu.requestAdapter
  mockGpu.env.navigator.gpu.requestAdapter = async () => {
    const adapter = await origReqAdapter()
    const origReqDev = adapter.requestDevice
    return {
      ...adapter,
      async requestDevice() {
        const dev = await origReqDev()
        const live = { buffers: new Set(), textures: new Set() }
        trackedByDevice.set(dev, live)
        const origCB = dev.createBuffer.bind(dev)
        dev.createBuffer = (desc) => {
          const b = origCB(desc); live.buffers.add(b)
          const od = b.destroy.bind(b); b.destroy = () => { live.buffers.delete(b); od() }
          return b
        }
        const origCT = dev.createTexture.bind(dev)
        dev.createTexture = (desc) => {
          const t = origCT(desc); live.textures.add(t)
          const od = t.destroy.bind(t); t.destroy = () => { live.textures.delete(t); od() }
          return t
        }
        return dev
      },
    }
  }

  let failPersistently = false
  const canvas = {
    width: 0,
    height: 0,
    getContext(kind) {
      if (kind !== 'webgpu') return null
      if (!this._ctx) {
        this._ctx = {
          configure(cfg) { this._cfg = cfg },
          unconfigure() { this._cfg = null },
          getCurrentTexture() {
            if (failPersistently) throw new Error('persistent swapchain failure')
            return { createView: () => ({ swapchain: true }) }
          },
        }
      }
      return this._ctx
    },
  }

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true, autoRecover: true })
  const created = await mgr.createSurfaceAsync({ canvas, logicalW: 160, logicalH: 90, dpr: 1 })
  const s = created.surface
  const dev1 = s.gpu.device

  const tb = new TapeBuilder()
  tb.emit(OP_FILL_COLOR, [1, 0, 0, 1])
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [0, 0, 40, 40])
  tb.emit(OP_FILL, [0], 0)
  const ops = decodeRenderTape(tb.toUint8Array()).ops
  mgr.submitDecodedTape(created.handle, 1n, ops)
  assert.equal(mgr.presentFrame(created.handle, 1n).status, FramePresentStatus.Presented)

  // Enable persistent failure: must NOT loop infinitely creating devices!
  failPersistently = true
  const dropped = mgr.presentFrame(created.handle, 2n)
  assert.equal(dropped.status, FramePresentStatus.Dropped)
  assert.equal(dropped.code, -6)

  await flushMicrotasks(30)
  assert.equal(mockGpu.stats.devicesCreated, 2, 'must not spawn unbounded GPUDevice rebuild loop on persistent swapchain failure')
  assert.equal(s.phase, SurfaceSlotPhase.DeviceLost, 'surface must remain in DeviceLost when replay fails and 2D is unavailable')
  assert.equal(s.stats.recoveries, 0, 'failed recovery replay must not increment recoveries count')
  assert.equal(trackedByDevice.get(dev1).buffers.size, 0, 'dev1 buffers must be freed')
  assert.equal(trackedByDevice.get(dev1).textures.size, 0, 'dev1 textures must be freed')
  for (const [, live] of trackedByDevice) {
    assert.equal(live.buffers.size, 0, 'all buffers on failed replacement device must be freed')
    assert.equal(live.textures.size, 0, 'all textures on failed replacement device must be freed')
  }

  // Manual recovery while failure persists returns { ok: false, code: -6 } cleanly
  const manualFail = await mgr.recoverSurfaceAsync(s.handle)
  assert.equal(manualFail.ok, false)
  assert.equal(manualFail.code, -6)
  assert.equal(s.phase, SurfaceSlotPhase.DeviceLost)

  // Once swapchain recovers, a subsequent manual recovery succeeds cleanly
  failPersistently = false
  const manualOk = await mgr.recoverSurfaceAsync(s.handle)
  assert.equal(manualOk.ok, true)
  assert.equal(s.phase, SurfaceSlotPhase.Active)
  assert.equal(s.stats.recoveries, 1)
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 40 (P0-2): Secondary device loss mid-recovery & manual recovery racing sibling present failure
// ---------------------------------------------------------------------------

test('mid-recovery replacement device loss and manual recovery racing sibling present failure never strand surfaces in DeviceLost', async () => {
  // Part A: s1 has a custom shader layer (slow async rebuild, s1.gpu === null), s2 has none.
  // Replacement device dev2 is lost while s1 is still awaiting shader pipeline -> BOTH must recover to dev3.
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: true })

  const p1 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  const p2 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const [c1, c2] = await Promise.all([p1, p2])
  assert.equal(c1.ok, true)
  assert.equal(c2.ok, true)
  const dev1 = c1.surface.gpu.device

  const pLayer = mgr.attachCustomShaderLayer(c1.handle, {
    source: '@fragment fn fs_main() -> @location(0) vec4f { return vec4f(0.5); }',
  })
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  assert.equal((await pLayer).ok, true)

  // Lose dev1 -> starts tx1 for both s1 and s2
  dev1.destroy()
  await flushMicrotasks(2)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.DeviceLost)

  // Resolve dev2 and main SDF pipeline -> s2 binds dev2 immediately, while s1 awaits custom shader pipeline (s1.gpu === null)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(4)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.Active)
  const dev2 = c2.surface.gpu.device
  assert.notEqual(dev2, dev1)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c1.surface.gpu, null)

  // Lose dev2 BEFORE s1's shader pipeline resolves!
  dev2.destroy()
  await flushMicrotasks(2)
  // Resolve stale shader pipeline from dev2
  if (ctrl.pendingPipelines.length) ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(2)

  // Now resolve dev3, SDF pipeline, and s1's custom shader pipeline on dev3
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(2)
  if (ctrl.pendingPipelines.length) ctrl.pendingPipelines.shift().resolve()
  await flushMicrotasks(6)

  assert.equal(c1.surface.phase, SurfaceSlotPhase.Active, 's1 must not be stranded in DeviceLost after mid-recovery dev2 loss')
  assert.equal(c2.surface.phase, SurfaceSlotPhase.Active, 's2 must also recover onto dev3')
  assert.equal(c1.surface.gpu.device, c2.surface.gpu.device)
  assert.notEqual(c1.surface.gpu.device, dev2)
  mgr.dispose()

  // Part B: Manual recovery on s1 races with sibling s2 throwing in presentFrame on dev1
  resetSharedGpuDevice()
  const ctrl2 = createControllableWebGpuEnv()
  const mgr2 = createWebSurfaceManager({ env: ctrl2.env, prewarm: false, autoRecover: true })
  let failS2 = false
  const s2Canvas = {
    width: 0, height: 0,
    getContext(kind) {
      if (kind !== 'webgpu') return null
      if (!this._ctx) {
        this._ctx = {
          configure(cfg) { this._cfg = cfg },
          unconfigure() { this._cfg = null },
          getCurrentTexture() {
            if (failS2) { failS2 = false; throw new Error('s2 swapchain error on dev1') }
            return { createView: () => ({ swapchain: true }) }
          },
        }
      }
      return this._ctx
    },
  }
  const q1 = mgr2.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 80, dpr: 1 })
  const q2 = mgr2.createSurfaceAsync({ canvas: s2Canvas, logicalW: 100, logicalH: 80, dpr: 1 })
  await flushMicrotasks(2)
  ctrl2.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl2.pendingPipelines.shift().resolve()
  const [b1, b2] = await Promise.all([q1, q2])
  const origDev = b1.surface.gpu.device
  const epoch0 = mgr2.gpuEpoch

  // s1 starts manual recovery (dev1 added to handledLostDevices, tx1 created, epoch -> epoch0 + 1)
  const pManual = mgr2.recoverSurfaceAsync(b1.handle)
  assert.equal(mgr2.gpuEpoch, epoch0 + 1)

  // Immediately, s2 (still on dev1) throws in presentFrame -> must join tx1 without bumping epoch or aborting s1!
  failS2 = true
  const drop2 = mgr2.presentFrame(b2.handle, 1n)
  assert.equal(drop2.status, FramePresentStatus.Dropped)
  assert.equal(mgr2.gpuEpoch, epoch0 + 1, 'sibling presentFrame failure on already-retiring dev1 must not bump epoch again')

  await flushMicrotasks(2)
  ctrl2.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl2.pendingPipelines.shift().resolve()
  const res1 = await pManual
  await flushMicrotasks(6)

  assert.equal(res1.ok, true, 's1 manual recovery must not be aborted by sibling failure on retiring dev1')
  assert.equal(b1.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(b2.surface.phase, SurfaceSlotPhase.Active, 'sibling s2 must join active recovery tx and return to Active')
  assert.equal(b1.surface.gpu.device, b2.surface.gpu.device)
  assert.notEqual(b1.surface.gpu.device, origDev)
  mgr2.dispose()
})

// ---------------------------------------------------------------------------
// Test 41 (P1-2 & P1-3): Nested linear mask under non-zero damage offset, save/restore mask isolation,
// and WebGPU mask uniform payload + disjoint overlapping damage normalization
// ---------------------------------------------------------------------------

test('Canvas2D nested linear masks align under non-zero damage offset with saveDepth isolation; WebGPU validates mask uniforms and disjoint overlapping damages', async () => {
  // 1. Canvas2D nested linear mask with non-zero damage rect { x: 60, y: 0, w: 40, h: 40 }
  // Also test OP_RESTORE inside mask cannot pop outer OP_SAVE state.
  const tb = new TapeBuilder()
  tb.emit(OP_SAVE)
  tb.emit(OP_TRANSLATE, [10, 0])
  // Outer mask: alpha=0.5 everywhere across [0..100]
  tb.emit(OP_PUSH_LINEAR_MASK, [0, 0, 100, 0])
  tb.emit(OP_COLOR_STOP, [0.0, 1, 1, 1, 0.5])
  tb.emit(OP_COLOR_STOP, [1.0, 1, 1, 1, 0.5])
  // Inner mask: alpha=0.5 everywhere -> combined alpha = 0.25 (~64)
  tb.emit(OP_PUSH_LINEAR_MASK, [0, 0, 100, 0])
  tb.emit(OP_COLOR_STOP, [0.0, 1, 1, 1, 0.5])
  tb.emit(OP_COLOR_STOP, [1.0, 1, 1, 1, 0.5])
  // Attempt unbalanced OP_RESTORE inside inner mask (must NOT pop outer OP_SAVE translate(10,0))
  tb.emit(OP_RESTORE)
  tb.emit(OP_FILL_COLOR, [1, 0, 0, 1])
  tb.emit(OP_BEGIN_PATH)
  // Rect at local [50..90] -> with translate(10,0) becomes world [60..100], matching damage {x:60,y:0,w:40,h:40}
  tb.emit(OP_RECT, [50, 0, 40, 40])
  tb.emit(OP_FILL, [0], 0)
  tb.emit(OP_POP_MASK)
  tb.emit(OP_POP_MASK)
  tb.emit(OP_RESTORE)
  const ops = decodeRenderTape(tb.toUint8Array()).ops

  const softEnv = {
    OffscreenCanvas: class { constructor(w, h) { return createRichSoftwareCanvas2d(w, h) } },
  }
  const c2dCanvas = createRichSoftwareCanvas2d(100, 40)
  replayTapeCanvas2d(c2dCanvas.getContext('2d'), ops, 100, 40, 1, [{ x: 60, y: 0, w: 40, h: 40 }], softEnv)

  const pxAt = (x, y) => {
    const i = (y * 100 + x) * 4
    return [c2dCanvas.pixels[i], c2dCanvas.pixels[i + 1], c2dCanvas.pixels[i + 2], c2dCanvas.pixels[i + 3]]
  }
  // Inside damage [60..100): must be red at ~0.25 alpha (64), NOT shifted off-canvas to zero!
  const inside = pxAt(75, 20)
  assert.ok(Math.abs(inside[0] - 64) <= 3, `expected nested mask red ~64 at x=75, got ${inside}`)
  assert.ok(Math.abs(inside[3] - 64) <= 3, `expected nested mask alpha ~64 at x=75, got ${inside}`)
  // Outside damage [0..60): untouched transparent
  assert.deepEqual(pxAt(20, 20), [0, 0, 0, 0])

  // 2. WebGPU mask uniform payload + overlapping damage rects normalized to strictly disjoint scissors
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const writtenBuffers = []
  const recordedScissorsByPass = []
  const origReqAdapter = mockGpu.env.navigator.gpu.requestAdapter
  mockGpu.env.navigator.gpu.requestAdapter = async () => {
    const adapter = await origReqAdapter()
    const origReqDev = adapter.requestDevice
    return {
      ...adapter,
      async requestDevice() {
        const dev = await origReqDev()
        const origWrite = dev.queue.writeBuffer.bind(dev.queue)
        dev.queue.writeBuffer = (buf, off, data) => {
          writtenBuffers.push({ size: data.byteLength, data: new Float32Array(data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength)) })
          return origWrite(buf, off, data)
        }
        const origEnc = dev.createCommandEncoder.bind(dev)
        dev.createCommandEncoder = () => {
          const enc = origEnc()
          const origPass = enc.beginRenderPass.bind(enc)
          enc.beginRenderPass = (desc) => {
            const p = origPass(desc)
            const passScissors = []
            recordedScissorsByPass.push(passScissors)
            const origSc = p.setScissorRect?.bind(p)
            p.setScissorRect = (x, y, w, h) => {
              passScissors.push({ x, y, w, h })
              origSc?.(x, y, w, h)
            }
            return p
          }
          return enc
        }
        return dev
      },
    }
  }

  const mgr = createWebSurfaceManager({ env: mockGpu.env, prewarm: true })
  const created = await mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 40, dpr: 1 })
  // First present full frame to clear needsFullRepaint
  const maskTb = new TapeBuilder()
  maskTb.emit(OP_PUSH_LINEAR_MASK, [10, 0, 90, 0])
  maskTb.emit(OP_COLOR_STOP, [0.0, 1, 1, 1, 1.0])
  maskTb.emit(OP_COLOR_STOP, [0.5, 1, 1, 1, 0.5])
  maskTb.emit(OP_COLOR_STOP, [1.0, 1, 1, 1, 0.0])
  maskTb.emit(OP_FILL_COLOR, [1, 0, 0, 1])
  maskTb.emit(OP_BEGIN_PATH)
  maskTb.emit(OP_RECT, [0, 0, 100, 40])
  maskTb.emit(OP_FILL, [0], 0)
  maskTb.emit(OP_POP_MASK)
  const maskOps = decodeRenderTape(maskTb.toUint8Array()).ops

  mgr.submitDecodedTape(created.handle, 1n, maskOps)
  assert.equal(mgr.presentFrame(created.handle, 1n).status, FramePresentStatus.Presented)

  // Verify maskBuf uniform payload (268 floats = 1072 bytes)
  const maskUniform = writtenBuffers.find(w => w.size === 268 * 4)
  assert.ok(maskUniform, 'WebGPU mask pass must upload 268-float uniform buffer')
  assert.equal(maskUniform.data[0], 100)
  assert.equal(maskUniform.data[1], 40)
  assert.equal(maskUniform.data[4], 10)
  assert.equal(maskUniform.data[5], 0)
  assert.equal(maskUniform.data[6], 90)
  assert.equal(maskUniform.data[7], 0)
  assert.ok(Math.abs(maskUniform.data[12 + 0] - 1.0) < 1e-4, 'LUT t=0 must be 1.0')
  assert.ok(Math.abs(maskUniform.data[12 + 128] - 0.5) < 0.01, 'LUT t=0.5 must be ~0.5')
  assert.ok(Math.abs(maskUniform.data[12 + 255] - 0.0) < 1e-4, 'LUT t=1.0 must be 0.0')

  // Now submit overlapping partial damage rects -> composite pass scissors on root must be strictly pairwise disjoint!
  recordedScissorsByPass.length = 0
  mgr.submitDecodedTape(created.handle, 2n, maskOps, [
    { x: 0, y: 0, w: 60, h: 30 },
    { x: 40, y: 10, w: 60, h: 30 },
  ])
  assert.equal(mgr.presentFrame(created.handle, 2n).status, FramePresentStatus.Presented)
  // Last render pass is the root composite pass (popMask -> root)
  const rootCompositeScissors = recordedScissorsByPass[recordedScissorsByPass.length - 1]
  assert.ok(rootCompositeScissors.length >= 1)
  let totalArea = 0
  for (let i = 0; i < rootCompositeScissors.length; i++) {
    const a = rootCompositeScissors[i]
    totalArea += a.w * a.h
    for (let j = i + 1; j < rootCompositeScissors.length; j++) {
      const b = rootCompositeScissors[j]
      const overlap = a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h
      assert.equal(overlap, false, `root composite scissors must be pairwise disjoint, got ${JSON.stringify(a)} vs ${JSON.stringify(b)}`)
    }
  }
  // Exact union area of [0..60]x[0..30] (1800) U [40..100]x[10..40] (1800) minus overlap [40..60]x[10..30] (400) = 3200
  assert.equal(totalArea, 3200, 'disjoint scissor union area must exactly equal union of overlapping damage rects')
  mgr.dispose()
})

// ---------------------------------------------------------------------------
// Test 42 (P1-4): executeRtp2Tape independent clip/opacity/transform stacks + no-setTransform double-transform guard
// ---------------------------------------------------------------------------

test('executeRtp2Tape balances root ctx stack across interleaved PushTransform/PushClip/PushOpacity and avoids double-transform without setTransform', () => {
  const buildTape = (fn) => {
    const parts = []
    let opCount = 0
    const u32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0, true); parts.push(b) }
    const f32 = (v) => { const b = new Uint8Array(4); new DataView(b.buffer).setFloat32(0, v, true); parts.push(b) }
    fn({
      pushClip: (x, y, w, h, r = 0) => { u32(1); f32(x); f32(y); f32(w); f32(h); f32(r); opCount++ },
      popClip: () => { u32(2); opCount++ },
      fillRect: (x, y, w, h, rgba) => { u32(3); f32(x); f32(y); f32(w); f32(h); u32(rgba); f32(0); opCount++ },
      pushOpacity: (a) => { u32(6); f32(a); opCount++ },
      popOpacity: () => { u32(7); opCount++ },
      pushTransform: (tx, ty, sx, sy) => { u32(8); f32(tx); f32(ty); f32(sx); f32(sy); opCount++ },
      popTransform: () => { u32(9); opCount++ },
    })
    const bodyLen = parts.reduce((acc, p) => acc + p.byteLength, 0)
    const tape = new Uint8Array(8 + bodyLen)
    const dv = new DataView(tape.buffer)
    dv.setUint32(0, 0x52545032, true)
    dv.setUint32(4, opCount, true)
    let off = 8
    for (const p of parts) { tape.set(p, off); off += p.byteLength }
    return tape
  }

  // Case A: PushTransform(20,0) -> PushOpacity(0.5) -> PopTransform -> FillRect(0,0,10,10, red) -> PopOpacity
  // PopTransform inside PushOpacity must undo the (20,0) offset so red renders at x=0..10 (NOT x=20..30),
  // and root ctx save/restore depth must return to 0!
  const tapeA = buildTape(t => {
    t.pushTransform(20, 0, 1, 1)
    t.pushOpacity(0.5)
    t.popTransform()
    t.fillRect(0, 0, 10, 10, 0xFF0000FF)
    t.popOpacity()
  })
  const env = { OffscreenCanvas: class { constructor(w, h) { return createRichSoftwareCanvas2d(w, h) } } }
  const cA = createRichSoftwareCanvas2d(60, 20)
  const ctxA = cA.getContext('2d')
  let saveDepthA = 0
  const origSaveA = ctxA.save.bind(ctxA)
  const origRestoreA = ctxA.restore.bind(ctxA)
  ctxA.save = () => { saveDepthA++; origSaveA() }
  ctxA.restore = () => { saveDepthA--; origRestoreA() }

  executeRtp2Tape(ctxA, tapeA, env)
  assert.equal(saveDepthA, 0, 'root ctx save/restore depth must be balanced after interleaved PushTransform/PushOpacity')
  const pxA = (x, y) => { const i = (y * 60 + x) * 4; return [cA.pixels[i], cA.pixels[i + 1], cA.pixels[i + 2], cA.pixels[i + 3]] }
  assert.ok(Math.abs(pxA(5, 5)[0] - 128) <= 1 && Math.abs(pxA(5, 5)[3] - 128) <= 1, `red must appear at x=5 after PopTransform, got ${pxA(5, 5)}`)
  assert.deepEqual(pxA(25, 5), [0, 0, 0, 0], `nothing should appear at old transform x=25, got ${pxA(25, 5)}`)

  // Case B: PushOpacity(0.5) -> PushClip(10,0,10,10) -> FillRect(0,0,30,10, blue) -> PopOpacity -> FillRect(0,0,30,10, green) -> PopClip
  // Clip pushed inside PushOpacity must remain active on root ctx after PopOpacity until PopClip, and stack depth == 0!
  const tapeB = buildTape(t => {
    t.pushOpacity(0.5)
    t.pushClip(10, 0, 10, 10)
    t.fillRect(0, 0, 30, 10, 0x0000FFFF)
    t.popOpacity()
    t.fillRect(0, 0, 30, 10, 0x00FF00FF)
    t.popClip()
  })
  const cB = createRichSoftwareCanvas2d(60, 20)
  const ctxB = cB.getContext('2d')
  let saveDepthB = 0
  const origSaveB = ctxB.save.bind(ctxB)
  const origRestoreB = ctxB.restore.bind(ctxB)
  ctxB.save = () => { saveDepthB++; origSaveB() }
  ctxB.restore = () => { saveDepthB--; origRestoreB() }

  executeRtp2Tape(ctxB, tapeB, env)
  assert.equal(saveDepthB, 0, 'root ctx save/restore depth must be balanced after interleaved PushOpacity/PushClip')
  const pxB = (x, y) => { const i = (y * 60 + x) * 4; return [cB.pixels[i], cB.pixels[i + 1], cB.pixels[i + 2], cB.pixels[i + 3]] }
  assert.deepEqual(pxB(5, 5), [0, 0, 0, 0], 'outside clip x=5 must stay transparent')
  assert.deepEqual(pxB(15, 5), [0, 255, 0, 255], 'inside clip x=15 must receive opaque green over blue')
  assert.deepEqual(pxB(25, 5), [0, 0, 0, 0], 'outside clip x=25 must stay transparent')

  // Case C: Context without setTransform must NOT double-transform PushTransform + PushOpacity
  const tapeC = buildTape(t => {
    t.pushTransform(15, 0, 1, 1)
    t.pushOpacity(0.5)
    t.fillRect(0, 0, 10, 10, 0xFF0000FF)
    t.popOpacity()
    t.popTransform()
  })
  const cC = createRichSoftwareCanvas2d(60, 20)
  const realC = cC.getContext('2d')
  const noSetTransformCtx = new Proxy(realC, {
    get(target, prop, receiver) {
      if (prop === 'setTransform') return undefined
      const v = Reflect.get(target, prop, receiver)
      return typeof v === 'function' ? v.bind(target) : v
    },
  })
  executeRtp2Tape(noSetTransformCtx, tapeC, env)
  const pxC = (x, y) => { const i = (y * 60 + x) * 4; return [cC.pixels[i], cC.pixels[i + 1], cC.pixels[i + 2], cC.pixels[i + 3]] }
  assert.ok(Math.abs(pxC(20, 5)[0] - 128) <= 1, `rect must be at single-transformed x=15..25, got ${pxC(20, 5)}`)
  assert.deepEqual(pxC(35, 5), [0, 0, 0, 0], `must not double-transform to x=30..40, got ${pxC(35, 5)}`)
})

test('web_pal_image_decode_async enforces Honesty Gate, supports URL fetch, and consumes failed tickets on poll', async () => {
  const mem = new WebAssembly.Memory({ initial: 1 })
  const url = 'https://example.com/photo.png'
  const urlBytes = new TextEncoder().encode(url)
  new Uint8Array(mem.buffer, 16, urlBytes.length).set(urlBytes)
  new Uint8Array(mem.buffer, 128, 8).set([137, 80, 78, 71, 13, 10, 26, 10])

  // (a) Missing createImageBitmap returns WEB_PAL_ERR_UNSUPPORTED (-5)
  const mgrNoBmp = createWebSurfaceManager({ env: { Blob: class {} }, memory: mem, prewarm: false })
  assert.equal(mgrNoBmp.webPalImports.web_pal_image_decode_async(128, 8, 0), -5)
  assert.equal(mgrNoBmp.webPalImports.web_pal_image_poll(1, 256, 12), -4)
  mgrNoBmp.dispose()

  // (b) isUrl=1 without env.fetch returns WEB_PAL_ERR_UNSUPPORTED (-5)
  const mgrNoFetch = createWebSurfaceManager({
    env: { Blob: class {}, createImageBitmap: async () => ({ width: 10, height: 10, close() {} }) },
    memory: mem,
    prewarm: false,
  })
  assert.equal(mgrNoFetch.webPalImports.web_pal_image_decode_async(16, urlBytes.length, 1), -5)
  assert.equal(mgrNoFetch.webPalImports.web_pal_image_poll(1, 256, 12), -4)
  mgrNoFetch.dispose()

  // (c) isUrl=1 with env.fetch + createImageBitmap resolves PENDING -> OK with real dimensions
  const fetchedUrls = []
  const bmpDeferred = createDeferred()
  const mgrUrl = createWebSurfaceManager({
    env: {
      Blob: class MockBlob { constructor(parts) { this.parts = parts } },
      fetch: async (u) => {
        fetchedUrls.push(u)
        return { ok: true, blob: async () => ({ mockBlob: true }) }
      },
      createImageBitmap: () => bmpDeferred.promise,
    },
    memory: mem,
    prewarm: false,
  })
  const tOk = mgrUrl.webPalImports.web_pal_image_decode_async(16, urlBytes.length, 1)
  assert.ok(tOk > 0)
  assert.equal(mgrUrl.webPalImports.web_pal_image_poll(tOk, 256, 12), -1)
  bmpDeferred.resolve({ width: 320, height: 180, close() {} })
  await flushMicrotasks()
  await flushMicrotasks()
  assert.deepEqual(fetchedUrls, [url])
  assert.equal(mgrUrl.webPalImports.web_pal_image_poll(tOk, 256, 12), 0)
  const dv = new DataView(mem.buffer, 256, 12)
  assert.equal(dv.getUint32(0, true), 320)
  assert.equal(dv.getUint32(4, true), 180)
  assert.equal(dv.getUint32(8, true), tOk)
  mgrUrl.dispose()

  // (d) fetch 404 / reject: first poll returns -2 and consumes ticket; second poll returns -4
  let callIdx = 0
  const mgrFail = createWebSurfaceManager({
    env: {
      Blob: class {},
      fetch: async () => {
        if (callIdx++ === 0) return { ok: false, status: 404, blob: async () => ({}) }
        throw new Error('network error')
      },
      createImageBitmap: async () => ({ width: 1, height: 1, close() {} }),
    },
    memory: mem,
    prewarm: false,
  })
  const t404 = mgrFail.webPalImports.web_pal_image_decode_async(16, urlBytes.length, 1)
  const tRej = mgrFail.webPalImports.web_pal_image_decode_async(16, urlBytes.length, 1)
  await flushMicrotasks()
  await flushMicrotasks()
  assert.equal(mgrFail.webPalImports.web_pal_image_poll(t404, 256, 12), -2)
  assert.equal(mgrFail.webPalImports.web_pal_image_poll(t404, 256, 12), -4)
  assert.equal(mgrFail.webPalImports.web_pal_image_poll(tRej, 256, 12), -2)
  assert.equal(mgrFail.webPalImports.web_pal_image_poll(tRej, 256, 12), -4)
  mgrFail.dispose()
})

// ---------------------------------------------------------------------------
// PR-01 Regressions: F1 offscreen snapshot & slots, F2 atlas overlap, F3 recovery tx, F4 stroke gradient
// ---------------------------------------------------------------------------

test('F1: offscreen replay ticket copies Wasm inputs synchronously so memory.grow and scratch mutation do not corrupt async replay', async () => {
  resetSharedGpuDevice()
  const mem = new WebAssembly.Memory({ initial: 1 })
  const tape = new TapeBuilder()
  tape.pushU32(0x52545032)
  tape.pushU32(1)
  tape.pushU32(3) // FillRect
  tape.pushF32(0)
  tape.pushF32(0)
  tape.pushF32(1)
  tape.pushF32(1)
  tape.pushU32(0xff0000ff)
  tape.pushF32(0)
  const rawTape = tape.toUint8Array()
  new Uint8Array(mem.buffer, 16, rawTape.byteLength).set(rawTape)

  const mapped = new Uint8Array(256)
  mapped.set([71, 72, 73, 74], 0)
  const mockGpu = createMockWebGpuEnv({ readbackBytes: mapped })
  const mgr = createWebSurfaceManager({ env: mockGpu.env, memory: mem, prewarm: true })
  await mgr.prewarm()
  await flushMicrotasks()

  const ticket = mgr.webPalImports.web_pal_gpu_offscreen_replay_rgba_ticket(
    128, 1, 1, 8, 16, rawTape.byteLength, 0, 0, 0, 0, true,
  )
  assert.ok(ticket > 0)
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), -1, 'valid ticket starts pending')

  // Immediately overwrite Wasm scratch tape with garbage AND trigger memory.grow()
  new Uint8Array(mem.buffer, 16, rawTape.byteLength).fill(0xee)
  mem.grow(1)

  await flushMicrotasks(12)
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), 0, 'async replay must decode original copied bytes across memory.grow')
  assert.deepEqual([...new Uint8Array(mem.buffer, 128, 8)], [71, 72, 73, 74, 0, 0, 0, 0])
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), -4, 'completed ticket must be retired after poll')
  mgr.dispose()
})

test('F1: offscreen replay fails closed on non-zero animation slots instead of silently dropping them', async () => {
  resetSharedGpuDevice()
  const mem = new WebAssembly.Memory({ initial: 1 })
  const tape = new TapeBuilder()
  tape.pushU32(0x52545032)
  tape.pushU32(1)
  tape.pushU32(3)
  tape.pushF32(0)
  tape.pushF32(0)
  tape.pushF32(1)
  tape.pushF32(1)
  tape.pushU32(0x00ff00ff)
  tape.pushF32(0)
  const rawTape = tape.toUint8Array()
  new Uint8Array(mem.buffer, 16, rawTape.byteLength).set(rawTape)
  new Float32Array(mem.buffer, 96, 2).set([12.5, 34.0])

  const mapped = new Uint8Array(256)
  mapped.set([99, 98, 97, 96], 0)
  const mockGpu = createMockWebGpuEnv({ readbackBytes: mapped })
  const mgr = createWebSurfaceManager({ env: mockGpu.env, memory: mem, prewarm: true })
  await mgr.prewarm()
  await flushMicrotasks()

  const ticket = mgr.webPalImports.web_pal_gpu_offscreen_replay_rgba_ticket(
    128, 1, 1, 8, 16, rawTape.byteLength, 96, 2, 0, 0, true,
  )
  assert.ok(ticket > 0)
  assert.equal(mgr.webPalImports.web_pal_gpu_offscreen_poll(ticket), -5, 'non-zero animation slots must fail closed with WEB_PAL_ERR_UNSUPPORTED')
  assert.deepEqual([...new Uint8Array(mem.buffer, 128, 8)], [0, 0, 0, 0, 0, 0, 0, 0], 'failed ticket must not write readback pixels')

  const replayed = await mgr.replayGpuOffscreenRgba(
    128, 1, 1, 8, 16, rawTape.byteLength, 96, 2, 0, 0, true,
  )
  assert.equal(replayed, false, 'replayGpuOffscreenRgba must return false for unsupported non-zero animation slots')
  mgr.dispose()
})

test('F2: cross-frame vector atlas allocation never reuses active coordinates of the current frame and overflows cleanly', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const dev = await mockGpu.env.navigator.gpu.requestAdapter().then(a => a.requestDevice())
  const atlas = createZeroCopyVectorAtlas(dev, mockGpu.env, 8) // Only one 6x6 slot fits at (1, 1)

  // Frame 1: allocate 6x6 slot at (1, 1), second allocation overflows
  atlas.beginFrame()
  const f1s1 = atlas.allocate(6, 6, 'frame1-slot')
  assert.ok(f1s1)
  assert.equal(f1s1.x, 1)
  assert.equal(f1s1.y, 1)
  assert.equal(atlas.allocate(6, 6, 'frame1-overflow'), null)
  assert.equal(atlas.overflowCount, 1)
  assert.equal(atlas.overflowedThisFrame, true)

  // Frame 2: old inactive 'frame1-slot' MUST NOT be reusable at (1, 1) once 'frame2-first' occupies (1, 1)
  atlas.beginFrame()
  const f2s1 = atlas.allocate(6, 6, 'frame2-first')
  assert.ok(f2s1)
  assert.equal(f2s1.x, 1)
  assert.equal(f2s1.y, 1)
  const f2s2 = atlas.allocate(6, 6, 'frame2-second')
  assert.equal(f2s2, null, 'second 6x6 allocation in 8x8 atlas must overflow instead of overlapping frame2-first')
  assert.equal(atlas.overflowedThisFrame, true)
  assert.equal(atlas.overflowCount, 2)

  // Frame 3: multi-slot 64x64 atlas verifies zero pairwise overlap across frames and no stale key hit
  const atlas64 = createZeroCopyVectorAtlas(dev, mockGpu.env, 64)
  atlas64.beginFrame()
  for (let i = 0; i < 4; i++) {
    assert.ok(atlas64.allocate(30, 30, `old-${i}`))
  }
  atlas64.beginFrame()
  const active = []
  for (let i = 0; i < 4; i++) {
    const s = atlas64.allocate(30, 30, `new-${i}`)
    assert.ok(s)
    active.push(s)
  }
  assert.equal(atlas64.allocate(30, 30, 'old-0'), null, 'stale key from prior frame must not alias active slot')
  assert.equal(atlas64.allocate(30, 30, 'new-overflow'), null, '5th 30x30 in 64x64 must overflow')
  for (let i = 0; i < active.length; i++) {
    for (let j = i + 1; j < active.length; j++) {
      const a = active[i], b = active[j]
      const overlaps = a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h
      assert.equal(overlaps, false, `active slots ${i} and ${j} must not overlap`)
    }
  }
  atlas.destroy()
  atlas64.destroy()
})

test('F3: failed GPU pipeline recovery transaction is not reused and subsequent recovery creates a fresh retryable transaction', async () => {
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

  const p1 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  const p2 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const [c1, c2] = await Promise.all([p1, p2])
  assert.equal(c1.ok, true)
  assert.equal(c2.ok, true)
  const dev1 = c1.surface.gpu.device

  // Trigger device loss with autoRecover: false so we control recovery explicitly
  dev1.destroy()
  await flushMicrotasks(2)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.DeviceLost)

  // First recovery attempt on s1: device succeeds, but pipeline creation FAILS
  const rec1Promise = mgr.recoverSurfaceAsync(c1.handle)
  const epochAfterFirst = mgr.gpuEpoch
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().reject(new Error('transient pipeline compile failure'))
  const rec1 = await rec1Promise
  assert.equal(rec1.ok, false)
  assert.equal(rec1.code, -6)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)

  // Subsequent recovery on s2 (different surface) and s1 MUST create a NEW transaction and NOT reuse the failed tx
  const rec2Promise = mgr.recoverSurfaceAsync(c2.handle)
  const rec1RetryPromise = mgr.recoverSurfaceAsync(c1.surface.handle)
  assert.ok(mgr.gpuEpoch > epochAfterFirst, 'retry after failed recovery must advance epoch with a fresh transaction')
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const [rec2, rec1Retry] = await Promise.all([rec2Promise, rec1RetryPromise])

  assert.equal(rec2.ok, true, 's2 must recover on the new transaction')
  assert.equal(rec1Retry.ok, true, 's1 retry must join and recover on the new transaction')
  assert.equal(c1.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(c1.surface.gpu.device, c2.surface.gpu.device, 'both surfaces in the retry transaction must share one valid GPUDevice')
  assert.notEqual(c1.surface.gpu.device, dev1)
  mgr.dispose()
})

test('F4: 3-stop gradient stroke WebGPU instance leaves interior transparent and zeroes unused extra.z/w while matching Canvas2D stroke semantics', () => {
  assert.match(
    SDF_UBER_SHADER_WGSL,
    /if\s*\(\s*gt\s*!=\s*0\s*&&\s*stop_count\s*>\s*2u\s*\)/,
    'WGSL multi-stop branch must require gt != 0',
  )

  const tb = new TapeBuilder()
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [10, 10, 80, 60])
  tb.emit(OP_LINEAR_GRADIENT, [1, 10, 10, 90, 70]) // isStroke = 1
  tb.emit(OP_COLOR_STOP, [0.0, 1, 0, 0, 1])
  tb.emit(OP_COLOR_STOP, [0.5, 0, 1, 0, 1])
  tb.emit(OP_COLOR_STOP, [1.0, 0, 0, 1, 1])
  tb.emit(OP_STROKE_WIDTH, [4])
  tb.emit(OP_STROKE)
  const decoded = decodeRenderTape(tb.toUint8Array())
  assert.equal(decoded.ok, true)

  const built = buildSdfInstancesFromTape(decoded.ops, 100, 80, 1)
  assert.equal(built.instances.length, 1)
  const inst = built.instances[0]
  assert.deepEqual(inst.color0, [0, 0, 0, 0], 'stroke-only rect must have transparent fill color0')
  assert.equal(inst.params[3], 0, 'stroke-only rect fill gradType must be 0')
  assert.equal(inst.extra[2], 0, 'OP_STROKE must zero unused extra.z (gradStart)')
  assert.equal(inst.extra[3], 0, 'OP_STROKE must zero unused extra.w (gradCount)')
  assert.equal(built.gradientStops.length, 0, 'unused stroke stops must not be appended for fill gradient buffer')

  // Verify Canvas2D fallback skips OP_STROKE when strokeWidth <= 0 (matching WebGPU)
  const tbZero = new TapeBuilder()
  tbZero.emit(OP_BEGIN_PATH)
  tbZero.emit(OP_RECT, [10, 10, 80, 60])
  tbZero.emit(OP_STROKE_COLOR, [1, 0, 0, 1])
  tbZero.emit(OP_STROKE_WIDTH, [0])
  tbZero.emit(OP_STROKE)
  const zeroOps = decodeRenderTape(tbZero.toUint8Array()).ops
  assert.equal(buildSdfInstancesFromTape(zeroOps, 100, 80, 1).instances.length, 0)
  const swCanvas = createSoftwareCanvas2d(100, 80)
  const c2dRes = replayTapeCanvas2d(swCanvas.getContext('2d'), zeroOps, 100, 80, 1)
  assert.equal(c2dRes.drawOps, 0, 'Canvas2D OP_STROKE with strokeWidth <= 0 must not draw')
})

// ---------------------------------------------------------------------------
// Carbon Review Regressions (P1-1, P1-2, P2-1, P2-2)
// ---------------------------------------------------------------------------

test('P1-1: sequential multi-surface recovery with autoRecover:false reuses healthy GPUDevice and preserves device.lost notifications', async () => {
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

  const p1 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  const p2 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 120, logicalH: 80, dpr: 1 })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const [c1, c2] = await Promise.all([p1, p2])
  assert.equal(c1.ok, true)
  assert.equal(c2.ok, true)
  const dev1 = c1.surface.gpu.device
  assert.equal(c2.surface.gpu.device, dev1)

  // Lose dev1 with autoRecover: false -> both surfaces enter DeviceLost and release s.gpu
  dev1.destroy()
  await flushMicrotasks(2)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c1.surface.gpu, null)
  assert.equal(c2.surface.gpu, null)

  // Step 1: Recover s1 FIRST and let its transaction complete (clearing activeRecoveryTx)
  const rec1Promise = mgr.recoverSurfaceAsync(c1.handle)
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const rec1 = await rec1Promise
  assert.equal(rec1.ok, true)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.Active)
  const dev2 = c1.surface.gpu.device
  assert.notEqual(dev2, dev1)
  const epochAfterS1 = mgr.gpuEpoch

  // Step 2: Sequentially recover s2 AFTER s1's transaction finished
  // Must reuse dev2 without bumping epoch, retiring dev2, or creating a 3rd device
  const rec2 = await mgr.recoverSurfaceAsync(c2.handle)
  assert.equal(rec2.ok, true)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(mgr.gpuEpoch, epochAfterS1, 'sequential s2 recovery must reuse current epoch')
  assert.equal(ctrl.pendingDevices.length, 0, 'sequential s2 recovery must not request a 3rd GPUDevice')
  assert.equal(c2.surface.gpu.device, dev2, 'both surfaces must share the same recovered GPUDevice dev2')

  // Step 3: Destroying dev2 later MUST still notify both s1 and s2 (dev2 must NOT have been retired)
  dev2.destroy()
  await flushMicrotasks(2)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost, 's1 must receive device.lost on dev2')
  assert.equal(c2.surface.phase, SurfaceSlotPhase.DeviceLost, 's2 must receive device.lost on dev2')
  mgr.dispose()
})

test('P1-2: destroying one surface during shared recovery does not poison transaction for sibling or late-joining surfaces', async () => {
  resetSharedGpuDevice()
  const ctrl = createControllableWebGpuEnv()
  const mgr = createWebSurfaceManager({ env: ctrl.env, prewarm: false, autoRecover: false })

  const p1 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 80, dpr: 1 })
  const p2 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 80, dpr: 1 })
  const p3 = mgr.createSurfaceAsync({ canvas: makeMockWebGpuCanvas(), logicalW: 100, logicalH: 80, dpr: 1 })
  await flushMicrotasks(2)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)
  ctrl.pendingPipelines.shift().resolve()
  const [c1, c2, c3] = await Promise.all([p1, p2, p3])
  const dev1 = c1.surface.gpu.device

  dev1.destroy()
  await flushMicrotasks(2)
  assert.equal(c1.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c2.surface.phase, SurfaceSlotPhase.DeviceLost)
  assert.equal(c3.surface.phase, SurfaceSlotPhase.DeviceLost)

  // Start concurrent recovery on s1 and s2 (sharing tx1)
  const rec1Promise = mgr.recoverSurfaceAsync(c1.handle)
  const rec2Promise = mgr.recoverSurfaceAsync(c2.handle)
  const txEpoch = mgr.gpuEpoch
  await flushMicrotasks(2)

  // Destroy s1 mid-recovery while tx1.dp is still pending, then resolve tx1.dp
  assert.equal(mgr.destroySurface(c1.surface.handle), 0)
  ctrl.pendingDevices.shift().resolve()
  await flushMicrotasks(2)

  const rec1 = await rec1Promise
  assert.equal(rec1.ok, false)
  assert.equal(rec1.code, -4, 'destroyed surface recovery must return WEB_PAL_ERR_STALE_HANDLE')

  // Now s3 joins recovery while tx1.pr is still pending -> tx1 must NOT be marked failed
  const rec3Promise = mgr.recoverSurfaceAsync(c3.handle)
  assert.equal(mgr.gpuEpoch, txEpoch, 's3 must join healthy tx1 without bumping epoch')
  assert.equal(ctrl.pendingDevices.length, 0, 's3 joining healthy tx1 must not request another GPUDevice')

  ctrl.pendingPipelines.shift().resolve()
  const [rec2, rec3] = await Promise.all([rec2Promise, rec3Promise])
  assert.equal(rec2.ok, true, 'sibling s2 must recover cleanly')
  assert.equal(rec3.ok, true, 'late-joining s3 must recover cleanly')
  assert.equal(c2.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(c3.surface.phase, SurfaceSlotPhase.Active)
  assert.equal(c2.surface.gpu.device, c3.surface.gpu.device, 's2 and s3 must share the same recovered GPUDevice')
  assert.notEqual(c2.surface.gpu.device, dev1)
  mgr.dispose()
})

test('P2-1: vector atlas same-frame key hit skips redundant upload and different sizes with same key never overlap', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const dev = await mockGpu.env.navigator.gpu.requestAdapter().then(a => a.requestDevice())
  const atlas = createZeroCopyVectorAtlas(dev, mockGpu.env, 64)

  atlas.beginFrame()
  let drawCalls = 0
  const r1 = atlas.rasterizeAndUpload(20, 20, () => { drawCalls++ }, 'glyph-a')
  assert.equal(r1.ok, true)
  assert.equal(drawCalls, 1)
  assert.equal(atlas.uploadCount, 1)

  // Exact same key and size in same frame -> reuse uploaded slot without re-rasterizing or overwriting texture
  const r2 = atlas.rasterizeAndUpload(20, 20, () => { drawCalls++ }, 'glyph-a')
  assert.equal(r2.ok, true)
  assert.equal(r2.reused, true)
  assert.equal(r2.slot.x, r1.slot.x)
  assert.equal(r2.slot.y, r1.slot.y)
  assert.equal(drawCalls, 1, 'same-frame cached key hit must not re-invoke drawFn')
  assert.equal(atlas.uploadCount, 1, 'same-frame cached key hit must not re-upload/overwrite active slot')

  // Same key with DIFFERENT size (10x10 vs 20x20) -> MUST allocate a distinct non-overlapping slot
  const r3 = atlas.rasterizeAndUpload(10, 10, () => { drawCalls++ }, 'glyph-a')
  assert.equal(r3.ok, true)
  assert.equal(drawCalls, 2)
  assert.equal(atlas.uploadCount, 2)
  const overlaps =
    r1.slot.x < r3.slot.x + r3.slot.w && r3.slot.x < r1.slot.x + r1.slot.w &&
    r1.slot.y < r3.slot.y + r3.slot.h && r3.slot.y < r1.slot.y + r1.slot.h
  assert.equal(overlaps, false, 'different-sized allocation with same key must not overlap existing slot')
  atlas.destroy()
})

test('P2-2: emitComplexPathViaAtlas applies strokeGrad and fillGrad on rotated/complex paths with minimal-context fallback', async () => {
  resetSharedGpuDevice()
  const mockGpu = createMockWebGpuEnv()
  const dev = await mockGpu.env.navigator.gpu.requestAdapter().then(a => a.requestDevice())

  // Case A: Full 2D context with createLinearGradient / createRadialGradient
  const recordedStyles = []
  class GradientTrackingOffscreen {
    constructor(w, h) { this.width = w; this.height = h }
    getContext(kind) {
      if (kind !== '2d') return null
      const ctx = {
        fillStyle: null,
        strokeStyle: null,
        lineWidth: 1,
        setTransform() {},
        clearRect() {},
        save() {},
        restore() {},
        translate() {},
        scale() {},
        transform() {},
        beginPath() {},
        moveTo() {},
        lineTo() {},
        rect() {},
        closePath() {},
        createLinearGradient(x0, y0, x1, y1) {
          const stops = []
          return { kind: 'linear', x0, y0, x1, y1, stops, addColorStop(o, c) { stops.push({ o, c }) } }
        },
        createRadialGradient(x0, y0, r0, x1, y1, r1) {
          const stops = []
          return { kind: 'radial', x0, y0, r0, x1, y1, r1, stops, addColorStop(o, c) { stops.push({ o, c }) } }
        },
        stroke() { recordedStyles.push({ op: 'stroke', style: ctx.strokeStyle }) },
        fill() { recordedStyles.push({ op: 'fill', style: ctx.fillStyle }) },
      }
      return ctx
    }
  }
  const atlasFull = createZeroCopyVectorAtlas(dev, { ...mockGpu.env, OffscreenCanvas: GradientTrackingOffscreen }, 256)
  const tb = new TapeBuilder()
  tb.emit(OP_ROTATE, [0.3]) // Force complex path atlas branch even for OP_RECT
  tb.emit(OP_BEGIN_PATH)
  tb.emit(OP_RECT, [10, 10, 40, 30])
  tb.emit(OP_LINEAR_GRADIENT, [1, 10, 10, 50, 40]) // strokeGrad
  tb.emit(OP_COLOR_STOP, [0.0, 1, 0, 0, 1])
  tb.emit(OP_COLOR_STOP, [1.0, 0, 0, 1, 1])
  tb.emit(OP_STROKE_WIDTH, [3])
  tb.emit(OP_STROKE)
  tb.emit(OP_RADIAL_GRADIENT, [0, 30, 25, 2, 30, 25, 20]) // fillGrad
  tb.emit(OP_COLOR_STOP, [0.0, 0, 1, 0, 1])
  tb.emit(OP_COLOR_STOP, [1.0, 1, 1, 0, 1])
  tb.emit(OP_FILL)
  const ops = decodeRenderTape(tb.toUint8Array()).ops
  buildSdfInstancesFromTape(ops, 128, 128, 1, atlasFull)

  assert.equal(recordedStyles.length, 2)
  assert.equal(recordedStyles[0].op, 'stroke')
  assert.equal(recordedStyles[0].style.kind, 'linear', 'complex path stroke must use CanvasGradient for strokeGrad')
  assert.equal(recordedStyles[0].style.stops.length, 2)
  assert.equal(recordedStyles[1].op, 'fill')
  assert.equal(recordedStyles[1].style.kind, 'radial', 'complex path fill must use CanvasGradient for fillGrad')
  assert.equal(recordedStyles[1].style.stops.length, 2)
  atlasFull.destroy()

  // Case B: Minimal mock 2D context without createLinearGradient/createRadialGradient -> falls back to first stop color
  const fallbackStyles = []
  class MinimalOffscreen {
    constructor(w, h) { this.width = w; this.height = h }
    getContext(kind) {
      if (kind !== '2d') return null
      const ctx = {
        fillStyle: null,
        strokeStyle: null,
        lineWidth: 1,
        setTransform() {},
        clearRect() {},
        save() {},
        restore() {},
        translate() {},
        scale() {},
        transform() {},
        beginPath() {},
        rect() {},
        stroke() { fallbackStyles.push({ op: 'stroke', style: ctx.strokeStyle }) },
        fill() { fallbackStyles.push({ op: 'fill', style: ctx.fillStyle }) },
      }
      return ctx
    }
  }
  const atlasMin = createZeroCopyVectorAtlas(dev, { ...mockGpu.env, OffscreenCanvas: MinimalOffscreen }, 256)
  buildSdfInstancesFromTape(ops, 128, 128, 1, atlasMin)
  assert.equal(fallbackStyles.length, 2)
  assert.equal(fallbackStyles[0].style, 'rgba(255,0,0,1)', 'minimal ctx stroke fallback must use first stop color')
  assert.equal(fallbackStyles[1].style, 'rgba(0,255,0,1)', 'minimal ctx fill fallback must use first stop color')
  atlasMin.destroy()
})
