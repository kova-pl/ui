// /usr/bin/terser web/runtime/kova-ui-surface.src.mjs --module --compress --mangle -o web/runtime/kova-ui-surface.mjs
// Kova UI Web Self-Drawn Rendering Runtime (KOV-1614):
// WebGPU SDF Instanced Main Pipeline (<200-LOC WGSL Uber-Shader), OffscreenCanvas Zero-Copy
// Complex Vector Atlas (copyExternalImageToTexture), Canvas 2D Damage-Clip Fallback,
// MonoGrid O(1) 3-Band Ring-Scroll, ShaderView Shared GPUDevice Compositing & DeviceLost Recovery.

import {
  WEB_PAL_OK, WEB_PAL_PENDING, WEB_PAL_ERR_INVALID_ARG, WEB_PAL_ERR_OUT_OF_BOUNDS,
  WEB_PAL_ERR_STALE_HANDLE, WEB_PAL_ERR_UNSUPPORTED, WEB_PAL_ERR_DEVICE_LOST,
  WEB_PAL_ERR_EXCEEDS_LIMIT, MAX_RENDER_TAPE_OPS,
  createWasmMemoryBridge, validateLinearSlice, detectBrowserCapabilities,
} from './kova-ui-wasm-mem.mjs'
import {
  getSharedGpuDevice, prewarmSharedGpuDevice, resetSharedGpuDevice,
  onSharedGpuDeviceLost, getSharedGpuPreferredFormat, createCustomShaderLayer,
} from './kova-ui-shader.mjs'

export const OP_BEGIN_PATH = 0, OP_MOVE_TO = 1, OP_LINE_TO = 2, OP_QUAD_TO = 3, OP_CUBIC_TO = 4
export const OP_ARC_TO = 5, OP_ELLIPSE_TO = 6, OP_RECT = 7, OP_ROUNDED_RECT = 8, OP_CLOSE_PATH = 9
export const OP_SAVE = 10, OP_RESTORE = 11, OP_TRANSLATE = 12, OP_ROTATE = 13, OP_SCALE = 14
export const OP_TRANSFORM = 15, OP_FILL_COLOR = 16, OP_STROKE_COLOR = 17, OP_STROKE_WIDTH = 18
export const OP_LINEAR_GRADIENT = 19, OP_RADIAL_GRADIENT = 20, OP_COLOR_STOP = 21, OP_SHADOW = 22
export const OP_CLIP = 23, OP_FILL = 24, OP_STROKE = 25, OP_DRAW_TEXT = 26
export const OP_DRAW_PARAGRAPH_SPAN = 27, OP_DRAW_BITMAP = 28, OP_PUSH_LINEAR_MASK = 29, OP_POP_MASK = 30
export const TAPE_FLAG_COLOR_TOKEN = 0x10

export const SurfaceSlotPhase = Object.freeze({
  Created: 0, Mounted: 1, Active: 2, DeviceLost: 3, Destroyed: 4,
})
export const FramePresentStatus = Object.freeze({ Presented: 0, Dropped: 1 })
export const RenderBackendKind = Object.freeze({ Unavailable: 0, WebGpuSdfPrimary: 1, Canvas2dFallback: 2 })
export const SDF_INSTANCE_FLOATS = 32
export const SDF_INSTANCE_BYTES = SDF_INSTANCE_FLOATS * 4

// Single <200-line WGSL SDF Uber-Shader covering 95% UI primitives:
// kind 0: rounded rect + stroke + linear/radial gradient
// kind 1: analytical Gaussian rounded-rect shadow
// kind 2: glyph / image / zero-copy OffscreenCanvas vector atlas quad
// kind 3: MonoGrid 3-band ring-scroll cell (O(1) ring_origin_y wrapping)
export const SDF_UBER_SHADER_WGSL = `
struct Globals {
  viewport: vec2f, dpr: f32, ring_origin_y: f32,
  ring_band_y0: f32, ring_band_y1: f32, atlas_w: f32, atlas_h: f32,
};
struct Inst {
  rect: vec4f, clip: vec4f, color0: vec4f, color1: vec4f,
  params: vec4f, uv_rect: vec4f, grad_vec: vec4f, extra: vec4f,
};
struct VsOut {
  @builtin(position) pos: vec4f,
  @location(0) p_px: vec2f,
  @location(1) uv: vec2f,
  @location(2) @interpolate(flat) idx: u32,
};
@group(0) @binding(0) var<uniform> g: Globals;
@group(0) @binding(1) var<storage, read> insts: array<Inst>;
@group(0) @binding(2) var atlas_tex: texture_2d<f32>;
@group(0) @binding(3) var atlas_smp: sampler;

fn sd_rrect(p: vec2f, half_sz: vec2f, r: f32) -> f32 {
  let cr = min(r, min(half_sz.x, half_sz.y));
  let q = abs(p) - half_sz + vec2f(cr);
  return length(max(q, vec2f(0.0))) + min(max(q.x, q.y), 0.0) - cr;
}

fn erf_approx(x: f32) -> f32 {
  let s = sign(x);
  let a = abs(x);
  let t = 1.0 / (1.0 + 0.3275911 * a);
  let poly = (((1.061405429 * t - 1.453152027) * t + 1.421413741) * t - 0.284496736) * t + 0.254829592;
  return s * (1.0 - poly * t * exp(-a * a));
}

fn gauss_rrect_alpha(p: vec2f, half_sz: vec2f, r: f32, blur: f32) -> f32 {
  let sigma = max(blur * 0.5, 0.5);
  let d = sd_rrect(p, half_sz, r);
  return clamp(0.5 * (1.0 - erf_approx(d / (sigma * 1.41421356))), 0.0, 1.0);
}

fn eval_gradient(it: Inst, p: vec2f) -> vec4f {
  let gt = i32(it.params.w + 0.5);
  if (gt == 1) {
    let d = it.grad_vec.zw - it.grad_vec.xy;
    let denom = max(dot(d, d), 1e-6);
    let t = clamp(dot(p - it.grad_vec.xy, d) / denom, 0.0, 1.0);
    return mix(it.color0, it.color1, t);
  }
  if (gt == 2) {
    let dist = length(p - it.grad_vec.xy);
    let t = clamp((dist - it.grad_vec.z) / max(it.grad_vec.w - it.grad_vec.z, 1e-4), 0.0, 1.0);
    return mix(it.color0, it.color1, t);
  }
  return it.color0;
}

@vertex fn vs_main(@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32) -> VsOut {
  let it = insts[ii];
  var corners = array<vec2f, 6>(
    vec2f(0.0, 0.0), vec2f(1.0, 0.0), vec2f(0.0, 1.0),
    vec2f(1.0, 0.0), vec2f(1.0, 1.0), vec2f(0.0, 1.0)
  );
  let c = corners[vi];
  let kind = i32(it.params.z + 0.5);
  let pad = select(1.0, max(it.params.y * 2.5, 2.0), kind == 1);
  var origin = it.rect.xy;
  if (kind == 3 || it.extra.x > 0.5) {
    let band_h = max(g.ring_band_y1 - g.ring_band_y0, 1.0);
    if (origin.y >= g.ring_band_y0 && origin.y < g.ring_band_y1) {
      let rel = (origin.y - g.ring_band_y0 + g.ring_origin_y) % band_h;
      origin.y = g.ring_band_y0 + select(rel, rel + band_h, rel < 0.0);
    }
  }
  let p_px = origin - vec2f(pad) + c * (it.rect.zw + vec2f(pad * 2.0));
  let ndc = vec2f((p_px.x / g.viewport.x) * 2.0 - 1.0, 1.0 - (p_px.y / g.viewport.y) * 2.0);
  let uv = mix(it.uv_rect.xy, it.uv_rect.zw, c);
  return VsOut(vec4f(ndc, 0.0, 1.0), p_px, uv, ii);
}

@fragment fn fs_main(v: VsOut) -> @location(0) vec4f {
  let it = insts[v.idx];
  if (v.p_px.x < it.clip.x || v.p_px.y < it.clip.y ||
      v.p_px.x > it.clip.x + it.clip.z || v.p_px.y > it.clip.y + it.clip.w) {
    discard;
  }
  let kind = i32(it.params.z + 0.5);
  let half_sz = it.rect.zw * 0.5;
  let local = v.p_px - (it.rect.xy + half_sz);
  let opacity = clamp(it.extra.y, 0.0, 1.0);
  if (kind == 1) {
    let a = gauss_rrect_alpha(local, half_sz, it.params.x, it.params.y) * opacity;
    return it.color0 * a;
  }
  if (kind == 2) {
    let texel = textureSample(atlas_tex, atlas_smp, v.uv);
    return texel * it.color0 * opacity;
  }
  if (kind == 3) {
    let has_uv = (it.uv_rect.z > it.uv_rect.x) && (it.uv_rect.w > it.uv_rect.y);
    let bg = it.color1;
    if (has_uv) {
      let glyph = textureSample(atlas_tex, atlas_smp, v.uv);
      let fg = it.color0 * glyph.a;
      return (fg + bg * (1.0 - fg.a)) * opacity;
    }
    return bg * opacity;
  }
  let d = sd_rrect(local, half_sz, it.params.x);
  let fill_cov = smoothstep(0.5, -0.5, d);
  let fill_col = eval_gradient(it, v.p_px) * fill_cov;
  let sw = it.params.y;
  if (sw > 0.0) {
    let st_cov = smoothstep(0.5, -0.5, abs(d) - sw * 0.5);
    let st_col = it.color1 * st_cov;
    return (st_col + fill_col * (1.0 - st_col.a)) * opacity;
  }
  return fill_col * opacity;
}
`.trim()

const DAMAGE_CLEAR_WGSL = `
@vertex fn vs_clear(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
@fragment fn fs_clear() -> @location(0) vec4f {
  return vec4f(0.0);
}
`.trim()

const UTF8_DEC = new TextDecoder('utf-8')
const pipelineCache = new WeakMap()
const clearPipelineCache = new WeakMap()

function getOrCreateDamageClearPipeline(device, format) {
  if (!device || typeof device.createRenderPipeline !== 'function') return null
  let byFormat = clearPipelineCache.get(device)
  if (byFormat && byFormat.has(format)) return byFormat.get(format)
  const module = device.createShaderModule({ code: DAMAGE_CLEAR_WGSL })
  const layout = typeof device.createPipelineLayout === 'function'
    ? device.createPipelineLayout({ bindGroupLayouts: [] })
    : 'auto'
  const pipeline = device.createRenderPipeline({
    layout,
    vertex: { module, entryPoint: 'vs_clear' },
    fragment: { module, entryPoint: 'fs_clear', targets: [{ format }] },
    primitive: { topology: 'triangle-list' },
  })
  if (!byFormat) {
    byFormat = new Map()
    clearPipelineCache.set(device, byFormat)
  }
  byFormat.set(format, pipeline)
  return pipeline
}

function premultiplyRgba8(rgba, byteLen) {
  const out = new Uint8Array(byteLen)
  for (let i = 0; i < byteLen; i += 4) {
    const a = rgba[i + 3]
    if (a === 255) {
      out[i] = rgba[i]
      out[i + 1] = rgba[i + 1]
      out[i + 2] = rgba[i + 2]
      out[i + 3] = 255
    } else if (a === 0) {
      out[i] = 0
      out[i + 1] = 0
      out[i + 2] = 0
      out[i + 3] = 0
    } else {
      out[i] = Math.round((rgba[i] * a) / 255)
      out[i + 1] = Math.round((rgba[i + 1] * a) / 255)
      out[i + 2] = Math.round((rgba[i + 2] * a) / 255)
      out[i + 3] = a
    }
  }
  return out
}

export function snapPhysicalPx(logical, dpr = 1) {
  if (!Number.isFinite(logical) || logical <= 0 || !Number.isFinite(dpr) || dpr <= 0) return 0
  return Math.max(1, Math.round(logical * dpr))
}

export function premultiplySrgb(r, g, b, a) {
  const ca = Math.max(0, Math.min(1, a))
  return [
    Math.max(0, Math.min(1, r)) * ca,
    Math.max(0, Math.min(1, g)) * ca,
    Math.max(0, Math.min(1, b)) * ca,
    ca,
  ]
}

export function rgbaToCss(c) {
  const a = Math.max(0, Math.min(1, c[3]))
  const r = Math.round(Math.max(0, Math.min(1, c[0])) * 255)
  const g = Math.round(Math.max(0, Math.min(1, c[1])) * 255)
  const b = Math.round(Math.max(0, Math.min(1, c[2])) * 255)
  return `rgba(${r},${g},${b},${a})`
}

function packSurfaceHandle(generation, slotId) {
  return (BigInt(generation >>> 0) << 32n) | BigInt(slotId >>> 0)
}

function unpackSurfaceHandle(handle) {
  const h = typeof handle === 'bigint' ? handle : BigInt(handle ?? 0)
  return {
    generation: Number((h >> 32n) & 0xffffffffn),
    slotId: Number(h & 0xffffffffn),
  }
}

function mulAffine(p, q) {
  return [
    p[0] * q[0] + p[2] * q[1],
    p[1] * q[0] + p[3] * q[1],
    p[0] * q[2] + p[2] * q[3],
    p[1] * q[2] + p[3] * q[3],
    p[0] * q[4] + p[2] * q[5] + p[4],
    p[1] * q[4] + p[3] * q[5] + p[5],
  ]
}

function mapPt(m, x, y) {
  return [m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5]]
}

function isAxisAligned(m) {
  return Math.abs(m[1]) < 1e-5 && Math.abs(m[2]) < 1e-5 && m[0] > 0 && m[3] > 0
}

function intersectRect(a, b) {
  const x0 = Math.max(a.x, b.x), y0 = Math.max(a.y, b.y)
  const x1 = Math.min(a.x + a.w, b.x + b.w), y1 = Math.min(a.y + a.h, b.y + b.h)
  return { x: x0, y: y0, w: Math.max(0, x1 - x0), h: Math.max(0, y1 - y0) }
}

/**
 * Decode all 31 RenderTape opcodes from a fresh DataView over Wasm linear memory
 * (never caching Uint8Array/DataView across calls) or directly from a Uint8Array.
 */
export function decodeRenderTape(source, ptr = 0, len = 0, slots = null, colorPalette = null, maxOps = MAX_RENDER_TAPE_OPS) {
  let buf, off, byteLen
  if (source instanceof Uint8Array) {
    if (!Number.isInteger(ptr) || ptr < 0 || !Number.isInteger(len) || len < 0) {
      return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
    }
    if (ptr > source.byteLength) return { ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, ops: null }
    const maxLen = source.byteLength - ptr
    byteLen = len > 0 ? len : maxLen
    if (byteLen > maxLen) return { ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, ops: null }
    buf = source.buffer
    off = source.byteOffset + ptr
    if (off + byteLen > buf.byteLength) return { ok: false, code: WEB_PAL_ERR_OUT_OF_BOUNDS, ops: null }
  } else {
    const check = validateLinearSlice(source, ptr, len)
    if (!check.ok) return { ok: false, code: check.code, ops: null }
    buf = check.buffer
    off = check.offset
    byteLen = check.length
  }

  const dv = new DataView(buf, off, byteLen)
  const u8 = new Uint8Array(buf, off, byteLen)
  const ops = []
  let pos = 0

  const resolveArg = (wordU32, floatVal, isAnim) => {
    if (!isAnim) return floatVal
    if (!slots) return 0
    const idx = wordU32 - 1
    if (idx < 0 || idx >= slots.length) return NaN
    return slots[idx]
  }

  const resolveColorToken = (slotId) => {
    if (colorPalette && typeof colorPalette.get === 'function' && colorPalette.has(slotId)) {
      return colorPalette.get(slotId)
    }
    if (Array.isArray(colorPalette) && colorPalette[slotId]) return colorPalette[slotId]
    if (colorPalette && typeof colorPalette === 'object' && colorPalette[slotId]) return colorPalette[slotId]
    return [1, 1, 1, 1]
  }

  while (pos < byteLen) {
    if (ops.length >= maxOps) return { ok: false, code: WEB_PAL_ERR_EXCEEDS_LIMIT, ops: null }
    if (pos + 4 > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
    const hdr = dv.getUint32(pos, true)
    pos += 4
    const opcode = hdr & 0xff
    const argc = (hdr >>> 8) & 0xff
    const animMask = (hdr >>> 16) & 0xff
    const flags = (hdr >>> 24) & 0xff
    if (opcode > OP_POP_MASK || argc > 7 || pos + argc * 4 > byteLen) {
      return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
    }
    const words = new Uint32Array(argc)
    const args = new Float32Array(argc)
    for (let i = 0; i < argc; i++) {
      const w = dv.getUint32(pos, true)
      const f = dv.getFloat32(pos, true)
      pos += 4
      words[i] = w
      const isAnim = (animMask & (1 << i)) !== 0
      const resolved = resolveArg(w, f, isAnim)
      if (isAnim && Number.isNaN(resolved)) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      args[i] = resolved
    }

    const entry = { opcode, argc, animMask, flags, words, args }
    if ((flags & TAPE_FLAG_COLOR_TOKEN) !== 0) {
      if ((opcode === OP_FILL_COLOR || opcode === OP_STROKE_COLOR) && argc >= 1) {
        entry.color = resolveColorToken(words[0])
      } else if (opcode === OP_COLOR_STOP && argc >= 2) {
        entry.color = resolveColorToken(words[1])
      } else if (opcode === OP_SHADOW && argc >= 4) {
        entry.color = resolveColorToken(words[0])
      }
    }

    if (opcode === OP_DRAW_TEXT) {
      if (pos + 8 > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      const textLen = dv.getUint32(pos, true)
      const famLen = dv.getUint32(pos + 4, true)
      pos += 8
      if (pos + textLen + famLen > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      entry.text = UTF8_DEC.decode(u8.subarray(pos, pos + textLen))
      pos += textLen
      entry.family = famLen ? UTF8_DEC.decode(u8.subarray(pos, pos + famLen)) : 'sans-serif'
      pos += famLen
    } else if (opcode === OP_DRAW_PARAGRAPH_SPAN) {
      if (pos + 4 > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      const blen = dv.getUint32(pos, true)
      pos += 4
      if (pos + blen > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      const verbs = []
      const end = pos + blen
      while (pos < end) {
        const vb = u8[pos++]
        const nf = vb === 0 || vb === 1 ? 2 : vb === 2 ? 6 : vb === 3 ? 0 : -1
        if (nf < 0 || pos + nf * 4 > end) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
        const pts = nf ? new Float32Array(nf) : null
        for (let k = 0; k < nf; k++) {
          pts[k] = dv.getFloat32(pos, true)
          pos += 4
        }
        verbs.push({ vb, pts })
      }
      entry.outline = verbs
    } else if (opcode === OP_DRAW_BITMAP) {
      if (pos + 8 > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      const bw = dv.getUint32(pos, true)
      const bh = dv.getUint32(pos + 4, true)
      pos += 8
      const nb = bw * bh * 4
      if (pos + nb > byteLen) return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, ops: null }
      const pixels = new Uint8Array(nb)
      pixels.set(u8.subarray(pos, pos + nb))
      pos += nb
      entry.bitmap = { width: bw, height: bh, rgba: pixels }
    }
    ops.push(entry)
  }
  return { ok: true, code: WEB_PAL_OK, ops }
}

/**
 * Prewarm the WebGPU SDF Uber-Shader render pipeline asynchronously in parallel
 * with .wasm streaming download so first frame has zero compile hitch.
 */
export async function prewarmWebGpuSdfPipeline(env = globalThis, explicitDevice = null) {
  const device = explicitDevice ?? await prewarmSharedGpuDevice(env)
  if (!device) return null
  let cached = pipelineCache.get(device)
  if (cached) return cached
  const format = getSharedGpuPreferredFormat(env)
  let failed = false
  let promise
  promise = (async () => {
    try {
      const module = device.createShaderModule({ code: SDF_UBER_SHADER_WGSL })
      const GpuStage = env?.GPUShaderStage ?? globalThis.GPUShaderStage ?? { VERTEX: 1, FRAGMENT: 2 }
      const bindGroupLayout = device.createBindGroupLayout({
        entries: [
          { binding: 0, visibility: GpuStage.VERTEX | GpuStage.FRAGMENT, buffer: { type: 'uniform' } },
          { binding: 1, visibility: GpuStage.VERTEX | GpuStage.FRAGMENT, buffer: { type: 'read-only-storage' } },
          { binding: 2, visibility: GpuStage.FRAGMENT, texture: { sampleType: 'float' } },
          { binding: 3, visibility: GpuStage.FRAGMENT, sampler: { type: 'filtering' } },
        ],
      })
      const pipeline = await device.createRenderPipelineAsync({
        layout: device.createPipelineLayout({ bindGroupLayouts: [bindGroupLayout] }),
        vertex: { module, entryPoint: 'vs_main' },
        fragment: {
          module,
          entryPoint: 'fs_main',
          targets: [{
            format,
            blend: {
              color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
              alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
            },
          }],
        },
        primitive: { topology: 'triangle-list' },
      })
      const sampler = device.createSampler?.({ magFilter: 'linear', minFilter: 'linear' }) ?? {}
      return { device, format, module, bindGroupLayout, pipeline, sampler }
    } catch (err) {
      failed = true
      if (pipelineCache.get(device) === promise) pipelineCache.delete(device)
      throw err
    }
  })()
  if (!failed) pipelineCache.set(device, promise)
  return promise
}

/**
 * Zero-copy dynamic GPU texture atlas backed by OffscreenCanvas 2D +
 * device.queue.copyExternalImageToTexture (zero getImageData CPU readback).
 */
export function createZeroCopyVectorAtlas(device, env = globalThis, initialSize = 1024) {
  const maxDim = device?.limits?.maxTextureDimension2D ?? 4096
  const size = Math.min(initialSize, maxDim)
  const TexUsage = env?.GPUTextureUsage ?? globalThis.GPUTextureUsage ?? {
    COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16,
  }
  const texture = device.createTexture({
    size: { width: size, height: size, depthOrArrayLayers: 1 },
    format: 'rgba8unorm',
    usage: TexUsage.TEXTURE_BINDING | TexUsage.COPY_DST | TexUsage.RENDER_ATTACHMENT,
  })
  const view = texture.createView()
  let shelfX = 1, shelfY = 1, shelfH = 0
  let uploads = 0

  function reset() {
    shelfX = 1
    shelfY = 1
    shelfH = 0
  }

  function allocate(w, h) {
    const pw = Math.max(1, Math.min(size - 2, Math.ceil(w)))
    const ph = Math.max(1, Math.min(size - 2, Math.ceil(h)))
    if (shelfX + pw + 1 > size) {
      shelfX = 1
      shelfY += shelfH + 1
      shelfH = 0
    }
    if (shelfY + ph + 1 > size) reset()
    const x = shelfX, y = shelfY
    shelfX += pw + 1
    if (ph > shelfH) shelfH = ph
    return {
      x, y, w: pw, h: ph,
      uv: [x / size, y / size, (x + pw) / size, (y + ph) / size],
    }
  }

  function rasterizeAndUpload(w, h, drawFn) {
    const slot = allocate(w, h)
    const Offscreen = env?.OffscreenCanvas ?? globalThis.OffscreenCanvas
    if (typeof Offscreen !== 'function') return { ok: false, slot: null }
    const offscreen = new Offscreen(slot.w, slot.h)
    const ctx = offscreen.getContext('2d')
    if (!ctx) return { ok: false, slot: null }
    ctx.clearRect(0, 0, slot.w, slot.h)
    drawFn(ctx, slot.w, slot.h)
    device.queue.copyExternalImageToTexture(
      { source: offscreen },
      { texture, origin: { x: slot.x, y: slot.y }, premultipliedAlpha: true },
      { width: slot.w, height: slot.h }
    )
    uploads++
    return { ok: true, slot, offscreen }
  }

  function uploadRgba(rgba, w, h) {
    const expectedBytes = w * h * 4
    if (!rgba || w <= 0 || h <= 0 || rgba.byteLength < expectedBytes) {
      return { ok: false, slot: null }
    }
    const slot = allocate(w, h)
    if (typeof device.queue.writeTexture === 'function') {
      const premul = premultiplyRgba8(rgba, expectedBytes)
      device.queue.writeTexture(
        { texture, origin: { x: slot.x, y: slot.y } },
        premul,
        { bytesPerRow: w * 4, rowsPerImage: h },
        { width: Math.min(w, slot.w), height: Math.min(h, slot.h) }
      )
      uploads++
    }
    return { ok: true, slot }
  }

  return {
    size, texture, view, allocate, rasterizeAndUpload, uploadRgba, reset,
    get uploadCount() { return uploads },
    destroy() { texture.destroy?.() },
  }
}

function computePathBounds(cmds, m) {
  let x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity
  const add = (x, y) => {
    const [wx, wy] = mapPt(m, x, y)
    if (wx < x0) x0 = wx
    if (wy < y0) y0 = wy
    if (wx > x1) x1 = wx
    if (wy > y1) y1 = wy
  }
  for (const c of cmds) {
    if (c.op === OP_MOVE_TO || c.op === OP_LINE_TO) add(c.a[0], c.a[1])
    else if (c.op === OP_QUAD_TO) { add(c.a[0], c.a[1]); add(c.a[2], c.a[3]) }
    else if (c.op === OP_CUBIC_TO) { add(c.a[0], c.a[1]); add(c.a[2], c.a[3]); add(c.a[4], c.a[5]) }
    else if (c.op === OP_ARC_TO) {
      const r = Math.abs(c.a[4])
      add(c.a[0] - r, c.a[1] - r); add(c.a[0] + r, c.a[1] + r)
      add(c.a[2] - r, c.a[3] - r); add(c.a[2] + r, c.a[3] + r)
    } else if (c.op === OP_ELLIPSE_TO) {
      const r = Math.abs(c.a[0]) + Math.abs(c.a[1])
      add(c.a[5] - r, c.a[6] - r); add(c.a[5] + r, c.a[6] + r)
    } else if (c.op === OP_RECT || c.op === OP_ROUNDED_RECT) {
      add(c.a[0], c.a[1]); add(c.a[0] + c.a[2], c.a[1])
      add(c.a[0], c.a[1] + c.a[3]); add(c.a[0] + c.a[2], c.a[1] + c.a[3])
    }
  }
  if (!Number.isFinite(x0)) return null
  return { x: x0, y: y0, w: Math.max(0, x1 - x0), h: Math.max(0, y1 - y0) }
}

function replayPathCmdsOn2d(ctx, cmds) {
  ctx.beginPath()
  for (const c of cmds) {
    if (c.op === OP_MOVE_TO) ctx.moveTo(c.a[0], c.a[1])
    else if (c.op === OP_LINE_TO) ctx.lineTo(c.a[0], c.a[1])
    else if (c.op === OP_QUAD_TO) ctx.quadraticCurveTo(c.a[0], c.a[1], c.a[2], c.a[3])
    else if (c.op === OP_CUBIC_TO) ctx.bezierCurveTo(c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5])
    else if (c.op === OP_ARC_TO) ctx.arcTo(c.a[0], c.a[1], c.a[2], c.a[3], Math.max(0, c.a[4]))
    else if (c.op === OP_ELLIPSE_TO) {
      if (typeof ctx.ellipse === 'function') {
        ctx.ellipse(c.a[5], c.a[6], Math.max(0.1, Math.abs(c.a[0])), Math.max(0.1, Math.abs(c.a[1])), c.a[2], 0, Math.PI * 2, c.a[4] === 0)
      } else {
        ctx.lineTo(c.a[5], c.a[6])
      }
    } else if (c.op === OP_RECT) {
      ctx.rect(c.a[0], c.a[1], c.a[2], c.a[3])
    } else if (c.op === OP_ROUNDED_RECT) {
      const [x, y, w, h, rRaw] = c.a
      const r = Math.min(Math.max(0, rRaw), Math.abs(w) * 0.5, Math.abs(h) * 0.5)
      if (typeof ctx.roundRect === 'function') ctx.roundRect(x, y, w, h, r)
      else {
        ctx.moveTo(x + r, y); ctx.lineTo(x + w - r, y); ctx.arcTo(x + w, y, x + w, y + r, r)
        ctx.lineTo(x + w, y + h - r); ctx.arcTo(x + w, y + h, x + w - r, y + h, r)
        ctx.lineTo(x + r, y + h); ctx.arcTo(x, y + h, x, y + h - r, r)
        ctx.lineTo(x, y + r); ctx.arcTo(x, y, x + r, y, r); ctx.closePath()
      }
    } else if (c.op === OP_CLOSE_PATH) ctx.closePath()
  }
}

/**
 * Compile a decoded RenderTape into SDF instanced draw commands (95% fast path)
 * and OffscreenCanvas zero-copy atlas quads (5% complex vector path).
 */
export function buildSdfInstancesFromTape(ops, viewportW, viewportH, dpr, atlas = null) {
  const instances = []
  const fullClip = { x: 0, y: 0, w: viewportW, h: viewportH }
  const makeState = () => ({
    m: [1, 0, 0, 1, 0, 0],
    clip: { ...fullClip },
    fillColor: [0, 0, 0, 1],
    strokeColor: [0, 0, 0, 1],
    strokeWidth: 1,
    fillGrad: null,
    strokeGrad: null,
    shadow: null,
    maskOpacity: 1,
    hasComplexClip: false,
    complexClipCmds: null,
    complexClipRule: 'nonzero',
  })
  const cloneState = (s) => ({
    m: s.m.slice(),
    clip: { ...s.clip },
    fillColor: s.fillColor.slice(),
    strokeColor: s.strokeColor.slice(),
    strokeWidth: s.strokeWidth,
    fillGrad: s.fillGrad ? { ...s.fillGrad, stops: s.fillGrad.stops.slice() } : null,
    strokeGrad: s.strokeGrad ? { ...s.strokeGrad, stops: s.strokeGrad.stops.slice() } : null,
    shadow: s.shadow ? { ...s.shadow, color: s.shadow.color.slice() } : null,
    maskOpacity: s.maskOpacity,
    hasComplexClip: s.hasComplexClip,
    complexClipCmds: s.complexClipCmds,
    complexClipRule: s.complexClipRule,
  })

  let st = makeState()
  const stack = []
  let pathCmds = []
  let pathIsSimpleRect = null // { x, y, w, h, r }
  let pathIsComplex = false
  let lastGradTarget = 0
  let complexRasterCount = 0

  const pushInst = (rect, clip, color0, color1, params, uvRect, gradVec, extra) => {
    instances.push({ rect, clip, color0, color1, params, uvRect, gradVec, extra })
  }

  const mapRectPx = (x, y, w, h, r) => {
    const [x0, y0] = mapPt(st.m, x, y)
    const [x1, y1] = mapPt(st.m, x + w, y + h)
    const rx = Math.round(Math.min(x0, x1) * dpr)
    const ry = Math.round(Math.min(y0, y1) * dpr)
    const rw = Math.max(0, Math.round(Math.abs(x1 - x0) * dpr))
    const rh = Math.max(0, Math.round(Math.abs(y1 - y0) * dpr))
    const scale = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
    return { x: rx, y: ry, w: rw, h: rh, r: Math.max(0, r * scale * dpr) }
  }

  const clipPx = () => [
    Math.round(st.clip.x * dpr), Math.round(st.clip.y * dpr),
    Math.round(st.clip.w * dpr), Math.round(st.clip.h * dpr),
  ]

  const resolvePaint = (isStroke) => {
    const grad = isStroke ? st.strokeGrad : st.fillGrad
    const base = isStroke ? st.strokeColor : st.fillColor
    if (!grad || !grad.stops.length) {
      return { c0: premultiplySrgb(...base), c1: [0, 0, 0, 0], gradType: 0, gradVec: [0, 0, 0, 0] }
    }
    const s0 = grad.stops[0], s1 = grad.stops[grad.stops.length - 1]
    const c0 = premultiplySrgb(...s0.color)
    const c1 = premultiplySrgb(...s1.color)
    if (grad.type === 1) {
      const [gx0, gy0] = mapPt(st.m, grad.x0, grad.y0)
      const [gx1, gy1] = mapPt(st.m, grad.x1, grad.y1)
      return { c0, c1, gradType: 1, gradVec: [gx0 * dpr, gy0 * dpr, gx1 * dpr, gy1 * dpr] }
    }
    const [gx0, gy0] = mapPt(st.m, grad.x0, grad.y0)
    const sc = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
    return { c0, c1, gradType: 2, gradVec: [gx0 * dpr, gy0 * dpr, grad.r0 * sc * dpr, grad.r1 * sc * dpr] }
  }

  const emitComplexPathViaAtlas = (isStroke, rule) => {
    if (!atlas) return
    const bounds = computePathBounds(pathCmds, st.m)
    if (!bounds || bounds.w <= 0 || bounds.h <= 0) return
    const pad = isStroke ? Math.ceil(st.strokeWidth * 0.5 * dpr) + 2 : 2
    const px = Math.floor(bounds.x * dpr) - pad
    const py = Math.floor(bounds.y * dpr) - pad
    const pw = Math.max(1, Math.ceil(bounds.w * dpr) + pad * 2)
    const ph = Math.max(1, Math.ceil(bounds.h * dpr) + pad * 2)
    const cmdsCopy = pathCmds.slice()
    const mCopy = st.m.slice()
    const fillCss = rgbaToCss(st.fillColor)
    const strokeCss = rgbaToCss(st.strokeColor)
    const sw = st.strokeWidth
    const hasCClip = st.hasComplexClip
    const cClipCmds = st.complexClipCmds
    const cClipRule = st.complexClipRule
    const res = atlas.rasterizeAndUpload(pw, ph, (ctx) => {
      ctx.save()
      ctx.translate(-px, -py)
      ctx.scale(dpr, dpr)
      if (hasCClip && cClipCmds) {
        replayPathCmdsOn2d(ctx, cClipCmds)
        ctx.clip(cClipRule)
      }
      ctx.transform(mCopy[0], mCopy[1], mCopy[2], mCopy[3], mCopy[4], mCopy[5])
      replayPathCmdsOn2d(ctx, cmdsCopy)
      if (isStroke) {
        ctx.strokeStyle = strokeCss
        ctx.lineWidth = sw
        ctx.stroke()
      } else {
        ctx.fillStyle = fillCss
        ctx.fill(rule)
      }
      ctx.restore()
    })
    if (res.ok && res.slot) {
      complexRasterCount++
      pushInst(
        [px, py, pw, ph], clipPx(), [1, 1, 1, 1], [0, 0, 0, 0],
        [0, 0, 2, 0], res.slot.uv, [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
      )
    }
  }

  for (const op of ops) {
    const a = op.args
    switch (op.opcode) {
      case OP_BEGIN_PATH:
        pathCmds = []; pathIsSimpleRect = null; pathIsComplex = false
        break
      case OP_MOVE_TO:
      case OP_LINE_TO:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1]] })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_QUAD_TO:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3]] })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_CUBIC_TO:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4], a[5]] })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_ARC_TO:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4]] })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_ELLIPSE_TO:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4], a[5], a[6]] })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_RECT:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3]] })
        if (!pathIsComplex && pathCmds.length === 1) pathIsSimpleRect = { x: a[0], y: a[1], w: a[2], h: a[3], r: 0 }
        else { pathIsSimpleRect = null; pathIsComplex = true }
        break
      case OP_ROUNDED_RECT:
        pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4]] })
        if (!pathIsComplex && pathCmds.length === 1) pathIsSimpleRect = { x: a[0], y: a[1], w: a[2], h: a[3], r: a[4] }
        else { pathIsSimpleRect = null; pathIsComplex = true }
        break
      case OP_CLOSE_PATH:
        pathCmds.push({ op: OP_CLOSE_PATH, a: [] })
        break
      case OP_SAVE:
        stack.push(cloneState(st))
        break
      case OP_RESTORE:
        if (stack.length) st = stack.pop()
        break
      case OP_TRANSLATE:
        st.m = mulAffine(st.m, [1, 0, 0, 1, a[0], a[1]])
        break
      case OP_ROTATE: {
        const c = Math.cos(a[0]), s = Math.sin(a[0])
        st.m = mulAffine(st.m, [c, s, -s, c, 0, 0])
        break
      }
      case OP_SCALE:
        st.m = mulAffine(st.m, [a[0], 0, 0, a[1], 0, 0])
        break
      case OP_TRANSFORM:
        st.m = mulAffine(st.m, [a[0], a[1], a[2], a[3], a[4], a[5]])
        break
      case OP_FILL_COLOR:
        st.fillColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
        st.fillGrad = null
        break
      case OP_STROKE_COLOR:
        st.strokeColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
        st.strokeGrad = null
        break
      case OP_STROKE_WIDTH:
        st.strokeWidth = Math.max(0, a[0])
        break
      case OP_LINEAR_GRADIENT: {
        const isStroke = a[0] !== 0
        const g = { type: 1, x0: a[1], y0: a[2], x1: a[3], y1: a[4], stops: [] }
        if (isStroke) { st.strokeGrad = g; lastGradTarget = 2 }
        else { st.fillGrad = g; lastGradTarget = 1 }
        break
      }
      case OP_RADIAL_GRADIENT: {
        const isStroke = a[0] !== 0
        const g = { type: 2, x0: a[1], y0: a[2], r0: a[3], x1: a[4], y1: a[5], r1: a[6], stops: [] }
        if (isStroke) { st.strokeGrad = g; lastGradTarget = 2 }
        else { st.fillGrad = g; lastGradTarget = 1 }
        break
      }
      case OP_COLOR_STOP: {
        const col = op.color ? op.color.slice() : [a[1], a[2], a[3], a[4]]
        const target = lastGradTarget === 2 ? st.strokeGrad : lastGradTarget === 1 ? st.fillGrad : null
        if (target) target.stops.push({ offset: a[0], color: col })
        break
      }
      case OP_SHADOW: {
        const col = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
        const off = op.color ? 1 : 4
        st.shadow = col[3] > 0 ? { color: col, dx: a[off], dy: a[off + 1], blur: Math.max(0, a[off + 2]) } : null
        break
      }
      case OP_CLIP: {
        const isEvenOdd = (op.flags & 1) !== 0 || (op.argc >= 1 && a[0] !== 0)
        const b = computePathBounds(pathCmds, st.m)
        if (b) st.clip = intersectRect(st.clip, b)
        if (isEvenOdd || pathIsComplex) {
          st.hasComplexClip = true
          st.complexClipCmds = pathCmds.slice()
          st.complexClipRule = isEvenOdd ? 'evenodd' : 'nonzero'
        }
        break
      }
      case OP_FILL: {
        const isEvenOdd = (op.flags & 1) !== 0 || (op.argc >= 1 && a[0] !== 0)
        if (pathIsSimpleRect && isAxisAligned(st.m) && !isEvenOdd && !st.hasComplexClip) {
          const r = mapRectPx(pathIsSimpleRect.x, pathIsSimpleRect.y, pathIsSimpleRect.w, pathIsSimpleRect.h, pathIsSimpleRect.r)
          if (st.shadow) {
            const sc = premultiplySrgb(...st.shadow.color)
            pushInst(
              [r.x + Math.round(st.shadow.dx * dpr), r.y + Math.round(st.shadow.dy * dpr), r.w, r.h],
              clipPx(), sc, [0, 0, 0, 0], [r.r, st.shadow.blur * dpr, 1, 0],
              [0, 0, 0, 0], [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
            )
          }
          const p = resolvePaint(false)
          pushInst(
            [r.x, r.y, r.w, r.h], clipPx(), p.c0, p.c1,
            [r.r, 0, 0, p.gradType], [0, 0, 0, 0], p.gradVec, [0, st.maskOpacity, 0, 0]
          )
        } else {
          emitComplexPathViaAtlas(false, isEvenOdd ? 'evenodd' : 'nonzero')
        }
        break
      }
      case OP_STROKE: {
        if (st.strokeWidth <= 0) break
        if (pathIsSimpleRect && isAxisAligned(st.m) && !st.hasComplexClip) {
          const r = mapRectPx(pathIsSimpleRect.x, pathIsSimpleRect.y, pathIsSimpleRect.w, pathIsSimpleRect.h, pathIsSimpleRect.r)
          const p = resolvePaint(true)
          const sc = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
          pushInst(
            [r.x, r.y, r.w, r.h], clipPx(), [0, 0, 0, 0], p.c0,
            [r.r, st.strokeWidth * sc * dpr, 0, 0], [0, 0, 0, 0], [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
          )
        } else {
          emitComplexPathViaAtlas(true, 'nonzero')
        }
        break
      }
      case OP_DRAW_TEXT: {
        if (!op.text || !atlas) break
        const [wx, wy] = mapPt(st.m, a[0], a[1])
        const fontSizePx = Math.max(1, a[2] * dpr)
        const estW = Math.max(4, Math.ceil(op.text.length * fontSizePx * 0.75 + 8))
        const estH = Math.max(4, Math.ceil(fontSizePx * 1.6))
        const px = Math.round(wx * dpr)
        const py = Math.round((wy - a[2] * 1.1) * dpr)
        const fillCss = rgbaToCss(st.fillColor)
        const res = atlas.rasterizeAndUpload(estW, estH, (ctx) => {
          ctx.font = `${fontSizePx}px ${op.family || 'sans-serif'}`
          ctx.fillStyle = fillCss
          ctx.textBaseline = 'alphabetic'
          ctx.fillText(op.text, 0, fontSizePx * 1.1)
        })
        if (res.ok && res.slot) {
          pushInst(
            [px, py, estW, estH], clipPx(), [1, 1, 1, 1], [0, 0, 0, 0],
            [0, 0, 2, 0], res.slot.uv, [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
          )
        }
        break
      }
      case OP_DRAW_PARAGRAPH_SPAN: {
        if (!op.outline?.length || !atlas) break
        const ox = a[0], oy = a[1], colCss = rgbaToCss([a[2], a[3], a[4], a[5]])
        let x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity
        for (const v of op.outline) {
          if (!v.pts) continue
          for (let k = 0; k < v.pts.length; k += 2) {
            const [wx, wy] = mapPt(st.m, ox + v.pts[k], oy + v.pts[k + 1])
            if (wx < x0) x0 = wx; if (wy < y0) y0 = wy
            if (wx > x1) x1 = wx; if (wy > y1) y1 = wy
          }
        }
        if (!Number.isFinite(x0)) break
        const px = Math.floor(x0 * dpr) - 1, py = Math.floor(y0 * dpr) - 1
        const pw = Math.max(1, Math.ceil((x1 - x0) * dpr) + 2)
        const ph = Math.max(1, Math.ceil((y1 - y0) * dpr) + 2)
        const mCopy = st.m.slice()
        const res = atlas.rasterizeAndUpload(pw, ph, (ctx) => {
          ctx.save()
          ctx.translate(-px, -py)
          ctx.scale(dpr, dpr)
          ctx.transform(mCopy[0], mCopy[1], mCopy[2], mCopy[3], mCopy[4], mCopy[5])
          ctx.beginPath()
          for (const v of op.outline) {
            if (v.vb === 0) ctx.moveTo(ox + v.pts[0], oy + v.pts[1])
            else if (v.vb === 1) ctx.lineTo(ox + v.pts[0], oy + v.pts[1])
            else if (v.vb === 2) ctx.bezierCurveTo(ox + v.pts[0], oy + v.pts[1], ox + v.pts[2], oy + v.pts[3], ox + v.pts[4], oy + v.pts[5])
            else if (v.vb === 3) ctx.closePath()
          }
          ctx.fillStyle = colCss
          ctx.fill()
          ctx.restore()
        })
        if (res.ok && res.slot) {
          complexRasterCount++
          pushInst(
            [px, py, pw, ph], clipPx(), [1, 1, 1, 1], [0, 0, 0, 0],
            [0, 0, 2, 0], res.slot.uv, [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
          )
        }
        break
      }
      case OP_DRAW_BITMAP: {
        if (!op.bitmap || !atlas) break
        const { width: bw, height: bh, rgba } = op.bitmap
        if (!rgba || bw <= 0 || bh <= 0 || a[2] <= 0 || a[3] <= 0 || rgba.byteLength < bw * bh * 4) break
        const r = mapRectPx(a[0], a[1], a[2], a[3], 0)
        if (r.w <= 0 || r.h <= 0) break
        const res = atlas.uploadRgba(rgba, bw, bh)
        if (res.ok && res.slot) {
          pushInst(
            [r.x, r.y, r.w, r.h], clipPx(), [1, 1, 1, 1], [0, 0, 0, 0],
            [0, 0, 2, 0], res.slot.uv, [0, 0, 0, 0], [0, st.maskOpacity, 0, 0]
          )
        }
        break
      }
      case OP_PUSH_LINEAR_MASK:
        stack.push(cloneState(st))
        lastGradTarget = 3
        break
      case OP_POP_MASK:
        if (stack.length) st = stack.pop()
        break
    }
  }

  return { instances, complexRasterCount }
}

export function packInstancesToFloat32(instances) {
  const out = new Float32Array(instances.length * SDF_INSTANCE_FLOATS)
  for (let i = 0; i < instances.length; i++) {
    const it = instances[i], b = i * SDF_INSTANCE_FLOATS
    out.set(it.rect, b)
    out.set(it.clip, b + 4)
    out.set(it.color0, b + 8)
    out.set(it.color1, b + 12)
    out.set(it.params, b + 16)
    out.set(it.uvRect, b + 20)
    out.set(it.gradVec, b + 24)
    out.set(it.extra, b + 28)
  }
  return out
}

/**
 * Thin Canvas 2D damage-clip() replayer executing the exact same 31-opcode RenderTape.
 */
function drawBitmapOnCanvas2d(ctx, bitmap, dx, dy, dw, dh, env = globalThis) {
  const { width: bw, height: bh, rgba } = bitmap
  const expectedBytes = bw * bh * 4
  if (!rgba || bw <= 0 || bh <= 0 || dw <= 0 || dh <= 0 || rgba.byteLength < expectedBytes) return false
  if (typeof ctx.drawImage === 'function') {
    let tmp = null
    const Offscreen = env?.OffscreenCanvas ?? globalThis.OffscreenCanvas
    if (typeof Offscreen === 'function') {
      try { tmp = new Offscreen(bw, bh) } catch {}
    }
    if (!tmp) {
      const doc = env?.document ?? globalThis.document
      if (doc && typeof doc.createElement === 'function') {
        try {
          tmp = doc.createElement('canvas')
          tmp.width = bw
          tmp.height = bh
        } catch { tmp = null }
      }
    }
    const tmpCtx = tmp?.getContext?.('2d')
    if (tmpCtx && typeof tmpCtx.putImageData === 'function') {
      const bytes = new Uint8ClampedArray(rgba.buffer, rgba.byteOffset, expectedBytes)
      let imgData = null
      if (typeof tmpCtx.createImageData === 'function') {
        imgData = tmpCtx.createImageData(bw, bh)
        imgData.data.set(bytes)
      } else {
        const ImageDataCtor = env?.ImageData ?? globalThis.ImageData
        imgData = typeof ImageDataCtor === 'function'
          ? new ImageDataCtor(new Uint8ClampedArray(bytes), bw, bh)
          : { width: bw, height: bh, data: new Uint8ClampedArray(bytes) }
      }
      tmpCtx.putImageData(imgData, 0, 0)
      ctx.save()
      ctx.shadowColor = 'rgba(0,0,0,0)'
      ctx.shadowBlur = 0
      ctx.shadowOffsetX = 0
      ctx.shadowOffsetY = 0
      ctx.drawImage(tmp, dx, dy, dw, dh)
      ctx.restore()
      return true
    }
  }
  const sx = dw / bw
  const sy = dh / bh
  ctx.save()
  ctx.shadowColor = 'rgba(0,0,0,0)'
  ctx.shadowBlur = 0
  ctx.shadowOffsetX = 0
  ctx.shadowOffsetY = 0
  for (let py = 0; py < bh; py++) {
    const ry = dy + py * sy
    const rh = dy + (py + 1) * sy - ry
    for (let px = 0; px < bw; px++) {
      const i = (py * bw + px) * 4
      const a = rgba[i + 3]
      if (a === 0) continue
      const rx = dx + px * sx
      const rw = dx + (px + 1) * sx - rx
      ctx.fillStyle = `rgba(${rgba[i]},${rgba[i + 1]},${rgba[i + 2]},${a / 255})`
      if (typeof ctx.fillRect === 'function') {
        ctx.fillRect(rx, ry, rw, rh)
      } else {
        ctx.beginPath()
        ctx.rect(rx, ry, rw, rh)
        ctx.fill()
      }
    }
  }
  ctx.restore()
  return true
}

function mapRingRowYPx(yPx, bandY0, bandY1, ringOriginYPx) {
  const bandH = Math.max(bandY1 - bandY0, 1)
  if (yPx >= bandY0 && yPx < bandY1) {
    const rel = (yPx - bandY0 + ringOriginYPx) % bandH
    return bandY0 + (rel < 0 ? rel + bandH : rel)
  }
  return yPx
}

export function replayTapeCanvas2d(ctx, ops, widthPx, heightPx, dpr, damageRects = null, env = globalThis) {
  const damages = damageRects && damageRects.length
    ? damageRects
    : [{ x: 0, y: 0, w: widthPx, h: heightPx }]

  let drawOps = 0
  for (const d of damages) {
    const dx = Math.max(0, Math.floor(d.x))
    const dy = Math.max(0, Math.floor(d.y))
    const dw = Math.max(0, Math.min(widthPx - dx, Math.ceil(d.w)))
    const dh = Math.max(0, Math.min(heightPx - dy, Math.ceil(d.h)))
    if (dw <= 0 || dh <= 0) continue

    ctx.save()
    ctx.beginPath()
    ctx.rect(dx, dy, dw, dh)
    ctx.clip()
    ctx.clearRect(dx, dy, dw, dh)
    ctx.scale(dpr, dpr)

    const stateStack = []
    let st = { fillGrad: null, strokeGrad: null, fillColor: [0, 0, 0, 1], strokeColor: [0, 0, 0, 1] }
    let pathCmds = []
    let lastGradTarget = 0

    const applyGrad = (g) => {
      if (!g) return null
      const cg = g.type === 1
        ? ctx.createLinearGradient(g.x0, g.y0, g.x1, g.y1)
        : ctx.createRadialGradient(g.x0, g.y0, g.r0, g.x1, g.y1, g.r1)
      for (const s of g.stops) cg.addColorStop(Math.max(0, Math.min(1, s.offset)), rgbaToCss(s.color))
      return cg
    }

    for (const op of ops) {
      const a = op.args
      switch (op.opcode) {
        case OP_BEGIN_PATH: pathCmds = []; break
        case OP_MOVE_TO: case OP_LINE_TO: pathCmds.push({ op: op.opcode, a: [a[0], a[1]] }); break
        case OP_QUAD_TO: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3]] }); break
        case OP_CUBIC_TO: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4], a[5]] }); break
        case OP_ARC_TO: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4]] }); break
        case OP_ELLIPSE_TO: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4], a[5], a[6]] }); break
        case OP_RECT: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3]] }); break
        case OP_ROUNDED_RECT: pathCmds.push({ op: op.opcode, a: [a[0], a[1], a[2], a[3], a[4]] }); break
        case OP_CLOSE_PATH: pathCmds.push({ op: OP_CLOSE_PATH, a: [] }); break
        case OP_SAVE:
          ctx.save()
          stateStack.push({
            fillGrad: st.fillGrad ? { ...st.fillGrad, stops: st.fillGrad.stops.slice() } : null,
            strokeGrad: st.strokeGrad ? { ...st.strokeGrad, stops: st.strokeGrad.stops.slice() } : null,
            fillColor: st.fillColor.slice(),
            strokeColor: st.strokeColor.slice(),
          })
          break
        case OP_RESTORE:
          ctx.restore()
          if (stateStack.length) st = stateStack.pop()
          break
        case OP_TRANSLATE: ctx.translate(a[0], a[1]); break
        case OP_ROTATE: ctx.rotate(a[0]); break
        case OP_SCALE: ctx.scale(a[0], a[1]); break
        case OP_TRANSFORM: ctx.transform(a[0], a[1], a[2], a[3], a[4], a[5]); break
        case OP_FILL_COLOR:
          st.fillColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          st.fillGrad = null
          ctx.fillStyle = rgbaToCss(st.fillColor)
          break
        case OP_STROKE_COLOR:
          st.strokeColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          st.strokeGrad = null
          ctx.strokeStyle = rgbaToCss(st.strokeColor)
          break
        case OP_STROKE_WIDTH:
          ctx.lineWidth = Math.max(0, a[0])
          break
        case OP_LINEAR_GRADIENT: {
          const g = { type: 1, x0: a[1], y0: a[2], x1: a[3], y1: a[4], stops: [] }
          if (a[0] !== 0) { st.strokeGrad = g; lastGradTarget = 2 }
          else { st.fillGrad = g; lastGradTarget = 1 }
          break
        }
        case OP_RADIAL_GRADIENT: {
          const g = { type: 2, x0: a[1], y0: a[2], r0: a[3], x1: a[4], y1: a[5], r1: a[6], stops: [] }
          if (a[0] !== 0) { st.strokeGrad = g; lastGradTarget = 2 }
          else { st.fillGrad = g; lastGradTarget = 1 }
          break
        }
        case OP_COLOR_STOP: {
          const col = op.color ? op.color.slice() : [a[1], a[2], a[3], a[4]]
          const target = lastGradTarget === 2 ? st.strokeGrad : lastGradTarget === 1 ? st.fillGrad : null
          if (target) target.stops.push({ offset: a[0], color: col })
          break
        }
        case OP_SHADOW: {
          const col = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          const off = op.color ? 1 : 4
          ctx.shadowColor = rgbaToCss(col)
          ctx.shadowOffsetX = a[off] * dpr
          ctx.shadowOffsetY = a[off + 1] * dpr
          ctx.shadowBlur = Math.max(0, a[off + 2]) * dpr
          break
        }
        case OP_CLIP: {
          const rule = ((op.flags & 1) !== 0 || (op.argc >= 1 && a[0] !== 0)) ? 'evenodd' : 'nonzero'
          replayPathCmdsOn2d(ctx, pathCmds)
          ctx.clip(rule)
          break
        }
        case OP_FILL: {
          const rule = ((op.flags & 1) !== 0 || (op.argc >= 1 && a[0] !== 0)) ? 'evenodd' : 'nonzero'
          if (st.fillGrad) ctx.fillStyle = applyGrad(st.fillGrad)
          replayPathCmdsOn2d(ctx, pathCmds)
          ctx.fill(rule)
          drawOps++
          break
        }
        case OP_STROKE: {
          if (st.strokeGrad) ctx.strokeStyle = applyGrad(st.strokeGrad)
          replayPathCmdsOn2d(ctx, pathCmds)
          ctx.stroke()
          drawOps++
          break
        }
        case OP_DRAW_TEXT:
          if (op.text) {
            ctx.font = `${a[2]}px ${op.family || 'sans-serif'}`
            ctx.fillText(op.text, a[0], a[1])
            drawOps++
          }
          break
        case OP_DRAW_PARAGRAPH_SPAN:
          if (op.outline?.length) {
            ctx.save()
            ctx.fillStyle = rgbaToCss([a[2], a[3], a[4], a[5]])
            ctx.beginPath()
            for (const v of op.outline) {
              if (v.vb === 0) ctx.moveTo(a[0] + v.pts[0], a[1] + v.pts[1])
              else if (v.vb === 1) ctx.lineTo(a[0] + v.pts[0], a[1] + v.pts[1])
              else if (v.vb === 2) ctx.bezierCurveTo(a[0] + v.pts[0], a[1] + v.pts[1], a[0] + v.pts[2], a[1] + v.pts[3], a[0] + v.pts[4], a[1] + v.pts[5])
              else if (v.vb === 3) ctx.closePath()
            }
            ctx.fill()
            ctx.restore()
            drawOps++
          }
          break
        case OP_DRAW_BITMAP:
          if (op.bitmap && drawBitmapOnCanvas2d(ctx, op.bitmap, a[0], a[1], a[2], a[3], env)) {
            drawOps++
          }
          break
        case OP_PUSH_LINEAR_MASK:
          ctx.save(); lastGradTarget = 3
          break
        case OP_POP_MASK:
          ctx.restore()
          break
      }
    }
    ctx.restore()
  }
  return { drawOps, damageCount: damages.length }
}

/**
 * Full WebGPU SDF + OffscreenCanvas Atlas + Canvas2D Fallback + DeviceLost Recovery
 * Surface Manager & kova:web_pal Family A Host Implementation.
 */
export function createWebSurfaceManager(options = {}) {
  const env = options.env ?? globalThis
  const memory = options.memory ?? null
  const memBridge = memory ? createWasmMemoryBridge(memory) : null
  const canvasRegistry = options.canvases instanceof Map ? options.canvases : new Map()
  const surfaces = new Map()
  const images = new Map()
  let nextSlotId = 1
  let nextImageTicket = 1
  let sharedGpuReady = null
  let resolvedGpuPipe = null
  let gpuEpoch = 0
  let lastDevice = null
  let disposed = false

  function queryCapabilities() {
    return detectBrowserCapabilities(env)
  }

  async function initGpuBackend(forceFresh = false) {
    if (disposed) return null
    if (forceFresh) {
      gpuEpoch++
      resetSharedGpuDevice(lastDevice)
      sharedGpuReady = null
      resolvedGpuPipe = null
    }
    if (!env?.navigator?.gpu) return null
    if (!sharedGpuReady) {
      const epoch = gpuEpoch
      let pending
      pending = (async () => {
        const device = await getSharedGpuDevice(env)
        if (!device || disposed || epoch !== gpuEpoch) return null
        lastDevice = device
        const pipe = await prewarmWebGpuSdfPipeline(env, device)
        if (!pipe || disposed || epoch !== gpuEpoch) return null
        resolvedGpuPipe = pipe
        return pipe
      })().then(pipe => {
        if (!pipe && sharedGpuReady === pending) sharedGpuReady = null
        return pipe
      }, () => {
        if (sharedGpuReady === pending) sharedGpuReady = null
        return null
      })
      sharedGpuReady = pending
    }
    return sharedGpuReady
  }

  // Trigger pipeline prewarm asynchronously if requested
  if (options.prewarm !== false && env?.navigator?.gpu) {
    initGpuBackend(false)
  }

  const unsubLost = onSharedGpuDeviceLost((info, lostDev) => {
    if (disposed) return
    if (!lostDev || lastDevice === lostDev || resolvedGpuPipe?.device === lostDev) {
      gpuEpoch++
      sharedGpuReady = null
      resolvedGpuPipe = null
      if (!lostDev || lastDevice === lostDev) lastDevice = null
    }
    for (const s of Array.from(surfaces.values())) {
      if (s.phase === SurfaceSlotPhase.Destroyed) continue
      if (!lostDev || s.gpu?.device === lostDev) {
        s.phase = SurfaceSlotPhase.DeviceLost
        s.needsFullRepaint = true
        if (options.autoRecover !== false) {
          recoverSurfaceAsync(s.handle).catch(() => {})
        }
      }
    }
  })

  function lookupSurface(handle) {
    const { generation, slotId } = unpackSurfaceHandle(handle)
    const s = surfaces.get(slotId)
    if (!s || s.phase === SurfaceSlotPhase.Destroyed || s.generation !== generation) return null
    return s
  }

  function createBackingTexture(device, format, width, height) {
    if (typeof device?.createTexture !== 'function') return null
    const TexUsage = env?.GPUTextureUsage ?? globalThis.GPUTextureUsage ?? {
      COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16,
    }
    const w = Math.max(1, width)
    const h = Math.max(1, height)
    const texture = device.createTexture({
      size: { width: w, height: h, depthOrArrayLayers: 1 },
      format,
      usage: (TexUsage.RENDER_ATTACHMENT ?? 16) | (TexUsage.COPY_SRC ?? 1) | (TexUsage.COPY_DST ?? 2),
    })
    return { texture, view: texture.createView(), width: w, height: h }
  }

  function applyBackingSize(s, logicalW, logicalH, dpr) {
    const limit = s.gpu?.device?.limits?.maxTextureDimension2D ?? 8192
    const safeDpr = Math.max(0.25, Number(dpr) || 1)
    const pw = Math.min(limit, snapPhysicalPx(logicalW, safeDpr))
    const ph = Math.min(limit, snapPhysicalPx(logicalH, safeDpr))
    s.logicalW = logicalW
    s.logicalH = logicalH
    s.dpr = safeDpr
    s.pixelWidth = Math.max(1, pw)
    s.pixelHeight = Math.max(1, ph)
    if (s.canvas) {
      if (s.canvas.width !== s.pixelWidth) s.canvas.width = s.pixelWidth
      if (s.canvas.height !== s.pixelHeight) s.canvas.height = s.pixelHeight
    }
    if (s.gpu && (s.gpu.backingWidth !== s.pixelWidth || s.gpu.backingHeight !== s.pixelHeight)) {
      try { s.gpu.backingTexture?.destroy?.() } catch {}
      const backing = createBackingTexture(s.gpu.device, s.gpu.format, s.pixelWidth, s.pixelHeight)
      s.gpu.backingTexture = backing?.texture ?? null
      s.gpu.backingView = backing?.view ?? null
      s.gpu.backingWidth = backing?.width ?? 0
      s.gpu.backingHeight = backing?.height ?? 0
    }
    s.resizeEpoch++
    s.needsFullRepaint = true
  }

  function bindGpuResourcesToSurface(s, pipe) {
    const { device, format, bindGroupLayout, pipeline, sampler } = pipe
    const context = s.canvas?.getContext?.('webgpu')
    if (!context) return false
    let globalsBuffer = null
    let instanceBuffer = null
    let atlas = null
    let backing = null
    try {
      const TexUsage = env?.GPUTextureUsage ?? globalThis.GPUTextureUsage ?? {
        COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16,
      }
      context.configure({
        device, format, alphaMode: 'premultiplied',
        usage: (TexUsage.RENDER_ATTACHMENT ?? 16) | (TexUsage.COPY_DST ?? 2),
      })
      const BufUsage = env?.GPUBufferUsage ?? globalThis.GPUBufferUsage ?? {
        UNIFORM: 64, STORAGE: 128, COPY_DST: 8,
      }
      globalsBuffer = device.createBuffer({
        size: 32,
        usage: BufUsage.UNIFORM | BufUsage.COPY_DST,
      })
      const instanceCapacity = 1024
      instanceBuffer = device.createBuffer({
        size: instanceCapacity * SDF_INSTANCE_BYTES,
        usage: BufUsage.STORAGE | BufUsage.COPY_DST,
      })
      atlas = createZeroCopyVectorAtlas(device, env, options.atlasSize ?? 1024)
      const limit = device?.limits?.maxTextureDimension2D ?? 8192
      const safeDpr = Math.max(0.25, Number(s.dpr) || 1)
      const clampedW = Math.max(1, Math.min(limit, snapPhysicalPx(s.logicalW, safeDpr)))
      const clampedH = Math.max(1, Math.min(limit, snapPhysicalPx(s.logicalH, safeDpr)))
      backing = createBackingTexture(device, format, clampedW, clampedH)
      const clearPipeline = getOrCreateDamageClearPipeline(device, format)
      const bindGroup = device.createBindGroup({
        layout: bindGroupLayout,
        entries: [
          { binding: 0, resource: { buffer: globalsBuffer } },
          { binding: 1, resource: { buffer: instanceBuffer } },
          { binding: 2, resource: atlas.view },
          { binding: 3, resource: sampler },
        ],
      })
      s.gpu = {
        device, format, context, bindGroupLayout, pipeline, clearPipeline, sampler,
        globalsBuffer, instanceBuffer, instanceCapacity, atlas, bindGroup,
        backingTexture: backing?.texture ?? null,
        backingView: backing?.view ?? null,
        backingWidth: backing?.width ?? 0,
        backingHeight: backing?.height ?? 0,
      }
      s.ctx2d = null
      s.backend = RenderBackendKind.WebGpuSdfPrimary
      return true
    } catch {
      try { context.unconfigure?.() } catch {}
      try { globalsBuffer?.destroy?.() } catch {}
      try { instanceBuffer?.destroy?.() } catch {}
      try { atlas?.destroy?.() } catch {}
      try { backing?.texture?.destroy?.() } catch {}
      return false
    }
  }

  function bindCanvas2dToSurface(s) {
    const ctx2d = s.canvas?.getContext?.('2d') ?? null
    s.ctx2d = ctx2d
    s.gpu = null
    s.backend = ctx2d ? RenderBackendKind.Canvas2dFallback : RenderBackendKind.Unavailable
    return !!ctx2d
  }

  async function createSurfaceAsync({ canvas, canvasDomSlot = 0, logicalW, logicalH, dpr = 1, preferredBackend = 0 }) {
    if (disposed) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
    const el = canvas ?? canvasRegistry.get(canvasDomSlot)
    if (!el || logicalW <= 0 || logicalH <= 0 || dpr <= 0) {
      return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, handle: 0n }
    }
    const slotId = nextSlotId++
    const generation = 1
    const handle = packSurfaceHandle(generation, slotId)
    const s = {
      slotId, generation, handle, canvas: el,
      preferredBackend,
      phase: SurfaceSlotPhase.Created,
      backend: RenderBackendKind.Unavailable,
      logicalW, logicalH, dpr,
      pixelWidth: snapPhysicalPx(logicalW, dpr),
      pixelHeight: snapPhysicalPx(logicalH, dpr),
      resizeEpoch: 0,
      needsFullRepaint: true,
      gpu: null, ctx2d: null,
      customLayers: [],
      pendingOps: null,
      pendingDamage: null,
      pendingScrollBlit: null,
      lastOps: null,
      lastInstances: [],
      ringOriginYPx: 0,
      ringBandY0Px: 0,
      ringBandY1Px: 0,
      monoGridInstances: [],
      monoGridRowCache: new Map(),
      monoGridMeta: null,
      stats: { submissions: 0, drawCalls: 0, skippedStaticFrames: 0, recoveries: 0, complexAtlasUploads: 0 },
      resizeObserver: null,
    }

    let bound = false
    if (preferredBackend !== RenderBackendKind.Canvas2dFallback && env?.navigator?.gpu) {
      const pipe = await initGpuBackend(false)
      if (disposed) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
      if (pipe) bound = bindGpuResourcesToSurface(s, pipe)
    }
    if (!bound) {
      bound = bindCanvas2dToSurface(s)
    }
    if (!bound) {
      return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED, handle: 0n }
    }

    s.phase = SurfaceSlotPhase.Active
    applyBackingSize(s, logicalW, logicalH, dpr)

    if (typeof env?.ResizeObserver === 'function' && el && typeof el === 'object') {
      try {
        s.resizeObserver = new env.ResizeObserver((entries) => {
          for (const entry of entries) {
            if (entry.target !== el || s.phase === SurfaceSlotPhase.Destroyed) continue
            const cr = entry.contentRect
            if (cr && cr.width > 0 && cr.height > 0) {
              const curDpr = env?.window?.devicePixelRatio ?? env?.devicePixelRatio ?? s.dpr
              applyBackingSize(s, cr.width, cr.height, curDpr)
            }
          }
        })
        s.resizeObserver.observe(el)
      } catch {}
    }

    surfaces.set(slotId, s)
    return { ok: true, code: WEB_PAL_OK, handle, surface: s }
  }

  function releaseSurfaceGpu(s) {
    if (!s.gpu) return
    try { s.gpu.context?.unconfigure?.() } catch {}
    try { s.gpu.globalsBuffer?.destroy?.() } catch {}
    try { s.gpu.instanceBuffer?.destroy?.() } catch {}
    try { s.gpu.atlas?.destroy?.() } catch {}
    try { s.gpu.backingTexture?.destroy?.() } catch {}
    for (const layer of s.customLayers) {
      try { layer.gpuLayer?.destroy?.() } catch {}
      layer.gpuLayer = null
    }
    s.monoGridRowCache?.clear?.()
    s.monoGridMeta = null
    s.ringOriginYPx = 0
    s.ringBandY0Px = 0
    s.ringBandY1Px = 0
    s.gpu = null
  }

  function isSurfaceCurrent(s, targetGen) {
    return !disposed &&
      surfaces.get(s.slotId) === s &&
      s.phase !== SurfaceSlotPhase.Destroyed &&
      s.generation === targetGen
  }

  function destroyRebuiltLayers(layers) {
    for (const item of layers) {
      try { item.gpuLayer?.destroy?.() } catch {}
    }
  }

  async function completeSurfaceRecoveryAsync(s, targetGen) {
    let bound = false
    const canUseGpu = s.preferredBackend !== RenderBackendKind.Canvas2dFallback && !s.ctx2d && !!env?.navigator?.gpu
    if (canUseGpu) {
      gpuEpoch++
      const epoch = gpuEpoch
      resetSharedGpuDevice(lastDevice)
      sharedGpuReady = null
      resolvedGpuPipe = null
      let device = null
      try {
        device = await getSharedGpuDevice(env)
      } catch {
        device = null
      }
      if (!isSurfaceCurrent(s, targetGen)) {
        return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
      }
      if (device) {
        if (!disposed && epoch === gpuEpoch) lastDevice = device
        let pipe = null
        try {
          pipe = await prewarmWebGpuSdfPipeline(env, device)
        } catch {
          pipe = null
        }
        if (!isSurfaceCurrent(s, targetGen)) {
          return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
        }
        if (pipe) {
          if (!disposed && epoch === gpuEpoch) {
            resolvedGpuPipe = pipe
            sharedGpuReady = Promise.resolve(pipe)
          }
          const layerSnapshot = s.customLayers.slice()
          const rebuiltLayers = []
          for (const layer of layerSnapshot) {
            let gpuLayer = null
            try {
              gpuLayer = await createCustomShaderLayer(pipe.device, pipe.format, layer.source, layer.uniforms, env)
            } catch {
              destroyRebuiltLayers(rebuiltLayers)
              if (!isSurfaceCurrent(s, targetGen)) {
                return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
              }
              return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST, handle: 0n }
            }
            if (!isSurfaceCurrent(s, targetGen)) {
              try { gpuLayer?.destroy?.() } catch {}
              destroyRebuiltLayers(rebuiltLayers)
              return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
            }
            rebuiltLayers.push({ layer, gpuLayer })
          }
          bound = bindGpuResourcesToSurface(s, pipe)
          if (bound) {
            for (const item of rebuiltLayers) {
              if (s.customLayers.includes(item.layer)) item.layer.gpuLayer = item.gpuLayer
              else { try { item.gpuLayer?.destroy?.() } catch {} }
            }
          } else {
            destroyRebuiltLayers(rebuiltLayers)
          }
        }
      }
    }
    if (!isSurfaceCurrent(s, targetGen)) {
      return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
    }
    if (!bound) bound = bindCanvas2dToSurface(s)
    if (!bound) return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST, handle: 0n }

    applyBackingSize(s, s.logicalW, s.logicalH, s.dpr)
    s.phase = SurfaceSlotPhase.Active
    s.stats.recoveries++

    // Replay last retained tape with full damage within 1 frame (zero black screen)
    let recoveryReceipt = null
    if (s.lastOps) {
      s.pendingOps = s.lastOps
      s.pendingDamage = [{ x: 0, y: 0, w: s.pixelWidth, h: s.pixelHeight }]
      recoveryReceipt = presentFrame(s.handle, BigInt(s.resizeEpoch))
    }
    return { ok: true, code: WEB_PAL_OK, handle: s.handle, phase: s.phase, receipt: recoveryReceipt }
  }

  function beginSurfaceRecovery(handle) {
    if (disposed) return null
    const s = lookupSurface(handle)
    if (!s) return null
    s.phase = SurfaceSlotPhase.DeviceLost
    releaseSurfaceGpu(s)
    s.generation++
    const targetGen = s.generation
    const nextHandle = packSurfaceHandle(targetGen, s.slotId)
    s.handle = nextHandle
    s.needsFullRepaint = true
    const promise = completeSurfaceRecoveryAsync(s, targetGen)
    return { handle: nextHandle, promise }
  }

  function recoverSurfaceAsync(handle) {
    const tx = beginSurfaceRecovery(handle)
    if (!tx) return Promise.resolve({ ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n })
    return tx.promise
  }

  function submitDecodedTape(handle, frameId, ops, damageRects = null, scrollBlit = null) {
    const s = lookupSurface(handle)
    if (!s) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE }
    if (s.phase === SurfaceSlotPhase.DeviceLost) return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST }
    s.pendingOps = ops
    s.lastOps = ops
    s.pendingDamage = damageRects
    s.pendingScrollBlit = scrollBlit
    if (scrollBlit) {
      s.ringBandY0Px = scrollBlit.bandY0Px ?? s.ringBandY0Px
      s.ringBandY1Px = scrollBlit.bandY1Px ?? s.ringBandY1Px
      s.ringOriginYPx = scrollBlit.ringOriginYPx ?? s.ringOriginYPx
    }
    return { ok: true, code: WEB_PAL_OK, frameId }
  }

  /**
   * MonoGrid O(1) 3-band ring-scroll update: updates only newly exposed dirty rows
   * instead of redrawing the entire grid, and skips GPU submission when unchanged.
   */
  function submitMonoGrid(handle, frameId, batch, scroll = null) {
    const s = lookupSurface(handle)
    if (!s) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, receipt: null }
    if (s.phase === SurfaceSlotPhase.DeviceLost) return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST, receipt: null }
    const dirtyRows = batch.dirtyRows ?? []
    const deltaRows = scroll?.scrollDeltaRows ?? 0
    if (!batch.fullClear && !s.needsFullRepaint && dirtyRows.length === 0 && deltaRows === 0) {
      s.stats.skippedStaticFrames++
      return {
        ok: true,
        code: WEB_PAL_OK,
        receipt: {
          frameId, generation: s.generation, status: FramePresentStatus.Presented,
          backend: s.backend, drawCalls: 0, submissions: 0, updatedRows: 0, skippedStatic: true,
        },
      }
    }
    const totalRows = Math.max(0, Math.floor(batch.rows ?? 0))
    const logicalCellH = batch.cellHPx ?? 18
    const cellH = Math.max(1, Math.round(logicalCellH * s.dpr))
    const cellW = Math.max(1, Math.round((batch.cellWPx ?? 9) * s.dpr))
    const gridH = Math.max(cellH, totalRows * cellH)
    const hasScrollBandY0 = scroll?.bandY0Px != null
    const hasScrollBandY1 = scroll?.bandY1Px != null
    const bandY0Logical = hasScrollBandY0
      ? scroll.bandY0Px
      : (s.monoGridMeta ? s.monoGridMeta.bandY0Logical : 0)
    const bandY0 = Math.round(bandY0Logical * s.dpr)
    const explicitBandY1Logical = hasScrollBandY1
      ? scroll.bandY1Px
      : (scroll == null && s.monoGridMeta?.hasExplicitBandY1 ? s.monoGridMeta.bandY1Logical : null)
    let bandH
    if (explicitBandY1Logical != null) {
      const rawBandH = Math.round(explicitBandY1Logical * s.dpr) - bandY0
      const coversFullGrid = explicitBandY1Logical >= bandY0Logical + totalRows * logicalCellH - 1e-6
      const snappedRows = Math.max(1, Math.ceil(Math.max(cellH, rawBandH) / cellH))
      bandH = coversFullGrid
        ? Math.max(gridH, snappedRows * cellH)
        : Math.min(gridH, snappedRows * cellH)
    } else {
      bandH = gridH
    }
    const bandY1 = bandY0 + bandH
    const metaChanged = !s.monoGridMeta ||
      s.monoGridMeta.rows !== totalRows ||
      s.monoGridMeta.cols !== batch.cols ||
      s.monoGridMeta.cellH !== cellH ||
      s.monoGridMeta.cellW !== cellW ||
      s.monoGridMeta.bandY0 !== bandY0 ||
      s.monoGridMeta.bandY1 !== bandY1

    const fullRebuild = !!(batch.fullClear || s.needsFullRepaint || metaChanged)
    s.ringBandY0Px = bandY0
    s.ringBandY1Px = bandY1
    const baseOrigin = fullRebuild ? 0 : s.ringOriginYPx
    s.ringOriginYPx = ((baseOrigin + deltaRows * cellH) % bandH + bandH) % bandH

    const rowsToUpdate = fullRebuild
      ? Array.from({ length: totalRows }, (_, i) => i)
      : dirtyRows.filter(r => Number.isInteger(r) && r >= 0 && r < totalRows)

    if (fullRebuild) {
      s.monoGridRowCache.clear()
      s.monoGridMeta = {
        rows: totalRows, cols: batch.cols, cellH, cellW, bandY0, bandY1,
        bandY0Logical, hasExplicitBandY1: explicitBandY1Logical != null, bandY1Logical: explicitBandY1Logical,
      }
    }

    const clip = [0, 0, s.pixelWidth, s.pixelHeight]
    const updatedInstances = []
    for (const row of rowsToUpdate) {
      const yPx = bandY0 + row * cellH
      const bg = batch.rowBgColors?.[row] ?? batch.defaultBg ?? [0.08, 0.09, 0.12, 1]
      const fg = batch.rowFgColors?.[row] ?? [0.92, 0.94, 0.98, 1]
      const inst = {
        rect: [0, yPx, batch.cols * cellW, cellH],
        clip,
        color0: premultiplySrgb(...fg),
        color1: premultiplySrgb(...bg),
        params: [0, 0, 3, 0],
        uvRect: [0, 0, 0, 0],
        gradVec: [0, 0, 0, 0],
        extra: [1, 1, row, 0],
      }
      updatedInstances.push(inst)
      s.monoGridRowCache.set(row, inst)
    }

    const fullGridInstances = Array.from(s.monoGridRowCache.values())
    const scrolled = deltaRows !== 0
    const instancesToSubmit = (fullRebuild || scrolled) ? fullGridInstances : updatedInstances
    s.monoGridInstances = instancesToSubmit
    s.pendingOps = null
    if (fullRebuild) {
      s.pendingDamage = [{ x: 0, y: 0, w: s.pixelWidth, h: s.pixelHeight }]
    } else if (scrolled) {
      s.pendingDamage = [{ x: 0, y: bandY0, w: s.pixelWidth, h: bandH }]
    } else {
      s.pendingDamage = rowsToUpdate.map(r => ({
        x: 0,
        y: mapRingRowYPx(bandY0 + r * cellH, bandY0, bandY1, s.ringOriginYPx),
        w: s.pixelWidth,
        h: cellH,
      }))
    }
    const receipt = presentFrame(handle, frameId, instancesToSubmit, fullGridInstances)
    receipt.updatedRows = rowsToUpdate.length
    receipt.ringOriginYPx = s.ringOriginYPx
    return { ok: true, code: WEB_PAL_OK, receipt }
  }

  function ensureInstanceBufferCapacity(gpu, count) {
    if (count <= gpu.instanceCapacity) return
    const nextCap = Math.max(count, gpu.instanceCapacity * 2)
    const BufUsage = env?.GPUBufferUsage ?? globalThis.GPUBufferUsage ?? { STORAGE: 128, COPY_DST: 8 }
    gpu.instanceBuffer?.destroy?.()
    gpu.instanceBuffer = gpu.device.createBuffer({
      size: nextCap * SDF_INSTANCE_BYTES,
      usage: BufUsage.STORAGE | BufUsage.COPY_DST,
    })
    gpu.instanceCapacity = nextCap
    gpu.bindGroup = gpu.device.createBindGroup({
      layout: gpu.bindGroupLayout,
      entries: [
        { binding: 0, resource: { buffer: gpu.globalsBuffer } },
        { binding: 1, resource: { buffer: gpu.instanceBuffer } },
        { binding: 2, resource: gpu.atlas.view },
        { binding: 3, resource: gpu.sampler },
      ],
    })
  }

  function presentFrame(handle, frameId = 0n, explicitInstances = null, fallbackFullInstances = null) {
    const s = lookupSurface(handle)
    if (!s) {
      return {
        frameId, generation: 0, status: FramePresentStatus.Dropped,
        code: WEB_PAL_ERR_STALE_HANDLE, drawCalls: 0, submissions: 0, skippedStatic: false,
      }
    }
    if (s.phase === SurfaceSlotPhase.DeviceLost) {
      return {
        frameId, generation: s.generation, status: FramePresentStatus.Dropped,
        code: WEB_PAL_ERR_DEVICE_LOST, drawCalls: 0, submissions: 0, skippedStatic: false,
      }
    }

    const hasDamage = s.needsFullRepaint ||
      s.pendingDamage === null ||
      (Array.isArray(s.pendingDamage) && s.pendingDamage.length > 0) ||
      !!s.pendingScrollBlit

    // Static unchanged frame: 0 draw calls, 0 submissions
    if (!hasDamage && !explicitInstances?.length) {
      s.stats.skippedStaticFrames++
      return {
        frameId, generation: s.generation, status: FramePresentStatus.Presented,
        code: WEB_PAL_OK, backend: s.backend, drawCalls: 0, submissions: 0, skippedStatic: true,
      }
    }

    const fullViewportRect = { x: 0, y: 0, w: s.pixelWidth, h: s.pixelHeight }
    let damageRects = s.needsFullRepaint || !s.pendingDamage
      ? [fullViewportRect]
      : s.pendingDamage
    if (s.pendingScrollBlit && s.pendingScrollBlit.scrollDeltaPx) {
      const bandH = Math.max(0, s.ringBandY1Px - s.ringBandY0Px)
      damageRects = bandH > 0
        ? [{ x: 0, y: s.ringBandY0Px, w: s.pixelWidth, h: bandH }]
        : [fullViewportRect]
    }

    if (s.backend === RenderBackendKind.WebGpuSdfPrimary && s.gpu) {
      try {
        const gpu = s.gpu
        const encoder = gpu.device.createCommandEncoder()
        const currentTexture = gpu.context.getCurrentTexture()
        const canRetainBacking = !!(
          gpu.backingTexture &&
          gpu.backingView &&
          gpu.backingWidth === s.pixelWidth &&
          gpu.backingHeight === s.pixelHeight &&
          typeof encoder.copyTextureToTexture === 'function' &&
          currentTexture
        )

        let instances = canRetainBacking
          ? explicitInstances
          : (fallbackFullInstances ?? explicitInstances)
        if (!instances) {
          const built = buildSdfInstancesFromTape(s.pendingOps ?? [], s.logicalW, s.logicalH, s.dpr, gpu.atlas)
          instances = built.instances
          s.stats.complexAtlasUploads = gpu.atlas.uploadCount
        }
        s.lastInstances = instances
        const packed = packInstancesToFloat32(instances)
        if (instances.length > 0) {
          ensureInstanceBufferCapacity(gpu, instances.length)
          gpu.device.queue.writeBuffer(gpu.instanceBuffer, 0, packed)
        }
        const globals = new Float32Array([
          s.pixelWidth, s.pixelHeight, s.dpr, s.ringOriginYPx,
          s.ringBandY0Px, s.ringBandY1Px, gpu.atlas.size, gpu.atlas.size,
        ])
        gpu.device.queue.writeBuffer(gpu.globalsBuffer, 0, globals)

        const effectiveDamage = canRetainBacking ? damageRects : [fullViewportRect]
        const targetView = canRetainBacking ? gpu.backingView : currentTexture.createView()
        const loadOp = canRetainBacking ? (s.needsFullRepaint ? 'clear' : 'load') : 'clear'
        const pass = encoder.beginRenderPass({
          colorAttachments: [{
            view: targetView,
            clearValue: [0, 0, 0, 0],
            loadOp,
            storeOp: 'store',
          }],
        })

        let drawCalls = 0
        const needDamageClear = canRetainBacking && !s.needsFullRepaint
        const clearPipeline = needDamageClear
          ? (gpu.clearPipeline ?? (gpu.clearPipeline = getOrCreateDamageClearPipeline(gpu.device, gpu.format)))
          : null
        if (!clearPipeline && instances.length > 0) {
          pass.setPipeline(gpu.pipeline)
          pass.setBindGroup(0, gpu.bindGroup)
        }
        for (const d of effectiveDamage) {
          const sx = Math.max(0, Math.min(s.pixelWidth, Math.floor(d.x)))
          const sy = Math.max(0, Math.min(s.pixelHeight, Math.floor(d.y)))
          const sw = Math.max(0, Math.min(s.pixelWidth - sx, Math.ceil(d.w)))
          const sh = Math.max(0, Math.min(s.pixelHeight - sy, Math.ceil(d.h)))
          if (sw <= 0 || sh <= 0) continue
          if (clearPipeline) {
            pass.setScissorRect?.(sx, sy, sw, sh)
            pass.setPipeline(clearPipeline)
            pass.draw(3, 1, 0, 0)
            drawCalls++
            if (instances.length > 0) {
              pass.setPipeline(gpu.pipeline)
              pass.setBindGroup(0, gpu.bindGroup)
              pass.draw(6, instances.length, 0, 0)
              drawCalls++
            }
          } else if (instances.length > 0) {
            pass.setScissorRect?.(sx, sy, sw, sh)
            pass.draw(6, instances.length, 0, 0)
            drawCalls++
          }
        }
        const activeCustomLayers = s.customLayers.filter(layer => !!layer.gpuLayer)
        if (!canRetainBacking) {
          // Direct swapchain path: composite ShaderView in the same render pass
          for (const layer of activeCustomLayers) {
            const drew = layer.gpuLayer.renderIntoPass(
              pass, s.logicalW, s.logicalH, Number(frameId) * 0.016, s.dpr,
              layer.clipRect, s.pixelWidth, s.pixelHeight
            )
            if (drew !== false) drawCalls++
          }
        }
        pass.end()
        if (canRetainBacking) {
          encoder.copyTextureToTexture(
            { texture: gpu.backingTexture },
            { texture: currentTexture },
            { width: s.pixelWidth, height: s.pixelHeight, depthOrArrayLayers: 1 }
          )
          // Keep backingTexture pure UI/MonoGrid; composite customLayers onto currentTexture in same encoder
          if (activeCustomLayers.length > 0) {
            const compositePass = encoder.beginRenderPass({
              colorAttachments: [{
                view: currentTexture.createView(),
                clearValue: [0, 0, 0, 0],
                loadOp: 'load',
                storeOp: 'store',
              }],
            })
            for (const layer of activeCustomLayers) {
              const drew = layer.gpuLayer.renderIntoPass(
                compositePass, s.logicalW, s.logicalH, Number(frameId) * 0.016, s.dpr,
                layer.clipRect, s.pixelWidth, s.pixelHeight
              )
              if (drew !== false) drawCalls++
            }
            compositePass.end()
          }
        }
        gpu.device.queue.submit([encoder.finish()])
        s.stats.submissions++
        s.stats.drawCalls += drawCalls
        s.needsFullRepaint = false
        s.pendingScrollBlit = null
        return {
          frameId, generation: s.generation, status: FramePresentStatus.Presented,
          code: WEB_PAL_OK, backend: s.backend, drawCalls, submissions: 1,
          instanceCount: instances.length, skippedStatic: false,
        }
      } catch {
        s.phase = SurfaceSlotPhase.DeviceLost
        s.needsFullRepaint = true
        return {
          frameId, generation: s.generation, status: FramePresentStatus.Dropped,
          code: WEB_PAL_ERR_DEVICE_LOST, backend: s.backend, drawCalls: 0, submissions: 0, skippedStatic: false,
        }
      }
    }

    if (s.backend === RenderBackendKind.Canvas2dFallback && s.ctx2d) {
      const res = replayTapeCanvas2d(s.ctx2d, s.pendingOps ?? [], s.pixelWidth, s.pixelHeight, s.dpr, damageRects, env)
      s.stats.submissions++
      s.stats.drawCalls += res.drawOps
      s.needsFullRepaint = false
      s.pendingScrollBlit = null
      return {
        frameId, generation: s.generation, status: FramePresentStatus.Presented,
        code: WEB_PAL_OK, backend: s.backend, drawCalls: res.drawOps, submissions: 1, skippedStatic: false,
      }
    }

    return {
      frameId, generation: s.generation, status: FramePresentStatus.Dropped,
      code: WEB_PAL_ERR_UNSUPPORTED, backend: s.backend, drawCalls: 0, submissions: 0, skippedStatic: false,
    }
  }

  async function attachCustomShaderLayer(handle, { source, uniforms = '', clipRect = null }) {
    const s = lookupSurface(handle)
    if (!s || !s.gpu) return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED }
    const targetGen = s.generation
    const expectedDevice = s.gpu.device
    const gpuLayer = await createCustomShaderLayer(expectedDevice, s.gpu.format, source, uniforms, env)
    if (!isSurfaceCurrent(s, targetGen) || !s.gpu || s.gpu.device !== expectedDevice) {
      try { gpuLayer?.destroy?.() } catch {}
      return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE }
    }
    const entry = { source, uniforms, clipRect, gpuLayer }
    s.customLayers.push(entry)
    s.needsFullRepaint = true
    return { ok: true, code: WEB_PAL_OK, device: s.gpu.device, layer: entry }
  }

  function destroySurface(handle) {
    const s = lookupSurface(handle)
    if (!s) return WEB_PAL_ERR_STALE_HANDLE
    s.resizeObserver?.disconnect?.()
    releaseSurfaceGpu(s)
    s.phase = SurfaceSlotPhase.Destroyed
    s.generation++
    surfaces.delete(s.slotId)
    return WEB_PAL_OK
  }

  // Synchronous kova:web_pal Family A Wasm host import bindings
  const webPalImports = {
    web_pal_query_capabilities: () => queryCapabilities(),
    web_pal_surface_create: (canvasDomSlot, logicalW, logicalH, dpr, preferredBackend) => {
      if (disposed) return BigInt(WEB_PAL_ERR_STALE_HANDLE)
      const el = canvasRegistry.get(canvasDomSlot)
      if (!el || logicalW <= 0 || logicalH <= 0 || dpr <= 0) return BigInt(WEB_PAL_ERR_INVALID_ARG)
      const slotId = nextSlotId++
      const generation = 1
      const handle = packSurfaceHandle(generation, slotId)
      const s = {
        slotId, generation, handle, canvas: el,
        preferredBackend,
        phase: SurfaceSlotPhase.Created,
        backend: RenderBackendKind.Unavailable,
        logicalW, logicalH, dpr,
        pixelWidth: snapPhysicalPx(logicalW, dpr),
        pixelHeight: snapPhysicalPx(logicalH, dpr),
        resizeEpoch: 0, needsFullRepaint: true,
        gpu: null, ctx2d: null, customLayers: [],
        pendingOps: null, pendingDamage: null, pendingScrollBlit: null, lastOps: null, lastInstances: [],
        ringOriginYPx: 0, ringBandY0Px: 0, ringBandY1Px: 0, monoGridInstances: [], monoGridRowCache: new Map(), monoGridMeta: null,
        stats: { submissions: 0, drawCalls: 0, skippedStaticFrames: 0, recoveries: 0, complexAtlasUploads: 0 },
        resizeObserver: null,
      }
      let bound = false
      if (preferredBackend !== RenderBackendKind.Canvas2dFallback && resolvedGpuPipe) {
        bound = bindGpuResourcesToSurface(s, resolvedGpuPipe)
      }
      if (!bound) {
        bound = bindCanvas2dToSurface(s)
      }
      if (!bound) return BigInt(WEB_PAL_ERR_UNSUPPORTED)
      s.phase = SurfaceSlotPhase.Active
      applyBackingSize(s, logicalW, logicalH, dpr)
      surfaces.set(slotId, s)
      return handle
    },
    web_pal_surface_resize: (surfaceHandle, logicalW, logicalH, dpr) => {
      const s = lookupSurface(surfaceHandle)
      if (!s) return WEB_PAL_ERR_STALE_HANDLE
      if (logicalW <= 0 || logicalH <= 0 || dpr <= 0) return WEB_PAL_ERR_INVALID_ARG
      applyBackingSize(s, logicalW, logicalH, dpr)
      return WEB_PAL_OK
    },
    web_pal_surface_submit_tape: (
      surfaceHandle, frameId, tapePtr, tapeLen, slotsPtr, slotCount,
      damagePtr, damageCount, scrollBlitPtr, scrollBlitCount
    ) => {
      const s = lookupSurface(surfaceHandle)
      if (!s) return WEB_PAL_ERR_STALE_HANDLE
      if (s.phase === SurfaceSlotPhase.DeviceLost) return WEB_PAL_ERR_DEVICE_LOST
      if (!memBridge) return WEB_PAL_ERR_UNSUPPORTED
      let slots = null
      if (slotCount > 0) {
        const sr = memBridge.readF32ArrayCopy(slotsPtr, slotCount)
        if (!sr.ok) return sr.code
        slots = sr.values
      }
      const tr = decodeRenderTape(memory, tapePtr, tapeLen, slots)
      if (!tr.ok) return tr.code
      let damageRects = []
      if (damageCount > 0) {
        const dr = memBridge.readF32ArrayCopy(damagePtr, damageCount * 4)
        if (!dr.ok) return dr.code
        for (let i = 0; i < damageCount; i++) {
          damageRects.push({ x: dr.values[i * 4], y: dr.values[i * 4 + 1], w: dr.values[i * 4 + 2], h: dr.values[i * 4 + 3] })
        }
      }
      let scrollBlit = null
      if (scrollBlitCount > 0) {
        const sc = validateLinearSlice(memory, scrollBlitPtr, 24)
        if (!sc.ok) return sc.code
        const dv = new DataView(sc.buffer, sc.offset, 24)
        scrollBlit = {
          bandY0Px: dv.getUint32(0, true),
          bandY1Px: dv.getUint32(4, true),
          ringOriginYPx: dv.getUint32(8, true),
          scrollDeltaPx: dv.getInt32(12, true),
          viewportW: dv.getUint32(16, true),
          viewportH: dv.getUint32(20, true),
        }
      }
      return submitDecodedTape(surfaceHandle, frameId, tr.ops, damageRects, scrollBlit).code
    },
    web_pal_surface_present: (surfaceHandle, frameId) => presentFrame(surfaceHandle, frameId).code,
    web_pal_surface_recover_device: (surfaceHandle) => {
      const tx = beginSurfaceRecovery(surfaceHandle)
      if (!tx) return BigInt(WEB_PAL_ERR_STALE_HANDLE)
      tx.promise.catch(() => {})
      return tx.handle
    },
    web_pal_surface_destroy: (surfaceHandle) => destroySurface(surfaceHandle),
    web_pal_image_decode_async: (srcPtr, srcLen, isUrl) => {
      if (disposed) return WEB_PAL_ERR_STALE_HANDLE
      if (!memBridge) return WEB_PAL_ERR_UNSUPPORTED
      const r = memBridge.readBytesCopy(srcPtr, srcLen)
      if (!r.ok) return r.code
      const ticket = nextImageTicket++
      const rec = { status: WEB_PAL_PENDING, width: 0, height: 0, textureId: ticket, bitmap: null, destroyed: false }
      images.set(ticket, rec)
      if (typeof env?.createImageBitmap === 'function' && typeof env?.Blob === 'function' && !isUrl) {
        env.createImageBitmap(new env.Blob([r.bytes])).then(bmp => {
          if (disposed || rec.destroyed || images.get(ticket) !== rec) {
            try { bmp?.close?.() } catch {}
            return
          }
          rec.bitmap = bmp
          rec.width = bmp.width >>> 0
          rec.height = bmp.height >>> 0
          rec.status = WEB_PAL_OK
        }).catch(() => {
          if (disposed || rec.destroyed || images.get(ticket) !== rec) return
          rec.status = WEB_PAL_ERR_INVALID_ARG
        })
      } else {
        rec.status = WEB_PAL_OK
      }
      return ticket
    },
    web_pal_image_poll: (ticket, outMetaPtr, outMetaCap) => {
      const rec = images.get(ticket)
      if (!rec || rec.destroyed) return WEB_PAL_ERR_STALE_HANDLE
      if (rec.status !== WEB_PAL_OK) return rec.status
      if (outMetaCap < 12) return WEB_PAL_ERR_OUT_OF_BOUNDS
      const sc = validateLinearSlice(memory, outMetaPtr, 12)
      if (!sc.ok) return sc.code
      const dv = new DataView(sc.buffer, sc.offset, 12)
      dv.setUint32(0, rec.width, true)
      dv.setUint32(4, rec.height, true)
      dv.setUint32(8, rec.textureId, true)
      return WEB_PAL_OK
    },
    web_pal_image_destroy: (textureId) => {
      const rec = images.get(textureId)
      if (!rec) return WEB_PAL_ERR_STALE_HANDLE
      rec.destroyed = true
      try { rec.bitmap?.close?.() } catch {}
      rec.bitmap = null
      images.delete(textureId)
      return WEB_PAL_OK
    },
  }

  return {
    queryCapabilities,
    prewarm: () => initGpuBackend(false),
    createSurfaceAsync,
    resizeSurface: (handle, w, h, dpr) => webPalImports.web_pal_surface_resize(handle, w, h, dpr),
    submitDecodedTape,
    submitMonoGrid,
    presentFrame,
    recoverSurfaceAsync,
    attachCustomShaderLayer,
    destroySurface,
    getSurface: (handle) => lookupSurface(handle),
    webPalImports,
    dispose() {
      if (disposed) return
      disposed = true
      gpuEpoch++
      unsubLost()
      sharedGpuReady = null
      resolvedGpuPipe = null
      for (const s of Array.from(surfaces.values())) destroySurface(s.handle)
      for (const [ticket, rec] of Array.from(images.entries())) {
        rec.destroyed = true
        try { rec.bitmap?.close?.() } catch {}
        rec.bitmap = null
        images.delete(ticket)
      }
    },
  }
}
