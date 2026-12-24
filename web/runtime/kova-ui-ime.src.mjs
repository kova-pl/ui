// npx --yes terser@5.51.4 web/runtime/kova-ui-ime.src.mjs --module -c passes=3 -m -o web/runtime/kova-ui-ime.mjs

// Hidden <textarea> IME proxy anchored to BoxAwareImeGeometry.ime_candidate_anchor.
// Mirrors InputImeRouter (x/infra/platform/input_ime_router.kova) preedit/commit,
// focus-generation fencing, blur cleanup, and DuplicatePostCommitChar suppression.

export const ImePhase = Object.freeze({
    Idle: 0,
    ComposingPreedit: 1,
})

export const InputActorOrigin = Object.freeze({
    HumanInteractive: 0,
    SyntheticAgentCdp: 1,
})

export const RouterRejectReason = Object.freeze({
    ActiveImePreemptBlocked: 'ActiveImePreemptBlocked',
    DuplicateEventSequence: 'DuplicateEventSequence',
    NoFocusedTarget: 'NoFocusedTarget',
    StaleFocusGeneration: 'StaleFocusGeneration',
    DuplicatePostCommitChar: 'DuplicatePostCommitChar',
})

const UTF8_ENCODER = new TextEncoder()

function utf8ByteLength(text) {
    return text ? UTF8_ENCODER.encode(text).length : 0
}

function utf16ToUtf8Offset(text, utf16Offset) {
    if (!text || utf16Offset <= 0) return 0
    let end = Math.min(utf16Offset, text.length)
    if (end > 0 && end < text.length) {
        const hi = text.charCodeAt(end - 1)
        const lo = text.charCodeAt(end)
        if (hi >= 0xd800 && hi <= 0xdbff && lo >= 0xdc00 && lo <= 0xdfff) end -= 1
    }
    return utf8ByteLength(text.slice(0, end))
}

function clamp(v, min, max) {
    if (v < min) return min
    if (v > max) return max
    return v
}

/**
 * Convert BoxAwareImeGeometry / PureBoxAwareImeGeometry into CSS viewport (screen) pixels
 * for positioning the hidden <textarea> directly at the self-drawn caret / candidate anchor.
 */
export function computeScreenImeAnchor(geometry, surfaceRect, transform = {}) {
    const anchor = geometry?.ime_candidate_anchor ?? geometry?.caret_rect ?? geometry ?? {}
    const rect = surfaceRect ?? { left: 0, top: 0, width: 0, height: 0 }
    const scrollX = Number(transform.scrollX ?? 0)
    const scrollY = Number(transform.scrollY ?? 0)
    const scaleX = Number(transform.scaleX ?? transform.zoom ?? transform.scale ?? 1) || 1
    const scaleY = Number(transform.scaleY ?? transform.zoom ?? transform.scale ?? 1) || 1
    const containerOffsetX = Number(transform.containerOffsetX ?? 0)
    const containerOffsetY = Number(transform.containerOffsetY ?? 0)

    const rawX = Number(rect.left ?? 0) + containerOffsetX + (Number(anchor.x ?? 0) - scrollX) * scaleX
    const rawY = Number(rect.top ?? 0) + containerOffsetY + (Number(anchor.y ?? 0) - scrollY) * scaleY
    const width = Math.max(1, (Number(anchor.w ?? 1.5) || 1.5) * scaleX)
    const height = Math.max(1, (Number(anchor.h ?? 16) || 16) * scaleY)

    let x = rawX
    let y = rawY
    const vp = transform.viewport
    if (vp && Number(vp.w) > 0 && Number(vp.h) > 0) {
        const minX = Number(vp.x ?? 0)
        const maxX = minX + Number(vp.w) - 2
        const minY = Number(vp.y ?? 0)
        const maxY = minY + Number(vp.h) - 2
        x = clamp(x, minX, Math.max(minX, maxX))
        y = clamp(y, minY, Math.max(minY, maxY))
    }

    return {
        x: Math.round(x * 100) / 100,
        y: Math.round(y * 100) / 100,
        width: Math.round(width * 100) / 100,
        height: Math.round(height * 100) / 100,
    }
}

/**
 * Pure JS state mirror of x/infra/platform/input_ime_router.kova InputImeRouter.
 * Can be used directly or bridged to Wasm exports.
 */
export function createInputImeRouterMirror() {
    const state = {
        focusedNodeId: 0,
        focusedIsDrawn: false,
        focusGeneration: 1,
        imePhase: ImePhase.Idle,
        preeditUtf8: '',
        preeditUnderlineStart: 0,
        preeditUnderlineEnd: 0,
        committedUtf8: '',
        pointerCaptureNode: 0,
        heldPhysicalKey: 0,
        lastDispatchedSeq: 0,
        lastTextSeq: 0,
        lastCommitSeq: 0,
        lastCommitChunk: '',
        totalDispatches: 0,
    }

    const ok = value => ({ ok: true, value })
    const err = reason => ({ ok: false, reason })
    const isPostCommitDuplicate = (eventSeq, text) => (
        state.lastCommitSeq !== 0 &&
        state.lastTextSeq === state.lastCommitSeq &&
        eventSeq > state.lastCommitSeq &&
        eventSeq > state.lastDispatchedSeq &&
        text === state.lastCommitChunk
    )

    return {
        state,
        focusTarget(nodeId, isDrawn) {
            const nextIsDrawn = Boolean(isDrawn)
            if (state.focusedNodeId !== nodeId || state.focusedIsDrawn !== nextIsDrawn) {
                if (state.imePhase === ImePhase.ComposingPreedit) {
                    state.imePhase = ImePhase.Idle
                    state.preeditUtf8 = ''
                    state.preeditUnderlineStart = 0
                    state.preeditUnderlineEnd = 0
                }
                state.pointerCaptureNode = 0
                state.heldPhysicalKey = 0
                state.lastTextSeq = 0
                state.lastCommitSeq = 0
                state.lastCommitChunk = ''
                state.focusGeneration += 1
            }
            state.focusedNodeId = nodeId
            state.focusedIsDrawn = nextIsDrawn
            return state.focusGeneration
        },
        onFocusLost(eventSeq) {
            if (eventSeq <= state.lastDispatchedSeq) return null
            state.lastDispatchedSeq = eventSeq
            if (state.imePhase === ImePhase.ComposingPreedit) {
                state.imePhase = ImePhase.Idle
                state.preeditUtf8 = ''
                state.preeditUnderlineStart = 0
                state.preeditUnderlineEnd = 0
            }
            state.pointerCaptureNode = 0
            const resetCode = state.heldPhysicalKey !== 0 ? state.heldPhysicalKey : null
            state.heldPhysicalKey = 0
            state.focusedNodeId = 0
            state.focusedIsDrawn = false
            state.lastTextSeq = 0
            state.lastCommitSeq = 0
            state.lastCommitChunk = ''
            state.focusGeneration += 1
            return resetCode
        },
        onKeyTransition(eventSeq, focusGen, hidCode, isUp) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            if (focusGen !== 0 && focusGen !== state.focusGeneration) return err(RouterRejectReason.StaleFocusGeneration)
            if (state.focusedNodeId === 0) return err(RouterRejectReason.NoFocusedTarget)
            state.lastDispatchedSeq = eventSeq
            state.totalDispatches += 1
            if (isUp) {
                if (state.heldPhysicalKey === hidCode) state.heldPhysicalKey = 0
            } else if (hidCode !== 0) {
                state.heldPhysicalKey = hidCode
            }
            return ok(undefined)
        },
        beginOrUpdatePreedit(eventSeq, preedit, underlineStart = 0, underlineEnd = preedit.length) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            if (state.focusedNodeId === 0) return err(RouterRejectReason.NoFocusedTarget)
            state.lastDispatchedSeq = eventSeq
            state.lastTextSeq = eventSeq
            state.totalDispatches += 1
            state.imePhase = ImePhase.ComposingPreedit
            state.preeditUtf8 = preedit
            state.preeditUnderlineStart = underlineStart
            state.preeditUnderlineEnd = underlineEnd
            return ok(undefined)
        },
        cancelImePreedit(eventSeq, focusGen = 0) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            if (focusGen !== 0 && focusGen !== state.focusGeneration) return err(RouterRejectReason.StaleFocusGeneration)
            state.lastDispatchedSeq = eventSeq
            state.totalDispatches += 1
            state.imePhase = ImePhase.Idle
            state.preeditUtf8 = ''
            state.preeditUnderlineStart = 0
            state.preeditUnderlineEnd = 0
            return ok(undefined)
        },
        commitImeText(eventSeq, committed) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            if (state.focusedNodeId === 0) return err(RouterRejectReason.NoFocusedTarget)
            state.lastDispatchedSeq = eventSeq
            state.lastTextSeq = eventSeq
            state.lastCommitSeq = eventSeq
            state.lastCommitChunk = committed
            state.totalDispatches += 1
            state.imePhase = ImePhase.Idle
            state.preeditUtf8 = ''
            state.preeditUnderlineStart = 0
            state.preeditUnderlineEnd = 0
            state.committedUtf8 += committed
            return ok(state.committedUtf8)
        },
        dispatchTextInput(eventSeq, origin, text) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            if (state.focusedNodeId === 0) return err(RouterRejectReason.NoFocusedTarget)
            if (origin === InputActorOrigin.SyntheticAgentCdp && state.imePhase === ImePhase.ComposingPreedit) {
                return err(RouterRejectReason.ActiveImePreemptBlocked)
            }
            if (origin === InputActorOrigin.HumanInteractive && isPostCommitDuplicate(eventSeq, text)) {
                state.lastDispatchedSeq = eventSeq
                state.lastTextSeq = eventSeq
                return err(RouterRejectReason.DuplicatePostCommitChar)
            }
            state.lastDispatchedSeq = eventSeq
            state.lastTextSeq = eventSeq
            state.totalDispatches += 1
            state.committedUtf8 += text
            return ok(state.focusedNodeId)
        },
        onPointerDown(eventSeq, hitNode) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            state.lastDispatchedSeq = eventSeq
            state.totalDispatches += 1
            state.pointerCaptureNode = hitNode
            return ok(hitNode)
        },
        onPointerMove(eventSeq, hoverHitNode) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            state.lastDispatchedSeq = eventSeq
            state.totalDispatches += 1
            return ok(state.pointerCaptureNode !== 0 ? state.pointerCaptureNode : hoverHitNode)
        },
        onPointerUpOrCancel(eventSeq, fallbackHit) {
            if (eventSeq <= state.lastDispatchedSeq) return err(RouterRejectReason.DuplicateEventSequence)
            state.lastDispatchedSeq = eventSeq
            state.totalDispatches += 1
            const target = state.pointerCaptureNode !== 0 ? state.pointerCaptureNode : fallbackHit
            state.pointerCaptureNode = 0
            return ok(target)
        },
        isPostCommitDuplicate,
    }
}

function applyHiddenTextareaStyles(textarea) {
    textarea.setAttribute?.('aria-hidden', 'true')
    textarea.setAttribute?.('data-kova-ime-proxy', 'true')
    textarea.setAttribute?.('autocapitalize', 'off')
    textarea.setAttribute?.('autocomplete', 'off')
    textarea.setAttribute?.('autocorrect', 'off')
    textarea.tabIndex = -1
    textarea.spellcheck = false
    const s = textarea.style
    if (!s) return
    s.position = 'fixed'
    s.left = '0px'
    s.top = '0px'
    s.width = '1.5px'
    s.height = '16px'
    s.opacity = '0'
    s.pointerEvents = 'none'
    s.resize = 'none'
    s.border = '0'
    s.padding = '0'
    s.margin = '0'
    s.outline = 'none'
    s.background = 'transparent'
    s.color = 'transparent'
    s.caretColor = 'transparent'
    s.overflow = 'hidden'
    s.whiteSpace = 'pre'
    s.fontSize = '16px'
    s.lineHeight = '16px'
    s.zIndex = '-1'
}

/**
 * Create a zero-visual-interference hidden <textarea> IME proxy bound to a canvas surface.
 */
export function createWebImeProxy(canvas, options = {}) {
    if (!canvas || typeof canvas.getBoundingClientRect !== 'function') {
        throw new TypeError('Expected a canvas element with getBoundingClientRect()')
    }
    const doc = options.document ?? canvas.ownerDocument ?? globalThis.document
    const win = options.window ?? doc?.defaultView ?? globalThis.window
    const router = options.router ?? createInputImeRouterMirror()
    const now = options.now ?? (() => Date.now())
    const postCommitWindowMs = options.postCommitWindowMs ?? 60
    const onEvent = typeof options.onEvent === 'function' ? options.onEvent : () => {}

    const textarea = options.textarea ?? doc.createElement('textarea')
    applyHiddenTextareaStyles(textarea)

    const hostParent = options.container ?? canvas.parentElement ?? doc.body
    if (!textarea.parentNode && hostParent?.appendChild) {
        hostParent.appendChild(textarea)
    }

    const controller = new AbortController()
    let seq = 0
    let active = false
    let composing = false
    let compositionFocusGeneration = 0
    let canceledDuringComposition = false
    let lastAnchor = { x: 0, y: 0, width: 1.5, height: 16 }
    let lastTransform = {}
    let lastGeometry = null
    let lastCommitText = ''
    let lastCommitTime = -Infinity
    let pendingPostCommitGuard = false

    const nextSeq = () => {
        seq = Math.max(seq, router.state?.lastDispatchedSeq ?? 0) + 1
        return seq
    }

    const clearTextarea = () => {
        textarea.value = ''
        if (typeof textarea.setSelectionRange === 'function') {
            try { textarea.setSelectionRange(0, 0) } catch { /* ignore detached */ }
        }
    }

    const clearPostCommitGuard = () => {
        pendingPostCommitGuard = false
        lastCommitText = ''
        lastCommitTime = -Infinity
    }

    const hasActiveComposition = () => (
        active &&
        composing &&
        !canceledDuringComposition &&
        compositionFocusGeneration === router.state.focusGeneration
    )

    const syncAnchor = (geometry, transform = lastTransform) => {
        if (geometry) lastGeometry = geometry
        if (transform) lastTransform = transform
        const rect = canvas.getBoundingClientRect()
        const screen = computeScreenImeAnchor(lastGeometry, rect, lastTransform)
        lastAnchor = screen
        if (textarea.style) {
            textarea.style.left = `${screen.x}px`
            textarea.style.top = `${screen.y}px`
            textarea.style.width = `${screen.width}px`
            textarea.style.height = `${screen.height}px`
            textarea.style.lineHeight = `${Math.max(12, Math.round(screen.height))}px`
        }
        return screen
    }

    const hasActivePostCommitGuard = () => {
        if (!pendingPostCommitGuard || !lastCommitText) return false
        if (now() - lastCommitTime > postCommitWindowMs) {
            clearPostCommitGuard()
            return false
        }
        return true
    }

    const isPostCommitDuplicate = candidateText => {
        if (!hasActivePostCommitGuard()) return false
        return candidateText === lastCommitText || (
            candidateText.length === 1 && lastCommitText.endsWith(candidateText)
        )
    }

    const suppressDuplicatePostCommit = (type, candidateText, extra = {}) => {
        const s = nextSeq()
        // Only forward exact-chunk duplicates to router.dispatchTextInput (which rejects with DuplicatePostCommitChar);
        // trailing single-char / Process duplicates are blocked locally so they never append to committedUtf8.
        const res = candidateText === lastCommitText
            ? router.dispatchTextInput(s, InputActorOrigin.HumanInteractive, candidateText)
            : { ok: false, reason: RouterRejectReason.DuplicatePostCommitChar }
        clearPostCommitGuard()
        onEvent({
            type,
            suppressed: true,
            reason: RouterRejectReason.DuplicatePostCommitChar,
            text: candidateText,
            seq: s,
            result: res,
            ...extra,
        })
    }

    const cancelActiveComposition = reason => {
        const hadComposition = composing || router.state.imePhase === ImePhase.ComposingPreedit
        if (hadComposition) {
            canceledDuringComposition = true
            composing = false
            compositionFocusGeneration = 0
        }
        clearTextarea()
        if (hadComposition) {
            const s = nextSeq()
            const res = router.cancelImePreedit(s, router.state.focusGeneration)
            onEvent({
                type: 'imecancel',
                seq: s,
                focusGeneration: router.state.focusGeneration,
                reason,
                result: res,
            })
        }
    }

    const listen = (target, type, fn) => {
        target?.addEventListener?.(type, fn, { signal: controller.signal })
    }

    listen(textarea, 'compositionstart', event => {
        if (!active) return
        composing = true
        compositionFocusGeneration = router.state.focusGeneration
        canceledDuringComposition = false
        clearPostCommitGuard()
        const text = typeof event.data === 'string' ? event.data : ''
        const s = nextSeq()
        const res = router.beginOrUpdatePreedit(s, text, 0, text.length)
        onEvent({
            type: 'compositionstart',
            seq: s,
            focusGeneration: router.state.focusGeneration,
            preedit: text,
            underlineStart: 0,
            underlineEnd: text.length,
            cursorUtf8Offset: utf8ByteLength(text),
            result: res,
        })
    })

    listen(textarea, 'compositionupdate', event => {
        if (!hasActiveComposition()) {
            if (canceledDuringComposition) clearTextarea()
            return
        }
        const text = typeof event.data === 'string' ? event.data : (textarea.value ?? '')
        const selStart = typeof textarea.selectionStart === 'number' ? clamp(textarea.selectionStart, 0, text.length) : 0
        const selEnd = typeof textarea.selectionEnd === 'number' ? clamp(textarea.selectionEnd, 0, text.length) : text.length
        const hasSelectionRange = selStart < selEnd
        const underlineStart = hasSelectionRange ? selStart : 0
        const underlineEnd = hasSelectionRange ? selEnd : text.length
        const cursorUtf16 = hasSelectionRange ? underlineEnd : selEnd
        const cursorUtf8Offset = utf16ToUtf8Offset(text, cursorUtf16)
        const s = nextSeq()
        const res = router.beginOrUpdatePreedit(s, text, underlineStart, underlineEnd)
        onEvent({
            type: 'compositionupdate',
            seq: s,
            focusGeneration: router.state.focusGeneration,
            preedit: text,
            underlineStart,
            underlineEnd,
            cursorUtf8Offset,
            result: res,
        })
    })

    listen(textarea, 'compositionend', event => {
        const hadActiveSession = hasActiveComposition()
        const wasCanceled = canceledDuringComposition
        composing = false
        compositionFocusGeneration = 0
        canceledDuringComposition = false
        const committed = typeof event.data === 'string' ? event.data : (textarea.value ?? '')
        clearTextarea()
        if (!hadActiveSession) {
            onEvent({
                type: 'compositionend',
                suppressed: true,
                reason: wasCanceled ? 'canceled' : (!active ? 'inactive' : 'stale_session'),
            })
            return
        }
        if (!committed) {
            const s = nextSeq()
            const res = router.cancelImePreedit(s, router.state.focusGeneration)
            onEvent({ type: 'imecancel', seq: s, reason: 'empty_commit', result: res })
            return
        }
        const s = nextSeq()
        const res = router.commitImeText(s, committed)
        lastCommitText = committed
        lastCommitTime = now()
        pendingPostCommitGuard = true
        onEvent({
            type: 'compositionend',
            seq: s,
            focusGeneration: router.state.focusGeneration,
            committed,
            result: res,
        })
    })

    listen(textarea, 'beforeinput', event => {
        if (!active) return
        const inputType = event.inputType ?? ''
        const data = typeof event.data === 'string' ? event.data : ''

        if (inputType === 'insertCompositionText' || inputType === 'insertFromComposition') {
            if (!hasActiveComposition()) {
                event.preventDefault?.()
                clearTextarea()
            }
            return
        }

        if (hasActiveComposition()) {
            if (inputType === 'insertText') event.preventDefault?.()
            return
        }

        if (inputType === 'insertText' && data) {
            if (isPostCommitDuplicate(data)) {
                event.preventDefault?.()
                clearTextarea()
                suppressDuplicatePostCommit('beforeinput', data)
                return
            }
            clearPostCommitGuard()
            const s = nextSeq()
            const res = router.dispatchTextInput(s, InputActorOrigin.HumanInteractive, data)
            clearTextarea()
            event.preventDefault?.()
            onEvent({
                type: 'textinput',
                seq: s,
                focusGeneration: router.state.focusGeneration,
                text: data,
                result: res,
            })
        }
    })

    listen(textarea, 'input', event => {
        if (!active) {
            clearTextarea()
            return
        }
        const inputType = event.inputType ?? ''
        const data = typeof event.data === 'string' ? event.data : (textarea.value ?? '')
        if (composing || event.isComposing || inputType === 'insertCompositionText') {
            if (!hasActiveComposition()) clearTextarea()
            return
        }
        if (data && isPostCommitDuplicate(data)) {
            clearTextarea()
            suppressDuplicatePostCommit('input', data)
            return
        }
        clearTextarea()
    })

    listen(textarea, 'keydown', event => {
        if (!active) return
        const isEsc = event.key === 'Escape' || event.code === 'Escape'
        if (hasActiveComposition()) {
            if (isEsc) {
                event.preventDefault?.()
                cancelActiveComposition('escape')
                return
            }
            if (event.isComposing || event.keyCode === 229 || event.key === 'Process') {
                onEvent({ type: 'keydown', suppressed: true, reason: 'composing', key: event.key, code: event.code })
                return
            }
        }
        const keyText = typeof event.key === 'string' ? event.key : ''
        if (hasActivePostCommitGuard()) {
            if (event.keyCode === 229 || event.key === 'Process') {
                event.preventDefault?.()
                onEvent({
                    type: 'keydown',
                    suppressed: true,
                    reason: RouterRejectReason.DuplicatePostCommitChar,
                    text: keyText,
                    key: event.key,
                    code: event.code,
                })
                return
            }
            if (isPostCommitDuplicate(keyText)) {
                event.preventDefault?.()
                suppressDuplicatePostCommit('keydown', keyText, { key: event.key, code: event.code })
                return
            }
        }
        onEvent({
            type: 'keydown',
            key: event.key,
            code: event.code,
            focusGeneration: router.state.focusGeneration,
        })
    })

    const handleBlurOrHidden = reason => {
        if (!active && !composing && router.state.focusedNodeId === 0) return null
        const wasComposing = composing || router.state.imePhase === ImePhase.ComposingPreedit
        composing = false
        compositionFocusGeneration = 0
        canceledDuringComposition = wasComposing
        clearPostCommitGuard()
        active = false
        clearTextarea()
        const s = nextSeq()
        const resetKey = router.onFocusLost(s)
        onEvent({
            type: 'focuslost',
            seq: s,
            reason,
            resetPhysicalKey: resetKey,
            focusGeneration: router.state.focusGeneration,
        })
        return resetKey
    }

    if (options.bindWindowLifecycle !== false) {
        listen(win, 'blur', () => handleBlurOrHidden('window_blur'))
        listen(doc, 'visibilitychange', () => {
            if (doc.hidden || doc.visibilityState === 'hidden') {
                handleBlurOrHidden('visibility_hidden')
            }
        })
    }

    return {
        textarea,
        router,
        get active() { return active },
        get composing() { return composing },
        get lastAnchor() { return lastAnchor },
        focusTarget(nodeId, isDrawn, geometry = null, transform = lastTransform) {
            const prevNode = router.state.focusedNodeId
            const prevDrawn = router.state.focusedIsDrawn
            const nextDrawn = Boolean(isDrawn)
            const focusChanged = prevNode !== nodeId || prevDrawn !== nextDrawn
            const wasComposing = composing || router.state.imePhase === ImePhase.ComposingPreedit
            if (focusChanged && wasComposing) {
                cancelActiveComposition('focus_switch')
            }
            if (focusChanged) {
                clearPostCommitGuard()
            }
            const gen = router.focusTarget(nodeId, nextDrawn)
            if (nodeId > 0 && nextDrawn) {
                active = true
                if (geometry) syncAnchor(geometry, transform)
                try { textarea.focus?.({ preventScroll: true }) } catch { textarea.focus?.() }
            } else {
                active = false
                clearTextarea()
                textarea.blur?.()
            }
            return gen
        },
        updateGeometry(geometry, transform = lastTransform) {
            return syncAnchor(geometry, transform)
        },
        onFocusLost(reason = 'manual') {
            return handleBlurOrHidden(reason)
        },
        dispose() {
            if (controller.signal.aborted) return
            controller.abort()
            active = false
            composing = false
            compositionFocusGeneration = 0
            canceledDuringComposition = false
            clearPostCommitGuard()
            clearTextarea()
            if (!options.textarea) textarea.remove?.()
        },
    }
}
