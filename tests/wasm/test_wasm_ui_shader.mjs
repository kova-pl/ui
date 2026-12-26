import assert from "node:assert/strict"
import test from "node:test"

const firstSource = `@fragment fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, 0.0, 1.0);
}`
const secondSource = `@fragment fn shade(uv: vec2f) -> vec4f {
    return vec4f(uv, 1.0, 0.0);
}`
const uniformSource = `struct Uniforms { tint: vec4f }
@fragment fn shade(uv: vec2f) -> vec4f {
    return uniforms.tint;
}`
const validUniformHex = "0000803f00000000000000000000803f"

const settle = async () => {
  for (let at = 0; at < 8; at++) await Promise.resolve()
  await new Promise(resolve => setImmediate(resolve))
}

class Canvas {
  constructor(source, {uniforms = "", isStatic = true, contextFactory = null} = {}) {
    this.attributes = new Map([
      ["data-kova-wgsl", source],
      ["data-kova-uniforms", uniforms],
    ])
    if (isStatic) this.attributes.set("data-kova-shader-static", "")
    this.dataset = {}
    this.syncDataset()
    this.isConnected = true
    this.parentElement = {}
    this.style = {}
    this.width = 0
    this.height = 0
    this.contextFactory = contextFactory
  }

  syncDataset() {
    this.dataset.kovaWgsl = this.attributes.get("data-kova-wgsl")
    this.dataset.kovaUniforms = this.attributes.get("data-kova-uniforms")
  }

  setAttribute(name, value) {
    this.attributes.set(String(name), String(value))
    this.syncDataset()
  }

  removeAttribute(name) {
    this.attributes.delete(String(name))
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
    return this.contextFactory ? this.contextFactory() : gpu.context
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

  removeNodes(nodes) {
    this.callback([{type: "childList", removedNodes: nodes, addedNodes: []}])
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

async function withIsolatedShaderEnv(canvases, requestDeviceImpl, run) {
  const saved = {
    navigator: Object.getOwnPropertyDescriptor(globalThis, "navigator"),
    document: Object.getOwnPropertyDescriptor(globalThis, "document"),
    window: Object.getOwnPropertyDescriptor(globalThis, "window"),
    MutationObserver: Object.getOwnPropertyDescriptor(globalThis, "MutationObserver"),
    IntersectionObserver: Object.getOwnPropertyDescriptor(globalThis, "IntersectionObserver"),
    ResizeObserver: Object.getOwnPropertyDescriptor(globalThis, "ResizeObserver"),
    requestAnimationFrame: Object.getOwnPropertyDescriptor(globalThis, "requestAnimationFrame"),
    getComputedStyle: Object.getOwnPropertyDescriptor(globalThis, "getComputedStyle"),
    GPUShaderStage: Object.getOwnPropertyDescriptor(globalThis, "GPUShaderStage"),
    GPUBufferUsage: Object.getOwnPropertyDescriptor(globalThis, "GPUBufferUsage"),
    consoleError: console.error,
  }

  const localFrames = []
  const localErrors = []
  let localMO = null
  let localIO = null
  let localRO = null

  const localDoc = {
    hidden: false,
    querySelectorAll(selector) {
      return selector === "canvas[data-kova-wgsl]" ? canvases : []
    },
    addEventListener() {},
  }

  class LocalMO {
    constructor(cb) {
      this.callback = cb
      localMO = this
    }
    observe(target, options) {
      assert.equal(target, localDoc)
      this.options = options
    }
    attribute(target, name) {
      this.callback([{type: "attributes", attributeName: name, target}])
    }
    removeNodes(nodes) {
      this.callback([{type: "childList", removedNodes: nodes, addedNodes: []}])
    }
    addNodes(nodes) {
      this.callback([{type: "childList", removedNodes: [], addedNodes: nodes}])
    }
  }

  class LocalIO {
    constructor(cb) {
      this.callback = cb
      this.observed = []
      this.unobserved = []
      localIO = this
    }
    observe(target) {
      this.observed.push(target)
    }
    unobserve(target) {
      this.unobserved.push(target)
    }
  }

  class LocalRO {
    constructor(cb) {
      this.callback = cb
      this.observed = []
      this.unobserved = []
      localRO = this
    }
    observe(target) {
      this.observed.push(target)
    }
    unobserve(target) {
      this.unobserved.push(target)
    }
  }

  const stepFrame = async (time = 16) => {
    const batch = localFrames.splice(0)
    for (const cb of batch) cb(time)
    await settle()
    return batch.length
  }

  const showAll = (targets, width = 100, height = 100) => {
    localIO.callback(targets.map(target => ({
      target,
      isIntersecting: true,
      intersectionRect: {width, height},
    })))
    localRO.callback(targets.map(target => ({
      target,
      contentRect: {width, height},
    })))
  }

  try {
    console.error = (...args) => localErrors.push(args)
    Object.defineProperty(globalThis, "navigator", {
      configurable: true,
      value: {
        gpu: {
          requestAdapter: async () => ({requestDevice: requestDeviceImpl}),
          getPreferredCanvasFormat: () => "bgra8unorm",
        },
      },
    })
    Object.defineProperty(globalThis, "document", {configurable: true, value: localDoc})
    Object.defineProperty(globalThis, "window", {
      configurable: true,
      value: {devicePixelRatio: 1, addEventListener() {}},
    })
    Object.defineProperty(globalThis, "MutationObserver", {configurable: true, value: LocalMO})
    Object.defineProperty(globalThis, "IntersectionObserver", {configurable: true, value: LocalIO})
    Object.defineProperty(globalThis, "ResizeObserver", {configurable: true, value: LocalRO})
    Object.defineProperty(globalThis, "GPUShaderStage", {configurable: true, value: {FRAGMENT: 1}})
    Object.defineProperty(globalThis, "GPUBufferUsage", {configurable: true, value: {UNIFORM: 1, COPY_DST: 2}})
    Object.defineProperty(globalThis, "getComputedStyle", {
      configurable: true,
      value: () => ({borderTopLeftRadius: "0px"}),
    })
    Object.defineProperty(globalThis, "requestAnimationFrame", {
      configurable: true,
      value: cb => {
        localFrames.push(cb)
        return localFrames.length
      },
    })

    await run({
      get mo() { return localMO },
      get io() { return localIO },
      get ro() { return localRO },
      frames: localFrames,
      errors: localErrors,
      stepFrame,
      showAll,
    })
  } finally {
    console.error = saved.consoleError
    for (const key of [
      "navigator", "document", "window", "MutationObserver", "IntersectionObserver",
      "ResizeObserver", "requestAnimationFrame", "getComputedStyle", "GPUShaderStage", "GPUBufferUsage",
    ]) {
      if (saved[key]) Object.defineProperty(globalThis, key, saved[key])
      else delete globalThis[key]
    }
  }
}

function makeMockDevice(id, {onSubmit = () => {}, onCreateBuffer = null} = {}) {
  let resolveLost
  const lost = new Promise(resolve => { resolveLost = resolve })
  let bufferIndex = 0
  const dev = {
    id,
    lost,
    resolveLost,
    limits: {maxTextureDimension2D: 4096},
    createShaderModule({code}) {
      return {code}
    },
    createBindGroupLayout({entries}) {
      return {entries}
    },
    createPipelineLayout({bindGroupLayouts}) {
      return {bindGroupLayouts}
    },
    createRenderPipelineAsync() {
      return Promise.resolve({deviceId: id})
    },
    createBuffer({size}) {
      const idx = bufferIndex++
      if (onCreateBuffer) return onCreateBuffer(idx, size)
      return {size, destroy() {}}
    },
    createBindGroup() {
      return {}
    },
    queue: {
      writeBuffer() {},
      submit(commands) {
        onSubmit(commands)
      },
    },
    createCommandEncoder() {
      const encoder = {
        tag: null,
        beginRenderPass({colorAttachments}) {
          encoder.tag = colorAttachments[0]?.view?.tag ?? null
          return pass
        },
        finish() {
          return {deviceId: id, tag: encoder.tag}
        },
      }
      return encoder
    },
  }
  return dev
}

function makeContext() {
  return {
    configure() {},
    unconfigure() {},
    getCurrentTexture() {
      return {createView: () => ({})}
    },
  }
}

test("static shader retries after a preparation pipeline failure", async () => {
  const layerCanvas = new Canvas(firstSource, {contextFactory: makeContext})
  const dev = makeMockDevice(1)
  let pipelineAttempts = 0
  dev.createRenderPipelineAsync = () => {
    pipelineAttempts++
    if (pipelineAttempts === 1) return Promise.reject(new Error("transient pipeline failure"))
    return Promise.resolve({deviceId: 1})
  }

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => dev,
    async ({stepFrame, showAll, errors}) => {
      await import("../../web/runtime/kova-ui-shader.mjs?case=static-prepare-failure")
      showAll([layerCanvas])

      await stepFrame(16)
      await stepFrame(32)
      await stepFrame(48)

      assert.equal(pipelineAttempts, 2)
      assert.equal(errors.length, 1)
    },
  )
})

test("static shader retries after GPU device acquisition returns null", async () => {
  const layerCanvas = new Canvas(firstSource, {contextFactory: makeContext})
  const dev = makeMockDevice(1)
  let deviceAttempts = 0

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => {
      deviceAttempts++
      return deviceAttempts === 1 ? null : dev
    },
    async ({stepFrame, showAll, errors}) => {
      await import("../../web/runtime/kova-ui-shader.mjs?case=null-device-retry")
      showAll([layerCanvas])

      await stepFrame(16)
      await stepFrame(32)
      await stepFrame(48)

      assert.equal(deviceAttempts, 2)
      assert.equal(errors.length, 0)
    },
  )
})

test("static shader retries after WebGPU context acquisition returns null", async () => {
  let contextAttempts = 0
  const layerCanvas = new Canvas(firstSource, {
    contextFactory: () => {
      contextAttempts++
      return contextAttempts === 1 ? null : makeContext()
    },
  })
  const dev = makeMockDevice(1)

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => dev,
    async ({stepFrame, showAll, errors}) => {
      await import("../../web/runtime/kova-ui-shader.mjs?case=null-context-retry")
      showAll([layerCanvas])

      await stepFrame(16)
      await stepFrame(32)
      await stepFrame(48)

      assert.equal(contextAttempts, 2)
      assert.equal(errors.length, 0)
    },
  )
})

test("in-place data-kova-wgsl updates rebuild the WebGPU pipeline", async () => {
  await import("../../web/runtime/kova-ui-shader.mjs")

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

test("notifyDeviceLost isolates unconfigure and buffer.destroy throws, invokes all listeners, keeps release idempotent, and prevents retired device reactivation", async () => {
  const stats = {
    brokenUnconfigureCalls: 0,
    brokenBuffer0Destroys: 0,
    brokenBuffer1Destroys: 0,
    healthyUnconfigureCalls: 0,
    healthyBufferDestroys: 0,
    submitsByDevice: new Map(),
  }

  const brokenContext = {
    configure() {},
    unconfigure() {
      stats.brokenUnconfigureCalls++
      throw new Error("broken canvas unconfigure failed")
    },
    getCurrentTexture() {
      return {createView: () => ({tag: "broken"})}
    },
  }
  const healthyContext = {
    configure() {},
    unconfigure() {
      stats.healthyUnconfigureCalls++
    },
    getCurrentTexture() {
      return {createView: () => ({tag: "healthy"})}
    },
  }

  const brokenCanvas = new Canvas(uniformSource, {
    uniforms: validUniformHex,
    isStatic: true,
    contextFactory: () => brokenContext,
  })
  const healthyCanvas = new Canvas(firstSource, {
    isStatic: true,
    contextFactory: () => healthyContext,
  })

  const recordSubmit = cmds => {
    for (const cmd of cmds) {
      const key = `${cmd.deviceId}:${cmd.tag}`
      stats.submitsByDevice.set(key, (stats.submitsByDevice.get(key) ?? 0) + 1)
    }
  }

  const dev1 = makeMockDevice(1, {
    onSubmit: recordSubmit,
    onCreateBuffer(idx, size) {
      if (idx === 0) {
        return {
          size,
          destroy() {
            stats.brokenBuffer0Destroys++
            throw new Error("buffer0 already destroyed")
          },
        }
      }
      if (idx === 1) {
        return {
          size,
          destroy() {
            stats.brokenBuffer1Destroys++
          },
        }
      }
      return {
        size,
        destroy() {
          stats.healthyBufferDestroys++
        },
      }
    },
  })
  const dev2 = makeMockDevice(2, {onSubmit: recordSubmit})

  let requestCount = 0
  await withIsolatedShaderEnv(
    [brokenCanvas, healthyCanvas],
    async () => {
      requestCount++
      if (requestCount === 1) return dev1
      if (requestCount === 2) return dev1 // stale retired device must be rejected!
      return dev2
    },
    async (env) => {
      const {stepFrame, showAll} = env
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=device-lost-isolation")

      const listenerCalls = []
      mod.onSharedGpuDeviceLost(() => {
        listenerCalls.push("listener-1")
        throw new Error("listener 1 exploded")
      })
      mod.onSharedGpuDeviceLost((info, lostDev) => {
        listenerCalls.push(`listener-2:${info.reason}:${lostDev === dev1}`)
      })

      showAll([brokenCanvas, healthyCanvas])
      await stepFrame(16)
      await stepFrame(32)

      assert.equal(stats.submitsByDevice.get("1:broken"), 1)
      assert.equal(stats.submitsByDevice.get("1:healthy"), 1)

      // Trigger device loss: brokenCanvas throws in unconfigure AND buffer[0].destroy.
      dev1.resolveLost({reason: "destroyed", message: "simulated GPU loss"})
      await settle()

      assert.equal(stats.brokenUnconfigureCalls, 1)
      assert.equal(stats.brokenBuffer0Destroys, 1)
      assert.equal(stats.brokenBuffer1Destroys, 1, "remaining buffers must still be destroyed")
      assert.equal(stats.healthyUnconfigureCalls, 1, "sibling layer must still be released")
      assert.equal(stats.healthyBufferDestroys, 1, "sibling layer buffers must still be destroyed")
      assert.deepEqual(listenerCalls, ["listener-1", "listener-2:destroyed:true"],
        "all device lost listeners must be invoked despite layer/listener errors")

      // Retired dev1 must never become active device again (requestCount === 2 returns dev1 -> rejected as null).
      const rejectedOld = await mod.getSharedGpuDevice(globalThis)
      assert.equal(rejectedOld, null, "retired device must never become active device again")

      // Repeated unmount / releaseGpu must be idempotent and never re-invoke destroyed objects.
      brokenCanvas.isConnected = false
      env.mo.removeNodes([brokenCanvas])
      mod.resetSharedGpuDevice()
      assert.equal(stats.brokenUnconfigureCalls, 1)
      assert.equal(stats.brokenBuffer0Destroys, 1)
      assert.equal(stats.brokenBuffer1Destroys, 1)

      // Fresh dev2 recovers healthyCanvas cleanly.
      await stepFrame(48)
      await stepFrame(64)
      assert.equal(stats.submitsByDevice.get("2:healthy"), 1)

      // createCustomShaderLayer.destroy() must also be idempotent and safe when buffer.destroy throws.
      let customDestroyCalls = 0
      const customDev = makeMockDevice(3, {
        onCreateBuffer(idx, size) {
          return {
            size,
            destroy() {
              customDestroyCalls++
              if (idx === 0) throw new Error("custom buffer destroy failed")
            },
          }
        },
      })
      const customLayer = await mod.createCustomShaderLayer(
        customDev, "bgra8unorm", uniformSource, validUniformHex, globalThis,
      )
      customLayer.destroy()
      customLayer.destroy()
      assert.equal(customDestroyCalls, 2, "custom layer destroy must release all buffers once and be idempotent")
    },
  )
})

test("render isolates getCurrentTexture errors, preserves sibling dynamic layers, and retries failed dynamic layer with a bounded policy", async () => {
  const submits = {flaky: 0, healthy: 0, permanentlyBroken: 0}
  let flakyTextureCalls = 0
  let brokenTextureCalls = 0
  let flakyUnconfigures = 0
  let brokenUnconfigures = 0

  const flakyDynamic = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { flakyUnconfigures++ },
      getCurrentTexture() {
        flakyTextureCalls++
        if (flakyTextureCalls === 1) throw new Error("transient getCurrentTexture failure")
        return {createView: () => ({tag: "flaky"})}
      },
    }),
  })
  const permanentlyBrokenDynamic = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { brokenUnconfigures++ },
      getCurrentTexture() {
        brokenTextureCalls++
        throw new Error("permanent getCurrentTexture failure")
      },
    }),
  })
  const healthyDynamic = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() {},
      getCurrentTexture() {
        return {createView: () => ({tag: "healthy"})}
      },
    }),
  })

  const dev = makeMockDevice(1, {
    onSubmit(cmds) {
      for (const cmd of cmds) {
        if (cmd.tag in submits) submits[cmd.tag]++
      }
    },
  })

  await withIsolatedShaderEnv(
    [flakyDynamic, permanentlyBrokenDynamic, healthyDynamic],
    async () => dev,
    async ({frames: localFrames, stepFrame, showAll}) => {
      await import("../../web/runtime/kova-ui-shader.mjs?case=render-isolation-retry")
      showAll([flakyDynamic, permanentlyBrokenDynamic, healthyDynamic])

      // Frame 1: prepare all three layers.
      await stepFrame(16)
      assert.equal(submits.healthy, 0)

      // Frame 2: flakyDynamic throws once, permanentlyBrokenDynamic throws, healthyDynamic MUST still submit.
      await stepFrame(32)
      assert.equal(submits.healthy, 1, "healthy sibling dynamic layer must submit in same rAF batch")
      assert.equal(submits.flaky, 0)
      assert.equal(flakyUnconfigures, 1, "failed layer must release its GPU state")
      assert.equal(brokenUnconfigures, 1)

      // Frame 3: flakyDynamic re-prepares via retry wake; healthyDynamic continues animating.
      await stepFrame(48)
      assert.equal(submits.healthy, 2)

      // Frame 4: flakyDynamic recovers and submits; healthyDynamic submits frame 3.
      await stepFrame(64)
      assert.equal(submits.flaky, 1, "transiently failed dynamic layer must recover via retry")
      assert.equal(submits.healthy, 3)

      // Run additional frames: flakyDynamic & healthyDynamic keep waking, while permanentlyBrokenDynamic
      // exhausts its bounded retry limit (1 initial + 3 retries = 4 attempts) and stops spinning.
      for (let i = 0; i < 10; i++) {
        await stepFrame(80 + i * 16)
      }

      assert.ok(submits.flaky >= 10, "recovered dynamic layer must keep its wake loop alive")
      assert.ok(submits.healthy >= 12, "healthy dynamic layer must never lose wake")
      assert.equal(submits.permanentlyBroken, 0)
      assert.equal(brokenTextureCalls, 4, "permanently failing dynamic layer must stop after bounded retries")
      assert.equal(brokenUnconfigures, 4)
      assert.ok(localFrames.length >= 1, "healthy dynamic layers must remain scheduled")
    },
  )
})

test("invalid uniforms are isolated before render and never terminate rAF batch with multiple dynamic layers", async () => {
  const submits = {badInitial: 0, mutatedInvalid: 0, dynA: 0, dynB: 0}
  let createdModules = 0

  const badInitial = new Canvas(uniformSource, {
    uniforms: "not-valid-hex!",
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() {},
      getCurrentTexture: () => ({createView: () => ({tag: "badInitial"})}),
    }),
  })
  const mutatedInvalid = new Canvas(uniformSource, {
    uniforms: validUniformHex,
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() {},
      getCurrentTexture: () => ({createView: () => ({tag: "mutatedInvalid"})}),
    }),
  })
  const dynA = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() {},
      getCurrentTexture: () => ({createView: () => ({tag: "dynA"})}),
    }),
  })
  const dynB = new Canvas(secondSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() {},
      getCurrentTexture: () => ({createView: () => ({tag: "dynB"})}),
    }),
  })

  const dev = makeMockDevice(1, {
    onSubmit(cmds) {
      for (const cmd of cmds) {
        if (cmd.tag in submits) submits[cmd.tag]++
      }
    },
  })
  const origCreateShaderModule = dev.createShaderModule.bind(dev)
  dev.createShaderModule = arg => {
    createdModules++
    return origCreateShaderModule(arg)
  }

  await withIsolatedShaderEnv(
    [badInitial, mutatedInvalid, dynA, dynB],
    async () => dev,
    async (env) => {
      const {stepFrame, showAll} = env
      await import("../../web/runtime/kova-ui-shader.mjs?case=invalid-uniforms-isolation")
      showAll([badInitial, mutatedInvalid, dynA, dynB])

      // Frame 1 (prepare) + Frame 2 (render): badInitial must be isolated before render/prepare.
      await stepFrame(16)
      await stepFrame(32)
      assert.equal(createdModules, 3, "invalid-uniform canvas must not compile shader pipeline")
      assert.equal(submits.badInitial, 0)
      assert.equal(submits.mutatedInvalid, 1)
      assert.equal(submits.dynA, 1)
      assert.equal(submits.dynB, 1)

      // Mutate mutatedInvalid to same-length invalid hex, then also mutate data-kova-wgsl.
      // Invalid uniform must be isolated before render and must not break dynA or dynB.
      mutatedInvalid.setAttribute("data-kova-uniforms", "g".repeat(32))
      env.mo.attribute(mutatedInvalid, "data-kova-uniforms")
      mutatedInvalid.setAttribute("data-kova-wgsl", uniformSource + "\n// bump")
      env.mo.attribute(mutatedInvalid, "data-kova-wgsl")

      await stepFrame(48)
      await stepFrame(64)
      assert.equal(submits.dynA, 3, "dynA must keep rendering across invalid uniform mutations")
      assert.equal(submits.dynB, 3, "dynB must keep rendering across invalid uniform mutations")
      assert.ok(submits.mutatedInvalid >= 2, "mutatedInvalid keeps rendering with last valid uniform")

      // Fixing badInitial's uniforms later allows it to prepare and render cleanly.
      badInitial.setAttribute("data-kova-uniforms", validUniformHex)
      env.mo.attribute(badInitial, "data-kova-uniforms")
      await stepFrame(80)
      await stepFrame(96)
      assert.equal(submits.badInitial, 1, "layer must recover once valid uniforms are supplied")
      assert.equal(submits.dynA, 5)
      assert.equal(submits.dynB, 5)
    },
  )
})

test("removing a ShaderView node tears down observers, GPU resources, and compositorHooks without reactivation on device loss", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let pipelineBuilds = 0
  let submits = 0
  let hookCalls = 0

  const layerCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "removed"})}),
    }),
  })

  const makeTrackedDevice = id => {
    const dev = makeMockDevice(id, {
      onSubmit() { submits++ },
      onCreateBuffer(_idx, size) {
        return {
          size,
          destroy() { destroyedBuffers++ },
        }
      },
    })
    const origModule = dev.createShaderModule.bind(dev)
    dev.createShaderModule = arg => {
      moduleBuilds++
      return origModule(arg)
    }
    const origPipeline = dev.createRenderPipelineAsync.bind(dev)
    dev.createRenderPipelineAsync = (...args) => {
      pipelineBuilds++
      return origPipeline(...args)
    }
    return dev
  }

  const dev1 = makeTrackedDevice(1)
  const dev2 = makeTrackedDevice(2)
  let deviceRequests = 0

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => (++deviceRequests === 1 ? dev1 : dev2),
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=teardown-node-remove")
      mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(moduleBuilds, 1)
      assert.equal(pipelineBuilds, 1)
      assert.equal(submits, 1)
      assert.equal(hookCalls, 1)

      // Detach node from DOM and notify MutationObserver.
      layerCanvas.isConnected = false
      env.mo.removeNodes([layerCanvas])

      assert.deepEqual(env.io.unobserved, [layerCanvas])
      assert.deepEqual(env.ro.unobserved, [layerCanvas])
      assert.equal(unconfigures, 1)
      assert.equal(destroyedBuffers, 1)

      // Pending rAF and device-loss recovery must not reactivate the unmounted layer.
      await env.stepFrame(48)
      dev1.resolveLost({reason: "destroyed", message: "gpu lost after unmount"})
      await settle()
      mod.resetSharedGpuDevice()
      await env.stepFrame(64)
      await env.stepFrame(80)

      assert.equal(moduleBuilds, 1, "unmounted layer must not rebuild shader on device loss")
      assert.equal(pipelineBuilds, 1, "unmounted layer must not rebuild pipeline on device loss")
      assert.equal(submits, 1, "unmounted layer must not render after teardown")
      assert.equal(hookCalls, 1, "compositor hook must not fire after teardown")

      // Re-inserting the canvas later mounts a fresh layer, and the old hook stays released.
      layerCanvas.isConnected = true
      env.mo.addNodes([layerCanvas])
      env.showAll([layerCanvas])
      await env.stepFrame(96)
      await env.stepFrame(112)

      assert.equal(moduleBuilds, 2)
      assert.equal(pipelineBuilds, 2)
      assert.equal(submits, 2)
      assert.equal(hookCalls, 1, "released compositor hook must not persist across teardown and remount")
      assert.deepEqual(env.errors, [])
    },
  )
})

test("removing data-kova-wgsl performs explicit teardown without building an empty shader pipeline", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let pipelineBuilds = 0
  let submits = 0
  let hookCalls = 0
  const compiledSources = []

  const layerCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "attr-removed"})}),
    }),
  })

  const dev1 = makeMockDevice(1, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule = dev1.createShaderModule.bind(dev1)
  dev1.createShaderModule = arg => {
    moduleBuilds++
    compiledSources.push(arg.code)
    return origModule(arg)
  }
  const origPipeline = dev1.createRenderPipelineAsync.bind(dev1)
  dev1.createRenderPipelineAsync = (...args) => {
    pipelineBuilds++
    return origPipeline(...args)
  }
  const dev2 = makeMockDevice(2, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule2 = dev2.createShaderModule.bind(dev2)
  dev2.createShaderModule = arg => {
    moduleBuilds++
    compiledSources.push(arg.code)
    return origModule2(arg)
  }
  const origPipeline2 = dev2.createRenderPipelineAsync.bind(dev2)
  dev2.createRenderPipelineAsync = (...args) => {
    pipelineBuilds++
    return origPipeline2(...args)
  }

  let deviceRequests = 0
  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => (++deviceRequests === 1 ? dev1 : dev2),
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=teardown-attr-remove")
      mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(moduleBuilds, 1)
      assert.equal(pipelineBuilds, 1)
      assert.equal(submits, 1)
      assert.equal(hookCalls, 1)

      // Remove data-kova-wgsl while canvas remains connected.
      layerCanvas.removeAttribute("data-kova-wgsl")
      env.mo.attribute(layerCanvas, "data-kova-wgsl")

      assert.deepEqual(env.io.unobserved, [layerCanvas])
      assert.deepEqual(env.ro.unobserved, [layerCanvas])
      assert.equal(unconfigures, 1)
      assert.equal(destroyedBuffers, 1)

      // Next frames and device loss must NOT build an empty shader pipeline or reactivate the layer.
      await env.stepFrame(48)
      dev1.resolveLost({reason: "destroyed", message: "gpu lost after attr removal"})
      await settle()
      await env.stepFrame(64)
      await env.stepFrame(80)

      assert.equal(moduleBuilds, 1, "removing data-kova-wgsl must not compile empty shader source")
      assert.equal(pipelineBuilds, 1, "removing data-kova-wgsl must not create empty shader pipeline")
      assert.equal(submits, 1)
      assert.equal(hookCalls, 1)

      // Setting data-kova-wgsl back remounts cleanly with the new shader and without the old hook.
      layerCanvas.setAttribute("data-kova-wgsl", secondSource)
      env.mo.attribute(layerCanvas, "data-kova-wgsl")
      env.showAll([layerCanvas])
      await env.stepFrame(96)
      await env.stepFrame(112)

      assert.equal(moduleBuilds, 2)
      assert.equal(pipelineBuilds, 2)
      assert.equal(submits, 2)
      assert.ok(compiledSources[1].includes(secondSource))
      assert.equal(hookCalls, 1, "old compositor hook must remain released after attribute removal")
      assert.deepEqual(env.errors, [])
    },
  )
})

test("moving a connected ShaderView node preserves retained-frame GPU state and compositor hook", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let pipelineBuilds = 0
  let submits = 0
  let hookCalls = 0

  const layerCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "moved"})}),
    }),
  })

  const dev = makeMockDevice(1, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule = dev.createShaderModule.bind(dev)
  dev.createShaderModule = arg => {
    moduleBuilds++
    return origModule(arg)
  }
  const origPipeline = dev.createRenderPipelineAsync.bind(dev)
  dev.createRenderPipelineAsync = (...args) => {
    pipelineBuilds++
    return origPipeline(...args)
  }

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => dev,
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=move-preserves-retained-frame")
      mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(moduleBuilds, 1)
      assert.equal(pipelineBuilds, 1)
      assert.equal(submits, 1)
      assert.equal(hookCalls, 1)

      // Move node within the DOM: canvas stays connected and keeps data-kova-wgsl.
      layerCanvas.isConnected = true
      env.mo.callback([
        {type: "childList", removedNodes: [layerCanvas], addedNodes: [layerCanvas]},
      ])

      assert.deepEqual(env.io.unobserved, [])
      assert.deepEqual(env.ro.unobserved, [])
      assert.equal(unconfigures, 0)
      assert.equal(destroyedBuffers, 0)

      // Subsequent frame reuses the retained GPU state and still invokes the compositor hook.
      await env.stepFrame(48)
      assert.equal(moduleBuilds, 1)
      assert.equal(pipelineBuilds, 1)
      assert.equal(submits, 2)
      assert.equal(hookCalls, 2)
      assert.deepEqual(env.errors, [])
    },
  )
})

test("repeated teardown across attribute removal and node removal is idempotent", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let hookCalls = 0

  const layerCanvas = new Canvas(firstSource, {
    isStatic: true,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "idempotent"})}),
    }),
  })

  const dev = makeMockDevice(1, {
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule = dev.createShaderModule.bind(dev)
  dev.createShaderModule = arg => {
    moduleBuilds++
    return origModule(arg)
  }

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => dev,
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=teardown-idempotent")
      const disposeHook = mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(moduleBuilds, 1)
      assert.equal(hookCalls, 1)

      // Repeated attribute removals + repeated node removals must be completely idempotent.
      layerCanvas.removeAttribute("data-kova-wgsl")
      env.mo.attribute(layerCanvas, "data-kova-wgsl")
      env.mo.attribute(layerCanvas, "data-kova-wgsl")
      layerCanvas.isConnected = false
      env.mo.removeNodes([layerCanvas])
      env.mo.removeNodes([layerCanvas])
      disposeHook()
      mod.unregisterShaderCompositorHook(layerCanvas)

      assert.deepEqual(env.io.unobserved, [layerCanvas])
      assert.deepEqual(env.ro.unobserved, [layerCanvas])
      assert.equal(unconfigures, 1)
      assert.equal(destroyedBuffers, 1)
      assert.equal(moduleBuilds, 1)

      await env.stepFrame(48)
      assert.equal(hookCalls, 1)
      assert.deepEqual(env.errors, [])
    },
  )
})

test("removing an ancestor container tears down descendant layers and hook-only canvases even without data-kova-wgsl", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let pipelineBuilds = 0
  let submits = 0
  let strippedHookCalls = 0
  let hookOnlyCalls = 0
  let normalHookCalls = 0

  const makeCtx = tag => () => ({
    configure() {},
    unconfigure() { unconfigures++ },
    getCurrentTexture: () => ({createView: () => ({tag})}),
  })

  const strippedCanvas = new Canvas(firstSource, {isStatic: false, contextFactory: makeCtx("stripped")})
  const normalCanvas = new Canvas(firstSource, {isStatic: false, contextFactory: makeCtx("normal")})
  const hookOnlyCanvas = new Canvas(firstSource, {isStatic: false, contextFactory: makeCtx("hook-only")})
  hookOnlyCanvas.removeAttribute("data-kova-wgsl")

  // Wrapper with `contains()` (standard DOM) + nested wrapper without `contains()` (parentNode/parentElement fallback).
  const innerGroup = {
    parentElement: null,
    querySelectorAll(sel) {
      return sel === "canvas[data-kova-wgsl]"
        ? [strippedCanvas, hookOnlyCanvas].filter(c => c.matches(sel))
        : []
    },
  }
  strippedCanvas.parentElement = innerGroup
  hookOnlyCanvas.parentElement = innerGroup

  const parent = {
    matches: () => false,
    contains(target) {
      return target === normalCanvas || target === innerGroup || target === strippedCanvas || target === hookOnlyCanvas
    },
    querySelectorAll(sel) {
      return sel === "canvas[data-kova-wgsl]"
        ? [strippedCanvas, normalCanvas, hookOnlyCanvas].filter(c => c.matches(sel))
        : []
    },
  }
  innerGroup.parentElement = parent
  normalCanvas.parentElement = parent

  // Also test parentNode/parentElement walk fallback when container has no `contains()` method.
  const fallbackParent = {
    matches: () => false,
    querySelectorAll: () => [],
  }
  const fallbackHookCanvas = new Canvas(firstSource, {isStatic: false, contextFactory: makeCtx("fallback-hook")})
  fallbackHookCanvas.removeAttribute("data-kova-wgsl")
  const fallbackInner = {parentNode: fallbackParent}
  fallbackHookCanvas.parentNode = fallbackInner
  let fallbackHookCalls = 0

  const dev = makeMockDevice(1, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule = dev.createShaderModule.bind(dev)
  dev.createShaderModule = arg => {
    moduleBuilds++
    return origModule(arg)
  }
  const origPipeline = dev.createRenderPipelineAsync.bind(dev)
  dev.createRenderPipelineAsync = (...args) => {
    pipelineBuilds++
    return origPipeline(...args)
  }

  await withIsolatedShaderEnv(
    [strippedCanvas, normalCanvas],
    async () => dev,
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=teardown-ancestor-subtree")
      mod.registerShaderCompositorHook(strippedCanvas, () => { strippedHookCalls++ })
      mod.registerShaderCompositorHook(normalCanvas, () => { normalHookCalls++ })
      mod.registerShaderCompositorHook(hookOnlyCanvas, () => { hookOnlyCalls++ })
      mod.registerShaderCompositorHook(fallbackHookCanvas, () => { fallbackHookCalls++ })

      env.showAll([strippedCanvas, normalCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(moduleBuilds, 2)
      assert.equal(pipelineBuilds, 2)
      assert.equal(submits, 2)
      assert.equal(strippedHookCalls, 1)
      assert.equal(normalHookCalls, 1)
      assert.equal(hookOnlyCalls, 0)
      assert.equal(fallbackHookCalls, 0)

      // Strip data-kova-wgsl from strippedCanvas off-tree before ancestor removal is processed.
      strippedCanvas.removeAttribute("data-kova-wgsl")
      strippedCanvas.isConnected = false
      normalCanvas.isConnected = false
      hookOnlyCanvas.isConnected = false
      env.mo.removeNodes([parent])

      fallbackHookCanvas.isConnected = false
      env.mo.removeNodes([fallbackParent])

      assert.equal(env.io.unobserved.length, 2)
      assert.ok(env.io.unobserved.includes(strippedCanvas))
      assert.ok(env.io.unobserved.includes(normalCanvas))
      assert.equal(env.ro.unobserved.length, 2)
      assert.ok(env.ro.unobserved.includes(strippedCanvas))
      assert.ok(env.ro.unobserved.includes(normalCanvas))
      assert.equal(unconfigures, 2)
      assert.equal(destroyedBuffers, 2)

      // Subsequent frames must not render or invoke any torn-down hooks.
      await env.stepFrame(48)
      assert.equal(submits, 2)
      assert.equal(strippedHookCalls, 1)
      assert.equal(normalHookCalls, 1)

      // Re-attaching hookOnlyCanvas and fallbackHookCanvas with WGSL must NOT fire their previously leaked hooks.
      hookOnlyCanvas.setAttribute("data-kova-wgsl", firstSource)
      hookOnlyCanvas.isConnected = true
      fallbackHookCanvas.setAttribute("data-kova-wgsl", firstSource)
      fallbackHookCanvas.isConnected = true
      env.mo.addNodes([hookOnlyCanvas, fallbackHookCanvas])
      env.showAll([hookOnlyCanvas, fallbackHookCanvas])
      await env.stepFrame(64)
      await env.stepFrame(80)

      assert.equal(submits, 4)
      assert.equal(hookOnlyCalls, 0, "descendant hook-only canvas must be purged on ancestor removal")
      assert.equal(fallbackHookCalls, 0, "parentNode-walk descendant hook-only canvas must be purged on ancestor removal")
      assert.deepEqual(env.errors, [])
    },
  )
})

test("batched transient records and detached addNodes never re-mount detached canvases or log spurious uniform errors", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let moduleBuilds = 0
  let pipelineBuilds = 0
  let submits = 0
  let hookCalls = 0

  const layerCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "transient"})}),
    }),
  })
  const uniformBatchCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "uniform-batch"})}),
    }),
  })
  const detachedCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "detached"})}),
    }),
  })
  detachedCanvas.isConnected = false

  const dev = makeMockDevice(1, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })
  const origModule = dev.createShaderModule.bind(dev)
  dev.createShaderModule = arg => {
    moduleBuilds++
    return origModule(arg)
  }
  const origPipeline = dev.createRenderPipelineAsync.bind(dev)
  dev.createRenderPipelineAsync = (...args) => {
    pipelineBuilds++
    return origPipeline(...args)
  }

  await withIsolatedShaderEnv(
    [layerCanvas, uniformBatchCanvas],
    async () => dev,
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=transient-batch-detached")
      mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas, uniformBatchCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(env.io.observed.length, 2)
      assert.equal(env.ro.observed.length, 2)
      assert.equal(submits, 2)
      assert.equal(hookCalls, 1)

      // 1. Batched [removeNodes([layerCanvas]), attributes(layerCanvas, 'data-kova-wgsl')] while detached.
      layerCanvas.isConnected = false
      layerCanvas.setAttribute("data-kova-wgsl", secondSource)
      env.mo.callback([
        {type: "childList", removedNodes: [layerCanvas], addedNodes: []},
        {type: "attributes", attributeName: "data-kova-wgsl", target: layerCanvas},
      ])

      // 2. addNodes([detachedCanvas]) while detached must not mount or observe.
      env.mo.addNodes([detachedCanvas])

      // 3. Batched invalid uniform update + data-kova-wgsl removal must tear down without logging uniform error.
      uniformBatchCanvas.setAttribute("data-kova-uniforms", "not-hex")
      uniformBatchCanvas.removeAttribute("data-kova-wgsl")
      env.mo.callback([
        {type: "attributes", attributeName: "data-kova-uniforms", target: uniformBatchCanvas},
        {type: "attributes", attributeName: "data-kova-wgsl", target: uniformBatchCanvas},
      ])

      assert.equal(env.io.observed.length, 2, "detached canvases must not be observed by IntersectionObserver")
      assert.equal(env.ro.observed.length, 2, "detached canvases must not be observed by ResizeObserver")
      assert.deepEqual(env.io.unobserved, [layerCanvas, uniformBatchCanvas])
      assert.deepEqual(env.ro.unobserved, [layerCanvas, uniformBatchCanvas])
      assert.equal(unconfigures, 2)
      assert.equal(destroyedBuffers, 2)

      await env.stepFrame(48)
      await env.stepFrame(64)
      assert.equal(moduleBuilds, 2)
      assert.equal(pipelineBuilds, 2)
      assert.equal(submits, 2)
      assert.equal(hookCalls, 1)
      assert.deepEqual(env.errors, [], "batched uniform mutation on removed data-kova-wgsl must not log an error")
    },
  )
})

test("reparenting a connected canvas whose data-kova-wgsl was stripped tears down the stale layer", async () => {
  let unconfigures = 0
  let destroyedBuffers = 0
  let submits = 0
  let hookCalls = 0

  const layerCanvas = new Canvas(firstSource, {
    isStatic: false,
    contextFactory: () => ({
      configure() {},
      unconfigure() { unconfigures++ },
      getCurrentTexture: () => ({createView: () => ({tag: "reparent-stripped"})}),
    }),
  })

  const dev = makeMockDevice(1, {
    onSubmit() { submits++ },
    onCreateBuffer(_idx, size) {
      return {size, destroy() { destroyedBuffers++ }}
    },
  })

  await withIsolatedShaderEnv(
    [layerCanvas],
    async () => dev,
    async env => {
      const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=reparent-stripped-wgsl")
      mod.registerShaderCompositorHook(layerCanvas, () => { hookCalls++ })

      env.showAll([layerCanvas])
      await env.stepFrame(16)
      await env.stepFrame(32)

      assert.equal(submits, 1)
      assert.equal(hookCalls, 1)

      // Strip data-kova-wgsl off-tree without an attributes record, then re-insert (isConnected === true).
      layerCanvas.removeAttribute("data-kova-wgsl")
      layerCanvas.isConnected = true
      env.mo.callback([
        {type: "childList", removedNodes: [layerCanvas], addedNodes: [layerCanvas]},
      ])

      assert.deepEqual(env.io.unobserved, [layerCanvas])
      assert.deepEqual(env.ro.unobserved, [layerCanvas])
      assert.equal(unconfigures, 1)
      assert.equal(destroyedBuffers, 1)

      await env.stepFrame(48)
      assert.equal(submits, 1, "stripped moved canvas must not keep rendering stale shader")
      assert.equal(hookCalls, 1, "stripped moved canvas must release compositor hook")
      assert.deepEqual(env.errors, [])
    },
  )
})

test("createCustomShaderLayer.renderIntoPass refuses draws after destroy() or resetSharedGpuDevice()", async () => {
  const mod = await import("../../web/runtime/kova-ui-shader.mjs?case=custom-layer-guard")
  const makeMockDevice = () => {
    const counts = { writeBuffer: 0, setPipeline: 0, setBindGroup: 0, draw: 0, destroyed: 0 }
    const device = {
      createShaderModule: () => ({}),
      createBindGroupLayout: () => ({}),
      createPipelineLayout: () => ({}),
      createRenderPipelineAsync: async () => ({}),
      createBuffer: ({ size }) => ({ size, destroy() { counts.destroyed++ } }),
      createBindGroup: () => ({}),
      queue: {
        writeBuffer() { counts.writeBuffer++ },
      },
    }
    const pass = {
      setScissorRect() {},
      setPipeline() { counts.setPipeline++ },
      setBindGroup() { counts.setBindGroup++ },
      draw() { counts.draw++ },
    }
    return { device, pass, counts }
  }

  // (1) After layer.destroy()
  const a = makeMockDevice()
  const layerA = await mod.createCustomShaderLayer(a.device, "bgra8unorm", "fn shade(uv: vec2f) -> vec4f { return vec4f(1.0); }")
  assert.equal(layerA.renderIntoPass(a.pass, 100, 50, 1.0, 2), true)
  assert.equal(a.counts.writeBuffer, 1)
  assert.equal(a.counts.draw, 1)
  layerA.destroy()
  assert.equal(a.counts.destroyed, 1)
  assert.equal(layerA.renderIntoPass(a.pass, 100, 50, 2.0, 2), false)
  assert.equal(a.counts.writeBuffer, 1)
  assert.equal(a.counts.setPipeline, 1)
  assert.equal(a.counts.setBindGroup, 1)
  assert.equal(a.counts.draw, 1)

  // (2) After resetSharedGpuDevice(device)
  const b = makeMockDevice()
  const layerB = await mod.createCustomShaderLayer(b.device, "bgra8unorm", "fn shade(uv: vec2f) -> vec4f { return vec4f(1.0); }")
  mod.resetSharedGpuDevice(b.device)
  assert.equal(layerB.renderIntoPass(b.pass, 100, 50, 1.0, 2), false)
  assert.equal(b.counts.writeBuffer, 0)
  assert.equal(b.counts.setPipeline, 0)
  assert.equal(b.counts.setBindGroup, 0)
  assert.equal(b.counts.draw, 0)
})

test("ShaderView render() batches all DOM reads before writes across multiple layers and reuses builtin Float32Array", async () => {
  const events = []
  const writeSnapshots = []
  const writeBufferRefs = new Set()

  const makeTrackedCanvas = (id, radiusPx) => {
    const parent = { __radius: `${radiusPx}px`, __id: id }
    let clipPathVal = ""
    let wVal = 0
    let hVal = 0
    const style = {
      get clipPath() { return clipPathVal },
      set clipPath(v) { events.push(`W:clipPath:${id}`); clipPathVal = v },
    }
    const attrs = new Map([["data-kova-wgsl", "fn shade(uv: vec2f) -> vec4f { return vec4f(1.0); }"]])
    return {
      isConnected: true,
      parentElement: parent,
      style,
      dataset: { kovaWgsl: "fn shade(uv: vec2f) -> vec4f { return vec4f(1.0); }", kovaUniforms: "" },
      get width() { return wVal },
      set width(v) { events.push(`W:width:${id}`); wVal = v },
      get height() { return hVal },
      set height(v) { events.push(`W:height:${id}`); hVal = v },
      checkVisibility() { events.push(`R:checkVisibility:${id}`); return true },
      matches: s => s === "canvas[data-kova-wgsl]" && attrs.has("data-kova-wgsl"),
      hasAttribute: k => attrs.has(k),
      removeAttribute: k => attrs.delete(k),
      getContext: () => ({
        configure() {},
        unconfigure() {},
        getCurrentTexture: () => ({ createView: () => ({}) }),
      }),
    }
  }

  const c1 = makeTrackedCanvas("L1", 8)
  const c2 = makeTrackedCanvas("L2", 12)
  const c3 = makeTrackedCanvas("L3", 16)

  const device = {
    limits: { maxTextureDimension2D: 4096 },
    lost: new Promise(() => {}),
    createShaderModule: () => ({}),
    createBindGroupLayout: () => ({}),
    createPipelineLayout: () => ({}),
    createRenderPipelineAsync: async () => ({}),
    createBuffer: ({ size }) => ({ size, destroy() {} }),
    createBindGroup: () => ({}),
    queue: {
      writeBuffer(_buf, _off, data) {
        writeBufferRefs.add(data)
        writeSnapshots.push(Array.from(data))
      },
      submit() {},
    },
    createCommandEncoder: () => ({
      beginRenderPass: () => ({ setPipeline() {}, setBindGroup() {}, draw() {}, end() {} }),
      finish: () => ({}),
    }),
  }

  await withIsolatedShaderEnv(
    [c1, c2, c3],
    async () => device,
    async env => {
      globalThis.getComputedStyle = el => {
        events.push(`R:getComputedStyle:${el.__id}`)
        return { borderTopLeftRadius: el.__radius }
      }
      await import("../../web/runtime/kova-ui-shader.mjs?case=read-write-batch-reuse")
      env.showAll([c1, c2, c3])
      // Frame 1 prepares pipelines
      await env.stepFrame(16)
      events.length = 0
      writeSnapshots.length = 0
      writeBufferRefs.clear()

      // Change parent radii & resize all 3 layers before Frame 2 to trigger both clipPath and canvas.width writes
      c1.parentElement.__radius = "10px"
      c2.parentElement.__radius = "14px"
      c3.parentElement.__radius = "18px"
      env.ro.callback([
        { target: c1, contentRect: { width: 120, height: 60 } },
        { target: c2, contentRect: { width: 140, height: 70 } },
        { target: c3, contentRect: { width: 160, height: 80 } },
      ])
      await env.stepFrame(1000)

      const firstWriteIdx = events.findIndex(e => e.startsWith("W:"))
      const lastReadIdx = events.findLastIndex(e => e.startsWith("R:"))
      assert.ok(firstWriteIdx > 0, "expected DOM writes in frame 2")
      assert.ok(lastReadIdx >= 0, "expected DOM reads in frame 2")
      assert.ok(lastReadIdx < firstWriteIdx, `all reads must precede all writes, got: ${events.join(", ")}`)

      // Builtin Float32Array must be reused across all 3 layers (single allocation) with exact per-layer contents
      assert.equal(writeBufferRefs.size, 1, "builtin Float32Array must be reused across all draws")
      assert.deepEqual(writeSnapshots, [
        [120, 60, 1, 1],
        [140, 70, 1, 1],
        [160, 80, 1, 1],
      ])
    },
  )
})
