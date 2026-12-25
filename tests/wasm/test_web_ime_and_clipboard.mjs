import assert from 'node:assert/strict'
import test from 'node:test'

import {
    computeScreenImeAnchor,
    createInputImeRouterMirror,
    createWebImeProxy,
    ImePhase,
    InputActorOrigin,
    RouterRejectReason,
} from '../../web/runtime/kova-ui-ime.mjs'

import {
    bindCanvasInput,
    computeModifierMask,
    isPrimaryShortcut,
    LogicalKey,
    mapDomCodeToHid,
    mapDomKeyToLogical,
    ModMask,
    normalizeKeyEvent,
    normalizeWheelEvent,
    PhysicalKey,
} from '../../web/runtime/kova-ui-input.mjs'

import {
    createAsyncClipboardBridge,
    createTransferImports,
    createWebTransfer,
    DEFAULT_CLIPBOARD_LIMIT_BYTES,
    encodeTransfer,
    readClipboardDataTransfer,
    TransferErrorCode,
    writeClipboardDataTransfer,
} from '../../web/runtime/web_transfer.mjs'

const enc = s => new TextEncoder().encode(s)
const flush = () => new Promise(resolve => setImmediate(resolve))

function createMockDomEnv({ canvasRect = { left: 120, top: 80, width: 800, height: 600 } } = {}) {
    class MockWindow extends EventTarget {}
    class MockDocument extends EventTarget {
        hidden = false
        visibilityState = 'visible'
        defaultView = null
        body = {
            children: [],
            appendChild(el) {
                this.children.push(el)
                el.parentNode = this
                return el
            },
        }
        createElement(tag) {
            const el = new MockElement(tag, this)
            return el
        }
    }
    class MockElement extends EventTarget {
        constructor(tagName, ownerDocument) {
            super()
            this.tagName = tagName.toUpperCase()
            this.ownerDocument = ownerDocument
            this.style = {}
            this.attrs = new Map()
            this.value = ''
            this.selectionStart = 0
            this.selectionEnd = 0
            this.tabIndex = 0
            this.spellcheck = true
            this.focused = false
            this.isConnected = true
            this.parentNode = null
            this.parentElement = ownerDocument.body
            this.captures = new Set()
        }
        setAttribute(k, v) { this.attrs.set(k, String(v)) }
        getAttribute(k) { return this.attrs.get(k) ?? null }
        hasAttribute(k) { return this.attrs.has(k) }
        focus() { this.focused = true }
        blur() { this.focused = false }
        setSelectionRange(a, b) { this.selectionStart = a; this.selectionEnd = b }
        remove() {
            if (this.parentNode?.children) {
                const idx = this.parentNode.children.indexOf(this)
                if (idx >= 0) this.parentNode.children.splice(idx, 1)
            }
            this.parentNode = null
            this.isConnected = false
        }
        getBoundingClientRect() { return { ...canvasRect } }
        setPointerCapture(id) { this.captures.add(id) }
        hasPointerCapture(id) { return this.captures.has(id) }
        releasePointerCapture(id) { this.captures.delete(id) }
    }

    const win = new MockWindow()
    const doc = new MockDocument()
    doc.defaultView = win
    const canvas = doc.createElement('canvas')
    doc.body.appendChild(canvas)
    return { win, doc, canvas }
}

function fire(target, type, props = {}) {
    const ev = new Event(type, { cancelable: true })
    Object.assign(ev, props)
    target.dispatchEvent(ev)
    return ev
}

test('IME proxy anchors hidden <textarea> to BoxAwareImeGeometry within < 2px across scroll, zoom, and container offset', () => {
    const { win, doc, canvas } = createMockDomEnv({
        canvasRect: { left: 140.5, top: 96.25, width: 900, height: 600 },
    })
    const proxy = createWebImeProxy(canvas, { window: win, document: doc })
    try {
        assert.equal(proxy.textarea.getAttribute('aria-hidden'), 'true')
        assert.equal(proxy.textarea.getAttribute('data-kova-ime-proxy'), 'true')
        assert.equal(proxy.textarea.style.opacity, '0')
        assert.equal(proxy.textarea.style.pointerEvents, 'none')
        assert.equal(proxy.textarea.tabIndex, -1)

        const geometry = {
            paragraph_bounds: { x: 20, y: 10, w: 320, h: 48 },
            caret_rect: { x: 184.4, y: 52.0, w: 2.0, h: 20.0 },
            ime_candidate_anchor: { x: 184.4, y: 72.0, w: 2.0, h: 20.0 },
        }
        const transform = {
            scrollX: 34.4,
            scrollY: 12.0,
            scaleX: 1.5,
            scaleY: 1.5,
            containerOffsetX: 10.0,
            containerOffsetY: 4.0,
            viewport: { x: 0, y: 0, w: 1920, h: 1080 },
        }

        proxy.focusTarget(101, true, geometry, transform)
        assert.equal(proxy.active, true)
        assert.equal(proxy.textarea.focused, true)

        // Expected: x = 140.5 + 10 + (184.4 - 34.4) * 1.5 = 375.5
        // Expected: y = 96.25 + 4 + (72.0 - 12.0) * 1.5 = 190.25
        const expectedX = 375.5
        const expectedY = 190.25
        const actualX = parseFloat(proxy.textarea.style.left)
        const actualY = parseFloat(proxy.textarea.style.top)
        assert.ok(Math.abs(actualX - expectedX) < 2, `actualX=${actualX} expected=${expectedX}`)
        assert.ok(Math.abs(actualY - expectedY) < 2, `actualY=${actualY} expected=${expectedY}`)
        assert.equal(proxy.lastAnchor.x, expectedX)
        assert.equal(proxy.lastAnchor.y, expectedY)

        // Pure helper also clamps cleanly to viewport bounds
        const clamped = computeScreenImeAnchor(
            { ime_candidate_anchor: { x: 5000, y: 5000, w: 2, h: 18 } },
            { left: 0, top: 0, width: 800, height: 600 },
            { viewport: { x: 0, y: 0, w: 800, h: 600 } },
        )
        assert.equal(clamped.x, 798)
        assert.equal(clamped.y, 598)
    } finally {
        proxy.dispose()
    }
})

test('Chinese IME continuous composition, DuplicatePostCommitChar guard, Esc cancel, and focus switch leave zero garbage', () => {
    const { win, doc, canvas } = createMockDomEnv()
    const events = []
    let clock = 1000
    const proxy = createWebImeProxy(canvas, {
        window: win,
        document: doc,
        now: () => clock,
        onEvent: ev => events.push(ev),
    })

    try {
        proxy.focusTarget(42, true, { ime_candidate_anchor: { x: 10, y: 24, w: 2, h: 18 } })

        // 1. Continuous Chinese composition #1: "ni" -> "nihao" -> "你好"
        fire(proxy.textarea, 'compositionstart', { data: '' })
        assert.equal(proxy.composing, true)
        assert.equal(proxy.router.state.imePhase, ImePhase.ComposingPreedit)

        proxy.textarea.value = 'ni'
        proxy.textarea.setSelectionRange(0, 2)
        fire(proxy.textarea, 'compositionupdate', { data: 'ni' })
        assert.equal(proxy.router.state.preeditUtf8, 'ni')
        assert.equal(proxy.router.state.preeditUnderlineStart, 0)
        assert.equal(proxy.router.state.preeditUnderlineEnd, 2)

        // Synthetic Agent input must be blocked during active human IME preedit
        const agentBlocked = proxy.router.dispatchTextInput(999, InputActorOrigin.SyntheticAgentCdp, 'AGENT')
        assert.equal(agentBlocked.ok, false)
        assert.equal(agentBlocked.reason, RouterRejectReason.ActiveImePreemptBlocked)

        proxy.textarea.value = 'nihao'
        proxy.textarea.setSelectionRange(2, 5)
        fire(proxy.textarea, 'compositionupdate', { data: 'nihao' })
        assert.equal(proxy.router.state.preeditUtf8, 'nihao')
        assert.equal(proxy.router.state.preeditUnderlineStart, 2)
        assert.equal(proxy.router.state.preeditUnderlineEnd, 5)

        fire(proxy.textarea, 'compositionend', { data: '你好' })
        assert.equal(proxy.composing, false)
        assert.equal(proxy.router.state.imePhase, ImePhase.Idle)
        assert.equal(proxy.router.state.committedUtf8, '你好')
        assert.equal(proxy.textarea.value, '')

        // Redundant post-commit beforeinput/input/keydown must be suppressed (DuplicatePostCommitChar)
        clock += 5
        const dupBefore = fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '你好' })
        assert.equal(dupBefore.defaultPrevented, true)
        assert.equal(proxy.router.state.committedUtf8, '你好')
        assert.ok(events.some(e => e.suppressed && e.reason === RouterRejectReason.DuplicatePostCommitChar))

        // 2. Continuous composition #2: "shijie" -> "世界" + trailing duplicate keydown
        clock += 100
        fire(proxy.textarea, 'compositionstart', { data: '' })
        fire(proxy.textarea, 'compositionupdate', { data: 'shijie' })
        fire(proxy.textarea, 'compositionend', { data: '世界' })
        assert.equal(proxy.router.state.committedUtf8, '你好世界')

        clock += 4
        const dupKey = fire(proxy.textarea, 'keydown', { key: '界', code: 'Enter', keyCode: 229 })
        assert.equal(dupKey.defaultPrevented, true)
        assert.equal(proxy.router.state.committedUtf8, '你好世界')

        // 3. Mid-composition Escape cancels cleanly even if browser fires trailing compositionend
        clock += 100
        fire(proxy.textarea, 'compositionstart', { data: '' })
        fire(proxy.textarea, 'compositionupdate', { data: 'zhongwen' })
        const escEv = fire(proxy.textarea, 'keydown', { key: 'Escape', code: 'Escape' })
        assert.equal(escEv.defaultPrevented, true)
        assert.equal(proxy.composing, false)
        assert.equal(proxy.router.state.imePhase, ImePhase.Idle)
        assert.equal(proxy.router.state.preeditUtf8, '')
        // Trailing browser compositionend must be suppressed and not commit "zhongwen"
        fire(proxy.textarea, 'compositionend', { data: 'zhongwen' })
        assert.equal(proxy.router.state.committedUtf8, '你好世界')

        // 4. Clicking another widget mid-composition cancels preedit and increments focusGeneration
        clock += 100
        const genBefore = proxy.router.state.focusGeneration
        fire(proxy.textarea, 'compositionstart', { data: '' })
        fire(proxy.textarea, 'compositionupdate', { data: 'ceshi' })
        assert.equal(proxy.router.state.preeditUtf8, 'ceshi')

        // Switch focus to a non-text button widget (node 77, isDrawn=false)
        const genAfter = proxy.focusTarget(77, false)
        assert.ok(genAfter > genBefore)
        assert.equal(proxy.active, false)
        assert.equal(proxy.router.state.imePhase, ImePhase.Idle)
        assert.equal(proxy.router.state.preeditUtf8, '')
        // Any late compositionend must not leak into committed text
        fire(proxy.textarea, 'compositionend', { data: 'ceshi' })
        assert.equal(proxy.router.state.committedUtf8, '你好世界')
    } finally {
        proxy.dispose()
    }
})

test('Unified HID keycodes (F1..F12, MOD_ALT_GR, macOS Meta vs Ctrl) and WheelEvent normalization', () => {
    // F1..F12 physical HID & logical keys match x/ui/events.kova
    for (let i = 1; i <= 12; i++) {
        assert.equal(mapDomCodeToHid(`F${i}`), PhysicalKey.F1 + (i - 1))
        assert.equal(mapDomKeyToLogical(`F${i}`), LogicalKey.F1 + (i - 1))
    }
    assert.equal(mapDomCodeToHid('KeyA'), PhysicalKey.KeyA)
    assert.equal(mapDomCodeToHid('Enter'), PhysicalKey.Enter)
    assert.equal(mapDomCodeToHid('ArrowLeft'), PhysicalKey.ArrowLeft)
    assert.equal(mapDomKeyToLogical('Enter'), LogicalKey.Enter)
    assert.equal(mapDomKeyToLogical('a'), 97)

    // AltGr disambiguation: synthetic Ctrl+Alt on AltRight collapses to MOD_ALT_GR (32)
    const altGrMods = computeModifierMask({
        code: 'AltRight',
        key: '€',
        ctrlKey: true,
        altKey: true,
        shiftKey: false,
        metaKey: false,
        getModifierState: m => m === 'AltGraph',
    }, { isMac: false })
    assert.equal(altGrMods, ModMask.AltGr)

    // macOS Meta vs non-macOS Ctrl primary shortcut normalization
    const macCmdC = normalizeKeyEvent({
        type: 'keydown', code: 'KeyC', key: 'c', metaKey: true, ctrlKey: false,
    }, { isMac: true })
    assert.equal(macCmdC.primaryShortcut, true)
    assert.equal(macCmdC.code, PhysicalKey.KeyA + 2)
    assert.equal(macCmdC.text, '')

    const macCtrlC = normalizeKeyEvent({
        type: 'keydown', code: 'KeyC', key: 'c', metaKey: false, ctrlKey: true,
    }, { isMac: true })
    assert.equal(macCtrlC.primaryShortcut, false)
    assert.equal(isPrimaryShortcut(ModMask.Control, false), true)
    assert.equal(isPrimaryShortcut(ModMask.Meta, false), false)

    // WheelEvent: trackpad pixel vs mouse line vs pinch-zoom (ctrlKey)
    const trackpad = normalizeWheelEvent({ deltaX: -3.5, deltaY: 12.25, deltaMode: 0, ctrlKey: false })
    assert.equal(trackpad.precise, true)
    assert.equal(trackpad.dx, -3.5)
    assert.equal(trackpad.dy, 12.25)
    assert.equal(trackpad.isPinchZoom, false)

    const mouseLine = normalizeWheelEvent({ deltaX: 0, deltaY: 3, deltaMode: 1, ctrlKey: false }, { lineHeightPx: 20 })
    assert.equal(mouseLine.precise, false)
    assert.equal(mouseLine.dy, 60)
    assert.equal(mouseLine.isPinchZoom, false)

    const pinch = normalizeWheelEvent({ deltaX: 0, deltaY: -10, deltaMode: 0, ctrlKey: true })
    assert.equal(pinch.isPinchZoom, true)
    assert.ok(pinch.zoomDelta > 0)
})

test('Dock sash drag out-of-bounds, window.blur, visibilitychange, and lostpointercapture release capture & held keys cleanly', () => {
    const { win, doc, canvas } = createMockDomEnv()
    const router = createInputImeRouterMirror()
    const imeProxy = createWebImeProxy(canvas, {
        window: win,
        document: doc,
        router,
        bindWindowLifecycle: false, // bindCanvasInput coordinates lifecycle
    })
    const dispatched = []
    const focusLostReasons = []
    const dispose = bindCanvasInput(canvas, ev => {
        dispatched.push(ev)
        return true
    }, {
        window: win,
        document: doc,
        imeProxy,
        onFocusLost: reason => focusLostReasons.push(reason),
        isMac: false,
    })

    try {
        // Focus drawn node + start IME composition + hold Shift + drag Dock sash outside canvas
        imeProxy.focusTarget(200, true, { ime_candidate_anchor: { x: 40, y: 30, w: 2, h: 16 } })
        fire(imeProxy.textarea, 'compositionstart', { data: '' })
        fire(imeProxy.textarea, 'compositionupdate', { data: 'sash' })
        fire(canvas, 'keydown', { code: 'ShiftLeft', key: 'Shift', shiftKey: true })
        fire(canvas, 'pointerdown', { pointerId: 7, pointerType: 'mouse', button: 0, clientX: 200, clientY: 120 })
        assert.equal(canvas.hasPointerCapture(7), true)

        // Drag sash outside canvas bounds (-50) -> still forwarded while captured
        fire(canvas, 'pointermove', { pointerId: 7, pointerType: 'mouse', button: 0, clientX: 70, clientY: 120 })
        assert.equal(dispatched.at(-1).type, 'pointermove')
        assert.equal(dispatched.at(-1).x, -50)

        // 1. Switch tab (visibilitychange hidden) -> releases capture, held Shift key, and IME preedit
        doc.hidden = true
        doc.visibilityState = 'hidden'
        fire(doc, 'visibilitychange')
        assert.equal(canvas.hasPointerCapture(7), false)
        assert.ok(dispatched.some(e => e.type === 'pointercancel' && e.pointerId === 7 && e.reason === 'visibility_hidden'))
        assert.ok(dispatched.some(e => e.type === 'keyup' && e.action === 'Reset' && e.code === PhysicalKey.ShiftLeft))
        assert.equal(router.state.imePhase, ImePhase.Idle)
        assert.equal(router.state.preeditUtf8, '')
        assert.equal(focusLostReasons.at(-1), 'visibility_hidden')

        // 2. Re-acquire capture & hold KeyA, then trigger window.blur
        doc.hidden = false
        doc.visibilityState = 'visible'
        fire(canvas, 'keydown', { code: 'KeyA', key: 'a' })
        fire(canvas, 'pointerdown', { pointerId: 8, pointerType: 'mouse', button: 0, clientX: 220, clientY: 140 })
        assert.equal(canvas.hasPointerCapture(8), true)
        fire(win, 'blur')
        assert.equal(canvas.hasPointerCapture(8), false)
        assert.ok(dispatched.some(e => e.type === 'pointercancel' && e.pointerId === 8 && e.reason === 'window_blur'))
        assert.ok(dispatched.some(e => e.type === 'keyup' && e.action === 'Reset' && e.code === PhysicalKey.KeyA))

        // 3. Re-acquire capture, then trigger lostpointercapture directly
        fire(canvas, 'pointerdown', { pointerId: 9, pointerType: 'mouse', button: 0, clientX: 240, clientY: 160 })
        assert.equal(canvas.hasPointerCapture(9), true)
        fire(canvas, 'lostpointercapture', { pointerId: 9, pointerType: 'mouse' })
        assert.ok(dispatched.some(e => e.type === 'pointercancel' && e.pointerId === 9 && e.reason === 'lostpointercapture'))
        assert.equal(focusLostReasons.at(-1), 'lostpointercapture')
    } finally {
        dispose()
        imeProxy.dispose()
    }
})

test('AsyncClipboardBridge KVT1 multi-format, 64 KiB limit, ExceedsLimit, PermissionDenied, and (owner, generation) fencing', async () => {
    const webEnvelope = 'web application/x-kova-transfer-v1'
    class MockClipboardItem {
        constructor(values) {
            this.values = values
            this.types = Object.keys(values)
        }
        static supports(type) { return type === webEnvelope }
        async getType(type) { return this.values[type] }
    }

    let stored = []
    let deferredReadResolve = null
    const clipboard = {
        async write(val) { stored = val },
        async read() {
            if (deferredReadResolve) {
                return new Promise(resolve => { deferredReadResolve = () => resolve(stored) })
            }
            return stored
        },
    }

    const bridge = createAsyncClipboardBridge({ clipboard, ClipboardItem: MockClipboardItem })
    assert.equal(bridge.defaultLimitBytes, DEFAULT_CLIPBOARD_LIMIT_BYTES)
    assert.equal(DEFAULT_CLIPBOARD_LIMIT_BYTES, 65536)

    // 1. Multi-format KVT1 write & read inside user gesture via navigator.clipboard
    const richItems = [
        new Map([
            ['text/plain', enc('你好 Kova')],
            ['text/html', enc('<b>你好 Kova</b>')],
            ['application/x-kova-grid', Uint8Array.of(1, 2, 3, 4)],
        ]),
    ]
    const wRes = await bridge.writeInGesture({ items: richItems, ownerToken: 10, generation: 1 })
    assert.equal(wRes.ok, true)

    const rStart = bridge.beginRead({ ownerToken: 10, generation: 1, mime: 'text/plain' })
    assert.equal(rStart.ok, true)
    await rStart.request.done
    const snap = bridge.pollSnapshot(rStart.request.requestId, 10, 1)
    assert.equal(snap.ok, true)
    assert.equal(snap.pending, false)
    assert.equal(snap.snapshot.text, '你好 Kova')
    assert.deepEqual(snap.snapshot.items, richItems)

    // 2. Synchronous ClipboardEvent.clipboardData KVT1 roundtrip (copy/paste gesture)
    const clipDataStore = new Map()
    const clipboardData = {
        get types() { return [...clipDataStore.keys()] },
        setData(k, v) { clipDataStore.set(k, v) },
        getData(k) { return clipDataStore.get(k) ?? '' },
    }
    const syncWrite = writeClipboardDataTransfer(clipboardData, richItems)
    assert.equal(syncWrite.ok, true)
    const syncRead = readClipboardDataTransfer(clipboardData)
    assert.equal(syncRead.ok, true)
    assert.deepEqual(syncRead.items, richItems)

    // 3. ExceedsLimit (> 64 KiB default cap) on both write and read
    const oversized = [new Map([['text/plain', new Uint8Array(DEFAULT_CLIPBOARD_LIMIT_BYTES + 128).fill(65)]])]
    const overWrite = await bridge.writeInGesture({ items: oversized, ownerToken: 10, generation: 1 })
    assert.equal(overWrite.ok, false)
    assert.equal(overWrite.error, 'ExceedsLimit')
    assert.equal(overWrite.code, TransferErrorCode.ExceedsLimit)

    // Bypass write cap using larger explicit limit, then read with default 64 KiB cap -> ExceedsLimit
    const bigWrite = await bridge.writeInGesture({
        items: oversized, ownerToken: 10, generation: 1, maxBytes: 128 * 1024,
    })
    assert.equal(bigWrite.ok, true)
    const overRead = bridge.beginRead({ ownerToken: 10, generation: 1 })
    await overRead.request.done
    const overPoll = bridge.pollSnapshot(overRead.request.requestId, 10, 1)
    assert.equal(overPoll.ok, false)
    assert.equal(overPoll.error, 'ExceedsLimit')
    assert.equal(overPoll.code, TransferErrorCode.ExceedsLimit)

    // 4. (ownerToken, generation) fencing blocks stale async writeback
    await bridge.writeInGesture({ items: richItems, ownerToken: 10, generation: 1 })
    deferredReadResolve = true
    const fenced = bridge.beginRead({ ownerToken: 10, generation: 2 })
    // Poll while pending
    assert.equal(bridge.pollSnapshot(fenced.request.requestId, 10, 2).pending, true)
    await flush()
    // Resolve async read after owner/generation moved to (10, 3)
    deferredReadResolve()
    deferredReadResolve = null
    await fenced.request.done
    const staleByGen = bridge.pollSnapshot(fenced.request.requestId, 10, 3)
    assert.equal(staleByGen.ok, false)
    assert.equal(staleByGen.error, 'StaleOwner')
    assert.equal(staleByGen.code, TransferErrorCode.StaleOwner)
    const staleByOwner = bridge.pollSnapshot(fenced.request.requestId, 99, 2)
    assert.equal(staleByOwner.ok, false)
    assert.equal(staleByOwner.error, 'StaleOwner')

    // 5. PermissionDenied honest receipt (never masked as success)
    const deniedErr = new Error('Clipboard read permission denied')
    deniedErr.name = 'NotAllowedError'
    const deniedClipboard = {
        async write() { throw deniedErr },
        async read() { throw deniedErr },
    }
    const deniedBridge = createAsyncClipboardBridge({ clipboard: deniedClipboard, ClipboardItem: MockClipboardItem })
    const deniedW = await deniedBridge.writeInGesture({ items: richItems, ownerToken: 1, generation: 1 })
    assert.equal(deniedW.ok, false)
    assert.equal(deniedW.error, 'PermissionDenied')
    assert.equal(deniedW.code, TransferErrorCode.PermissionDenied)

    const deniedR = deniedBridge.beginRead({ ownerToken: 1, generation: 1 })
    await deniedR.request.done
    const deniedPoll = deniedBridge.pollSnapshot(deniedR.request.requestId, 1, 1)
    assert.equal(deniedPoll.ok, false)
    assert.equal(deniedPoll.error, 'PermissionDenied')
    assert.equal(deniedPoll.code, TransferErrorCode.PermissionDenied)

    // Detailed wasm transfer imports return -5n for PermissionDenied
    const memory = new WebAssembly.Memory({ initial: 1 })
    const wire = encodeTransfer(richItems)
    new Uint8Array(memory.buffer, 64, wire.length).set(wire)
    const wasmBridge = createTransferImports(
        () => memory,
        createWebTransfer({ clipboard: deniedClipboard, ClipboardItem: MockClipboardItem }),
        { detailedErrors: true },
    )
    const ticket = wasmBridge.kova_transfer_write(1, 64, wire.length)
    await flush()
    assert.equal(wasmBridge.kova_transfer_poll(ticket), BigInt(TransferErrorCode.PermissionDenied))
    wasmBridge.kova_transfer_destroy(ticket)
})

test('InputImeRouter mirror fences stale onFocusLost and clears commit dedup state on focus switch and blur', () => {
    const router = createInputImeRouterMirror()

    // Focus node 10, hold key, compose & commit "你好" at seq 3, hold another key at seq 4
    const gen1 = router.focusTarget(10, true)
    assert.equal(router.onKeyTransition(1, gen1, 0x04, false).ok, true)
    assert.equal(router.beginOrUpdatePreedit(2, 'nihao', 0, 5).ok, true)
    assert.equal(router.commitImeText(3, '你好').ok, true)
    assert.equal(router.state.lastCommitSeq, 3)
    assert.equal(router.state.lastCommitChunk, '你好')
    assert.equal(router.onKeyTransition(4, gen1, 0x05, false).ok, true)

    // Stale onFocusLost (eventSeq <= lastDispatchedSeq) must be ignored without clearing focus or state
    assert.equal(router.onFocusLost(3), null)
    assert.equal(router.onFocusLost(4), null)
    assert.equal(router.state.focusedNodeId, 10)
    assert.equal(router.state.focusedIsDrawn, true)
    assert.equal(router.state.focusGeneration, gen1)
    assert.equal(router.state.heldPhysicalKey, 0x05)
    assert.equal(router.state.lastCommitSeq, 3)
    assert.equal(router.state.lastCommitChunk, '你好')

    // Re-focusing the same (nodeId, isDrawn) is a no-op and keeps commit dedup intact
    assert.equal(router.focusTarget(10, true), gen1)
    assert.equal(router.state.lastCommitSeq, 3)
    assert.equal(router.state.lastCommitChunk, '你好')

    // Real focus switch clears lastCommitSeq and lastCommitChunk so new focus accepts same text
    const gen2 = router.focusTarget(20, true)
    assert.ok(gen2 > gen1)
    assert.equal(router.state.lastCommitSeq, 0)
    assert.equal(router.state.lastCommitChunk, '')
    const nextRes = router.dispatchTextInput(5, InputActorOrigin.HumanInteractive, '你好')
    assert.equal(nextRes.ok, true)
    assert.equal(nextRes.value, 20)

    // Fresh onFocusLost (> lastDispatchedSeq) clears focus, held key, and commit dedup state
    assert.equal(router.onKeyTransition(6, gen2, 0x06, false).ok, true)
    assert.equal(router.commitImeText(7, '世界').ok, true)
    assert.equal(router.state.lastCommitSeq, 7)
    assert.equal(router.state.lastCommitChunk, '世界')
    assert.equal(router.onFocusLost(8), 0x06)
    assert.equal(router.state.focusedNodeId, 0)
    assert.equal(router.state.focusedIsDrawn, false)
    assert.equal(router.state.lastCommitSeq, 0)
    assert.equal(router.state.lastCommitChunk, '')

    // New focus after blur can immediately dispatch identical text without DuplicatePostCommitChar
    router.focusTarget(30, true)
    const postBlurRes = router.dispatchTextInput(9, InputActorOrigin.HumanInteractive, '世界')
    assert.equal(postBlurRes.ok, true)
    assert.equal(postBlurRes.value, 30)
})

test('Web IME proxy resets post-commit guard on focus switch and enforces composition session boundaries', async () => {
    const srcMod = await import('../../web/runtime/kova-ui-ime.src.mjs')
    const implementations = [
        ['minified', { createWebImeProxy, createInputImeRouterMirror, ImePhase, RouterRejectReason }],
        ['source', srcMod],
    ]

    for (const [label, mod] of implementations) {
        const { win, doc, canvas } = createMockDomEnv()
        const events = []
        let clock = 2000
        const proxy = mod.createWebImeProxy(canvas, {
            window: win,
            document: doc,
            now: () => clock,
            onEvent: ev => events.push(ev),
        })

        try {
            // 1. Old focus commit text must not trigger DuplicatePostCommitChar on new focus
            proxy.focusTarget(42, true, { ime_candidate_anchor: { x: 10, y: 20, w: 2, h: 16 } })
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'nihao' })
            fire(proxy.textarea, 'compositionend', { data: '你好' })
            assert.equal(proxy.router.state.committedUtf8, '你好', label)

            clock += 2 // Still inside 60ms postCommitWindowMs
            proxy.focusTarget(43, true, { ime_candidate_anchor: { x: 20, y: 40, w: 2, h: 16 } })
            const sameTextOnNewFocus = fire(proxy.textarea, 'beforeinput', {
                inputType: 'insertText',
                data: '你好',
            })
            assert.equal(sameTextOnNewFocus.defaultPrevented, true, label)
            assert.equal(proxy.router.state.committedUtf8, '你好你好', label)
            assert.equal(
                events.some(e => e.suppressed && e.reason === mod.RouterRejectReason.DuplicatePostCommitChar),
                false,
                label,
            )

            // Trailing Process/229 keydown on new focus must also not be suppressed by old commit guard
            clock += 10
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionend', { data: '测试' })
            clock += 2
            proxy.focusTarget(44, true)
            const keyAfterSwitch = fire(proxy.textarea, 'keydown', { key: '试', code: 'Enter', keyCode: 229 })
            assert.equal(keyAfterSwitch.defaultPrevented, false, label)
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '试' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试', label)

            // 2. Mid-composition switch between drawn inputs suppresses old session events and allows new session
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'jiu' })
            assert.equal(proxy.router.state.preeditUtf8, 'jiu', label)

            proxy.focusTarget(45, true)
            assert.equal(proxy.active, true, label)
            assert.equal(proxy.composing, false, label)
            assert.equal(proxy.router.state.imePhase, mod.ImePhase.Idle, label)

            // Stale events from node 44's composition must be suppressed on node 45
            fire(proxy.textarea, 'compositionupdate', { data: 'jiu2' })
            assert.equal(proxy.router.state.preeditUtf8, '', label)
            assert.equal(proxy.composing, false, label)
            const staleCompBefore = fire(proxy.textarea, 'beforeinput', {
                inputType: 'insertCompositionText',
                data: 'jiu2',
            })
            assert.equal(staleCompBefore.defaultPrevented, true, label)
            const staleFromComp = fire(proxy.textarea, 'beforeinput', {
                inputType: 'insertFromComposition',
                data: '旧',
            })
            assert.equal(staleFromComp.defaultPrevented, true, label)
            fire(proxy.textarea, 'compositionend', { data: '旧' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试', label)

            // New focus starts a fresh composition and routes compositionstart/update/beforeinput/end cleanly
            fire(proxy.textarea, 'compositionstart', { data: '' })
            assert.equal(proxy.composing, true, label)
            const validCompBefore = fire(proxy.textarea, 'beforeinput', {
                inputType: 'insertCompositionText',
                data: 'xin',
            })
            assert.equal(validCompBefore.defaultPrevented, false, label)
            fire(proxy.textarea, 'compositionupdate', { data: 'xin' })
            assert.equal(proxy.router.state.preeditUtf8, 'xin', label)
            fire(proxy.textarea, 'compositionend', { data: '新' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试新', label)

            // 3. Window blur mid-composition followed by quick refocus must still fence delayed old compositionend
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'blurring' })
            fire(win, 'blur')
            assert.equal(proxy.active, false, label)
            assert.equal(proxy.composing, false, label)

            proxy.focusTarget(46, true)
            fire(proxy.textarea, 'compositionupdate', { data: 'stale_after_blur' })
            assert.equal(proxy.router.state.preeditUtf8, '', label)
            fire(proxy.textarea, 'compositionend', { data: '失焦残留' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试新', label)

            // New focus accepts both direct beforeinput(insertText) and a new composition session without prior end
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '!' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试新!', label)

            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'ok' })
            proxy.focusTarget(47, true) // switch without firing compositionend
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: 'A' })
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'wan' })
            fire(proxy.textarea, 'compositionend', { data: '完' })
            assert.equal(proxy.router.state.committedUtf8, '你好你好测试试新!A完', label)
        } finally {
            proxy.dispose()
        }
    }
})

test('InputImeRouter mirror tracks lastTextSeq across intervening keyup/pointermove and suppresses duplicate commit once', async () => {
    const srcMod = await import('../../web/runtime/kova-ui-ime.src.mjs')
    const implementations = [
        ['minified', { createInputImeRouterMirror, InputActorOrigin, RouterRejectReason }],
        ['source', srcMod],
    ]

    for (const [label, mod] of implementations) {
        const router = mod.createInputImeRouterMirror()
        const gen1 = router.focusTarget(10, true)
        assert.equal(router.state.lastTextSeq, 0, label)

        assert.equal(router.beginOrUpdatePreedit(1, 'nihao', 0, 5).ok, true, label)
        assert.equal(router.state.lastTextSeq, 1, label)

        assert.equal(router.commitImeText(2, '你好').ok, true, label)
        assert.equal(router.state.lastCommitSeq, 2, label)
        assert.equal(router.state.lastTextSeq, 2, label)

        // Intervening non-text events (keyup + pointermove/down/up) advance lastDispatchedSeq but not lastTextSeq
        assert.equal(router.onKeyTransition(3, gen1, 0x28, true).ok, true, label)
        assert.equal(router.onPointerMove(4, 10).ok, true, label)
        assert.equal(router.onPointerDown(5, 10).ok, true, label)
        assert.equal(router.onPointerUpOrCancel(6, 10).ok, true, label)
        assert.equal(router.state.lastDispatchedSeq, 6, label)
        assert.equal(router.state.lastTextSeq, 2, label)
        assert.equal(router.isPostCommitDuplicate(7, '你好'), true, label)
        assert.equal(router.isPostCommitDuplicate(7, '其他'), false, label)
        assert.equal(router.isPostCommitDuplicate(6, '你好'), false, label)

        // First duplicate commit after intervening keyup/pointermove is suppressed
        const firstDup = router.dispatchTextInput(7, mod.InputActorOrigin.HumanInteractive, '你好')
        assert.equal(firstDup.ok, false, label)
        assert.equal(firstDup.reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)
        assert.equal(router.state.lastTextSeq, 7, label)
        assert.equal(router.state.committedUtf8, '你好', label)
        assert.equal(router.isPostCommitDuplicate(8, '你好'), false, label)

        // Second identical text input is NOT suppressed because lastTextSeq !== lastCommitSeq
        const secondSame = router.dispatchTextInput(8, mod.InputActorOrigin.HumanInteractive, '你好')
        assert.equal(secondSame.ok, true, label)
        assert.equal(router.state.lastTextSeq, 8, label)
        assert.equal(router.state.committedUtf8, '你好你好', label)

        // Intervening preedit updates lastTextSeq so subsequent matching text is not treated as duplicate
        assert.equal(router.commitImeText(9, '测试').ok, true, label)
        assert.equal(router.beginOrUpdatePreedit(10, 'ceshi', 0, 5).ok, true, label)
        assert.equal(router.cancelImePreedit(11, gen1).ok, true, label)
        assert.equal(router.state.lastTextSeq, 10, label)
        const afterPreedit = router.dispatchTextInput(12, mod.InputActorOrigin.HumanInteractive, '测试')
        assert.equal(afterPreedit.ok, true, label)
        assert.equal(router.state.committedUtf8, '你好你好测试测试', label)

        // Focus switch and onFocusLost both clear lastTextSeq
        router.focusTarget(20, true)
        assert.equal(router.state.lastTextSeq, 0, label)
        assert.equal(router.commitImeText(13, '完').ok, true, label)
        assert.equal(router.state.lastTextSeq, 13, label)
        router.onFocusLost(14)
        assert.equal(router.state.lastTextSeq, 0, label)
    }
})

test('Web IME proxy reports actual UTF-8 cursor offset for collapsed mid-preedit selection', async () => {
    const srcMod = await import('../../web/runtime/kova-ui-ime.src.mjs')
    const implementations = [
        ['minified', { createWebImeProxy }],
        ['source', srcMod],
    ]

    for (const [label, mod] of implementations) {
        const { win, doc, canvas } = createMockDomEnv()
        const events = []
        const proxy = mod.createWebImeProxy(canvas, {
            window: win,
            document: doc,
            onEvent: ev => events.push(ev),
        })

        try {
            proxy.focusTarget(55, true, { ime_candidate_anchor: { x: 10, y: 20, w: 2, h: 16 } })
            fire(proxy.textarea, 'compositionstart', { data: '' })

            // Collapsed cursor in the middle of CJK preedit "你好世界" (UTF-16 offset 2 -> UTF-8 offset 6)
            proxy.textarea.value = '你好世界'
            proxy.textarea.setSelectionRange(2, 2)
            fire(proxy.textarea, 'compositionupdate', { data: '你好世界' })
            const midCjk = events.at(-1)
            assert.equal(midCjk.underlineStart, 0, label)
            assert.equal(midCjk.underlineEnd, 4, label)
            assert.equal(midCjk.cursorUtf8Offset, 6, label)

            // Collapsed cursor at start of preedit (UTF-16 offset 0 -> UTF-8 offset 0)
            proxy.textarea.setSelectionRange(0, 0)
            fire(proxy.textarea, 'compositionupdate', { data: '你好世界' })
            assert.equal(events.at(-1).cursorUtf8Offset, 0, label)

            // Collapsed cursor after surrogate pair emoji "a🚀b" (UTF-16 offset 3 -> UTF-8 offset 1 + 4 = 5)
            proxy.textarea.value = 'a🚀b'
            proxy.textarea.setSelectionRange(3, 3)
            fire(proxy.textarea, 'compositionupdate', { data: 'a🚀b' })
            const afterEmoji = events.at(-1)
            assert.equal(afterEmoji.underlineStart, 0, label)
            assert.equal(afterEmoji.underlineEnd, 4, label)
            assert.equal(afterEmoji.cursorUtf8Offset, 5, label)

            // Mid-surrogate UTF-16 offset clamps back to leading UTF-8 scalar boundary (offset 2 -> 1, never 4)
            proxy.textarea.value = 'a🚀b'
            proxy.textarea.setSelectionRange(2, 2)
            fire(proxy.textarea, 'compositionupdate', { data: 'a🚀b' })
            const midSurrogate = events.at(-1)
            assert.equal(midSurrogate.underlineStart, 0, label)
            assert.equal(midSurrogate.underlineEnd, 4, label)
            assert.equal(midSurrogate.cursorUtf8Offset, 1, label)

            // Non-collapsed selection range keeps underlineStart/underlineEnd and cursor at selectionEnd
            proxy.textarea.value = '你好世界'
            proxy.textarea.setSelectionRange(1, 3)
            fire(proxy.textarea, 'compositionupdate', { data: '你好世界' })
            const ranged = events.at(-1)
            assert.equal(ranged.underlineStart, 1, label)
            assert.equal(ranged.underlineEnd, 3, label)
            assert.equal(ranged.cursorUtf8Offset, 9, label)

            // Out-of-bounds selectionEnd clamps safely to text length
            proxy.textarea.value = '你好'
            proxy.textarea.setSelectionRange(99, 99)
            fire(proxy.textarea, 'compositionupdate', { data: '你好' })
            assert.equal(events.at(-1).cursorUtf8Offset, 6, label)
        } finally {
            proxy.dispose()
        }
    }
})

test('Web IME proxy syncs sequence with shared router across intervening keyup/pointermove and pre-advanced seq', async () => {
    const srcMod = await import('../../web/runtime/kova-ui-ime.src.mjs')
    const implementations = [
        ['minified', { createWebImeProxy, createInputImeRouterMirror, RouterRejectReason }],
        ['source', srcMod],
    ]

    for (const [label, mod] of implementations) {
        const { win, doc, canvas } = createMockDomEnv()
        const router = mod.createInputImeRouterMirror()
        // Pre-advance shared router seq before constructing proxy
        assert.equal(router.onPointerMove(10, 0).ok, true, label)

        const events = []
        let clock = 5000
        const proxy = mod.createWebImeProxy(canvas, {
            window: win,
            document: doc,
            router,
            now: () => clock,
            onEvent: ev => events.push(ev),
        })

        try {
            const gen = proxy.focusTarget(88, true, { ime_candidate_anchor: { x: 10, y: 20, w: 2, h: 16 } })

            // 1. Composition commit succeeds immediately even when router started at lastDispatchedSeq = 10
            fire(proxy.textarea, 'compositionstart', { data: '' })
            assert.equal(events.at(-1).result.ok, true, label)
            fire(proxy.textarea, 'compositionupdate', { data: 'nihao' })
            assert.equal(events.at(-1).result.ok, true, label)
            fire(proxy.textarea, 'compositionend', { data: '你好' })
            assert.equal(events.at(-1).result.ok, true, label)
            assert.equal(router.state.committedUtf8, '你好', label)
            const commitSeq = router.state.lastCommitSeq
            assert.equal(router.state.lastTextSeq, commitSeq, label)

            // Host advances shared router with intervening keyup and pointermove
            assert.equal(router.onKeyTransition(commitSeq + 1, gen, 0x28, true).ok, true, label)
            assert.equal(router.onPointerMove(commitSeq + 2, 88).ok, true, label)
            assert.equal(router.state.lastDispatchedSeq, commitSeq + 2, label)

            // Duplicate post-commit beforeinput must advance seq past lastDispatchedSeq and be suppressed ONCE
            clock += 5
            const dupBefore = fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '你好' })
            assert.equal(dupBefore.defaultPrevented, true, label)
            const dupEv = events.at(-1)
            assert.equal(dupEv.suppressed, true, label)
            assert.equal(dupEv.result.ok, false, label)
            assert.equal(dupEv.result.reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)
            assert.ok(router.state.lastTextSeq > router.state.lastCommitSeq, label)
            assert.equal(router.state.committedUtf8, '你好', label)

            // Subsequent real user input must not be dropped as DuplicateEventSequence
            clock += 5
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: 'X' })
            assert.equal(events.at(-1).result.ok, true, label)
            assert.equal(router.state.committedUtf8, '你好X', label)

            // 2. Second commit + intervening keyup/pointermove + single duplicate + immediate intentional same text
            clock += 100
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionend', { data: '世界' })
            assert.equal(router.state.committedUtf8, '你好X世界', label)
            const commitSeq2 = router.state.lastCommitSeq
            assert.equal(router.onKeyTransition(commitSeq2 + 1, gen, 0x28, true).ok, true, label)
            assert.equal(router.onPointerMove(commitSeq2 + 2, 88).ok, true, label)

            clock += 4
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '世界' })
            assert.equal(events.at(-1).result.reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)
            assert.equal(router.state.committedUtf8, '你好X世界', label)

            // Intentional second identical text immediately after first suppression must succeed
            clock += 4
            fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '世界' })
            assert.equal(events.at(-1).result.ok, true, label)
            assert.equal(router.state.committedUtf8, '你好X世界世界', label)
        } finally {
            proxy.dispose()
        }
    }
})

test('Web IME keydown(Process/229) preserves post-commit guard for trailing beforeinput(insertText) without swallowing next char', async () => {
    const srcMod = await import('../../web/runtime/kova-ui-ime.src.mjs')
    const implementations = [
        ['minified', { createWebImeProxy, RouterRejectReason }],
        ['source', srcMod],
    ]

    for (const [label, mod] of implementations) {
        const { win, doc, canvas } = createMockDomEnv()
        const events = []
        let clock = 5000
        const proxy = mod.createWebImeProxy(canvas, {
            window: win,
            document: doc,
            now: () => clock,
            onEvent: ev => events.push(ev),
        })

        try {
            proxy.focusTarget(101, true, { ime_candidate_anchor: { x: 10, y: 20, w: 2, h: 16 } })

            // Case 1: compositionend("汉") -> keydown(Process, 229) -> beforeinput(insertText, "汉")
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'han' })
            fire(proxy.textarea, 'compositionend', { data: '汉' })
            assert.equal(proxy.router.state.committedUtf8, '汉', label)
            const seqAfterCommit1 = proxy.router.state.lastCommitSeq

            clock += 2
            const procKey = fire(proxy.textarea, 'keydown', { key: 'Process', code: 'Space', keyCode: 229 })
            assert.equal(procKey.defaultPrevented, true, label)
            assert.equal(events.at(-1).type, 'keydown', label)
            assert.equal(events.at(-1).suppressed, true, label)
            assert.equal(events.at(-1).reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)
            assert.equal(events.at(-1).seq, undefined, label)

            clock += 2
            const dupBefore1 = fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '汉' })
            assert.equal(dupBefore1.defaultPrevented, true, label)
            assert.equal(proxy.router.state.committedUtf8, '汉', label)
            assert.equal(events.at(-1).type, 'beforeinput', label)
            assert.equal(events.at(-1).suppressed, true, label)
            assert.equal(events.at(-1).reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)
            assert.equal(events.at(-1).seq, seqAfterCommit1 + 1, label)

            // Case 2: compositionend("世界") -> keydown("界", 229) -> beforeinput(insertText, "世界") -> beforeinput(insertText, "!")
            clock += 100
            fire(proxy.textarea, 'compositionstart', { data: '' })
            fire(proxy.textarea, 'compositionupdate', { data: 'shijie' })
            fire(proxy.textarea, 'compositionend', { data: '世界' })
            assert.equal(proxy.router.state.committedUtf8, '汉世界', label)

            clock += 2
            const trailingKey229 = fire(proxy.textarea, 'keydown', { key: '界', code: 'Enter', keyCode: 229 })
            assert.equal(trailingKey229.defaultPrevented, true, label)
            assert.equal(events.at(-1).suppressed, true, label)
            assert.equal(events.at(-1).reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)

            clock += 2
            const dupBefore2 = fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '世界' })
            assert.equal(dupBefore2.defaultPrevented, true, label)
            assert.equal(proxy.router.state.committedUtf8, '汉世界', label)
            assert.equal(events.at(-1).type, 'beforeinput', label)
            assert.equal(events.at(-1).suppressed, true, label)
            assert.equal(events.at(-1).reason, mod.RouterRejectReason.DuplicatePostCommitChar, label)

            // Next genuine non-duplicate character immediately clears guard and commits cleanly
            clock += 1
            const nextChar = fire(proxy.textarea, 'beforeinput', { inputType: 'insertText', data: '!' })
            assert.equal(nextChar.defaultPrevented, true, label)
            assert.equal(proxy.router.state.committedUtf8, '汉世界!', label)
            assert.equal(events.at(-1).type, 'textinput', label)
            assert.equal(events.at(-1).text, '!', label)
        } finally {
            proxy.dispose()
        }
    }
})

test('Clipboard O(1) size precheck and async limit propagation reject oversized payloads without decoding or reading blobs', async () => {
    // 1. Sync paste 4 MiB Base64 envelope with 1024-byte cap -> ExceedsLimit (-3) and 0 calls to atob
    const hugeBase64 = 'A'.repeat(4 * 1024 * 1024)
    const origAtob = globalThis.atob
    let atobCalls = 0
    globalThis.atob = (...args) => {
        atobCalls += 1
        return origAtob(...args)
    }
    try {
        const fakeClipboardData = {
            types: ['application/x-kova-transfer-v1', 'text/plain'],
            getData(mime) {
                if (mime === 'application/x-kova-transfer-v1') return hugeBase64
                return 'fallback'
            },
        }
        const t0 = performance.now()
        const syncRes = readClipboardDataTransfer(fakeClipboardData, 1024)
        const elapsedMs = performance.now() - t0
        assert.equal(syncRes.ok, false)
        assert.equal(syncRes.error, 'ExceedsLimit')
        assert.equal(syncRes.code, TransferErrorCode.ExceedsLimit)
        assert.equal(atobCalls, 0)
        assert.ok(elapsedMs < 50, `expected O(1) rejection, took ${elapsedMs}ms`)
    } finally {
        globalThis.atob = origAtob
    }

    // 2. AsyncClipboardBridge with 20 MiB Blob (default 64 KiB cap) -> ExceedsLimit (-3) and 0 arrayBuffer() calls
    let arrayBufferCalls = 0
    const hugeBlob = {
        size: 20 * 1024 * 1024,
        async arrayBuffer() {
            arrayBufferCalls += 1
            return new ArrayBuffer(20 * 1024 * 1024)
        },
    }
    const fakeItem = {
        types: ['text/plain'],
        async getType() { return hugeBlob },
    }
    const bridge = createAsyncClipboardBridge({
        clipboard: { async read() { return [fakeItem] } },
    })
    const req = bridge.beginRead({ ownerToken: 7, generation: 1 })
    assert.equal(req.ok, true)
    await req.request.done
    const poll = bridge.pollSnapshot(req.request.requestId, 7, 1)
    assert.equal(poll.ok, false)
    assert.equal(poll.error, 'ExceedsLimit')
    assert.equal(poll.code, TransferErrorCode.ExceedsLimit)
    assert.equal(arrayBufferCalls, 0)

    // 3. AsyncClipboardBridge with 20 MiB webEnvelope Blob -> ExceedsLimit (-3) and 0 arrayBuffer() calls
    const fakeEnvItem = {
        types: ['web application/x-kova-transfer-v1'],
        async getType() { return hugeBlob },
    }
    const envBridge = createAsyncClipboardBridge({
        clipboard: { async read() { return [fakeEnvItem] } },
    })
    const envReq = envBridge.beginRead({ ownerToken: 8, generation: 1 })
    assert.equal(envReq.ok, true)
    await envReq.request.done
    const envPoll = envBridge.pollSnapshot(envReq.request.requestId, 8, 1)
    assert.equal(envPoll.ok, false)
    assert.equal(envPoll.error, 'ExceedsLimit')
    assert.equal(envPoll.code, TransferErrorCode.ExceedsLimit)
    assert.equal(arrayBufferCalls, 0)

    // 4. readText fallback exceeding limit -> ExceedsLimit (-3)
    const fallbackBridge = createAsyncClipboardBridge({
        clipboard: {
            async readText() { return 'x'.repeat(DEFAULT_CLIPBOARD_LIMIT_BYTES + 1) },
        },
    })
    const fbReq = fallbackBridge.beginRead({ ownerToken: 9, generation: 1 })
    assert.equal(fbReq.ok, true)
    await fbReq.request.done
    const fbPoll = fallbackBridge.pollSnapshot(fbReq.request.requestId, 9, 1)
    assert.equal(fbPoll.ok, false)
    assert.equal(fbPoll.error, 'ExceedsLimit')
    assert.equal(fbPoll.code, TransferErrorCode.ExceedsLimit)
})

test('AsyncClipboardBridge falls back to text/plain when within-limit KVT1 webEnvelope is truncated or corrupted', async () => {
    const webEnvelope = 'web application/x-kova-transfer-v1'
    const truncatedWire = encodeTransfer([new Map([['text/plain', enc('corrupted')]])]).slice(0, -2)
    const fallbackItem = {
        types: [webEnvelope, 'text/plain'],
        async getType(type) {
            if (type === webEnvelope) return new Blob([truncatedWire], { type: 'application/x-kova-transfer-v1' })
            if (type === 'text/plain') return new Blob([enc('fallback-ok')], { type: 'text/plain' })
            throw new Error(`unexpected mime: ${type}`)
        },
    }
    const bridge = createAsyncClipboardBridge({
        clipboard: { async read() { return [fallbackItem] } },
    })
    const req = bridge.beginRead({ ownerToken: 10, generation: 1 })
    assert.equal(req.ok, true)
    await req.request.done
    const poll = bridge.pollSnapshot(req.request.requestId, 10, 1)
    assert.equal(poll.ok, true)
    assert.equal(poll.snapshot.mime, 'text/plain')
    assert.equal(poll.snapshot.text, 'fallback-ok')
})
