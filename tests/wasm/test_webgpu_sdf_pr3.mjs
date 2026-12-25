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
