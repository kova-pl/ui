// Bind an existing SSR/SPA or self-drawn surface. The emitter owns shader and tape replay.
// Leave native controls above the surface in the ordinary DOM tab order.
const bindings = new WeakMap()

// Unified LogicalKey / PhysicalKey (USB HID Page 0x07) / ModMask aligned with x/ui/events.kova.
export const LogicalKey = Object.freeze({
    Enter: 0x110000, Tab: 0x110001, Escape: 0x110002, Backspace: 0x110003,
    Delete: 0x110004, Insert: 0x110005, Home: 0x110006, End: 0x110007,
    PageUp: 0x110008, PageDown: 0x110009, ArrowLeft: 0x11000A, ArrowRight: 0x11000B,
    ArrowUp: 0x11000C, ArrowDown: 0x11000D,
    F1: 0x11000E, F2: 0x11000F, F3: 0x110010, F4: 0x110011, F5: 0x110012, F6: 0x110013,
    F7: 0x110014, F8: 0x110015, F9: 0x110016, F10: 0x110017, F11: 0x110018, F12: 0x110019,
})

export const PhysicalKey = Object.freeze({
    KeyA: 0x0004, Enter: 0x0028, Escape: 0x0029, Backspace: 0x002A, Tab: 0x002B, Space: 0x002C,
    Minus: 0x002D, Equal: 0x002E, BracketLeft: 0x002F, BracketRight: 0x0030, Backslash: 0x0031,
    Semicolon: 0x0033, Quote: 0x0034, Backquote: 0x0035, Comma: 0x0036, Period: 0x0037,
    Slash: 0x0038, CapsLock: 0x0039,
    F1: 0x003A, F2: 0x003B, F3: 0x003C, F4: 0x003D, F5: 0x003E, F6: 0x003F,
    F7: 0x0040, F8: 0x0041, F9: 0x0042, F10: 0x0043, F11: 0x0044, F12: 0x0045,
    Insert: 0x0049, Home: 0x004A, PageUp: 0x004B, Delete: 0x004C, End: 0x004D, PageDown: 0x004E,
    ArrowRight: 0x004F, ArrowLeft: 0x0050, ArrowDown: 0x0051, ArrowUp: 0x0052,
    ControlLeft: 0x00E0, ShiftLeft: 0x00E1, AltLeft: 0x00E2, MetaLeft: 0x00E3,
    ControlRight: 0x00E4, ShiftRight: 0x00E5, AltRight: 0x00E6, MetaRight: 0x00E7,
})

export const ModMask = Object.freeze({
    Shift: 1,
    Control: 2,
    Alt: 4,
    Meta: 8,
    CapsLock: 16,
    AltGr: 32,
})

const DOM_CODE_TO_HID = new Map([
    ['Enter', 0x0028], ['NumpadEnter', 0x0028], ['Escape', 0x0029], ['Backspace', 0x002A],
    ['Tab', 0x002B], ['Space', 0x002C], ['Minus', 0x002D], ['Equal', 0x002E],
    ['BracketLeft', 0x002F], ['BracketRight', 0x0030], ['Backslash', 0x0031],
    ['IntlBackslash', 0x0064], ['Semicolon', 0x0033], ['Quote', 0x0034], ['Backquote', 0x0035],
    ['Comma', 0x0036], ['Period', 0x0037], ['Slash', 0x0038], ['CapsLock', 0x0039],
    ['Insert', 0x0049], ['Home', 0x004A], ['PageUp', 0x004B], ['Delete', 0x004C],
    ['End', 0x004D], ['PageDown', 0x004E],
    ['ArrowRight', 0x004F], ['ArrowLeft', 0x0050], ['ArrowDown', 0x0051], ['ArrowUp', 0x0052],
    ['ControlLeft', 0x00E0], ['ShiftLeft', 0x00E1], ['AltLeft', 0x00E2], ['MetaLeft', 0x00E3],
    ['OSLeft', 0x00E3], ['ControlRight', 0x00E4], ['ShiftRight', 0x00E5],
    ['AltRight', 0x00E6], ['MetaRight', 0x00E7], ['OSRight', 0x00E7],
])

for (let i = 0; i < 26; i++) {
    DOM_CODE_TO_HID.set('Key' + String.fromCharCode(65 + i), 0x0004 + i)
}
for (let i = 1; i <= 9; i++) {
    DOM_CODE_TO_HID.set('Digit' + i, 0x001E + (i - 1))
}
DOM_CODE_TO_HID.set('Digit0', 0x0027)
for (let i = 1; i <= 12; i++) {
    DOM_CODE_TO_HID.set('F' + i, 0x003A + (i - 1))
}

const DOM_KEY_TO_LOGICAL = new Map([
    ['Enter', LogicalKey.Enter], ['Tab', LogicalKey.Tab], ['Escape', LogicalKey.Escape],
    ['Esc', LogicalKey.Escape], ['Backspace', LogicalKey.Backspace], ['Delete', LogicalKey.Delete],
    ['Del', LogicalKey.Delete], ['Insert', LogicalKey.Insert], ['Home', LogicalKey.Home],
    ['End', LogicalKey.End], ['PageUp', LogicalKey.PageUp], ['PageDown', LogicalKey.PageDown],
    ['ArrowLeft', LogicalKey.ArrowLeft], ['ArrowRight', LogicalKey.ArrowRight],
    ['ArrowUp', LogicalKey.ArrowUp], ['ArrowDown', LogicalKey.ArrowDown],
])
for (let i = 1; i <= 12; i++) {
    DOM_KEY_TO_LOGICAL.set('F' + i, LogicalKey.F1 + (i - 1))
}

export function detectIsMac(nav = globalThis.navigator) {
    const plat = nav?.userAgentData?.platform ?? nav?.platform ?? nav?.userAgent ?? ''
    return /mac|iphone|ipad|ipod/i.test(plat)
}

export function mapDomCodeToHid(code) {
    if (typeof code !== 'string' || !code) return 0
    return DOM_CODE_TO_HID.get(code) ?? 0
}

export function mapDomKeyToLogical(key) {
    if (typeof key !== 'string' || !key) return 0
    const named = DOM_KEY_TO_LOGICAL.get(key)
    if (named !== undefined) return named
    const cp = key.codePointAt(0)
    if (cp !== undefined && [...key].length === 1 && cp >= 0x20 && cp !== 0x7F) return cp
    return 0
}

export function computeModifierMask(event, { isMac = detectIsMac() } = {}) {
    let mods = 0
    if (event.shiftKey) mods |= ModMask.Shift
    if (event.ctrlKey) mods |= ModMask.Control
    if (event.altKey) mods |= ModMask.Alt
    if (event.metaKey) mods |= ModMask.Meta
    if (event.getModifierState?.('CapsLock')) mods |= ModMask.CapsLock

    const altGraphActive =
        event.getModifierState?.('AltGraph') === true ||
        event.key === 'AltGraph' ||
        (!isMac && event.code === 'AltRight' && event.ctrlKey && event.altKey)
    if (altGraphActive) {
        // Align with x/ui/events.kova: (mods & 0xF9) | MOD_ALT_GR
        mods = (mods & 0xF9) | ModMask.AltGr
    }
    return mods
}

export function isPrimaryShortcut(mods, isMac = detectIsMac()) {
    const primary = isMac ? ModMask.Meta : ModMask.Control
    const secondary = isMac ? ModMask.Control : ModMask.Meta
    return (mods & primary) !== 0 && (mods & secondary) === 0 && (mods & ModMask.AltGr) === 0
}

export function normalizeKeyEvent(event, { isMac = detectIsMac() } = {}) {
    const mods = computeModifierMask(event, { isMac })
    const code = mapDomCodeToHid(event.code)
    const key = mapDomKeyToLogical(event.key)
    const isUp = event.type === 'keyup'
    const action = isUp ? 'Up' : (event.repeat ? 'Repeat' : 'Down')
    const printable = !isUp && key >= 0x20 && key < 0x110000 &&
        (mods & (ModMask.Control | ModMask.Meta)) === 0
    return {
        type: event.type,
        key,
        code,
        domCode: event.code ?? '',
        domKey: event.key ?? '',
        mods,
        repeat: Boolean(!isUp && event.repeat),
        action,
        text: printable ? event.key : '',
        isComposing: Boolean(event.isComposing || event.keyCode === 229 || event.key === 'Process'),
        isMac,
        primaryShortcut: isPrimaryShortcut(mods, isMac),
        timestampMs: Math.round(event.timeStamp ?? 0),
    }
}

export function normalizeWheelEvent(event, { lineHeightPx = 16, pageHeightPx = 400, isMac = detectIsMac() } = {}) {
    const mode = Number(event.deltaMode ?? 0)
    const rawX = Number(event.deltaX ?? 0)
    const rawY = Number(event.deltaY ?? 0)
    const scale = mode === 1 ? lineHeightPx : (mode === 2 ? pageHeightPx : 1)
    const dx = rawX * scale
    const dy = rawY * scale
    const precise = mode === 0
    const mods = computeModifierMask(event, { isMac })
    // Browsers synthesize WheelEvent with ctrlKey=true for trackpad pinch-zoom gestures.
    const isPinchZoom = Boolean(event.ctrlKey)
    return {
        dx,
        dy,
        deltaX: rawX,
        deltaY: rawY,
        deltaMode: mode,
        precise,
        isPinchZoom,
        zoomDelta: isPinchZoom ? -dy * 0.01 : 0,
        mods,
    }
}

export function bindHybrid(canvas, dispatch, options = {}) {
    const isCanvas = typeof HTMLCanvasElement !== 'undefined'
        ? canvas instanceof HTMLCanvasElement
        : Boolean(canvas && typeof canvas.getBoundingClientRect === 'function' && typeof canvas.addEventListener === 'function')
    if (!isCanvas || canvas.hasAttribute?.('data-kova-wgsl'))
        throw new TypeError('Expected the foreground canvas')
    if (typeof dispatch !== 'function') throw new TypeError('Expected a synchronous handler')
    bindings.get(canvas)?.()
    const controller = new AbortController()
    const captures = new Set()
    const heldKeys = new Map()
    const isMac = options.isMac ?? detectIsMac()
    const doc = options.document ?? canvas.ownerDocument ?? globalThis.document
    const win = options.window ?? doc?.defaultView ?? globalThis.window
    const imeProxy = options.imeProxy ?? null
    const onFocusLost = typeof options.onFocusLost === 'function' ? options.onFocusLost : null

    const listen = (target, type, callback, opts = {}) => target?.addEventListener?.(type, callback,
        { signal: controller.signal, ...opts })
    const release = id => {
        const had = captures.delete(id)
        if (canvas.hasPointerCapture?.(id)) canvas.releasePointerCapture(id)
        return had
    }
    const releaseAllOnBlur = reason => {
        for (const id of [...captures]) {
            release(id)
            dispatch({ type: 'pointercancel', pointerId: id, reason })
        }
        for (const [hidCode, keyInfo] of [...heldKeys]) {
            heldKeys.delete(hidCode)
            dispatch({
                ...keyInfo,
                type: 'keyup',
                action: 'Reset',
                repeat: false,
                text: '',
                reason,
            })
        }
        imeProxy?.onFocusLost?.(reason)
        onFocusLost?.(reason)
    }
    const dispose = () => {
        if (controller.signal.aborted) return
        controller.abort()
        for (const id of [...captures]) release(id)
        heldKeys.clear()
        bindings.delete(canvas)
    }
    bindings.set(canvas, dispose)

    function forward(event) {
        const rect = canvas.getBoundingClientRect()
        const id = event.pointerId
        const end = event.type === 'pointercancel' || event.type === 'pointerup'
        try {
            const payload = {
                type: event.type, x: event.clientX - rect.left, y: event.clientY - rect.top,
                button: event.button, pointerId: id, pointerType: event.pointerType,
                deltaX: event.deltaX, deltaY: event.deltaY, deltaMode: event.deltaMode,
            }
            if (event.type === 'wheel') {
                const norm = normalizeWheelEvent(event, {
                    lineHeightPx: options.lineHeightPx,
                    pageHeightPx: options.pageHeightPx,
                    isMac,
                })
                payload.dx = norm.dx
                payload.dy = norm.dy
                payload.precise = norm.precise
                payload.isPinchZoom = norm.isPinchZoom
                payload.zoomDelta = norm.zoomDelta
                payload.mods = norm.mods
            }
            const handled = dispatch(payload)
            if (handled !== true || controller.signal.aborted) return
            if (event.type === 'pointerdown' && canvas.isConnected) {
                canvas.setPointerCapture?.(id)
                captures.add(id)
            }
            event.preventDefault()
        } finally {
            if (end) release(id)
        }
    }

    for (const type of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel', 'wheel', 'contextmenu'])
        listen(canvas, type, forward, { passive: false })

    listen(canvas, 'lostpointercapture', event => {
        if (captures.delete(event.pointerId)) {
            dispatch({
                type: 'pointercancel',
                pointerId: event.pointerId,
                pointerType: event.pointerType,
                reason: 'lostpointercapture',
            })
            imeProxy?.onFocusLost?.('lostpointercapture')
            onFocusLost?.('lostpointercapture')
        }
    })

    const keyTarget = options.keyboardTarget ?? canvas
    if (options.bindKeyboard !== false) {
        const forwardKey = event => {
            const norm = normalizeKeyEvent(event, { isMac })
            if (norm.code !== 0) {
                if (event.type === 'keyup') heldKeys.delete(norm.code)
                else heldKeys.set(norm.code, norm)
            }
            const handled = dispatch(norm)
            if (handled === true) event.preventDefault?.()
        }
        listen(keyTarget, 'keydown', forwardKey)
        listen(keyTarget, 'keyup', forwardKey)
    }

    if (options.bindWindowLifecycle !== false) {
        listen(win, 'blur', () => releaseAllOnBlur('window_blur'))
        listen(doc, 'visibilitychange', () => {
            if (doc.hidden || doc.visibilityState === 'hidden') {
                releaseAllOnBlur('visibility_hidden')
            }
        })
    }

    return dispose
}
