const selector = 'canvas[data-kova-wgsl]'
const layers = new Map()
const pending = new Set()
const deviceLostListeners = new Set()
const compositorHooks = new Map()
const retiredDevices = new WeakSet()
const MAX_DYNAMIC_LAYER_RETRIES = 3
const MAX_STATIC_LAYER_RETRIES = 1
const builtinUniforms = new Float32Array(4)
let animation = 0, devicePromise, activeDevice = null, deviceGeneration = 0

function safeUnconfigure(context) {
    try { context?.unconfigure?.() } catch {}
}

function safeDestroyBuffer(buffer) {
    try { buffer?.destroy?.() } catch {}
}

function rebuildMatchingLayers(match) {
    for (const layer of Array.from(layers.values())) {
        if (!match(layer)) continue
        try {
            layer.retryCount = 0
            rebuild(layer)
        } catch (error) {
            console.error('ShaderView layer recovery failed', error)
        }
    }
}

function notifyDeviceLost(device, info, gen) {
    if (device && retiredDevices.has(device)) return
    if (gen !== undefined && gen !== deviceGeneration) return
    if (device && activeDevice && activeDevice !== device) return
    if (device) retiredDevices.add(device)
    deviceGeneration++
    devicePromise = undefined
    activeDevice = null
    rebuildMatchingLayers(layer => layer.gpu?.device === device || layer.setup)
    for (const listener of Array.from(deviceLostListeners)) {
        try { listener(info ?? { reason: 'unknown', message: 'GPUDevice lost' }, device) } catch {}
    }
}

async function requestDevice(env = globalThis, gen = deviceGeneration) {
    const gpu = env?.navigator?.gpu
    if (!gpu?.requestAdapter) return null
    const adapter = await gpu.requestAdapter()
    if (!adapter || gen !== deviceGeneration) return null
    const device = await adapter.requestDevice()
    if (!device) return null
    if (gen !== deviceGeneration || retiredDevices.has(device)) {
        retiredDevices.add(device)
        return null
    }
    activeDevice = device
    if (device.lost && typeof device.lost.then === 'function') {
        device.lost.then(info => notifyDeviceLost(device, info, gen)).catch(() => notifyDeviceLost(device, { reason: 'unknown' }, gen))
    }
    return device
}

export function getSharedGpuDevice(env = globalThis) {
    if (activeDevice && !retiredDevices.has(activeDevice)) return Promise.resolve(activeDevice)
    if (!devicePromise) {
        const gen = deviceGeneration
        let pending
        pending = requestDevice(env, gen).then(device => {
            if (!device && devicePromise === pending) devicePromise = undefined
            return device
        }, err => {
            if (devicePromise === pending) devicePromise = undefined
            if (gen === deviceGeneration) activeDevice = null
            throw err
        })
        devicePromise = pending
    }
    return devicePromise
}

export function prewarmSharedGpuDevice(env = globalThis) {
    if (!env?.navigator?.gpu) return Promise.resolve(null)
    return getSharedGpuDevice(env).catch(() => null)
}

export function resetSharedGpuDevice(failedDevice = null) {
    if (failedDevice && retiredDevices.has(failedDevice)) return
    if (failedDevice && activeDevice && activeDevice !== failedDevice) return
    const prev = failedDevice ?? activeDevice
    if (prev) retiredDevices.add(prev)
    deviceGeneration++
    devicePromise = undefined
    activeDevice = null
    rebuildMatchingLayers(layer => !prev || layer.gpu?.device === prev || layer.setup)
}

export function onSharedGpuDeviceLost(listener) {
    if (typeof listener !== 'function') return () => {}
    deviceLostListeners.add(listener)
    return () => deviceLostListeners.delete(listener)
}

export function getSharedGpuPreferredFormat(env = globalThis) {
    return env?.navigator?.gpu?.getPreferredCanvasFormat?.() ?? 'bgra8unorm'
}

export function registerShaderCompositorHook(canvas, hook) {
    if (!canvas || typeof hook !== 'function') return () => {}
    compositorHooks.set(canvas, hook)
    return () => {
        if (compositorHooks.get(canvas) === hook) compositorHooks.delete(canvas)
    }
}

export function unregisterShaderCompositorHook(canvas) {
    compositorHooks.delete(canvas)
}

export function shaderModule(source, hasUniforms) {
    return `
struct _kova_builtins { size: vec2f, time: f32, scale: f32 }
@group(0) @binding(0) var<uniform> kova: _kova_builtins;
${hasUniforms ? '@group(0) @binding(1) var<uniform> uniforms: Uniforms;' : ''}
${source}
struct _kova_vertex_output { @builtin(position) position: vec4f, @location(0) uv: vec2f }
@vertex fn _kova_vertex(@builtin(vertex_index) i: u32) -> _kova_vertex_output {
    let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return _kova_vertex_output(vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0), uv);
}
@fragment fn _kova_fragment(vertex: _kova_vertex_output) -> @location(0) vec4f {
    let rgba = shade(vertex.uv);
    let alpha = clamp(rgba.a, 0.0, 1.0);
    return vec4f(rgba.rgb * alpha, alpha);
}
`
}

function validUniforms(text) {
    return typeof text === 'string' && text.length <= 8192 && text.length % 32 === 0 && !/[^0-9a-f]/i.test(text)
}

function unpackUniforms(text) {
    if (!validUniforms(text))
        throw new Error('Invalid shader uniform buffer')
    const bytes = new Uint8Array(text.length / 2)
    for (let i = 0; i < bytes.length; ++i) bytes[i] = parseInt(text.slice(i * 2, i * 2 + 2), 16)
    return bytes
}

export async function createCustomShaderLayer(device, format, source, uniformsHex = '', env = globalThis) {
    const uniforms = unpackUniforms(uniformsHex)
    const module = device.createShaderModule({ code: shaderModule(source, uniforms.length > 0) })
    const gpuStage = env?.GPUShaderStage ?? globalThis.GPUShaderStage ?? { FRAGMENT: 2 }
    const bufUsage = env?.GPUBufferUsage ?? globalThis.GPUBufferUsage ?? { UNIFORM: 64, COPY_DST: 8 }
    const entries = [16, uniforms.length].filter(Boolean).map((minBindingSize, binding) => ({
        binding, visibility: gpuStage.FRAGMENT, buffer: { type: 'uniform', minBindingSize },
    }))
    const layout = device.createBindGroupLayout({ entries })
    const pipeline = await device.createRenderPipelineAsync({
        layout: device.createPipelineLayout({ bindGroupLayouts: [layout] }),
        vertex: { module, entryPoint: '_kova_vertex' },
        fragment: {
            module,
            entryPoint: '_kova_fragment',
            targets: [{
                format,
                blend: {
                    color: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
                    alpha: { srcFactor: 'one', dstFactor: 'one-minus-src-alpha', operation: 'add' },
                },
            }],
        },
    })
    const buffers = []
    let bindings
    try {
        for (const { buffer } of entries) {
            buffers.push(device.createBuffer({
                size: buffer.minBindingSize, usage: bufUsage.UNIFORM | bufUsage.COPY_DST,
            }))
        }
        bindings = device.createBindGroup({
            layout, entries: buffers.map((buffer, binding) => ({ binding, resource: { buffer } })),
        })
        if (uniforms.length) device.queue.writeBuffer(buffers[1], 0, uniforms)
    } catch (err) {
        for (const buffer of buffers) safeDestroyBuffer(buffer)
        throw err
    }
    let destroyed = false
    return {
        device, format, pipeline, bindings, buffers,
        renderIntoPass(pass, width, height, timeSec, scale, clipRect, targetWidth = null, targetHeight = null) {
            if (destroyed || retiredDevices.has(device)) return false
            const fw = Math.max(0, Math.floor(targetWidth ?? Math.max(1, Math.round(width * scale))))
            const fh = Math.max(0, Math.floor(targetHeight ?? Math.max(1, Math.round(height * scale))))
            if (fw <= 0 || fh <= 0) return false
            if (clipRect) {
                if (!Number.isFinite(clipRect.x) || !Number.isFinite(clipRect.y) ||
                    !Number.isFinite(clipRect.w) || !Number.isFinite(clipRect.h) ||
                    clipRect.w <= 0 || clipRect.h <= 0) {
                    return false
                }
                const sx = Math.max(0, Math.min(fw, Math.floor(clipRect.x)))
                const sy = Math.max(0, Math.min(fh, Math.floor(clipRect.y)))
                const ex = Math.max(0, Math.min(fw, Math.ceil(clipRect.x + clipRect.w)))
                const ey = Math.max(0, Math.min(fh, Math.ceil(clipRect.y + clipRect.h)))
                const sw = ex - sx
                const sh = ey - sy
                if (sw <= 0 || sh <= 0) return false
                if (typeof pass.setScissorRect === 'function') {
                    pass.setScissorRect(sx, sy, sw, sh)
                }
            } else if (typeof pass.setScissorRect === 'function') {
                pass.setScissorRect(0, 0, fw, fh)
            }
            builtinUniforms[0] = width
            builtinUniforms[1] = height
            builtinUniforms[2] = timeSec
            builtinUniforms[3] = scale
            device.queue.writeBuffer(buffers[0], 0, builtinUniforms)
            pass.setPipeline(pipeline)
            pass.setBindGroup(0, bindings)
            pass.draw(3)
            return true
        },
        destroy() {
            if (destroyed) return
            destroyed = true
            for (const buffer of buffers) safeDestroyBuffer(buffer)
        },
    }
}

function scheduleRetry(layer) {
    if (!layer || !layer.canvas?.isConnected || layers.get(layer.canvas) !== layer) return false
    if (!validUniforms(layer.uniforms)) return false
    const maxRetries = layer.isStatic ? MAX_STATIC_LAYER_RETRIES : MAX_DYNAMIC_LAYER_RETRIES
    const nextAttempt = (layer.retryCount ?? 0) + 1
    layer.retryCount = nextAttempt
    if (nextAttempt > maxRetries) return false
    wake(layer)
    return true
}

function schedulePrepareRetry(layer, revision) {
    if (layer.revision !== revision || layers.get(layer.canvas) !== layer) return
    scheduleRetry(layer)
}

function prepare(layer) {
    const revision = layer.revision
    let settled = false
    let task
    task = (async () => {
        let configuredContext = null
        const buffers = []
        try {
            const uniformText = layer.uniforms
            if (!validUniforms(uniformText)) {
                layer.uniformsValid = false
                return
            }
            const device = await getSharedGpuDevice(globalThis)
            if (!device) {
                schedulePrepareRetry(layer, revision)
                return
            }
            if (activeDevice !== device || retiredDevices.has(device) || !layer.canvas.isConnected ||
                layers.get(layer.canvas) !== layer || layer.revision !== revision) return
            const uniforms = unpackUniforms(uniformText)
            const format = getSharedGpuPreferredFormat(globalThis)
            const module = device.createShaderModule({ code: shaderModule(layer.source, uniforms.length > 0) })
            const entries = [16, uniforms.length].filter(Boolean).map((minBindingSize, binding) => ({
                binding, visibility: GPUShaderStage.FRAGMENT, buffer: { type: 'uniform', minBindingSize },
            }))
            const layout = device.createBindGroupLayout({ entries })
            const pipeline = await device.createRenderPipelineAsync({
                layout: device.createPipelineLayout({ bindGroupLayouts: [layout] }),
                vertex: { module, entryPoint: '_kova_vertex' },
                fragment: { module, entryPoint: '_kova_fragment', targets: [{ format }] },
            })
            if (activeDevice !== device || retiredDevices.has(device) || !layer.canvas.isConnected ||
                layers.get(layer.canvas) !== layer || layer.revision !== revision) return
            const context = layer.canvas.getContext('webgpu')
            if (!context) {
                schedulePrepareRetry(layer, revision)
                return
            }
            context.configure({ device, format, alphaMode: 'premultiplied' })
            configuredContext = context
            for (const { buffer } of entries) {
                buffers.push(device.createBuffer({
                    size: buffer.minBindingSize, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
                }))
            }
            const bindings = device.createBindGroup({
                layout, entries: buffers.map((buffer, binding) => ({ binding, resource: { buffer } })),
            })
            if (uniforms.length) device.queue.writeBuffer(buffers[1], 0, uniforms)
            layer.gpu = { device, context, pipeline, bindings, buffers }
            layer.uploaded = uniformText
            configuredContext = null
            wake(layer)
        } catch (error) {
            safeUnconfigure(configuredContext)
            for (const buffer of buffers) safeDestroyBuffer(buffer)
            console.error('ShaderView pipeline could not be created', error)
            schedulePrepareRetry(layer, revision)
        } finally {
            settled = true
            if (layer.setup === task) layer.setup = undefined
        }
    })()
    if (!settled) layer.setup = task
    return task
}

function releaseGpu(layer) {
    if (!layer) return
    const gpu = layer.gpu
    Object.assign(layer, {
        gpu: undefined, setup: undefined, uploaded: undefined,
        frameWidth: undefined, frameHeight: undefined, scale: undefined,
    })
    if (gpu) {
        safeUnconfigure(gpu.context)
        if (Array.isArray(gpu.buffers)) {
            for (const buffer of gpu.buffers) safeDestroyBuffer(buffer)
        }
    }
}

function rebuild(layer) {
    releaseGpu(layer)
    layer.revision++
    wake(layer)
}

function cornerPath(width, height, radius) {
    if (!radius) return ''
    // Two cubic segments per corner, tangent to each other and to both edges.
    const middle = Math.pow(0.5, 0.25)
    const corners = [
        [width - radius, 0, 1, 0], [width, height - radius, 0, 1],
        [radius, height, -1, 0], [0, radius, 0, -1],
    ]
    return 'path("' + corners.map(([x, y, dx, dy], i) => {
        const point = (u, v) => `${x + radius * (dx * u - dy * v)} ${y + radius * (dy * u + dx * v)}`
        return `${i ? 'L' : 'M'}${point(0, 0)} C${point(0.45, 0)} ${point(2 * middle - 1, 0)} ` +
            `${point(middle, 1 - middle)} C${point(1, 2 * (1 - middle))} ${point(1, 0.55)} ${point(1, 1)}`
    }).join(' ') + ' Z")'
}

function wake(layer) {
    if (!layer || layers.get(layer.canvas) !== layer) return
    if (!layer.visible || (typeof document !== 'undefined' && document.hidden)) return
    if (!validUniforms(layer.uniforms)) return
    pending.add(layer)
    if (!animation && typeof requestAnimationFrame === 'function') animation = requestAnimationFrame(render)
}

function failRender(layer, error) {
    console.error('ShaderView render failed', error)
    releaseGpu(layer)
    layer.revision++
    scheduleRetry(layer)
}

function render(time) {
    animation = 0
    const work = Array.from(pending)
    pending.clear()
    const hidden = typeof document !== 'undefined' && document.hidden
    const active = []
    for (const layer of work) {
        try {
            const { width, height, canvas } = layer
            if (layers.get(canvas) !== layer || !layer.visible || !width || !height || !canvas.isConnected ||
                hidden || canvas.checkVisibility?.({ opacityProperty: true, visibilityProperty: true }) === false) continue
            if (!validUniforms(layer.uniforms)) {
                layer.uniformsValid = false
                continue
            }
            const parentStyle = canvas.parentElement ? getComputedStyle(canvas.parentElement) : null
            const radius = Math.min(width / 2, height / 2,
                parseFloat(parentStyle?.borderTopLeftRadius) || 0)
            active.push({ layer, radius })
        } catch (error) {
            failRender(layer, error)
        }
    }
    const dpr = (typeof window !== 'undefined' ? window.devicePixelRatio : 1) || 1
    for (const { layer, radius } of active) {
        try {
            const { width, height, canvas } = layer
            if (radius !== layer.radius || width !== layer.clipWidth || height !== layer.clipHeight) {
                canvas.style.clipPath = cornerPath(width, height, radius)
                Object.assign(layer, { radius, clipWidth: width, clipHeight: height })
            }
            if (!layer.gpu) {
                if (!layer.setup) prepare(layer)
                continue
            }
            const { device, context, pipeline, bindings, buffers } = layer.gpu
            if (retiredDevices.has(device) || (activeDevice && activeDevice !== device)) {
                rebuild(layer)
                continue
            }
            const limit = device.limits?.maxTextureDimension2D || 4096
            const scale = Math.min(dpr, limit / width, limit / height)
            if (layer.isStatic && layer.frameWidth === width && layer.frameHeight === height &&
                layer.scale === scale && layer.uploaded === layer.uniforms) continue
            if (layer.uploaded !== layer.uniforms) {
                const bytes = unpackUniforms(layer.uniforms)
                if (bytes.length !== (buffers[1]?.size ?? 0)) {
                    rebuild(layer)
                    continue
                }
                device.queue.writeBuffer(buffers[1], 0, bytes)
                layer.uploaded = layer.uniforms
            }
            const pixelWidth = Math.max(1, Math.round(width * scale))
            const pixelHeight = Math.max(1, Math.round(height * scale))
            if (canvas.width !== pixelWidth) canvas.width = pixelWidth
            if (canvas.height !== pixelHeight) canvas.height = pixelHeight
            builtinUniforms[0] = width
            builtinUniforms[1] = height
            builtinUniforms[2] = time / 1000
            builtinUniforms[3] = scale
            device.queue.writeBuffer(buffers[0], 0, builtinUniforms)
            const encoder = device.createCommandEncoder()
            const view = context.getCurrentTexture().createView()
            const pass = encoder.beginRenderPass({
                colorAttachments: [{
                    view, clearValue: [0, 0, 0, 0],
                    loadOp: 'clear', storeOp: 'store',
                }],
            })
            pass.setPipeline(pipeline)
            pass.setBindGroup(0, bindings)
            pass.draw(3)
            const hook = compositorHooks.get(canvas)
            if (hook) hook({ device, encoder, pass, view, width, height, pixelWidth, pixelHeight, scale, time })
            pass.end()
            device.queue.submit([encoder.finish()])
            Object.assign(layer, { frameWidth: width, frameHeight: height, scale, retryCount: 0 })
            if (!layer.isStatic) wake(layer)
        } catch (error) {
            failRender(layer, error)
        }
    }
}

const intersection = typeof IntersectionObserver === 'function' ? new IntersectionObserver(entries => {
    for (const entry of entries) {
        const layer = layers.get(entry.target)
        if (!layer) continue
        layer.visible = entry.isIntersecting && entry.intersectionRect.width > 0 && entry.intersectionRect.height > 0
        if (layer.visible) wake(layer)
        else pending.delete(layer)
    }
}) : null
const resize = typeof ResizeObserver === 'function' ? new ResizeObserver(entries => {
    for (const entry of entries) {
        const layer = layers.get(entry.target)
        if (!layer) continue
        const { width, height } = entry.contentRect
        Object.assign(layer, { width, height })
        wake(layer)
    }
}) : null

function mount(canvas) {
    if (!canvas?.isConnected) return
    const existing = layers.get(canvas)
    if (existing) return existing
    const rawUniforms = canvas.dataset.kovaUniforms ?? ''
    const uniformsValid = validUniforms(rawUniforms)
    if (!uniformsValid) {
        console.error('ShaderView invalid uniform buffer ignored')
    }
    const layer = {
        canvas, source: canvas.dataset.kovaWgsl ?? '', uniforms: rawUniforms,
        uniformsValid,
        isStatic: canvas.hasAttribute('data-kova-shader-static'), visible: false, revision: 0,
        retryCount: 0,
    }
    layers.set(canvas, layer)
    intersection?.observe(canvas)
    resize?.observe(canvas)
    return layer
}

function teardownLayer(canvas) {
    if (!canvas) return
    compositorHooks.delete(canvas)
    const layer = layers.get(canvas)
    if (!layer) return
    intersection?.unobserve(canvas)
    resize?.unobserve(canvas)
    pending.delete(layer)
    layers.delete(canvas)
    layer.revision++
    releaseGpu(layer)
}

function isShaderCanvas(node) {
    return typeof node?.matches === 'function' ? node.matches(selector) : Boolean(node?.hasAttribute?.('data-kova-wgsl'))
}

function isWithinNode(root, target) {
    if (!root || !target) return false
    if (root === target) return true
    if (typeof root.contains === 'function') return root.contains(target)
    for (let cur = target.parentNode ?? target.parentElement; cur; cur = cur.parentNode ?? cur.parentElement) {
        if (cur === root) return true
    }
    return false
}

function unmount(canvas) {
    if (canvas?.isConnected && (!layers.has(canvas) || isShaderCanvas(canvas))) return // Moving a native child preserves the retained frame.
    teardownLayer(canvas)
}

function forCanvases(node, visit) {
    if (node?.matches?.(selector)) visit(node)
    node?.querySelectorAll?.(selector).forEach(visit)
}

function forRemovedCanvases(node, visit) {
    if (!node) return
    const seen = new Set()
    const emit = target => {
        if (target && !seen.has(target)) {
            seen.add(target)
            visit(target)
        }
    }
    if (node.matches?.(selector) || layers.has(node) || compositorHooks.has(node)) emit(node)
    node.querySelectorAll?.(selector).forEach(emit)
    for (const canvas of Array.from(layers.keys())) {
        if (isWithinNode(node, canvas)) emit(canvas)
    }
    for (const canvas of Array.from(compositorHooks.keys())) {
        if (isWithinNode(node, canvas)) emit(canvas)
    }
}

function updateShader(canvas, layer) {
    if (!canvas.hasAttribute('data-kova-wgsl')) {
        teardownLayer(canvas)
        return
    }
    const source = canvas.dataset.kovaWgsl ?? ''
    const rawUniforms = canvas.dataset.kovaUniforms ?? ''
    const isStatic = canvas.hasAttribute('data-kova-shader-static')
    const rawValid = validUniforms(rawUniforms)
    if (!rawValid) {
        console.error('ShaderView invalid uniform buffer ignored')
        if (!layer.uniformsValid) {
            Object.assign(layer, { source, uniforms: rawUniforms, isStatic })
            pending.delete(layer)
            releaseGpu(layer)
            return
        }
    }
    const uniforms = rawValid ? rawUniforms : layer.uniforms
    if (source === layer.source && uniforms === layer.uniforms && isStatic === layer.isStatic && layer.uniformsValid) return
    const pipeline = source !== layer.source || uniforms.length !== layer.uniforms.length || !layer.uniformsValid
    Object.assign(layer, { source, uniforms, uniformsValid: true, isStatic, retryCount: 0 })
    if (pipeline) rebuild(layer)
    else wake(layer)
}

if (typeof navigator !== 'undefined' && navigator.gpu && typeof document !== 'undefined' && typeof MutationObserver === 'function') {
    forCanvases(document, mount)
    new MutationObserver(records => {
        for (const record of records) {
            if (record.type === 'childList') {
                record.removedNodes.forEach(node => forRemovedCanvases(node, unmount))
                record.addedNodes.forEach(node => forCanvases(node, mount))
            } else if (record.attributeName === 'data-kova-wgsl' ||
                record.attributeName === 'data-kova-uniforms' ||
                record.attributeName === 'data-kova-shader-static') {
                const layer = layers.get(record.target)
                if (layer) {
                    if (!record.target.hasAttribute('data-kova-wgsl')) {
                        teardownLayer(record.target)
                        continue
                    }
                    if (record.attributeName === 'data-kova-uniforms' &&
                        !validUniforms(record.target.dataset.kovaUniforms ?? '')) {
                        console.error('ShaderView invalid uniform buffer ignored')
                        continue
                    }
                    updateShader(record.target, layer)
                } else if (record.attributeName === 'data-kova-wgsl') {
                    if (!record.target.hasAttribute('data-kova-wgsl')) {
                        teardownLayer(record.target)
                    } else {
                        forCanvases(record.target, mount)
                    }
                }
            } else if (!layers.has(record.target)) {
                forCanvases(record.target, canvas => wake(layers.get(canvas)))
            }
        }
    }).observe(document, {
        subtree: true, childList: true, attributes: true,
        attributeFilter: ['class', 'style', 'hidden', 'data-kova-wgsl', 'data-kova-uniforms',
            'data-kova-shader-static'],
    })
    const wakeAll = () => layers.forEach(layer => {
        layer.retryCount = 0
        wake(layer)
    })
    document.addEventListener('visibilitychange', wakeAll)
    window.addEventListener('resize', wakeAll)
}
