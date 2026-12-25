import assert from 'node:assert/strict'
import test from 'node:test'

import {
  SDF_GRAD_STOP_FLOATS,
  SDF_INSTANCE_BYTES,
  SDF_INSTANCE_FLOATS,
  SDF_MAX_GRAD_STOPS,
  SDF_UBER_SHADER_WGSL,
  buildSdfInstancesFromTape,
  createZeroCopyVectorAtlas,
  packGradientStopsToFloat32,
  packInstancesToFloat32,
  readbackWebGpuTextureRgba,
} from '../../web/runtime/kova-ui-surface.mjs'

test('PR3 SDF instances carry 144-byte four-corner radii and 3-16 gradient stops', () => {
  const ops = [
    { opcode: 0, args: [] },
    { opcode: 8, args: [0, 0, 100, 40, 6], radii: [1, 2, 3, 4] },
    { opcode: 19, args: [0, 0, 0, 100, 0] },
    ...Array.from({ length: 4 }, (_, index) => ({
      opcode: 21,
      args: [index / 3, index / 3, 0, 1 - index / 3, 1],
    })),
    { opcode: 24, args: [] },
  ]
  const built = buildSdfInstancesFromTape(ops, 100, 40, 1)

  assert.equal(SDF_INSTANCE_FLOATS, 36)
  assert.equal(SDF_INSTANCE_BYTES, 144)
  assert.equal(built.instances.length, 1)
  assert.deepEqual(built.instances[0].radii, [1, 2, 3, 4])
  assert.equal(built.gradientStops.length, 4)
  assert.equal(packInstancesToFloat32(built.instances).byteLength, SDF_INSTANCE_BYTES)
  assert.equal(packGradientStopsToFloat32(built.gradientStops).length, 4 * SDF_GRAD_STOP_FLOATS)
  assert.equal(SDF_MAX_GRAD_STOPS, 16)
  assert.match(SDF_UBER_SHADER_WGSL, /@binding\(4\).*grad_stops/s)
  assert.match(SDF_UBER_SHADER_WGSL, /fn sdr4\(/)
})

test('PR3 vector atlas records overflow cleanly without aliasing active frame slots', () => {
  const texture = { createView: () => ({}), destroy() {} }
  const device = {
    limits: { maxTextureDimension2D: 8 },
    createTexture: () => texture,
    queue: { copyExternalImageToTexture() {}, writeTexture() {} },
  }
  const env = { GPUTextureUsage: { TEXTURE_BINDING: 4, COPY_DST: 2, RENDER_ATTACHMENT: 16 } }
  const atlas = createZeroCopyVectorAtlas(device, env, 8)

  atlas.beginFrame()
  assert.equal(atlas.allocate(6, 6, 'first').w, 6)
  assert.equal(atlas.allocate(6, 6, 'second'), null)
  assert.equal(atlas.overflowCount, 1)
  assert.equal(atlas.overflowedThisFrame, true)

  atlas.beginFrame()
  const first = atlas.allocate(6, 6, 'new-first')
  assert.equal(first.w, 6)
  const reused = atlas.allocate(6, 6, 'new-first')
  assert.equal(reused.w, 6)
  assert.equal(atlas.overflowedThisFrame, false)

  assert.equal(atlas.allocate(6, 6, 'new-second'), null)
  assert.equal(atlas.overflowCount, 2)
  assert.equal(atlas.evictionCount, 0)
  assert.equal(atlas.overflowedThisFrame, true)
})

test('PR3 WebGPU readback strips the 256-byte row alignment', async () => {
  const mapped = new Uint8Array(512)
  mapped.set([1, 2, 3, 4], 0)
  mapped.set([5, 6, 7, 8], 256)
  const buffer = {
    mapAsync: async () => {},
    getMappedRange: () => mapped,
    unmap() {},
    destroy() {},
  }
  const device = {
    createBuffer: () => buffer,
    createCommandEncoder: () => ({
      copyTextureToBuffer() {},
      finish: () => ({}),
    }),
    queue: { submit() {} },
  }
  const rgba = await readbackWebGpuTextureRgba(device, {}, 1, 2)
  assert.deepEqual([...rgba], [1, 2, 3, 4, 5, 6, 7, 8])
})

test('packInstancesToFloat32 reuses scratch Float32Array bit-equivalently and returns exact subarray', () => {
  const instances = [
    {
      rect: [1, 2, 100, 40],
      clip: [0, 0, 800, 600],
      color0: [1, 0.5, 0.25, 1],
      color1: [0.1, 0.2, 0.3, 0.4],
      params: [4, 2, 1, 0],
      uvRect: [0, 0, 0.5, 0.5],
      gradVec: [0, 0, 1, 1],
      extra: [0, 1, 2, 4],
      radii: [1, 2, 3, 4],
    },
    {
      rect: [10, 20, 50, 30],
      clip: [5, 5, 400, 300],
      color0: [0, 1, 0, 1],
      color1: [0, 0, 0, 0],
      params: [0, 0, 0, 0],
      uvRect: [0, 0, 1, 1],
      gradVec: [0, 0, 0, 0],
      extra: [0, 1, 0, 0],
    },
  ]
  const fresh = packInstancesToFloat32(instances)
  const scratch = new Float32Array(128)
  const reused = packInstancesToFloat32(instances, scratch)

  assert.equal(reused.buffer, scratch.buffer, 'must reuse scratch ArrayBuffer without reallocating')
  assert.equal(reused.length, instances.length * SDF_INSTANCE_FLOATS)
  assert.equal(reused.byteLength, instances.length * SDF_INSTANCE_BYTES)
  assert.deepEqual(
    new Uint32Array(reused.buffer, reused.byteOffset, reused.length),
    new Uint32Array(fresh.buffer, fresh.byteOffset, fresh.length),
    'scratch-backed packing must be bit-for-bit identical to fresh packing',
  )

  // Undersized target falls back to fresh allocation without throwing
  const tooSmall = new Float32Array(8)
  const fallback = packInstancesToFloat32(instances, tooSmall)
  assert.notEqual(fallback.buffer, tooSmall.buffer)
  assert.equal(fallback.length, instances.length * SDF_INSTANCE_FLOATS)
})
