// Bind an existing SSR/SPA surface. The emitter owns shader and tape replay.
// Leave native controls above the surface in the ordinary DOM tab order.
const bindings = new WeakMap()

export function bindHybrid(canvas, dispatch) {
    if (!(canvas instanceof HTMLCanvasElement) || canvas.hasAttribute('data-kova-wgsl'))
        throw new TypeError('Expected the foreground canvas')
    if (typeof dispatch !== 'function') throw new TypeError('Expected a synchronous handler')
    bindings.get(canvas)?.()
    const controller = new AbortController()
    const captures = new Set()
    const listen = (type, callback) => canvas.addEventListener(type, callback,
        { signal: controller.signal, passive: false })
    const release = id => {
        captures.delete(id)
        if (canvas.hasPointerCapture(id)) canvas.releasePointerCapture(id)
    }
    const dispose = () => {
        if (controller.signal.aborted) return
        controller.abort()
        for (const id of captures) release(id)
        bindings.delete(canvas)
    }
    bindings.set(canvas, dispose)
    function forward(event) {
        const rect = canvas.getBoundingClientRect()
        const id = event.pointerId
        const end = event.type === 'pointercancel' || event.type === 'pointerup'
        try {
            const handled = dispatch({
                type: event.type, x: event.clientX - rect.left, y: event.clientY - rect.top,
                button: event.button, pointerId: id, pointerType: event.pointerType,
                deltaX: event.deltaX, deltaY: event.deltaY, deltaMode: event.deltaMode,
            })
            if (handled !== true || controller.signal.aborted) return
            if (event.type === 'pointerdown' && canvas.isConnected) {
                canvas.setPointerCapture(id)
                captures.add(id)
            }
            event.preventDefault()
        } finally {
            if (end) release(id)
        }
    }
    for (const type of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel', 'wheel', 'contextmenu'])
        listen(type, forward)
    listen('lostpointercapture', event => {
        if (captures.delete(event.pointerId))
            dispatch({ type: 'pointercancel', pointerId: event.pointerId, pointerType: event.pointerType })
    })
    return dispose
}
