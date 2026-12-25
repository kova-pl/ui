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
export const SDF_INSTANCE_FLOATS = 36
export const SDF_INSTANCE_BYTES = SDF_INSTANCE_FLOATS * 4
export const SDF_GRAD_STOP_FLOATS = 8
export const SDF_MAX_GRAD_STOPS = 16

/** Read an RGBA8 WebGPU texture through a mapped staging GPUBuffer. */
export async function readbackWebGpuTextureRgba(device, texture, width, height) {
  if (!device?.createBuffer || !texture || !Number.isInteger(width) || !Number.isInteger(height) || width <= 0 || height <= 0) return null
  const bytesPerRow = (width * 4 + 255) & ~255
  const size = bytesPerRow * height
  const usage = globalThis.GPUBufferUsage ?? { COPY_DST: 8, MAP_READ: 1 }
  const mapMode = globalThis.GPUMapMode?.READ ?? 1
  const buffer = device.createBuffer({ size, usage: usage.COPY_DST | usage.MAP_READ })
  try {
    const encoder = device.createCommandEncoder?.()
    if (!encoder?.copyTextureToBuffer || !device.queue?.submit || !buffer.mapAsync) return null
    encoder.copyTextureToBuffer(
      { texture },
      { buffer, bytesPerRow, rowsPerImage: height },
      { width, height, depthOrArrayLayers: 1 },
    )
    device.queue.submit([encoder.finish()])
    await buffer.mapAsync(mapMode)
    const mapped = new Uint8Array(buffer.getMappedRange())
    const rgba = new Uint8Array(width * height * 4)
    for (let y = 0; y < height; y++) {
      rgba.set(mapped.subarray(y * bytesPerRow, y * bytesPerRow + width * 4), y * width * 4)
    }
    buffer.unmap?.()
    return rgba
  } finally {
    buffer.destroy?.()
  }
}

// Single <200-line WGSL SDF Uber-Shader covering 95% UI primitives:
// kind 0: rounded rect + stroke + linear/radial gradient
// kind 1: analytical Gaussian rounded-rect shadow
// kind 2: glyph / image / zero-copy OffscreenCanvas vector atlas quad
// kind 3: MonoGrid 3-band ring-scroll cell (O(1) ring_origin_y wrapping)
export const SDF_UBER_SHADER_WGSL = `struct Globals{
viewport:vec2f,dpr:f32,ring_origin_y:f32,
ring_band_y0:f32,ring_band_y1:f32,atlas_w:f32,atlas_h:f32,
};
struct Inst{
rect:vec4f,clip:vec4f,color0:vec4f,color1:vec4f,
params:vec4f,uv_rect:vec4f,grad_vec:vec4f,extra:vec4f,
radii:vec4f,
};
struct GradStop{
color:vec4f,offset:f32,_pad0:f32,_pad1:f32,_pad2:f32,
};
struct VsOut{
@builtin(position) pos:vec4f,
@location(0) p_px:vec2f,
@location(1) uv:vec2f,
@location(2) @interpolate(flat) idx:u32,
};
@group(0)@binding(0)var<uniform> g:Globals;
@group(0)@binding(1)var<storage,read> insts:array<Inst>;
@group(0)@binding(2)var atlas_tex:texture_2d<f32>;
@group(0)@binding(3)var atlas_smp:sampler;
@group(0)@binding(4)var<storage,read> grad_stops:array<GradStop>;
fn sdr4(p:vec2f,hs:vec2f,radii:vec4f) -> f32{
let right=p.x>0.0;
let bottom=p.y>0.0;
let left_r=select(radii.x,radii.w,bottom);
let right_r=select(radii.y,radii.z,bottom);
let cr=min(select(left_r,right_r,right),min(hs.x,hs.y));
let q=abs(p)-hs+vec2f(cr);
return length(max(q,vec2f(0.0)))+min(max(q.x,q.y),0.0)-cr;
}
fn erfa(x:f32) -> f32{
let s=sign(x);
let a=abs(x);
let t=1.0/(1.0+0.3275911*a);
let py=(((1.061405429*t-1.453152027)*t+1.421413741)*t-0.284496736)*t+0.254829592;
return s*(1.0-py*t*exp(-a*a));
}
fn gra(p:vec2f,hs:vec2f,radii:vec4f,blur:f32) -> f32{
let sg=max(blur*0.5,0.5);
let d=sdr4(p,hs,radii);
return clamp(0.5*(1.0-erfa(d/(sg*1.41421356))),0.0,1.0);
}
fn eg(it:Inst,p:vec2f) -> vec4f{
let gt=i32(it.params.w+0.5);
let stop_count=u32(clamp(it.extra.w,0.0,16.0));
if (gt!=0&&stop_count>2u){
let start=u32(max(it.extra.z,0.0));
var t=0.0;
if (gt==1){
let d=it.grad_vec.zw-it.grad_vec.xy;
let dn=max(dot(d,d),1e-6);
t=clamp(dot(p-it.grad_vec.xy,d)/dn,0.0,1.0);
}else if (gt==2){
let dist=length(p-it.grad_vec.xy);
t=clamp((dist-it.grad_vec.z)/max(it.grad_vec.w-it.grad_vec.z,1e-4),0.0,1.0);
}
var result=grad_stops[start].color;
for(var i=1u;i<16u;i++){
if(i>=stop_count){break;}
let next=grad_stops[start+i];
let prev=grad_stops[start+i-1u];
if(t<=next.offset){
let span=max(next.offset-prev.offset,1e-6);
result=mix(prev.color,next.color,clamp((t-prev.offset)/span,0.0,1.0));
break;
}
result=next.color;
}
return result;
}
if (gt==1){
let d=it.grad_vec.zw-it.grad_vec.xy;
let dn=max(dot(d,d),1e-6);
let t=clamp(dot(p-it.grad_vec.xy,d)/dn,0.0,1.0);
return mix(it.color0,it.color1,t);
}
if (gt==2){
let dist=length(p-it.grad_vec.xy);
let t=clamp((dist-it.grad_vec.z)/max(it.grad_vec.w-it.grad_vec.z,1e-4),0.0,1.0);
return mix(it.color0,it.color1,t);
}
return it.color0;
}
@vertex fn vs_main(@builtin(vertex_index)vi:u32,@builtin(instance_index)ii:u32) -> VsOut{
let it=insts[ii];
var cn=array<vec2f,6>(
vec2f(0.0,0.0),vec2f(1.0,0.0),vec2f(0.0,1.0),
vec2f(1.0,0.0),vec2f(1.0,1.0),vec2f(0.0,1.0)
);
let c=cn[vi];
let kind=i32(it.params.z+0.5);
let pad=select(1.0,max(it.params.y*2.5,2.0),kind==1);
var og=it.rect.xy;
if (kind==3||it.extra.x>0.5){
let bh=max(g.ring_band_y1-g.ring_band_y0,1.0);
if (og.y>=g.ring_band_y0&&og.y<g.ring_band_y1){
let rel=(og.y-g.ring_band_y0+g.ring_origin_y)% bh;
og.y=g.ring_band_y0+select(rel,rel+bh,rel<0.0);
}
}
let p_px=og-vec2f(pad)+c*(it.rect.zw+vec2f(pad*2.0));
let ndc=vec2f((p_px.x/g.viewport.x)*2.0-1.0,1.0-(p_px.y/g.viewport.y)*2.0);
let uv=mix(it.uv_rect.xy,it.uv_rect.zw,c);
return VsOut(vec4f(ndc,0.0,1.0),p_px,uv,ii);
}
@fragment fn fs_main(v:VsOut) -> @location(0) vec4f{
let it=insts[v.idx];
if (v.p_px.x<it.clip.x||v.p_px.y<it.clip.y||
v.p_px.x>it.clip.x+it.clip.z||v.p_px.y>it.clip.y+it.clip.w){
discard;
}
let kind=i32(it.params.z+0.5);
let hs=it.rect.zw*0.5;
let lc=v.p_px-(it.rect.xy+hs);
let op=clamp(it.extra.y,0.0,1.0);
if (kind==1){
let a=gra(lc,hs,it.radii,it.params.y)*op;
return it.color0*a;
}
if (kind==2){
let tx=textureSample(atlas_tex,atlas_smp,v.uv);
return tx*it.color0*op;
}
if (kind==3){
let hu=(it.uv_rect.z>it.uv_rect.x)&&(it.uv_rect.w>it.uv_rect.y);
let bg=it.color1;
if (hu){
let gl=textureSample(atlas_tex,atlas_smp,v.uv);
let fg=it.color0*gl.a;
return (fg+bg*(1.0-fg.a))*op;
}
return bg*op;
}
let d=sdr4(lc,hs,it.radii);
let fc=smoothstep(0.5,-0.5,d);
let fl=eg(it,v.p_px)*fc;
let sw=it.params.y;
if (sw>0.0){
let sc=smoothstep(0.5,-0.5,abs(d)-sw*0.5);
let sl=it.color1*sc;
return (sl+fl*(1.0-sl.a))*op;
}
return fl*op;
}`.trim()

const DAMAGE_CLEAR_WGSL = `@vertex fn vs_clear(@builtin(vertex_index)i:u32)->@builtin(position)vec4f{
let uv=vec2f(f32((i<<1u)&2u),f32(i&2u));
return vec4f(uv*vec2f(2.0,-2.0)+vec2f(-1.0,1.0),0.0,1.0);
}
@fragment fn fs_clear() -> @location(0) vec4f{
return vec4f(0.0);
}`.trim()

const MASK_COMPOSITE_WGSL = `struct MaskParams{
viewport:vec2f,_p0:vec2f,
p0:vec2f,p1:vec2f,
clip:vec4f,
lut:array<vec4f,64>,
};
@group(0)@binding(0)var<uniform> m:MaskParams;
@group(0)@binding(1)var src_tex:texture_2d<f32>;
@group(0)@binding(2)var src_smp:sampler;
@vertex fn vs_mask(@builtin(vertex_index)i:u32)->@builtin(position)vec4f{
let uv=vec2f(f32((i<<1u)&2u),f32(i&2u));
return vec4f(uv*vec2f(2.0,-2.0)+vec2f(-1.0,1.0),0.0,1.0);
}
@fragment fn fs_mask(@builtin(position)pos:vec4f)->@location(0)vec4f{
if(pos.x<m.clip.x||pos.y<m.clip.y||pos.x>m.clip.x+m.clip.z||pos.y>m.clip.y+m.clip.w){discard;}
let uv=pos.xy/max(m.viewport,vec2f(1.0));
let src=textureSample(src_tex,src_smp,uv);
let d=m.p1-m.p0;
let dn=max(dot(d,d),1e-6);
let t=clamp(dot(pos.xy-m.p0,d)/dn,0.0,1.0);
let fi=t*255.0;
let i0=u32(floor(fi));
let i1=min(i0+1u,255u);
let a0=m.lut[i0>>2u][i0&3u];
let a1=m.lut[i1>>2u][i1&3u];
return src*mix(a0,a1,fi-f32(i0));
}`.trim()

const UTF8_DEC = new TextDecoder('utf-8', { fatal: true })
const fin = Number.isFinite
const isNonNegInt = v => Number.isInteger(v) && v >= 0
const safeDestroy = x => { try { x?.destroy?.() } catch {} }
const safeClose = x => { try { x?.close?.() } catch {} }
const clamp01 = v => Math.max(0, Math.min(1, v))
const Z4 = [0, 0, 0, 0], W4 = [1, 1, 1, 1]
const isEvenOddOp = op => (op.flags & 1) !== 0 || (op.argc > 0 && op.args[0] !== 0)
const getTexUsage = e => e?.GPUTextureUsage ?? globalThis.GPUTextureUsage ?? { COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, RENDER_ATTACHMENT: 16 }
const getBufUsage = e => e?.GPUBufferUsage ?? globalThis.GPUBufferUsage ?? { UNIFORM: 64, STORAGE: 128, COPY_DST: 8 }
const pipelineCache = new WeakMap()
const clearPipelineCache = new WeakMap()
const maskPipelineCache = new WeakMap()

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

function getOrCreateMaskCompositePipeline(device, format, env = globalThis) {
  if (!device || typeof device.createRenderPipeline !== 'function' || typeof device.createBindGroupLayout !== 'function') return null
  let byFormat = maskPipelineCache.get(device)
  if (byFormat && byFormat.has(format)) return byFormat.get(format)
  const module = device.createShaderModule({ code: MASK_COMPOSITE_WGSL })
  const GpuStage = env?.GPUShaderStage ?? globalThis.GPUShaderStage ?? { VERTEX: 1, FRAGMENT: 2 }
  const bindGroupLayout = device.createBindGroupLayout({
    entries: [
      { binding: 0, visibility: GpuStage.FRAGMENT, buffer: { type: 'uniform' } },
      { binding: 1, visibility: GpuStage.FRAGMENT, texture: { sampleType: 'float' } },
      { binding: 2, visibility: GpuStage.FRAGMENT, sampler: { type: 'filtering' } },
    ],
  })
  const layout = typeof device.createPipelineLayout === 'function'
    ? device.createPipelineLayout({ bindGroupLayouts: [bindGroupLayout] })
    : 'auto'
  const blend = (() => { const b = { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' }; return { color: b, alpha: b } })()
  const pipeline = device.createRenderPipeline({
    layout,
    vertex: { module, entryPoint: 'vs_mask' },
    fragment: { module, entryPoint: 'fs_mask', targets: [{ format, blend }] },
    primitive: { topology: 'triangle-list' },
  })
  const entry = { bindGroupLayout, pipeline }
  if (!byFormat) {
    byFormat = new Map()
    maskPipelineCache.set(device, byFormat)
  }
  byFormat.set(format, entry)
  return entry
}

function evaluateLinearMaskAlpha(stops, t) {
  if (!stops || !stops.length) return 0
  const ct = clamp01(t)
  const sorted = stops.length > 1 ? stops.slice().sort((a, b) => a.offset - b.offset) : stops
  if (sorted.length === 1 || ct <= clamp01(sorted[0].offset)) return clamp01(sorted[0].color[3])
  const last = sorted[sorted.length - 1]
  if (ct >= clamp01(last.offset)) return clamp01(last.color[3])
  for (let i = 0; i < sorted.length - 1; i++) {
    const a = sorted[i], b = sorted[i + 1]
    const oa = clamp01(a.offset), ob = clamp01(b.offset)
    if (ct >= oa && ct <= ob) {
      const f = ob > oa ? (ct - oa) / (ob - oa) : 1
      return clamp01(a.color[3] + (b.color[3] - a.color[3]) * f)
    }
  }
  return clamp01(last.color[3])
}

function premultiplyRgba8(rgba, byteLen) {
  const out = new Uint8Array(byteLen)
  for (let i = 0; i < byteLen; i += 4) {
    const a = rgba[i + 3]
    if (!a) continue
    out[i] = a === 255 ? rgba[i] : Math.round((rgba[i] * a) / 255)
    out[i + 1] = a === 255 ? rgba[i + 1] : Math.round((rgba[i + 1] * a) / 255)
    out[i + 2] = a === 255 ? rgba[i + 2] : Math.round((rgba[i + 2] * a) / 255)
    out[i + 3] = a
  }
  return out
}

export function snapPhysicalPx(logical, dpr = 1) {
  if (!fin(logical) || logical <= 0 || !fin(dpr) || dpr <= 0) return 0
  return Math.max(1, Math.round(logical * dpr))
}

export function premultiplySrgb(r, g, b, a) {
  const ca = clamp01(a)
  return [clamp01(r) * ca, clamp01(g) * ca, clamp01(b) * ca, ca]
}

export function rgbaToCss(c) {
  return `rgba(${Math.round(clamp01(c[0]) * 255)},${Math.round(clamp01(c[1]) * 255)},${Math.round(clamp01(c[2]) * 255)},${clamp01(c[3])})`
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
  const fail = (code = WEB_PAL_ERR_INVALID_ARG) => ({ ok: false, code, ops: null })
  let buf, off, byteLen
  if (source instanceof Uint8Array) {
    if (!isNonNegInt(ptr) || !isNonNegInt(len)) {
      return fail()
    }
    if (ptr > source.byteLength) return fail(WEB_PAL_ERR_OUT_OF_BOUNDS)
    const maxLen = source.byteLength - ptr
    byteLen = len > 0 ? len : maxLen
    if (byteLen > maxLen) return fail(WEB_PAL_ERR_OUT_OF_BOUNDS)
    buf = source.buffer
    off = source.byteOffset + ptr
    if (off + byteLen > buf.byteLength) return fail(WEB_PAL_ERR_OUT_OF_BOUNDS)
  } else {
    const check = validateLinearSlice(source, ptr, len)
    if (!check.ok) return fail(check.code)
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

  const OP_ARGC = '0224657450002126441575799036440'

  while (pos < byteLen) {
    if (ops.length >= maxOps) return fail(WEB_PAL_ERR_EXCEEDS_LIMIT)
    if (pos + 4 > byteLen) return fail()
    const hdr = dv.getUint32(pos, true)
    pos += 4
    const opcode = hdr & 0xff
    const argc = (hdr >>> 8) & 0xff
    const animMask = (hdr >>> 16) & 0xff
    const flags = (hdr >>> 24) & 0xff
    if (opcode > OP_POP_MASK || argc > 7 || pos + argc * 4 > byteLen) {
      return fail()
    }
    const tokenIdx = (flags & TAPE_FLAG_COLOR_TOKEN)
      ? (opcode === OP_FILL_COLOR || opcode === OP_STROKE_COLOR || opcode === OP_SHADOW ? 0 : opcode === OP_COLOR_STOP ? 1 : -1)
      : -1
    const expArgc = OP_ARGC.charCodeAt(opcode) - 48
    if (expArgc === 9 ? argc > 1 : argc !== (tokenIdx >= 0 ? expArgc - 3 : expArgc)) {
      return fail()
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
      if (i !== tokenIdx && !fin(resolved)) {
        return fail()
      }
      args[i] = resolved
    }

    const entry = { opcode, argc, animMask, flags, words, args }
    if (tokenIdx >= 0) {
      entry.color = resolveColorToken(words[tokenIdx])
    }

    if (opcode === OP_DRAW_TEXT) {
      if (pos + 8 > byteLen) return fail()
      const textLen = dv.getUint32(pos, true)
      const famLen = dv.getUint32(pos + 4, true)
      pos += 8
      if (pos + textLen > byteLen || pos + textLen + famLen > byteLen) {
        return fail()
      }
      try {
        entry.text = UTF8_DEC.decode(u8.subarray(pos, pos + textLen))
        pos += textLen
        entry.family = famLen ? UTF8_DEC.decode(u8.subarray(pos, pos + famLen)) : 'sans-serif'
        pos += famLen
      } catch {
        return fail()
      }
    } else if (opcode === OP_DRAW_PARAGRAPH_SPAN) {
      if (pos + 4 > byteLen) return fail()
      const blen = dv.getUint32(pos, true)
      pos += 4
      if (pos + blen > byteLen) return fail()
      const verbs = []
      const end = pos + blen
      while (pos < end) {
        const vb = u8[pos++]
        const nf = vb === 0 || vb === 1 ? 2 : vb === 2 ? 6 : vb === 3 ? 0 : -1
        if (nf < 0 || pos + nf * 4 > end) return fail()
        const pts = nf ? new Float32Array(nf) : null
        for (let k = 0; k < nf; k++) {
          const v = dv.getFloat32(pos, true)
          pos += 4
          if (!fin(v)) return fail()
          pts[k] = v
        }
        verbs.push({ vb, pts })
      }
      entry.outline = verbs
    } else if (opcode === OP_DRAW_BITMAP) {
      if (pos + 8 > byteLen) return fail()
      const bw = dv.getUint32(pos, true)
      const bh = dv.getUint32(pos + 4, true)
      pos += 8
      const nb = bw * bh * 4
      if (!Number.isSafeInteger(nb) || pos + nb > byteLen) return fail()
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
          { binding: 4, visibility: GpuStage.FRAGMENT, buffer: { type: 'read-only-storage' } },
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
            blend: (() => { const b = { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' }; return { color: b, alpha: b } })(),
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
  const size = Math.max(4, Math.min(initialSize, device?.limits?.maxTextureDimension2D ?? 4096))
  const TexUsage = getTexUsage(env)
  const texture = device.createTexture({
    size: { width: size, height: size, depthOrArrayLayers: 1 },
    format: 'rgba8unorm',
    usage: TexUsage.TEXTURE_BINDING | TexUsage.COPY_DST | TexUsage.RENDER_ATTACHMENT,
  })
  const view = texture.createView()
  let shelfX = 1, shelfY = 1, shelfH = 0
  let uploads = 0
  let frameGeneration = 1
  let activeSlotsInFrame = 0
  let overflowCount = 0
  let overflowedThisFrame = false
  let evictionCount = 0
  let lruTick = 0
  const slots = []
  let scratchCanvas = null
  let scratchCtx = null

  function beginFrame() {
    frameGeneration++
    shelfX = 1
    shelfY = 1
    shelfH = 0
    activeSlotsInFrame = 0
    overflowedThisFrame = false
    slots.length = 0
    return frameGeneration
  }

  function reset() {
    if (activeSlotsInFrame > 0) return false
    shelfX = 1
    shelfY = 1
    shelfH = 0
    slots.length = 0
    return true
  }

  function allocate(w, h, key = null) {
    if (!fin(w) || !fin(h) || w <= 0 || h <= 0) return null
    const reqW = Math.max(1, Math.ceil(w))
    const reqH = Math.max(1, Math.ceil(h))
    const pw = Math.min(size - 2, reqW)
    const ph = Math.min(size - 2, reqH)
    const truncated = pw < reqW || ph < reqH
    if (key != null) {
      const cached = slots.find(
        entry => entry.active && entry.frameGeneration === frameGeneration && entry.key === key && entry.w === pw && entry.h === ph
      )
      if (cached) {
        cached.lastUsed = ++lruTick
        return { ...cached, reused: true }
      }
    }
    let x = shelfX
    let y = shelfY
    let nextShelfH = shelfH
    if (x + pw + 1 > size) {
      x = 1
      y = shelfY + shelfH + 1
      nextShelfH = 0
    }
    if (y + ph + 1 > size) {
      overflowCount++
      overflowedThisFrame = true
      return null
    }
    shelfX = x + pw + 1
    shelfY = y
    shelfH = ph > nextShelfH ? ph : nextShelfH
    activeSlotsInFrame++
    const slot = {
      x, y, w: pw, h: ph,
      truncated,
      frameGeneration,
      key,
      active: true,
      uploaded: false,
      lastUsed: ++lruTick,
      uv: [x / size, y / size, (x + pw) / size, (y + ph) / size],
    }
    slots.push(slot)
    return slot
  }

  function rasterizeAndUpload(w, h, drawFn, key = null) {
    const Offscreen = env?.OffscreenCanvas ?? globalThis.OffscreenCanvas
    if (typeof Offscreen !== 'function') return { ok: false, slot: null }
    const slot = allocate(w, h, key)
    if (!slot) return { ok: false, slot: null, overflow: true, overflowCount }
    if (slot.reused && slot.uploaded) {
      return { ok: true, slot, offscreen: scratchCanvas, overflowCount, reused: true }
    }
    if (!scratchCanvas || scratchCanvas.width < slot.w || scratchCanvas.height < slot.h) {
      if (!scratchCanvas) scratchCanvas = new Offscreen(slot.w, slot.h)
      else {
        scratchCanvas.width = Math.max(scratchCanvas.width, slot.w)
        scratchCanvas.height = Math.max(scratchCanvas.height, slot.h)
      }
      scratchCtx = scratchCanvas.getContext('2d')
    }
    if (!scratchCtx) return { ok: false, slot: null }
    scratchCtx.setTransform?.(1, 0, 0, 1, 0, 0)
    scratchCtx.clearRect(0, 0, slot.w, slot.h)
    scratchCtx.save()
    try { drawFn(scratchCtx, slot.w, slot.h) } finally { scratchCtx.restore() }
    device.queue.copyExternalImageToTexture(
      { source: scratchCanvas },
      { texture, origin: { x: slot.x, y: slot.y }, premultipliedAlpha: true },
      { width: slot.w, height: slot.h }
    )
    slot.uploaded = true
    if (key != null) {
      const entry = slots.find(
        e => e.active && e.frameGeneration === frameGeneration && e.key === key && e.x === slot.x && e.y === slot.y && e.w === slot.w && e.h === slot.h
      )
      if (entry) entry.uploaded = true
    }
    uploads++
    return { ok: true, slot, offscreen: scratchCanvas, overflowCount }
  }

  function uploadRgba(rgba, w, h) {
    const expectedBytes = w * h * 4
    if (!rgba || !Number.isInteger(w) || !Number.isInteger(h) || w <= 0 || h <= 0 || rgba.byteLength < expectedBytes) {
      return { ok: false, slot: null }
    }
    const slot = allocate(w, h)
    if (!slot) return { ok: false, slot: null, overflow: true, overflowCount }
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
    return { ok: true, slot, overflowCount }
  }

  return {
    size, texture, view, beginFrame, allocate, rasterizeAndUpload, uploadRgba, reset,
    get uploadCount() { return uploads },
    get frameGeneration() { return frameGeneration },
    get overflowCount() { return overflowCount },
    get overflowedThisFrame() { return overflowedThisFrame },
    get evictionCount() { return evictionCount },
    get lruSize() { return slots.length },
    destroy() {
      texture.destroy?.()
      scratchCanvas = null
      scratchCtx = null
    },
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
  if (!fin(x0)) return null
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

function replayOutlineOn2d(ctx, outline, ox, oy) {
  ctx.beginPath()
  for (const v of outline) {
    if (v.vb === 0) ctx.moveTo(ox + v.pts[0], oy + v.pts[1])
    else if (v.vb === 1) ctx.lineTo(ox + v.pts[0], oy + v.pts[1])
    else if (v.vb === 2) ctx.bezierCurveTo(ox + v.pts[0], oy + v.pts[1], ox + v.pts[2], oy + v.pts[3], ox + v.pts[4], oy + v.pts[5])
    else if (v.vb === 3) ctx.closePath()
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
  const maskStack = []
  const commands = []
  let runStart = 0
  let hasMaskGroups = false
  let pathCmds = []
  let pathIsSimpleRect = null // { x, y, w, h, r }
  let pathIsComplex = false
  let lastGradTarget = 0
  let complexRasterCount = 0
  let atlasOverflow = false
  const gradientStops = []

  const flushDrawRun = () => {
    if (instances.length > runStart) {
      commands.push({ type: 'draw', start: runStart, count: instances.length - runStart })
      runStart = instances.length
    }
  }

  const pushInst = (rect, clip, color0, color1, params, uvRect, gradVec, extra, radii = null) => {
    instances.push({ rect, clip, color0, color1, params, uvRect, gradVec, extra, radii: radii ?? [params[0], params[0], params[0], params[0]] })
  }
  const pushAtlasInst = (res, x, y, w, h, isComplex = false) => {
    if (res.overflow) { atlasOverflow = true; return }
    if (!res.ok || !res.slot) return
    if (isComplex) complexRasterCount++
    pushInst([x, y, w, h], clipPx(), W4, Z4, [0, 0, 2, 0], res.slot.uv, Z4, [0, st.maskOpacity, 0, 0])
  }

  const mapRectPx = (x, y, w, h, r, cornerRadii = null) => {
    const [x0, y0] = mapPt(st.m, x, y)
    const [x1, y1] = mapPt(st.m, x + w, y + h)
    const rx = Math.round(Math.min(x0, x1) * dpr)
    const ry = Math.round(Math.min(y0, y1) * dpr)
    const rw = Math.max(0, Math.round(Math.abs(x1 - x0) * dpr))
    const rh = Math.max(0, Math.round(Math.abs(y1 - y0) * dpr))
    const scale = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
    const radii = (cornerRadii ?? [r, r, r, r]).map(v => Math.max(0, v * scale * dpr))
    return { x: rx, y: ry, w: rw, h: rh, r: radii[0], radii }
  }

  const clipPx = () => [
    Math.round(st.clip.x * dpr), Math.round(st.clip.y * dpr),
    Math.round(st.clip.w * dpr), Math.round(st.clip.h * dpr),
  ]

  const resolvePaint = (isStroke, includeStops = true) => {
    const grad = isStroke ? st.strokeGrad : st.fillGrad
    const base = isStroke ? st.strokeColor : st.fillColor
    if (!grad || !grad.stops.length) {
      return { c0: premultiplySrgb(...base), c1: Z4, gradType: 0, gradVec: Z4, gradStart: 0, gradCount: 0 }
    }
    const stops = grad.stops.slice().sort((a, b) => a.offset - b.offset).slice(0, SDF_MAX_GRAD_STOPS)
    const s0 = stops[0], s1 = stops[stops.length - 1]
    const c0 = premultiplySrgb(...s0.color)
    const c1 = premultiplySrgb(...s1.color)
    let gradStart = 0
    let gradCount = 0
    if (includeStops && stops.length > 2) {
      gradStart = gradientStops.length
      gradCount = stops.length
      for (const stop of stops) gradientStops.push({ offset: Math.max(0, Math.min(1, stop.offset)), color: premultiplySrgb(...stop.color) })
    }
    if (grad.type === 1) {
      const [gx0, gy0] = mapPt(st.m, grad.x0, grad.y0)
      const [gx1, gy1] = mapPt(st.m, grad.x1, grad.y1)
      return { c0, c1, gradType: 1, gradVec: [gx0 * dpr, gy0 * dpr, gx1 * dpr, gy1 * dpr], gradStart, gradCount }
    }
    const [gx0, gy0] = mapPt(st.m, grad.x0, grad.y0)
    const sc = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
    return { c0, c1, gradType: 2, gradVec: [gx0 * dpr, gy0 * dpr, grad.r0 * sc * dpr, grad.r1 * sc * dpr], gradStart, gradCount }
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
    const activeGrad = isStroke ? st.strokeGrad : st.fillGrad
    const gradCopy = activeGrad && activeGrad.stops?.length
      ? {
          ...activeGrad,
          stops: activeGrad.stops.map(stop => ({ offset: stop.offset, color: stop.color.slice() })),
        }
      : null
    const sw = st.strokeWidth
    const hasCClip = st.hasComplexClip
    const cClipCmds = st.complexClipCmds
    const cClipRule = st.complexClipRule
    const resolvePaintStyle = (ctx, grad, fallbackCss) => {
      if (!grad || !grad.stops.length) return fallbackCss
      const sorted = grad.stops.slice().sort((a, b) => a.offset - b.offset)
      if (grad.type === 1 && typeof ctx.createLinearGradient === 'function') {
        const g = ctx.createLinearGradient(grad.x0, grad.y0, grad.x1, grad.y1)
        for (const stop of sorted) g.addColorStop(clamp01(stop.offset), rgbaToCss(stop.color))
        return g
      }
      if (grad.type === 2 && typeof ctx.createRadialGradient === 'function') {
        const g = ctx.createRadialGradient(grad.x0, grad.y0, grad.r0, grad.x1, grad.y1, grad.r1)
        for (const stop of sorted) g.addColorStop(clamp01(stop.offset), rgbaToCss(stop.color))
        return g
      }
      return rgbaToCss(sorted[0].color)
    }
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
        ctx.strokeStyle = resolvePaintStyle(ctx, gradCopy, strokeCss)
        ctx.lineWidth = sw
        ctx.stroke()
      } else {
        ctx.fillStyle = resolvePaintStyle(ctx, gradCopy, fillCss)
        ctx.fill(rule)
      }
      ctx.restore()
    })
    pushAtlasInst(res, px, py, res.slot?.w, res.slot?.h, true)
  }

  for (const op of ops) {
    const a = op.args
    switch (op.opcode) {
      case OP_BEGIN_PATH:
        pathCmds = []; pathIsSimpleRect = null; pathIsComplex = false
        break
      case OP_MOVE_TO:
      case OP_LINE_TO:
      case OP_QUAD_TO:
      case OP_CUBIC_TO:
      case OP_ARC_TO:
      case OP_ELLIPSE_TO:
        pathCmds.push({ op: op.opcode, a })
        pathIsSimpleRect = null; pathIsComplex = true
        break
      case OP_RECT:
      case OP_ROUNDED_RECT:
        pathCmds.push({ op: op.opcode, a })
        if (!pathIsComplex && pathCmds.length === 1) {
          const fallbackRadius = op.opcode === OP_ROUNDED_RECT ? a[4] : 0
          const cornerRadii = op.radii?.length >= 4 ? op.radii.slice(0, 4) : [fallbackRadius, fallbackRadius, fallbackRadius, fallbackRadius]
          pathIsSimpleRect = { x: a[0], y: a[1], w: a[2], h: a[3], r: cornerRadii[0], radii: cornerRadii }
        }
        else { pathIsSimpleRect = null; pathIsComplex = true }
        break
      case OP_CLOSE_PATH:
        pathCmds.push({ op: OP_CLOSE_PATH, a })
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
        const target = lastGradTarget === 3
          ? (maskStack.length ? maskStack[maskStack.length - 1].mask : null)
          : lastGradTarget === 2 ? st.strokeGrad : lastGradTarget === 1 ? st.fillGrad : null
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
        const isEvenOdd = isEvenOddOp(op)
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
        const isEvenOdd = isEvenOddOp(op)
        if (pathIsSimpleRect && isAxisAligned(st.m) && !isEvenOdd && !st.hasComplexClip) {
          const r = mapRectPx(pathIsSimpleRect.x, pathIsSimpleRect.y, pathIsSimpleRect.w, pathIsSimpleRect.h, pathIsSimpleRect.r, pathIsSimpleRect.radii)
          if (st.shadow) {
            const sc = premultiplySrgb(...st.shadow.color)
            pushInst(
              [r.x + Math.round(st.shadow.dx * dpr), r.y + Math.round(st.shadow.dy * dpr), r.w, r.h],
              clipPx(), sc, Z4, [r.r, st.shadow.blur * dpr, 1, 0],
              Z4, Z4, [0, st.maskOpacity, 0, 0], r.radii
            )
          }
          const p = resolvePaint(false)
          pushInst(
            [r.x, r.y, r.w, r.h], clipPx(), p.c0, p.c1,
            [r.r, 0, 0, p.gradType], Z4, p.gradVec, [0, st.maskOpacity, p.gradStart, p.gradCount], r.radii
          )
        } else {
          emitComplexPathViaAtlas(false, isEvenOdd ? 'evenodd' : 'nonzero')
        }
        break
      }
      case OP_STROKE: {
        if (st.strokeWidth <= 0) break
        if (pathIsSimpleRect && isAxisAligned(st.m) && !st.hasComplexClip) {
          const r = mapRectPx(pathIsSimpleRect.x, pathIsSimpleRect.y, pathIsSimpleRect.w, pathIsSimpleRect.h, pathIsSimpleRect.r, pathIsSimpleRect.radii)
          const p = resolvePaint(true, false)
          const sc = Math.max(Math.abs(st.m[0]), Math.abs(st.m[3]))
          pushInst(
            [r.x, r.y, r.w, r.h], clipPx(), Z4, p.c0,
            [r.r, st.strokeWidth * sc * dpr, 0, 0], Z4, Z4, [0, st.maskOpacity, 0, 0], r.radii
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
        pushAtlasInst(res, px, py, res.slot?.w, res.slot?.h)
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
        if (!fin(x0)) break
        const px = Math.floor(x0 * dpr) - 1, py = Math.floor(y0 * dpr) - 1
        const pw = Math.max(1, Math.ceil((x1 - x0) * dpr) + 2)
        const ph = Math.max(1, Math.ceil((y1 - y0) * dpr) + 2)
        const mCopy = st.m.slice()
        const res = atlas.rasterizeAndUpload(pw, ph, (ctx) => {
          ctx.save()
          ctx.translate(-px, -py)
          ctx.scale(dpr, dpr)
          ctx.transform(mCopy[0], mCopy[1], mCopy[2], mCopy[3], mCopy[4], mCopy[5])
          replayOutlineOn2d(ctx, op.outline, ox, oy)
          ctx.fillStyle = colCss
          ctx.fill()
          ctx.restore()
        })
        pushAtlasInst(res, px, py, res.slot?.w, res.slot?.h, true)
        break
      }
      case OP_DRAW_BITMAP: {
        if (!op.bitmap || !atlas) break
        const { width: bw, height: bh, rgba } = op.bitmap
        if (!rgba || bw <= 0 || bh <= 0 || a[2] <= 0 || a[3] <= 0 || rgba.byteLength < bw * bh * 4) break
        const r = mapRectPx(a[0], a[1], a[2], a[3], 0)
        if (r.w <= 0 || r.h <= 0) break
        const res = atlas.uploadRgba(rgba, bw, bh)
        const instW = res.slot && res.slot.w < bw ? Math.max(1, Math.round(r.w * (res.slot.w / bw))) : r.w
        const instH = res.slot && res.slot.h < bh ? Math.max(1, Math.round(r.h * (res.slot.h / bh))) : r.h
        pushAtlasInst(res, r.x, r.y, instW, instH)
        break
      }
      case OP_PUSH_LINEAR_MASK: {
        flushDrawRun()
        const [mx0, my0] = mapPt(st.m, a[0], a[1])
        const [mx1, my1] = mapPt(st.m, a[2], a[3])
        const mask = { x0: mx0 * dpr, y0: my0 * dpr, x1: mx1 * dpr, y1: my1 * dpr, clip: clipPx(), stops: [] }
        maskStack.push({ savedState: cloneState(st), mask, prevGradTarget: lastGradTarget })
        commands.push({ type: 'pushMask', mask })
        hasMaskGroups = true
        lastGradTarget = 3
        break
      }
      case OP_POP_MASK: {
        if (maskStack.length) {
          flushDrawRun()
          const entry = maskStack.pop()
          commands.push({ type: 'popMask', mask: entry.mask })
          st = entry.savedState
          lastGradTarget = entry.prevGradTarget
        }
        break
      }
    }
  }
  flushDrawRun()
  while (maskStack.length) {
    const entry = maskStack.pop()
    commands.push({ type: 'popMask', mask: entry.mask })
    st = entry.savedState
  }

  return { instances, commands, hasMaskGroups, complexRasterCount, atlasOverflow, gradientStops,
    atlasOverflowCount: atlas?.overflowCount ?? 0, atlasEvictions: atlas?.evictionCount ?? 0 }
}

export function packInstancesToFloat32(instances, target = null) {
  const needed = instances.length * SDF_INSTANCE_FLOATS
  const useTarget = target instanceof Float32Array && target.length >= needed
  const out = useTarget ? target : new Float32Array(needed)
  for (let i = 0; i < instances.length; i++) {
    const it = instances[i], b = i * SDF_INSTANCE_FLOATS
    const r = it.rect, cl = it.clip, c0 = it.color0, c1 = it.color1
    const pa = it.params, uv = it.uvRect, gv = it.gradVec, ex = it.extra, rd = it.radii ?? Z4
    out[b] = r[0]; out[b + 1] = r[1]; out[b + 2] = r[2]; out[b + 3] = r[3]
    out[b + 4] = cl[0]; out[b + 5] = cl[1]; out[b + 6] = cl[2]; out[b + 7] = cl[3]
    out[b + 8] = c0[0]; out[b + 9] = c0[1]; out[b + 10] = c0[2]; out[b + 11] = c0[3]
    out[b + 12] = c1[0]; out[b + 13] = c1[1]; out[b + 14] = c1[2]; out[b + 15] = c1[3]
    out[b + 16] = pa[0]; out[b + 17] = pa[1]; out[b + 18] = pa[2]; out[b + 19] = pa[3]
    out[b + 20] = uv[0]; out[b + 21] = uv[1]; out[b + 22] = uv[2]; out[b + 23] = uv[3]
    out[b + 24] = gv[0]; out[b + 25] = gv[1]; out[b + 26] = gv[2]; out[b + 27] = gv[3]
    out[b + 28] = ex[0]; out[b + 29] = ex[1]; out[b + 30] = ex[2]; out[b + 31] = ex[3]
    out[b + 32] = rd[0]; out[b + 33] = rd[1]; out[b + 34] = rd[2]; out[b + 35] = rd[3]
  }
  return useTarget ? out.subarray(0, needed) : out
}

export function packGradientStopsToFloat32(stops) {
  const out = new Float32Array(stops.length * SDF_GRAD_STOP_FLOATS)
  for (let i = 0; i < stops.length; i++) {
    const stop = stops[i]
    const b = i * SDF_GRAD_STOP_FLOATS
    out.set(stop.color ?? [0, 0, 0, 0], b)
    out[b + 4] = stop.offset ?? 0
  }
  return out
}

/**
 * Thin Canvas 2D damage-clip() replayer executing the exact same 31-opcode RenderTape.
 */
function withNoShadow(ctx, fn) {
  ctx.save()
  ctx.shadowColor = 'rgba(0,0,0,0)'
  ctx.shadowBlur = ctx.shadowOffsetX = ctx.shadowOffsetY = 0
  try { fn() } finally { ctx.restore() }
}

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
      withNoShadow(ctx, () => ctx.drawImage(tmp, dx, dy, dw, dh))
      return true
    }
  }
  const sx = dw / bw
  const sy = dh / bh
  withNoShadow(ctx, () => {
    for (let py = 0; py < bh; py++) {
      const ry = dy + py * sy, rh = dy + (py + 1) * sy - ry
      for (let px = 0; px < bw; px++) {
        const i = (py * bw + px) * 4, a = rgba[i + 3]
        if (a === 0) continue
        const rx = dx + px * sx, rw = dx + (px + 1) * sx - rx
        ctx.fillStyle = `rgba(${rgba[i]},${rgba[i + 1]},${rgba[i + 2]},${a / 255})`
        if (typeof ctx.fillRect === 'function') ctx.fillRect(rx, ry, rw, rh)
        else { ctx.beginPath(); ctx.rect(rx, ry, rw, rh); ctx.fill() }
      }
    }
  })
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

function createOffscreen2dCanvas(w, h, env = globalThis) {
  let c = null
  const Offscreen = env?.OffscreenCanvas ?? globalThis.OffscreenCanvas
  if (typeof Offscreen === 'function') {
    try { c = new Offscreen(w, h) } catch {}
  }
  if (!c) {
    const doc = env?.document ?? globalThis.document
    if (doc && typeof doc.createElement === 'function') {
      try { c = doc.createElement('canvas'); c.width = w; c.height = h } catch { c = null }
    }
  }
  const c2d = c?.getContext?.('2d') ?? null
  return c && c2d ? { canvas: c, ctx: c2d } : null
}

function normalizeDisjointDamageRects(rects, maxW, maxH) {
  const clamped = []
  for (const d of rects) {
    const x = Math.max(0, Math.min(maxW, Math.floor(d.x)))
    const y = Math.max(0, Math.min(maxH, Math.floor(d.y)))
    const w = Math.max(0, Math.min(maxW - x, Math.ceil(d.w)))
    const h = Math.max(0, Math.min(maxH - y, Math.ceil(d.h)))
    if (w > 0 && h > 0) clamped.push({ x, y, w, h })
  }
  if (clamped.length <= 1) return clamped
  let hasOverlap = false
  for (let i = 0; i < clamped.length && !hasOverlap; i++) {
    const a = clamped[i]
    for (let j = i + 1; j < clamped.length; j++) {
      const b = clamped[j]
      if (a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h) {
        hasOverlap = true
        break
      }
    }
  }
  if (!hasOverlap) return clamped
  const ys = Array.from(new Set(clamped.flatMap(r => [r.y, r.y + r.h]))).sort((a, b) => a - b)
  const out = []
  for (let i = 0; i < ys.length - 1; i++) {
    const y0 = ys[i], y1 = ys[i + 1]
    if (y1 <= y0) continue
    const xs = []
    for (const r of clamped) {
      if (r.y <= y0 && r.y + r.h >= y1) xs.push([r.x, r.x + r.w])
    }
    if (!xs.length) continue
    xs.sort((p, q) => p[0] - q[0] || p[1] - q[1])
    let cx0 = xs[0][0], cx1 = xs[0][1]
    const pushBand = (x0, x1) => {
      const w = x1 - x0, h = y1 - y0
      const prev = out.length ? out[out.length - 1] : null
      if (prev && prev.x === x0 && prev.w === w && prev.y + prev.h === y0) prev.h += h
      else out.push({ x: x0, y: y0, w, h })
    }
    for (let k = 1; k < xs.length; k++) {
      if (xs[k][0] <= cx1) cx1 = Math.max(cx1, xs[k][1])
      else { pushBand(cx0, cx1); cx0 = xs[k][0]; cx1 = xs[k][1] }
    }
    pushBand(cx0, cx1)
  }
  return out
}

export function replayTapeCanvas2d(ctx, ops, widthPx, heightPx, dpr, damageRects = null, env = globalThis) {
  const rawDamages = damageRects && damageRects.length
    ? damageRects
    : [{ x: 0, y: 0, w: widthPx, h: heightPx }]
  const damages = normalizeDisjointDamageRects(rawDamages, widthPx, heightPx)

  let drawOps = 0
  for (const d of damages) {
    const dx = d.x, dy = d.y, dw = d.w, dh = d.h

    ctx.save()
    ctx.beginPath()
    ctx.rect(dx, dy, dw, dh)
    ctx.clip()
    ctx.clearRect(dx, dy, dw, dh)
    ctx.scale(dpr, dpr)

    const clone2dState = (s) => ({
      m: s.m.slice(),
      fillGrad: s.fillGrad ? { ...s.fillGrad, stops: s.fillGrad.stops.slice() } : null,
      strokeGrad: s.strokeGrad ? { ...s.strokeGrad, stops: s.strokeGrad.stops.slice() } : null,
      fillColor: s.fillColor.slice(),
      strokeColor: s.strokeColor.slice(),
      strokeWidth: s.strokeWidth,
      shadow: s.shadow ? { ...s.shadow, color: s.shadow.color.slice() } : null,
    })

    const stateStack = []
    const maskStack = []
    let activeCtx = ctx
    let st = {
      m: [1, 0, 0, 1, 0, 0],
      fillGrad: null, strokeGrad: null,
      fillColor: [0, 0, 0, 1], strokeColor: [0, 0, 0, 1],
      strokeWidth: 1, shadow: null,
    }
    let pathCmds = []
    let lastGradTarget = 0

    const applyGrad = (targetCtx, g) => {
      if (!g) return null
      const cg = g.type === 1
        ? targetCtx.createLinearGradient(g.x0, g.y0, g.x1, g.y1)
        : targetCtx.createRadialGradient(g.x0, g.y0, g.r0, g.x1, g.y1, g.r1)
      for (const s of g.stops) cg.addColorStop(clamp01(s.offset), rgbaToCss(s.color))
      return cg
    }

    const syncPaintToCtx = (targetCtx, s) => {
      targetCtx.fillStyle = rgbaToCss(s.fillColor)
      targetCtx.strokeStyle = rgbaToCss(s.strokeColor)
      targetCtx.lineWidth = s.strokeWidth
      if (s.shadow) {
        targetCtx.shadowColor = rgbaToCss(s.shadow.color)
        targetCtx.shadowOffsetX = s.shadow.dx * dpr
        targetCtx.shadowOffsetY = s.shadow.dy * dpr
        targetCtx.shadowBlur = s.shadow.blur * dpr
      } else {
        targetCtx.shadowColor = 'rgba(0,0,0,0)'
        targetCtx.shadowOffsetX = targetCtx.shadowOffsetY = targetCtx.shadowBlur = 0
      }
    }

    const popMaskLayer = () => {
      const entry = maskStack.pop()
      if (!entry) return
      while (stateStack.length > entry.saveDepth) {
        activeCtx.restore()
        stateStack.pop()
      }
      if (entry.offCtx && entry.parentCtx) {
        const oc = entry.offCtx
        oc.save()
        oc.setTransform?.(1, 0, 0, 1, 0, 0)
        oc.shadowColor = 'rgba(0,0,0,0)'
        oc.shadowBlur = oc.shadowOffsetX = oc.shadowOffsetY = 0
        oc.globalCompositeOperation = 'destination-in'
        const sortedStops = entry.mask.stops.slice().sort((p, q) => p.offset - q.offset)
        if (sortedStops.length > 0 && typeof oc.createLinearGradient === 'function') {
          const [mx0, my0] = mapPt(entry.mask.m, entry.mask.x0, entry.mask.y0)
          const [mx1, my1] = mapPt(entry.mask.m, entry.mask.x1, entry.mask.y1)
          const grad = oc.createLinearGradient(
            mx0 * dpr - dx, my0 * dpr - dy,
            mx1 * dpr - dx, my1 * dpr - dy
          )
          if (sortedStops.length === 1) {
            const c = rgbaToCss(sortedStops[0].color)
            grad.addColorStop(0, c)
            grad.addColorStop(1, c)
          } else {
            for (const s of sortedStops) grad.addColorStop(clamp01(s.offset), rgbaToCss(s.color))
          }
          oc.fillStyle = grad
        } else {
          oc.fillStyle = 'rgba(0,0,0,0)'
        }
        oc.fillRect(0, 0, dw, dh)
        oc.restore()

        const pc = entry.parentCtx
        const destX = entry.parentIsRoot ? dx : 0
        const destY = entry.parentIsRoot ? dy : 0
        withNoShadow(pc, () => {
          if (typeof pc.setTransform === 'function') {
            pc.setTransform(1, 0, 0, 1, 0, 0)
            pc.drawImage(entry.offCanvas, destX, destY, dw, dh)
          } else {
            pc.drawImage(entry.offCanvas, destX / dpr, destY / dpr, dw / dpr, dh / dpr)
          }
        })
        activeCtx = pc
      } else {
        activeCtx.restore()
      }
      st = entry.savedState
      lastGradTarget = entry.prevGradTarget
    }

    for (const op of ops) {
      const a = op.args
      switch (op.opcode) {
        case OP_BEGIN_PATH: pathCmds = []; break
        case OP_MOVE_TO: case OP_LINE_TO: case OP_QUAD_TO: case OP_CUBIC_TO:
        case OP_ARC_TO: case OP_ELLIPSE_TO: case OP_RECT: case OP_ROUNDED_RECT:
        case OP_CLOSE_PATH: pathCmds.push({ op: op.opcode, a }); break
        case OP_SAVE:
          activeCtx.save()
          stateStack.push(clone2dState(st))
          break
        case OP_RESTORE: {
          const minDepth = maskStack.length ? maskStack[maskStack.length - 1].saveDepth : 0
          if (stateStack.length > minDepth) {
            activeCtx.restore()
            st = stateStack.pop()
          }
          break
        }
        case OP_TRANSLATE:
          st.m = mulAffine(st.m, [1, 0, 0, 1, a[0], a[1]])
          activeCtx.translate(a[0], a[1])
          break
        case OP_ROTATE: {
          const c = Math.cos(a[0]), s = Math.sin(a[0])
          st.m = mulAffine(st.m, [c, s, -s, c, 0, 0])
          activeCtx.rotate(a[0])
          break
        }
        case OP_SCALE:
          st.m = mulAffine(st.m, [a[0], 0, 0, a[1], 0, 0])
          activeCtx.scale(a[0], a[1])
          break
        case OP_TRANSFORM:
          st.m = mulAffine(st.m, [a[0], a[1], a[2], a[3], a[4], a[5]])
          activeCtx.transform(a[0], a[1], a[2], a[3], a[4], a[5])
          break
        case OP_FILL_COLOR:
          st.fillColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          st.fillGrad = null
          activeCtx.fillStyle = rgbaToCss(st.fillColor)
          break
        case OP_STROKE_COLOR:
          st.strokeColor = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          st.strokeGrad = null
          activeCtx.strokeStyle = rgbaToCss(st.strokeColor)
          break
        case OP_STROKE_WIDTH:
          st.strokeWidth = Math.max(0, a[0])
          activeCtx.lineWidth = st.strokeWidth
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
          const target = lastGradTarget === 3
            ? (maskStack.length ? maskStack[maskStack.length - 1].mask : null)
            : lastGradTarget === 2 ? st.strokeGrad : lastGradTarget === 1 ? st.fillGrad : null
          if (target) target.stops.push({ offset: a[0], color: col })
          break
        }
        case OP_SHADOW: {
          const col = op.color ? op.color.slice() : [a[0], a[1], a[2], a[3]]
          const off = op.color ? 1 : 4
          const blur = Math.max(0, a[off + 2])
          st.shadow = col[3] > 0 ? { color: col, dx: a[off], dy: a[off + 1], blur } : null
          activeCtx.shadowColor = rgbaToCss(col)
          activeCtx.shadowOffsetX = a[off] * dpr
          activeCtx.shadowOffsetY = a[off + 1] * dpr
          activeCtx.shadowBlur = blur * dpr
          break
        }
        case OP_CLIP: {
          const rule = isEvenOddOp(op) ? 'evenodd' : 'nonzero'
          replayPathCmdsOn2d(activeCtx, pathCmds)
          activeCtx.clip(rule)
          break
        }
        case OP_FILL: {
          const rule = isEvenOddOp(op) ? 'evenodd' : 'nonzero'
          if (st.fillGrad) activeCtx.fillStyle = applyGrad(activeCtx, st.fillGrad)
          replayPathCmdsOn2d(activeCtx, pathCmds)
          activeCtx.fill(rule)
          drawOps++
          break
        }
        case OP_STROKE: {
          if (st.strokeWidth <= 0) break
          if (st.strokeGrad) activeCtx.strokeStyle = applyGrad(activeCtx, st.strokeGrad)
          replayPathCmdsOn2d(activeCtx, pathCmds)
          activeCtx.stroke()
          drawOps++
          break
        }
        case OP_DRAW_TEXT:
          if (op.text) {
            activeCtx.font = `${a[2]}px ${op.family || 'sans-serif'}`
            activeCtx.fillText(op.text, a[0], a[1])
            drawOps++
          }
          break
        case OP_DRAW_PARAGRAPH_SPAN:
          if (op.outline?.length) {
            activeCtx.save()
            activeCtx.fillStyle = rgbaToCss([a[2], a[3], a[4], a[5]])
            replayOutlineOn2d(activeCtx, op.outline, a[0], a[1])
            activeCtx.fill()
            activeCtx.restore()
            drawOps++
          }
          break
        case OP_DRAW_BITMAP:
          if (op.bitmap && drawBitmapOnCanvas2d(activeCtx, op.bitmap, a[0], a[1], a[2], a[3], env)) {
            drawOps++
          }
          break
        case OP_PUSH_LINEAR_MASK: {
          const mask = { x0: a[0], y0: a[1], x1: a[2], y1: a[3], m: st.m.slice(), stops: [] }
          const off = typeof activeCtx.drawImage === 'function' ? createOffscreen2dCanvas(dw, dh, env) : null
          if (off) {
            const oc = off.ctx
            oc.setTransform?.(1, 0, 0, 1, 0, 0)
            oc.translate(-dx, -dy)
            oc.scale(dpr, dpr)
            oc.transform(st.m[0], st.m[1], st.m[2], st.m[3], st.m[4], st.m[5])
            syncPaintToCtx(oc, st)
            maskStack.push({
              parentCtx: activeCtx, parentIsRoot: activeCtx === ctx,
              offCanvas: off.canvas, offCtx: oc,
              savedState: clone2dState(st), saveDepth: stateStack.length,
              prevGradTarget: lastGradTarget, mask,
            })
            activeCtx = oc
          } else {
            activeCtx.save()
            maskStack.push({
              parentCtx: null, parentIsRoot: activeCtx === ctx,
              offCanvas: null, offCtx: null,
              savedState: clone2dState(st), saveDepth: stateStack.length,
              prevGradTarget: lastGradTarget, mask,
            })
          }
          lastGradTarget = 3
          break
        }
        case OP_POP_MASK:
          popMaskLayer()
          break
      }
    }
    while (maskStack.length) popMaskLayer()
    while (stateStack.length) {
      activeCtx.restore()
      stateStack.pop()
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
  const Phase = SurfaceSlotPhase, Present = FramePresentStatus, Backend = RenderBackendKind
  const env = options.env ?? globalThis
  const memory = options.memory ?? null
  const memBridge = memory ? createWasmMemoryBridge(memory) : null
  const canvasRegistry = options.canvases instanceof Map ? options.canvases : new Map()
  const surfaces = new Map()
  const images = new Map()
  let nextSlotId = 1
  let nextImageTicket = 1
  const offscreenTickets = new Map()
  let nextOffscreenTicket = 1
  let sharedGpuReady = null
  let resolvedGpuPipe = null
  let gpuEpoch = 0
  let unrecoveredLossEpoch = -1
  let lastDevice = null
  let activeRecoveryTx = null
  let resizingSurface = null
  let disposed = false

  function queryCapabilities() {
    return detectBrowserCapabilities(env)
  }

  const clampPx = (v, d, l) => Math.max(1, Math.min(l, snapPhysicalPx(v, d)))
  const isPosDims = (w, h, d) => fin(w) && fin(h) && fin(d) && w > 0 && h > 0 && d > 0
  const isPipeCurrent = (pipe, ep) => !disposed && !!pipe && ep === gpuEpoch && resolvedGpuPipe === pipe && lastDevice === pipe.device
  const isTxCurrent = (tx, pipe = null) => {
    if (disposed || !tx || tx.e !== gpuEpoch) return false
    if (tx.reuseExisting) {
      const targetPipe = pipe ?? tx.p
      return !activeRecoveryTx && tx.p === targetPipe && isPipeCurrent(targetPipe, tx.e)
    }
    return activeRecoveryTx === tx && (!pipe || (tx.p === pipe && isPipeCurrent(pipe, tx.e)))
  }
  const canJoinRecoveryTx = (tx, slotId = null) => !disposed && !!tx && activeRecoveryTx === tx && tx.e === gpuEpoch && !tx.done && !tx.failed && (slotId == null || !tx.g.has(slotId))

  function markRecoveryTxFailed(tx) {
    if (!tx) return
    tx.failed = true
    if (tx.pending === 0) {
      tx.done = true
      if (activeRecoveryTx === tx) activeRecoveryTx = null
    }
  }

  function finishSurfaceRecoveryTx(tx, failed = false) {
    if (!tx) return
    if (failed) tx.failed = true
    if (tx.pending > 0) tx.pending--
    if (tx.pending === 0) {
      tx.done = true
      if (activeRecoveryTx === tx) activeRecoveryTx = null
    }
  }

  function acquireGpuStage(check, tx = null) {
    const dp = (async () => {
      if (disposed || !env?.navigator?.gpu) {
        markRecoveryTxFailed(tx)
        return null
      }
      let dev = null
      try { dev = await getSharedGpuDevice(env) } catch {}
      if (!dev || !check()) {
        markRecoveryTxFailed(tx)
        return null
      }
      lastDevice = dev
      if (tx) tx.d = dev
      return dev
    })()
    const pr = (async () => {
      const dev = await dp
      if (!dev || !check() || lastDevice !== dev) {
        markRecoveryTxFailed(tx)
        return null
      }
      let pipe = null
      try { pipe = await prewarmWebGpuSdfPipeline(env, dev) } catch {}
      if (!pipe || !check() || lastDevice !== dev) {
        markRecoveryTxFailed(tx)
        return null
      }
      resolvedGpuPipe = pipe
      if (tx) { tx.p = pipe; sharedGpuReady = Promise.resolve(pipe) }
      return pipe
    })()
    return { dp, pr }
  }

  async function initGpuBackend() {
    if (disposed || !env?.navigator?.gpu) return null
    if (!sharedGpuReady) {
      const ep = gpuEpoch
      let pending
      pending = acquireGpuStage(() => !disposed && ep === gpuEpoch).pr.then(pipe => {
        if (!pipe && sharedGpuReady === pending) sharedGpuReady = null
        return pipe
      })
      sharedGpuReady = pending
    }
    return sharedGpuReady
  }

  function startManagerRecoveryTransaction(failedDevice = null, reuseCurrentEpoch = false) {
    if (!reuseCurrentEpoch) gpuEpoch++
    unrecoveredLossEpoch = -1
    if (failedDevice) handledLostDevices.add(failedDevice)
    resetSharedGpuDevice(failedDevice ?? lastDevice)
    sharedGpuReady = resolvedGpuPipe = null
    if (!failedDevice || lastDevice === failedDevice) lastDevice = null
    const tx = { e: gpuEpoch, d: null, p: null, g: new Set(), pending: 0, done: false, failed: false }
    activeRecoveryTx = tx
    const st = acquireGpuStage(() => isTxCurrent(tx), tx)
    tx.dp = st.dp
    tx.pr = st.pr
    return tx
  }

  // Trigger pipeline prewarm asynchronously if requested
  if (options.prewarm !== false && env?.navigator?.gpu) {
    initGpuBackend()
  }

  const handledLostDevices = new WeakSet()

  function handleGpuDeviceFailure(lostDev, triggerSurface = null) {
    if (disposed) return
    if (lostDev && handledLostDevices.has(lostDev)) {
      const stale = Array.from(surfaces.values()).filter(
        s => s.phase !== Phase.Destroyed && s.gpu?.device === lostDev
      )
      const auto = options.autoRecover !== false
      const joinTx = auto && canJoinRecoveryTx(activeRecoveryTx) ? activeRecoveryTx : null
      for (const s of stale) {
        if (auto) {
          beginSurfaceRecovery(s.handle, joinTx)?.promise.catch(() => {})
        } else {
          releaseSurfaceGpu(s)
          s.phase = Phase.DeviceLost
          s.needsFullRepaint = true
        }
      }
      return
    }
    const txAffected = !!activeRecoveryTx && (!lostDev || activeRecoveryTx.d === lostDev || !activeRecoveryTx.d)
    const affected = Array.from(surfaces.values()).filter(
      s => s.phase !== Phase.Destroyed && (
        (triggerSurface && s === triggerSurface) ||
        (!lostDev && !triggerSurface) ||
        (!!lostDev && s.gpu?.device === lostDev) ||
        (txAffected && activeRecoveryTx.g.has(s.slotId))
      )
    )
    const matchesManager = !lostDev ||
      lastDevice === lostDev ||
      resolvedGpuPipe?.device === lostDev ||
      activeRecoveryTx?.d === lostDev
    if (!matchesManager && affected.length === 0) return

    if (lostDev) handledLostDevices.add(lostDev)

    const auto = options.autoRecover !== false
    const canRecoverGpu = auto && affected.some(
      s => s.preferredBackend !== Backend.Canvas2dFallback && !s.ctx2d && !!env?.navigator?.gpu
    )
    const sharedTx = canRecoverGpu
      ? startManagerRecoveryTransaction(lostDev)
      : null
    if (!sharedTx) {
      gpuEpoch++
      unrecoveredLossEpoch = gpuEpoch
      resetSharedGpuDevice(lostDev ?? lastDevice)
      sharedGpuReady = resolvedGpuPipe = activeRecoveryTx = null
      if (!lostDev || lastDevice === lostDev) lastDevice = null
    }
    for (const s of affected) {
      s.phase = Phase.DeviceLost
      s.needsFullRepaint = true
      if (auto) {
        beginSurfaceRecovery(s.handle, sharedTx)?.promise.catch(() => {})
      } else {
        releaseSurfaceGpu(s)
      }
    }
  }

  const unsubLost = onSharedGpuDeviceLost((info, lostDev) => {
    handleGpuDeviceFailure(lostDev)
  })

  function lookupSurface(handle) {
    const { generation, slotId } = unpackSurfaceHandle(handle)
    const s = surfaces.get(slotId)
    if (!s || s.phase === Phase.Destroyed || s.generation !== generation) return null
    return s
  }

  function createBackingTexture(device, format, width, height) {
    if (typeof device?.createTexture !== 'function') {
      return { backingTexture: null, backingView: null, backingWidth: 0, backingHeight: 0 }
    }
    const TexUsage = getTexUsage(env)
    const w = Math.max(1, width), h = Math.max(1, height)
    const texture = device.createTexture({
      size: { width: w, height: h, depthOrArrayLayers: 1 },
      format,
      usage: (TexUsage.RENDER_ATTACHMENT ?? 16) | (TexUsage.COPY_SRC ?? 1) | (TexUsage.COPY_DST ?? 2),
    })
    return { backingTexture: texture, backingView: texture.createView(), backingWidth: w, backingHeight: h }
  }

  function applyBackingSize(s, logicalW, logicalH, dpr) {
    const limit = s.gpu?.device?.limits?.maxTextureDimension2D ?? 8192
    const safeDpr = Math.max(0.25, Number(dpr) || 1)
    const nextPixelWidth = clampPx(logicalW, safeDpr, limit)
    const nextPixelHeight = clampPx(logicalH, safeDpr, limit)
    const canvasMatches = !s.canvas || (s.canvas.width === nextPixelWidth && s.canvas.height === nextPixelHeight)
    const backingMatches = !s.gpu || (s.gpu.backingWidth === nextPixelWidth && s.gpu.backingHeight === nextPixelHeight)
    if (
      s.logicalW === logicalW &&
      s.logicalH === logicalH &&
      s.dpr === safeDpr &&
      s.pixelWidth === nextPixelWidth &&
      s.pixelHeight === nextPixelHeight &&
      canvasMatches &&
      backingMatches
    ) {
      return false
    }
    resizingSurface = s
    try {
      s.logicalW = logicalW
      s.logicalH = logicalH
      s.dpr = safeDpr
      s.pixelWidth = nextPixelWidth
      s.pixelHeight = nextPixelHeight
      if (s.canvas) {
        if (s.canvas.width !== s.pixelWidth) s.canvas.width = s.pixelWidth
        if (s.canvas.height !== s.pixelHeight) s.canvas.height = s.pixelHeight
      }
      if (s.gpu && (s.gpu.backingWidth !== s.pixelWidth || s.gpu.backingHeight !== s.pixelHeight)) {
        safeDestroy(s.gpu.backingTexture)
        Object.assign(s.gpu, createBackingTexture(s.gpu.device, s.gpu.format, s.pixelWidth, s.pixelHeight))
      }
      s.resizeEpoch++
      s.needsFullRepaint = true
      return true
    } finally {
      resizingSurface = null
    }
  }

  const makeBindGroup = (d, l, g, i, a, s, gs) => d.createBindGroup({ layout: l, entries: [{ binding: 0, resource: { buffer: g } }, { binding: 1, resource: { buffer: i } }, { binding: 2, resource: a }, { binding: 3, resource: s }, { binding: 4, resource: { buffer: gs } }] })

  function bindGpuResourcesToSurface(s, pipe, expectedEpoch = gpuEpoch) {
    if (!isPipeCurrent(pipe, expectedEpoch)) return false
    const { device, format, bindGroupLayout, pipeline, sampler } = pipe
    const context = s.canvas?.getContext?.('webgpu')
    if (!context) return false
    let globalsBuffer = null
    let instanceBuffer = null
    let gradStopBuffer = null
    let atlas = null
    let backing = null
    const cleanup = () => {
      try { context.unconfigure?.() } catch {}
      safeDestroy(globalsBuffer)
      safeDestroy(instanceBuffer)
      safeDestroy(gradStopBuffer)
      safeDestroy(atlas)
      safeDestroy(backing?.backingTexture)
    }
    try {
      const TexUsage = getTexUsage(env)
      context.configure({
        device, format, alphaMode: 'premultiplied',
        usage: (TexUsage.RENDER_ATTACHMENT ?? 16) | (TexUsage.COPY_DST ?? 2),
      })
      const BufUsage = getBufUsage(env)
      globalsBuffer = device.createBuffer({
        size: 32,
        usage: BufUsage.UNIFORM | BufUsage.COPY_DST,
      })
      const instanceCapacity = 1024
      instanceBuffer = device.createBuffer({
        size: instanceCapacity * SDF_INSTANCE_BYTES,
        usage: BufUsage.STORAGE | BufUsage.COPY_DST,
      })
      gradStopBuffer = device.createBuffer({
        size: SDF_MAX_GRAD_STOPS * SDF_GRAD_STOP_FLOATS * 4,
        usage: BufUsage.STORAGE | BufUsage.COPY_DST,
      })
      atlas = createZeroCopyVectorAtlas(device, env, options.atlasSize ?? 1024)
      const limit = device?.limits?.maxTextureDimension2D ?? 8192
      const safeDpr = Math.max(0.25, Number(s.dpr) || 1)
      const clampedW = clampPx(s.logicalW, safeDpr, limit)
      const clampedH = clampPx(s.logicalH, safeDpr, limit)
      backing = createBackingTexture(device, format, clampedW, clampedH)
      const clearPipeline = getOrCreateDamageClearPipeline(device, format)
      const bindGroup = makeBindGroup(device, bindGroupLayout, globalsBuffer, instanceBuffer, atlas.view, sampler, gradStopBuffer)
      if (!isPipeCurrent(pipe, expectedEpoch)) { cleanup(); return false }
      s.gpu = {
        device, format, context, bindGroupLayout, pipeline, clearPipeline, sampler,
        globalsBuffer, instanceBuffer, instanceCapacity,
        gradStopBuffer, gradStopCapacity: SDF_MAX_GRAD_STOPS,
        atlas, bindGroup,
        ...backing,
      }
      s.lastGpuDevice = device
      s.ctx2d = null
      s.backend = Backend.WebGpuSdfPrimary
      return true
    } catch {
      cleanup()
      return false
    }
  }

  function bindCanvas2dToSurface(s) {
    const ctx2d = s.canvas?.getContext?.('2d') ?? null
    s.ctx2d = ctx2d
    s.gpu = null
    s.backend = ctx2d ? Backend.Canvas2dFallback : Backend.Unavailable
    return !!ctx2d
  }

  function makeSurfaceState(canvas, preferredBackend, logicalW, logicalH, dpr) {
    const slotId = nextSlotId++
    const generation = 1
    return {
      slotId, generation, handle: packSurfaceHandle(generation, slotId), canvas, preferredBackend,
      phase: Phase.Created, backend: Backend.Unavailable,
      logicalW, logicalH, dpr,
      pixelWidth: snapPhysicalPx(logicalW, dpr), pixelHeight: snapPhysicalPx(logicalH, dpr),
      resizeEpoch: 0, needsFullRepaint: true, gpu: null, lastGpuDevice: null, ctx2d: null, customLayers: [],
      pendingOps: null, pendingDamage: null, pendingScrollBlit: null, lastOps: null, lastInstances: [],
      ringOriginYPx: 0, ringBandY0Px: 0, ringBandY1Px: 0,
      monoGridInstances: [], monoGridRowCache: new Map(), monoGridMeta: null,
      stats: {
        submissions: 0, drawCalls: 0, skippedStaticFrames: 0, recoveries: 0,
        complexAtlasUploads: 0, atlasOverflowCount: 0, atlasEvictions: 0, frameBudgetWarnings: 0,
      },
      resizeObserver: null,
    }
  }

  async function createSurfaceAsync({ canvas, canvasDomSlot = 0, logicalW, logicalH, dpr = 1, preferredBackend = 0 }) {
    if (disposed) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
    const el = canvas ?? canvasRegistry.get(canvasDomSlot)
    if (!el || !isPosDims(logicalW, logicalH, dpr)) {
      return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, handle: 0n }
    }
    const s = makeSurfaceState(el, preferredBackend, logicalW, logicalH, dpr)
    const { slotId, handle } = s

    let bound = false
    if (preferredBackend !== Backend.Canvas2dFallback && env?.navigator?.gpu) {
      const pipe = await initGpuBackend()
      if (disposed) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n }
      if (pipe) bound = bindGpuResourcesToSurface(s, pipe)
    }
    if (!bound) {
      bound = bindCanvas2dToSurface(s)
    }
    if (!bound) {
      return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED, handle: 0n }
    }

    s.phase = Phase.Active
    applyBackingSize(s, logicalW, logicalH, dpr)

    if (typeof env?.ResizeObserver === 'function' && el && typeof el === 'object') {
      try {
        s.resizeObserver = new env.ResizeObserver((entries) => {
          if (resizingSurface === s) return
          for (const entry of entries) {
            if (entry.target !== el || s.phase === Phase.Destroyed) continue
            const cr = entry.contentRect
            if (cr && fin(cr.width) && fin(cr.height) && cr.width > 0 && cr.height > 0) {
              const rawDpr = env?.window?.devicePixelRatio ?? env?.devicePixelRatio
              const curDpr = fin(rawDpr) && rawDpr > 0 ? rawDpr : s.dpr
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
    if (s.gpu.device) s.lastGpuDevice = s.gpu.device
    try { s.gpu.context?.unconfigure?.() } catch {}
    safeDestroy(s.gpu.globalsBuffer)
    safeDestroy(s.gpu.instanceBuffer)
    safeDestroy(s.gpu.gradStopBuffer)
    safeDestroy(s.gpu.atlas)
    safeDestroy(s.gpu.backingTexture)
    for (const layer of s.customLayers) {
      safeDestroy(layer.gpuLayer)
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
      s.phase !== Phase.Destroyed &&
      s.generation === targetGen
  }

  function destroyRebuiltLayers(layers) {
    for (const item of layers) {
      safeDestroy(item.gpuLayer)
    }
  }

  async function completeSurfaceRecoveryAsync(s, targetGen, tx) {
    const recErr = (code) => ({ ok: false, code, handle: 0n })
    const stillValid = (pipe = null) => isSurfaceCurrent(s, targetGen) && (!tx || isTxCurrent(tx, pipe))
    let txFailed = false
    try {
      let bound = false
      if (tx) {
        const device = await tx.dp
        if (!isSurfaceCurrent(s, targetGen)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
        if (!isTxCurrent(tx)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
        const pipe = device ? await tx.pr : null
        if (!isSurfaceCurrent(s, targetGen)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
        if (!isTxCurrent(tx)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
        if (!pipe) txFailed = true
        if (pipe && isTxCurrent(tx, pipe)) {
          const rebuiltLayers = []
          for (const layer of s.customLayers.slice()) {
            let gpuLayer = null
            try {
              gpuLayer = await createCustomShaderLayer(pipe.device, pipe.format, layer.source, layer.uniforms, env)
            } catch {
              destroyRebuiltLayers(rebuiltLayers)
              return recErr(stillValid(pipe) ? WEB_PAL_ERR_DEVICE_LOST : WEB_PAL_ERR_STALE_HANDLE)
            }
            if (!stillValid(pipe)) {
              safeDestroy(gpuLayer)
              destroyRebuiltLayers(rebuiltLayers)
              return recErr(WEB_PAL_ERR_STALE_HANDLE)
            }
            rebuiltLayers.push({ layer, gpuLayer })
          }
          if (stillValid(pipe) && (bound = bindGpuResourcesToSurface(s, pipe, tx.e))) {
            for (const item of rebuiltLayers) {
              if (s.customLayers.includes(item.layer)) item.layer.gpuLayer = item.gpuLayer
              else safeDestroy(item.gpuLayer)
            }
          } else {
            destroyRebuiltLayers(rebuiltLayers)
            if (!stillValid(pipe)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
          }
        }
      }
      if (!isSurfaceCurrent(s, targetGen)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
      if (tx && !isTxCurrent(tx)) return recErr(WEB_PAL_ERR_STALE_HANDLE)
      if (!bound) bound = bindCanvas2dToSurface(s)
      if (!bound) return recErr(WEB_PAL_ERR_DEVICE_LOST)

      applyBackingSize(s, s.logicalW, s.logicalH, s.dpr)
      s.phase = Phase.Active

      // Replay last retained tape with full damage within 1 frame (zero black screen)
      let recoveryReceipt = null
      if (s.lastOps) {
        s.pendingOps = s.lastOps
        s.pendingDamage = [{ x: 0, y: 0, w: s.pixelWidth, h: s.pixelHeight }]
        recoveryReceipt = presentFrame(s.handle, BigInt(s.resizeEpoch), null, null, true)
        if (recoveryReceipt.code === WEB_PAL_ERR_DEVICE_LOST) {
          if (bindCanvas2dToSurface(s)) {
            applyBackingSize(s, s.logicalW, s.logicalH, s.dpr)
            s.phase = Phase.Active
            s.pendingOps = s.lastOps
            s.pendingDamage = [{ x: 0, y: 0, w: s.pixelWidth, h: s.pixelHeight }]
            recoveryReceipt = presentFrame(s.handle, BigInt(s.resizeEpoch), null, null, true)
          }
        }
        if (recoveryReceipt.status !== Present.Presented) {
          const recoveryCode = recoveryReceipt.code ?? WEB_PAL_ERR_DEVICE_LOST
          s.needsFullRepaint = true
          if (recoveryCode !== WEB_PAL_ERR_EXCEEDS_LIMIT) {
            s.phase = Phase.DeviceLost
            if (recoveryCode === WEB_PAL_ERR_DEVICE_LOST) txFailed = true
          }
          return recErr(recoveryCode)
        }
      }
      s.stats.recoveries++
      return { ok: true, code: WEB_PAL_OK, handle: s.handle, phase: s.phase, receipt: recoveryReceipt }
    } finally {
      finishSurfaceRecoveryTx(tx, txFailed)
    }
  }

  function beginSurfaceRecovery(handle, sharedTx = null) {
    if (disposed) return null
    const s = lookupSurface(handle)
    if (!s) return null
    const prevDev = s.gpu?.device ?? null
    const lostDev = prevDev ?? s.lastGpuDevice ?? null
    s.phase = Phase.DeviceLost
    releaseSurfaceGpu(s)
    s.generation++
    const targetGen = s.generation
    const nextHandle = packSurfaceHandle(targetGen, s.slotId)
    s.handle = nextHandle
    s.needsFullRepaint = true
    let tx = null
    const canUseGpu = s.preferredBackend !== Backend.Canvas2dFallback && !s.ctx2d && !!env?.navigator?.gpu
    if (canUseGpu) {
      if (canJoinRecoveryTx(sharedTx, s.slotId)) {
        tx = sharedTx
      } else if (canJoinRecoveryTx(activeRecoveryTx, s.slotId)) {
        tx = activeRecoveryTx
      } else if (
        !activeRecoveryTx &&
        isPipeCurrent(resolvedGpuPipe, gpuEpoch) &&
        lostDev &&
        resolvedGpuPipe.device !== lostDev &&
        !handledLostDevices.has(resolvedGpuPipe.device)
      ) {
        const readyPipe = resolvedGpuPipe
        tx = {
          e: gpuEpoch,
          d: readyPipe.device,
          p: readyPipe,
          g: new Set(),
          pending: 0,
          done: false,
          failed: false,
          reuseExisting: true,
          dp: Promise.resolve(readyPipe.device),
          pr: Promise.resolve(readyPipe),
        }
      } else {
        const reuseEpoch = !activeRecoveryTx && unrecoveredLossEpoch === gpuEpoch
        tx = startManagerRecoveryTransaction(prevDev ?? lastDevice ?? lostDev, reuseEpoch)
      }
      if (lostDev) handledLostDevices.add(lostDev)
      tx.g.add(s.slotId)
      tx.pending++
    }
    const promise = completeSurfaceRecoveryAsync(s, targetGen, tx)
    return { handle: nextHandle, promise, tx }
  }

  function recoverSurfaceAsync(handle) {
    const tx = beginSurfaceRecovery(handle)
    if (!tx) return Promise.resolve({ ok: false, code: WEB_PAL_ERR_STALE_HANDLE, handle: 0n })
    return tx.promise
  }

  function snapshotOffscreenReplayInput(
    width, height, stride, tapePtr, tapeLen,
    slotsPtr = 0, slotCount = 0, clipPtr = 0, clipCount = 0, clearClips = true,
  ) {
    if (!memBridge || !env?.navigator?.gpu || !resolvedGpuPipe || typeof env.OffscreenCanvas !== 'function') {
      return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED, input: null }
    }
    if (!Number.isInteger(width) || !Number.isInteger(height) || width <= 0 || height <= 0 ||
        !Number.isInteger(stride) || stride < width * 4 || !Number.isInteger(tapeLen) || tapeLen <= 0 ||
        !isNonNegInt(slotCount) || !isNonNegInt(clipCount)) {
      return { ok: false, code: WEB_PAL_ERR_INVALID_ARG, input: null }
    }
    const tapeCopy = memBridge.readBytesCopy(tapePtr, tapeLen)
    if (!tapeCopy.ok) return { ok: false, code: tapeCopy.code, input: null }
    const slotsCopy = slotCount > 0 ? memBridge.readF32ArrayCopy(slotsPtr, slotCount) : { ok: true, values: null }
    if (!slotsCopy.ok) return { ok: false, code: slotsCopy.code, input: null }
    const clipsCopy = clipCount > 0 ? memBridge.readF32ArrayCopy(clipPtr, clipCount * 4) : { ok: true, values: null }
    if (!clipsCopy.ok) return { ok: false, code: clipsCopy.code, input: null }
    if (slotCount > 0 || clipCount > 0 || clearClips === false || clearClips === 0) {
      return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED, input: null }
    }
    return {
      ok: true,
      code: WEB_PAL_OK,
      input: {
        width,
        height,
        stride,
        tapeBytes: tapeCopy.bytes,
        slots: slotsCopy.values,
        clipRects: clipsCopy.values,
        clearClips: Boolean(clearClips),
      },
    }
  }

  async function replayGpuOffscreenReadback(input) {
    if (!input || !env?.navigator?.gpu || !resolvedGpuPipe) {
      return { ok: false, rgba: null }
    }
    const { width, height, tapeBytes, slots, clipRects, clearClips } = input
    if (!(tapeBytes instanceof Uint8Array) || tapeBytes.byteLength === 0) {
      return { ok: false, rgba: null }
    }
    if ((slots && slots.length > 0) || (clipRects && clipRects.length > 0) || !clearClips) {
      return { ok: false, rgba: null }
    }
    const Canvas = env.OffscreenCanvas
    if (typeof Canvas !== 'function') return { ok: false, rgba: null }
    let handle = 0n
    try {
      const canvas = new Canvas(width, height)
      const created = await createSurfaceAsync({
        canvas, logicalW: width, logicalH: height, dpr: 1,
        preferredBackend: Backend.WebGpuSdfPrimary,
      })
      if (!created?.ok || !created.handle) return { ok: false, rgba: null }
      handle = created.handle
      const { decodeOffscreenRtp2 } = await import('./kova-ui-offscreen.mjs')
      const tapeOps = decodeOffscreenRtp2(tapeBytes)
      if (!tapeOps) return { ok: false, rgba: null }
      const surface = lookupSurface(handle)
      if (!surface?.gpu || surface.backend !== Backend.WebGpuSdfPrimary) return { ok: false, rgba: null }
      submitDecodedTape(handle, 1n, tapeOps, [{ x: 0, y: 0, w: width, h: height }])
      const receipt = presentFrame(handle, 1n)
      if (receipt.code !== WEB_PAL_OK) return { ok: false, rgba: null }
      await surface.gpu.device.queue?.onSubmittedWorkDone?.()
      const rgba = await readbackWebGpuTextureRgba(surface.gpu.device, surface.gpu.backingTexture, width, height)
      return rgba ? { ok: true, rgba } : { ok: false, rgba: null }
    } catch {
      return { ok: false, rgba: null }
    } finally {
      if (handle) destroySurface(handle)
    }
  }

  function copyOffscreenReadback(rec) {
    if (!rec?.rgba || !memBridge) return false
    if (rec.stride === rec.width * 4) {
      return memBridge.writeBytes(rec.rgbaPtr, rec.rgba, rec.rgba.byteLength).ok
    }
    const packed = new Uint8Array(rec.stride * rec.height)
    for (let y = 0; y < rec.height; y++) {
      packed.set(rec.rgba.subarray(y * rec.width * 4, (y + 1) * rec.width * 4), y * rec.stride)
    }
    return memBridge.writeBytes(rec.rgbaPtr, packed, packed.byteLength).ok
  }

  async function replayGpuOffscreenRgbaViaTicket(...args) {
    const ticket = webPalImports.web_pal_gpu_offscreen_replay_rgba_ticket(...args)
    if (!ticket) return false
    let status = webPalImports.web_pal_gpu_offscreen_poll(ticket)
    while (status === WEB_PAL_PENDING) {
      await new Promise(resolve => setTimeout(resolve, 0))
      status = webPalImports.web_pal_gpu_offscreen_poll(ticket)
    }
    return status === WEB_PAL_OK
  }

  function submitDecodedTape(handle, frameId, ops, damageRects = null, scrollBlit = null) {
    const s = lookupSurface(handle)
    if (!s) return { ok: false, code: WEB_PAL_ERR_STALE_HANDLE }
    if (s.phase === Phase.DeviceLost) return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST }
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
    if (s.phase === Phase.DeviceLost) return { ok: false, code: WEB_PAL_ERR_DEVICE_LOST, receipt: null }
    const dirtyRows = batch.dirtyRows ?? []
    const deltaRows = scroll?.scrollDeltaRows ?? 0
    if (!batch.fullClear && !s.needsFullRepaint && dirtyRows.length === 0 && deltaRows === 0) {
      s.stats.skippedStaticFrames++
      return {
        ok: true,
        code: WEB_PAL_OK,
        receipt: {
          frameId, generation: s.generation, status: Present.Presented,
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
        uvRect: Z4,
        gradVec: Z4,
        extra: [1, 1, row, 0],
        radii: Z4,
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
    const BufUsage = getBufUsage(env)
    gpu.instanceBuffer?.destroy?.()
    gpu.instanceBuffer = gpu.device.createBuffer({
      size: nextCap * SDF_INSTANCE_BYTES,
      usage: BufUsage.STORAGE | BufUsage.COPY_DST,
    })
    gpu.instanceCapacity = nextCap
    gpu.bindGroup = makeBindGroup(gpu.device, gpu.bindGroupLayout, gpu.globalsBuffer, gpu.instanceBuffer, gpu.atlas.view, gpu.sampler, gpu.gradStopBuffer)
  }

  function ensureGradientStopBufferCapacity(gpu, count) {
    if (count <= gpu.gradStopCapacity) return
    const nextCap = Math.max(count, gpu.gradStopCapacity * 2)
    const BufUsage = getBufUsage(env)
    gpu.gradStopBuffer?.destroy?.()
    gpu.gradStopBuffer = gpu.device.createBuffer({
      size: nextCap * SDF_GRAD_STOP_FLOATS * 4,
      usage: BufUsage.STORAGE | BufUsage.COPY_DST,
    })
    gpu.gradStopCapacity = nextCap
    gpu.bindGroup = makeBindGroup(gpu.device, gpu.bindGroupLayout, gpu.globalsBuffer, gpu.instanceBuffer, gpu.atlas.view, gpu.sampler, gpu.gradStopBuffer)
  }

  function presentFrame(handle, frameId = 0n, explicitInstances = null, fallbackFullInstances = null, isRecoveryReplay = false) {
    const frameStartMs = typeof env?.performance?.now === 'function' ? env.performance.now() : Date.now()
    const frameTiming = () => {
      const frameTimeMs = Math.max(0, (typeof env?.performance?.now === 'function' ? env.performance.now() : Date.now()) - frameStartMs)
      return { frameTimeMs, frameBudgetMs: 2.0, frameBudgetWarning: frameTimeMs > 2.0 }
    }
    const drop = (code, generation = 0, backend, extra) => ({
      frameId, generation, status: Present.Dropped, code, backend,
      drawCalls: 0, submissions: 0, skippedStatic: false, ...frameTiming(), ...extra,
    })
    const s = lookupSurface(handle)
    if (!s) return drop(WEB_PAL_ERR_STALE_HANDLE)
    if (s.phase === Phase.DeviceLost) return drop(WEB_PAL_ERR_DEVICE_LOST, s.generation)

    const hasDamage = s.needsFullRepaint ||
      s.pendingDamage === null ||
      (Array.isArray(s.pendingDamage) && s.pendingDamage.length > 0) ||
      !!s.pendingScrollBlit

    // Static unchanged frame: 0 draw calls, 0 submissions
    if (!hasDamage && !explicitInstances?.length) {
      s.stats.skippedStaticFrames++
      return {
        frameId, generation: s.generation, status: Present.Presented,
        code: WEB_PAL_OK, backend: s.backend, drawCalls: 0, submissions: 0, skippedStatic: true,
        ...frameTiming(),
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

    if (s.backend === Backend.WebGpuSdfPrimary && s.gpu) {
      const tempResources = []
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
        let drawCommands = null
        let hasMaskGroups = false
        let gradientStops = []
        if (!instances) {
          gpu.atlas.beginFrame?.()
          const built = buildSdfInstancesFromTape(s.pendingOps ?? [], s.logicalW, s.logicalH, s.dpr, gpu.atlas)
          s.stats.complexAtlasUploads = gpu.atlas.uploadCount
          s.stats.atlasOverflowCount = gpu.atlas.overflowCount
          s.stats.atlasEvictions = gpu.atlas.evictionCount
          if (built.atlasOverflow) return drop(WEB_PAL_ERR_EXCEEDS_LIMIT, s.generation, s.backend, {
            atlasOverflow: true, atlasOverflowCount: gpu.atlas.overflowCount, atlasEvictions: gpu.atlas.evictionCount,
          })
          instances = built.instances
          drawCommands = built.commands
          hasMaskGroups = built.hasMaskGroups
          gradientStops = built.gradientStops
        }
        s.lastInstances = instances
        if (instances.length > 0) {
          ensureInstanceBufferCapacity(gpu, instances.length)
          const needed = instances.length * SDF_INSTANCE_FLOATS
          if (!gpu.instanceScratch || gpu.instanceScratch.length < needed) {
            gpu.instanceScratch = new Float32Array(Math.max(needed, gpu.instanceCapacity * SDF_INSTANCE_FLOATS))
          }
          const packed = packInstancesToFloat32(instances, gpu.instanceScratch)
          gpu.device.queue.writeBuffer(gpu.instanceBuffer, 0, packed)
        }
        ensureGradientStopBufferCapacity(gpu, gradientStops.length)
        if (gradientStops.length > 0) {
          gpu.device.queue.writeBuffer(gpu.gradStopBuffer, 0, packGradientStopsToFloat32(gradientStops))
        }
        const globals = gpu.globalsScratch ?? (gpu.globalsScratch = new Float32Array(8))
        globals[0] = s.pixelWidth; globals[1] = s.pixelHeight; globals[2] = s.dpr; globals[3] = s.ringOriginYPx
        globals[4] = s.ringBandY0Px; globals[5] = s.ringBandY1Px; globals[6] = gpu.atlas.size; globals[7] = gpu.atlas.size
        gpu.device.queue.writeBuffer(gpu.globalsBuffer, 0, globals)

        const effectiveDamage = canRetainBacking ? damageRects : [fullViewportRect]
        const validDamages = normalizeDisjointDamageRects(effectiveDamage, s.pixelWidth, s.pixelHeight)
        const targetView = canRetainBacking ? gpu.backingView : currentTexture.createView()
        const loadOp = canRetainBacking ? (s.needsFullRepaint ? 'clear' : 'load') : 'clear'
        const needDamageClear = canRetainBacking && !s.needsFullRepaint
        const clearPipeline = needDamageClear
          ? (gpu.clearPipeline ?? (gpu.clearPipeline = getOrCreateDamageClearPipeline(gpu.device, gpu.format)))
          : null

        let drawCalls = 0
        const activeCustomLayers = s.customLayers.filter(layer => !!layer.gpuLayer)
        const drawCustom = (p) => {
          for (const layer of activeCustomLayers) {
            if (layer.gpuLayer.renderIntoPass(p, s.logicalW, s.logicalH, Number(frameId) * 0.016, s.dpr, layer.clipRect, s.pixelWidth, s.pixelHeight) !== false) drawCalls++
          }
        }

        if (!hasMaskGroups) {
          const pass = encoder.beginRenderPass({
            colorAttachments: [{
              view: targetView,
              clearValue: Z4,
              loadOp,
              storeOp: 'store',
            }],
          })
          if (!clearPipeline && instances.length > 0) {
            pass.setPipeline(gpu.pipeline)
            pass.setBindGroup(0, gpu.bindGroup)
          }
          for (const d of validDamages) {
            if (clearPipeline) {
              pass.setScissorRect?.(d.x, d.y, d.w, d.h)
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
              pass.setScissorRect?.(d.x, d.y, d.w, d.h)
              pass.draw(6, instances.length, 0, 0)
              drawCalls++
            }
          }
          if (!canRetainBacking) drawCustom(pass)
          pass.end()
        } else {
          const TexUsage = getTexUsage(env)
          const BufUsage = getBufUsage(env)
          const maskPipe = gpu.maskPipeline ?? (gpu.maskPipeline = getOrCreateMaskCompositePipeline(gpu.device, gpu.format, env))
          const targetStack = [{ view: targetView, isRoot: true }]
          let pass = encoder.beginRenderPass({
            colorAttachments: [{ view: targetView, clearValue: Z4, loadOp, storeOp: 'store' }],
          })
          if (clearPipeline) {
            for (const d of validDamages) {
              pass.setScissorRect?.(d.x, d.y, d.w, d.h)
              pass.setPipeline(clearPipeline)
              pass.draw(3, 1, 0, 0)
              drawCalls++
            }
          }
          for (const cmd of drawCommands) {
            if (cmd.type === 'draw') {
              if (!pass) {
                const top = targetStack[targetStack.length - 1]
                pass = encoder.beginRenderPass({
                  colorAttachments: [{ view: top.view, clearValue: Z4, loadOp: 'load', storeOp: 'store' }],
                })
              }
              pass.setPipeline(gpu.pipeline)
              pass.setBindGroup(0, gpu.bindGroup)
              if (targetStack.length === 1) {
                for (const d of validDamages) {
                  pass.setScissorRect?.(d.x, d.y, d.w, d.h)
                  pass.draw(6, cmd.count, 0, cmd.start)
                  drawCalls++
                }
              } else {
                pass.setScissorRect?.(0, 0, s.pixelWidth, s.pixelHeight)
                pass.draw(6, cmd.count, 0, cmd.start)
                drawCalls++
              }
            } else if (cmd.type === 'pushMask') {
              if (pass) { pass.end(); pass = null }
              const maskTex = gpu.device.createTexture({
                size: { width: Math.max(1, s.pixelWidth), height: Math.max(1, s.pixelHeight), depthOrArrayLayers: 1 },
                format: gpu.format,
                usage: (TexUsage.RENDER_ATTACHMENT ?? 16) | (TexUsage.TEXTURE_BINDING ?? 4),
              })
              tempResources.push(maskTex)
              const maskView = maskTex.createView()
              targetStack.push({ view: maskView, tex: maskTex, isRoot: false })
              pass = encoder.beginRenderPass({
                colorAttachments: [{ view: maskView, clearValue: Z4, loadOp: 'clear', storeOp: 'store' }],
              })
            } else if (cmd.type === 'popMask') {
              if (pass) { pass.end(); pass = null }
              const popped = targetStack.pop()
              const parent = targetStack[targetStack.length - 1]
              pass = encoder.beginRenderPass({
                colorAttachments: [{ view: parent.view, clearValue: Z4, loadOp: 'load', storeOp: 'store' }],
              })
              if (maskPipe && popped) {
                const params = new Float32Array(268)
                params[0] = s.pixelWidth; params[1] = s.pixelHeight
                params[4] = cmd.mask.x0; params[5] = cmd.mask.y0
                params[6] = cmd.mask.x1; params[7] = cmd.mask.y1
                params.set(cmd.mask.clip, 8)
                for (let i = 0; i < 256; i++) {
                  params[12 + i] = evaluateLinearMaskAlpha(cmd.mask.stops, i / 255)
                }
                const maskBuf = gpu.device.createBuffer({
                  size: params.byteLength,
                  usage: (BufUsage.UNIFORM ?? 64) | (BufUsage.COPY_DST ?? 8),
                })
                tempResources.push(maskBuf)
                gpu.device.queue.writeBuffer(maskBuf, 0, params)
                const maskBg = gpu.device.createBindGroup({
                  layout: maskPipe.bindGroupLayout,
                  entries: [
                    { binding: 0, resource: { buffer: maskBuf } },
                    { binding: 1, resource: popped.view },
                    { binding: 2, resource: gpu.sampler },
                  ],
                })
                pass.setPipeline(maskPipe.pipeline)
                pass.setBindGroup(0, maskBg)
                if (targetStack.length === 1) {
                  for (const d of validDamages) {
                    pass.setScissorRect?.(d.x, d.y, d.w, d.h)
                    pass.draw(3, 1, 0, 0)
                    drawCalls++
                  }
                } else {
                  pass.setScissorRect?.(0, 0, s.pixelWidth, s.pixelHeight)
                  pass.draw(3, 1, 0, 0)
                  drawCalls++
                }
              }
            }
          }
          if (!pass && !canRetainBacking && activeCustomLayers.length > 0) {
            pass = encoder.beginRenderPass({
              colorAttachments: [{ view: targetView, clearValue: Z4, loadOp: 'load', storeOp: 'store' }],
            })
          }
          if (!canRetainBacking && pass) drawCustom(pass)
          if (pass) pass.end()
        }

        if (canRetainBacking) {
          encoder.copyTextureToTexture(
            { texture: gpu.backingTexture },
            { texture: currentTexture },
            { width: s.pixelWidth, height: s.pixelHeight, depthOrArrayLayers: 1 }
          )
          if (activeCustomLayers.length > 0) {
            const compositePass = encoder.beginRenderPass({
              colorAttachments: [{ view: currentTexture.createView(), clearValue: Z4, loadOp: 'load', storeOp: 'store' }],
            })
            drawCustom(compositePass)
            compositePass.end()
          }
        }
        gpu.device.queue.submit([encoder.finish()])
        s.stats.submissions++
        s.stats.drawCalls += drawCalls
        s.needsFullRepaint = false
        s.pendingScrollBlit = null
        const receiptTiming = frameTiming()
        if (receiptTiming.frameBudgetWarning) s.stats.frameBudgetWarnings++
        return {
          frameId, generation: s.generation, status: Present.Presented,
          code: WEB_PAL_OK, backend: s.backend, drawCalls, submissions: 1,
          instanceCount: instances.length, skippedStatic: false,
          atlasOverflowCount: gpu.atlas.overflowCount, atlasEvictions: gpu.atlas.evictionCount,
          ...receiptTiming,
        }
      } catch {
        if (isRecoveryReplay) {
          releaseSurfaceGpu(s)
          s.phase = Phase.DeviceLost
          s.needsFullRepaint = true
        } else {
          const failedDevice = s.gpu?.device ?? null
          handleGpuDeviceFailure(failedDevice, s)
        }
        return drop(WEB_PAL_ERR_DEVICE_LOST, s.generation, s.backend)
      } finally {
        for (const r of tempResources) safeDestroy(r)
      }
    }

    if (s.backend === Backend.Canvas2dFallback && s.ctx2d) {
      const res = replayTapeCanvas2d(s.ctx2d, s.pendingOps ?? [], s.pixelWidth, s.pixelHeight, s.dpr, damageRects, env)
      s.stats.submissions++
      s.stats.drawCalls += res.drawOps
      s.needsFullRepaint = false
      s.pendingScrollBlit = null
      return {
        frameId, generation: s.generation, status: Present.Presented,
        code: WEB_PAL_OK, backend: s.backend, drawCalls: res.drawOps, submissions: 1, skippedStatic: false,
      }
    }

    return drop(WEB_PAL_ERR_UNSUPPORTED, s.generation, s.backend)
  }

  async function attachCustomShaderLayer(handle, { source, uniforms = '', clipRect = null }) {
    const s = lookupSurface(handle)
    if (!s || !s.gpu) return { ok: false, code: WEB_PAL_ERR_UNSUPPORTED }
    const targetGen = s.generation
    const expectedDevice = s.gpu.device
    const gpuLayer = await createCustomShaderLayer(expectedDevice, s.gpu.format, source, uniforms, env)
    if (!isSurfaceCurrent(s, targetGen) || !s.gpu || s.gpu.device !== expectedDevice) {
      safeDestroy(gpuLayer)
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
    s.phase = Phase.Destroyed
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
      if (!el || !isPosDims(logicalW, logicalH, dpr)) return BigInt(WEB_PAL_ERR_INVALID_ARG)
      const s = makeSurfaceState(el, preferredBackend, logicalW, logicalH, dpr)
      const { slotId, handle } = s
      let bound = false
      if (preferredBackend !== Backend.Canvas2dFallback && resolvedGpuPipe) {
        bound = bindGpuResourcesToSurface(s, resolvedGpuPipe)
      }
      if (!bound) {
        bound = bindCanvas2dToSurface(s)
      }
      if (!bound) return BigInt(WEB_PAL_ERR_UNSUPPORTED)
      s.phase = Phase.Active
      applyBackingSize(s, logicalW, logicalH, dpr)
      surfaces.set(slotId, s)
      return handle
    },
    web_pal_surface_resize: (surfaceHandle, logicalW, logicalH, dpr) => {
      const s = lookupSurface(surfaceHandle)
      if (!s) return WEB_PAL_ERR_STALE_HANDLE
      if (!isPosDims(logicalW, logicalH, dpr)) return WEB_PAL_ERR_INVALID_ARG
      applyBackingSize(s, logicalW, logicalH, dpr)
      return WEB_PAL_OK
    },
    web_pal_gpu_offscreen_replay_rgba: (...args) => {
      // GPUBuffer.mapAsync is asynchronous. Keep the frame scratch in the
      // ticket record until a yielded poll observes completion.
      replayGpuOffscreenRgbaViaTicket(...args).catch(() => {})
      return WEB_PAL_PENDING
    },
    web_pal_gpu_offscreen_replay_rgba_ticket: (
      rgbaPtr, width, height, stride, tapePtr, tapeLen,
      slotsPtr = 0, slotCount = 0, clipPtr = 0, clipCount = 0, clearClips = true,
    ) => {
      if (disposed) return 0
      const snap = snapshotOffscreenReplayInput(
        width, height, stride, tapePtr, tapeLen,
        slotsPtr, slotCount, clipPtr, clipCount, clearClips,
      )
      const ticket = nextOffscreenTicket++
      const rec = {
        status: snap.ok ? WEB_PAL_PENDING : snap.code,
        rgbaPtr, width, height, stride, rgba: null,
      }
      offscreenTickets.set(ticket, rec)
      if (snap.ok) {
        replayGpuOffscreenReadback(snap.input).then(result => {
          if (disposed || offscreenTickets.get(ticket) !== rec) return
          rec.rgba = result.rgba
          rec.status = result.ok ? WEB_PAL_OK : WEB_PAL_ERR_INVALID_ARG
        }).catch(() => {
          if (disposed || offscreenTickets.get(ticket) !== rec) return
          rec.status = WEB_PAL_ERR_INVALID_ARG
        })
      }
      return ticket
    },
    web_pal_gpu_offscreen_poll: (ticket) => {
      const rec = offscreenTickets.get(ticket)
      if (!rec) return WEB_PAL_ERR_STALE_HANDLE
      if (rec.status === WEB_PAL_PENDING) return WEB_PAL_PENDING
      if (rec.status === WEB_PAL_OK && !copyOffscreenReadback(rec)) {
        rec.status = WEB_PAL_ERR_INVALID_ARG
      }
      offscreenTickets.delete(ticket)
      return rec.status
    },
    web_pal_gpu_offscreen_release: (ticket) => {
      if (!offscreenTickets.delete(ticket)) return WEB_PAL_ERR_STALE_HANDLE
      return WEB_PAL_OK
    },
    web_pal_surface_submit_tape: (
      surfaceHandle, frameId, tapePtr, tapeLen, slotsPtr, slotCount,
      damagePtr, damageCount, scrollBlitPtr, scrollBlitCount
    ) => {
      const s = lookupSurface(surfaceHandle)
      if (!s) return WEB_PAL_ERR_STALE_HANDLE
      if (s.phase === Phase.DeviceLost) return WEB_PAL_ERR_DEVICE_LOST
      if (!memBridge) return WEB_PAL_ERR_UNSUPPORTED
      if (!isNonNegInt(slotCount) || !isNonNegInt(damageCount) || (scrollBlitCount !== 0 && scrollBlitCount !== 1)) {
        return WEB_PAL_ERR_INVALID_ARG
      }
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
      const BlobCtor = env?.Blob ?? globalThis.Blob
      if (typeof env?.createImageBitmap !== 'function' || (!isUrl && typeof BlobCtor !== 'function') || (isUrl && typeof env?.fetch !== 'function')) {
        return WEB_PAL_ERR_UNSUPPORTED
      }
      let p
      if (isUrl) {
        const r = memBridge.readUtf8(srcPtr, srcLen)
        if (!r.ok) return r.code
        if (!r.text) return WEB_PAL_ERR_INVALID_ARG
        p = Promise.resolve().then(() => env.fetch(r.text)).then(resp => {
          if (!resp || resp.ok === false) throw 0
          return resp.blob()
        }).then(blob => env.createImageBitmap(blob))
      } else {
        const r = memBridge.readBytesCopy(srcPtr, srcLen)
        if (!r.ok) return r.code
        if (!r.bytes || r.bytes.byteLength === 0) return WEB_PAL_ERR_INVALID_ARG
        p = env.createImageBitmap(new BlobCtor([r.bytes]))
      }
      const ticket = nextImageTicket++
      const rec = { status: WEB_PAL_PENDING, width: 0, height: 0, textureId: ticket, bitmap: null, destroyed: false }
      images.set(ticket, rec)
      p.then(bmp => {
        if (disposed || rec.destroyed || images.get(ticket) !== rec) {
          safeClose(bmp)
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
      return ticket
    },
    web_pal_image_poll: (ticket, outMetaPtr, outMetaCap) => {
      const rec = images.get(ticket)
      if (!rec || rec.destroyed) return WEB_PAL_ERR_STALE_HANDLE
      if (rec.status !== WEB_PAL_OK) {
        if (rec.status !== WEB_PAL_PENDING) images.delete(ticket)
        return rec.status
      }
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
      safeClose(rec.bitmap)
      rec.bitmap = null
      images.delete(textureId)
      return WEB_PAL_OK
    },
  }

  const webGpuOffscreenImports = {
    web_gpu_offscreen_replay_rgba_ticket: (...args) =>
      webPalImports.web_pal_gpu_offscreen_replay_rgba_ticket(...args),
    web_gpu_offscreen_poll: (ticket) => webPalImports.web_pal_gpu_offscreen_poll(ticket),
    web_gpu_offscreen_release: (ticket) => {
      if (disposed) return WEB_PAL_ERR_STALE_HANDLE
      return webPalImports.web_pal_gpu_offscreen_release(ticket)
    },
  }

  return {
    queryCapabilities,
    prewarm: () => initGpuBackend(),
    createSurfaceAsync,
    resizeSurface: (handle, w, h, dpr) => webPalImports.web_pal_surface_resize(handle, w, h, dpr),
    submitDecodedTape,
    replayGpuOffscreenRgba: replayGpuOffscreenRgbaViaTicket,
    submitMonoGrid,
    presentFrame,
    recoverSurfaceAsync,
    attachCustomShaderLayer,
    destroySurface,
    getSurface: (handle) => lookupSurface(handle),
    webPalImports,
    webGpuOffscreenImports,
    wasmImportObject: {
      'kova:web_pal': webPalImports,
      'kova:web_gpu_offscreen': webGpuOffscreenImports,
    },
    get gpuEpoch() { return gpuEpoch },
    dispose() {
      if (disposed) return
      disposed = true
      gpuEpoch++
      unsubLost()
      sharedGpuReady = null
      resolvedGpuPipe = null
      activeRecoveryTx = null
      lastDevice = null
      for (const s of Array.from(surfaces.values())) destroySurface(s.handle)
      for (const [ticket, rec] of Array.from(images.entries())) {
        rec.destroyed = true
        safeClose(rec.bitmap)
        rec.bitmap = null
        images.delete(ticket)
      }
      offscreenTickets.clear()
    },
  }
}
