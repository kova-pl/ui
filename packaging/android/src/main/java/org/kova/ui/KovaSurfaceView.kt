package org.kova.ui

import android.content.Context
import android.graphics.Canvas
import android.os.SystemClock
import android.text.InputType
import android.util.AttributeSet
import android.view.Choreographer
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Hardware-accelerated View hosting [KovaTapeRenderer] with:
 * - Zero-copy DirectByteBuffer KRT1 fetch from the native shell.
 * - Demand-driven Choreographer scheduling (ONLY when dirty -> 0% idle CPU).
 * - Multi-touch MotionEvent -> KAI1 encoding.
 * - Platform IME InputConnection forwarding.
 */
class KovaSurfaceView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0,
) : View(context, attrs, defStyleAttr) {
    val renderer = KovaTapeRenderer()

    private val density: Float = resources.displayMetrics.density.coerceAtLeast(1f)
    private val dirty = AtomicBoolean(false)
    private val frameScheduled = AtomicBoolean(false)
    private var nativeShellHandle: Long = 0L
    private var localOverrideFrame: ByteBuffer? = null

    /** Optional listener invoked on every emitted KAI1 packet (useful for diagnostics/hosts). */
    var onInputPacket: ((KaiPacket) -> Unit)? = null

    private val frameCallback = Choreographer.FrameCallback {
        frameScheduled.set(false)
        val hasWork = dirty.getAndSet(false) ||
            (nativeShellHandle != 0L && nativeConsumeDirty(nativeShellHandle))
        if (hasWork) {
            invalidate()
        }
        // Intentionally do NOT re-post when clean -> 0% idle CPU.
    }

    init {
        isFocusable = true
        isFocusableInTouchMode = true
        setLayerType(LAYER_TYPE_HARDWARE, null)
    }

    /** Supplies an in-memory KRT1 buffer for standalone previews without native libkova_android. */
    fun setPreviewTape(buffer: ByteBuffer?) {
        localOverrideFrame = buffer?.slice()
        requestRender()
    }

    /** Schedules a single vsync frame callback ONLY if not already scheduled. */
    fun requestRender() {
        dirty.set(true)
        if (nativeShellHandle != 0L) {
            nativeRequestFrame(nativeShellHandle)
        }
        if (frameScheduled.compareAndSet(false, true)) {
            Choreographer.getInstance().postFrameCallback(frameCallback)
        }
    }

    fun dispatchInputPacket(packet: KaiPacket) {
        onInputPacket?.invoke(packet)
        if (nativeShellHandle != 0L) {
            val direct = KaiPacketCodec.encodeDirect(packet)
            nativePushInputPacket(nativeShellHandle, direct)
        }
        requestRender()
    }

    fun notifyLifecycle(state: Int) {
        if (nativeShellHandle != 0L) {
            nativeOnLifecycle(nativeShellHandle, state)
        }
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (nativeShellHandle == 0L && loadNativeLibraryIfAvailable()) {
            nativeShellHandle = nativeCreateShell()
            if (nativeShellHandle != 0L) {
                nativeSubmitDemoTape(nativeShellHandle)
                requestRender()
            }
        }
    }

    override fun onDetachedFromWindow() {
        if (frameScheduled.getAndSet(false)) {
            Choreographer.getInstance().removeFrameCallback(frameCallback)
        }
        if (nativeShellHandle != 0L) {
            nativeDestroyShell(nativeShellHandle)
            nativeShellHandle = 0L
        }
        super.onDetachedFromWindow()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        if (w <= 0 || h <= 0) return
        dispatchInputPacket(
            KaiPacket(
                kind = KovaWireConstants.KAI_KIND_RESIZE,
                timestampMs = SystemClock.uptimeMillis(),
                a = w / density,
                b = h / density,
                c = density,
            ),
        )
    }

    override fun onDraw(canvas: Canvas) {
        val tape = localOverrideFrame ?: if (nativeShellHandle != 0L) {
            nativeAcquireTapeBuffer(nativeShellHandle)
        } else {
            null
        } ?: return
        renderer.render(canvas, tape)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val count = event.pointerCount
        val ts = event.eventTime
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = event.actionIndex
                emitTouch(KovaWireConstants.KAI_KIND_TOUCH_DOWN, event, idx, count, ts)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                for (idx in 0 until count) {
                    emitTouch(KovaWireConstants.KAI_KIND_TOUCH_MOVE, event, idx, count, ts)
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = event.actionIndex
                emitTouch(KovaWireConstants.KAI_KIND_TOUCH_UP, event, idx, count, ts)
                if (event.actionMasked == MotionEvent.ACTION_UP) performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                for (idx in 0 until count) {
                    emitTouch(KovaWireConstants.KAI_KIND_TOUCH_CANCEL, event, idx, count, ts)
                }
                return true
            }
        }
        return super.onTouchEvent(event)
    }

    override fun performClick(): Boolean = super.performClick()

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_CAP_SENTENCES
        outAttrs.imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_EXTRACT_UI
        return KovaImeInputConnection(this, ::dispatchInputPacket)
    }

    private fun emitTouch(kind: Int, event: MotionEvent, index: Int, count: Int, tsMs: Long) {
        dispatchInputPacket(
            KaiPacket(
                kind = kind,
                arg0 = event.getPointerId(index),
                arg1 = count,
                timestampMs = tsMs,
                a = event.getX(index) / density,
                b = event.getY(index) / density,
                c = event.getPressure(index),
                d = event.getTouchMajor(index) / density,
            ),
        )
    }

    private external fun nativeCreateShell(): Long
    private external fun nativeDestroyShell(handle: Long)
    private external fun nativeAcquireTapeBuffer(handle: Long): ByteBuffer?
    private external fun nativePushInputPacket(handle: Long, packet: ByteBuffer): Boolean
    private external fun nativeRequestFrame(handle: Long)
    private external fun nativeConsumeDirty(handle: Long): Boolean
    private external fun nativeOnLifecycle(handle: Long, state: Int)
    private external fun nativeSubmitDemoTape(handle: Long): Boolean

    companion object {
        @Volatile private var nativeLoadAttempted = false
        @Volatile private var nativeAvailable = false

        @JvmStatic
        fun loadNativeLibraryIfAvailable(): Boolean {
            if (nativeLoadAttempted) return nativeAvailable
            synchronized(this) {
                if (!nativeLoadAttempted) {
                    nativeLoadAttempted = true
                    nativeAvailable = try {
                        System.loadLibrary("kova_android")
                        true
                    } catch (_: UnsatisfiedLinkError) {
                        false
                    }
                }
            }
            return nativeAvailable
        }
    }
}
