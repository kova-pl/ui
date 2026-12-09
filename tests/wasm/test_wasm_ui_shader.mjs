import assert from "node:assert/strict"
import test from "node:test"

const firstSource = `@fragment fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, 0.0, 1.0);
}`
const secondSource = `@fragment fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, 1.0, 0.0);
}`

const settle = async () => {
  for (let at = 0; at < 8; at++) await Promise.resolve()
  await new Promise(resolve => setImmediate(resolve))
}

class Canvas {
  constructor(source) {
    this.attributes = new Map([
      ["data-kova-wgsl", source],
      ["data-kova-uniforms", ""],
      ["data-kova-shader-static", ""],
    ])
    this.dataset = {}
    this.syncDataset()
    this.isConnected = true
    this.parentElement = {}
    this.style = {}
    this.width = 0
    this.height = 0
  }

  syncDataset() {
    this.dataset.kovaWgsl = this.attributes.get("data-kova-wgsl")
    this.dataset.kovaUniforms = this.attributes.get("data-kova-uniforms")
  }

  setAttribute(name, value) {
    this.attributes.set(String(name), String(value))
    this.syncDataset()
  }

  getAttribute(name) {
    return this.attributes.get(String(name)) ?? null
  }

  hasAttribute(name) {
    return this.attributes.has(String(name))
  }

  matches(selector) {
    return selector === "canvas[data-kova-wgsl]" && this.hasAttribute("data-kova-wgsl")
  }

  checkVisibility() {
    return true
  }

  getContext(kind) {
    assert.equal(kind, "webgpu")
    return gpu.context
  }
}

const canvas = new Canvas(firstSource)
const counters = {modules: 0, pipelines: 0, submits: 0, unconfigured: 0, destroyed: 0}
const shaderSources = []
const errors = []
const frames = []
let mutationObserver
let intersectionObserver
let resizeObserver

const pass = {
  setPipeline() {},
  setBindGroup() {},
  draw() {},
  end() {},
}
const gpu = {
  context: {
    configure() {},
    unconfigure() {
      counters.unconfigured++
    },
    getCurrentTexture() {
      return {createView: () => ({})}
    },
  },
}
const device = {
  limits: {maxTextureDimension2D: 4096},
  createShaderModule({code}) {
    counters.modules++
    shaderSources.push(code)
    return {code}
  },
  createBindGroupLayout({entries}) {
    return {entries}
  },
  createPipelineLayout({bindGroupLayouts}) {
    return {bindGroupLayouts}
  },
  createRenderPipelineAsync() {
    counters.pipelines++
    return Promise.resolve({})
  },
  createBuffer({size}) {
    return {
      size,
      destroy() {
        counters.destroyed++
      },
    }
  },
  createBindGroup() {
    return {}
  },
  queue: {
    writeBuffer() {},
    submit() {
      counters.submits++
    },
  },
  createCommandEncoder() {
    return {
      beginRenderPass: () => pass,
      finish: () => ({}),
    }
  },
}

class FakeMutationObserver {
  constructor(callback) {
    this.callback = callback
    mutationObserver = this
  }

  observe(target, options) {
    assert.equal(target, document)
    this.options = options
  }

  attribute(target, name) {
    assert.ok(this.options.attributeFilter.includes(name),
      `${name} must be observed for in-place shader updates`)
    this.callback([{type: "attributes", attributeName: name, target}])
  }
}

class FakeIntersectionObserver {
  constructor(callback) {
    this.callback = callback
    intersectionObserver = this
  }

  observe() {}
  unobserve() {}
}

class FakeResizeObserver {
  constructor(callback) {
    this.callback = callback
    resizeObserver = this
  }

  observe() {}
  unobserve() {}
}

const document = {
  hidden: false,
  querySelectorAll(selector) {
    return selector === "canvas[data-kova-wgsl]" ? [canvas] : []
  },
  addEventListener() {},
}

Object.defineProperty(globalThis, "navigator", {
  configurable: true,
  value: {
    gpu: {
      requestAdapter: async () => ({requestDevice: async () => device}),
      getPreferredCanvasFormat: () => "bgra8unorm",
    },
  },
})
globalThis.document = document
globalThis.window = {devicePixelRatio: 1, addEventListener() {}}
globalThis.MutationObserver = FakeMutationObserver
globalThis.IntersectionObserver = FakeIntersectionObserver
globalThis.ResizeObserver = FakeResizeObserver
globalThis.GPUShaderStage = {FRAGMENT: 1}
globalThis.GPUBufferUsage = {UNIFORM: 1, COPY_DST: 2}
globalThis.getComputedStyle = () => ({borderTopLeftRadius: "0px"})
globalThis.requestAnimationFrame = callback => {
  frames.push(callback)
  return frames.length
}
console.error = (...args) => errors.push(args)

async function renderFrames() {
  for (let at = 0; at < 8; at++) {
    const work = frames.splice(0)
    for (const callback of work) callback(16)
    await settle()
    if (!work.length && !frames.length) return
  }
  assert.fail("shader rendering did not settle")
}

test("in-place data-kova-wgsl updates rebuild the WebGPU pipeline", async () => {
  await import("../../std/wasm/loader/kova-ui-shader.mjs")

  intersectionObserver.callback([{
    target: canvas,
    isIntersecting: true,
    intersectionRect: {width: 100, height: 100},
  }])
  resizeObserver.callback([{target: canvas, contentRect: {width: 100, height: 100}}])
  await renderFrames()

  assert.equal(counters.modules, 1)
  assert.equal(counters.pipelines, 1)
  assert.equal(counters.submits, 1)
  assert.ok(shaderSources[0].includes(firstSource))

  canvas.setAttribute("data-kova-wgsl", secondSource)
  mutationObserver.attribute(canvas, "data-kova-wgsl")
  await renderFrames()

  assert.equal(counters.modules, 2)
  assert.equal(counters.pipelines, 2)
  assert.equal(counters.submits, 2)
  assert.equal(counters.unconfigured, 1)
  assert.ok(counters.destroyed > 0)
  assert.ok(shaderSources[1].includes(secondSource))
  assert.deepEqual(errors, [])
})
